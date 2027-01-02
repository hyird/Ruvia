#pragma once

#include <chrono>
#include <cstdint>
#include <optional>

#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_timer.h"

namespace ruvia::detail {

// The callback may outlive its exchange. Keep both the timer and its
// cancellation source in the awaiting frame, not in the connection.
class client_callback_deadline final {
public:
    [[nodiscard]] stop_token arm(const worker_ref& worker, const operation_deadline& timeout) &;

private:
    stop_source stop_;
    worker_timer_registration timer_;
};

// Unified value-semantic deadline state machine shared by HTTP/1, HTTP/2 and HTTP/3
// client exchanges: admission/acquisition, connect, total request_timeout_,
// read/write inactivity, consumer backpressure suspension, ordinary tunnel
// preservation of request_timeout_ with tunnel idle_timeout_, and WebSocket exemption.
enum class client_exchange_deadline_phase : std::uint8_t {
    acquiring,
    connecting,
    exchanging,
    reading_body,
    ordinary_tunnel,
    websocket_tunnel,
};

struct client_exchange_timeouts final {
    std::optional<timeout_duration> connect_{};
    std::optional<timeout_duration> read_{};
    std::optional<timeout_duration> write_{};
    std::optional<timeout_duration> acquire_{};
    std::optional<timeout_duration> tunnel_idle_{};
    bool websocket_{false};
};

class client_exchange_deadline_tracker final {
public:
    using time_point = std::chrono::steady_clock::time_point;

    client_exchange_deadline_tracker() noexcept = default;
    client_exchange_deadline_tracker(operation_deadline total_deadline, client_exchange_timeouts timeouts) noexcept;

    [[nodiscard]] client_exchange_deadline_phase phase() const noexcept {
        return phase_;
    }
    [[nodiscard]] const client_exchange_timeouts& timeouts() const noexcept {
        return timeouts_;
    }
    [[nodiscard]] const operation_deadline& total_deadline() const noexcept {
        return total_deadline_;
    }
    [[nodiscard]] const operation_deadline& active_deadline() const noexcept;
    [[nodiscard]] operation_deadline single_write_deadline() const noexcept;
    [[nodiscard]] operation_deadline single_read_deadline(bool apply_inactivity = true) const noexcept;
    [[nodiscard]] std::optional<timeout_duration> active_inactivity_duration() const noexcept;

    void begin_acquire() noexcept;
    const operation_deadline& begin_connect() noexcept;
    void begin_exchange(bool arm_read_inactivity = false, time_point now = std::chrono::steady_clock::now()) noexcept;
    void on_final_head(bool accepted_tunnel, bool suppress_read_inactivity = false, time_point now = std::chrono::steady_clock::now()) noexcept;
    void on_receive_complete() noexcept;
    void on_read_progress(bool suppress_inactivity = false, time_point now = std::chrono::steady_clock::now()) noexcept;
    void on_send_progress(bool suppress_inactivity = false, time_point now = std::chrono::steady_clock::now()) noexcept;
    void suspend_read_inactivity() noexcept;
    void begin_write(time_point now = std::chrono::steady_clock::now()) noexcept;
    void on_write_progress(time_point now = std::chrono::steady_clock::now()) noexcept;
    void end_write() noexcept;

    [[nodiscard]] std::optional<time_point> read_deadline() const noexcept {
        return read_deadline_;
    }
    [[nodiscard]] std::optional<time_point> write_deadline() const noexcept {
        return write_deadline_;
    }
    [[nodiscard]] std::optional<time_point> earliest_deadline() const noexcept;
    [[nodiscard]] bool expired(time_point now = std::chrono::steady_clock::now()) const noexcept;

private:
    void arm_inactivity(time_point now) noexcept;

    operation_deadline total_deadline_{};
    // Admission and connection establishment never run concurrently.
    operation_deadline phase_deadline_{};
    client_exchange_timeouts timeouts_{};
    std::optional<time_point> read_deadline_{};
    std::optional<time_point> write_deadline_{};
    client_exchange_deadline_phase phase_{client_exchange_deadline_phase::acquiring};
    bool receive_complete_{false};
};

}  // namespace ruvia::detail
