#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include <tl/expected.hpp>

#include "ruvia/borrowed_text.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_message.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_head_error.h"
#include "ruvia/http_uri.h"
#include "ruvia/ip_address.h"

namespace ruvia {

class http1_response_head_plan;
class http_request;

struct http_connect_udp_target_view final {
    borrowed_text host_{};
    port_number port_{};
};
struct http_connect_udp_target final {
    http_connect_udp_target() noexcept = default;
    http_connect_udp_target(std::string host, port_number port = {}) noexcept;
    http_connect_udp_target(const http_connect_udp_target&) = default;
    http_connect_udp_target(http_connect_udp_target&&) noexcept = default;
    http_connect_udp_target& operator=(const http_connect_udp_target&) = default;
    http_connect_udp_target& operator=(http_connect_udp_target&&) noexcept = default;

    std::string host_;
    port_number port_{};
};
enum class http_connect_udp_error : std::uint8_t {
    invalid_target,
    invalid_path,
    invalid_request,
    invalid_response,
    invalid_capsule_protocol,
};
// RFC 9298's default URI template. IPv6 hosts have no brackets or zone ID;
// all reserved bytes are percent-encoded during template expansion.
[[nodiscard]] tl::expected<std::string, http_connect_udp_error> format_http_connect_udp_path(http_connect_udp_target_view target);
[[nodiscard]] tl::expected<http_connect_udp_target, http_connect_udp_error> parse_http_connect_udp_path(std::string_view path);

// Recipient checks of a CONNECT-UDP request head in the wire form of
// `version`: the HTTP/1.1 GET Upgrade (method GET; authority_ is the Host) or
// the HTTP/2 and HTTP/3 Extended CONNECT (method CONNECT, protocol_
// connect-udp, an http or https scheme_). authority_ and an origin-form
// target_ are required. Neither HTTP content framing nor a 100-continue
// expectation is allowed. The connect-udp token selects the Capsule Protocol, so
// Capsule-Protocol is optional; a non-Boolean, ?0 or repeated field is treated as
// absent (RFC 9297 section 3.4). Responses with 204/205/206 are malformed (RFC 9297 section 3.2).
[[nodiscard]] tl::expected<void, http_connect_udp_error> validate_http_connect_udp_request(http_protocol_version version, const http_request_head_view& request, http_request_target_policy target_policy = http_request_target_policy::strict_rfc3986) noexcept;
// Sender check for a CONNECT-UDP request this endpoint emits: the recipient
// rules plus a Host identical to authority_ on HTTP/1.1 (RFC 9112 section 3.2)
// and exactly one Capsule-Protocol: ?1 field (RFC 9297 section 3.4
// SHOULD, kept mandatory for Ruvia senders on HTTP/1.1, HTTP/2 and HTTP/3).
[[nodiscard]] tl::expected<void, http_connect_udp_error> validate_http_connect_udp_request_to_send(http_protocol_version version, const http_request_head_view& request, http_request_target_policy target_policy = http_request_target_policy::strict_rfc3986) noexcept;
// A successful HTTP/1.1 switch requires exactly one Upgrade field selecting
// only connect-udp and a Connection upgrade option without close (RFC 9298 §3.3).
[[nodiscard]] tl::expected<void, http_connect_udp_error> validate_http_connect_udp_response(http_protocol_version version, http_status_code status, const http_header_range_view& headers) noexcept;
// Classifies the HTTP/1 Upgrade token; full validation remains mandatory.
[[nodiscard]] bool is_http_connect_udp_upgrade_request(const http_request& request) noexcept;
[[nodiscard]] tl::expected<void, http_connect_udp_error> validate_http_connect_udp_request(const http_request& request, http_request_target_policy target_policy = http_request_target_policy::strict_rfc3986) noexcept;
// Takes application response metadata for HTTP/2 or HTTP/3 Extended CONNECT,
// validates it (2xx other than 204/205/206; an application Capsule-Protocol
// field must be a single ?1), and supplies Capsule-Protocol: ?1 when absent.
// A generic HTTP/1 Upgrade selecting connect-udp must satisfy the same wire
// requirements.
[[nodiscard]] tl::expected<http_response, http_connect_udp_error> prepare_http_connect_udp_response(http_response response, http_protocol_version version);
// Takes application response metadata for HTTP/1.1 Upgrade CONNECT-UDP,
// validates it (2xx other than 204/205/206; an application Capsule-Protocol
// field must be a single ?1), and produces an HTTP/1.1 101 upgrade head with
// Capsule-Protocol: ?1, Connection: Upgrade and Upgrade: connect-udp.
[[nodiscard]] tl::expected<http1_upgrade_response_head, http_connect_udp_error> prepare_http1_connect_udp_response(http_response response);

}  // namespace ruvia
