#pragma once

#include <nghttp3/nghttp3.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "ruvia/http3_connection.h"
#include "ruvia/http_multiplexed_stream.h"

namespace ruvia::detail {

// Dynamic ORIGIN frames share the control stream with nghttp3 output. The
// segment ledger preserves their wire order without advancing nghttp3 offsets
// for extension bytes. Each frame owns address-stable storage until its ACK.
class http3_control_extension_output final {
    struct frame final {
        explicit frame(std::size_t size) :
            bytes_(size) {}

        std::vector<std::byte> bytes_;
        std::size_t written_{0};
        std::size_t acknowledged_{0};
    };

    struct segment final {
        bool nghttp3_{true};
        std::size_t bytes_{0};
    };

public:
    http3_control_extension_output() noexcept = default;
    http3_control_extension_output(const http3_control_extension_output&) = delete;
    http3_control_extension_output& operator=(const http3_control_extension_output&) = delete;
    http3_control_extension_output(http3_control_extension_output&&) = delete;
    http3_control_extension_output& operator=(http3_control_extension_output&&) = delete;

    [[nodiscard]] http_submit_status queue(std::span<const std::string_view> origins, std::size_t limit);
    // nullopt leaves output to nghttp3; the caller owns the control stream id
    // and initializes output before trying either source.
    [[nodiscard]] std::optional<http3_transport_result> peek(nghttp3_conn* connection, std::int64_t control_id, std::size_t max_bytes, http3_stream_output& output) noexcept;
    [[nodiscard]] int commit(nghttp3_conn* connection, std::int64_t id, std::size_t bytes) noexcept;
    [[nodiscard]] int acknowledge(nghttp3_conn* connection, std::int64_t id, std::uint64_t bytes) noexcept;

    void block() noexcept {
        blocked_ = true;
    }

    void unblock() noexcept {
        blocked_ = false;
    }

    void shutdown() noexcept;

    [[nodiscard]] bool shutdown_requested() const noexcept {
        return shutdown_;
    }

    [[nodiscard]] bool flushed() const noexcept {
        return unwritten_bytes_ == 0;
    }

private:
    void acknowledge_frames(std::size_t bytes) noexcept;
    void reset() noexcept;

    std::deque<frame> frames_;
    std::deque<segment> segments_;
    std::size_t pending_bytes_{0};
    std::size_t unwritten_bytes_{0};
    std::size_t write_frame_{0};
    bool blocked_{false};
    bool shutdown_{false};
    bool peeked_{false};
    bool frame_in_progress_{false};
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
