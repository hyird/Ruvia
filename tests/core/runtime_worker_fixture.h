#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <stdexcept>
#include <string_view>

#include <gtest/gtest.h>

#include "ruvia/event_loop_ref.h"
#include "ruvia/task.h"
#include "ruvia/worker_pool.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"

namespace ruvia::test::runtime_worker {

struct payload_tracker final {
    [[nodiscard]] std::size_t live() const noexcept {
        return allocations_ - deallocations_;
    }

    std::size_t allocations_{};
    std::size_t deallocations_{};
};

// The caller retains the loop and observes the result only after the owner joins.
[[nodiscard]] inline event_loop_stop_registration watch_stop_owner(const event_loop_ref& loop, bool& on_owner) {
    return loop.on_stop([&loop, &on_owner]() -> task<void> {
        on_owner = loop.worker().is_current();
        co_return;
    });
}

inline task<void> finish_shutdown_cleanup(worker_ref worker_value, std::atomic_bool& finished) {
    static_cast<void>(co_await sleep_for(worker_value, std::chrono::milliseconds(1)));
    finished.store(true, std::memory_order_release);
    co_return;
}

inline void expect_pool_failure(worker_pool& loops, std::string_view message) {
    try {
        loops.join();
        ADD_FAILURE() << "join did not report: " << message;
    } catch (const std::runtime_error& error) {
        EXPECT_EQ(std::string_view(error.what()), message);
    }
}

inline task<void> failed_abandoned_attachment_root() {
    throw std::runtime_error("abandoned attachment root failed");
    co_return;
}

}  // namespace ruvia::test::runtime_worker
