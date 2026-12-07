#include "ruvia/http_connect_udp.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "http_connection_fields.h"
#include "http_field_kind.h"
#include "http_message_access.h"
#include "http_message_framing_fields.h"
#include "http_uri_syntax.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http1_connection_plan.h"
#include "ruvia/http1_server_response.h"
#include "ruvia/http_authority.h"
#include "ruvia/http_capsule.h"
#include "ruvia/http_header.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/ip_address.h"
#include "ruvia/url_encoding.h"

namespace ruvia {

http_connect_udp_target::http_connect_udp_target(std::string host, port_number port) noexcept :
    host_(std::move(host)),
    port_(port) {}

namespace {
constexpr std::string_view masque_udp_prefix{"/.well-known/masque/udp/"};
bool valid_host(std::string_view host) {
    return !host.empty() && host.find('%') == std::string_view::npos && (host.find(':') != std::string_view::npos ? detail::parse_ipv6_address(host).has_value() : detail::is_valid_reg_name(host));
}

[[nodiscard]] std::optional<port_number> parse_connect_udp_port(std::string_view encoded) noexcept {
    constexpr auto max_port = (std::numeric_limits<std::uint16_t>::max)();
    std::uint32_t port = 0;
    for (std::size_t index = 0; index < encoded.size(); ++index) {
        char digit = encoded[index];
        if (digit == '%') {
            const auto decoded = decode_percent_byte(encoded, index);
            if (!decoded) {
                return std::nullopt;
            }
            digit = static_cast<char>(*decoded);
            index += 2;
        }
        if (!detail::is_decimal_digit(digit)) {
            return std::nullopt;
        }
        // The previous value fit in 16 bits, so one more digit fits in uint32_t.
        port = port * 10 + static_cast<std::uint32_t>(digit - '0');
        if (port > max_port) {
            return std::nullopt;
        }
    }
    if (port == 0) {
        return std::nullopt;
    }
    return port_number(static_cast<std::uint16_t>(port));
}

// RFC 9297 section 3.2: these statuses cannot start the Capsule Protocol.
constexpr bool forbids_capsule_protocol(http_status_code status) noexcept {
    return status == http_status::no_content || status == http_status::reset_content || status == http_status::partial_content;
}
[[nodiscard]] bool is_http_or_https_scheme(std::string_view scheme) noexcept {
    return http_ascii_equals_ignore_case(scheme, "http") || http_ascii_equals_ignore_case(scheme, "https");
}
enum class handshake_message_role : std::uint8_t {
    request_recipient,
    request_sender,
    response_recipient,
    response_sender,
};
enum class capsule_protocol_state : std::uint8_t {
    absent,
    valid_true,
    invalid,
};
struct handshake_fields final {
    capsule_protocol_state capsule_protocol_{capsule_protocol_state::absent};
    bool upgrade_{false}, upgrade_field_{false}, connection_{false}, connection_field_{false};
    bool host_{false}, forbidden_{false}, http2_forbidden_{false};
    std::string_view host_value_{};
};
tl::expected<handshake_fields, http_connect_udp_error> scan_handshake_fields(const http_header_range_view& headers, handshake_message_role role, http_connect_udp_error syntax_error) noexcept {
    const auto connection_role = role == handshake_message_role::request_recipient ? detail::http_connection_field_role::request_recipient : (role == handshake_message_role::response_recipient ? detail::http_connection_field_role::response_recipient : detail::http_connection_field_role::sender);
    const auto list_role = (role == handshake_message_role::request_recipient || role == handshake_message_role::response_recipient) ? http_field_list_role::recipient : http_field_list_role::sender;
    handshake_fields found;
    detail::http_connection_options connection_options;
    http_upgrade_protocols upgrade_protocols;
    bool connect_udp_offered = false;
    for (const auto& field : headers) {
        if (!is_valid_http_header_name(field.name()) || !is_valid_http_header_value(field.value())) {
            return tl::unexpected(syntax_error);
        }
        if (detail::is_forbidden_http_binary_connection_field(field.name())) {
            found.http2_forbidden_ = true;
        } else if (http_ascii_equals_ignore_case(field.name(), "te")) {
            if (role == handshake_message_role::response_recipient || role == handshake_message_role::response_sender || !detail::is_valid_binary_http_te_field_value(field.value(), list_role)) {
                found.http2_forbidden_ = true;
            }
        }
        if (http_ascii_equals_ignore_case(field.name(), "capsule-protocol")) {
            // RFC 9297 section 3.4: recipients handle a non-Boolean value as if the
            // field were absent; ?0 has the same meaning as absence. Only senders
            // require a single ?1 Capsule-Protocol field.
            if (list_role == http_field_list_role::sender) {
                const auto value = parse_http_capsule_protocol(field.value());
                found.capsule_protocol_ = (found.capsule_protocol_ == capsule_protocol_state::absent && value == std::optional<bool>(true)) ? capsule_protocol_state::valid_true : capsule_protocol_state::invalid;
            }
        } else if (http_ascii_equals_ignore_case(field.name(), "upgrade")) {
            found.upgrade_field_ = true;
            if (upgrade_protocols.parse_field(field.value(), list_role, [&](const http_upgrade_protocol& protocol) noexcept {
                const bool is_connect_udp = protocol.version_.empty() && http_ascii_equals_ignore_case(protocol.name_, "connect-udp");
                if (role == handshake_message_role::request_recipient) {
                    if (is_connect_udp) {
                        connect_udp_offered = true;
                    }
                    return true;
                }
                if (!is_connect_udp || (role != handshake_message_role::response_recipient && connect_udp_offered)) {
                    return false;
                }
                connect_udp_offered = true;
                return true;
            }) != http_field_list_parse_status::ok) {
                return tl::unexpected(syntax_error);
            }
        } else if (http_ascii_equals_ignore_case(field.name(), "connection")) {
            found.connection_field_ = true;
            if (connection_options.parse_field(field.value(), connection_role) != http_field_list_parse_status::ok) {
                return tl::unexpected(syntax_error);
            }
            found.connection_ = connection_options.contains(detail::http_connection_option::upgrade);
        } else if (http_ascii_equals_ignore_case(field.name(), "host")) {
            const auto trimmed_host = http_trim_ows(field.value());
            if (found.host_ || !parse_http_authority(trimmed_host).has_value()) {
                return tl::unexpected(syntax_error);
            }
            found.host_ = true;
            found.host_value_ = trimmed_host;
        } else if (detail::http_field_name_in(field.name(), detail::http_connect_forbidden_fields)) {
            // RFC 9297 Section 3.2: the Capsule Protocol MUST NOT be used with
            // messages carrying Content-Length, Content-Type, or Transfer-Encoding
            // (the list also covers Content-Encoding and Trailer); a receiver that
            // observes one treats the message as malformed.
            found.forbidden_ = true;
        }
    }
    found.upgrade_ = upgrade_protocols.has_protocol() && connect_udp_offered;
    if (found.upgrade_field_ && !found.upgrade_) {
        return tl::unexpected(syntax_error);
    }
    return found;
}
}  // namespace
tl::expected<std::string, http_connect_udp_error> format_http_connect_udp_path(http_connect_udp_target_view target) {
    if (!valid_host(target.host_) || target.port_ == 0) {
        return tl::unexpected(http_connect_udp_error::invalid_target);
    }
    std::size_t encoded_host_size = 0;
    for (const unsigned char c : target.host_.view()) {
        encoded_host_size += is_uri_unreserved_byte(c) ? 1U : 3U;
    }
    std::array<char, max_decimal_size> port_buffer{};
    const auto port_digits = format_decimal(port_buffer, target.port_.value());
    std::string result_value;
    result_value.reserve(masque_udp_prefix.size() + encoded_host_size + 1U + port_digits.size() + 1U);
    result_value.append(masque_udp_prefix);
    for (const unsigned char c : target.host_.view()) {
        if (is_uri_unreserved_byte(c)) {
            result_value.push_back(static_cast<char>(c));
        } else {
            append_percent_byte(result_value, c);
        }
    }
    result_value.push_back('/');
    result_value.append(port_digits);
    result_value.push_back('/');
    return result_value;
}
tl::expected<http_connect_udp_target, http_connect_udp_error> parse_http_connect_udp_path(std::string_view path) {
    if (!path.starts_with(masque_udp_prefix) || path.size() <= masque_udp_prefix.size() || !path.ends_with('/')) {
        return tl::unexpected(http_connect_udp_error::invalid_path);
    }
    path.remove_prefix(masque_udp_prefix.size());
    path.remove_suffix(1);
    const auto slash = path.find('/');
    if (slash == std::string_view::npos || path.find('/', slash + 1) != std::string_view::npos) {
        return tl::unexpected(http_connect_udp_error::invalid_path);
    }
    const auto raw_host = path.substr(0, slash);
    // Colons in IPv6 addresses must be escaped in this URI-template variable.
    if (raw_host.find(':') != std::string_view::npos) {
        return tl::unexpected(http_connect_udp_error::invalid_target);
    }
    // RFC 9298 section 3.1: decode both extracted URI-template variables.
    const auto port = parse_connect_udp_port(path.substr(slash + 1));
    if (!port) {
        return tl::unexpected(http_connect_udp_error::invalid_target);
    }
    std::string host;
    const auto decoded_host = decode_url_component(raw_host, host);
    if (!decoded_host || !valid_host(*decoded_host)) {
        return tl::unexpected(http_connect_udp_error::invalid_target);
    }
    if (decoded_host->data() == raw_host.data()) {
        host.assign(raw_host);
    }
    return http_connect_udp_target{std::move(host), *port};
}
namespace {
[[nodiscard]] constexpr http_connect_udp_status to_connect_udp_status(http_connect_udp_error error) noexcept {
    switch (error) {
        case http_connect_udp_error::invalid_target:
            return http_connect_udp_status::invalid_target;
        case http_connect_udp_error::invalid_path:
            return http_connect_udp_status::invalid_path;
        case http_connect_udp_error::invalid_request:
            return http_connect_udp_status::invalid_request;
        case http_connect_udp_error::invalid_response:
            return http_connect_udp_status::invalid_response;
        case http_connect_udp_error::invalid_capsule_protocol:
            return http_connect_udp_status::invalid_capsule_protocol;
    }
    return http_connect_udp_status::invalid_request;
}
http_connect_udp_status validate_request(http_protocol_version version, const http_request_head_view& request, bool sending, http_request_target_policy target_policy) noexcept {
    if (!detail::is_valid_http_request_target_policy(target_policy)) {
        return http_connect_udp_status::invalid_request;
    }
    const auto authority_text = request.authority_.has_value() ? request.authority_->view() : std::string_view{};
    const auto authority = parse_http_authority(authority_text);
    if (!authority || authority->host().empty() || !is_valid_http_origin_form_target(request.target_, target_policy)) {
        return http_connect_udp_status::invalid_request;
    }
    const auto parsed_value = scan_handshake_fields(request.headers_.view(), sending ? handshake_message_role::request_sender : handshake_message_role::request_recipient, http_connect_udp_error::invalid_request);
    if (!parsed_value) {
        return to_connect_udp_status(parsed_value.error());
    }
    const auto& found = *parsed_value;
    if (sending && found.capsule_protocol_ != capsule_protocol_state::valid_true) {
        return http_connect_udp_status::invalid_capsule_protocol;
    }
    if (found.forbidden_ || authority_text.empty() || request.target_.empty()) {
        return http_connect_udp_status::invalid_request;
    }
    if (version == http_protocol_version::http10) {
        return http_connect_udp_status::invalid_request;
    }
    if (found.host_) {
        const auto default_port = detail::http_uri_scheme_default_port(request.scheme_);
        if (!detail::authority_matches_host(authority_text, found.host_value_, default_port)) {
            return http_connect_udp_status::invalid_request;
        }
    }
    if (version != http_protocol_version::http11) {
        if (request.method_.view() != "CONNECT" || !request.protocol_.has_value() || request.protocol_->view() != "connect-udp" || !is_http_or_https_scheme(request.scheme_) || found.connection_field_ || found.upgrade_field_ || found.http2_forbidden_) {
            return http_connect_udp_status::invalid_request;
        }
    } else if (request.method_.view() != "GET" || (!request.scheme_.empty() && !is_http_or_https_scheme(request.scheme_)) || !found.upgrade_ || !found.connection_ || !found.host_) {
        return http_connect_udp_status::invalid_request;
    }
    return http_connect_udp_status::valid;
}
}  // namespace
http_connect_udp_status validate_http_connect_udp_request(http_protocol_version version, const http_request_head_view& request, http_request_target_policy target_policy) noexcept {
    return validate_request(version, request, false, target_policy);
}
http_connect_udp_status validate_http_connect_udp_request_to_send(http_protocol_version version, const http_request_head_view& request, http_request_target_policy target_policy) noexcept {
    return validate_request(version, request, true, target_policy);
}
http_connect_udp_status validate_http_connect_udp_response(http_protocol_version version, http_status_code status, const http_header_range_view& headers) noexcept {
    if (version == http_protocol_version::http10) {
        return http_connect_udp_status::invalid_response;
    }
    const bool extended_connect = version != http_protocol_version::http11;
    const auto parsed_value = scan_handshake_fields(headers, handshake_message_role::response_recipient, http_connect_udp_error::invalid_response);
    if (!parsed_value) {
        return to_connect_udp_status(parsed_value.error());
    }
    const auto& found = *parsed_value;
    // The connect-udp token, not Capsule-Protocol, selects the Capsule Protocol
    // (RFC 9298 section 3); RFC 9297 section 3.2 makes 204/205/206 malformed.
    if (found.forbidden_ || (extended_connect ? !status.is_successful() || forbids_capsule_protocol(status) || found.upgrade_field_ || found.connection_field_ || found.http2_forbidden_ : status != http_status::switching_protocols || !found.upgrade_ || !found.connection_)) {
        return http_connect_udp_status::invalid_response;
    }
    return http_connect_udp_status::valid;
}
bool is_http_connect_udp_upgrade_request(const http_request& request) noexcept {
    if (request.protocol_version() != http_protocol_version::http11 || request.known_method() != http_known_method::get) {
        return false;
    }
    http_upgrade_protocols upgrade_protocols;
    bool connect_udp = false;
    const bool valid = detail::http_request_access::visit_known_headers(request, detail::http_field_kind::upgrade, [&](std::string_view value) noexcept {
        return upgrade_protocols.parse_field(value, http_field_list_role::recipient, [&connect_udp](const http_upgrade_protocol& protocol) noexcept {
            if (protocol.version_.empty() && http_ascii_equals_ignore_case(protocol.name_, "connect-udp")) {
                connect_udp = true;
            }
            return true;
        }) == http_field_list_parse_status::ok;
    });
    return valid && upgrade_protocols.has_protocol() && connect_udp;
}
http_connect_udp_status validate_http_connect_udp_request(const http_request& request, http_request_target_policy target_policy) noexcept {
    if (!detail::is_valid_http_request_target_policy(target_policy)) {
        return http_connect_udp_status::invalid_request;
    }
    if (request.target_form() == http_request_target_form::absolute && !detail::is_valid_uri_component(request.query_string(), true, true, false, target_policy)) {
        return http_connect_udp_status::invalid_request;
    }
    const auto path = request.target_form() == http_request_target_form::absolute ? request.path() : request.target();
    return validate_http_connect_udp_request(request.protocol_version(), {.method_ = request.method(), .protocol_ = request.protocol(), .scheme_ = request.scheme(), .authority_ = request.authority().empty() ? detail::http_request_access::known_header(request, detail::http_field_kind::host) : request.authority(), .target_ = path, .headers_ = request.headers()}, target_policy);
}
tl::expected<http_response, http_connect_udp_error> prepare_http_connect_udp_response(http_response response, http_protocol_version version) {
    if (version == http_protocol_version::http10 || !response.status().is_successful() || forbids_capsule_protocol(response.status()) || response.file_body() || !response.body_bytes().empty()) {
        return tl::unexpected(http_connect_udp_error::invalid_response);
    }
    // The response's own fields go through the one CONNECT-UDP handshake walk;
    // the protocol, not the application, generates the Upgrade pair.
    const auto parsed_value = scan_handshake_fields(response.headers(), handshake_message_role::response_sender, http_connect_udp_error::invalid_response);
    if (!parsed_value) {
        return tl::unexpected(parsed_value.error());
    }
    const auto& found = *parsed_value;
    if (found.upgrade_field_ || found.connection_field_ || found.forbidden_ || (version != http_protocol_version::http11 && found.http2_forbidden_)) {
        return tl::unexpected(http_connect_udp_error::invalid_response);
    }
    // As the sender, the planner only lets a single ?1 through.
    if (found.capsule_protocol_ == capsule_protocol_state::invalid) {
        return tl::unexpected(http_connect_udp_error::invalid_capsule_protocol);
    }
    if (found.capsule_protocol_ == capsule_protocol_state::absent) {
        response.header("Capsule-Protocol", "?1");
    }
    if (version == http_protocol_version::http11) {
        response.status_code_ = http_status::switching_protocols;
        response.header(detail::http_connection_field_name, detail::http_connection_upgrade_option);
        response.header("Upgrade", "connect-udp");
    }
    return response;
}
tl::expected<http1_response_head_plan, http_response_head_error> prepare_http1_connect_udp_response_head(const http_response& response) noexcept {
    if (response.status() != http_status::switching_protocols || response.file_body() || !response.body_bytes().empty() || validate_http_connect_udp_response(http_protocol_version::http11, response.status(), response.headers()) != http_connect_udp_status::valid) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    return plan_http1_response_stream_head(plan_http_response_body(http_known_method::get, response.status()), http1_request_connection_plan::http11_close(), http1_message_framing::close_delimited());
}

}  // namespace ruvia
