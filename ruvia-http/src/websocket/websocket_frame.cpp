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
#include "websocket/websocket_close.h"
#include "websocket_mask.h"

#ifdef RUVIA_AVX2_DISPATCH
#include "ruvia/detail/x86_features.h"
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

tl::expected<websocket_encoded_close_payload, websocket_close_payload_encode_error> encode_websocket_close_payload(websocket_close_code code, std::string_view reason) noexcept {
    if (reason.size() > 123) {
        return tl::unexpected(websocket_close_payload_encode_error::reason_too_large);
    }
    if (!is_valid_utf8(reason)) {
        return tl::unexpected(websocket_close_payload_encode_error::invalid_reason);
    }
    return websocket_encoded_close_payload(code, reason);
}

namespace {

[[nodiscard]] std::optional<websocket_protocol_failure> close_reason_failure(byte_view payload, std::size_t missing = 0) noexcept {
    if (payload.size() <= 2) {
        return std::nullopt;
    }
    const auto reason = as_chars(payload.subspan(2));
    const auto prefix = utf8_prefix(reason, reason.size()).size();
    if (prefix == reason.size()) {
        return std::nullopt;
    }
    // RFC 6455 §§5.5.1, 8.1: a split scalar is possible only if its
    // entire prefix is legal and the declared Close has room to finish it.
    if (missing != 0) {
        const auto lead = static_cast<unsigned char>(reason[prefix]);
        const std::size_t width = lead >= 0xF0 ? 4 : (lead >= 0xE0 ? 3 : 2);
        const auto tail = reason.size() - prefix;
        if (lead >= 0xC2 && lead <= 0xF4 && tail + missing >= width && scan_utf8_sequence(reason, prefix).length_ == tail) {
            return std::nullopt;
        }
    }
    return websocket_protocol_failure::invalid_payload_data;
}

}  // namespace

std::optional<websocket_protocol_failure> websocket_close_payload_failure(byte_view payload_value) noexcept {
    // A malformed frame is a protocol error (close 1002); an otherwise-valid
    // frame whose reason is not valid UTF-8 is invalid payload data (close
    // 1007, RFC 6455 section 8.1).
    if (detail::is_invalid_websocket_control_frame(websocket_frame_kind::close, payload_value.size())) {
        return websocket_protocol_failure::protocol_error;
    }
    if (payload_value.size() >= 2 && !websocket_close_code::is_valid_value(detail::read_websocket_uint16(payload_value))) {
        return websocket_protocol_failure::protocol_error;
    }
    return close_reason_failure(payload_value);
}

namespace detail {

void mask_websocket_payload_to(std::byte* dst, const std::byte* src, std::size_t payload_size, websocket_mask_key mask_key) noexcept {
    std::uint32_t low;
    std::memcpy(&low, mask_key.data(), sizeof(low));
    const auto key = (static_cast<std::uint64_t>(low) << 32) | low;
#ifdef RUVIA_AVX2_DISPATCH
    if (payload_size >= 256 && has_avx2()) [[unlikely]] {
        return mask_websocket_blocks_avx2(dst, src, payload_size, key);
    }
#endif
    std::size_t i = 0;
#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
    const auto wide_key = _mm_set1_epi64x(static_cast<long long>(key));
    const auto block = [src, dst, wide_key](std::size_t at) {
        __m128i chunk;
        std::memcpy(&chunk, src + at, sizeof(chunk));
        chunk = _mm_xor_si128(chunk, wide_key);
        std::memcpy(dst + at, &chunk, sizeof(chunk));
    };
    for (; payload_size - i >= 32; i += 32) {
        block(i);
        block(i + 16);
    }
    if (payload_size - i >= 16) {
        block(i);
        i += 16;
    }
#elif defined(__ARM_NEON)
    const auto wide_key = vreinterpretq_u8_u64(vdupq_n_u64(key));
    for (; payload_size - i >= 16; i += 16) {
        const auto chunk = vld1q_u8(reinterpret_cast<const std::uint8_t*>(src + i));
        vst1q_u8(reinterpret_cast<std::uint8_t*>(dst + i), veorq_u8(chunk, wide_key));
    }
#endif
    if (i != payload_size) {
        mask_websocket_tail(dst, src, i, payload_size, key);
    }
}

}  // namespace detail

websocket_frame_read_result websocket_try_read_frame(http_io_buffer& buffer, std::size_t& pending_consume, protocol_byte_limit message_limit, websocket_frame_read_options options) noexcept {
    consume_websocket_read_frame(buffer, pending_consume);
    const auto read = detail::read_websocket_frame({buffer.data(), buffer.size()}, message_limit, options);
    pending_consume = read.consumed_bytes();
    return read;
}

websocket_frame_read_result detail::read_websocket_frame(std::span<char> input, protocol_byte_limit message_limit, websocket_frame_read_options options) noexcept {
    const auto raw = std::as_writable_bytes(input);
    const auto available = raw.size();
    const bool masked = options.masking_ == websocket_frame_masking::masked;
    const auto mask_bytes = masked ? std::size_t{4} : std::size_t{0};
    if (available == 0) {
        return {0, websocket_frame_need_input{}};
    }
    // Check the opcode and flags even before the length octet arrives.
    const auto second = available == 1 ? (masked ? std::byte{0x80} : std::byte{}) : raw[1];
    const auto frame_start = decode_websocket_frame_start(raw[0], second, options);
    if (!frame_start) {
        return {0, websocket_frame_read_failure(websocket_protocol_failure::protocol_error)};
    }
    const auto minimum_payload = frame_start->kind() == websocket_frame_kind::continuation && frame_start->final() ? options.pending_utf8_bytes_ : 0;
    std::size_t header_size = 2;
    // Before the length arrives, apply the same limits to the shortest
    // possible payload. A final continuation must finish a split scalar.
    std::uint64_t length = available == 1 ? minimum_payload : std::to_integer<unsigned int>(second) & 0x7FU;
    if (available >= 2 && length >= 126) {
        // RFC 6455 §§5.2, 10.4: zero-fill missing low octets to bound the
        // payload before asking for more input. A minimal encoding also
        // imposes a lower bound even when only the marker has arrived.
        const bool wide = length == 127;
        const auto minimum = wide ? 65536U : 126U;
        header_size += wide ? 8U : 2U;
        length = 0;
        for (std::size_t i = 2; i < header_size && i < available; ++i) {
            length |= std::to_integer<std::uint64_t>(raw[i]) << (8 * (header_size - i - 1));
        }
        if (length >> 63) {
            return {0, websocket_frame_read_failure(websocket_protocol_failure::protocol_error)};
        }
        if (length < minimum) {
            // Six leading zero octets already rule out a 64-bit encoding.
            if (available >= (wide ? header_size - 2 : header_size)) {
                return {0, websocket_frame_read_failure(websocket_protocol_failure::protocol_error)};
            }
            length = minimum;
        }
    }
    // A continuation has only the remaining message budget. Interleaved
    // control frames have their own 125-byte limit (RFC 6455 §§5.4–5.5).
    if (!is_websocket_control_frame_kind(frame_start->kind())) {
        const auto prior = frame_start->kind() == websocket_frame_kind::continuation ? options.prior_payload_bytes_ : 0;
        const auto limit = message_limit.read_ceiling();
        if (prior > limit || length > limit - prior) {
            return {0, websocket_frame_read_failure(websocket_protocol_failure::message_too_large)};
        }
    }
    // RFC 6455 §§5.6, 8.1: only a non-final fragment can defer the
    // remaining UTF-8 bytes. No masking key or payload can change this.
    if (length < minimum_payload) {
        return {0, websocket_frame_read_failure(websocket_protocol_failure::invalid_payload_data)};
    }
    // The length prefix already gives a lower bound. A smaller feed
    // cannot make a frame fit a fixed input buffer (RFC 6455 §10.4).
    const auto payload_offset = header_size + mask_bytes;
    if (payload_offset > options.max_frame_bytes_ || length > options.max_frame_bytes_ - payload_offset) {
        return {0, websocket_frame_read_failure(websocket_protocol_failure::message_too_large)};
    }
    if (available < header_size) {
        return {0, websocket_frame_need_input{}};
    }
    const auto total_frame_bytes = payload_offset + static_cast<std::size_t>(length);
    const auto missing = available < total_frame_bytes ? total_frame_bytes - available : 0;
    const bool close = frame_start->kind() == websocket_frame_kind::close;
    if (missing != 0 && (!close || available < payload_offset + 2)) {
        if (close && available == payload_offset + 1) {
            // The first network-order octet bounds every possible status.
            // Inspect it without modifying a partially received masked frame.
            const auto first = raw[payload_offset] ^ (masked ? raw[header_size] : std::byte{});
            const auto low = std::to_integer<unsigned>(first) << 8;
            if (!detail::websocket_close_code_policy::intersects(low, low + 255U)) {
                return {0, websocket_frame_read_failure(websocket_protocol_failure::protocol_error)};
            }
        }
        return {0, websocket_frame_need_input(missing)};
    }
    const auto payload_size = static_cast<std::size_t>(length);
    const auto payload_slice = raw.subspan(payload_offset, payload_size - missing);
    const auto toggle_mask = [&] {
        if (masked) {
            mask_websocket_payload(payload_slice, std::span<const std::byte, 4>(raw.data() + header_size, 4));
        }
    };
    toggle_mask();
    if (close && !payload_slice.empty()) {
        // The validated MASK bit identifies the sender (RFC 6455 §5.1).
        const auto peer = masked ? websocket_protocol_role::client : websocket_protocol_role::server;
        const auto code = detail::read_websocket_uint16(payload_slice);
        const auto failure = websocket_close_code::is_valid_value(code) && detail::can_send_websocket_close_code(peer, code) ? close_reason_failure(payload_slice, missing) : websocket_protocol_failure::protocol_error;
        if (failure || missing != 0) {
            // Neither rejected nor incomplete frames consume any wire bytes.
            toggle_mask();
            if (failure) {
                return {0, websocket_frame_read_failure(*failure)};
            }
            return {0, websocket_frame_need_input(missing)};
        }
    }
    return {total_frame_bytes, websocket_frame_view(*frame_start, std::string_view(input.data() + payload_offset, payload_size))};
}

}  // namespace ruvia
