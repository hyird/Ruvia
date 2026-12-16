#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>

#include <nghttp3/nghttp3.h>

#include "http3_output_queue.h"
#include "ruvia/byte_view.h"
#include "ruvia/http_multiplexed_stream.h"

namespace ruvia::detail {

// Only dynamic ORIGIN frames bypass nghttp3. Record their wire intervals
// when QUIC first accepts bytes, not when they are queued or offered.
class http3_control_extension_output final {
    struct origin_run final : http3_output_chunk {
        std::uint64_t wire_begin_{0};
    };

public:
    http3_control_extension_output() = default;
    http3_control_extension_output(const http3_control_extension_output&) = delete;
    http3_control_extension_output& operator=(const http3_control_extension_output&) = delete;
    http3_control_extension_output(http3_control_extension_output&&) = delete;
    http3_control_extension_output& operator=(http3_control_extension_output&&) = delete;

    [[nodiscard]] http_submit_status queue(std::span<const std::string_view> origins, std::size_t limit);
    [[nodiscard]] byte_view peek(const nghttp3_conn* connection, std::int64_t control_id) noexcept;
    void commit(std::size_t bytes, std::uint64_t committed_unacked) noexcept;
    [[nodiscard]] int acknowledge(nghttp3_conn* connection, std::int64_t id, std::uint64_t bytes) noexcept;

    void block() noexcept {
        blocked_ = true;
    }

    void unblock() noexcept {
        blocked_ = false;
    }

    [[nodiscard]] bool flushed() const noexcept {
        return !runs_ || (!writing_ && !runs_->has_unprovided());
    }

private:
    // Clients and servers using only the initial ORIGIN never queue an extension.
    std::unique_ptr<http3_output_queue<origin_run>> runs_;
    origin_run* writing_{nullptr};
    std::uint64_t ack_offset_{0};
    std::size_t pending_bytes_{0};
    std::size_t written_{0};
    bool blocked_{false};
    bool writing_batch_{false};
};

// Reads HTTP/3 frame headers (RFC 9114 §7.1) and optional frame/QPACK-encoder
// payload slices off one received stream without buffering: a varint split
// across inputs is accumulated in place. Unidirectional streams other than
// control (0x00) and QPACK encoder (0x02) are ignored after their stream type.
class http3_received_frame_scanner final {
public:
    static constexpr std::uint64_t qpack_encoder_payload_type = (~std::uint64_t{0});

    explicit http3_received_frame_scanner(bool bidirectional = true) noexcept :
        phase_(bidirectional ? phase::frame_type : phase::stream_type) {}

    template <typename observe_frame_type, typename observe_payload_type>
    void scan(std::span<const std::byte> bytes, observe_frame_type&& observe_frame, observe_payload_type&& observe_payload) {
        std::size_t offset = 0;
        while (offset < bytes.size() && phase_ != phase::ignored) {
            if (phase_ == phase::qpack_encoder) {
                observe_payload(qpack_encoder_payload_type, bytes.subspan(offset), false);
                return;
            }
            if (phase_ == phase::payload) {
                const auto take = static_cast<std::size_t>((std::min)(remaining_, static_cast<std::uint64_t>(bytes.size() - offset)));
                const auto slice = bytes.subspan(offset, take);
                offset += take;
                remaining_ -= take;
                const bool ended = remaining_ == 0;
                if (ended) {
                    phase_ = phase::frame_type;
                }
                observe_payload(type_, slice, ended);
                continue;
            }
            const auto byte = static_cast<std::uint8_t>(bytes[offset++]);
            if (varint_size_ == 0) {
                varint_size_ = static_cast<std::uint8_t>(1U << (byte >> 6));
                value_ = byte & 0x3fU;
                varint_read_ = 1;
            } else {
                value_ = (value_ << 8) | byte;
                ++varint_read_;
            }
            if (varint_read_ != varint_size_) {
                continue;
            }
            varint_size_ = 0;
            if (phase_ == phase::stream_type) {
                // RFC 9114 §6.2.1 / RFC 9204 §4.2: track control (0x00) frames
                // and QPACK encoder (0x02) stream bytes.
                if (value_ == 0) {
                    phase_ = phase::frame_type;
                } else if (value_ == 2) {
                    phase_ = phase::qpack_encoder;
                } else {
                    phase_ = phase::ignored;
                }
            } else if (phase_ == phase::frame_type) {
                type_ = value_;
                phase_ = phase::frame_length;
            } else {
                remaining_ = value_;
                observe_frame(type_, value_);
                if (remaining_ == 0) {
                    phase_ = phase::frame_type;
                    observe_payload(type_, {}, true);
                } else {
                    phase_ = phase::payload;
                }
            }
        }
    }

    template <typename observe_type>
    void scan(std::span<const std::byte> bytes, observe_type&& observe) {
        scan(bytes, std::forward<observe_type>(observe), [](std::uint64_t, std::span<const std::byte>, bool) noexcept {});
    }

private:
    enum class phase : std::uint8_t {
        stream_type,
        frame_type,
        frame_length,
        payload,
        qpack_encoder,
        ignored,
    };

    phase phase_;
    std::uint8_t varint_size_{0};
    std::uint8_t varint_read_{0};
    std::uint64_t value_{0};
    std::uint64_t type_{0};
    std::uint64_t remaining_{0};
};

}  // namespace ruvia::detail
