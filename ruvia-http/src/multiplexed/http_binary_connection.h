#pragma once

#include <cstdint>

#include "ruvia/http_protocol.h"

namespace ruvia::detail {

// Each fact is monotonic, even on connection failure. A peer GOAWAY can
// precede the control stream needed to reply, and replying is not a local
// drain request. Only a server's initial notice leaves admission open.
class http_drain_state final {
public:
    void mark_local_draining() noexcept {
        local_ = true;
    }
    void mark_peer_draining() noexcept {
        peer_ = true;
    }
    void mark_final_submitted() noexcept {
        final_submitted_ = true;
    }

    [[nodiscard]] bool local_draining() const noexcept {
        return local_;
    }
    [[nodiscard]] bool peer_draining() const noexcept {
        return peer_;
    }
    [[nodiscard]] bool draining() const noexcept {
        return local_ || peer_;
    }
    [[nodiscard]] bool final_goaway_submitted() const noexcept {
        return final_submitted_;
    }
    [[nodiscard]] bool drain_final() const noexcept {
        return final_submitted_ || peer_;
    }
    [[nodiscard]] bool awaiting_round_trip() const noexcept {
        return local_ && !drain_final();
    }

private:
    bool local_{false};
    bool peer_{false};
    bool final_submitted_{false};
};

// Clockless Rapid Reset budget. Completed streams can repay existing debt,
// never build a reserve for a later burst of resets.
class http_stream_reset_budget final {
public:
    [[nodiscard]] bool charge_peer_reset() noexcept {
        if (debt_ == max_unprocessed_stream_resets) {
            return false;
        }
        ++debt_;
        return true;
    }

    void refund_completed_stream() noexcept {
        if (debt_ != 0) {
            --debt_;
        }
    }

private:
    std::uint32_t debt_{0};
};

}  // namespace ruvia::detail
