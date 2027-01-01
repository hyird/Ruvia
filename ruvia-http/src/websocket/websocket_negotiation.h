#pragma once

#include <span>
#include <string_view>

#include "fields/http_field_kind.h"
#include "ruvia/http_capsule.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header.h"
#include "ruvia/http_request.h"
#include "ruvia/websocket_handshake.h"

// RFC 6455 handshake negotiation shared by the HTTP/1 Upgrade path and the
// RFC 8441 / RFC 9220 Extended CONNECT path.
namespace ruvia::detail {

class http_unframed_response_sender_validator;

[[nodiscard]] inline bool is_websocket_upgrade_protocol(const http_upgrade_protocol& protocol) noexcept {
    return http_upgrade_protocol_equals(protocol, {.name_ = "websocket", .version_ = {}});
}

[[nodiscard]] inline bool is_sec_websocket_header(std::string_view name) noexcept {
    constexpr std::string_view prefix = "sec-websocket-";
    return http_ascii_equals_ignore_case(name.substr(0, prefix.size()), prefix);
}

// RFC 6455 §4.1(8): generate the ASCII serialization of one origin (or
// "null"), not RFC 6454 §7.1's space-separated list. HTTP checks the syntax.
[[nodiscard]] inline bool has_websocket_origin_list(http_field_kind kind, std::string_view value) noexcept {
    return kind == http_field_kind::origin && http_trim_ows(value).find(' ') != std::string_view::npos;
}

// RFC 9297 §§3.2, 3.4: ?1 announces Capsule framing, but this handshake
// starts WebSocket frames. ?0 is equivalent to omitting the field.
[[nodiscard]] inline bool conflicts_with_websocket_framing(http_field_kind kind, std::string_view value) noexcept {
    return kind == http_field_kind::capsule_protocol && parse_http_capsule_protocol(value) == true;
}

[[nodiscard]] bool is_valid_websocket_key(std::string_view key) noexcept;

[[nodiscard]] std::string_view choose_websocket_subprotocol(const websocket_subprotocol_set& offered, std::span<const std::string_view> supported) noexcept;
[[nodiscard]] std::string_view choose_websocket_subprotocol(const http_request& request, std::span<const std::string_view> supported) noexcept;
const http_field_classification& validate_websocket_response_header(const http_header_view& header, http_unframed_response_sender_validator& validator);
[[nodiscard]] websocket_compression websocket_negotiate_permessage_deflate(const http_request& request, websocket_server_deflate_options config);

// Request-side Sec-WebSocket-* field checks. A recipient (server) skips a
// repeated offered subprotocol; a sender (client) must offer unique ones
// (RFC 6455 section 4.1).
class websocket_request_header_validator final {
public:
    explicit websocket_request_header_validator(http_field_list_role role) noexcept :
        role_(role) {}

    [[nodiscard]] bool observe_header(http_field_kind kind, std::string_view value) noexcept;
    [[nodiscard]] bool offers_valid() const noexcept;
    [[nodiscard]] bool client_offers_valid() const noexcept;
    [[nodiscard]] websocket_handshake_validation_result finish(websocket_handshake_validation_options options = {}) const noexcept;

private:
    websocket_subprotocol_set protocols_{};
    http_field_list_role role_;
    std::string_view version_{};
    bool version_present_{false};
    bool valid_{true};
    bool protocols_present_{false};
    bool extensions_present_{false};
    bool has_extension_{false};
};

[[nodiscard]] websocket_handshake_validation_result validate_extended_connect_websocket_headers(const http_request& request, websocket_handshake_validation_options options = {}) noexcept;

}  // namespace ruvia::detail
