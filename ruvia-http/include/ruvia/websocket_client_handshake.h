#pragma once

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <span>
#include <string_view>
#include <type_traits>

#include <tl/expected.hpp>

#include "ruvia/borrowed_text.h"
#include "ruvia/http1_client_request.h"
#include "ruvia/http1_client_response.h"
#include "ruvia/http_authority.h"
#include "ruvia/http_client_response_head.h"
#include "ruvia/http_header.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/websocket_protocol.h"

namespace ruvia {

struct websocket_client_negotiation_config_view final {
    borrowed_span<std::string_view> subprotocols_{};
    websocket_client_deflate_offer deflate_{};
};
// The one failure shape of a client opening handshake over HTTP/1.1 Upgrade
// (RFC 6455 section 4.1) or Extended CONNECT (RFC 8441 over HTTP/2, RFC 9220
// over HTTP/3).
enum class websocket_client_handshake_error : std::uint8_t {
    // Not 101 over HTTP/1.1, not 2xx over Extended CONNECT.
    response_status,
    // Extended CONNECT: the 2xx HEADERS ended the stream.
    stream_closed,
    // HTTP/1.1: Sec-WebSocket-Accept is missing, repeated or wrong.
    accept,
    // HTTP/1.1: no Upgrade: websocket.
    upgrade,
    // HTTP/1.1: no Connection: Upgrade.
    connection,
    subprotocol,
    extensions,
    // Extended CONNECT: a connection-specific response field (RFC 9113
    // section 8.2.2, RFC 9114 section 4.2).
    forbidden_field,
};
struct websocket_client_negotiation_result_view final {
    // Borrows the supplied response headers.
    std::string_view selected_subprotocol_{};
    websocket_compression compression_{};
};

class websocket_client_negotiation;
namespace detail {
// The server's Sec-WebSocket-Protocol and Sec-WebSocket-Extensions selection
// against the offer; `extended` (RFC 8441) also rejects connection-specific
// fields. The result view borrows `fields`.
[[nodiscard]] tl::expected<websocket_client_negotiation_result_view, websocket_client_handshake_error> validate_websocket_client_selection(const websocket_client_negotiation& negotiation, std::span<const http_header> fields, bool extended);
[[nodiscard]] tl::expected<websocket_client_negotiation_result_view, websocket_client_handshake_error> validate_websocket_client_selection(const websocket_client_negotiation& negotiation, const http_header_block& fields, bool extended);
}  // namespace detail

// HTTP-version-independent RFC 6455/7692 client negotiation owner. Configuration
// is copied once. It supplies request fields to HTTP/1 Upgrade or
// RFC 8441 Extended CONNECT, and validates the server's exact selection; the
// version-specific response validators check the same selection after their
// own status checks.
// All offer views expire with this owner; response views expire with the head.
class websocket_client_negotiation final {
public:
    // Validates the subprotocols and the deflate offer, including its deflater.
    static void validate_configuration(websocket_client_negotiation_config_view config);
    explicit websocket_client_negotiation(websocket_client_negotiation_config_view config);
    websocket_client_negotiation(websocket_client_negotiation&&) noexcept = default;
    websocket_client_negotiation& operator=(websocket_client_negotiation&&) = delete;
    websocket_client_negotiation(const websocket_client_negotiation&) = delete;
    websocket_client_negotiation& operator=(const websocket_client_negotiation&) = delete;
    [[nodiscard]] std::span<const http_header> request_fields() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::span<const http_header>(fields_.data(), field_count_);
    }
    std::span<const http_header> request_fields() const&& = delete;
    // The server's Sec-WebSocket-Protocol and Sec-WebSocket-Extensions selection
    // in `fields` alone, without status or connection-specific field checks.
    [[nodiscard]] tl::expected<websocket_client_negotiation_result_view, websocket_client_handshake_error> validate_fields(std::span<const http_header> fields RUVIA_LIFETIMEBOUND) const;
    [[nodiscard]] tl::expected<websocket_client_negotiation_result_view, websocket_client_handshake_error> validate_fields(const http_header_block& fields RUVIA_LIFETIMEBOUND) const;
    tl::expected<websocket_client_negotiation_result_view, websocket_client_handshake_error> validate_fields(const http_header_block&&) const = delete;
    template <detail::temporary_owning_contiguous_range<http_header> fields_type>
    tl::expected<websocket_client_negotiation_result_view, websocket_client_handshake_error> validate_fields(fields_type&&) const = delete;
    template <typename element_type>
        requires std::same_as<std::remove_cv_t<element_type>, http_header>
    tl::expected<websocket_client_negotiation_result_view, websocket_client_handshake_error> validate_fields(std::initializer_list<element_type>) const = delete;

private:
    friend tl::expected<websocket_client_negotiation_result_view, websocket_client_handshake_error> detail::validate_websocket_client_selection(const websocket_client_negotiation&, std::span<const http_header>, bool);
    friend tl::expected<websocket_client_negotiation_result_view, websocket_client_handshake_error> detail::validate_websocket_client_selection(const websocket_client_negotiation&, const http_header_block&, bool);

    websocket_client_deflate_offer deflate_;
    std::array<http_header, 3> fields_{};
    std::size_t field_count_{0};
    // The owned Sec-WebSocket-Protocol request value; empty when none is offered.
    std::string_view offered_subprotocols_{};
};

class http1_parsed_client_response_head;

// RFC 6455 section 4.1 opening handshake over HTTP/1.1 Upgrade. The caller
// owns the base64-encoded 16-byte nonce (`encoded_key`), the negotiation and the
// application headers for the whole exchange; subprotocols and the deflate offer
// are validated by websocket_client_negotiation.

// Rejects application headers the handshake or request writer generates itself
// (Host, framing, Expect, Upgrade/Connection and every Sec-WebSocket-* field)
// and any header the request writer would refuse. Version-independent: call it
// before the HTTP version of the exchange is known.
void validate_websocket_client_handshake_headers(argument_list<http_header_view> headers);

[[nodiscard]] http1_client_request_prepare_result prepare_http1_websocket_client_request(const http_origin_view& origin, std::string_view target, std::span<const char, 24> encoded_key, const websocket_client_negotiation& negotiation, borrowed_http_headers headers, std::span<char> head_buffer RUVIA_LIFETIMEBOUND, http_request_field_source source = http_request_field_source::generated, http_request_target_policy target_policy = http_request_target_policy::strict_rfc3986);

// Validates the 101 response against the key, then the server's selection
// against the negotiation. The result view borrows the response head.
[[nodiscard]] tl::expected<websocket_client_negotiation_result_view, websocket_client_handshake_error> validate_http1_websocket_client_response(std::span<const char, 24> encoded_key, const websocket_client_negotiation& negotiation, const http1_parsed_client_response_head& response RUVIA_LIFETIMEBOUND);
tl::expected<websocket_client_negotiation_result_view, websocket_client_handshake_error> validate_http1_websocket_client_response(std::span<const char, 24>, const websocket_client_negotiation&, const http1_parsed_client_response_head&&) = delete;

// Extended CONNECT over HTTP/2 or HTTP/3: validates the server's 2xx final
// head on a still-open stream, then its selection against the negotiation.
// The result view borrows the response head.
[[nodiscard]] tl::expected<websocket_client_negotiation_result_view, websocket_client_handshake_error> validate_extended_connect_websocket_client_response(const websocket_client_negotiation& negotiation, const http_client_response_head& head RUVIA_LIFETIMEBOUND, http_stream_end end_stream);
tl::expected<websocket_client_negotiation_result_view, websocket_client_handshake_error> validate_extended_connect_websocket_client_response(const websocket_client_negotiation&, const http_client_response_head&&, http_stream_end) = delete;
}  // namespace ruvia
