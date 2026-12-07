#include "ruvia/http_server_sent_events.h"

#include <array>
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

#include "http_field_text.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/utf8.h"

namespace ruvia {
namespace {

void validate_sse_line_value(std::string_view value, bool is_id) {
    for (std::size_t index = 0; index < value.size();) {
        const auto byte = static_cast<unsigned char>(value[index]);
        if (byte == '\r' || byte == '\n') {
            throw std::invalid_argument("SSE event and id must not contain CR or LF");
        }
        if (is_id && byte == '\0') {
            throw std::invalid_argument("SSE id must not contain a NUL character");
        }
        if (byte < 0x80) {
            ++index;
            continue;
        }
        const auto sequence = scan_utf8_sequence(value, index);
        if (!sequence.well_formed_) {
            throw std::invalid_argument("SSE fields must be valid UTF-8");
        }
        index += sequence.length_;
    }
}

struct sse_data_size final {
    std::size_t lines_;
    std::size_t content_bytes_;
};

// Validate UTF-8 and measure SSE data lines in one pass. CR, LF and CRLF
// separate lines but are not copied into the field values.
[[nodiscard]] sse_data_size validate_and_measure_sse_data(std::string_view data) {
    sse_data_size size{1, data.size()};
    for (std::size_t index = 0; index < data.size();) {
        const auto byte = static_cast<unsigned char>(data[index]);
        if (byte == '\r' || byte == '\n') {
            const auto line_end = index++;
            if (byte == '\r' && index < data.size() && data[index] == '\n') {
                ++index;
            }
            ++size.lines_;
            size.content_bytes_ -= index - line_end;
        } else if (byte < 0x80) {
            ++index;
        } else {
            const auto sequence = scan_utf8_sequence(data, index);
            if (!sequence.well_formed_) {
                throw std::invalid_argument("SSE fields must be valid UTF-8");
            }
            index += sequence.length_;
        }
    }
    return size;
}

class sse_output_text final {
public:
    sse_output_text(std::string_view text, const std::string& output) noexcept :
        text_(text) {
        if (!text.empty() && detail::address_within_closed_range(text.data(), output.data(), output.size())) {
            offset_ = static_cast<std::size_t>(text.data() - output.data());
            // The original terminator becomes the first byte of the frame.
            if (text.size() - 1 == output.size() - *offset_) {
                text_.remove_suffix(1);
                trailing_nul_ = true;
            }
        }
    }

    [[nodiscard]] std::string_view view(const std::string& output) const noexcept {
        return offset_ ? std::string_view(output.data() + *offset_, text_.size()) : text_;
    }

    void append(std::string& output, std::size_t begin = 0, std::size_t count = std::string_view::npos) const {
        output.append(view(output).substr(begin, count));
        if (trailing_nul_ && count == std::string_view::npos) {
            output.push_back('\0');
        }
    }

private:
    std::string_view text_;
    std::optional<std::size_t> offset_;
    bool trailing_nul_{false};
};

void append_sse_data_lines(const sse_output_text& data, std::string& frame) {
    std::size_t begin = 0;
    for (;;) {
        const auto bytes = data.view(frame);
        const auto newline = bytes.find_first_of("\r\n", begin);
        if (newline == std::string_view::npos) {
            break;
        }
        auto next = newline + 1;
        if (bytes[newline] == '\r' && next < bytes.size() && bytes[next] == '\n') {
            ++next;
        }
        frame.append("data: ");
        data.append(frame, begin, newline - begin);
        frame.push_back('\n');
        begin = next;
    }
    frame.append("data: ");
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
[[nodiscard]] bool replace_ill_formed_utf8(std::string& value, std::size_t max_bytes) {
    const std::string_view bytes(value);
    // The buffered field already fits. Only a replacement wider than its
    // maximal subpart consumes additional budget.
    std::size_t growth_left = max_bytes - bytes.size();
    std::optional<std::string> repaired;
    std::size_t copy_start = 0;
    for (std::size_t index = 0; index < bytes.size();) {
        index = detail::advance_ascii_utf8(bytes, index, bytes.size());
        if (index == bytes.size()) {
            break;
        }
        const auto sequence = scan_utf8_sequence(bytes, index);
        if (!sequence.well_formed_) {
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
    event_limit_(options.event_limit_) {}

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
    name_overflow_(other.name_overflow_),
    retry_digits_(other.retry_digits_),
    retry_valid_(other.retry_valid_),
    event_id_pending_(other.event_id_pending_),
    event_published_(other.event_published_),
    skip_line_feed_(other.skip_line_feed_),
    bom_matched_(other.bom_matched_),
    bom_settled_(other.bom_settled_),
    phase_(other.phase_),
    field_(other.field_),
    state_(std::exchange(other.state_, decoder_state::failed)) {
    other.last_event_id_.clear();
}

sse_parse_result sse_parser::parse(std::string_view input) & try {
    if (state_ != decoder_state::active) {
        throw std::logic_error("SSE parser is not active");
    }
    release_event_buffers();
    std::size_t position = 0;
    if (!bom_settled_) {
        while (position < input.size() && bom_matched_ < sse_utf8_bom.size() && input[position] == sse_utf8_bom[bom_matched_]) {
            ++bom_matched_;
            ++position;
        }
        if (bom_matched_ < sse_utf8_bom.size() && position == input.size()) {
            return sse_parse_result(position, decode_need_input{});
        }
        bom_settled_ = true;
        if (bom_matched_ < sse_utf8_bom.size()) {
            // Not a BOM: the bytes matched so far begin the first field name.
            append_name(sse_utf8_bom.substr(0, bom_matched_));
        }
    }
    while (position < input.size()) {
        if (std::exchange(skip_line_feed_, false) && input[position] == '\n') {
            ++position;
            continue;
        }
        const auto rest = input.substr(position);
        if (phase_ == line_phase::value_start) {
            phase_ = line_phase::value;
            if (rest.front() == ' ') {
                ++position;
            }
            continue;
        }
        if (phase_ == line_phase::name) {
            const auto stop = rest.find_first_of(":\r\n");
            append_name(rest.substr(0, stop));
            if (stop == std::string_view::npos) {
                return sse_parse_result(input.size(), decode_need_input{});
            }
            position += stop + 1;
            const bool unnamed = name_size_ == 0 && !name_overflow_;
            if (!unnamed) {
                classify_field();
            }
            if (rest[stop] == ':') {
                phase_ = unnamed ? line_phase::comment : line_phase::value_start;
                continue;
            }
            skip_line_feed_ = rest[stop] == '\r';
            if (unnamed) {
                if (!dispatch()) {
                    fail();
                    return sse_parse_result(position, sse_parse_failure(sse_parse_error::event_limit_exceeded));
                }
                if (event_published_) {
                    if (skip_line_feed_ && position < input.size() && input[position] == '\n') {
                        ++position;
                        skip_line_feed_ = false;
                    }
                    return sse_parse_result(position, sse_event(event_type_.empty() ? sse_default_event_type : std::string_view(event_type_), data_, last_event_id_));
                }
                continue;
            }
            // A line without a colon names a field with an empty value.
            if (!end_line()) {
                fail();
                return sse_parse_result(position, sse_parse_failure(sse_parse_error::event_limit_exceeded));
            }
            continue;
        }
        const auto stop = field_ == field_kind::id ? rest.find_first_of("\r\n\0", 0, 3) : rest.find_first_of("\r\n");
        const bool ignored_id = stop != std::string_view::npos && rest[stop] == '\0';
        const auto bytes = rest.substr(0, stop);
        // Enforce the same prefix budget even if the NUL arrives in this call.
        if (phase_ == line_phase::value && (ignored_id ? event_limit_.addition_exceeds(buffered_bytes(), bytes.size()) : !append_value(bytes))) {
            // The accepted prefix and the first byte beyond the limit count
            // as consumed, regardless of where the caller split the field.
            position += event_limit_.read_ceiling() - buffered_bytes() + 1;
            fail();
            return sse_parse_result(position, sse_parse_failure(sse_parse_error::event_limit_exceeded));
        }
        if (stop == std::string_view::npos) {
            return sse_parse_result(input.size(), decode_need_input{});
        }
        position += stop + 1;
        if (ignored_id) {
            http_clear_string_retaining_small(value_);
            field_ = field_kind::ignored;
            continue;
        }
        skip_line_feed_ = rest[stop] == '\r';
        if (phase_ == line_phase::comment) {
            reset_line();
        } else if (!end_line()) {
            fail();
            return sse_parse_result(position, sse_parse_failure(sse_parse_error::event_limit_exceeded));
        }
    }
    return sse_parse_result(position, decode_need_input{});
} catch (...) {
    // A failed call cannot report which bytes the parser already consumed.
    if (state_ == decoder_state::active) {
        fail();
    }
    throw;
}

void sse_parser::finish_input() noexcept {
    if (state_ != decoder_state::active) {
        return;
    }
    release_event_buffers();
    reset_line();
    http_clear_string_retaining_small(data_);
    http_clear_string_retaining_small(event_type_);
    http_clear_string_retaining_small(last_event_id_buffer_);
    event_id_pending_ = false;
    state_ = decoder_state::finished;
}

void sse_parser::reset() noexcept {
    event_published_ = false;
    event_id_pending_ = false;
    reset_line();
    http_clear_string_retaining_small(data_);
    http_clear_string_retaining_small(event_type_);
    http_clear_string_retaining_small(last_event_id_buffer_);
    http_clear_string_retaining_small(last_event_id_);
    reconnection_time_.reset();
    skip_line_feed_ = false;
    bom_matched_ = 0;
    bom_settled_ = false;
    state_ = decoder_state::active;
}

std::size_t sse_parser::buffered_bytes() const noexcept {
    return data_.size() + event_type_.size() + value_.size();
}

void sse_parser::append_name(std::string_view bytes) noexcept {
    if (name_overflow_ || bytes.size() > name_.size() - name_size_) {
        name_overflow_ = name_overflow_ || !bytes.empty();
        return;
    }
    bytes.copy(name_.data() + name_size_, bytes.size());
    name_size_ = static_cast<std::uint8_t>(name_size_ + bytes.size());
}

void sse_parser::classify_field() noexcept {
    const std::string_view name(name_.data(), name_overflow_ ? 0 : name_size_);
    field_ = name == "data"
        ? field_kind::data
        : name == "event"
        ? field_kind::event
        : name == "id"
        ? field_kind::id
        : name == "retry"
        ? field_kind::retry
        : field_kind::ignored;
}

bool sse_parser::append_value(std::string_view bytes) {
    if (field_ == field_kind::retry) {
        // Only ASCII digits make a valid reconnection time; a value beyond
        // the duration range saturates.
        constexpr auto max_retry = static_cast<std::uint64_t>((std::numeric_limits<std::chrono::milliseconds::rep>::max)());
        for (const char byte : bytes) {
            if (byte < '0' || byte > '9') {
                retry_valid_ = false;
                break;
            }
            retry_digits_ = true;
            retry_value_ = accumulate_decimal_digit(retry_value_, static_cast<unsigned>(byte - '0'), max_retry);
        }
        return true;
    }
    if (field_ == field_kind::ignored || bytes.empty()) {
        return true;
    }
    if (event_limit_.addition_exceeds(buffered_bytes(), bytes.size())) {
        return false;
    }
    (field_ == field_kind::data ? data_ : value_).append(bytes);
    return true;
}

bool sse_parser::end_line() {
    switch (field_) {
        case field_kind::data:
            if (event_limit_.addition_exceeds(buffered_bytes(), 1)) {
                return false;
            }
            data_.push_back('\n');
            break;
        case field_kind::event:
        case field_kind::id: {
            const bool is_id = field_ == field_kind::id;
            if (!replace_ill_formed_utf8(value_, event_limit_.read_ceiling() - data_.size() - event_type_.size())) {
                return false;
            }
            (is_id ? last_event_id_buffer_ : event_type_).swap(value_);
            event_id_pending_ = event_id_pending_ || is_id;
            break;
        }
        case field_kind::retry:
            if (retry_digits_ && retry_valid_) {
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
    if (!replace_ill_formed_utf8(data_, event_limit_.read_ceiling() - event_type_.size())) {
        return false;
    }
    if (std::exchange(event_id_pending_, false)) {
        last_event_id_.swap(last_event_id_buffer_);
        http_clear_string_retaining_small(last_event_id_buffer_);
    }
    if (data_.empty()) {
        http_clear_string_retaining_small(event_type_);
        return true;
    }
    data_.pop_back();
    event_published_ = true;
    return true;
}

void sse_parser::reset_line() noexcept {
    phase_ = line_phase::name;
    field_ = field_kind::ignored;
    name_size_ = 0;
    name_overflow_ = false;
    http_clear_string_retaining_small(value_);
    retry_value_ = 0;
    retry_digits_ = false;
    retry_valid_ = true;
}

void sse_parser::release_event_buffers() noexcept {
    if (std::exchange(event_published_, false)) {
        http_clear_string_retaining_small(data_);
        http_clear_string_retaining_small(event_type_);
    }
}

void sse_parser::fail() noexcept {
    reset_line();
    http_clear_string_retaining_small(data_);
    http_clear_string_retaining_small(event_type_);
    http_clear_string_retaining_small(last_event_id_buffer_);
    event_id_pending_ = false;
    state_ = decoder_state::failed;
}

void append_sse_message(std::string& output, const sse_message& message) {
    validate_sse_line_value(message.event_.view(), false);
    if (message.id_.has_value()) {
        validate_sse_line_value(message.id_->view(), true);
    }
    if (message.retry_.has_value() && message.retry_->count() < 0) {
        throw std::invalid_argument("SSE retry delay must not be negative");
    }
    const auto [data_lines, data_bytes] = message.data_.has_value() ? validate_and_measure_sse_data(message.data_->view()) : sse_data_size{};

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
        add_size(data_bytes);
        if (data_lines > (output.max_size() - total_size) / 7U) {
            throw std::length_error("SSE frame exceeds string capacity");
        }
        total_size += data_lines * 7U;
    }
    if (total_size > output.max_size() - output.size()) {
        throw std::length_error("SSE frame exceeds string capacity");
    }

    const sse_output_text event(message.event_.view(), output);
    const sse_output_text id(message.id_ ? message.id_->view() : std::string_view{}, output);
    const sse_output_text data(message.data_ ? message.data_->view() : std::string_view{}, output);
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
            append_sse_data_lines(data, output);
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

}  // namespace ruvia
