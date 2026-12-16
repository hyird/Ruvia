#include "ruvia/http_multipart.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

// The MIME entity grammar multipart bodies are validated against (RFC 2045
// sections 5.1 and 5.3): which characters form a token, what a field name, field
// body, parameter and media type may contain, and the duplicate-parameter guard
// a media type needs.
#include "http_field_text.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_io_buffer.h"

namespace ruvia::detail {

namespace {

[[nodiscard]] inline bool http_valid_mime_field_name(std::string_view value) noexcept {
    if (value.empty()) {
        return false;
    }
    return std::ranges::all_of(value, [](char byte) {
        const auto character = static_cast<unsigned char>(byte);
        return character >= 33 && character <= 126 && byte != ':';
    });
}

class http_mime_parameter_names final {
public:
    [[nodiscard]] bool record(std::string_view name) noexcept {
        for (std::size_t index = 0; index < size_; ++index) {
            const auto& previous = names_[index];
            if (http_ascii_equals_ignore_case({previous.data_, previous.size_}, name)) {
                return false;
            }
        }
        // Parameter-heavy input is hostile in practice. A fixed bound keeps
        // duplicate detection allocation-free and its worst-case work constant.
        if (size_ == names_.size()) {
            return false;
        }
        names_[size_++] = {name.data(), name.size()};
        return true;
    }

private:
    // Only the occupied prefix is initialized, even for a one-parameter part.
    struct name_ref final {
        const char* data_;
        std::size_t size_;
    };
    std::array<name_ref, 64> names_;
    std::size_t size_ = 0;
};

// MIME structured part fields allow RFC 822 spacing and comments between
// lexical tokens. The enclosing HTTP Content-Type uses different syntax.
[[nodiscard]] bool http_consume_mime_spacing(std::string_view& input) noexcept {
    while (!input.empty()) {
        const auto byte = input.front();
        if (is_http_ows_char(byte)) {
            input.remove_prefix(1);
        } else if (byte == '(') {
            input.remove_prefix(1);
            std::size_t depth = 1;
            while (depth != 0) {
                if (input.empty()) {
                    return false;
                }
                const auto comment_byte = input.front();
                input.remove_prefix(1);
                if (comment_byte == '\\') {
                    if (input.empty()) {
                        return false;
                    }
                    input.remove_prefix(1);
                } else if (comment_byte == '(') {
                    ++depth;
                } else if (comment_byte == ')') {
                    --depth;
                }
            }
        } else {
            break;
        }
    }
    return true;
}

[[nodiscard]] std::string_view http_consume_mime_token(std::string_view& input) noexcept {
    const auto original = input;
    for (;;) {
        input.remove_prefix(http_token_prefix_size(input));
        // RFC 2045 §5.1 permits two token bytes that HTTP tchar excludes.
        if (input.empty() || (input.front() != '{' && input.front() != '}')) {
            return original.substr(0, original.size() - input.size());
        }
        input.remove_prefix(1);
    }
}

[[nodiscard]] bool http_consume_mime_separator(std::string_view& input, char separator) noexcept {
    if (input.empty() || input.front() != separator) {
        return false;
    }
    input.remove_prefix(1);
    return http_consume_mime_spacing(input);
}

struct mime_parameter_value final {
    std::string_view text_;
    std::size_t decoded_size_{0};
};

template <typename visitor_type>
[[nodiscard]] bool http_visit_mime_parameters(std::string_view input, visitor_type&& visit) noexcept {
    http_mime_parameter_names parameter_names;
    while (http_consume_mime_spacing(input)) {
        if (input.empty()) {
            return true;
        }
        if (!http_consume_mime_separator(input, ';')) {
            return false;
        }
        const auto name = http_consume_mime_token(input);
        if (name.empty() || !parameter_names.record(name) || !http_consume_mime_spacing(input) || !http_consume_mime_separator(input, '=')) {
            return false;
        }
        mime_parameter_value value;
        if (input.starts_with('"')) {
            http_quoted_string_cursor quoted(input);
            unsigned char byte = 0;
            while (quoted.next(byte)) {
                ++value.decoded_size_;
            }
            if (!quoted.closed()) {
                return false;
            }
            value.text_ = input.substr(1, quoted.consumed() - 2);
            input.remove_prefix(quoted.consumed());
        } else {
            value.text_ = http_consume_mime_token(input);
            if (value.text_.empty()) {
                return false;
            }
            value.decoded_size_ = value.text_.size();
        }
        visit(name, value);
    }
    return false;
}

[[nodiscard]] bool http_valid_mime_media_type(std::string_view value) noexcept {
    if (!http_consume_mime_spacing(value)) {
        return false;
    }
    const auto type = http_consume_mime_token(value);
    if (type.empty() || type == "*" || !http_consume_mime_spacing(value) || !http_consume_mime_separator(value, '/')) {
        return false;
    }
    const auto subtype = http_consume_mime_token(value);
    return !subtype.empty() && subtype != "*" && http_visit_mime_parameters(value, [](std::string_view, const mime_parameter_value&) noexcept {});
}

constexpr std::size_t max_multipart_preamble_bytes = std::size_t{64} * 1024;
constexpr std::size_t max_multipart_delimiter_line_bytes = std::size_t{64} * 1024;

enum class http_multipart_delimiter_kind : std::uint8_t {
    no_match,
    invalid,
    need_input,
    too_large,
    part,
    close,
};

// payload_bytes_ excludes any pending delimiter, including its leading CRLF
// (RFC 2046 §5.1.1). end_ is the first byte after a complete delimiter line.
struct http_multipart_delimiter_result final {
    http_multipart_delimiter_kind kind_{http_multipart_delimiter_kind::no_match};
    std::size_t payload_bytes_{0};
    std::size_t end_{0};
};

enum class http_multipart_delimiter_search : std::uint8_t {
    preamble,
    body_start,
    body_continuation,
};

struct http_multipart_scan_state final {
    http_multipart_delimiter_search search_;
    bool input_finished_;
    std::size_t& search_offset_;
    std::size_t& padding_offset_;

    [[nodiscard]] http_multipart_delimiter_result find(std::string_view input, const multipart_boundary& boundary) const noexcept {
        using kind = http_multipart_delimiter_kind;
        constexpr std::string_view prefix = "\r\n--";
        const bool preamble = search_ == http_multipart_delimiter_search::preamble;
        const auto candidates = preamble ? input.substr(0, max_multipart_preamble_bytes + prefix.size()) : input;
        // A part may end at its header block: the preceding CRLF was already consumed.
        bool initial = search_ != http_multipart_delimiter_search::body_continuation && search_offset_ == 0 && input.starts_with('-');
        auto cursor = search_offset_;
        for (;;) {
            const auto offset = initial ? 0 : candidates.find(prefix, cursor);
            if (offset == std::string_view::npos) {
                break;
            }
            const auto start = initial ? 0 : offset + 2;
            const auto line = input.substr(start);
            const auto [result, bytes] = match_line(line, boundary.value());
            // Only body parts reserve the dash-boundary at the start of a line.
            if (result == kind::no_match || (preamble && result == kind::invalid)) {
                padding_offset_ = 0;
                initial = false;
                cursor = start;
                continue;
            }
            search_offset_ = offset;
            if (result == kind::need_input) {
                const bool oversized = preamble ? line.size() > max_multipart_delimiter_line_bytes : input.size() - offset > max_multipart_delimiter_line_bytes + 2;
                return {oversized ? kind::too_large : result, offset};
            }
            if (bytes > max_multipart_delimiter_line_bytes) {
                return {kind::too_large, offset};
            }
            return {result, offset, start + bytes};
        }

        constexpr auto overlap = prefix.size() - 1;
        search_offset_ = input.size() > overlap ? input.size() - overlap : 0;
        if (!preamble) {
            const auto keep_tail = boundary.value().size() + 8;
            const auto available = !input_finished_ && input.size() > keep_tail ? input.size() - keep_tail : 0;
            return {kind::need_input, available};
        }
        // A split separator is not part of the preamble quota.
        if (!input_finished_ && input.size() > max_multipart_preamble_bytes) {
            for (auto size = overlap; size != 0; --size) {
                if (input.ends_with(prefix.substr(0, size))) {
                    return {kind::need_input, input.size() - size};
                }
            }
        }
        return {kind::need_input, input.size()};
    }

private:
    struct delimiter_line final {
        http_multipart_delimiter_kind kind_;
        std::size_t bytes_{0};
    };

    // The padding cursor is relative to "--" and survives consumption of the
    // preceding payload. Once nonzero, the complete marker is already known.
    [[nodiscard]] delimiter_line match_line(std::string_view line, std::string_view boundary) const noexcept {
        using kind = http_multipart_delimiter_kind;
        const auto incomplete = input_finished_ ? kind::no_match : kind::need_input;
        if (padding_offset_ == 0) {
            if (line.size() == 1) {
                return {incomplete};
            }
            if (line[1] != '-') {
                return {kind::no_match};
            }
            const auto suffix = line.substr(2);
            if (suffix.size() < boundary.size()) {
                return {boundary.starts_with(suffix) ? incomplete : kind::no_match};
            }
            if (!suffix.starts_with(boundary)) {
                return {kind::no_match};
            }
        }
        const auto marker_size = boundary.size() + 2;
        const bool close = line.size() > marker_size && line[marker_size] == '-';
        if (close) {
            if (line.size() == marker_size + 1) {
                return {incomplete};
            }
            if (line[marker_size + 1] != '-') {
                return {kind::invalid};
            }
        }
        auto cursor = (std::max)(padding_offset_, marker_size + (close ? 2U : 0U));
        while (cursor < line.size() && is_http_ows_char(line[cursor])) {
            ++cursor;
        }
        padding_offset_ = cursor;
        // Only the closing delimiter may end exactly at the enclosing body's EOF.
        if (cursor == line.size()) {
            return {close && input_finished_ ? kind::close : incomplete, cursor};
        }
        if (line[cursor] != '\r') {
            return {kind::invalid};
        }
        if (cursor + 1 == line.size()) {
            return {incomplete};
        }
        if (line[cursor + 1] != '\n') {
            return {kind::invalid};
        }
        return {close ? kind::close : kind::part, cursor + 2};
    }
};

struct mime_field final {
    std::string_view name_;
    std::string_view value_;
    std::size_t first_line_size_;

    [[nodiscard]] bool folded() const noexcept {
        return first_line_size_ != value_.size();
    }

    [[nodiscard]] std::string_view text(std::string& scratch) const {
        if (!folded()) {
            return http_trim_ows(value_);
        }
        // read_mime_field proved every CRLF continues this value. MIME
        // removes only the CRLF, retaining the following whitespace.
        scratch.clear();
        scratch.reserve(value_.size() - 2);
        std::size_t begin = 0;
        for (auto end = first_line_size_; end != std::string_view::npos; end = value_.find('\r', begin)) {
            scratch.append(value_.substr(begin, end - begin));
            begin = end + 2;
        }
        scratch.append(value_.substr(begin));
        return http_trim_ows(scratch);
    }
};

// Validate physical lines as they are consumed. Unknown fields participate in
// the wire limits and folding rules but never need a contiguous unfolded copy.
[[nodiscard]] std::optional<mime_field> read_mime_field(std::string_view& headers) noexcept {
    const auto colon = headers.find(':');
    if (colon == std::string_view::npos || !http_valid_mime_field_name(headers.substr(0, colon))) {
        return std::nullopt;
    }
    const auto name = headers.substr(0, colon);
    headers.remove_prefix(colon + 1);
    const auto value = headers;
    const auto first_line_size = http_field_value_prefix_size(headers);
    headers.remove_prefix(first_line_size);
    auto size = first_line_size;
    while (!headers.empty()) {
        if (!headers.starts_with("\r\n")) {
            return std::nullopt;
        }
        headers.remove_prefix(2);
        if (headers.empty() || !is_http_ows_char(headers.front())) {
            break;
        }
        const auto continuation_size = http_field_value_prefix_size(headers);
        headers.remove_prefix(continuation_size);
        size += 2 + continuation_size;
    }
    return mime_field{name, value.substr(0, size), first_line_size};
}

struct multipart_disposition final {
    mime_parameter_value name_;
    std::optional<mime_parameter_value> filename_;
};

[[nodiscard]] tl::expected<multipart_disposition, multipart_parse_error> parse_multipart_disposition(std::string_view disposition) noexcept {
    if (!http_consume_mime_spacing(disposition) || !http_ascii_equals_ignore_case(http_consume_mime_token(disposition), "form-data")) {
        return tl::unexpected(multipart_parse_error::invalid_content_disposition);
    }

    std::optional<mime_parameter_value> name;
    std::optional<mime_parameter_value> filename;
    const bool valid = http_visit_mime_parameters(disposition, [&](std::string_view key, const mime_parameter_value& value) noexcept {
        // RFC 7578 section 4.2 forbids senders to use filename*; recipients get no
        // reject rule, so it falls through with the other unknown parameters.
        if (http_ascii_equals_ignore_case(key, "name")) {
            name = value;
        } else if (http_ascii_equals_ignore_case(key, "filename")) {
            filename = value;
        }
    });
    if (!valid) {
        return tl::unexpected(multipart_parse_error::invalid_content_disposition);
    }
    if (!name) {
        return tl::unexpected(multipart_parse_error::missing_field_name);
    }

    return multipart_disposition{*name, filename};
}

}  // namespace

struct multipart_part_access final {
    using text_storage_type = multipart_part::text_storage_type;

    [[nodiscard]] static multipart_part take(text_storage_type& name, text_storage_type& filename, text_storage_type& content_type, const multipart_stream_part& part) noexcept {
        return multipart_part(std::exchange(name, std::string_view{}), std::exchange(filename, std::string_view{}), std::exchange(content_type, std::string_view{}), part.body(), part.has_filename());
    }
};

struct multipart_stream_part_access final {
    [[nodiscard]] static constexpr multipart_stream_part make(std::string_view name, std::string_view filename, std::string_view content_type_value, std::string_view body, multipart_chunk_phase phase, bool filename_present) noexcept {
        return multipart_stream_part(name, filename, content_type_value, body, phase, filename_present);
    }

    template <http_temporary_owning_char_string name_type>
    static multipart_stream_part make(name_type&&, std::string_view, std::string_view, std::string_view, multipart_chunk_phase, bool) = delete;

    template <http_temporary_owning_char_string filename_type>
    static multipart_stream_part make(std::string_view, filename_type&&, std::string_view, std::string_view, multipart_chunk_phase, bool) = delete;

    template <http_temporary_owning_char_string content_type>
    static multipart_stream_part make(std::string_view, std::string_view, content_type&&, std::string_view, multipart_chunk_phase, bool) = delete;

    template <http_temporary_owning_char_string body_type>
    static multipart_stream_part make(std::string_view, std::string_view, std::string_view, body_type&&, multipart_chunk_phase, bool) = delete;
};

}  // namespace ruvia::detail

namespace ruvia {

namespace {

[[nodiscard]] std::optional<multipart_boundary> consume_multipart_boundary(std::string_view& input) noexcept {
    if (!input.starts_with('"')) {
        return multipart_boundary::try_parse(detail::consume_http_parameter_value(input));
    }
    std::array<char, 70> decoded;
    std::size_t size = 0;
    http_quoted_string_cursor cursor(input);
    unsigned char byte = 0;
    while (cursor.next(byte)) {
        if (size >= decoded.size()) {
            return std::nullopt;
        }
        decoded[size++] = static_cast<char>(byte);
    }
    if (!cursor.closed()) {
        return std::nullopt;
    }
    input.remove_prefix(cursor.consumed());
    return multipart_boundary::try_parse({decoded.data(), size});
}

}  // namespace

http_protocol_error make_http_protocol_error(multipart_boundary_error error) noexcept {
    switch (error) {
        case multipart_boundary_error::not_form_data:
            return http_protocol_error(http_status::unsupported_media_type, static_text{"unsupported_media_type"}, "request body must be multipart/form-data");
        case multipart_boundary_error::invalid_boundary:
            break;
    }
    return http_protocol_error(http_status::bad_request, static_text{"multipart_invalid_boundary"}, "invalid multipart boundary");
}

tl::expected<multipart_boundary, multipart_boundary_error> parse_multipart_boundary(std::string_view content_type_value) noexcept {
    const auto [type, suffix] = detail::split_http_field_parameters(content_type_value);
    if (!http_ascii_equals_ignore_case(type, "multipart/form-data")) {
        return tl::unexpected(multipart_boundary_error::not_form_data);
    }
    std::optional<multipart_boundary> boundary;
    detail::http_mime_parameter_names parameter_names;
    const bool valid = detail::consume_http_parameters(suffix, [&](std::string_view key, std::string_view& remaining) noexcept {
        if (!parameter_names.record(key)) {
            return false;
        }
        if (!http_ascii_equals_ignore_case(key, "boundary")) {
            return !detail::consume_http_parameter_value(remaining).empty();
        }
        boundary = consume_multipart_boundary(remaining);
        return boundary.has_value();
    });
    if (!valid || !boundary) {
        return tl::unexpected(multipart_boundary_error::invalid_boundary);
    }
    return std::move(*boundary);
}

namespace {

constexpr std::size_t max_multipart_header_bytes = std::size_t{64} * 1024;

using multipart_text = detail::multipart_part_access::text_storage_type;

// Construct the active alternative directly. On a throwing string copy,
// libstdc++ 16 can otherwise visit variant_npos during constructor unwinding.
[[nodiscard]] multipart_text copy_multipart_text(const multipart_text& storage) {
    if (const auto* owned = std::get_if<std::string>(&storage)) {
        return *owned;
    }
    return std::get<std::string_view>(storage);
}

std::string& emplace_owned_multipart_text(multipart_text& storage, std::size_t size) {
    if (auto* owned = std::get_if<std::string>(&storage)) {
        if (size <= http_retained_string_bytes) {
            http_clear_string_retaining_small(*owned);
        } else {
            owned->clear();
        }
        return *owned;
    }
    return storage.emplace<std::string>();
}

void store_multipart_parameter(multipart_text& storage, const detail::mime_parameter_value& value, bool may_borrow) {
    const auto text = value.text_;
    if (text.empty()) {
        storage = std::string_view{};
        return;
    }
    const bool escaped = value.decoded_size_ != text.size();
    if (!escaped && may_borrow) {
        storage = text;
        return;
    }
    auto& owned = emplace_owned_multipart_text(storage, value.decoded_size_);
    if (!escaped) {
        owned.assign(text);
        return;
    }
    // The quoted-string cursor validated each pair. Copy runs without
    // revalidating them or growing the string one byte at a time.
    owned.reserve(value.decoded_size_);
    auto remaining = text;
    for (auto escape = remaining.find('\\'); escape != std::string_view::npos; escape = remaining.find('\\')) {
        owned.append(remaining.substr(0, escape));
        owned.push_back(remaining[escape + 1]);
        remaining.remove_prefix(escape + 2);
    }
    owned.append(remaining);
}

}  // namespace

http_protocol_error make_http_protocol_error(multipart_parse_error error) noexcept {
    switch (error) {
        case multipart_parse_error::incomplete_body:
            return http_protocol_error(http_status::bad_request, static_text{"multipart_incomplete_body"}, "incomplete multipart body");
        case multipart_parse_error::invalid_delimiter:
            return http_protocol_error(http_status::bad_request, static_text{"multipart_invalid_delimiter"}, "invalid multipart delimiter");
        case multipart_parse_error::preamble_too_large:
            return http_protocol_error(http_status::content_too_large, static_text{"multipart_preamble_too_large"}, "multipart preamble exceeds limit");
        case multipart_parse_error::part_headers_too_large:
            return http_protocol_error(http_status::content_too_large, static_text{"multipart_part_headers_too_large"}, "multipart part headers exceed limit");
        case multipart_parse_error::invalid_part_headers:
            return http_protocol_error(http_status::bad_request, static_text{"multipart_invalid_part_headers"}, "invalid multipart part headers");
        case multipart_parse_error::invalid_content_disposition:
            return http_protocol_error(http_status::bad_request, static_text{"multipart_invalid_content_disposition"}, "invalid multipart content disposition");
        case multipart_parse_error::missing_field_name:
            return http_protocol_error(http_status::bad_request, static_text{"multipart_missing_field_name"}, "invalid multipart field name");
        case multipart_parse_error::delimiter_line_too_large:
            return http_protocol_error(http_status::content_too_large, static_text{"multipart_delimiter_line_too_large"}, "multipart delimiter line exceeds limit");
        case multipart_parse_error::too_many_parts:
            return http_protocol_error(http_status::content_too_large, static_text{"multipart_too_many_parts"}, "multipart part count exceeds limit");
        case multipart_parse_error::metadata_too_large:
            return http_protocol_error(http_status::content_too_large, static_text{"multipart_metadata_too_large"}, "multipart metadata exceeds limit");
    }
    return http_protocol_error(http_status::bad_request, static_text{"multipart_invalid_body"}, "invalid multipart body");
}

multipart_part::multipart_part(const multipart_part& other) :
    name_(copy_multipart_text(other.name_)),
    filename_(copy_multipart_text(other.filename_)),
    content_type_(copy_multipart_text(other.content_type_)),
    body_(other.body_),
    filename_present_(other.filename_present_) {}

multipart_part& multipart_part::operator=(const multipart_part& other) {
    if (this != &other) {
        *this = multipart_part(other);
    }
    return *this;
}

multipart_parser::multipart_parser(multipart_parse_options options) :
    multipart_parser(options, std::nullopt) {}

multipart_parser::multipart_parser(const multipart_parse_options& options, std::optional<std::string_view> complete_body) :
    boundary_(options.boundary_),
    max_parts_(options.max_parts_),
    max_metadata_bytes_(options.max_metadata_bytes_),
    remaining_parts_(options.max_parts_),
    remaining_metadata_bytes_(options.max_metadata_bytes_),
    input_eof_(complete_body.has_value()) {
    if (max_parts_ == 0 || max_metadata_bytes_ == 0) {
        throw std::invalid_argument("multipart parser budgets must be positive");
    }
    if (complete_body) {
        input_ = *complete_body;
    } else {
        input_.emplace<http_io_buffer>();
    }
}

multipart_body_parse_result parse_multipart_body(std::string_view body, multipart_parse_options options) {
    multipart_parser parser(options, body);
    std::vector<multipart_part> parts;
    for (;;) {
        auto result_value = parser.poll();
        if (const auto* part = result_value.get_if<multipart_stream_part>()) {
            parts.push_back(detail::multipart_part_access::take(parser.current_name_, parser.current_filename_, parser.current_content_type_, *part));
            continue;
        }
        if (result_value.holds<decode_complete>()) {
            return multipart_body_parse_result(std::move(parts));
        }
        if (const auto* failure = result_value.get_if<multipart_parse_failure>()) {
            return tl::unexpected(failure->error());
        }
        return tl::unexpected(multipart_parse_error::incomplete_body);
    }
}

std::string_view multipart_parser::buffer_view() const noexcept {
    if (const auto* borrowed = std::get_if<std::string_view>(&input_)) {
        return *borrowed;
    }
    return std::get<http_io_buffer>(input_).view();
}

void multipart_parser::consume(std::size_t bytes_value) noexcept {
    if (auto* borrowed = std::get_if<std::string_view>(&input_)) {
        borrowed->remove_prefix(bytes_value);
    } else {
        std::get<http_io_buffer>(input_).consume(bytes_value);
    }
    header_scan_offset_ = header_scan_offset_ >= bytes_value ? header_scan_offset_ - bytes_value : 0;
    delimiter_scan_offset_ = delimiter_scan_offset_ >= bytes_value ? delimiter_scan_offset_ - bytes_value : 0;
}

void multipart_parser::reset_scan_cursors() noexcept {
    header_scan_offset_ = 0;
    delimiter_scan_offset_ = 0;
    delimiter_padding_offset_ = 0;
}

void multipart_parser::compact_pending() {
    if (pending_erase_bytes_ == 0) {
        return;
    }
    consume(pending_erase_bytes_);
    pending_erase_bytes_ = 0;
}

void multipart_parser::feed(std::string_view chunk) {
    auto* owned = std::get_if<http_io_buffer>(&input_);
    if (owned == nullptr || input_eof_ || state() != codec_state::active) {
        throw std::logic_error("multipart parser cannot accept input in a terminal state");
    }
    // consume() only advances the window. append() still accepts a view of
    // the retired part and preserves its bytes if allocation fails.
    compact_pending();
    owned->append(chunk);
}

void multipart_parser::finish_input() noexcept {
    input_eof_ = true;
}

codec_state multipart_parser::state() const noexcept {
    if (const auto* progress = std::get_if<progress_state_type>(&state_)) {
        return *progress == progress_state_type::done ? codec_state::finished : codec_state::active;
    }
    return codec_state::failed;
}

void multipart_parser::release_body_buffers() noexcept {
    if (auto* owned = std::get_if<http_io_buffer>(&input_)) {
        owned->clear_retaining_small();
    }
    current_name_ = std::string_view{};
    current_filename_ = std::string_view{};
    current_content_type_ = std::string_view{};
    http_clear_string_retaining_small(current_headers_);
    pending_erase_bytes_ = 0;
}

void multipart_parser::reset() noexcept {
    release_body_buffers();
    state_ = progress_state_type::boundary;
    remaining_parts_ = max_parts_;
    remaining_metadata_bytes_ = max_metadata_bytes_;
    reset_scan_cursors();
    input_eof_ = false;
    next_chunk_is_first_ = false;
    has_current_filename_ = false;
}

multipart_poll_result multipart_parser::fail(multipart_parse_error error) noexcept {
    state_ = error;
    release_body_buffers();
    return multipart_poll_result(0, multipart_parse_failure(error));
}

multipart_poll_result multipart_parser::poll() & {
    if (const auto* error = std::get_if<multipart_parse_error>(&state_)) {
        return multipart_poll_result(0, multipart_parse_failure(*error));
    }
    compact_pending();
    for (;;) {
        switch (const auto progress = std::get<0>(state_); progress) {
            case progress_state_type::boundary:
            case progress_state_type::headers: {
                const auto step = progress == progress_state_type::boundary ? consume_boundary() : consume_headers();
                if (const auto* error = std::get_if<multipart_parse_error>(&step)) {
                    return fail(*error);
                }
                if (std::get<step_progress_type>(step) == step_progress_type::need_input) {
                    if (input_eof_) {
                        return fail(multipart_parse_error::incomplete_body);
                    }
                    return multipart_poll_result(0, decode_need_input{});
                }
                break;
            }
            case progress_state_type::body: {
                auto result_value = read_body_chunk();
                if (result_value.holds<decode_need_input>() && input_eof_) {
                    return fail(multipart_parse_error::incomplete_body);
                }
                return result_value;
            }
            case progress_state_type::done:
                release_body_buffers();
                return multipart_poll_result(0, decode_complete{});
        }
    }
}

multipart_parser::step_result_type multipart_parser::consume_boundary() {
    using delimiter_kind = detail::http_multipart_delimiter_kind;
    const auto buffer = buffer_view();
    // Only the opening delimiter has a preamble. read_body_chunk consumes
    // every subsequent delimiter together with the preceding part.
    const detail::http_multipart_scan_state scan{
        .search_ = detail::http_multipart_delimiter_search::preamble,
        .input_finished_ = input_eof_,
        .search_offset_ = delimiter_scan_offset_,
        .padding_offset_ = delimiter_padding_offset_,
    };
    const auto delimiter = scan.find(buffer, boundary_);
    if (delimiter.kind_ == delimiter_kind::need_input) {
        if (delimiter.payload_bytes_ > detail::max_multipart_preamble_bytes) {
            return multipart_parse_error::preamble_too_large;
        }
        return step_progress_type::need_input;
    }
    if (delimiter.kind_ == delimiter_kind::too_large) {
        return multipart_parse_error::delimiter_line_too_large;
    }
    consume(delimiter.end_);
    reset_scan_cursors();
    state_ = delimiter.kind_ == delimiter_kind::part ? progress_state_type::headers : progress_state_type::done;
    return step_progress_type::continue_;
}

multipart_parser::step_result_type multipart_parser::consume_headers() {
    const auto buffer = buffer_view();
    // The terminating CRLF CRLF must fit inside the wire budget.
    const auto headers_end = buffer.substr(0, max_multipart_header_bytes).find("\r\n\r\n", header_scan_offset_);
    if (headers_end == std::string_view::npos) {
        header_scan_offset_ = buffer.size() > 3 ? buffer.size() - 3 : 0;
        if (buffer.size() > max_multipart_header_bytes) {
            return multipart_parse_error::part_headers_too_large;
        }
        return step_progress_type::need_input;
    }

    if (remaining_parts_ == 0) {
        return multipart_parse_error::too_many_parts;
    }
    if (headers_end + 4 > remaining_metadata_bytes_) {
        return multipart_parse_error::metadata_too_large;
    }
    auto headers = buffer.substr(0, headers_end);
    std::optional<detail::mime_field> disposition;
    std::optional<std::string_view> content_type;
    bool folded_type = false;
    bool unfolded = false;
    while (!headers.empty()) {
        const auto field = detail::read_mime_field(headers);
        if (!field) {
            return multipart_parse_error::invalid_part_headers;
        }
        unfolded |= field->folded();
        if (http_ascii_equals_ignore_case(field->name_, "Content-Disposition")) {
            if (disposition) {
                return multipart_parse_error::invalid_content_disposition;
            }
            disposition = *field;
        } else if (http_ascii_equals_ignore_case(field->name_, "Content-Type")) {
            if (content_type) {
                return multipart_parse_error::invalid_part_headers;
            }
            folded_type = field->folded();
            content_type = field->text(current_headers_);
            if (!detail::http_valid_mime_media_type(*content_type)) {
                return multipart_parse_error::invalid_part_headers;
            }
        }
    }
    if (!disposition) {
        return multipart_parse_error::invalid_content_disposition;
    }

    // Retire the Content-Type view before unfolding Content-Disposition into
    // the same scratch. A folded block never lends metadata to the result.
    const bool borrowed_headers = std::holds_alternative<std::string_view>(input_) && !unfolded;
    if (!content_type || borrowed_headers) {
        current_content_type_ = content_type.value_or(std::string_view{});
    } else if (folded_type && content_type->size() > http_retained_string_bytes) {
        // Transfer the large unfolded value instead of copying it just to
        // discard the scratch allocation. Keep small scratch reusable.
        if (content_type->size() != current_headers_.size()) {
            current_headers_.assign(*content_type);
        }
        current_content_type_ = std::exchange(current_headers_, {});
    } else {
        emplace_owned_multipart_text(current_content_type_, content_type->size()).assign(*content_type);
    }
    const auto fields = detail::parse_multipart_disposition(disposition->text(current_headers_));
    if (!fields) {
        return fields.error();
    }
    store_multipart_parameter(current_name_, fields->name_, borrowed_headers);
    has_current_filename_ = fields->filename_.has_value();
    if (fields->filename_) {
        store_multipart_parameter(current_filename_, *fields->filename_, borrowed_headers);
    } else {
        current_filename_ = std::string_view{};
    }
    if (unfolded) {
        http_clear_string_retaining_small(current_headers_);
    }
    --remaining_parts_;
    remaining_metadata_bytes_ -= headers_end + 4;
    consume(headers_end + 4);
    reset_scan_cursors();
    next_chunk_is_first_ = true;
    state_ = progress_state_type::body;
    return step_progress_type::continue_;
}

multipart_stream_part multipart_parser::make_part(std::string_view body, bool part_end) {
    const auto phase = next_chunk_is_first_ ? (part_end ? multipart_chunk_phase::complete : multipart_chunk_phase::first) : (part_end ? multipart_chunk_phase::last : multipart_chunk_phase::middle);
    auto part = detail::multipart_stream_part_access::make(multipart_part::view_text(current_name_), multipart_part::view_text(current_filename_), multipart_part::view_text(current_content_type_), body, phase, has_current_filename_);
    next_chunk_is_first_ = false;
    return part;
}

multipart_poll_result multipart_parser::read_body_chunk() {
    const auto buffer = buffer_view();
    const detail::http_multipart_scan_state scan{
        .search_ = next_chunk_is_first_ ? detail::http_multipart_delimiter_search::body_start : detail::http_multipart_delimiter_search::body_continuation,
        .input_finished_ = input_eof_,
        .search_offset_ = delimiter_scan_offset_,
        .padding_offset_ = delimiter_padding_offset_,
    };
    using delimiter_kind = detail::http_multipart_delimiter_kind;
    const auto delimiter = scan.find(buffer, boundary_);
    if (delimiter.kind_ == delimiter_kind::invalid) {
        return fail(multipart_parse_error::invalid_delimiter);
    }
    if (delimiter.kind_ == delimiter_kind::too_large) {
        return fail(multipart_parse_error::delimiter_line_too_large);
    }
    const bool part_end = delimiter.kind_ == delimiter_kind::part || delimiter.kind_ == delimiter_kind::close;
    if (!part_end && delimiter.payload_bytes_ == 0) {
        return multipart_poll_result(0, decode_need_input{});
    }
    auto part = make_part(buffer.substr(0, delimiter.payload_bytes_), part_end);
    pending_erase_bytes_ = part_end ? delimiter.end_ : delimiter.payload_bytes_;
    if (part_end) {
        reset_scan_cursors();
        state_ = delimiter.kind_ == delimiter_kind::part ? progress_state_type::headers : progress_state_type::done;
    }
    return multipart_poll_result(0, part);
}

}  // namespace ruvia
