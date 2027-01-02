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

#include "fields/http_field_kind.h"
#include "fields/http_field_validation.h"
#include "http1/http1_head.h"
#include "message/http_connection_fields.h"
#include "message/http_message_access.h"
#include "message/http_message_framing_fields.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http1_connection_plan.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_message.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"
#include "uri/http_uri_syntax.h"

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
    http1_transfer_encoding_fields transfer_encoding_;
};

struct finalized_request_framing final {
    http1_message_framing framing_;
    http_request_expectations expectations_;
};

// RFC 9112 section 2.2: skip leading CRLF empty lines, not bare LF.
// They count toward the head limit. Resume after the already skipped bytes.
[[nodiscard]] std::size_t http_request_leading_empty_line_bytes(std::string_view buffer, std::size_t skipped) noexcept;
[[nodiscard]] tl::expected<parsed_request_line, http_parse_error> parse_request_line(std::string_view line) noexcept;
[[nodiscard]] std::optional<http_parse_error> scan_request_line(std::string_view prefix, std::size_t& leading_bytes, std::size_t scanned_bytes, std::size_t& request_line_end, std::uint16_t& method_bytes, http_protocol_version& line_version) noexcept;
[[nodiscard]] std::optional<http_parse_error> parse_header_fields(std::string_view section, http_protocol_version version, parsed_request_header_block& block, http_request_access::header_writer& writer);
[[nodiscard]] tl::expected<finalized_request_framing, http_parse_error> finalize_request_framing(http_known_method known_method, http_protocol_version protocol_version, const parsed_request_header_block& block) noexcept;

}  // namespace
}  // namespace ruvia::detail

namespace ruvia {
namespace {

using ruvia::detail::http_request_access;
using ruvia::detail::parse_header_fields;
using ruvia::detail::parse_request_line;
using ruvia::detail::parse_request_target;
using ruvia::detail::parsed_request_header_block;

// RFC 9112 §3: distinguish a method that can never fit even the shortest
// request line (501) from a target that leaves no room for the version (414).
[[nodiscard]] http_parse_error classify_head_cap(std::string_view buffer, std::size_t leading_bytes, std::size_t request_line_end) noexcept {
    buffer = buffer.substr(0, ruvia::max_http_header_bytes);
    if (request_line_end != 0 || leading_bytes >= buffer.size()) {
        return http_parse_error::header_too_large;
    }
    const auto line = buffer.substr(leading_bytes);
    const auto method_end = http_token_prefix_size(line);
    if (method_end < line.size() && line[method_end] != ' ') {
        return http_parse_error::invalid_request_line;
    }
    constexpr auto shortest_tail = std::string_view(" /").size() + detail::request_line_suffix_bytes;
    if (method_end > max_http_header_bytes - shortest_tail) {
        return http_parse_error::method_too_long;
    }
    if (method_end + 1 >= line.size()) {
        return http_parse_error::header_too_large;
    }
    const auto target_end = line.find_first_of(" \r\n", method_end + 1);
    if (target_end == std::string_view::npos || (target_end > method_end + 1 && line[target_end] == ' ' && line.size() - target_end < detail::request_line_suffix_bytes)) {
        return http_parse_error::uri_too_long;
    }
    return http_parse_error::header_too_large;
}

// True if a whitespace-separated word of `line` looks like an HTTP-version:
// "HTTP/" in any case, or token "/" 1*DIGIT "." 1*DIGIT.
[[nodiscard]] bool names_http_version(std::string_view line) noexcept {
    while (!line.empty()) {
        // RFC 9112 §3 includes VT and FF among possible word boundaries.
        // Recognize the peer as HTTP without relaxing request-line parsing.
        const auto word_end = line.find_first_of(" \t\v\f\r\n");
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
    const auto fail = [this, prefix](http_parse_error error) noexcept {
        // Even an error response to HEAD ends at the empty line (RFC 9112
        // section 6.3). The target can exceed the cap before the line ends,
        // so recognize the exact method and SP without borrowing the input.
        http_request_access::reset(request_);
        if (prefix.substr(leading_bytes_).starts_with("HEAD ")) {
            http_request_access::set_method(request_, "HEAD", http_known_method::head);
        }
        http_request_access::set_protocol_version(request_, connection_plan_.protocol_version());
        request_clean_ = false;
        connection_plan_ = plan_http1_request_connection(connection_plan_.protocol_version(), {.close_ = true}, request_.known_method());
        state_ = codec_state::failed;
        return http1_server_request_parse_result(0, http1_server_request_parse_failure(error));
    };
    if (request_line_end_ == 0) {
        if (const auto error = detail::scan_request_line(prefix, leading_bytes_, scanned_bytes_, request_line_end_, method_bytes_, line_version_)) {
            return fail(*error);
        }
        if (request_line_end_ != 0) {
            // Preserve the accepted request version before any header-section
            // failure so an HTTP/1.0 error response is not upgraded to HTTP/1.1.
            connection_plan_ = plan_http1_request_connection(line_version_, {.close_ = true});
        }
    }

    const auto scan = request_line_end_ != 0 ? detail::scan_http1_field_section(prefix, (std::max)(request_line_end_, scanned_bytes_)) : detail::http1_field_section_scan{};
    const auto header_bytes = scan.head_bytes_;
    if (header_bytes == std::string_view::npos) {
        if (scan.invalid_line_ending_) {
            return fail(http_parse_error::invalid_header);
        }
        // Keep the method/target distinction until the request line is known.
        if (request_line_end_ == 0 ? buffer.size() >= max_http_header_bytes : !detail::http1_section_can_finish(prefix)) {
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
    // RFC 9110 10.1.4 obliges the TE sender to list "TE" in Connection; it does
    // not oblige the recipient to reject. The server never acts on TE (it does
    // not condition trailers on it), so a bare TE is simply ignored.

    http_request_target_view target_view;
    if (!parse_request_target(known_method, target, target_view, request_target_policy_)) {
        return fail(http_parse_error::invalid_request_target);
    }
    http_request_access::apply_target_view(request_, target_view);
    if (target_view.form_ == http_request_target_form::absolute || target_view.form_ == http_request_target_form::authority) {
        writer.bind_host(target_view.authority_);
    }
    if (protocol_version == http_protocol_version::http11 && !block.fields_.seen(detail::http_field_kind::host)) {
        return fail(http_parse_error::missing_host);
    }

    const auto framing = detail::finalize_request_framing(known_method, protocol_version, block);
    if (!framing) {
        return fail(framing.error());
    }
    // Only a complete head can authorize reuse or a CONNECT handoff.
    connection_plan_ = plan_http1_request_connection(protocol_version, {.close_ = block.connection_options_.close(), .keep_alive_ = block.connection_options_.keep_alive()}).bind_request_method(known_method);
    body_plan_ = http1_request_body_plan(framing->framing_, framing->expectations_);
    state_ = codec_state::finished;
    return http1_server_request_parse_result(header_bytes, decode_complete{});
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
[[nodiscard]] std::optional<http_parse_error> apply_request_header(const http_field_classification& field, std::string_view value, http_protocol_version version, parsed_request_header_block& block) {
    const auto kind = field.kind_;
    if (block.fields_.validate(field, value) != request_field_status::ok) {
        return kind == http_field_kind::host ? http_parse_error::invalid_host : http_parse_error::invalid_header;
    }
    switch (kind) {
        case http_field_kind::content_length:
            if (const auto error = parse_http1_content_length_field<http_parse_error>(value, block.content_length_)) {
                return error;
            }
            break;
        case http_field_kind::transfer_encoding:
            if (!block.transfer_encoding_.parse_field(value)) {
                return http_parse_error::invalid_transfer_encoding;
            }
            break;
        case http_field_kind::connection:
            if (block.connection_options_.parse_field(value, http_connection_field_role::request_recipient) != http_field_list_parse_status::ok) {
                return http_parse_error::invalid_connection;
            }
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
        const auto& classification = classify_http_field_name(field->name());
        if (const auto error = apply_request_header(classification, field->value(), version, block)) {
            return error;
        }
        writer.append(*field, classification.kind_);
    }
    if (!block.transfer_encoding_.pending_.empty()) {
        return http_parse_error::invalid_transfer_encoding;
    }
    if (!block.fields_.received_lists_complete()) {
        return http_parse_error::invalid_header;
    }
    return std::nullopt;
}

std::optional<http_parse_error> scan_request_line(std::string_view prefix, std::size_t& leading_bytes, std::size_t scanned_bytes, std::size_t& request_line_end, std::uint16_t& method_bytes, http_protocol_version& line_version) noexcept {
    leading_bytes = http_request_leading_empty_line_bytes(prefix, leading_bytes);
    const auto start = prefix.substr(leading_bytes);
    const auto offset = (std::max)(leading_bytes, scanned_bytes);
    const auto lf = prefix.find('\n', offset);
    if (lf != std::string_view::npos) {
        const auto line = parse_request_line(start.substr(0, lf + 1 - leading_bytes));
        if (!line) {
            return line.error();
        }
        request_line_end = lf + 1;
        method_bytes = line->method_bytes_;
        line_version = line->protocol_version_;
    } else if (http1_has_bare_cr(prefix, offset) || (!start.empty() && start != "\r" && !is_http_token_char(static_cast<unsigned char>(start.front())))) {
        // A lone CR may still complete another leading empty line.
        return http_parse_error::invalid_request_line;
    }
    return std::nullopt;
}

tl::expected<finalized_request_framing, http_parse_error> finalize_request_framing(http_known_method known_method, http_protocol_version protocol_version, const parsed_request_header_block& block) noexcept {
    const auto content_length = block.content_length_.value();
    const auto& transfer_encoding = block.transfer_encoding_.parsed_.value();
    if (transfer_encoding.has_value() && content_length.has_value()) {
        return tl::unexpected(http_parse_error::invalid_transfer_encoding);
    }
    if (known_method == http_known_method::connect) {
        // RFC 9110 section 9.3.6: CONNECT content has no defined meaning and
        // bytes after the head belong to the tunnel, so any content framing
        // leaves the message boundary ambiguous. A zero Content-Length frames
        // no content (RFC 9112 section 6.3). TRACE content (section 9.3.8) is
        // a sender prohibition only; its framing is unambiguous, so it is
        // framed and consumed like any other content.
        if (transfer_encoding.has_value()) {
            return tl::unexpected(http_parse_error::invalid_transfer_encoding);
        }
        if (content_length.has_value() && *content_length != 0) {
            return tl::unexpected(http_parse_error::invalid_content_length);
        }
    }
    const auto* final_chunked = transfer_encoding.has_value() ? transfer_encoding->final_chunked() : nullptr;
    if (transfer_encoding.has_value() && final_chunked == nullptr) {
        return tl::unexpected(http_parse_error::invalid_transfer_encoding);
    }
    // RFC 9112 section 6.1: Transfer-Encoding in an HTTP/1.0 request must be treated
    // as faulty framing; the error path closes the connection after replying.
    if (transfer_encoding.has_value() && protocol_version == http_protocol_version::http10) {
        return tl::unexpected(http_parse_error::invalid_transfer_encoding);
    }
    if (block.transfer_encoding_.parsed_.unsupported()) {
        return tl::unexpected(http_parse_error::unsupported_transfer_encoding);
    }
    auto expectations = block.fields_.expectations();
    if (protocol_version == http_protocol_version::http10) {
        expectations.ignore_continue();
    }
    if (final_chunked != nullptr) {
        return finalized_request_framing{http1_message_framing::chunked(final_chunked->transfer_codings()), expectations};
    }
    if (content_length.has_value()) {
        if (*content_length > (std::numeric_limits<std::size_t>::max)()) {
            return tl::unexpected(http_parse_error::invalid_content_length);
        }
        return finalized_request_framing{http1_message_framing::known_length(*content_length), expectations};
    }
    return finalized_request_framing{http1_message_framing::no_content(), expectations};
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
