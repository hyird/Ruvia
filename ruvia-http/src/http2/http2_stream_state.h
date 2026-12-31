#pragma once

#include <cstdint>

#include "multiplexed/http_binary_stream.h"
#include "ruvia/http_message.h"
#include "ruvia/http_multiplexed_stream.h"

namespace ruvia::detail {

enum class http2_push_reservation : std::uint8_t { none,
    local,
    remote };

// nghttp2 holds the address while a block is in flight. Stream retirement
// also waits for transport FIN, outstanding DATA credit and owner resets.
class http2_stream_state final {
public:
    explicit http2_stream_state(std::uint32_t stream_id) noexcept :
        id_(stream_id) {}
    http2_stream_state(const http2_stream_state&) = delete;
    http2_stream_state& operator=(const http2_stream_state&) = delete;
    http2_stream_state(http2_stream_state&&) = delete;
    http2_stream_state& operator=(http2_stream_state&&) = delete;

    [[nodiscard]] std::uint32_t id() const noexcept {
        return id_;
    }
    binary_stream_state message_;

    // END_STREAM on HEADERS is visible before the last CONTINUATION.
    void record_remote_head_end_stream() noexcept {
        head_end_pending_ = true;
    }
    [[nodiscard]] bool take_remote_head_end_stream() noexcept {
        const bool ended = head_end_pending_;
        head_end_pending_ = false;
        return ended;
    }
    [[nodiscard]] bool peer_half_closed() const noexcept {
        return head_end_pending_ || message_.read_ended();
    }
    [[nodiscard]] bool is_aborted() const noexcept {
        // Unlike QUIC, RST_STREAM terminates both directions.
        return message_.read_aborted();
    }
    [[nodiscard]] bool closed() const noexcept {
        // A local FIN can cross a fragmented terminal HEADERS. nghttp2 still
        // counts the stream until the field block completes (RFC 9113 §§5.1, 8.1).
        return is_aborted() || (message_.send_ended() && !deferred_fin_ && message_.read_ended());
    }

    void defer_fin() noexcept {
        deferred_fin_ = true;
    }
    [[nodiscard]] bool take_deferred_fin() noexcept {
        const bool pending = deferred_fin_;
        deferred_fin_ = false;
        return pending;
    }

    void mark_request_processed() noexcept {
        request_processed_ = true;
    }
    [[nodiscard]] bool request_processed() const noexcept {
        return request_processed_;
    }
    [[nodiscard]] bool peer_processed_request() const noexcept {
        return request_processed_ || message_.received_any_response_head();
    }

    void reserve_push(http2_push_reservation reservation, http_known_method method) noexcept {
        push_reservation_ = reservation;
        message_.promise_request(method, reservation == http2_push_reservation::local ? http_connection_role::server : http_connection_role::client);
    }
    void activate_push() noexcept {
        push_reservation_ = http2_push_reservation::none;
    }
    [[nodiscard]] http2_push_reservation push_reservation() const noexcept {
        return push_reservation_;
    }

    void add_window_debt(std::uint32_t bytes) noexcept {
        window_debt_ += bytes;
    }
    [[nodiscard]] std::uint32_t window_debt() const noexcept {
        return window_debt_;
    }
    [[nodiscard]] bool take_window_debt(std::uint32_t bytes) noexcept {
        if (bytes > window_debt_) {
            return false;
        }
        window_debt_ -= bytes;
        return true;
    }
    [[nodiscard]] bool hold_peer_concurrency_slot() noexcept {
        const bool held = peer_concurrency_slot_held_;
        peer_concurrency_slot_held_ = true;
        return !held;
    }
    [[nodiscard]] bool release_peer_concurrency_slot() noexcept {
        const bool held = peer_concurrency_slot_held_;
        peer_concurrency_slot_held_ = false;
        return held;
    }
    [[nodiscard]] bool hold_local_concurrency_slot() noexcept {
        const bool held = local_concurrency_slot_held_;
        local_concurrency_slot_held_ = true;
        return !held;
    }
    [[nodiscard]] bool release_local_concurrency_slot() noexcept {
        const bool held = local_concurrency_slot_held_;
        local_concurrency_slot_held_ = false;
        return held;
    }
    [[nodiscard]] bool owner_reset_pending() const noexcept {
        return owner_reset_pending_;
    }
    void mark_owner_reset_pending() noexcept {
        owner_reset_pending_ = true;
    }
    [[nodiscard]] bool take_owner_reset_pending() noexcept {
        const bool pending = owner_reset_pending_;
        owner_reset_pending_ = false;
        return pending;
    }

private:
    std::uint32_t id_;
    std::uint32_t window_debt_{0};
    http2_push_reservation push_reservation_{http2_push_reservation::none};
    bool peer_concurrency_slot_held_ : 1 {false};
    bool local_concurrency_slot_held_ : 1 {false};
    bool head_end_pending_ : 1 {false};
    bool deferred_fin_ : 1 {false};
    bool request_processed_ : 1 {false};
    bool owner_reset_pending_ : 1 {false};
};

}  // namespace ruvia::detail
