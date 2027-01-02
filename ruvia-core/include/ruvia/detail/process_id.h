#pragma once

#include <cstdint>

namespace ruvia::detail {

// Returns the first of count consecutive, nonzero process-local IDs.
// Count must be positive. IDs never recycle, even after their owner retires.
[[nodiscard]] std::uint64_t reserve_process_ids(std::uint64_t count) noexcept;

}  // namespace ruvia::detail
