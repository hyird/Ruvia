#pragma once

#include <stdexcept>
#include <utility>

#include "ruvia/lifetimebound.h"

// Single-operation lane lease primitive for serializing exclusive async lanes.
namespace ruvia {

// A failed claim leaves the lane untouched; the caller supplies its domain error.
class lane_lease final {
public:
    explicit lane_lease(bool& active RUVIA_LIFETIMEBOUND) noexcept :
        active_(active ? nullptr : &active) {
        if (active_ != nullptr) {
            *active_ = true;
        }
    }

    lane_lease(const lane_lease&) = delete;
    lane_lease& operator=(const lane_lease&) = delete;
    lane_lease(lane_lease&& other) noexcept :
        active_(std::exchange(other.active_, nullptr)) {}
    lane_lease& operator=(lane_lease&&) = delete;

    ~lane_lease() noexcept {
        if (active_ != nullptr) {
            *active_ = false;
        }
    }

    [[nodiscard]] explicit operator bool() const noexcept {
        return active_ != nullptr;
    }

private:
    bool* active_;
};

[[nodiscard]] inline lane_lease acquire_lane(bool& active RUVIA_LIFETIMEBOUND, const char* in_progress_message) {
    lane_lease lease(active);
    if (!lease) {
        throw std::logic_error(in_progress_message != nullptr ? in_progress_message : "operation lane is already active");
    }
    return lease;
}

}  // namespace ruvia
