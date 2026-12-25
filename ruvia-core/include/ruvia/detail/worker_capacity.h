#pragma once

#include <algorithm>
#include <cstddef>
#include <limits>
#include <stdexcept>

#include "ruvia/blocking_pool_options.h"

namespace ruvia::detail {

// At most one spliced batch executes while the admission queue fills to capacity.
class worker_queue_capacity final {
public:
    static constexpr std::size_t max_batch = 128;

    explicit constexpr worker_queue_capacity(std::size_t value) :
        value_(value) {
        if (value == 0 || value > (std::numeric_limits<std::size_t>::max)() / 2) {
            throw std::invalid_argument("worker queue capacity is out of range");
        }
    }

    [[nodiscard]] constexpr std::size_t value() const noexcept {
        return value_;
    }

    [[nodiscard]] constexpr std::size_t storage_size() const noexcept {
        return value_ + (std::min)(value_, max_batch);
    }

private:
    std::size_t value_;
};

[[nodiscard]] blocking_pool_options resolve_blocking_pool_options(blocking_pool_options options);

}  // namespace ruvia::detail
