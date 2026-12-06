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
#include "ruvia/http1_server_response.h"
#include "ruvia/http_header.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/http_request.h"

namespace ruvia::detail {

namespace {

[[nodiscard]] inline bool http_mime_token_char(char value) noexcept {
    const auto byte = static_cast<unsigned char>(value);
    if (byte <= 0x20 || byte >= 0x7F) {
        return false;
    }
    switch (value) {
        case '(':
        case ')':
        case '<':
        case '>':
        case '@':
        case ',':
        case ';':
        case ':':
        case '\\':
        case '"':
        case '/':
        case '[':
        case ']':
        case '?':
        case '=':
            return false;
        default:
            return true;
    }
}

[[nodiscard]] inline bool http_valid_mime_field_name(std::string_view value) noexcept {
    if (value.empty()) {
        return false;
    }
    return std::ranges::all_of(value, [](char byte) {
        const auto character = static_cast<unsigned char>(byte);
        return character >= 33 && character <= 126 && byte != ':';
    });
}

[[nodiscard]] inline bool http_valid_mime_parameter_value(std::string_view value) noexcept {
    if (value.empty()) {
        return false;
    }
    if (value.front() != '"') {
        return std::ranges::all_of(value, http_mime_token_char);
    }
    return is_http_quoted_string(value);
}

[[nodiscard]] inline bool http_parse_mime_parameter(std::string_view parameter, std::string_view& name, std::string_view& value) noexcept {
    const auto equals = parameter.find('=');
    if (parameter.empty() || equals == std::string_view::npos) {
        return false;
    }

    const auto raw_name = parameter.substr(0, equals);
    const auto raw_value = parameter.substr(equals + 1);
    name = http_trim_ows(raw_name);
    value = http_trim_ows(raw_value);
    // Top-level HTTP parameters forbid OWS around '=' (RFC 9110 §5.6.6).
    return name.size() == raw_name.size() && value.size() == raw_value.size() && !name.empty() && std::ranges::all_of(name, http_mime_token_char) && http_valid_mime_parameter_value(value);
}

template <http_temporary_owning_char_string parameter_type>
bool http_parse_mime_parameter(parameter_type&&, std::string_view&, std::string_view&) = delete;

class http_mime_parameter_names final {
public:
    [[nodiscard]] bool record(std::string_view name) noexcept {
        for (std::size_t index = 0; index < size_; ++index) {
            if (http_ascii_equals_ignore_case(names_[index], name)) {
                return false;
            }
        }
        // Parameter-heavy input is hostile in practice. A fixed bound keeps
        // duplicate detection allocation-free and its worst-case work constant.
        if (size_ == names_.size()) {
            return false;
        }
        names_[size_++] = name;
        return true;
    }

private:
    std::array<std::string_view, 64> names_;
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
    const auto end = std::ranges::find_if_not(input, http_mime_token_char);
    const auto token = input.substr(0, static_cast<std::size_t>(end - input.begin()));
    input.remove_prefix(token.size());
    return token;
}

[[nodiscard]] bool http_consume_mime_separator(std::string_view& input, char separator) noexcept {
    if (input.empty() || input.front() != separator) {
        return false;
    }
    input.remove_prefix(1);
    return http_consume_mime_spacing(input);
}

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
        std::string_view value;
        if (input.starts_with('"')) {
            const auto quoted_bytes = http_quoted_string_size(input);
            if (quoted_bytes == 0) {
                return false;
            }
            value = input.substr(0, quoted_bytes);
            input.remove_prefix(quoted_bytes);
        } else {
            value = http_consume_mime_token(input);
            if (value.empty()) {
                return false;
            }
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
    return !subtype.empty() && subtype != "*" && http_visit_mime_parameters(value, [](std::string_view, std::string_view) noexcept {});
}

// The multipart state machine: find the next delimiter, read one part's header
// block, then hand out that part's body in chunks -- driven entirely by what is
// currently buffered, so a caller may feed the body in any pieces.

enum class http_multipart_delimiter_kind : std::uint8_t {
    no_match,
    invalid,
    need_input,
    part,
    close,
};

// Delimiter scanning distinguishes absence, a malformed delimiter line, an
// input-boundary ambiguity, a regular part delimiter, and the terminal close
// delimiter. Candidate outcomes expose their offset; complete delimiter lines
// expose their line length.
struct http_multipart_delimiter_result final {
    http_multipart_delimiter_kind kind_{http_multipart_delimiter_kind::no_match};
    std::size_t offset_{0};
    std::size_t line_bytes_{0};

    [[nodiscard]] static constexpr http_multipart_delimiter_result make_no_match() noexcept {
        return {.kind_ = http_multipart_delimiter_kind::no_match};
    }

    [[nodiscard]] static constexpr http_multipart_delimiter_result make_invalid() noexcept {
        return {.kind_ = http_multipart_delimiter_kind::invalid};
    }

    [[nodiscard]] static constexpr http_multipart_delimiter_result make_need_input(std::size_t offset = 0) noexcept {
        return {.kind_ = http_multipart_delimiter_kind::need_input, .offset_ = offset};
    }

    [[nodiscard]] static constexpr http_multipart_delimiter_result make_part(std::size_t offset, std::size_t line_bytes) noexcept {
        return {.kind_ = http_multipart_delimiter_kind::part, .offset_ = offset, .line_bytes_ = line_bytes};
    }

    [[nodiscard]] static constexpr http_multipart_delimiter_result make_close(std::size_t offset, std::size_t line_bytes) noexcept {
        return {.kind_ = http_multipart_delimiter_kind::close, .offset_ = offset, .line_bytes_ = line_bytes};
    }

    [[nodiscard]] constexpr http_multipart_delimiter_result rebased(std::size_t base) const noexcept {
        if (kind_ == http_multipart_delimiter_kind::need_input || kind_ == http_multipart_delimiter_kind::part || kind_ == http_multipart_delimiter_kind::close) {
            return {.kind_ = kind_, .offset_ = base + offset_, .line_bytes_ = line_bytes_};
        }
        return *this;
    }
};

[[nodiscard]] inline bool http_multipart_marker_prefix_matches(std::string_view input, std::string_view boundary) noexcept {
    if (input.size() >= boundary.size() + 2) {
        return input[0] == '-' && input[1] == '-' && std::memcmp(input.data() + 2, boundary.data(), boundary.size()) == 0;
    }
    for (std::size_t index = 0; index < input.size(); ++index) {
        const char expected = index < 2 ? '-' : boundary[index - 2];
        if (input[index] != expected) {
            return false;
        }
    }
    return true;
}

// Matches one delimiter line beginning at its leading "--". RFC 2046
// transport-padding is accepted after a regular delimiter or after the closing
// "--". A closing delimiter ending exactly at the current buffer boundary is
// complete only when the I/O owner has signalled end-of-input.
[[nodiscard]] inline http_multipart_delimiter_result http_match_multipart_delimiter_line(std::string_view input, const multipart_boundary& boundary, bool input_finished, std::size_t& padding_cursor) noexcept {
    const auto value = boundary.value();
    const auto marker_size = value.size() + 2;
    if (!http_multipart_marker_prefix_matches(input, value)) {
        return http_multipart_delimiter_result::make_no_match();
    }
    if (input.size() < marker_size) {
        return input_finished ? http_multipart_delimiter_result::make_no_match() : http_multipart_delimiter_result::make_need_input();
    }

    std::size_t cursor_value = marker_size;
    bool close = false;
    if (cursor_value < input.size() && input[cursor_value] == '-') {
        if (cursor_value + 1 >= input.size()) {
            return input_finished ? http_multipart_delimiter_result::make_no_match() : http_multipart_delimiter_result::make_need_input();
        }
        if (input[cursor_value + 1] != '-') {
            return http_multipart_delimiter_result::make_invalid();
        }
        close = true;
        cursor_value += 2;
    }

    cursor_value = (std::max)(cursor_value, padding_cursor);
    // transport-padding is *LWSP-char (RFC 2046 section 5.1.1): SP / HTAB.
    while (cursor_value < input.size() && is_http_ows_char(input[cursor_value])) {
        ++cursor_value;
    }
    padding_cursor = cursor_value;
    if (cursor_value == input.size()) {
        if (close && input_finished) {
            return http_multipart_delimiter_result::make_close(0, cursor_value);
        }
        return input_finished ? http_multipart_delimiter_result::make_no_match() : http_multipart_delimiter_result::make_need_input();
    }
    if (input[cursor_value] != '\r') {
        return http_multipart_delimiter_result::make_invalid();
    }
    if (cursor_value + 1 >= input.size()) {
        return input_finished ? http_multipart_delimiter_result::make_no_match() : http_multipart_delimiter_result::make_need_input();
    }
    if (input[cursor_value + 1] != '\n') {
        return http_multipart_delimiter_result::make_invalid();
    }
    return close ? http_multipart_delimiter_result::make_close(0, cursor_value + 2) : http_multipart_delimiter_result::make_part(0, cursor_value + 2);
}

enum class http_multipart_delimiter_search : std::uint8_t {
    preamble,
    body_start,
    body_continuation,
};

// Cursors belong to one retained input prefix and must be reset after consume.
// Searches keep at most the three-byte delimiter prefix overlap; a candidate's
// transport padding resumes at its last inspected byte.
[[nodiscard]] inline http_multipart_delimiter_result http_find_multipart_delimiter_from_cursor(std::string_view input, const multipart_boundary& boundary, bool input_finished, http_multipart_delimiter_search search, std::size_t& search_cursor, std::size_t& padding_cursor) noexcept {
    const bool in_preamble = search == http_multipart_delimiter_search::preamble;
    const std::size_t rebase_crlf_offset = in_preamble ? 2 : 0;
    const auto match_candidate = [&](std::string_view line) {
        auto match = http_match_multipart_delimiter_line(line, boundary, input_finished, padding_cursor);
        // RFC 2046 §5.1.1 reserves dash-boundary at the start of lines in
        // body parts, not in the preamble's discard-text.
        if (in_preamble && match.kind_ == http_multipart_delimiter_kind::invalid) {
            match = http_multipart_delimiter_result::make_no_match();
        }
        if (match.kind_ == http_multipart_delimiter_kind::no_match) {
            padding_cursor = 0;
        }
        return match;
    };
    if (search != http_multipart_delimiter_search::body_continuation && search_cursor == 0 && !input.empty() && input.front() == '-') {
        const auto match = match_candidate(input);
        if (match.kind_ != http_multipart_delimiter_kind::no_match) {
            return match;
        }
    }
    const auto boundary_value = boundary.value();
    const std::size_t needle_size = 4 + boundary_value.size();
    std::size_t cursor = search_cursor;
    if (input.size() > cursor && input.size() - cursor >= (std::max)(std::size_t{128}, needle_size * 2) && needle_size <= 74) {
        std::array<char, 74> needle;
        needle[0] = '\r';
        needle[1] = '\n';
        needle[2] = '-';
        needle[3] = '-';
        std::memcpy(needle.data() + 4, boundary_value.data(), boundary_value.size());
        std::array<std::uint8_t, 256> skip;
        skip.fill(static_cast<std::uint8_t>(needle_size));
        for (std::size_t i = 0; i + 1 < needle_size; ++i) {
            skip[static_cast<unsigned char>(needle[i])] = static_cast<std::uint8_t>(needle_size - 1 - i);
        }
        const auto last_needle_byte = static_cast<unsigned char>(needle[needle_size - 1]);
        const std::size_t limit = input.size() - needle_size;
        while (cursor <= limit) {
            const auto tail_byte = static_cast<unsigned char>(input[cursor + needle_size - 1]);
            if (tail_byte == last_needle_byte && std::memcmp(input.data() + cursor, needle.data(), needle_size - 1) == 0) {
                const auto match = match_candidate(input.substr(cursor + 2));
                if (match.kind_ != http_multipart_delimiter_kind::no_match) {
                    search_cursor = cursor;
                    return match.rebased(cursor + rebase_crlf_offset);
                }
            }
            cursor += skip[tail_byte];
        }
    }
    for (auto prefix = input.find("\r\n--", cursor); prefix != std::string_view::npos; prefix = input.find("\r\n--", prefix + 1)) {
        const auto match = match_candidate(input.substr(prefix + 2));
        if (match.kind_ == http_multipart_delimiter_kind::no_match) {
            continue;
        }
        search_cursor = prefix;
        return match.rebased(prefix + rebase_crlf_offset);
    }
    search_cursor = input.size() > 3 ? input.size() - 3 : 0;
    return http_multipart_delimiter_result::make_no_match();
}

[[nodiscard]] inline http_multipart_delimiter_result http_find_initial_multipart_delimiter(std::string_view input, const multipart_boundary& boundary, bool input_finished, std::size_t& search_cursor, std::size_t& padding_cursor) noexcept {
    auto match = http_find_multipart_delimiter_from_cursor(input, boundary, input_finished, http_multipart_delimiter_search::preamble, search_cursor, padding_cursor);
    if (match.kind_ != http_multipart_delimiter_kind::no_match) {
        return match;
    }
    // The first marker byte may still become a delimiter. Retain its offset
    // so the leading CRLF and the ambiguous byte stay out of the preamble quota.
    if (!input_finished && input.ends_with("\r\n-")) {
        return http_multipart_delimiter_result::make_need_input(input.size() - 1);
    }
    return match;
}

// RFC 2046 section 5.1.1: body-part = MIME-part-headers [CRLF *OCTET], so a part
// may end right after its header block and the next delimiter's CRLF is the one
// that closed the headers. Body lines cannot start with the dash-boundary, so at
// the body start a delimiter line at offset 0 is a delimiter, not content.
[[nodiscard]] inline http_multipart_delimiter_result http_find_multipart_body_delimiter(std::string_view input, const multipart_boundary& boundary, bool input_finished, bool at_body_start, std::size_t& search_cursor, std::size_t& padding_cursor) noexcept {
    const auto search = at_body_start ? http_multipart_delimiter_search::body_start : http_multipart_delimiter_search::body_continuation;
    return http_find_multipart_delimiter_from_cursor(input, boundary, input_finished, search, search_cursor, padding_cursor);
}

struct http_multipart_part_headers final {
    std::string_view name_;
    std::string_view filename_;
    std::string_view content_type_;
    bool filename_present_{false};

    [[nodiscard]] constexpr std::string_view name() const noexcept {
        return name_;
    }

    [[nodiscard]] constexpr std::string_view filename() const noexcept {
        return filename_;
    }

    [[nodiscard]] constexpr bool has_filename() const noexcept {
        return filename_present_;
    }

    [[nodiscard]] constexpr std::string_view content_type() const noexcept {
        return content_type_;
    }
};

using http_multipart_part_header_parse_result = tl::expected<http_multipart_part_headers, multipart_parse_error>;

[[nodiscard]] inline http_multipart_part_header_parse_result http_parse_multipart_part_headers(std::string_view headers) noexcept {
    std::optional<std::string_view> disposition;
    std::optional<std::string_view> content_type;
    auto remaining_headers = headers;
    while (!remaining_headers.empty()) {
        const auto line_end = remaining_headers.find("\r\n");
        const auto line = line_end == std::string_view::npos ? remaining_headers : remaining_headers.substr(0, line_end);
        const auto colon = line.find(':');
        if (colon == std::string_view::npos || !http_valid_mime_field_name(line.substr(0, colon)) || !is_valid_http_field_value_bytes(line.substr(colon + 1))) {
            return tl::unexpected(multipart_parse_error::invalid_part_headers);
        }
        const auto key = line.substr(0, colon);
        const auto value = http_trim_ows(line.substr(colon + 1));
        if (http_ascii_equals_ignore_case(key, "Content-Disposition")) {
            if (disposition) {
                return tl::unexpected(multipart_parse_error::invalid_content_disposition);
            }
            disposition = value;
        } else if (http_ascii_equals_ignore_case(key, "Content-Type")) {
            if (content_type || !http_valid_mime_media_type(value)) {
                return tl::unexpected(multipart_parse_error::invalid_part_headers);
            }
            content_type = value;
        }
        if (line_end == std::string_view::npos) {
            break;
        }
        remaining_headers.remove_prefix(line_end + 2);
    }

    if (!disposition || !http_consume_mime_spacing(*disposition) || !http_ascii_equals_ignore_case(http_consume_mime_token(*disposition), "form-data")) {
        return tl::unexpected(multipart_parse_error::invalid_content_disposition);
    }

    // name and filename keep their wire spelling (token or validated
    // quoted-string); the parser decodes quoted-pairs only when it must own them.
    std::optional<std::string_view> name;
    std::optional<std::string_view> filename;
    const bool valid = http_visit_mime_parameters(*disposition, [&](std::string_view key, std::string_view value) noexcept {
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

    return http_multipart_part_headers{
        .name_ = *name,
        .filename_ = filename.value_or(std::string_view{}),
        .content_type_ = content_type.value_or(std::string_view{}),
        .filename_present_ = filename.has_value(),
    };
}

}  // namespace

struct multipart_part_access final {
    using text_storage_type = multipart_part::text_storage_type;

    // Unmodified fields borrow the caller-owned body; unfolded or escaped fields
    // own string storage.
    [[nodiscard]] static multipart_part make_decoded(multipart_part::text_storage_type name, multipart_part::text_storage_type filename, multipart_part::text_storage_type content_type_value, std::string_view body, bool filename_present) noexcept {
        return multipart_part(std::move(name), std::move(filename), std::move(content_type_value), body, filename_present);
    }

    template <http_temporary_owning_char_string body_type>
    static multipart_part make_decoded(multipart_part::text_storage_type, multipart_part::text_storage_type, multipart_part::text_storage_type, body_type&&, bool) = delete;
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

// Decodes a validated boundary parameter (token or quoted-string) into
// `decoded`; the boundary rule itself is checked by multipart_boundary.
[[nodiscard]] std::optional<std::string_view> decode_multipart_boundary_parameter(std::string_view parameter, std::array<char, 70>& decoded) noexcept {
    std::size_t size = 0;
    if (parameter.empty() || parameter.front() != '"') {
        if (parameter.size() > decoded.size()) {
            return std::nullopt;
        }
        return parameter;
    }
    http_quoted_string_cursor cursor(parameter);
    unsigned char byte = 0;
    while (cursor.next(byte)) {
        if (size >= decoded.size()) {
            return std::nullopt;
        }
        decoded[size++] = static_cast<char>(byte);
    }
    return std::string_view(decoded.data(), size);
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
    if (!http_ascii_equals_ignore_case(detail::http_header_token_before_parameters(content_type_value), "multipart/form-data")) {
        return tl::unexpected(multipart_boundary_error::not_form_data);
    }
    std::optional<multipart_boundary> boundary;
    std::array<char, 70> decoded{};
    detail::http_mime_parameter_names parameter_names;
    const bool valid = http_all_parameters(content_type_value, [&](std::string_view parameter) noexcept {
        if (parameter.empty()) {
            return true;
        }
        std::string_view key;
        std::string_view value;
        if (!detail::http_parse_mime_parameter(parameter, key, value) || !parameter_names.record(key)) {
            return false;
        }
        if (http_ascii_equals_ignore_case(key, "boundary")) {
            const auto decoded_value = decode_multipart_boundary_parameter(value, decoded);
            boundary = decoded_value.has_value() ? multipart_boundary::try_parse(*decoded_value) : std::nullopt;
            if (!boundary) {
                return false;
            }
        }
        return true;
    });
    if (!valid || !boundary) {
        return tl::unexpected(multipart_boundary_error::invalid_boundary);
    }
    return std::move(*boundary);
}

namespace {

constexpr std::size_t max_multipart_preamble_bytes = std::size_t{64} * 1024;
constexpr std::size_t max_multipart_header_bytes = std::size_t{64} * 1024;
constexpr std::size_t max_multipart_delimiter_line_bytes = std::size_t{64} * 1024;

// Appends a validated token or quoted-string parameter value with its
// quoted-pairs (RFC 9110 section 5.6.4) decoded.
void append_mime_parameter_value(std::string& out, std::string_view value) {
    if (value.empty() || value.front() != '"') {
        out.append(value);
        return;
    }
    http_quoted_string_cursor cursor(value);
    unsigned char byte = 0;
    while (cursor.next(byte)) {
        out.push_back(static_cast<char>(byte));
    }
}

[[nodiscard]] std::string_view multipart_text_view(const std::variant<std::string_view, std::string>& storage) noexcept {
    if (const auto* borrowed = std::get_if<std::string_view>(&storage)) {
        return *borrowed;
    }
    return std::get<std::string>(storage);
}

std::string& emplace_owned_multipart_text(std::variant<std::string_view, std::string>& storage) {
    if (auto* owned = std::get_if<std::string>(&storage)) {
        owned->clear();
        return *owned;
    }
    return storage.emplace<std::string>();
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

multipart_parser::multipart_parser(multipart_parse_options options) noexcept :
    boundary_(std::move(options.boundary_)),
    input_(std::in_place_type<http_io_buffer>),
    max_parts_(options.max_parts_),
    max_metadata_bytes_(options.max_metadata_bytes_),
    remaining_parts_(options.max_parts_),
    remaining_metadata_bytes_(options.max_metadata_bytes_) {}

multipart_parser::multipart_parser(std::string_view complete_body, multipart_parse_options options, complete_input_tag_type) noexcept :
    boundary_(std::move(options.boundary_)),
    input_(complete_body),
    max_parts_(options.max_parts_),
    max_metadata_bytes_(options.max_metadata_bytes_),
    remaining_parts_(options.max_parts_),
    remaining_metadata_bytes_(options.max_metadata_bytes_),
    input_eof_(true) {}

multipart_body_parse_result parse_multipart_body(std::string_view body, multipart_parse_options options) {
    multipart_parser parser(body, std::move(options), multipart_parser::complete_input_tag_type{});
    std::vector<multipart_part> parts;
    for (;;) {
        auto result_value = parser.poll();
        if (const auto* part = result_value.get_if<multipart_stream_part>()) {
            parts.push_back(detail::multipart_part_access::make_decoded(std::exchange(parser.current_name_, std::string_view{}), std::exchange(parser.current_filename_, std::string_view{}), std::exchange(parser.current_content_type_, std::string_view{}), part->body(), part->has_filename()));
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
        borrowed->remove_prefix((std::min)(bytes_value, borrowed->size()));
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
    if (owned == nullptr || input_eof_ || state() != decoder_state::active) {
        throw std::logic_error("multipart parser cannot accept input in a terminal state");
    }
    owned->append(chunk);
}

void multipart_parser::finish_input() noexcept {
    input_eof_ = true;
}

decoder_state multipart_parser::state() const noexcept {
    if (const auto* progress = std::get_if<progress_state_type>(&state_)) {
        return *progress == progress_state_type::done ? decoder_state::finished : decoder_state::active;
    }
    return decoder_state::failed;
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
    first_boundary_ = true;
    has_current_filename_ = false;
}

multipart_poll_result multipart_parser::fail(multipart_parse_error error) noexcept {
    state_ = error;
    release_body_buffers();
    return multipart_poll_result(0, multipart_parse_failure(error));
}

multipart_poll_result multipart_parser::poll() & {
    if ((state_.index() != 0)) {
        return multipart_poll_result(0, multipart_parse_failure(std::get<1>(state_)));
    }
    for (;;) {
        compact_pending();
        switch (std::get<0>(state_)) {
            case progress_state_type::boundary: {
                const auto step = consume_boundary();
                if ((step.index() != 0)) {
                    return fail(std::get<1>(step));
                }
                const auto progress_value = std::get<0>(step);
                if (progress_value == step_progress_type::need_input) {
                    if (input_eof_) {
                        return fail(multipart_parse_error::incomplete_body);
                    }
                    return multipart_poll_result(0, decode_need_input{});
                }
                break;
            }
            case progress_state_type::headers: {
                const auto step = consume_headers();
                if ((step.index() != 0)) {
                    return fail(std::get<1>(step));
                }
                const auto progress_value = std::get<0>(step);
                if (progress_value == step_progress_type::need_input) {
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
    // RFC 2046 section 5.1.1: the first boundary may be preceded by a preamble that
    // is ignored. Skip it once, reusing the buffered parser's boundary finder so
    // the streaming and buffered paths accept exactly the same bodies.
    if (first_boundary_) {
        const auto buffer = buffer_view();
        const auto delimiter = detail::http_find_initial_multipart_delimiter(buffer, boundary_, input_eof_, delimiter_scan_offset_, delimiter_padding_offset_);
        if (delimiter.kind_ == detail::http_multipart_delimiter_kind::no_match) {
            if (buffer.size() > max_multipart_preamble_bytes) {
                // In [preamble CRLF], the separating CRLF is not preamble.
                // A trailing CR or CRLF can still start the opening delimiter.
                const auto excess = buffer.size() - max_multipart_preamble_bytes;
                const auto separator_bytes = input_eof_ ? 0u : buffer.ends_with("\r\n") ? 2u
                    : buffer.ends_with('\r')                                            ? 1u
                                                                                        : 0u;
                if (excess > separator_bytes) {
                    return multipart_parse_error::preamble_too_large;
                }
            }
            return step_progress_type::need_input;
        }
        const auto preamble_bytes = delimiter.offset_ == 0 ? 0 : delimiter.offset_ - 2;
        if (preamble_bytes > max_multipart_preamble_bytes) {
            return multipart_parse_error::preamble_too_large;
        }
        if (delimiter.kind_ == detail::http_multipart_delimiter_kind::need_input) {
            if (buffer.size() - delimiter.offset_ > max_multipart_delimiter_line_bytes) {
                return multipart_parse_error::delimiter_line_too_large;
            }
            return step_progress_type::need_input;
        }
        if (delimiter.line_bytes_ > max_multipart_delimiter_line_bytes) {
            return multipart_parse_error::delimiter_line_too_large;
        }
        consume(delimiter.offset_ + delimiter.line_bytes_);
        reset_scan_cursors();
        first_boundary_ = false;
        state_ = delimiter.kind_ == detail::http_multipart_delimiter_kind::part ? progress_state_type::headers : progress_state_type::done;
        return step_progress_type::continue_;
    }

    if (buffer_view().starts_with("\r\n")) {
        consume(2);
        reset_scan_cursors();
    }

    const auto delimiter = detail::http_match_multipart_delimiter_line(buffer_view(), boundary_, input_eof_, delimiter_padding_offset_);
    if (delimiter.kind_ == detail::http_multipart_delimiter_kind::need_input) {
        if (buffer_view().size() > max_multipart_delimiter_line_bytes) {
            return multipart_parse_error::delimiter_line_too_large;
        }
        return step_progress_type::need_input;
    }
    if (delimiter.kind_ == detail::http_multipart_delimiter_kind::part || delimiter.kind_ == detail::http_multipart_delimiter_kind::close) {
        if (delimiter.line_bytes_ > max_multipart_delimiter_line_bytes) {
            return multipart_parse_error::delimiter_line_too_large;
        }
        consume(delimiter.line_bytes_);
        reset_scan_cursors();
        state_ = delimiter.kind_ == detail::http_multipart_delimiter_kind::part ? progress_state_type::headers : progress_state_type::done;
        return step_progress_type::continue_;
    }
    return multipart_parse_error::invalid_delimiter;
}

multipart_parser::step_result_type multipart_parser::consume_headers() {
    // Cap on a single part's header block, mirroring the 64KB request-header limit.
    const auto buffer = buffer_view();
    const auto headers_end = buffer.find("\r\n\r\n", header_scan_offset_);
    if (headers_end == std::string_view::npos) {
        header_scan_offset_ = buffer.size() > 3 ? buffer.size() - 3 : 0;
        if (buffer.size() > max_multipart_header_bytes) {
            return multipart_parse_error::part_headers_too_large;
        }
        return step_progress_type::need_input;
    }
    // Include the terminating CRLF CRLF in the same byte cap. Checking only
    // the incomplete path allowed an oversized but already-terminated block
    // delivered in one feed() to bypass the limit entirely.
    if (headers_end > max_multipart_header_bytes - 4) {
        return multipart_parse_error::part_headers_too_large;
    }

    if (remaining_parts_ == 0) {
        return multipart_parse_error::too_many_parts;
    }
    if (headers_end + 4 > remaining_metadata_bytes_) {
        return multipart_parse_error::metadata_too_large;
    }
    auto headers = buffer.substr(0, headers_end);
    const auto first_fold = detail::find_field_line_fold(headers);
    const bool unfolded = first_fold != std::string_view::npos;
    if (unfolded) {
        detail::copy_unfolded_field_lines(headers, first_fold, detail::field_line_folding_policy::mime, current_headers_);
        headers = current_headers_;
    }
    const auto parsed_headers = detail::http_parse_multipart_part_headers(headers);
    if (!parsed_headers) {
        return parsed_headers.error();
    }
    const auto* part_headers = &*parsed_headers;

    const bool borrowed_headers = std::holds_alternative<std::string_view>(input_) && !unfolded;
    if (borrowed_headers && part_headers->name().find('\\') == std::string_view::npos) {
        current_name_ = http_trim_quoted_field_value(part_headers->name());
    } else {
        append_mime_parameter_value(emplace_owned_multipart_text(current_name_), part_headers->name());
    }
    has_current_filename_ = part_headers->has_filename();
    if (has_current_filename_ && !http_trim_quoted_field_value(part_headers->filename()).empty()) {
        if (borrowed_headers && part_headers->filename().find('\\') == std::string_view::npos) {
            current_filename_ = http_trim_quoted_field_value(part_headers->filename());
        } else {
            append_mime_parameter_value(emplace_owned_multipart_text(current_filename_), part_headers->filename());
        }
    } else {
        current_filename_ = std::string_view{};
    }
    if (part_headers->content_type().empty()) {
        current_content_type_ = std::string_view{};
    } else if (borrowed_headers) {
        current_content_type_ = part_headers->content_type();
    } else {
        emplace_owned_multipart_text(current_content_type_).assign(part_headers->content_type().data(), part_headers->content_type().size());
    }
    if (unfolded) {
        // Every retained field now owns its bytes.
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
    auto part = detail::multipart_stream_part_access::make(multipart_text_view(current_name_), multipart_text_view(current_filename_), multipart_text_view(current_content_type_), body, phase, has_current_filename_);
    next_chunk_is_first_ = false;
    return part;
}

multipart_poll_result multipart_parser::read_body_chunk() {
    const auto buffer = buffer_view();
    const auto delimiter = detail::http_find_multipart_body_delimiter(buffer, boundary_, input_eof_, next_chunk_is_first_, delimiter_scan_offset_, delimiter_padding_offset_);
    if (delimiter.kind_ == detail::http_multipart_delimiter_kind::invalid) {
        return fail(multipart_parse_error::invalid_delimiter);
    }
    if (delimiter.kind_ == detail::http_multipart_delimiter_kind::part || delimiter.kind_ == detail::http_multipart_delimiter_kind::close) {
        if (delimiter.line_bytes_ > max_multipart_delimiter_line_bytes) {
            return fail(multipart_parse_error::delimiter_line_too_large);
        }
        const auto crlf_bytes = buffer.substr(delimiter.offset_).starts_with("\r\n") ? std::size_t{2} : std::size_t{0};
        auto part = make_part(buffer.substr(0, delimiter.offset_), true);
        pending_erase_bytes_ = delimiter.offset_ + crlf_bytes + delimiter.line_bytes_;
        reset_scan_cursors();
        state_ = delimiter.kind_ == detail::http_multipart_delimiter_kind::part ? progress_state_type::headers : progress_state_type::done;
        return multipart_poll_result(0, part);
    }
    if (delimiter.kind_ == detail::http_multipart_delimiter_kind::need_input) {
        if (buffer.size() - delimiter.offset_ > max_multipart_delimiter_line_bytes + 2) {
            return fail(multipart_parse_error::delimiter_line_too_large);
        }
        if (delimiter.offset_ > 0) {
            auto part = make_part(buffer.substr(0, delimiter.offset_), false);
            pending_erase_bytes_ = delimiter.offset_;
            return multipart_poll_result(0, part);
        }
        return multipart_poll_result(0, decode_need_input{});
    }

    const auto keep_tail = boundary_.value().size() + 8;
    if (!input_eof_ && buffer.size() > keep_tail) {
        const auto bytes_value = buffer.size() - keep_tail;
        auto part = make_part(buffer.substr(0, bytes_value), false);
        pending_erase_bytes_ = bytes_value;
        return multipart_poll_result(0, part);
    }

    return multipart_poll_result(0, decode_need_input{});
}

}  // namespace ruvia
