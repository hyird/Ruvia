#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <semaphore>
#include <stdexcept>
#include <thread>
#include <utility>

#include <asio/io_context.hpp>
#include <gtest/gtest.h>

#include "ruvia/asio_bridge.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/move_only_function.h"
#include "ruvia/task.h"
#include "ruvia/wait_result.h"

namespace ruvia::test {

struct handoff_worker final {
    explicit handoff_worker(std::size_t capacity = 8) :
        attachment_(io_, {.queue_capacity_ = capacity}) {}

    asio::io_context io_;
    event_loop_attachment attachment_;
    const event_loop_ref loop_{attachment_.loop()};
};

struct destroyed_probe final {
    explicit destroyed_probe(int& destroyed) noexcept :
        destroyed_(&destroyed) {}
    destroyed_probe(destroyed_probe&& other) noexcept :
        destroyed_(std::exchange(other.destroyed_, nullptr)) {}
    ~destroyed_probe() {
        if (destroyed_) {
            ++*destroyed_;
        }
    }

    int* destroyed_;
};

struct throwing_move final {
    throwing_move(int value, bool& fail) noexcept :
        value_(value),
        fail_(fail) {}
    throwing_move(throwing_move&& other) :
        fail_(other.fail_) {
        if (fail_) {
            throw std::runtime_error("requested move failure");
        }
        value_ = std::exchange(other.value_, 0);
    }

    int value_{};
    const bool& fail_;
};

// Try the close on another thread first. If the move holds a lock, let it
// finish after a bounded wait instead of deadlocking on same-thread reentry.
class bounded_reentrant_close final {
public:
    explicit bounded_reentrant_close(move_only_function<void()> close) :
        close_(std::move(close)),
        closer_([this] {
            requested_.acquire();
            close_();
            completed_.release();
        }) {}

    ~bounded_reentrant_close() {
        if (!requested_callback_) {
            requested_.release();
        }
    }

    void invoke() {
        if (std::exchange(requested_callback_, true)) {
            return;
        }
        requested_.release();
        if (completed_.try_acquire_for(std::chrono::milliseconds(300))) {
            close_();
            completed_during_callback_ = true;
        }
    }

    [[nodiscard]] bool join() {
        if (requested_callback_) {
            closer_.join();
        }
        return completed_during_callback_;
    }

private:
    move_only_function<void()> close_;
    std::binary_semaphore requested_{0};
    std::binary_semaphore completed_{0};
    bool requested_callback_{false};
    bool completed_during_callback_{false};
    std::jthread closer_;
};

template <typename operation, std::size_t count>
inline task<void> verify_cold_waits(std::array<operation, count> waits) {
    for (std::size_t i = 0; i < count; ++i) {
        EXPECT_EQ((co_await std::move(waits[i])).status(), wait_status::closed) << i;
    }
}

}  // namespace ruvia::test
