#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string_view>
#include <variant>

#include "ruvia/websocket.h"
#include "ruvia/websocket_protocol.h"

namespace ruvia::detail {

// The one lifecycle check of server routes and clients.
void validate_websocket_lifecycle_options(const websocket_lifecycle_options& options);

// Validated options with an absent pong timeout defaulted to the ping interval.
[[nodiscard]] websocket_lifecycle_options normalize_websocket_lifecycle_options(websocket_lifecycle_options options);

enum class websocket_pong_observation : std::uint8_t {
    write_in_progress,
    no_active_read,
    observable,
};

enum class websocket_liveness_decision : std::uint8_t {
    idle,
    send_ping,
    abort_transport,
};

// Pure-value RFC 6455 liveness state machine and deadline tracker: heartbeat
// ping/pong challenge & timeout tracking, close-handshake timeout, idle
// timeout, and pauseable message-completion deadline. Zero Asio or I/O
// dependencies; callers pass monotonic millisecond timestamps explicitly.
class websocket_liveness_clock final {
public:
    websocket_liveness_clock(websocket_lifecycle_options options, std::int64_t started_at_ms);

    [[nodiscard]] const websocket_lifecycle_options& options() const noexcept {
        return options_;
    }

    // Half of the shortest configured timeout, at most one second; nullopt
    // when no timeout is configured.
    [[nodiscard]] std::optional<std::chrono::milliseconds> tick_interval() const noexcept {
        return tick_interval_;
    }

    [[nodiscard]] bool awaiting_pong() const noexcept {
        return std::holds_alternative<awaiting_pong_state>(state_);
    }

    void record_transfer(std::int64_t stamp_ms) noexcept {
        last_transfer_ms_ = stamp_ms;
    }

    void resume_pong_window_on_read_start(websocket_pong_observation observation, std::int64_t now_ms, std::int64_t stamp_ms) noexcept;
    void restart_pong_window(std::int64_t stamp_ms) noexcept;
    void track_message_completion(bool message_pending, std::int64_t stamp_ms) noexcept;
    void resume_message_clock(std::int64_t stamp_ms) noexcept;
    void pause_message_clock(std::int64_t now_ms) noexcept;

    [[nodiscard]] websocket_liveness_decision evaluate_tick(websocket_liveness_mode mode, websocket_pong_observation observation, std::int64_t last_active_ms, std::int64_t now_ms, std::int64_t stamp_ms) noexcept;

    void begin_ping_send() noexcept;
    [[nodiscard]] std::optional<std::uint64_t> pending_ping_challenge() const noexcept;
    void complete_ping_send(websocket_liveness_mode mode, std::uint64_t challenge, std::int64_t sent_at_ms) noexcept;
    [[nodiscard]] bool on_pong_received(std::string_view payload) noexcept;

    void enter_awaiting_peer_close(std::int64_t stamp_ms) noexcept;
    void reset() noexcept;

    [[nodiscard]] static std::array<char, 8> format_heartbeat_payload(std::uint64_t challenge) noexcept;

private:
    class idle_state final {};

    // The ping write and its Pong wait are separate states. A Pong may arrive
    // as soon as the transport accepts the bytes and before the write
    // coroutine is resumed, so the in-flight state must be visible to the
    // reader without starting the timeout prematurely.
    struct sending_ping_state final {
        std::uint64_t challenge_;
    };

    struct awaiting_pong_state final {
        std::int64_t sent_at_ms_;
        std::uint64_t challenge_;
    };

    struct awaiting_peer_close_state final {
        std::int64_t started_at_ms_;
    };

    using state_type = std::variant<idle_state, sending_ping_state, awaiting_pong_state, awaiting_peer_close_state>;

    websocket_lifecycle_options options_{};
    std::optional<std::chrono::milliseconds> tick_interval_{};
    state_type state_{idle_state{}};
    std::uint64_t heartbeat_sequence_{0};
    // When a frame byte was last read or written.
    std::int64_t last_transfer_ms_{0};
    // The message clock: its deadline while a read is pending, or what remains
    // of its budget while none is.
    std::optional<std::int64_t> message_deadline_ms_{};
    std::optional<std::int64_t> message_remaining_ms_{};
};

}  // namespace ruvia::detail
