#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>

#include "ruvia/byte_view.h"
#include "ruvia/http_connection_advertisement.h"

// ORIGIN (RFC 8336 / RFC 9412) and ALTSVC (RFC 7838) payload codecs shared by
// the HTTP/2 and HTTP/3 engines and the public advertisement encoders.
namespace ruvia::detail {

inline constexpr std::size_t http_origin_length_prefix_bytes = 2;
inline constexpr std::size_t http_max_prefixed_origin_length = 0xffff;

[[nodiscard]] inline bool reserve_http_prefixed_origin(std::size_t& remaining, std::string_view origin) noexcept {
    if (origin.size() > http_max_prefixed_origin_length || remaining < http_origin_length_prefix_bytes || origin.size() > remaining - http_origin_length_prefix_bytes) {
        return false;
    }
    remaining -= http_origin_length_prefix_bytes + origin.size();
    return true;
}

inline std::byte* write_http_prefixed_origin(std::byte* out, std::string_view origin) noexcept {
    *out++ = static_cast<std::byte>((origin.size() >> 8) & 0xffU);
    *out++ = static_cast<std::byte>(origin.size() & 0xffU);
    if (!origin.empty()) {
        std::memcpy(out, origin.data(), origin.size());
    }
    return out + origin.size();
}

inline void write_http_origin_payload(mutable_byte_view payload, std::span<const std::string_view> origins) noexcept {
    auto* out = payload.data();
    for (const auto origin : origins) {
        out = write_http_prefixed_origin(out, origin);
    }
}

// RFC 9113 §4.1 / §5.1.1: 24-bit frame payload limit and 31-bit stream ID limit.
inline constexpr std::uint32_t http2_max_frame_payload_size = 16 * 1024 * 1024 - 1;
inline constexpr std::uint32_t http2_max_stream_id = 0x7fffffffU;

// RFC 7838 §§3–4: the response field and the frame carry the same value.
[[nodiscard]] bool is_valid_generated_alt_svc(std::string_view value) noexcept;

// RFC 7838 §4: ALTSVC on stream 0 carries an origin; on a stream it does not.
[[nodiscard]] constexpr bool is_valid_alternative_service_stream(std::uint32_t stream_id, bool has_origin) noexcept {
    return stream_id <= http2_max_stream_id && (stream_id == 0) == has_origin;
}

inline void http2_write_alternative_service_payload(mutable_byte_view payload, std::string_view origin, std::string_view field_value) noexcept {
    auto* out = write_http_prefixed_origin(payload.data(), origin);
    if (!field_value.empty()) {
        std::memcpy(out, field_value.data(), field_value.size());
    }
}

}  // namespace ruvia::detail
