#pragma once

#include <cstdint>

#include "ruvia/timeout_duration.h"

namespace ruvia::detail {

[[nodiscard]] timeout_duration::duration_type transaction_retry_jitter(timeout_duration::duration_type base, timeout_duration::duration_type maximum, std::uint32_t attempt, const void* owner) noexcept;

}  // namespace ruvia::detail
