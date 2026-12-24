#include "realtime/websocket_liveness_clock.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <variant>

#include "ruvia/timeout_duration.h"

namespace ruvia::detail {
namespace {

[[nodiscard]] std::int64_t saturating_deadline_ms(std::int64_t now_ms, std::chrono::milliseconds delay) noexcept {
    const auto maximum = (std::numeric_limits<std::int64_t>::max)();
    return now_ms > maximum - delay.count() ? maximum : now_ms + delay.count();
}

[[nodiscard]] std::int64_t saturating_deadline_ms(std::int64_t now_ms, std::chrono::steady_clock::duration delay) noexcept {
    return saturating_deadline_ms(now_ms, ceil_milliseconds(delay));
}

// Half of the shortest configured timeout, at most one second: a session
// without a scanner ticks this often, and not at all without a timeout.
[[nodiscard]] std::optional<std::chrono::milliseconds> compute_tick_interval(const websocket_lifecycle_options& lifecycle) noexcept {
    bool any = false;
    auto interval = std::chrono::milliseconds(1000);
    const auto tighten = [&](const std::optional<timeout_duration>& timeout) {
        if (timeout) {
            any = true;
            const auto half = std::chrono::ceil<std::chrono::milliseconds>(timeout->value() / 2);
            interval = (std::min)(interval, (std::max)(std::chrono::milliseconds(1), half));
        }
    };
    tighten(lifecycle.heartbeat_.ping_interval_);
    tighten(lifecycle.heartbeat_.pong_timeout_);
    tighten(lifecycle.close_handshake_timeout_);
    tighten(lifecycle.idle_timeout_);
    tighten(lifecycle.message_completion_timeout_);
    return any ? std::optional(interval) : std::nullopt;
}

}  // namespace

void validate_websocket_lifecycle_options(const websocket_lifecycle_options& options) {
    const auto positive = [](const std::optional<timeout_duration>& timeout) {
        return !timeout.has_value() || timeout->value().count() > 0;
    };
    if (!positive(options.close_handshake_timeout_)) {
        throw std::invalid_argument("websocket close-handshake timeout must be greater than zero");
    }
    if (!positive(options.idle_timeout_)) {
        throw std::invalid_argument("websocket idle timeout must be greater than zero");
    }
    if (!positive(options.message_completion_timeout_)) {
        throw std::invalid_argument("websocket message completion timeout must be greater than zero");
    }
    const auto& heartbeat = options.heartbeat_;
    if (!heartbeat.ping_interval_.has_value()) {
        if (heartbeat.pong_timeout_.has_value()) {
            throw std::invalid_argument("websocket pong timeout requires a ping interval");
        }
        return;
    }
    if (heartbeat.ping_interval_->value().count() <= 0 || (heartbeat.pong_timeout_.has_value() && heartbeat.pong_timeout_->value().count() <= 0)) {
        throw std::invalid_argument("websocket heartbeat intervals must be greater than zero");
    }
}

websocket_lifecycle_options normalize_websocket_lifecycle_options(websocket_lifecycle_options options) {
    validate_websocket_lifecycle_options(options);
    auto& heartbeat = options.heartbeat_;
    if (heartbeat.ping_interval_.has_value() && !heartbeat.pong_timeout_.has_value()) {
        heartbeat.pong_timeout_ = heartbeat.ping_interval_;
    }
    return options;
}

websocket_liveness_clock::websocket_liveness_clock(websocket_lifecycle_options options, std::int64_t started_at_ms) :
    options_(normalize_websocket_lifecycle_options(options)),
    tick_interval_(compute_tick_interval(options_)),
    last_transfer_ms_(started_at_ms) {}

void websocket_liveness_clock::resume_pong_window_on_read_start(websocket_pong_observation observation, std::int64_t now_ms, std::int64_t stamp_ms) noexcept {
    const auto* pong = std::get_if<awaiting_pong_state>(&state_);
    const auto& timeout = options_.heartbeat_.pong_timeout_;
    if (pong != nullptr && observation == websocket_pong_observation::observable && timeout.has_value() && now_ms - pong->sent_at_ms_ >= ceil_milliseconds(timeout->value()).count()) {
        state_ = awaiting_pong_state{stamp_ms, pong->challenge_};
    }
}

// The Pong wait is measured only while the reader can poll it. Restarting the
// window when that becomes true (or at every tick while it is false) keeps a
// Pong that was already buffered during a write from being timed out before
// the reader's next poll gets to it.
void websocket_liveness_clock::restart_pong_window(std::int64_t stamp_ms) noexcept {
    if (const auto* pong = std::get_if<awaiting_pong_state>(&state_)) {
        state_ = awaiting_pong_state{stamp_ms, pong->challenge_};
    }
}

void websocket_liveness_clock::track_message_completion(bool message_pending, std::int64_t stamp_ms) noexcept {
    const auto& timeout = options_.message_completion_timeout_;
    if (!timeout.has_value()) {
        return;
    }
    if (!message_pending) {
        message_deadline_ms_.reset();
    } else if (!message_deadline_ms_.has_value()) {
        message_deadline_ms_ = saturating_deadline_ms(stamp_ms, timeout->value());
    }
}

void websocket_liveness_clock::resume_message_clock(std::int64_t stamp_ms) noexcept {
    if (message_remaining_ms_.has_value()) {
        message_deadline_ms_ = saturating_deadline_ms(stamp_ms, std::chrono::milliseconds(*message_remaining_ms_));
        message_remaining_ms_.reset();
    }
}

void websocket_liveness_clock::pause_message_clock(std::int64_t now_ms) noexcept {
    if (message_deadline_ms_.has_value()) {
        message_remaining_ms_ = (std::max)(std::int64_t{0}, *message_deadline_ms_ - now_ms);
        message_deadline_ms_.reset();
    }
}

// A Pong buffered during a write or between application reads cannot be
// observed yet. Count only the time the reader can poll for it (RFC 6455
// section 5.5.3 asks the peer to answer promptly). A stalled write still has
// its own budget.
websocket_liveness_decision websocket_liveness_clock::evaluate_tick(websocket_liveness_mode mode, websocket_pong_observation observation, std::int64_t last_active_ms, std::int64_t now_ms, std::int64_t stamp_ms) noexcept {
    if (mode == websocket_liveness_mode::open) {
        if (message_deadline_ms_.has_value() && now_ms >= *message_deadline_ms_) {
            return websocket_liveness_decision::abort_transport;
        }
        const auto& idle = options_.idle_timeout_;
        const bool idle_lapsed = idle.has_value() && observation != websocket_pong_observation::write_in_progress && now_ms - last_transfer_ms_ >= ceil_milliseconds(idle->value()).count();
        if (idle_lapsed) {
            // When heartbeat ping_interval_ <= idle_timeout_ and no probe is
            // yet in flight, prioritize sending the heartbeat Ping over
            // aborting on an idle/ping tie (or timer jitter at the boundary) so
            // a responsive peer can answer and stay connected.
            const auto& ping = options_.heartbeat_.ping_interval_;
            const auto idle_ms = ceil_milliseconds(idle->value()).count();
            const auto ping_ms = ping.has_value() ? ceil_milliseconds(ping->value()).count() : 0;
            const auto pong_ms = ping.has_value() ? ceil_milliseconds(options_.heartbeat_.pong_timeout_->value()).count() : 0;
            const auto idle_for = now_ms - last_active_ms;
            const bool defer_for_ping = ping.has_value() && ping_ms <= idle_ms && std::holds_alternative<idle_state>(state_) && idle_for >= ping_ms && idle_for - ping_ms < pong_ms;
            if (!defer_for_ping) {
                return websocket_liveness_decision::abort_transport;
            }
        }
    }
    if (observation != websocket_pong_observation::observable) {
        restart_pong_window(stamp_ms);
    }
    if (mode != websocket_liveness_mode::open) {
        const auto* close = std::get_if<awaiting_peer_close_state>(&state_);
        return (mode == websocket_liveness_mode::awaiting_peer_close || mode == websocket_liveness_mode::awaiting_peer_eof) && close != nullptr && options_.close_handshake_timeout_.has_value() && now_ms - close->started_at_ms_ >= ceil_milliseconds(options_.close_handshake_timeout_->value()).count() ? websocket_liveness_decision::abort_transport : websocket_liveness_decision::idle;
    }

    if (!options_.heartbeat_.ping_interval_.has_value()) {
        return websocket_liveness_decision::idle;
    }

    const auto ping_interval = ceil_milliseconds(options_.heartbeat_.ping_interval_->value()).count();
    const auto pong_timeout = ceil_milliseconds(options_.heartbeat_.pong_timeout_->value()).count();
    const auto* pong = std::get_if<awaiting_pong_state>(&state_);
    if (pong != nullptr && observation == websocket_pong_observation::observable) {
        return now_ms - pong->sent_at_ms_ >= pong_timeout ? websocket_liveness_decision::abort_transport : websocket_liveness_decision::idle;
    }
    // A write that holds the lane (including a heartbeat Ping) blocks the next
    // Ping, so a peer that neither reads nor sends would never be probed. Give
    // such a stall the same budget as an unanswered Ping. The two budgets are
    // compared in stages: their sum can overflow for long configured values.
    const auto idle_for = now_ms - last_active_ms;
    if (observation == websocket_pong_observation::write_in_progress) {
        return idle_for >= ping_interval && idle_for - ping_interval >= pong_timeout ? websocket_liveness_decision::abort_transport : websocket_liveness_decision::idle;
    }
    return idle_for >= ping_interval && std::holds_alternative<idle_state>(state_) ? websocket_liveness_decision::send_ping : websocket_liveness_decision::idle;
}

void websocket_liveness_clock::begin_ping_send() noexcept {
    state_ = sending_ping_state{++heartbeat_sequence_};
}

std::optional<std::uint64_t> websocket_liveness_clock::pending_ping_challenge() const noexcept {
    if (const auto* sending = std::get_if<sending_ping_state>(&state_)) {
        return sending->challenge_;
    }
    return std::nullopt;
}

void websocket_liveness_clock::complete_ping_send(websocket_liveness_mode mode, std::uint64_t challenge, std::int64_t sent_at_ms) noexcept {
    if (mode == websocket_liveness_mode::open && std::holds_alternative<sending_ping_state>(state_)) {
        state_ = awaiting_pong_state{sent_at_ms, challenge};
    }
}

bool websocket_liveness_clock::on_pong_received(std::string_view payload) noexcept {
    std::uint64_t challenge = 0;
    if (const auto* sending = std::get_if<sending_ping_state>(&state_)) {
        challenge = sending->challenge_;
    } else if (const auto* awaiting = std::get_if<awaiting_pong_state>(&state_)) {
        challenge = awaiting->challenge_;
    } else {
        return false;
    }
    const auto expected = format_heartbeat_payload(challenge);
    if (payload != std::string_view(expected.data(), expected.size())) {
        return false;
    }
    state_ = idle_state{};
    return true;
}

void websocket_liveness_clock::enter_awaiting_peer_close(std::int64_t stamp_ms) noexcept {
    state_ = awaiting_peer_close_state{stamp_ms};
}

void websocket_liveness_clock::reset() noexcept {
    state_ = idle_state{};
}

std::array<char, 8> websocket_liveness_clock::format_heartbeat_payload(std::uint64_t challenge) noexcept {
    std::array<char, 8> payload_value{};
    for (std::size_t i = 0; i < payload_value.size(); ++i) {
        payload_value[i] = static_cast<char>(challenge >> ((payload_value.size() - 1 - i) * 8));
    }
    return payload_value;
}

}  // namespace ruvia::detail
