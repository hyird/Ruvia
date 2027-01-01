#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

#include <tl/expected.hpp>

#include "ruvia/borrowed_text.h"
#include "ruvia/http_header.h"
#include "ruvia/http_protocol.h"
#include "ruvia/websocket_protocol.h"

namespace ruvia {

class http_response;

// Server handshake policy shared by HTTP/1.1 Upgrade and RFC 8441 Extended
// CONNECT.
struct websocket_server_handshake_options final {
    // Server preference order. Every entry must be a nonempty, unique HTTP token.
    borrowed_span<std::string_view> supported_subprotocols_{};
    // Additional response fields, copied before the response plan is returned.
    // Framing, connection, and Sec-websocket fields belong to the handshake
    // itself. Names/values must be valid fields; values cannot start or end
    // with SP/HTAB.
    borrowed_http_headers response_headers_{};
    websocket_server_deflate_options deflate_{};
};

struct websocket_handshake_validation_options final {
    // RFC 6455 4.2.2 lets a server that only speaks particular subprotocols
    // refuse a client offering none of them, instead of accepting without a
    // Sec-WebSocket-Protocol response field. When set, a request whose offer
    // shares no entry with supported_subprotocols_ fails validation.
    borrowed_span<std::string_view> supported_subprotocols_{};
    bool require_subprotocol_{false};
};

// Why a server refuses a WebSocket opening handshake.
enum class websocket_handshake_error : std::uint8_t {
    invalid_request,
    unsupported_version,
    unsupported_subprotocol,
};

[[nodiscard]] http_protocol_error make_http_protocol_error(websocket_handshake_error error) noexcept;

// RFC 6455 requires a server rejecting an unsupported version to advertise
// every supported version. Apply this after any application error handler.
void apply_websocket_handshake_error_headers(websocket_handshake_error error, http_response& response);

// One-shot handshake validation: accepted, or the reason to refuse.
using websocket_handshake_validation_result = tl::expected<void, websocket_handshake_error>;

namespace detail {

class websocket_compression_extension final {
public:
    explicit constexpr websocket_compression_extension(websocket_compression compression, bool offer_client_max_window_bits = false) noexcept {
        if (!compression.enabled_) {
            return;
        }
        append("permessage-deflate");
        if (compression.server_no_context_takeover_) {
            append("; server_no_context_takeover");
        }
        if (compression.client_no_context_takeover_) {
            append("; client_no_context_takeover");
        }
        if (compression.server_max_window_bits_) {
            append("; server_max_window_bits=");
            number(*compression.server_max_window_bits_);
        }
        if (compression.client_max_window_bits_) {
            append("; client_max_window_bits=");
            number(*compression.client_max_window_bits_);
        } else if (offer_client_max_window_bits) {
            append("; client_max_window_bits");
        }
    }
    [[nodiscard]] constexpr std::string_view view() const& noexcept RUVIA_LIFETIMEBOUND {
        return {bytes_.data(), size_};
    }
    std::string_view view() const&& = delete;
    [[nodiscard]] constexpr bool empty() const noexcept {
        return size_ == 0;
    }

private:
    constexpr void append(std::string_view text) noexcept {
        for (char ch : text) {
            bytes_[size_++] = ch;
        }
    }
    constexpr void number(int value) noexcept {
        if (value >= 10) {
            bytes_[size_++] = '1';
        }
        bytes_[size_++] = static_cast<char>('0' + value % 10);
    }
    std::array<char, 160> bytes_{};
    std::size_t size_{0};
};

template <typename connection_type>
class http_stream_submission;

}  // namespace detail

// The negotiation an RFC 8441 (HTTP/2) or RFC 9220 (HTTP/3) extended CONNECT
// 200 response committed on the wire. The runtime configures its websocket
// connection from this value, never from a separately recomputed
// compression/subprotocol tuple.
class websocket_extended_connect_negotiation final {
public:
    [[nodiscard]] std::string_view subprotocol() const& noexcept RUVIA_LIFETIMEBOUND {
        return subprotocol_;
    }
    std::string_view subprotocol() const&& = delete;
    [[nodiscard]] std::string take_subprotocol() && noexcept {
        return std::exchange(subprotocol_, {});
    }
    [[nodiscard]] websocket_compression compression() const noexcept {
        return compression_;
    }

private:
    template <typename connection_type>
    friend class detail::http_stream_submission;
    websocket_extended_connect_negotiation(std::string subprotocol, websocket_compression compression) noexcept :
        subprotocol_(std::move(subprotocol)),
        compression_(compression) {}
    std::string subprotocol_;
    websocket_compression compression_;
};

}  // namespace ruvia
