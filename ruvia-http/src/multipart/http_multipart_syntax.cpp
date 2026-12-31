#include "multipart/http_multipart_syntax.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

// The MIME entity grammar multipart bodies are validated against (RFC 2045
// sections 5.1 and 5.3): which characters form a token, what a field name, field
// body, parameter and media type may contain, and the duplicate-parameter guard
// a media type needs.
#include "fields/http_field_text.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_multipart.h"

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

// As with consume_http_parameters, the visitor consumes one value after '='.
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
        if (!visit(name, input)) {
            return false;
        }
    }
    return false;
}

[[nodiscard]] std::optional<mime_parameter_value> consume_mime_parameter_value(std::string_view& input) noexcept {
    if (!input.starts_with('"')) {
        const auto token = http_consume_mime_token(input);
        if (token.empty()) {
            return std::nullopt;
        }
        return mime_parameter_value{token, token.size()};
    }
    http_quoted_string_cursor quoted(input);
    unsigned char byte = 0;
    std::size_t size = 0;
    while (quoted.next(byte)) {
        ++size;
    }
    if (!quoted.closed()) {
        return std::nullopt;
    }
    const auto text = input.substr(1, quoted.consumed() - 2);
    input.remove_prefix(quoted.consumed());
    return mime_parameter_value{text, size};
}

[[nodiscard]] std::optional<multipart_boundary> consume_multipart_boundary(std::string_view& input) noexcept {
    if (!input.starts_with('"')) {
        return multipart_boundary::try_parse(consume_http_parameter_value(input));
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

std::optional<multipart_boundary> multipart_boundary_from_parameters(std::string_view suffix) noexcept {
    std::optional<multipart_boundary> boundary;
    http_mime_parameter_names parameter_names;
    const bool valid = consume_http_parameters(suffix, [&](std::string_view key, std::string_view& remaining) noexcept {
        if (!parameter_names.record(key)) {
            return false;
        }
        if (!http_ascii_equals_ignore_case(key, "boundary")) {
            return !consume_http_parameter_value(remaining).empty();
        }
        boundary = consume_multipart_boundary(remaining);
        return boundary.has_value();
    });
    if (!valid) {
        return std::nullopt;
    }
    return boundary;
}

std::optional<mime_encoding_limit> parse_mime_media_type(std::string_view value, const multipart_boundary& enclosing_boundary) noexcept {
    if (!http_consume_mime_spacing(value)) {
        return std::nullopt;
    }
    const auto type = http_consume_mime_token(value);
    if (type.empty() || type == "*" || !http_consume_mime_spacing(value) || !http_consume_mime_separator(value, '/')) {
        return std::nullopt;
    }
    const auto subtype = http_consume_mime_token(value);
    if (subtype.empty() || subtype == "*") {
        return std::nullopt;
    }
    // RFC 2046 §§5.1–5.1.1: every multipart subtype needs a boundary,
    // and an enclosing delimiter cannot be a prefix of the nested one.
    const bool multipart = http_ascii_equals_ignore_case(type, "multipart");
    bool has_boundary = false;
    const bool valid = http_visit_mime_parameters(value, [&](std::string_view key, std::string_view& remaining) noexcept {
        if (multipart && http_ascii_equals_ignore_case(key, "boundary")) {
            const auto boundary = consume_multipart_boundary(remaining);
            has_boundary = true;
            return boundary && !boundary->value().starts_with(enclosing_boundary.value());
        }
        return consume_mime_parameter_value(remaining).has_value();
    });
    if (!valid || (multipart && !has_boundary)) {
        return std::nullopt;
    }
    if (multipart) {
        return mime_encoding_limit::identity;
    }
    // RFC 2046 §§5.2–5.2.3. Do not generalize the message restrictions
    // to newer subtypes such as message/global (RFC 6532 §3.5).
    if (http_ascii_equals_ignore_case(type, "message")) {
        if (http_ascii_equals_ignore_case(subtype, "rfc822")) {
            return mime_encoding_limit::identity;
        }
        if (http_ascii_equals_ignore_case(subtype, "partial") || http_ascii_equals_ignore_case(subtype, "external-body")) {
            return mime_encoding_limit::seven_bit;
        }
    }
    return mime_encoding_limit::unrestricted;
}

bool http_valid_mime_transfer_encoding(std::string_view value, mime_encoding_limit limit) noexcept {
    // RFC 2045 §6.1: a single mechanism token, including extension tokens.
    if (!http_consume_mime_spacing(value)) {
        return false;
    }
    const auto mechanism = http_consume_mime_token(value);
    if (mechanism.empty() || !http_consume_mime_spacing(value) || !value.empty()) {
        return false;
    }
    return limit == mime_encoding_limit::unrestricted || http_ascii_equals_ignore_case(mechanism, "7bit") || (limit == mime_encoding_limit::identity && (http_ascii_equals_ignore_case(mechanism, "8bit") || http_ascii_equals_ignore_case(mechanism, "binary")));
}

http_multipart_delimiter_result http_multipart_scan_state::find(std::string_view input, const multipart_boundary& boundary) const noexcept {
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
        // Stop at the first excess byte, even if a later byte or EOF would
        // invalidate the candidate. Streaming may already have hit the limit.
        const auto line = input.substr(start, max_multipart_delimiter_line_bytes + 1);
        const auto [result, bytes] = match_line(line, boundary.value());
        if (bytes > max_multipart_delimiter_line_bytes) {
            return {kind::too_large, offset};
        }
        // Only body parts reserve the dash-boundary at the start of a line.
        if (result == kind::no_match || (preamble && result == kind::invalid)) {
            padding_offset_ = 0;
            initial = false;
            cursor = start;
            continue;
        }
        search_offset_ = offset;
        if (result == kind::need_input) {
            return {result, offset};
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

http_multipart_scan_state::delimiter_line http_multipart_scan_state::match_line(std::string_view line, std::string_view boundary) const noexcept {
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
        return {incomplete, cursor + 1};
    }
    if (line[cursor + 1] != '\n') {
        return {kind::invalid};
    }
    return {close ? kind::close : kind::part, cursor + 2};
}

std::string_view mime_field::text(std::string& scratch) const {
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

std::optional<mime_field> read_mime_field(std::string_view& headers) noexcept {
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

tl::expected<multipart_disposition, multipart_parse_error> parse_multipart_disposition(std::string_view disposition) noexcept {
    if (!http_consume_mime_spacing(disposition) || !http_ascii_equals_ignore_case(http_consume_mime_token(disposition), "form-data")) {
        return tl::unexpected(multipart_parse_error::invalid_content_disposition);
    }

    std::optional<mime_parameter_value> name;
    std::optional<mime_parameter_value> filename;
    const bool valid = http_visit_mime_parameters(disposition, [&](std::string_view key, std::string_view& remaining) noexcept {
        const auto value = consume_mime_parameter_value(remaining);
        if (!value) {
            return false;
        }
        // RFC 7578 section 4.2 forbids senders to use filename*; recipients get no
        // reject rule, so it falls through with the other unknown parameters.
        if (http_ascii_equals_ignore_case(key, "name")) {
            name = value;
        } else if (http_ascii_equals_ignore_case(key, "filename")) {
            filename = value;
        }
        return true;
    });
    if (!valid) {
        return tl::unexpected(multipart_parse_error::invalid_content_disposition);
    }
    if (!name) {
        return tl::unexpected(multipart_parse_error::missing_field_name);
    }

    return multipart_disposition{*name, filename};
}

}  // namespace ruvia::detail

namespace ruvia {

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
    auto boundary = detail::multipart_boundary_from_parameters(suffix);
    if (!boundary) {
        return tl::unexpected(multipart_boundary_error::invalid_boundary);
    }
    return std::move(*boundary);
}

}  // namespace ruvia
