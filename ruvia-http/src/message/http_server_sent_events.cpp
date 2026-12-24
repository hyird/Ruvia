#include "ruvia/http_server_sent_events.h"

#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#endif

#include "fields/http_field_text.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/utf8.h"

namespace ruvia {
namespace {

enum class sse_field {
    event,
    id,
    data,
};

struct sse_field_size final {
    std::size_t lines_;
    std::size_t content_bytes_;
    std::size_t first_break_{std::string_view::npos};
};

struct sse_prefix final {
    std::size_t size_;
    bool non_ascii_;
};

// Only CR, LF and (for id) NUL can end a run. Only high bytes before
// that delimiter belong to this value and require UTF-8 validation.
[[nodiscard]] sse_prefix scan_sse_value(std::string_view input, char extra) noexcept {
    unsigned seen = 0;
    std::size_t index = 0;
#if defined(__SSE2__) || defined(_M_X64)
    while (input.size() - index >= 16) {
        __m128i bytes;
        std::memcpy(&bytes, input.data() + index, sizeof(bytes));
        const auto cr = _mm_cmpeq_epi8(bytes, _mm_set1_epi8('\r'));
        const auto lf = _mm_cmpeq_epi8(bytes, _mm_set1_epi8('\n'));
        const auto other = _mm_cmpeq_epi8(bytes, _mm_set1_epi8(extra));
        const auto stop = static_cast<unsigned>(_mm_movemask_epi8(_mm_or_si128(_mm_or_si128(cr, lf), other)));
        const auto non_ascii = static_cast<unsigned>(_mm_movemask_epi8(bytes));
        if (stop != 0) {
            const auto count = std::countr_zero(stop);
            return {index + static_cast<std::size_t>(count), seen != 0 || (non_ascii & ((1U << count) - 1)) != 0};
        }
        seen |= non_ascii;
        index += sizeof(bytes);
    }
#endif
    for (; index < input.size(); ++index) {
        const auto byte = input[index];
        if (byte == '\r' || byte == '\n' || byte == extra) {
            break;
        }
        seen |= static_cast<unsigned char>(byte) & 0x80U;
    }
    return {index, seen != 0};
}

// CR, LF and CRLF separate data lines but are not part of their values.
sse_field_size validate_sse_field(std::string_view value, sse_field field) {
    sse_field_size size{1, value.size()};
    std::size_t index = 0;
    if (value.size() >= 16) {
        const auto line = scan_sse_value(value, field == sse_field::id ? '\0' : '\n');
        index = line.size_;
        if (line.non_ascii_ && !is_valid_utf8(value.substr(0, index))) {
            throw std::invalid_argument("SSE fields must be valid UTF-8");
        }
    }
    for (; index < value.size();) {
        const auto byte = static_cast<unsigned char>(value[index]);
        if (byte == '\r' || byte == '\n') {
            if (field != sse_field::data) {
                throw std::invalid_argument("SSE event and id must not contain CR or LF");
            }
            if (size.lines_ == 1) {
                size.first_break_ = index;
            }
            const auto line_end = index++;
            if (byte == '\r' && index < value.size() && value[index] == '\n') {
                ++index;
            }
            ++size.lines_;
            size.content_bytes_ -= index - line_end;
        } else if (byte < 0x80) {
            if (field == sse_field::id && byte == '\0') {
                throw std::invalid_argument("SSE id must not contain a NUL character");
            }
            ++index;
            while (index < value.size() && static_cast<unsigned char>(value[index]) > 0x0dU && static_cast<unsigned char>(value[index]) < 0x80U) {
                ++index;
            }
        } else {
            const auto sequence = scan_utf8_sequence(value, index);
            if (!sequence.well_formed_) {
                throw std::invalid_argument("SSE fields must be valid UTF-8");
            }
            index += sequence.length_;
        }
    }
    return size;
}

void append_sse_data_lines(const detail::http_append_text_source& data, const sse_field_size& size, std::string& frame) {
    std::size_t begin = 0;
    auto newline = size.first_break_;
    frame.append("data: ");
    // Validation guarantees a separator for each non-final line.
    for (std::size_t line = 1; line < size.lines_; ++line) {
        const auto bytes = data.prefix(frame);
        while (bytes[newline] != '\r' && bytes[newline] != '\n') {
            ++newline;
        }
        auto next = newline + 1;
        if (bytes[newline] == '\r' && next < bytes.size() && bytes[next] == '\n') {
            ++next;
        }
        data.append(frame, begin, newline - begin);
        frame.append("\ndata: ");
        begin = next;
        newline = next;
    }
    data.append(frame, begin);
    frame.push_back('\n');
}

constexpr std::string_view sse_utf8_bom = "\xEF\xBB\xBF";
constexpr std::string_view sse_replacement_character = "\xEF\xBF\xBD";
constexpr std::string_view sse_default_event_type = "message";

// The event stream is decoded with WHATWG UTF-8 decode, which replaces each
// maximal subpart of an ill-formed sequence with one U+FFFD. The decoder never
// consumes an ASCII byte, so repairing each field value after the line split
// matches decoding the stream first.
[[nodiscard]] bool replace_ill_formed_utf8(std::string& value, std::size_t growth_left) {
    const std::string_view bytes(value);
    std::optional<std::string> repaired;
    std::size_t copy_start = 0;
    // Scan a valid event in blocks. After the first error, repair scalar by
    // scalar so a long run of invalid bytes never restarts block validation.
    for (auto index = utf8_prefix(bytes, bytes.size()).size(); index < bytes.size();) {
        const auto sequence = scan_utf8_sequence(bytes, index);
        if (sequence.well_formed_) {
            index = detail::advance_ascii_utf8(bytes, index + sequence.length_, bytes.size());
            continue;
        }
        const auto growth = sse_replacement_character.size() - sequence.length_;
        if (growth > growth_left) {
            return false;
        }
        growth_left -= growth;
        if (growth == 0 && !repaired) {
            std::memcpy(value.data() + index, sse_replacement_character.data(), sse_replacement_character.size());
        } else {
            if (!repaired) {
                repaired.emplace();
                repaired->reserve(bytes.size() + growth);
            }
            repaired->append(bytes.substr(copy_start, index - copy_start));
            repaired->append(sse_replacement_character);
            copy_start = index + sequence.length_;
        }
        index += sequence.length_;
    }
    if (repaired) {
        repaired->append(bytes.substr(copy_start));
        value.swap(*repaired);
    }
    return true;
}

}  // namespace

sse_parser::sse_parser(sse_parser_options options) noexcept :
    event_limit_(options.event_limit_.read_ceiling()) {}

sse_parser::sse_parser(sse_parser&& other) noexcept :
    data_(std::move(other.data_)),
    event_type_(std::move(other.event_type_)),
    value_(std::move(other.value_)),
    last_event_id_buffer_(std::move(other.last_event_id_buffer_)),
    last_event_id_(std::move(other.last_event_id_)),
    reconnection_time_(std::exchange(other.reconnection_time_, std::nullopt)),
    event_limit_(other.event_limit_),
    retry_value_(other.retry_value_),
    name_(other.name_),
    name_size_(other.name_size_),
    retry_digits_(other.retry_digits_),
    event_id_pending_(other.event_id_pending_),
    data_non_ascii_(other.data_non_ascii_),
    value_non_ascii_(other.value_non_ascii_),
    data_phase_(other.data_phase_),
    optional_byte_(other.optional_byte_),
    bom_matched_(other.bom_matched_),
    bom_settled_(other.bom_settled_),
    field_(other.field_),
    state_(std::exchange(other.state_, codec_state::failed)) {
    other.last_event_id_.clear();
}

sse_parse_result sse_parser::parse(std::string_view input) & try {
    if (state_ != codec_state::active) {
        throw std::logic_error("SSE parser is not active");
    }
    if (data_phase_ == data_phase::published) {
        release_event_buffers();
    }
    std::size_t position = 0;
    const auto over_limit = [&] {
        discard_pending(codec_state::failed);
        return sse_parse_result(position, sse_parse_failure(sse_parse_error::event_limit_exceeded));
    };
    if (!bom_settled_) {
        while (position < input.size() && bom_matched_ < sse_utf8_bom.size() && input[position] == sse_utf8_bom[bom_matched_]) {
            ++bom_matched_;
            ++position;
        }
        if (bom_matched_ < sse_utf8_bom.size() && position == input.size()) {
            return sse_parse_result(position, decode_need_input{});
        }
        bom_settled_ = true;
        if (bom_matched_ != 0 && bom_matched_ < sse_utf8_bom.size()) {
            // A partial BOM cannot begin any recognized field name.
            field_ = field_kind::ignored;
        }
    }
    if (optional_byte_ != '\0' && !input.empty()) {
        position += static_cast<std::size_t>(input.front() == std::exchange(optional_byte_, '\0'));
    }
    const auto skip_optional = [&](char byte) noexcept {
        if (position == input.size()) {
            optional_byte_ = byte;
        } else if (input[position] == byte) {
            ++position;
        }
    };
    while (position < input.size()) {
        const auto rest = input.substr(position);
        if (field_ == field_kind::name) {
            const auto available = name_.size() - name_size_;
            const auto stop = rest.substr(0, available + 1).find_first_of(":\r\n");
            if (stop == std::string_view::npos) {
                if (rest.size() > available) {
                    position += available + 1;
                    field_ = field_kind::ignored;
                    continue;
                }
                rest.copy(name_.data() + name_size_, rest.size());
                name_size_ = static_cast<std::uint8_t>(name_size_ + rest.size());
                position = input.size();
                break;
            }
            auto name = rest.substr(0, stop);
            if (name_size_ != 0) {
                name.copy(name_.data() + name_size_, stop);
                name = std::string_view(name_.data(), name_size_ + stop);
            }
            position += stop;
            const bool colon = input[position] == ':';
            if (colon || !name.empty()) {
                begin_field(name);
            }
            if (colon) {
                ++position;
                skip_optional(' ');
                continue;
            }
        } else if (field_ == field_kind::ignored) {
            // Below one word, discarded text needs only the line break.
            const auto stop = rest.size() < sizeof(std::uint64_t) ? rest.find_first_of("\r\n") : scan_sse_value(rest, '\n').size_;
            if (stop == std::string_view::npos) {
                position = input.size();
                break;
            }
            position += stop;
        } else if (field_ == field_kind::retry) {
            position += consume_retry(rest);
            if (field_ == field_kind::ignored) {
                continue;
            }
        } else {
            const auto room = remaining_event_bytes();
            // A delimiter immediately after the budget still fits, including
            // the NUL that discards an id. Don't scan past the first excess byte.
            const auto prefix = scan_sse_value(rest.size() > room ? rest.substr(0, room + 1) : rest, field_ == field_kind::id ? '\0' : '\n');
            position += prefix.size_;
            if (prefix.size_ > room) {
                return over_limit();
            }
            if (field_ == field_kind::data) {
                data_.append(rest.data(), prefix.size_);
                if (prefix.non_ascii_) {
                    data_non_ascii_ = true;
                }
            } else {
                if (position < input.size() && input[position] == '\0') {
                    ++position;
                    http_clear_string_retaining_small(value_);
                    field_ = field_kind::ignored;
                    continue;
                }
                value_.append(rest.data(), prefix.size_);
                if (prefix.non_ascii_) {
                    value_non_ascii_ = true;
                }
            }
        }
        if (position == input.size()) {
            break;
        }
        const auto separator = input[position++];
        if (!end_line()) {
            return over_limit();
        }
        if (separator == '\r') {
            skip_optional('\n');
        }
        if (data_phase_ == data_phase::published) {
            return sse_parse_result(position, sse_event(event_type_.empty() ? sse_default_event_type : std::string_view(event_type_), data_, last_event_id_));
        }
    }
    return sse_parse_result(position, decode_need_input{});
} catch (...) {
    // A failed call cannot report which bytes the parser already consumed.
    if (state_ == codec_state::active) {
        discard_pending(codec_state::failed);
    }
    throw;
}

void sse_parser::finish_input() noexcept {
    if (state_ == codec_state::active) {
        discard_pending(codec_state::finished);
    }
}

void sse_parser::reset() noexcept {
    discard_pending(codec_state::active);
    http_clear_string_retaining_small(last_event_id_);
    reconnection_time_.reset();
    optional_byte_ = '\0';
    bom_matched_ = 0;
    bom_settled_ = false;
}

std::size_t sse_parser::remaining_event_bytes() const noexcept {
    return event_limit_ - data_.size() - event_type_.size() - value_.size() - static_cast<std::size_t>(data_phase_ == data_phase::pending_lf);
}

void sse_parser::begin_field(std::string_view name) {
    field_ = name == "data"
        ? field_kind::data
        : name == "event"
        ? field_kind::event
        : name == "id"
        ? field_kind::id
        : name == "retry"
        ? field_kind::retry
        : field_kind::ignored;
    if (field_ == field_kind::data && data_phase_ == data_phase::pending_lf) {
        // WHATWG drops the final LF. Materialize only separators between lines.
        data_.push_back('\n');
        data_phase_ = data_phase::collecting;
    }
}

std::size_t sse_parser::consume_retry(std::string_view bytes) noexcept {
    constexpr auto max_retry = static_cast<std::uint64_t>((std::numeric_limits<std::chrono::milliseconds::rep>::max)());
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        const char byte = bytes[i];
        if (byte < '0' || byte > '9') {
            if (byte == '\r' || byte == '\n') {
                return i;
            }
            field_ = field_kind::ignored;
            return i + 1;
        }
        retry_digits_ = true;
        retry_value_ = accumulate_decimal_digit(retry_value_, static_cast<unsigned>(byte - '0'), max_retry);
    }
    return bytes.size();
}

bool sse_parser::end_line() {
    switch (field_) {
        case field_kind::name:
            // Only a blank line reaches EOL without selecting a field.
            return dispatch();
        case field_kind::data:
            if (remaining_event_bytes() == 0) {
                return false;
            }
            data_phase_ = data_phase::pending_lf;
            break;
        case field_kind::event:
        case field_kind::id: {
            const bool is_id = field_ == field_kind::id;
            if (value_non_ascii_ && !replace_ill_formed_utf8(value_, remaining_event_bytes())) {
                return false;
            }
            (is_id ? last_event_id_buffer_ : event_type_).swap(value_);
            event_id_pending_ = event_id_pending_ || is_id;
            break;
        }
        case field_kind::retry:
            if (retry_digits_) {
                reconnection_time_ = std::chrono::milliseconds(static_cast<std::chrono::milliseconds::rep>(retry_value_));
            }
            break;
        case field_kind::ignored:
            break;
    }
    reset_line();
    return true;
}

bool sse_parser::dispatch() {
    if (data_non_ascii_ && !replace_ill_formed_utf8(data_, remaining_event_bytes())) {
        return false;
    }
    if (std::exchange(event_id_pending_, false)) {
        last_event_id_.swap(last_event_id_buffer_);
        http_clear_string_retaining_small(last_event_id_buffer_);
    }
    if (data_phase_ != data_phase::pending_lf) {
        http_clear_string_retaining_small(event_type_);
        return true;
    }
    data_phase_ = data_phase::published;
    return true;
}

void sse_parser::reset_line() noexcept {
    field_ = field_kind::name;
    name_size_ = 0;
    http_clear_string_retaining_small(value_);
    value_non_ascii_ = false;
    retry_value_ = 0;
    retry_digits_ = false;
}

void sse_parser::release_event_buffers() noexcept {
    http_clear_string_retaining_small(data_);
    http_clear_string_retaining_small(event_type_);
    data_non_ascii_ = false;
    data_phase_ = data_phase::collecting;
}

void sse_parser::discard_pending(codec_state next) noexcept {
    reset_line();
    release_event_buffers();
    http_clear_string_retaining_small(last_event_id_buffer_);
    event_id_pending_ = false;
    state_ = next;
}

void append_sse_message(std::string& output, const sse_message& message) {
    if (!message.event_.empty()) {
        validate_sse_field(message.event_.view(), sse_field::event);
    }
    if (message.id_.has_value()) {
        validate_sse_field(message.id_->view(), sse_field::id);
    }
    if (message.retry_.has_value() && message.retry_->count() < 0) {
        throw std::invalid_argument("SSE retry delay must not be negative");
    }
    const auto data_size = message.data_ ? validate_sse_field(message.data_->view(), sse_field::data) : sse_field_size{};

    std::array<char, max_decimal_size> retry_buffer{};
    std::string_view retry_digits{};
    std::size_t total_size = 1U;
    const auto add_size = [&output, &total_size](std::size_t bytes) {
        if (bytes > output.max_size() - total_size) {
            throw std::length_error("SSE frame exceeds string capacity");
        }
        total_size += bytes;
    };
    if (!message.event_.empty()) {
        add_size(7U);
        add_size(message.event_.size());
        add_size(1U);
    }
    if (message.id_.has_value()) {
        add_size(3U);
        if (!message.id_->empty()) {
            add_size(1U);
            add_size(message.id_->size());
        }
        add_size(1U);
    }
    if (message.retry_.has_value()) {
        retry_digits = format_decimal(retry_buffer, static_cast<std::uint64_t>(message.retry_->count()));
        add_size(7U);
        add_size(retry_digits.size());
        add_size(1U);
    }
    if (message.data_.has_value()) {
        add_size(data_size.content_bytes_);
        if (data_size.lines_ > (output.max_size() - total_size) / 7U) {
            throw std::length_error("SSE frame exceeds string capacity");
        }
        total_size += data_size.lines_ * 7U;
    }
    if (total_size > output.max_size() - output.size()) {
        throw std::length_error("SSE frame exceeds string capacity");
    }

    const detail::http_append_text_source event(message.event_.view(), output);
    const detail::http_append_text_source id(message.id_ ? message.id_->view() : std::string_view{}, output);
    const detail::http_append_text_source data(message.data_ ? message.data_->view() : std::string_view{}, output);
    const auto original_size = output.size();
    if (original_size == 0) {
        output.reserve(total_size);
    } else {
        detail::reserve_geometric(output, original_size + total_size);
    }
    try {
        if (!message.event_.empty()) {
            output.append("event: ");
            event.append(output);
            output.push_back('\n');
        }
        if (message.id_) {
            output.append("id:");
            if (!message.id_->empty()) {
                output.push_back(' ');
                id.append(output);
            }
            output.push_back('\n');
        }
        if (message.retry_) {
            output.append("retry: ");
            output.append(retry_digits);
            output.push_back('\n');
        }
        if (message.data_) {
            append_sse_data_lines(data, data_size, output);
        }
        output.push_back('\n');
    } catch (...) {
        output.resize(original_size);
        throw;
    }
}

std::string format_sse_message(const sse_message& message) {
    std::string frame;
    append_sse_message(frame, message);
    return frame;
}

void append_sse_comment(std::string& output, borrowed_text comment) {
    const auto view = comment.view();
    const auto comment_size = validate_sse_field(view, sse_field::data);
    std::size_t total_size = 1U;  // trailing blank line
    if (comment_size.content_bytes_ > output.max_size() - total_size) {
        throw std::length_error("SSE comment exceeds string capacity");
    }
    total_size += comment_size.content_bytes_;
    // Each line contributes ": " (or ":" for empty comment) + "\n" (at most 3 bytes).
    if (comment_size.lines_ > (output.max_size() - total_size) / 3U) {
        throw std::length_error("SSE comment exceeds string capacity");
    }
    total_size += comment_size.lines_ * 3U;
    if (total_size > output.max_size() - output.size()) {
        throw std::length_error("SSE comment exceeds string capacity");
    }

    const detail::http_append_text_source source(view, output);
    const auto original_size = output.size();
    if (original_size == 0) {
        output.reserve(total_size);
    } else {
        detail::reserve_geometric(output, original_size + total_size);
    }
    try {
        std::size_t begin = 0;
        auto newline = comment_size.first_break_;
        for (std::size_t line = 1; line < comment_size.lines_; ++line) {
            const auto bytes = source.prefix(output);
            while (bytes[newline] != '\r' && bytes[newline] != '\n') {
                ++newline;
            }
            auto next = newline + 1;
            if (bytes[newline] == '\r' && next < bytes.size() && bytes[next] == '\n') {
                ++next;
            }
            output.push_back(':');
            if (newline > begin) {
                output.push_back(' ');
                source.append(output, begin, newline - begin);
            }
            output.push_back('\n');
            begin = next;
            newline = next;
        }
        output.push_back(':');
        const auto bytes = source.prefix(output);
        if (bytes.size() > begin) {
            output.push_back(' ');
            source.append(output, begin);
        }
        output.append("\n\n");
    } catch (...) {
        output.resize(original_size);
        throw;
    }
}

std::string format_sse_comment(borrowed_text comment) {
    std::string frame;
    append_sse_comment(frame, comment);
    return frame;
}

}  // namespace ruvia
