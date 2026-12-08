#include "ruvia/websocket_frame.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>

#include "ruvia/borrowed_text.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/http_protocol.h"
#include "ruvia/utf8.h"
#include "ruvia/websocket_connection.h"
#include "websocket_deflate.h"
#include "websocket_inbound_assembler.h"

#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#include <emmintrin.h>
#elif defined(__ARM_NEON)
#include <arm_neon.h>
#endif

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

websocket_close_payload_encode_result encode_websocket_close_payload(websocket_close_code code, std::string_view reason) noexcept {
    if (reason.size() > 123) {
        return websocket_close_payload_encode_result(websocket_close_payload_encode_failure(websocket_close_payload_encode_error::reason_too_large));
    }
    if (!is_valid_utf8(reason)) {
        return websocket_close_payload_encode_result(websocket_close_payload_encode_failure(websocket_close_payload_encode_error::invalid_reason));
    }
    return websocket_close_payload_encode_result(websocket_encoded_close_payload(code, reason));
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

void websocket_inbound_assembler::release_completed(websocket_receive_storage& storage) noexcept {
    if (std::holds_alternative<websocket_inbound_idle>(state_)) {
        http_clear_string_retaining_small(message_, websocket_retained_buffer_bytes);
        storage.settle(websocket_receive_storage::slot::reassembly, message_);
    }
}

void websocket_inbound_assembler::discard(websocket_receive_storage& storage) noexcept {
    state_.template emplace<websocket_inbound_idle>();
    release_completed(storage);
}

websocket_inbound_result websocket_inbound_assembler::accept(const websocket_frame_view& frame, protocol_byte_limit message_limit, websocket_receive_storage& storage) {
    if (is_websocket_control_frame_kind(frame.kind())) {
        const auto opcode = static_cast<websocket_opcode>(frame.kind());
        return websocket_inbound_result::make_control_frame(opcode, frame.payload());
    }
    if (frame.kind() == websocket_frame_kind::continuation) {
        const auto* fragmented = std::get_if<websocket_inbound_fragmented>(&state_);
        if (fragmented == nullptr) {
            return websocket_inbound_result::make_failure(websocket_protocol_failure::protocol_error);
        }
        if (message_limit.addition_exceeds(message_.size(), frame.payload().size()) || !storage.reserve(websocket_receive_storage::slot::reassembly, message_, message_.size() + frame.payload().size())) {
            return websocket_inbound_result::make_failure(websocket_protocol_failure::message_too_large);
        }
        message_.append(frame.payload().data(), frame.payload().size());
        if (!frame.final()) {
            return websocket_inbound_result::make_continue();
        }
        const auto opcode = fragmented->opcode();
        const auto encoding = fragmented->encoding();
        state_.template emplace<websocket_inbound_idle>();
        return websocket_inbound_result::make_message(websocket_message::borrow(opcode, std::string_view(message_)), encoding);
    }
    if (frame.kind() == websocket_frame_kind::text || frame.kind() == websocket_frame_kind::binary) {
        if (std::get_if<websocket_inbound_fragmented>(&state_) != nullptr) {
            return websocket_inbound_result::make_failure(websocket_protocol_failure::protocol_error);
        }
        // websocket_try_read_frame already bounded this first frame by the message limit.
        const auto opcode = static_cast<websocket_opcode>(frame.kind());
        const auto encoding = frame.compressed() ? websocket_inbound_content_encoding::per_message_deflate : websocket_inbound_content_encoding::identity;
        if (frame.final()) {
            return websocket_inbound_result::make_message(websocket_message::borrow(opcode, frame.payload()), encoding);
        }
        if (!storage.reserve(websocket_receive_storage::slot::reassembly, message_, frame.payload().size())) {
            return websocket_inbound_result::make_failure(websocket_protocol_failure::message_too_large);
        }
        message_.assign(frame.payload().data(), frame.payload().size());
        state_.template emplace<websocket_inbound_fragmented>(opcode, encoding);
    }
    return websocket_inbound_result::make_continue();
}

}  // namespace detail
}  // namespace ruvia
