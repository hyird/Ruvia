#pragma once

#ifdef RUVIA_ENABLE_HTTP2

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

#include "ruvia/byte_view.h"

namespace ruvia {

inline constexpr std::string_view http2_client_preface = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
inline constexpr std::size_t http2_frame_header_bytes = 9;
inline constexpr std::uint32_t http2_default_max_frame_size = 16 * 1024;
inline constexpr std::uint32_t http2_max_frame_size = 16 * 1024 * 1024 - 1;

enum class http2_frame_type : std::uint8_t { data = 0x0,
    headers = 0x1,
    priority = 0x2,
    rst_stream = 0x3,
    settings = 0x4,
    push_promise = 0x5,
    ping = 0x6,
    goaway = 0x7,
    window_update = 0x8,
    continuation = 0x9,
    alternative_service = 0xa,
    origin = 0xc,
    priority_update = 0x10 };
enum class http2_error_code : std::uint32_t { no_error = 0x0,
    protocol_error = 0x1,
    internal_error = 0x2,
    flow_control_error = 0x3,
    settings_timeout = 0x4,
    stream_closed = 0x5,
    frame_size_error = 0x6,
    refused_stream = 0x7,
    cancel = 0x8,
    compression_error = 0x9,
    connect_error = 0xa,
    enhance_your_calm = 0xb,
    inadequate_security = 0xc,
    http11_required = 0xd };
enum class http2_setting_id : std::uint16_t { header_table_size = 0x1,
    enable_push = 0x2,
    max_concurrent_streams = 0x3,
    initial_window_size = 0x4,
    max_frame_size = 0x5,
    max_header_list_size = 0x6,
    enable_connect_protocol = 0x8,
    no_rfc7540_priorities = 0x9 };

struct http2_frame_header final {
    std::uint32_t length_{0};
    std::uint8_t type_{0};
    std::uint8_t flags_{0};
    std::uint32_t stream_id_{0};
};

// RFC 9113 section 4.1. The reserved stream-identifier bit is ignored.
[[nodiscard]] inline constexpr std::optional<http2_frame_header> parse_http2_frame_header(byte_view bytes_value) noexcept {
    if (bytes_value.size() < http2_frame_header_bytes) {
        return std::nullopt;
    }
    const auto byte = [bytes_value](std::size_t index) constexpr noexcept {
        return std::to_integer<std::uint32_t>(bytes_value[index]);
    };
    return http2_frame_header{
        .length_ = (byte(0) << 16) | (byte(1) << 8) | byte(2),
        .type_ = std::to_integer<std::uint8_t>(bytes_value[3]),
        .flags_ = std::to_integer<std::uint8_t>(bytes_value[4]),
        .stream_id_ = ((byte(5) & 0x7fU) << 24) | (byte(6) << 16) | (byte(7) << 8) | byte(8),
    };
}

[[nodiscard]] inline constexpr bool encode_http2_frame_header(mutable_byte_view output, std::uint32_t length, http2_frame_type type, std::uint8_t flags, std::uint32_t stream_id) noexcept {
    if (output.size() < http2_frame_header_bytes || length > http2_max_frame_size || stream_id > 0x7fffffffU) {
        return false;
    }
    output[0] = static_cast<std::byte>((length >> 16) & 0xffU);
    output[1] = static_cast<std::byte>((length >> 8) & 0xffU);
    output[2] = static_cast<std::byte>(length & 0xffU);
    output[3] = static_cast<std::byte>(type);
    output[4] = static_cast<std::byte>(flags);
    output[5] = static_cast<std::byte>((stream_id >> 24) & 0x7fU);
    output[6] = static_cast<std::byte>((stream_id >> 16) & 0xffU);
    output[7] = static_cast<std::byte>((stream_id >> 8) & 0xffU);
    output[8] = static_cast<std::byte>(stream_id & 0xffU);
    return true;
}

enum class http2_cleartext_preface_probe : std::uint8_t {
    http1,
    need_input,
    complete_preface,
    drop_connection,
};

// Classify bytes that arrived on a cleartext listener before HTTP/1 parsing.
// A matching or truncated client preface is prior-knowledge HTTP/2. A `PRI `
// prefix that cannot become the preface is dropped. Anything else is HTTP/1.
[[nodiscard]] inline http2_cleartext_preface_probe probe_http2_cleartext_preface(std::string_view current) noexcept {
    if (current.empty()) {
        return http2_cleartext_preface_probe::http1;
    }

    if (current.starts_with(::ruvia::http2_client_preface) || ::ruvia::http2_client_preface.starts_with(current)) {
        return current.size() >= ::ruvia::http2_client_preface.size() ? http2_cleartext_preface_probe::complete_preface : http2_cleartext_preface_probe::need_input;
    }

    if (current.starts_with("PRI ")) {
        return http2_cleartext_preface_probe::drop_connection;
    }
    return http2_cleartext_preface_probe::http1;
}

[[nodiscard]] inline http2_cleartext_preface_probe probe_http2_cleartext_preface(byte_view current) noexcept {
    return probe_http2_cleartext_preface(as_chars(current));
}

}  // namespace ruvia

#endif  // RUVIA_ENABLE_HTTP2
