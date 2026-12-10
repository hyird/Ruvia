#pragma once

#include <chrono>

#include "ruvia/move_only_function.h"
#include "ruvia/worker_timer.h"

namespace ruvia::detail {

// A host with peer dependencies may keep I/O deadlines alive between closing
// admission and finalization. Ordinary timers still stop at admission close.
void keep_io_timers_until_finalize(const worker_ref& worker) noexcept;
[[nodiscard]] bool schedule_io_timer(worker_timer_registration& timer, const worker_ref& worker, std::chrono::steady_clock::time_point deadline, move_only_function<void(worker_timer_status) noexcept> completion);

}  // namespace ruvia::detail
