#pragma once

#include <bit>
#include <cstddef>
#include <span>
#include <string_view>
#include <variant>

#include "ruvia/http1_client_request.h"
#include "ruvia/http_io_buffer.h"

namespace ruvia {
class websocket_client_negotiation;

namespace detail {

// The driver owns this buffer independently of every request input. On
// success it holds the head plus ungated content if the whole write fits
// coalesce_limit_. The prepared head itself never includes content bytes.
struct http1_client_send_buffer final {
    http_io_buffer& storage_;
    std::size_t coalesce_limit_{0};
};

// Fixed public output may alias the inputs and can report buffer_too_small.
using http1_client_head_output = std::variant<std::span<char>, http1_client_send_buffer>;

[[nodiscard]] http1_client_request_prepare_result encode_http1_client_request(const http_origin_view& origin, const http_request_head_view& request, const http1_client_head_output& output, http1_client_request_wire_policy policy);
[[nodiscard]] http1_client_request_prepare_result encode_http1_websocket_request(const http_origin_view& origin, std::string_view target, std::span<const char, 24> encoded_key, const websocket_client_negotiation& negotiation, borrowed_http_headers headers, const http1_client_head_output& output, http_request_field_source source, http_request_target_policy target_policy);

[[nodiscard]] inline std::string_view http1_immediate_content(const http_request_content_plan& content, bool continue_gated) noexcept {
    const auto* known = content.known_length_content();
    return known != nullptr && !continue_gated ? known->text().value_or(std::string_view{}) : std::string_view{};
}

// Grow reusable writes in size classes without rounding a one-off large
// write up to twice its measured size. No earlier write may still be in flight.
[[nodiscard]] inline std::span<char> prepare_http1_client_write(http_io_buffer& buffer, std::size_t bytes) {
    buffer.clear();
    if (bytes > buffer.capacity()) {
        buffer.reserve(bytes <= http_retained_string_bytes ? std::bit_ceil(bytes) : bytes);
    }
    return buffer.prepare(bytes);
}

}  // namespace detail
}  // namespace ruvia
