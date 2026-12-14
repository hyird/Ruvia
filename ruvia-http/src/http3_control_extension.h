#pragma once

#include <algorithm>
#include <array>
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
    struct frame final {
        explicit frame(std::size_t size) :
            size_(size) {
            if (size > inline_.size()) {
                bytes_ = std::make_unique_for_overwrite<std::byte[]>(size);
            }
        }

        [[nodiscard]] mutable_byte_view bytes() & noexcept RUVIA_LIFETIMEBOUND {
            return {bytes_ ? bytes_.get() : inline_.data(), size_};
        }

        std::unique_ptr<std::byte[]> bytes_;
        std::size_t size_;
        std::uint64_t wire_begin_{0};
        // An empty ORIGIN still carries a frame type and a zero length.
        std::array<std::byte, 2> inline_;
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
        return !frames_.has_unprovided();
    }

private:
    http3_output_queue<frame> frames_;
    std::uint64_t ack_offset_{0};
    std::size_t pending_bytes_{0};
    std::size_t written_{0};
    bool blocked_{false};
    bool writing_batch_{false};
};

// Reads HTTP/3 frame headers (RFC 9114 §7.1) off one received stream for the
// frame observer, without buffering: a varint split across inputs is
// accumulated in place. Unidirectional streams other than the control stream
// (§6.2) carry no frames and are ignored after their type.
class http3_received_frame_scanner final {
public:
    explicit http3_received_frame_scanner(bool bidirectional) noexcept :
        phase_(bidirectional ? phase::frame_type : phase::stream_type) {}

    template <typename observe_type>
    void scan(std::span<const std::byte> bytes, observe_type&& observe) {
        std::size_t offset = 0;
        while (offset < bytes.size() && phase_ != phase::ignored) {
            if (phase_ == phase::payload) {
                const auto skipped = static_cast<std::size_t>((std::min)(remaining_, static_cast<std::uint64_t>(bytes.size() - offset)));
                offset += skipped;
                remaining_ -= skipped;
                if (remaining_ == 0) {
                    phase_ = phase::frame_type;
                }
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
                // RFC 9114 §6.2.1: only the control stream carries frames.
                phase_ = value_ == 0 ? phase::frame_type : phase::ignored;
            } else if (phase_ == phase::frame_type) {
                type_ = value_;
                phase_ = phase::frame_length;
            } else {
                remaining_ = value_;
                observe(type_, value_);
                phase_ = remaining_ == 0 ? phase::frame_type : phase::payload;
            }
        }
    }

private:
    enum class phase : std::uint8_t {
        stream_type,
        frame_type,
        frame_length,
        payload,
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
