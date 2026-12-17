#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ruvia/borrowed_text.h"
#include "ruvia/http1_server_request.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header.h"
#include "ruvia/websocket_handshake_common.h"
#include "ruvia/websocket_protocol.h"

namespace ruvia {

inline constexpr std::size_t max_websocket_subprotocols = 64;

// The base64-encoded SHA-1 of the client Sec-WebSocket-Key plus the RFC 6455
// GUID, as it appears in the Sec-WebSocket-Accept response field (28 chars).
using websocket_accept_key = std::array<char, 28>;

void encode_websocket_accept(std::span<char, 28> output, std::string_view key);
[[nodiscard]] std::string compute_websocket_accept(std::string_view key);

// RFC 7692 section 7.1 parameters of one permessage-deflate extension element.
// client_max_window_bits may appear without a value; whether that is
// acceptable depends on the role, so its presence is kept apart from its value.
struct permessage_deflate_params final {
    bool server_no_context_takeover_{false};
    bool client_no_context_takeover_{false};
    std::optional<int> server_max_window_bits_{};
    bool client_max_window_bits_present_{false};
    std::optional<int> client_max_window_bits_{};
};

// Grammar shared by offers and responses: every parameter is defined, appears
// at most once and carries a value exactly where RFC 7692 defines one. Returns
// nullopt for another extension or a malformed element; role policy is external.
[[nodiscard]] std::optional<permessage_deflate_params> parse_permessage_deflate_params(std::string_view element) noexcept;

// Allocation-free validated RFC 6455 subprotocol list, suitable for server
// route configuration and parsing offered protocol lists. Capacity is a product
// limit of max_websocket_subprotocols distinct protocols across all list elements;
// a handshake offering more is rejected as invalid rather than truncated.
class websocket_subprotocol_set final {
public:
    // Strict: every protocol must be a new token (configuration and the
    // offers a client sends, which RFC 6455 section 4.1 requires to be unique).
    [[nodiscard]] bool append(borrowed_text protocol) noexcept {
        const auto protocol_view = protocol.view();
        return is_valid_http_header_name(protocol_view) && insert_token(protocol_view, duplicates::reject);
    }

    // Strict list form of append(); empty list elements are ignored.
    [[nodiscard]] bool append_list(borrowed_text value) noexcept {
        return append_elements(value.view(), duplicates::reject);
    }

    // A received Sec-WebSocket-Protocol offer. Uniqueness binds the sending
    // client only (RFC 6455 section 4.1); a server receiving a repeated
    // protocol skips it (section 4.2.1 imposes no recipient check).
    [[nodiscard]] bool append_offered_list(borrowed_text value) noexcept {
        return append_elements(value.view(), duplicates::skip);
    }

    [[nodiscard]] bool contains(std::string_view protocol) const noexcept {
        return std::ranges::binary_search(protocols_.begin(), protocols_.begin() + size_, protocol);
    }
    [[nodiscard]] bool empty() const noexcept {
        return size_ == 0;
    }

private:
    enum class duplicates : std::uint8_t { reject,
        skip };

    // Only membership is sorted. Negotiation follows the caller's preference
    // order, and a repeated offer is still legal at full capacity.
    [[nodiscard]] bool insert_token(std::string_view protocol, duplicates policy) noexcept {
        const auto end = protocols_.begin() + size_;
        const auto position = std::ranges::lower_bound(protocols_.begin(), end, protocol);
        if (position != end && *position == protocol) {
            return policy == duplicates::skip;
        }
        if (size_ == protocols_.size()) {
            return false;
        }
        std::ranges::move_backward(position, end, end + 1);
        *position = protocol;
        ++size_;
        return true;
    }

    [[nodiscard]] bool append_elements(std::string_view value, duplicates policy) noexcept {
        return http_visit_token_list(value, http_field_list_role::recipient, [this, policy](std::string_view protocol) noexcept {
            return insert_token(protocol, policy);
        }) == http_field_list_parse_status::ok;
    }

    std::array<std::string_view, max_websocket_subprotocols> protocols_{};
    std::size_t size_{0};
};

namespace detail {
inline constexpr std::string_view websocket_switching_protocols_head_prefix = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: ";
}  // namespace detail

// Validates an RFC 6455 HTTP/1.1 opening handshake, including the parser-owned
// request-body framing plan. It does not create or write a response.
[[nodiscard]] websocket_handshake_validation_result validate_http1_websocket_handshake(const http_request& request, const http1_request_body_plan& body_plan, websocket_handshake_validation_options options = {}) noexcept;

// Owned HTTP/1.1 101 response plan. for_each_response_part emits stable views for
// scatter-gather I/O; compression() configures the subsequent websocket driver
// from the exact negotiation encoded in this response.
class http1_websocket_handshake_plan final {
public:
    http1_websocket_handshake_plan(const http1_websocket_handshake_plan&) = delete;
    http1_websocket_handshake_plan& operator=(const http1_websocket_handshake_plan&) = delete;
    http1_websocket_handshake_plan(http1_websocket_handshake_plan&&) noexcept = default;
    http1_websocket_handshake_plan& operator=(http1_websocket_handshake_plan&&) = delete;

    [[nodiscard]] std::string_view subprotocol() const& noexcept RUVIA_LIFETIMEBOUND {
        return subprotocol_;
    }
    std::string_view subprotocol() const&& = delete;
    [[nodiscard]] std::string take_subprotocol() && noexcept {
        return std::exchange(subprotocol_, {});
    }

    [[nodiscard]] constexpr websocket_compression compression() const noexcept {
        return compression_;
    }

    template <typename visitor_type>
    void for_each_response_part(visitor_type&& visitor) const& {
        visitor(detail::websocket_switching_protocols_head_prefix);
        visitor(std::string_view(accept_.data(), accept_.size()));
        visitor(crlf);
        if (!subprotocol_.empty()) {
            visitor(subprotocol_header_prefix);
            visitor(std::string_view(subprotocol_));
            visitor(crlf);
        }
        if (!compression_extension_.empty()) {
            visitor(extensions_header_prefix);
            visitor(compression_extension_.view());
            visitor(crlf);
        }
        for (const auto& header : response_headers_) {
            visitor(header.name());
            visitor(std::string_view(": "));
            visitor(header.value());
            visitor(crlf);
        }
        visitor(crlf);
    }

    template <typename visitor_type>
    void for_each_response_part(visitor_type&&) const&& = delete;

private:
    friend http1_websocket_handshake_plan prepare_http1_websocket_handshake(const http_request&, websocket_server_handshake_options);

    inline static constexpr std::string_view subprotocol_header_prefix = "Sec-WebSocket-Protocol: ";
    inline static constexpr std::string_view extensions_header_prefix = "Sec-WebSocket-Extensions: ";
    inline static constexpr std::string_view crlf = "\r\n";

    http1_websocket_handshake_plan(std::array<char, 28> accept, std::string subprotocol, websocket_compression compression, std::vector<http_header> response_headers_value) noexcept :
        accept_(accept),
        subprotocol_(std::move(subprotocol)),
        compression_(compression),
        compression_extension_(compression),
        response_headers_(std::move(response_headers_value)) {}

    std::array<char, 28> accept_;
    std::string subprotocol_;
    websocket_compression compression_;
    detail::websocket_compression_extension compression_extension_;
    std::vector<http_header> response_headers_;
};

// Call after validate_http1_websocket_handshake() succeeds. The selected
// subprotocol and response fields are copied; the response plan borrows no
// request or server-preference storage.
[[nodiscard]] http1_websocket_handshake_plan prepare_http1_websocket_handshake(const http_request& request, websocket_server_handshake_options options = {});

}  // namespace ruvia
