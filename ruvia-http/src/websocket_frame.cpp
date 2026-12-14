#include "ruvia/websocket_frame.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string_view>

#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#include <emmintrin.h>
#elif defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#include "ruvia/byte_view.h"
#include "ruvia/utf8.h"

namespace ruvia {

websocket_encoded_close_payload::websocket_encoded_close_payload(websocket_close_code code, std::string_view reason) noexcept :
    size_(static_cast<std::uint8_t>(reason.size() + 2)) {
    const auto code_value = code.value();
    bytes_[0] = static_cast<std::byte>((code_value >> 8) & 0xFFU);
    bytes_[1] = static_cast<std::byte>(code_value & 0xFFU);
    if (!reason.empty()) {
        std::memcpy(bytes_.data() + 2, reason.data(), reason.size());
    }
}

tl::expected<websocket_encoded_close_payload, websocket_close_payload_encode_error> encode_websocket_close_payload(websocket_close_code code, std::string_view reason) noexcept {
    if (reason.size() > 123) {
        return tl::unexpected(websocket_close_payload_encode_error::reason_too_large);
    }
    if (!is_valid_utf8(reason)) {
        return tl::unexpected(websocket_close_payload_encode_error::invalid_reason);
    }
    return websocket_encoded_close_payload(code, reason);
}

std::optional<websocket_protocol_failure> websocket_close_payload_failure(byte_view payload_value) noexcept {
    // A malformed frame is a protocol error (close 1002); an otherwise-valid
    // frame whose reason is not valid UTF-8 is invalid payload data (close
    // 1007, RFC 6455 section 8.1).
    if (payload_value.size() == 1) {
        return websocket_protocol_failure::protocol_error;
    }
    if (payload_value.size() < 2) {
        return std::nullopt;
    }
    if (!websocket_close_code::is_valid_value(detail::read_websocket_uint16(payload_value))) {
        return websocket_protocol_failure::protocol_error;
    }
    if (!is_valid_utf8(as_chars(payload_value.subspan(2)))) {
        return websocket_protocol_failure::invalid_payload_data;
    }
    return std::nullopt;
}

namespace detail {

void mask_websocket_payload_to(std::byte* dst, const std::byte* src, std::size_t payload_size, std::span<const std::byte, 4> mask_key) noexcept {
    std::array<std::byte, 8> key_bytes;
    std::memcpy(key_bytes.data(), mask_key.data(), 4);
    std::memcpy(key_bytes.data() + 4, mask_key.data(), 4);
    std::uint64_t key = 0;
    std::memcpy(&key, key_bytes.data(), sizeof(key));
    std::size_t i = 0;
#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
    const auto wide_key = _mm_set1_epi64x(static_cast<long long>(key));
    for (; payload_size - i >= 16; i += 16) {
        const auto chunk = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i), _mm_xor_si128(chunk, wide_key));
    }
#elif defined(__ARM_NEON)
    const auto wide_key = vreinterpretq_u8_u64(vdupq_n_u64(key));
    for (; payload_size - i >= 16; i += 16) {
        const auto chunk = vld1q_u8(reinterpret_cast<const std::uint8_t*>(src + i));
        vst1q_u8(reinterpret_cast<std::uint8_t*>(dst + i), veorq_u8(chunk, wide_key));
    }
#endif
    for (; payload_size - i >= sizeof(key); i += sizeof(key)) {
        std::uint64_t word = 0;
        std::memcpy(&word, src + i, sizeof(word));
        word ^= key;
        std::memcpy(dst + i, &word, sizeof(word));
    }
    for (; i < payload_size; ++i) {
        dst[i] = src[i] ^ mask_key[i & 3U];
    }
}

}  // namespace detail
}  // namespace ruvia
