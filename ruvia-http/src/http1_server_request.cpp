#include "ruvia/http1_server_request.h"

#include <algorithm>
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

namespace {

// SP HTTP-version CRLF has the same width for every accepted minor version.
constexpr auto request_line_suffix_bytes = std::string_view(" HTTP/1.1\r\n").size();

struct parsed_request_line final {
    std::uint16_t method_bytes_;
    http_protocol_version protocol_version_;
};

struct parsed_request_header_block final {
    http_connection_options connection_options_;
    http_content_length_state content_length_;
    request_field_state fields_{request_field_framing::http1, http_field_list_role::recipient};
    http_transfer_encoding_state transfer_encoding_;
    http_request_expectations expectations_;
};

// RFC 9112 section 2.2: skip leading CRLF empty lines, not bare LF.
// They count toward the head limit. Resume after the already skipped bytes.
[[nodiscard]] std::size_t http_request_leading_empty_line_bytes(std::string_view buffer, std::size_t skipped) noexcept;
[[nodiscard]] tl::expected<parsed_request_line, http_parse_error> parse_request_line(std::string_view line) noexcept;
[[nodiscard]] std::optional<http_parse_error> parse_header_fields(std::string_view section, http_protocol_version version, parsed_request_header_block& block, http_request_access::header_writer& writer);

}  // namespace
}  // namespace ruvia::detail

namespace ruvia {
namespace {

using ruvia::detail::http_request_access;
using ruvia::detail::parse_header_fields;
using ruvia::detail::parse_request_line;
using ruvia::detail::parse_request_target;
using ruvia::detail::parsed_request_header_block;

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

void apply_parsed_request_target(http_request& request, const http_request_target_view& target_view) noexcept {
    http_request_access::set_path(request, target_view.path_);
    http_request_access::set_query_string(request, target_view.query_);
    http_request_access::set_scheme(request, target_view.scheme_);
    http_request_access::set_authority(request, target_view.authority_);
    http_request_access::set_target_form(request, target_view.form_);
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

http1_parsed_request http1_server_request_parser::take_parsed_request() && noexcept {
    request_clean_ = true;
    return {
        .request_ = std::exchange(request_, http_request_access::make()),
        .body_plan_ = std::exchange(body_plan_, http1_request_body_plan(http1_message_framing::no_content(), http_request_expectations{})),
        .connection_plan_ = std::exchange(connection_plan_, http1_request_connection_plan::http11_close()),
    };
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
    field_lines_ = 0;
    state_ = codec_state::active;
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
    state_ = codec_state::failed;
    return http1_server_request_parse_result(0, http1_server_request_parse_failure(error));
}

http1_server_request_parse_result http1_server_request_parser::parse(borrowed_text buffer_text) & {
    const auto buffer = buffer_text.view();
    if (state_ != codec_state::active) {
        throw std::logic_error("HTTP/1 request parser is not active");
    }
    // An allocation failure can leave a partially populated request. A
    // shortened prefix no longer has a matching count of completed lines.
    if (!request_clean_ || buffer.size() < scanned_bytes_) {
        reset();
    }
    const auto prefix = buffer.substr(0, max_http_header_bytes);
    if (request_line_end_ == 0) {
        leading_bytes_ = detail::http_request_leading_empty_line_bytes(prefix, leading_bytes_);
        const auto start = prefix.substr(leading_bytes_);
        const auto lf = prefix.find('\n', (std::max)(leading_bytes_, scanned_bytes_));
        if (lf != std::string_view::npos) {
            const auto line = parse_request_line(start.substr(0, lf + 1 - leading_bytes_));
            if (!line) {
                return fail(line.error());
            }
            request_line_end_ = lf + 1;
            method_bytes_ = line->method_bytes_;
            line_version_ = line->protocol_version_;
            // Preserve the accepted request version before any header-section
            // failure so an HTTP/1.0 error response is not upgraded to HTTP/1.1.
            connection_plan_ = plan_http1_request_connection(line_version_, {.close_ = true});
        } else if (!start.empty() && start != "\r" && !is_http_token_char(static_cast<unsigned char>(start.front()))) {
            // A lone CR may still complete another leading empty line.
            return fail(http_parse_error::invalid_request_line);
        }
    }

    const auto scan = request_line_end_ != 0 ? detail::scan_http1_field_section(prefix, (std::max)(request_line_end_, scanned_bytes_)) : detail::http1_field_section_scan{};
    const auto header_bytes = scan.head_bytes_;
    if (header_bytes == std::string_view::npos) {
        if (scan.bare_lf_) {
            return fail(http_parse_error::invalid_header);
        }
        if (buffer.size() >= max_http_header_bytes) {
            return fail(classify_head_cap(prefix, leading_bytes_, request_line_end_));
        }
        // Even a one-byte line per LF fits below the head byte cap.
        field_lines_ = static_cast<std::uint16_t>(field_lines_ + scan.lines_);
        scanned_bytes_ = buffer.size();
        return http1_server_request_parse_result(0, decode_need_input{});
    }

    const auto field_section = prefix.substr(request_line_end_, header_bytes - request_line_end_ - 2);
    const auto protocol_version = line_version_;
    request_clean_ = false;
    http_request_access::header_writer writer(request_, (std::min)(max_http_header_fields, field_lines_ + scan.lines_));
    parsed_request_header_block block;
    if (const auto error = parse_header_fields(field_section, protocol_version, block, writer)) {
        return fail(*error);
    }

    // Rebind the validated request line to this buffer, not a prior prefix.
    const auto target_start = leading_bytes_ + method_bytes_ + 1;
    const auto target = prefix.substr(target_start, request_line_end_ - detail::request_line_suffix_bytes - target_start);
    http_request_access::set_method(request_, prefix.substr(leading_bytes_, method_bytes_));
    const auto known_method = request_.known_method();
    http_request_access::set_target(request_, target);
    http_request_access::set_protocol_version(request_, protocol_version);
    // Publish the version-specific request contract before any validation that
    // can fail after the version line itself has been accepted. The final
    // disposition is already derived from the parsed Connection fields and is
    // tightened to close by body/response policy later.
    connection_plan_ = plan_http1_request_connection(protocol_version, {.close_ = block.connection_options_.close(), .keep_alive_ = block.connection_options_.keep_alive()});
    if (known_method == http_known_method::connect) {
        connection_plan_ = connection_plan_.with_tunnel_request();
    }
    // RFC 9110 10.1.4 obliges the TE sender to list "TE" in Connection; it does
    // not oblige the recipient to reject. The server never acts on TE (it does
    // not condition trailers on it), so a bare TE is simply ignored.

    http_request_target_view target_view;
    if (!parse_request_target(known_method, target, target_view, request_target_policy_)) {
        return fail(http_parse_error::invalid_request_target);
    }
    apply_parsed_request_target(request_, target_view);
    if (target_view.form_ == http_request_target_form::absolute || target_view.form_ == http_request_target_form::authority) {
        writer.bind_host(target_view.authority_);
    }
    if (protocol_version == http_protocol_version::http11 && !block.fields_.seen(detail::http_field_kind::host)) {
        return fail(http_parse_error::missing_host);
    }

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
    state_ = codec_state::finished;
    return http1_server_request_parse_result(header_bytes, decode_complete{});
}

namespace {

[[nodiscard]] tl::expected<http_request, http_parse_error> make_http_request_impl(borrowed_text method, borrowed_text target, http_protocol_version protocol_version, borrowed_text explicit_scheme, borrowed_text explicit_authority, borrowed_text explicit_protocol, std::span<const http_header_view> headers, borrowed_span<std::byte> body, http_request_target_policy target_policy = http_request_target_policy::strict_rfc3986) {
    if (!detail::is_valid_http_protocol_version(protocol_version)) {
        return tl::unexpected(http_parse_error::unsupported_http_version);
    }
    const auto method_view = method.view();
    const auto target_text = target.view();
    if (!is_valid_http_method_token(method_view)) {
        return tl::unexpected(http_parse_error::invalid_request_line);
    }
    auto request = http_request_access::make();
    http_request_access::set_method(request, method_view);
    http_request_access::set_target(request, target_text);
    http_request_access::set_protocol_version(request, protocol_version);

    const bool binary_framing = protocol_version == http_protocol_version::http2 || protocol_version == http_protocol_version::http3;
    if (!explicit_protocol.empty() && (!binary_framing || request.known_method() != http_known_method::connect || !is_valid_http_header_name(explicit_protocol.view()))) {
        return tl::unexpected(http_parse_error::invalid_request_line);
    }

    http_request_target_view target_view;
    if (!explicit_protocol.empty()) {
        const auto parts = detail::parse_uri_path_query(target_text, detail::uri_path_kind::origin_form, target_policy);
        if (!parts) {
            return tl::unexpected(http_parse_error::invalid_request_target);
        }
        target_view.path_ = parts->path_;
        target_view.query_ = parts->query().value_or(std::string_view{});
    } else if (!parse_request_target(request.known_method(), target_text, target_view, target_policy)) {
        return tl::unexpected(http_parse_error::invalid_request_target);
    }
    if (!explicit_scheme.empty()) {
        if (!detail::is_valid_uri_scheme(explicit_scheme.view())) {
            return tl::unexpected(http_parse_error::invalid_request_target);
        }
        target_view.scheme_ = explicit_scheme.view();
    }
    if (!explicit_authority.empty()) {
        const bool http_or_default_scheme = target_view.scheme_.empty() || http_ascii_equals_ignore_case(target_view.scheme_, "http") || http_ascii_equals_ignore_case(target_view.scheme_, "https");
        if (http_or_default_scheme ? !detail::is_valid_host_header(explicit_authority.view()) : !detail::is_valid_uri_authority(explicit_authority.view())) {
            return tl::unexpected(http_parse_error::invalid_host);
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
    detail::request_field_state fields(binary_framing ? detail::request_field_framing::binary : detail::request_field_framing::http1, http_field_list_role::recipient);
    http_request_access::header_writer writer(request, (std::min)(headers.size(), max_http_header_fields));
    for (const auto& header : headers) {
        const auto& field = detail::classify_http_field_name(header.name());
        if (!field.valid_name(header.name()) || !is_valid_http_header_value(header.value())) {
            return tl::unexpected(http_parse_error::invalid_header);
        }
        if (!budget.add_field(header.name(), header.value())) {
            return tl::unexpected(http_parse_error::header_too_large);
        }
        const auto kind = field.kind_;
        if (fields.validate(kind, header.value()) != detail::request_field_status::ok) {
            return tl::unexpected(kind == detail::http_field_kind::host ? http_parse_error::invalid_host : http_parse_error::invalid_header);
        }
        if (binary_framing && kind == detail::http_field_kind::host && !target_view.authority_.empty() && !detail::authority_matches_host(target_view.authority_, header.value(), detail::http_uri_scheme_default_port(target_view.scheme_))) {
            return tl::unexpected(http_parse_error::invalid_host);
        }
        writer.append(header, kind);
    }

    apply_parsed_request_target(request, target_view);
    if (!explicit_protocol.empty()) {
        http_request_access::set_protocol(request, http_canonical_extended_connect_protocol(explicit_protocol));
    }
    if (rebind_host) {
        writer.bind_host(target_view.authority_);
    }
    http_request_access::set_body(request, body.view());
    return request;
}

}  // namespace

tl::expected<http_request, http_parse_error> make_http_request(borrowed_text method, borrowed_text target, argument_list<http_header_view> headers, borrowed_span<std::byte> body) {
    return make_http_request_impl(method, target, http_protocol_version::http11, {}, {}, {}, headers.span(), body);
}

tl::expected<http_request, http_parse_error> make_http_request(const http_request_options& options) {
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

// RFC 9112 §3. The first LF has arrived. Keep only the method length and
// version until the entire head is available.
tl::expected<parsed_request_line, http_parse_error> parse_request_line(std::string_view head) noexcept {
    const auto method_size = http_token_prefix_size(head);
    if (method_size == 0 || method_size == head.size() || head[method_size] != ' ') {
        return tl::unexpected(http_parse_error::invalid_request_line);
    }
    const auto target_start = method_size + 1;
    if (head.size() <= target_start + request_line_suffix_bytes || !head.ends_with("\r\n")) {
        return tl::unexpected(http_parse_error::invalid_request_line);
    }
    const auto target_end = head.size() - request_line_suffix_bytes;
    if (head[target_end] != ' ') {
        return tl::unexpected(http_parse_error::invalid_request_line);
    }
    // The first LF delimits head. No embedded SP or CR may precede the suffix.
    const auto target = head.substr(target_start, target_end - target_start);
    if (std::any_of(target.begin(), target.end(), [](char ch) noexcept {
        return ch == ' ' || ch == '\r';
    })) {
        return tl::unexpected(http_parse_error::invalid_request_line);
    }
    const auto version = parse_http1_version(head.substr(target_end + 1, 8));
    if (version == http1_version_parse_result::invalid) {
        return tl::unexpected(http_parse_error::invalid_request_line);
    }
    if (version == http1_version_parse_result::unsupported) {
        return tl::unexpected(http_parse_error::unsupported_http_version);
    }
    return parsed_request_line{.method_bytes_ = static_cast<std::uint16_t>(method_size), .protocol_version_ = version == http1_version_parse_result::http10 ? http_protocol_version::http10 : http_protocol_version::http11};
}

// What one request header means on HTTP/1: the shared semantic validator
// decides whether the value is acceptable, and the HTTP/1-specific fields are
// parsed into typed state on the block. Finding the bytes is the loop's job
// below; every rule about what they mean is here.
[[nodiscard]] std::optional<http_parse_error> apply_request_header(http_field_kind kind, std::string_view value, http_protocol_version version, parsed_request_header_block& block) {
    if (block.fields_.validate(kind, value) != request_field_status::ok) {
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
            if (version != http_protocol_version::http10 && http_upgrade_protocols{}.parse_field(value, http_field_list_role::recipient) != http_field_list_parse_status::ok) {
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
std::optional<http_parse_error> parse_header_fields(std::string_view section, http_protocol_version version, parsed_request_header_block& block, http_request_access::header_writer& writer) {
    std::size_t cursor_value = 0;
    while (cursor_value < section.size()) {
        if (writer.full()) {
            return http_parse_error::header_too_large;
        }
        const auto field = scan_http1_field_line(section, cursor_value);
        if (!field) {
            return http_parse_error::invalid_header;
        }
        const auto kind = classify_http_field_name(field->name()).kind_;
        if (const auto error = apply_request_header(kind, field->value(), version, block)) {
            return error;
        }
        writer.append(*field, kind);
    }

    return std::nullopt;
}

std::size_t http_request_leading_empty_line_bytes(std::string_view buffer, std::size_t skipped) noexcept {
    buffer = buffer.substr(0, max_http_header_bytes);
    auto cursor_value = (std::min)(skipped, buffer.size());
    while (buffer.substr(cursor_value).starts_with("\r\n")) {
        cursor_value += 2;
    }
    return cursor_value;
}

}  // namespace
}  // namespace ruvia::detail
