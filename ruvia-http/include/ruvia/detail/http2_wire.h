#pragma once

#include <cstddef>
#include <cstdint>

#include "ruvia/byte_view.h"

namespace ruvia::detail {

// RFC 9113 §4.1: callers validate output capacity and field widths before writing.
inline constexpr std::size_t http2_wire_frame_header_bytes = 9;
inline constexpr std::uint32_t http2_max_frame_payload_size = 0xffffffU;
inline constexpr std::uint32_t http2_max_stream_id = 0x7fffffffU;

[[nodiscard]] constexpr std::uint32_t read_http2_u32(byte_view bytes) noexcept {
    return (std::to_integer<std::uint32_t>(bytes[0]) << 24) | (std::to_integer<std::uint32_t>(bytes[1]) << 16) | (std::to_integer<std::uint32_t>(bytes[2]) << 8) | std::to_integer<std::uint32_t>(bytes[3]);
}

constexpr void write_http2_stream_id(mutable_byte_view output, std::uint32_t id) noexcept {
    output[0] = static_cast<std::byte>(id >> 24);
    output[1] = static_cast<std::byte>(id >> 16);
    output[2] = static_cast<std::byte>(id >> 8);
    output[3] = static_cast<std::byte>(id);
}

constexpr void write_http2_wire_frame_header(mutable_byte_view output, std::uint32_t length, std::uint8_t type, std::uint8_t flags, std::uint32_t stream_id) noexcept {
    output[0] = static_cast<std::byte>(length >> 16);
    output[1] = static_cast<std::byte>(length >> 8);
    output[2] = static_cast<std::byte>(length);
    output[3] = static_cast<std::byte>(type);
    output[4] = static_cast<std::byte>(flags);
    write_http2_stream_id(output.subspan(5), stream_id);
}

}  // namespace ruvia::detail
