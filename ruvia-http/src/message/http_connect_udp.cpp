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

#include "fields/http_field_kind.h"
#include "fields/http_field_validation.h"
#include "fields/http_sf_parser.h"
#include "message/http_connection_fields.h"
#include "message/http_message_access.h"
#include "message/http_response_framing.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http1_connection_plan.h"
#include "ruvia/http1_server_response.h"
#include "ruvia/http_authority.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_expectation.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/ip_address.h"
#include "ruvia/url_encoding.h"
#include "uri/http_uri_syntax.h"

namespace ruvia {

http_connect_udp_target::http_connect_udp_target(std::string host, port_number port) noexcept :
    host_(std::move(host)),
    port_(port) {}

namespace {
constexpr std::string_view masque_udp_prefix{"/.well-known/masque/udp/"};
bool valid_host(std::string_view host) {
    // RFC 9298 §3 uses reg-name, including pct-encoded octets. The URI
    // template escapes their '%' separately (RFC 6570 §3.2.1).
    return host.find(':') != std::string_view::npos ? detail::parse_ipv6_address(host).has_value() : detail::is_valid_reg_name(host);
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

enum class capsule_protocol_state : std::uint8_t {
    absent,
    valid_true,
    invalid,
};
struct handshake_fields final {
    capsule_protocol_state capsule_protocol_{capsule_protocol_state::absent};
    bool upgrade_{false}, upgrade_field_{false}, connection_{false}, connection_field_{false};
    bool forbidden_{false};
    std::optional<http_authority_view> host_;
};
tl::expected<handshake_fields, http_connect_udp_error> scan_handshake_fields(const http_header_range_view& headers, http_field_list_role list_role, http_protocol_version version, std::string_view protocol = "connect-udp", detail::request_field_state* request_fields = nullptr) noexcept {
    const bool response = request_fields == nullptr;
    const bool sending = list_role == http_field_list_role::sender;
    const auto syntax_error = response ? http_connect_udp_error::invalid_response : http_connect_udp_error::invalid_request;
    const bool binary = version != http_protocol_version::http11;
    const auto connection_role = sending ? detail::http_connection_field_role::sender : (response ? detail::http_connection_field_role::response_recipient : detail::http_connection_field_role::request_recipient);
    handshake_fields found;
    detail::http_connection_options connection_options;
    bool has_te = false;
    std::uint32_t known_bits = 0;
    const auto upgrade_mode = !response && !sending ? detail::http_upgrade_match_mode::any_member : detail::http_upgrade_match_mode::single_target;
    detail::http_upgrade_protocol_matcher upgrade_matcher({protocol, {}}, upgrade_mode);
    for (const auto& field : headers) {
        if (!is_valid_http_header_name(field.name()) || !is_valid_http_header_value(field.value())) {
            return tl::unexpected(syntax_error);
        }
        const auto& classification = detail::classify_http_field_name(field.name());
        const auto kind = classification.kind_;
        known_bits |= classification.response_bit_;
        if (binary && classification.connection_specific()) {
            return tl::unexpected(syntax_error);
        }
        // Apply the writer's application grammar and singleton rules, not
        // just the Upgrade pair. Capsule-Protocol has its own error below.
        if (request_fields && kind != detail::http_field_kind::capsule_protocol && (sending || kind == detail::http_field_kind::te || kind == detail::http_field_kind::expect)) {
            if (request_fields->validate(classification, field.value()) != detail::request_field_status::ok) {
                return tl::unexpected(syntax_error);
            }
            has_te = has_te || kind == detail::http_field_kind::te;
        } else if (binary && kind == detail::http_field_kind::te) {
            return tl::unexpected(syntax_error);
        }
        if (kind == detail::http_field_kind::capsule_protocol) {
            // RFC 9297 section 3.4: recipients handle a non-Boolean value as if the
            // field were absent; ?0 has the same meaning as absence. Only senders
            // require a single ?1 Capsule-Protocol field.
            if (list_role == http_field_list_role::sender) {
                const auto value = detail::http_sf_parser(field.value(), detail::http_sf_parser::mode::generate_rfc8941).boolean_item();
                found.capsule_protocol_ = (found.capsule_protocol_ == capsule_protocol_state::absent && value == std::optional<bool>(true)) ? capsule_protocol_state::valid_true : capsule_protocol_state::invalid;
            }
        } else if (kind == detail::http_field_kind::upgrade) {
            // RFC 9298 §3.3 and RFC 9484 §4.3 require one Upgrade field,
            // even when a second line would contribute only empty members.
            if (response && upgrade_matcher.has_field()) {
                return tl::unexpected(syntax_error);
            }
            if (upgrade_matcher.observe(field.value(), list_role) != http_field_list_parse_status::ok) {
                return tl::unexpected(syntax_error);
            }
        } else if (kind == detail::http_field_kind::connection) {
            if (connection_options.parse_field(field.value(), connection_role) != http_field_list_parse_status::ok) {
                return tl::unexpected(syntax_error);
            }
        } else if (kind == detail::http_field_kind::host) {
            if (found.host_) {
                return tl::unexpected(syntax_error);
            }
            found.host_ = parse_http_authority(field.value());
            if (!found.host_) {
                return tl::unexpected(syntax_error);
            }
        } else if (detail::incompatible_masque_field(kind)) {
            // RFC 9297 §3.2 prohibits Content-Length, Content-Type and
            // Transfer-Encoding. We also reject Content-Encoding and Trailer.
            found.forbidden_ = true;
        }
    }
    // RFC 9110 §7.6.1, RFC 9112 §7.4: only send paired control fields.
    if (!binary && connection_role == detail::http_connection_field_role::sender && (!connection_options.covers_persistence_fields(known_bits) || (has_te && !connection_options.te()))) {
        return tl::unexpected(syntax_error);
    }
    found.connection_field_ = connection_options.has_field();
    found.connection_ = connection_options.upgrade() && ((!response && !sending) || !connection_options.close());
    found.upgrade_field_ = upgrade_matcher.has_field();
    found.upgrade_ = upgrade_matcher.matched();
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
    // RFC 6570 §3.2.2: only unreserved bytes may be literal in {target_host},
    // even when the decoded reg-name allows sub-delimiters. The decoder checks escapes.
    if (std::ranges::any_of(raw_host, [](unsigned char byte) noexcept {
        return byte != '%' && !is_uri_unreserved_byte(byte);
    })) {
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
tl::expected<void, http_connect_udp_error> validate_request(http_protocol_version version, const http_request_head_view& request, bool sending, http_request_target_policy target_policy, std::string_view protocol = "connect-udp") noexcept {
    // Capsule bytes belong to the tunnel, never to the HTTP request. Even
    // an explicit zero-length plan asks the writer for a forbidden field.
    if (!detail::is_valid_http_protocol_version(version) || !detail::is_valid_http_request_target_policy(target_policy) || !request.content_.without_content() || request.expectation_ != http_client_request_expectation::none) {
        return tl::unexpected(http_connect_udp_error::invalid_request);
    }
    const auto authority = parse_http_authority(request.authority_.value_or(borrowed_text{}));
    if (!authority || !is_valid_http_origin_form_target(request.target_, target_policy)) {
        return tl::unexpected(http_connect_udp_error::invalid_request);
    }
    if (sending && !detail::is_valid_http_request_field_source(request.field_source_)) {
        return tl::unexpected(http_connect_udp_error::invalid_request);
    }
    const auto role = sending ? http_field_list_role::sender : http_field_list_role::recipient;
    detail::request_field_state fields(version == http_protocol_version::http11 ? detail::request_field_framing::http1 : detail::request_field_framing::binary, role, request.field_source_);
    const auto parsed_value = scan_handshake_fields(request.headers_.view(), role, version, protocol, &fields);
    if (!parsed_value || !fields.received_lists_complete() || !fields.complete(request.headers_.view())) {
        return tl::unexpected(http_connect_udp_error::invalid_request);
    }
    const auto& found = *parsed_value;
    if (sending && found.capsule_protocol_ != capsule_protocol_state::valid_true) {
        return tl::unexpected(http_connect_udp_error::invalid_capsule_protocol);
    }
    if (found.forbidden_) {
        return tl::unexpected(http_connect_udp_error::invalid_request);
    }
    if (version == http_protocol_version::http10) {
        return tl::unexpected(http_connect_udp_error::invalid_request);
    }
    // RFC 9112 §3.2 requires an HTTP/1.1 sender to copy the target authority
    // exactly. HTTP/3 requires identical values in both directions (§4.3.1
    // of RFC 9114). Parsed views preserve host spelling, port digits and ':'.
    if (found.host_ && (version == http_protocol_version::http3 || (sending && version == http_protocol_version::http11))) {
        if (*authority != *found.host_) {
            return tl::unexpected(http_connect_udp_error::invalid_request);
        }
    } else if (found.host_) {
        const auto port = detail::http_uri_scheme_default_port(request.scheme_);
        const auto default_port = port == 0 ? std::nullopt : std::optional<port_number>(port);
        if (!detail::parsed_http_authorities_equal(*authority, *found.host_, default_port)) {
            return tl::unexpected(http_connect_udp_error::invalid_request);
        }
    }
    if (version != http_protocol_version::http11) {
        if (request.method_.view() != "CONNECT" || !request.protocol_.has_value() || !http_ascii_equals_ignore_case(request.protocol_->view(), protocol) || !detail::is_http_request_scheme(request.scheme_)) {
            return tl::unexpected(http_connect_udp_error::invalid_request);
        }
    } else if (request.method_.view() != "GET" || (request.protocol_ && !http_ascii_equals_ignore_case(request.protocol_->view(), protocol)) || (!request.scheme_.empty() && !detail::is_http_request_scheme(request.scheme_)) || !found.upgrade_ || !found.connection_ || !found.host_) {
        return tl::unexpected(http_connect_udp_error::invalid_request);
    }
    return {};
}
}  // namespace
tl::expected<void, http_connect_udp_error> validate_http_connect_udp_request(http_protocol_version version, const http_request_head_view& request, http_request_target_policy target_policy) noexcept {
    return validate_request(version, request, false, target_policy);
}
tl::expected<void, http_connect_udp_error> validate_http_connect_udp_request_to_send(http_protocol_version version, const http_request_head_view& request, http_request_target_policy target_policy) noexcept {
    return validate_request(version, request, true, target_policy);
}
bool detail::valid_http1_masque_switch_fields(const http_header_range_view& headers, std::string_view protocol, http_field_list_role role) noexcept {
    const bool sending = role == http_field_list_role::sender;
    const auto fields = scan_handshake_fields(headers, role, http_protocol_version::http11, protocol);
    return fields && !fields->forbidden_ && fields->upgrade_ && fields->connection_ && (!sending || fields->capsule_protocol_ == capsule_protocol_state::valid_true);
}

tl::expected<void, http_connect_udp_error> validate_http_connect_udp_response(http_protocol_version version, http_status_code status, const http_header_range_view& headers) noexcept {
    if (!detail::is_valid_http_protocol_version(version) || version == http_protocol_version::http10) {
        return tl::unexpected(http_connect_udp_error::invalid_response);
    }
    if (version == http_protocol_version::http11) {
        if (status != http_status::switching_protocols || !detail::valid_http1_masque_switch_fields(headers, "connect-udp", http_field_list_role::recipient)) {
            return tl::unexpected(http_connect_udp_error::invalid_response);
        }
    } else {
        const auto fields = scan_handshake_fields(headers, http_field_list_role::recipient, version);
        if (!fields || fields->forbidden_ || !status.is_successful() || detail::forbids_capsule_protocol(status)) {
            return tl::unexpected(http_connect_udp_error::invalid_response);
        }
    }
    return {};
}
bool is_http_connect_udp_upgrade_request(const http_request& request) noexcept {
    if (request.protocol_version() != http_protocol_version::http11 || request.known_method() != http_known_method::get) {
        return false;
    }
    detail::http_upgrade_protocol_matcher upgrade_matcher({.name_ = "connect-udp", .version_ = {}}, detail::http_upgrade_match_mode::any_member);
    const bool valid = detail::http_request_access::visit_known_headers(request, detail::http_field_kind::upgrade, [&upgrade_matcher](std::string_view value) noexcept {
        return upgrade_matcher.observe(value, http_field_list_role::recipient) == http_field_list_parse_status::ok;
    });
    return valid && upgrade_matcher.matched();
}
namespace {
tl::expected<void, http_connect_udp_error> validate_received_request(const http_request& request, http_request_target_policy target_policy, std::string_view protocol) noexcept {
    if (!detail::is_valid_http_request_target_policy(target_policy) || !request.body_bytes().empty()) {
        return tl::unexpected(http_connect_udp_error::invalid_request);
    }
    if (request.target_form() == http_request_target_form::absolute && !detail::is_valid_uri_query_or_fragment(request.raw_query(), target_policy)) {
        return tl::unexpected(http_connect_udp_error::invalid_request);
    }
    const auto path = request.target_form() == http_request_target_form::absolute ? request.path() : request.target();
    // RFC 9298 §3.4 requires :authority itself on Extended CONNECT.
    const auto authority = request.protocol_version() == http_protocol_version::http11 && request.authority().empty() ? detail::http_request_access::known_header(request, detail::http_field_kind::host) : request.authority();
    const auto requested_protocol = request.protocol().empty() ? std::nullopt : std::optional<borrowed_text>(request.protocol());
    return validate_request(request.protocol_version(), {.method_ = request.method(), .protocol_ = requested_protocol, .scheme_ = request.scheme(), .authority_ = authority, .target_ = path, .headers_ = request.headers()}, false, target_policy, protocol);
}
}  // namespace

bool detail::valid_http1_masque_request(const http_request& request, std::string_view protocol) noexcept {
    // The request parser has already applied the configured target policy.
    return validate_received_request(request, http_request_target_policy::proxy_preserve_utf8, protocol).has_value();
}

tl::expected<void, http_connect_udp_error> validate_http_connect_udp_request(const http_request& request, http_request_target_policy target_policy) noexcept {
    return validate_received_request(request, target_policy, "connect-udp");
}
namespace {

tl::expected<http_response, http_connect_udp_error> validate_connect_udp_response_common(http_response response, http_protocol_version version) {
    if (!detail::is_valid_http_protocol_version(version) || version == http_protocol_version::http10 || !response.status().is_successful() || detail::forbids_capsule_protocol(response.status()) || detail::http_response_body_access::body(response).has_representation()) {
        return tl::unexpected(http_connect_udp_error::invalid_response);
    }
    // As in generic Upgrade, validate combined field lines before handing off
    // the response. Individual lines cannot establish challenge parameter
    // uniqueness (RFC 9110 §11.2) or the complete range-unit list (§14.3).
    if (!detail::valid_http_response_metadata(response.headers(), response.status())) {
        return tl::unexpected(http_connect_udp_error::invalid_response);
    }
    // The protocol, not the application, generates the Upgrade pair.
    const auto parsed_value = scan_handshake_fields(response.headers(), http_field_list_role::sender, version);
    if (!parsed_value) {
        return tl::unexpected(parsed_value.error());
    }
    const auto& found = *parsed_value;
    if (found.upgrade_field_ || found.connection_field_ || found.forbidden_) {
        return tl::unexpected(http_connect_udp_error::invalid_response);
    }
    // As the sender, the planner only lets a single ?1 through.
    if (found.capsule_protocol_ == capsule_protocol_state::invalid) {
        return tl::unexpected(http_connect_udp_error::invalid_capsule_protocol);
    }
    if (found.capsule_protocol_ == capsule_protocol_state::absent) {
        response.header("Capsule-Protocol", "?1");
    }
    return response;
}
}  // namespace

tl::expected<http_response, http_connect_udp_error> prepare_http_connect_udp_response(http_response response, http_protocol_version version) {
    if (version == http_protocol_version::http11) {
        return tl::unexpected(http_connect_udp_error::invalid_response);
    }
    return validate_connect_udp_response_common(std::move(response), version);
}

tl::expected<http1_upgrade_response_head, http_connect_udp_error> prepare_http1_connect_udp_response(http_response response) {
    auto validated = validate_connect_udp_response_common(std::move(response), http_protocol_version::http11);
    if (!validated) {
        return tl::unexpected(validated.error());
    }
    validated->header(detail::http_connection_field_name, detail::http_connection_upgrade_option);
    validated->header("Upgrade", "connect-udp");
    return http1_upgrade_response_head(std::move(*validated).take_headers());
}

}  // namespace ruvia
