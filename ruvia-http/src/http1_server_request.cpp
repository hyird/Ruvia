#include "ruvia/http1_server_request.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>

#include "http1_head.h"
#include "http_connection_fields.h"
#include "http_field_kind.h"
#include "http_field_text.h"
#include "http_field_validation.h"
#include "http_message_access.h"
#include "http_message_framing_fields.h"
#include "http_uri_syntax.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http1_connection_plan.h"
#include "ruvia/http_header.h"
#include "ruvia/http_message.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"

namespace ruvia::detail {

// Request slots are assigned only when appended; unused inline slots need no
// per-request zeroing. Offsets keep their borrowed bytes independent of moves.
struct http_header_slice {
    std::uint32_t offset_;
    std::uint32_t length_;

    [[nodiscard]] std::string_view bind(std::string_view buffer) const noexcept {
        return buffer.substr(offset_, length_);
    }

    template <http_temporary_owning_char_string buffer_type>
    std::string_view bind(buffer_type&&) const = delete;
};

struct parsed_request_header_slot {
    http_header_slice name_;
    http_header_slice value_;
    http_field_kind kind_;
};

using known_request_header_index_type = std::int16_t;
// parse_http_header_block stops at max_http_header_fields, so every field index
// fits the index type and the request's descriptor block.
static_assert(max_http_header_fields <= static_cast<std::size_t>((std::numeric_limits<known_request_header_index_type>::max)()));

struct parsed_request_header_block {
    parsed_request_header_block() noexcept = default;

    http_header_slice method_;
    http_header_slice target_;
    http_protocol_version protocol_version_;
    http_header_descriptor_storage<parsed_request_header_slot> headers_;
    known_request_header_index_type host_header_index_{-1};
    http_connection_options connection_options_;
    http_content_length_state content_length_;
    request_field_state fields_{request_field_framing::http1};
    http_transfer_encoding_state transfer_encoding_;
    http_request_expectations expectations_;
};

// RFC 9112 section 2.2: skip leading CRLF empty lines, not bare LF.
// They count toward the head limit. Resume after the already skipped bytes.
[[nodiscard]] std::size_t http_request_leading_empty_line_bytes(std::string_view buffer, std::size_t skipped) noexcept;
// find_http_header_end for a request head: the returned end is measured from
// the start of buffer and includes the ignored leading empty lines, whose
// count `leading_bytes` carries in (from an earlier call) and out.
[[nodiscard]] std::size_t find_http_request_head_end(std::string_view buffer, std::size_t& leading_bytes, std::size_t search_offset) noexcept;
// Classifies the request-line of a still incomplete head: a request-line error
// once the first line after the leading empty lines is CRLF-terminated, or as
// soon as its first byte cannot start a method token. Bytes before
// search_offset were classified by an earlier call. An accepted line sets
// request_line_end to the offset just past its CRLF; nullopt without it means
// more input is needed.
[[nodiscard]] std::optional<http_parse_error> classify_http_request_line_prefix(std::string_view buffer, std::size_t leading_bytes, std::size_t search_offset, std::size_t& request_line_end) noexcept;
// header_bytes is the find_http_request_head_end result; the request-line is
// parsed after the leading_bytes ignored leading empty lines.
[[nodiscard]] std::optional<http_parse_error> parse_http_header_block(std::string_view buffer, std::size_t leading_bytes, std::size_t header_bytes, parsed_request_header_block& block);

}  // namespace ruvia::detail

namespace ruvia {
namespace {

using ruvia::detail::classify_http_request_line_prefix;
using ruvia::detail::find_http_request_head_end;
using ruvia::detail::has_http_bare_line_feed;
using ruvia::detail::http_request_access;
using ruvia::detail::parse_http_header_block;
using ruvia::detail::parse_request_target;
using ruvia::detail::parsed_request_header_block;
using ruvia::detail::request_target_view;

// The head cap hit before the request-line ended. Bytes past the method's SP
// with no further SP or line end are all request-target, which RFC 9112
// section 3 answers with 414 rather than a header-size rejection.
[[nodiscard]] http_parse_error classify_head_cap(std::string_view buffer, std::size_t leading_bytes, std::size_t request_line_end) noexcept {
    buffer = buffer.substr(0, ruvia::max_http_header_bytes);
    if (request_line_end != 0 || leading_bytes >= buffer.size()) {
        return http_parse_error::header_too_large;
    }
    const auto line = buffer.substr(leading_bytes);
    const auto method_end = line.find(' ');
    if (method_end == std::string_view::npos || line.find_first_of(" \r\n", method_end + 1) != std::string_view::npos) {
        return http_parse_error::header_too_large;
    }
    return http_parse_error::uri_too_long;
}

void apply_parsed_request_target(http_request& request, const request_target_view& target_view) noexcept {
    http_request_access::set_path(request, target_view.path_);
    http_request_access::set_query_string(request, target_view.query_);
    http_request_access::set_scheme(request, target_view.scheme_);
    http_request_access::set_authority(request, target_view.authority_);
    http_request_access::set_target_form(request, target_view.form_);
}

// RFC 9112 sections 3.2.2 and 3.3 make the request-target authoritative for
// absolute-form and authority-form. Host field lines bind to this value in
// both headers() and the known-header cache so application code cannot
// observe a conflicting Host value as a second routing truth.
[[nodiscard]] std::string_view bound_host_field_value(const request_target_view& target_view, std::string_view value) noexcept {
    return target_view.form_ == http_request_target_form::absolute || target_view.form_ == http_request_target_form::authority ? target_view.authority_ : value;
}

// True if a whitespace-separated word of `line` looks like an HTTP-version:
// "HTTP/" in any case, or token "/" 1*DIGIT "." 1*DIGIT.
[[nodiscard]] bool names_http_version(std::string_view line) noexcept {
    while (!line.empty()) {
        const auto word_end = line.find_first_of(" \t\r\n");
        const auto word = line.substr(0, word_end);
        if (word.size() >= 5 && http_ascii_equals_ignore_case(word.substr(0, 5), "HTTP/")) {
            return true;
        }
        const auto name_size = http_token_prefix_size(word);
        const auto version = word.substr(name_size);
        const auto dot = version.find('.');
        const auto digits = [](std::string_view value) noexcept {
            return !value.empty() && std::ranges::all_of(value, [](char ch) noexcept {
                return ch >= '0' && ch <= '9';
            });
        };
        if (name_size != 0 && version.starts_with('/') && dot != std::string_view::npos && digits(version.substr(1, dot - 1)) && digits(version.substr(dot + 1))) {
            return true;
        }
        if (word_end == std::string_view::npos) {
            return false;
        }
        line.remove_prefix(word_end + 1);
    }
    return false;
}
}  // namespace

http1_server_request_parser::http1_server_request_parser() noexcept :
    request_(http_request_access::make()) {}

http1_server_request_parser::http1_server_request_parser(http1_server_request_parser_options options) :
    request_(http_request_access::make()),
    request_target_policy_(options.request_target_policy_) {
    if (!detail::is_valid_http_request_target_policy(request_target_policy_)) {
        throw std::invalid_argument("invalid HTTP/1 request target policy");
    }
}

http_request http1_server_request_parser::take_request() && noexcept {
    request_clean_ = true;
    return std::exchange(request_, http_request_access::make());
}

http1_request_body_plan http1_server_request_parser::take_body_plan() && noexcept {
    return std::exchange(body_plan_, http1_request_body_plan(http1_message_framing::no_content(), http_request_expectations{}));
}

http1_request_connection_plan http1_server_request_parser::take_connection_plan() && noexcept {
    return std::exchange(connection_plan_, http1_request_connection_plan::http11_close());
}

void http1_server_request_parser::reset() noexcept {
    if (!request_clean_) {
        http_request_access::clear_for_reuse(request_);
        request_clean_ = true;
    }
    body_plan_ = http1_request_body_plan(http1_message_framing::no_content(), http_request_expectations{});
    connection_plan_ = http1_request_connection_plan::http11_close();
    leading_bytes_ = 0;
    request_line_end_ = 0;
    scanned_bytes_ = 0;
    state_ = decoder_state::active;
}

http1_server_request_parse_result http1_server_request_parser::fail(http_parse_error error) noexcept {
    // A rejected head leaves the message boundary unknown and its content
    // unconsumed, so the connection cannot be reused (RFC 9112 sections 6.1
    // and 6.3). The request version may already have been accepted when a
    // later target/framing semantic check fails; preserve it so an HTTP/1.0
    // error response is not silently upgraded to HTTP/1.1.
    const auto connection_plan = connection_plan_.require_close();
    request_.reset();
    request_clean_ = true;
    connection_plan_ = connection_plan;
    state_ = decoder_state::failed;
    return http1_server_request_parse_result(0, http1_server_request_parse_failure(error));
}

http1_server_request_parse_result http1_server_request_parser::parse(borrowed_text buffer_text) & {
    const auto buffer = buffer_text.view();
    if (state_ != decoder_state::active) {
        throw std::logic_error("HTTP/1 request parser is not active");
    }
    // Bytes before header_search_offset were classified by an earlier call; a
    // shorter buffer discards the progress it no longer covers.
    const auto header_search_offset = std::min(scanned_bytes_, buffer.size());
    leading_bytes_ = std::min(leading_bytes_, header_search_offset);
    request_line_end_ = request_line_end_ <= header_search_offset ? request_line_end_ : 0;

    // Incomplete input allocates no descriptor storage. The plans return to
    // their defaults first so an allocation failure while binding descriptors
    // below cannot leave an earlier request's plans beside the new request.
    body_plan_ = http1_request_body_plan(http1_message_framing::no_content(), http_request_expectations{});
    connection_plan_ = http1_request_connection_plan::http11_close();
    if (!request_clean_) {
        http_request_access::clear_for_reuse(request_);
        request_clean_ = true;
    }

    const auto header_bytes = find_http_request_head_end(buffer, leading_bytes_, header_search_offset);
    if (header_bytes == std::string_view::npos) {
        if (request_line_end_ == 0) {
            if (const auto error = classify_http_request_line_prefix(buffer, leading_bytes_, header_search_offset, request_line_end_)) {
                return fail(*error);
            }
        }
        // A field section line ending in a bare LF can never complete the
        // CRLF-delimited head (RFC 9112 section 2.2); answer it at once rather
        // than waiting for the header timeout.
        if (request_line_end_ != 0 && has_http_bare_line_feed(buffer, std::max(request_line_end_, header_search_offset))) {
            return fail(http_parse_error::invalid_header);
        }
        if (buffer.size() >= max_http_header_bytes) {
            return fail(classify_head_cap(buffer, leading_bytes_, request_line_end_));
        }
        scanned_bytes_ = buffer.size();
        return http1_server_request_parse_result(0, decode_need_input{});
    }

    parsed_request_header_block block;
    if (const auto error = parse_http_header_block(buffer, leading_bytes_, header_bytes, block)) {
        return fail(*error);
    }

    // parse_http_header_block scans the method through the token table. Preserve the
    // exact wire token: method registration is extensible, while http_known_method is
    // only the framework's routing/response-semantics classification.
    request_clean_ = false;
    const auto method = block.method_.bind(buffer);
    http_request_access::set_method(request_, method);
    const auto known_method = request_.known_method();

    const auto target = block.target_.bind(buffer);
    http_request_access::set_target(request_, target);

    const auto protocol_version = block.protocol_version_;
    http_request_access::set_protocol_version(request_, protocol_version);
    // Publish the version-specific request contract before any validation that
    // can fail after the version line itself has been accepted. The final
    // disposition is already derived from the parsed Connection fields and is
    // tightened to close by body/response policy later.
    connection_plan_ = plan_http1_request_connection(protocol_version, block.connection_options_.close(), block.connection_options_.keep_alive());
    if (known_method == http_known_method::connect) {
        connection_plan_ = connection_plan_.with_tunnel_request();
    }
    // RFC 9110 10.1.4 obliges the TE sender to list "TE" in Connection; it does
    // not oblige the recipient to reject. The server never acts on TE (it does
    // not condition trailers on it), so a bare TE is simply ignored.

    request_target_view target_view;
    if (!parse_request_target(known_method, target, target_view, request_target_policy_)) {
        return fail(http_parse_error::invalid_request_target);
    }
    apply_parsed_request_target(request_, target_view);
    if (protocol_version == http_protocol_version::http11 && block.host_header_index_ < 0) {
        return fail(http_parse_error::missing_host);
    }
    const auto host_header_index = block.host_header_index_;

    const auto content_length = block.content_length_.value();
    const auto& transfer_encoding = block.transfer_encoding_.value();
    if (transfer_encoding.has_value() && content_length.has_value()) {
        return fail(http_parse_error::invalid_transfer_encoding);
    }

    if (known_method == http_known_method::connect) {
        // RFC 9110 section 9.3.6: CONNECT content has no defined meaning and
        // bytes after the head belong to the tunnel, so any content framing
        // leaves the message boundary ambiguous. A zero Content-Length frames
        // no content (RFC 9112 section 6.3). TRACE content (section 9.3.8) is
        // a sender prohibition only; its framing is unambiguous, so it is
        // framed and consumed like any other content.
        if (transfer_encoding.has_value()) {
            return fail(http_parse_error::invalid_transfer_encoding);
        }
        if (content_length.has_value() && *content_length != 0) {
            return fail(http_parse_error::invalid_content_length);
        }
    }

    const auto* final_chunked = transfer_encoding.has_value() ? transfer_encoding->final_chunked() : nullptr;
    if (transfer_encoding.has_value() && final_chunked == nullptr) {
        return fail(http_parse_error::invalid_transfer_encoding);
    }

    // RFC 9112 section 6.1: Transfer-Encoding in an HTTP/1.0 request must be treated
    // as faulty framing; the error path closes the connection after replying.
    if (transfer_encoding.has_value() && protocol_version == http_protocol_version::http10) {
        return fail(http_parse_error::invalid_transfer_encoding);
    }
    if (block.transfer_encoding_.unsupported()) {
        return fail(http_parse_error::unsupported_transfer_encoding);
    }

    const auto headers = block.headers_.view();
    http_request_access::reserve_headers_for_reuse(request_, headers.size());
    for (std::size_t i = 0; i < headers.size(); ++i) {
        const auto& header_value = headers[i];
        auto value = header_value.value_.bind(buffer);
        if (host_header_index >= 0 && i == static_cast<std::size_t>(host_header_index)) {
            value = bound_host_field_value(target_view, value);
        }
        if (!http_request_access::add_header(request_, http_header_view{header_value.name_.bind(buffer), value}, header_value.kind_)) {
            return fail(http_parse_error::header_too_large);
        }
    }

    auto expectations = block.expectations_;
    if (protocol_version == http_protocol_version::http10) {
        expectations.ignore_continue();
    }
    if (final_chunked != nullptr) {
        body_plan_ = http1_request_body_plan(http1_message_framing::chunked(final_chunked->transfer_codings()), expectations);
    } else if (content_length.has_value()) {
        if (*content_length > (std::numeric_limits<std::size_t>::max)()) {
            return fail(http_parse_error::invalid_content_length);
        }
        body_plan_ = http1_request_body_plan(http1_message_framing::known_length(*content_length), expectations);
    } else {
        body_plan_ = http1_request_body_plan(http1_message_framing::no_content(), expectations);
    }
    state_ = decoder_state::finished;
    return http1_server_request_parse_result(header_bytes, decode_complete{});
}

namespace {

[[nodiscard]] http_request make_http_request_impl(borrowed_text method, borrowed_text target, http_protocol_version protocol_version, borrowed_text explicit_scheme, borrowed_text explicit_authority, borrowed_text explicit_protocol, std::span<const http_header_view> headers, borrowed_span<std::byte> body, http_request_target_policy target_policy = http_request_target_policy::strict_rfc3986) {
    const auto method_view = method.view();
    const auto target_text = target.view();
    if (!is_valid_http_method_token(method_view)) {
        throw make_http_protocol_error(http_parse_error::invalid_request_line);
    }
    auto request = http_request_access::make();
    http_request_access::set_method(request, method_view);
    http_request_access::set_target(request, target_text);
    http_request_access::set_protocol_version(request, protocol_version);

    const bool binary_framing = protocol_version == http_protocol_version::http2 || protocol_version == http_protocol_version::http3;
    if (!explicit_protocol.empty() && (!binary_framing || request.known_method() != http_known_method::connect || !is_valid_http_header_name(explicit_protocol.view()))) {
        throw make_http_protocol_error(http_parse_error::invalid_request_line);
    }

    request_target_view target_view;
    if (!explicit_protocol.empty()) {
        if (!detail::is_valid_origin_form_target(target_text, target_policy)) {
            throw make_http_protocol_error(http_parse_error::invalid_request_target);
        }
        const auto separator = target_text.find('?');
        target_view.path_ = separator == std::string_view::npos ? target_text : target_text.substr(0, separator);
        target_view.query_ = separator == std::string_view::npos ? std::string_view{} : target_text.substr(separator + 1);
        target_view.form_ = protocol_version == http_protocol_version::http3 ? http_request_target_form::http3 : http_request_target_form::http2;
    } else if (!parse_request_target(request.known_method(), target_text, target_view, target_policy)) {
        throw make_http_protocol_error(http_parse_error::invalid_request_target);
    }
    if (!explicit_scheme.empty()) {
        if (!detail::is_valid_uri_scheme(explicit_scheme.view())) {
            throw make_http_protocol_error(http_parse_error::invalid_request_target);
        }
        target_view.scheme_ = explicit_scheme.view();
    }
    if (!explicit_authority.empty()) {
        const bool http_or_default_scheme = target_view.scheme_.empty() || http_ascii_equals_ignore_case(target_view.scheme_, "http") || http_ascii_equals_ignore_case(target_view.scheme_, "https");
        if (http_or_default_scheme ? !detail::is_valid_host_header(explicit_authority.view()) : !detail::is_valid_uri_authority(explicit_authority.view())) {
            throw make_http_protocol_error(http_parse_error::invalid_host);
        }
        target_view.authority_ = explicit_authority.view();
    }
    const bool rebind_host = target_view.form_ == http_request_target_form::absolute || target_view.form_ == http_request_target_form::authority || !explicit_authority.empty();
    if (binary_framing) {
        target_view.form_ = protocol_version == http_protocol_version::http3 ? http_request_target_form::http3 : http_request_target_form::http2;
    }

    // The same recipient field rules as the wire parsers: repeated singleton
    // fields such as Range or If-Range make the request invalid instead of
    // resolving to one of their lines.
    http_field_section_budget budget;
    detail::request_field_state fields(binary_framing ? detail::request_field_framing::binary : detail::request_field_framing::http1);
    static constexpr std::size_t inline_kind_capacity = 32;
    std::array<detail::http_field_kind, inline_kind_capacity> inline_kinds{};
    for (std::size_t i = 0; i < headers.size(); ++i) {
        const auto& header = headers[i];
        if (!is_valid_http_header_name(header.name()) || !is_valid_http_header_value(header.value())) {
            throw make_http_protocol_error(http_parse_error::invalid_header);
        }
        if (!budget.add_field(header.name(), header.value())) {
            throw make_http_protocol_error(http_parse_error::header_too_large);
        }
        const auto kind = detail::classify_http_field(header.name());
        if (i < inline_kind_capacity) {
            inline_kinds[i] = kind;
        }
        if (detail::validate_request_field(kind, header.value(), http_field_list_role::recipient, fields) != detail::request_field_status::ok) {
            throw make_http_protocol_error(kind == detail::http_field_kind::host ? http_parse_error::invalid_host : http_parse_error::invalid_header);
        }
        if (binary_framing && kind == detail::http_field_kind::host && !target_view.authority_.empty() && !detail::authority_matches_host(target_view.authority_, http_trim_ows(header.value()), detail::http_uri_scheme_default_port(target_view.scheme_))) {
            throw make_http_protocol_error(http_parse_error::invalid_host);
        }
    }

    apply_parsed_request_target(request, target_view);
    if (!explicit_protocol.empty()) {
        http_request_access::set_protocol(request, http_canonical_extended_connect_protocol(explicit_protocol));
    }
    http_request_access::reserve_headers(request, headers.size());
    for (std::size_t i = 0; i < headers.size(); ++i) {
        auto field = headers[i];
        const auto kind = i < inline_kind_capacity ? inline_kinds[i] : detail::classify_http_field(field.name());
        if (kind == detail::http_field_kind::host && rebind_host) {
            field = http_header_view{field.name(), target_view.authority_};
        }
        if (!http_request_access::add_header(request, field, kind)) {
            throw make_http_protocol_error(http_parse_error::header_too_large);
        }
    }
    http_request_access::set_body(request, body.view());
    return request;
}

}  // namespace

http_request make_http_request(borrowed_text method, borrowed_text target, argument_list<http_header_view> headers, borrowed_span<std::byte> body) {
    return make_http_request_impl(method, target, http_protocol_version::http11, {}, {}, {}, headers.span(), body);
}

http_request make_http_request(const http_request_options& options) {
    return make_http_request_impl(options.method_, options.target_, options.protocol_version_, options.scheme_, options.authority_, options.protocol_, options.headers_.view(), options.body_, options.request_target_policy_);
}

bool should_drop_invalid_cleartext_http1_input(std::string_view buffer, http_parse_error error) noexcept {
    if (error != http_parse_error::invalid_request_line && error != http_parse_error::unsupported_http_version) {
        return false;
    }

    buffer.remove_prefix(detail::http_request_leading_empty_line_bytes(buffer, 0));
    if (buffer.empty()) {
        return false;
    }
    // A first line that names an HTTP version shows the peer speaks HTTP and
    // earns the 400 of RFC 9112 sections 2.2 and 3, even when the line starts
    // with whitespace. Other input (TLS records, SSH banners) is dropped
    // silently; without a complete line, so is input whose first byte cannot
    // start a method.
    const auto line_end = buffer.find("\r\n");
    if (names_http_version(buffer.substr(0, line_end))) {
        return false;
    }
    return line_end != std::string_view::npos || !is_http_token_char(static_cast<unsigned char>(buffer.front()));
}

}  // namespace ruvia

namespace ruvia::detail {
namespace {

[[nodiscard]] http_header_slice make_slice(std::size_t offset, std::size_t length) noexcept {
    return http_header_slice{.offset_ = static_cast<std::uint32_t>(offset), .length_ = static_cast<std::uint32_t>(length)};
}

// The request line: method SP request-target SP HTTP-version CRLF (RFC 9112
// section 3.1). On success `cursor` sits on the first header field and the
// block carries the accepted protocol version.
[[nodiscard]] std::optional<http_parse_error> parse_request_line(std::string_view buffer, std::size_t headers_end, std::size_t& cursor_value, parsed_request_header_block& block) noexcept {
    const auto head_slice = buffer.substr(0, headers_end);
    const auto method_size = http_token_prefix_size(head_slice.substr(cursor_value));
    if (method_size == 0 || cursor_value + method_size >= headers_end || buffer[cursor_value + method_size] != ' ') {
        return http_parse_error::invalid_request_line;
    }
    block.method_ = make_slice(cursor_value, method_size);
    cursor_value += method_size + 1;

    const auto target_start = cursor_value;
    const auto target_space = head_slice.find(' ', target_start);
    if (target_space == std::string_view::npos || target_space == target_start) {
        return http_parse_error::invalid_request_line;
    }
    const auto target_slice = head_slice.substr(target_start, target_space - target_start);
    if (target_slice.find_first_of("\r\n") != std::string_view::npos) {
        return http_parse_error::invalid_request_line;
    }
    block.target_ = make_slice(target_start, target_space - target_start);
    cursor_value = target_space + 1;

    const auto version_start = cursor_value;
    if (headers_end - version_start >= 10 && buffer[version_start + 8] == '\r' && buffer[version_start + 9] == '\n') {
        const auto version_fast = head_slice.substr(version_start, 8);
        if (version_fast == "HTTP/1.1") {
            block.protocol_version_ = http_protocol_version::http11;
            cursor_value = version_start + 10;
            return std::nullopt;
        }
        if (version_fast == "HTTP/1.0") {
            block.protocol_version_ = http_protocol_version::http10;
            cursor_value = version_start + 10;
            return std::nullopt;
        }
    }
    while (cursor_value < headers_end && buffer[cursor_value] != '\r') {
        if (buffer[cursor_value] == '\n' || buffer[cursor_value] == ' ') {
            return http_parse_error::invalid_request_line;
        }
        ++cursor_value;
    }
    if (cursor_value == version_start || cursor_value + 1 >= headers_end || buffer[cursor_value + 1] != '\n') {
        return http_parse_error::invalid_request_line;
    }
    const auto version = buffer.substr(version_start, cursor_value - version_start);
    cursor_value += 2;

    const auto parsed_version = parse_http1_version(version);
    if (parsed_version == http1_version_parse_result::invalid) {
        return http_parse_error::invalid_request_line;
    }
    if (parsed_version == http1_version_parse_result::unsupported) {
        return http_parse_error::unsupported_http_version;
    }
    block.protocol_version_ = parsed_version == http1_version_parse_result::http10 ? http_protocol_version::http10 : http_protocol_version::http11;
    return std::nullopt;
}

// What one request header means on HTTP/1: the shared semantic validator
// decides whether the value is acceptable, and the HTTP/1-specific fields are
// parsed into typed state on the block. Finding the bytes is the loop's job
// below; every rule about what they mean is here.
[[nodiscard]] std::optional<http_parse_error> apply_request_header(http_field_kind kind, std::string_view value, bool ignore_upgrade, parsed_request_header_block& block) {
    if (validate_request_field(kind, value, http_field_list_role::recipient, block.fields_) != request_field_status::ok) {
        return kind == http_field_kind::host ? http_parse_error::invalid_host : http_parse_error::invalid_header;
    }
    switch (kind) {
        case http_field_kind::content_length:
            if (const auto error = parse_http1_content_length_field<http_parse_error>(value, block.content_length_)) {
                return error;
            }
            break;
        case http_field_kind::transfer_encoding:
            if (const auto error = parse_http1_transfer_encoding_field<http_parse_error>(value, block.transfer_encoding_)) {
                return error;
            }
            break;
        case http_field_kind::connection:
            if (block.connection_options_.parse_field(value, http_connection_field_role::request_recipient) != http_field_list_parse_status::ok) {
                return http_parse_error::invalid_connection;
            }
            break;
        case http_field_kind::expect:
            block.expectations_.update(value);
            break;
        case http_field_kind::upgrade:
            // RFC 9110 section 7.8 requires a server to ignore Upgrade in
            // an HTTP/1.0 request. The bytes still have to be a valid
            // generic field value, but Upgrade-specific grammar must not
            // turn an otherwise valid HTTP/1.0 request into a 400.
            if (!ignore_upgrade && http_upgrade_protocols{}.parse_field(value, http_field_list_role::recipient) != http_field_list_parse_status::ok) {
                return http_parse_error::invalid_upgrade;
            }
            break;
        default:
            break;
    }

    return std::nullopt;
}

// The header section: one field line at a time, name and value delimited by
// ':' and CRLF with optional whitespace trimmed off the value.
[[nodiscard]] std::optional<http_parse_error> parse_header_fields(std::string_view buffer, std::size_t headers_end, std::size_t cursor_value, bool ignore_upgrade, parsed_request_header_block& block) {
    buffer = buffer.substr(0, headers_end);
    while (cursor_value < headers_end) {
        // The field-count rule of http_field_section_budget.
        if (block.headers_.size() == max_http_header_fields) {
            return http_parse_error::header_too_large;
        }
        const auto field = scan_http1_field_line(buffer, cursor_value);
        if (!field) {
            return http_parse_error::invalid_header;
        }
        const auto name = field->name();
        const auto value = field->value();

        const auto kind = classify_http_field(name);
        if (const auto error = apply_request_header(kind, value, ignore_upgrade, block)) {
            return error;
        }

        block.headers_.append(parsed_request_header_slot{.name_ = make_slice(static_cast<std::size_t>(name.data() - buffer.data()), name.size()), .value_ = make_slice(static_cast<std::size_t>(value.data() - buffer.data()), value.size()), .kind_ = kind});
        if (kind == http_field_kind::host) {
            block.host_header_index_ = static_cast<known_request_header_index_type>(block.headers_.size() - 1);
        }
    }

    return std::nullopt;
}

}  // namespace

std::size_t http_request_leading_empty_line_bytes(std::string_view buffer, std::size_t skipped) noexcept {
    buffer = buffer.substr(0, max_http_header_bytes);
    auto cursor_value = std::min(skipped, buffer.size());
    while (buffer.substr(cursor_value).starts_with("\r\n")) {
        cursor_value += 2;
    }
    return cursor_value;
}

std::size_t find_http_request_head_end(std::string_view buffer, std::size_t& leading_bytes, std::size_t search_offset) noexcept {
    leading_bytes = http_request_leading_empty_line_bytes(buffer, leading_bytes);
    if (leading_bytes >= max_http_header_bytes) {
        return std::string_view::npos;
    }
    const auto head_end = find_http_header_end(buffer.substr(leading_bytes, max_http_header_bytes - leading_bytes), search_offset > leading_bytes ? search_offset - leading_bytes : 0);
    return head_end == std::string_view::npos ? head_end : leading_bytes + head_end;
}

std::optional<http_parse_error> classify_http_request_line_prefix(std::string_view buffer, std::size_t leading_bytes, std::size_t search_offset, std::size_t& request_line_end) noexcept {
    buffer = buffer.substr(0, max_http_header_bytes);
    if (leading_bytes >= buffer.size()) {
        return std::nullopt;
    }
    // The leading scan stops at a lone CR that may still become an empty line.
    if (buffer[leading_bytes] == '\r' && leading_bytes + 1 == buffer.size()) {
        return std::nullopt;
    }
    if (!is_http_token_char(static_cast<unsigned char>(buffer[leading_bytes]))) {
        return http_parse_error::invalid_request_line;
    }
    const auto line_feed = buffer.find('\n', std::max(leading_bytes, search_offset));
    if (line_feed == std::string_view::npos) {
        return std::nullopt;
    }
    parsed_request_header_block block;
    auto cursor_value = leading_bytes;
    if (const auto error = parse_request_line(buffer, line_feed + 1, cursor_value, block)) {
        return error;
    }
    request_line_end = cursor_value;
    return std::nullopt;
}

std::optional<http_parse_error> parse_http_header_block(std::string_view buffer, std::size_t leading_bytes, std::size_t header_bytes, parsed_request_header_block& block) {
    const auto headers_end = header_bytes - 2;
    auto cursor_value = leading_bytes;
    if (const auto error = parse_request_line(buffer, headers_end, cursor_value, block)) {
        return error;
    }
    return parse_header_fields(buffer, headers_end, cursor_value, block.protocol_version_ == http_protocol_version::http10, block);
}

}  // namespace ruvia::detail
