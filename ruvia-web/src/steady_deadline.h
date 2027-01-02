#pragma once

#include <chrono>
#include <cstdint>
#include <limits>

#include "ruvia/timeout_duration.h"

namespace ruvia::detail {

// `now` plus a non-negative `delay`, saturating so an unbounded configured
// timeout never wraps into the past.
[[nodiscard]] inline std::int64_t steady_deadline_ms(std::int64_t now, std::chrono::milliseconds delay) noexcept {
    const auto maximum = (std::numeric_limits<std::int64_t>::max)();
    return now > maximum - delay.count() ? maximum : now + delay.count();
}

[[nodiscard]] inline std::int64_t steady_deadline_ms(std::int64_t now, std::chrono::steady_clock::duration delay) noexcept {
    return steady_deadline_ms(now, ceil_milliseconds(delay));
}

}  // namespace ruvia::detail
