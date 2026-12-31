#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>

#include <tl/expected.hpp>

#include "ruvia/borrowed_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/checked_integer.h"
#include "ruvia/decode_step.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/http_protocol.h"

namespace ruvia {

// Each WebSocket connection buffer: transport input, pending output,
// compressed outbound payload and decompressed inbound message.
inline constexpr std::size_t websocket_retained_buffer_bytes = std::size_t{16} * 1024;

namespace detail {
struct websocket_close_code_policy final {
    static constexpr bool implicit_conversion = false;
    static constexpr const char* invalid_value_message = "invalid WebSocket Close status code";

    template <standard_integer integer_type>
    [[nodiscard]] static constexpr bool is_valid_value(integer_type value) noexcept {
        return (std::cmp_greater_equal(value, 1000) && std::cmp_less_equal(value, 1003)) || (std::cmp_greater_equal(value, 1007) && std::cmp_less_equal(value, 1014)) || (std::cmp_greater_equal(value, 3000) && std::cmp_less_equal(value, 4999));
    }
};
}  // namespace detail

// The supported Close status space from RFC 6455 section 7.4 and the IANA
// WebSocket Close Code registry. Role-specific restrictions remain with the
// connection. Local-only sentinel codes such as 1005/1006 are not wire values.
class websocket_close_code final : public checked_integer<websocket_close_code, std::uint16_t, detail::websocket_close_code_policy> {
public:
    using checked_integer::checked_integer;
};

static_assert(std::is_trivially_copyable_v<websocket_close_code>);
static_assert(sizeof(websocket_close_code) == sizeof(std::uint16_t));

namespace websocket_close_status {
inline constexpr auto normal_closure = websocket_close_code(1000);
inline constexpr auto going_away = websocket_close_code(1001);
inline constexpr auto internal_error = websocket_close_code(1011);
}  // namespace websocket_close_status

enum class websocket_opcode : std::uint8_t {
    text = 0x1,
    binary = 0x2,
    close = 0x8,
    ping = 0x9,
    pong = 0xA,
};

using websocket_mask_key = std::array<std::byte, 4>;
// Client transports must supply a fresh cryptographically random key per call.
// The context is borrowed and must outlive the connection. Failure is fatal to
// the transport: operations may throw and the caller must abort the connection.
using websocket_mask_key_generator = bool (*)(void*, websocket_mask_key&) noexcept;

// Maximum encoded size of an unmasked WebSocket frame header (2 bytes plus up
// to an 8-byte extended payload length; RFC 6455 §5.2).
inline constexpr std::size_t websocket_max_frame_header_bytes = 10;
using websocket_frame_header_bytes = std::array<std::byte, websocket_max_frame_header_bytes>;

// Wire failures are protocol values, not exceptions. The numeric values are the
// RFC 6455 §7.4.1 Close codes the connection must send before ending transport.
enum class websocket_protocol_failure : std::uint16_t {
    protocol_error = 1002,
    invalid_payload_data = 1007,
    message_too_large = 1009,
};

[[nodiscard]] constexpr std::uint16_t websocket_protocol_failure_close_code(websocket_protocol_failure failure) noexcept {
    return static_cast<std::uint16_t>(failure);
}

enum class websocket_frame_kind : std::uint8_t {
    continuation = 0x0,
    text = 0x1,
    binary = 0x2,
    close = 0x8,
    ping = 0x9,
    pong = 0xA,
};

[[nodiscard]] constexpr bool is_websocket_control_frame_kind(websocket_frame_kind kind) noexcept {
    return static_cast<std::uint8_t>(kind) >= 0x8;
}

enum class websocket_frame_masking : std::uint8_t { unmasked,
    masked };

struct websocket_frame_read_options final {
    bool permessage_deflate_{false};
    websocket_frame_masking masking_{websocket_frame_masking::unmasked};
};

struct websocket_frame_header_options final {
    bool final_{true};
    bool rsv1_{false};
    websocket_frame_masking masking_{websocket_frame_masking::unmasked};
};

// Validated two-byte frame prefix. The raw continuation opcode is preserved as
// its own kind instead of being normalized to Text plus an independent boolean;
// compression is likewise admitted only where RFC 7692 permits RSV1.
class websocket_frame_start final {
public:
    [[nodiscard]] constexpr websocket_frame_kind kind() const noexcept {
        return kind_;
    }

    [[nodiscard]] constexpr bool final() const noexcept {
        return final_;
    }

    [[nodiscard]] constexpr bool compressed() const noexcept {
        return compressed_;
    }

private:
    friend constexpr std::optional<websocket_frame_start> decode_websocket_frame_start(std::byte, std::byte, websocket_frame_read_options) noexcept;

    constexpr websocket_frame_start(websocket_frame_kind kind, bool final, bool compressed) noexcept :
        kind_(kind),
        final_(final),
        compressed_(compressed) {}

    websocket_frame_kind kind_;
    bool final_;
    bool compressed_;
};

namespace detail {

[[nodiscard]] constexpr bool is_invalid_websocket_opcode(std::uint8_t opcode, bool rsv1, bool final) noexcept {
    if (rsv1) {
        return opcode != 0x1 && opcode != 0x2;
    }
    return (opcode >= 0x3 && opcode <= 0x7) || opcode >= 0xB || (!final && opcode >= 0x8);
}

// RFC 6455 §§5.5–5.5.1: a nonempty Close starts with a two-byte status.
[[nodiscard]] constexpr bool is_invalid_websocket_control_frame(websocket_frame_kind kind, std::uint64_t payload_size) noexcept {
    return (is_websocket_control_frame_kind(kind) && payload_size > 125) || (kind == websocket_frame_kind::close && payload_size == 1);
}

[[nodiscard]] inline bool websocket_frame_length_exceeds_limit(std::uint64_t payload_size, protocol_byte_limit message_limit) noexcept {
    if (payload_size > static_cast<std::uint64_t>((std::numeric_limits<std::size_t>::max)())) {
        return true;
    }
    return message_limit.exceeds(static_cast<std::size_t>(payload_size));
}

// A control frame (Close/Ping/Pong) is capped at 125 bytes by RFC 6455 §5.5 and
// is explicitly NOT subject to the per-message size limit, so only data frames
// (Text/Binary/Continuation) are measured against max_message_bytes_.
[[nodiscard]] inline bool websocket_frame_exceeds_message_limit(websocket_frame_kind kind, std::uint64_t payload_size, protocol_byte_limit message_limit) noexcept {
    return !is_websocket_control_frame_kind(kind) && websocket_frame_length_exceeds_limit(payload_size, message_limit);
}

[[nodiscard]] constexpr std::uint16_t read_websocket_uint16(byte_view data) noexcept {
    return static_cast<std::uint16_t>((std::to_integer<std::uint16_t>(data[0]) << 8) | std::to_integer<std::uint16_t>(data[1]));
}

[[nodiscard]] constexpr tl::expected<std::uint64_t, websocket_protocol_failure> read_websocket_uint64(std::span<const std::byte, 8> data) noexcept {
    if ((std::to_integer<unsigned int>(data[0]) & 0x80U) != 0) {
        return tl::unexpected(websocket_protocol_failure::protocol_error);
    }
    std::uint64_t value = 0;
    for (const std::byte byte : data) {
        value = (value << 8) | std::to_integer<unsigned int>(byte);
    }
    return value;
}

}  // namespace detail

// Negotiated permessage-deflate allows the RSV1 (compressed) bit only on the
// first frame of a data message, never on a continuation or control frame
// (RFC 7692 §6.1). RSV2/RSV3 are always rejected.
[[nodiscard]] constexpr std::optional<websocket_frame_start> decode_websocket_frame_start(std::byte first_byte, std::byte second_byte, websocket_frame_read_options options) noexcept {
    const auto first = std::to_integer<unsigned int>(first_byte);
    const auto second = std::to_integer<unsigned int>(second_byte);
    const auto raw_opcode = static_cast<std::uint8_t>(first & 0x0FU);
    const bool rsv1 = (first & 0x40U) != 0;
    const bool final = (first & 0x80U) != 0;
    if ((first & 0x30U) != 0 || ((second & 0x80U) != 0) != (options.masking_ == websocket_frame_masking::masked) || (rsv1 && !options.permessage_deflate_) || detail::is_invalid_websocket_opcode(raw_opcode, rsv1, final)) {
        return std::nullopt;
    }
    // Control frames use the shortest length encoding; both extended
    // markers already exceed their limit (RFC 6455 §§5.2, 5.5).
    const auto kind = static_cast<websocket_frame_kind>(raw_opcode);
    if (detail::is_invalid_websocket_control_frame(kind, second & 0x7FU)) {
        return std::nullopt;
    }
    return websocket_frame_start(kind, final, rsv1);
}

// Encodes a frame header without the masking key. When masking is selected,
// the caller must append the 4-byte key and the masked payload.
// `opcode_bits` is 0 for a continuation frame (RFC 6455 section 5.4).
// Returns 0 without writing for invalid opcode/flags, an invalid payload
// length, or fewer than the required 2, 4 or 10 bytes of output.
[[nodiscard]] constexpr std::size_t encode_websocket_frame_header(mutable_byte_view output, std::uint8_t opcode_bits, std::size_t payload_size, websocket_frame_header_options options) noexcept {
    const std::size_t required = payload_size <= 125 ? 2 : (payload_size <= 0xFFFFU ? 4 : 10);
    if (output.size() < required || payload_size > (std::numeric_limits<std::int64_t>::max)() || detail::is_invalid_websocket_opcode(opcode_bits, options.rsv1_, options.final_) || detail::is_invalid_websocket_control_frame(static_cast<websocket_frame_kind>(opcode_bits), payload_size)) {
        return 0;
    }
    output[0] = static_cast<std::byte>((options.final_ ? 0x80U : 0U) | (options.rsv1_ ? 0x40U : 0U) | opcode_bits);
    const auto mask_bit = options.masking_ == websocket_frame_masking::masked ? 0x80U : 0U;
    if (payload_size <= 125) {
        output[1] = static_cast<std::byte>(mask_bit | payload_size);
    } else if (payload_size <= 0xFFFFU) {
        output[1] = static_cast<std::byte>(mask_bit | 126U);
        output[2] = static_cast<std::byte>((payload_size >> 8) & 0xFFU);
        output[3] = static_cast<std::byte>(payload_size & 0xFFU);
    } else {
        output[1] = static_cast<std::byte>(mask_bit | 127U);
        const auto size = static_cast<std::uint64_t>(payload_size);
        std::size_t cursor = 2;
        for (int shift = 56; shift >= 0; shift -= 8) {
            output[cursor++] = static_cast<std::byte>((size >> shift) & 0xFFU);
        }
    }
    return required;
}

namespace detail {

void mask_websocket_payload_to(std::byte* dst, const std::byte* src, std::size_t payload_size, websocket_mask_key mask_key) noexcept;

}  // namespace detail

// XORs `payload` with the 4-byte masking key in place (RFC 6455 §5.3), starting
// at key offset 0. Snapshot the key before mutating any overlapping payload.
inline void mask_websocket_payload(mutable_byte_view payload, std::span<const std::byte, 4> mask_key) noexcept {
    websocket_mask_key key;
    std::memcpy(key.data(), mask_key.data(), key.size());
    detail::mask_websocket_payload_to(payload.data(), payload.data(), payload.size(), key);
}

// The Close frame payload (RFC 6455 section 5.5.1): encoding the one an
// endpoint sends (a validated status code followed by an optional UTF-8
// reason, capped at the 125-byte control-frame limit) and checking the one a
// peer sent.
enum class websocket_close_payload_encode_error : std::uint8_t {
    invalid_reason,
    reason_too_large,
};

class websocket_encoded_close_payload final {
public:
    [[nodiscard]] constexpr byte_view bytes() const& noexcept RUVIA_LIFETIMEBOUND {
        return byte_view(bytes_.data(), size_);
    }
    byte_view bytes() const&& = delete;

    [[nodiscard]] std::string_view text() const& noexcept RUVIA_LIFETIMEBOUND {
        return as_chars(bytes());
    }
    std::string_view text() const&& = delete;

private:
    friend tl::expected<websocket_encoded_close_payload, websocket_close_payload_encode_error> encode_websocket_close_payload(websocket_close_code, std::string_view) noexcept;

    websocket_encoded_close_payload(websocket_close_code code, std::string_view reason) noexcept;

    std::array<std::byte, 125> bytes_{};
    std::uint8_t size_{0};
};

[[nodiscard]] tl::expected<websocket_encoded_close_payload, websocket_close_payload_encode_error> encode_websocket_close_payload(websocket_close_code code, std::string_view reason = {}) noexcept;

// The protocol failure a received Close payload commits, or nullopt when it is legal.
[[nodiscard]] std::optional<websocket_protocol_failure> websocket_close_payload_failure(byte_view payload_value) noexcept;
[[nodiscard]] inline std::optional<websocket_protocol_failure> websocket_close_payload_failure(std::string_view payload_value) noexcept {
    return websocket_close_payload_failure(as_bytes(payload_value));
}

class websocket_frame_need_input;
class websocket_frame_view;
using websocket_frame_read_failure = decode_failure<websocket_protocol_failure>;
// Parsing either needs more input, exposes one complete borrowed frame, or reports
// one typed protocol failure.
using websocket_frame_read_result = decode_step<websocket_frame_need_input, websocket_frame_view, websocket_frame_read_failure>;

[[nodiscard]] websocket_frame_read_result websocket_try_read_frame(http_io_buffer& buffer RUVIA_LIFETIMEBOUND, std::size_t& pending_consume, protocol_byte_limit message_limit, websocket_frame_read_options options) noexcept;

// One borrowed frame published by the wire reader, which owns masking, length,
// opcode/compression combinations, and Close payload validation. Payload
// storage must outlive the view.
class websocket_frame_view final {
public:
    [[nodiscard]] constexpr websocket_frame_kind kind() const noexcept {
        return kind_;
    }

    [[nodiscard]] constexpr std::string_view text() const noexcept {
        return payload_;
    }

    [[nodiscard]] byte_view bytes() const noexcept {
        return as_bytes(payload_);
    }

    [[nodiscard]] constexpr bool final() const noexcept {
        return final_;
    }

    [[nodiscard]] constexpr bool compressed() const noexcept {
        return compressed_;
    }

private:
    friend websocket_frame_read_result websocket_try_read_frame(http_io_buffer&, std::size_t&, protocol_byte_limit, websocket_frame_read_options) noexcept;

    constexpr websocket_frame_view(const websocket_frame_start& start, std::string_view payload_value) noexcept :
        kind_(start.kind()),
        payload_(payload_value),
        final_(start.final()),
        compressed_(start.compressed()) {}

    websocket_frame_kind kind_;
    std::string_view payload_;
    bool final_;
    bool compressed_;
};

// Drop the bytes the previously returned frame occupied. Consuming never moves
// bytes; the buffer moves the unread tail only when a later read needs room.
// A drained buffer keeps at most websocket_retained_buffer_bytes, so a burst
// of large messages does not stay pinned to the connection.
inline void consume_websocket_read_frame(http_io_buffer& buffer, std::size_t& pending_consume) noexcept {
    if (pending_consume == 0) {
        return;
    }
    buffer.consume(std::exchange(pending_consume, 0));
    if (buffer.empty()) {
        buffer.clear_retaining_small(websocket_retained_buffer_bytes);
    }
}

class websocket_frame_need_input final {
public:
    // Bytes the frame still lacks once its header is complete; 0 while the
    // header itself is incomplete. The header length is already within the
    // message limit.
    [[nodiscard]] constexpr std::size_t missing_bytes() const noexcept {
        return missing_bytes_;
    }

private:
    friend websocket_frame_read_result websocket_try_read_frame(http_io_buffer&, std::size_t&, protocol_byte_limit, websocket_frame_read_options) noexcept;

    explicit constexpr websocket_frame_need_input(std::size_t missing_bytes = 0) noexcept :
        missing_bytes_(missing_bytes) {}

    std::size_t missing_bytes_;
};

// Single owner of websocket frame decode (RFC 6455 §5.2): FIN/opcode/length
// parsing, role-correct masking validation, control-frame and length-limit
// validation, and in-place unmasking when the peer is a client.
// It never performs I/O and never throws for peer bytes; callers append transport
// input after websocket_frame_need_input, while websocket_frame_read_failure
// carries the Close reason. A returned frame stays in the buffer, counted by
// `pending_consume` (and reported in consumed_bytes()), until the next call or
// consume_websocket_read_frame().
[[nodiscard]] websocket_frame_read_result websocket_try_read_frame(http_io_buffer& buffer RUVIA_LIFETIMEBOUND, std::size_t& pending_consume, protocol_byte_limit message_limit, websocket_frame_read_options options) noexcept;

}  // namespace ruvia
