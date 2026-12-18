#pragma once

#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdlib>
#include <exception>
#include <memory>
#include <thread>
#include <type_traits>
#include <utility>

#include <asio/io_context.hpp>
#include <asio/post.hpp>
#include <gtest/gtest.h>

#include "ruvia/asio_bridge.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"
#include "worker_task_fixture.h"

namespace ruvia::test {

struct handoff_worker final {
    explicit handoff_worker(std::size_t capacity = 8, blocking_pool* pool = nullptr) :
        attachment_(io_, {.queue_capacity_ = capacity, .blocking_pool_ = pool}) {}

    explicit handoff_worker(event_loop_attachment_options options) :
        attachment_(io_, std::move(options)) {}

    void poll_as_runner() {
        const event_loop_runner_guard runner(attachment_);
        io_.poll();
    }

    void stop_and_run() {
        attachment_.request_stop();
        attachment_.run();
    }

    asio::io_context io_;
    event_loop_attachment attachment_;
    const event_loop_ref loop_{attachment_.loop()};
    const worker_ref worker_{loop_.worker()};
};

// Runs a task factory on a fresh io_context + event_loop_attachment via run_worker_tasks().
template <typename fn_type>
inline void run_on_io_loop(fn_type&& fn, std::size_t capacity = 8, blocking_pool* pool = nullptr) {
    decltype(auto) io = new_test_io_context();
    event_loop_attachment attachment(io, {.queue_capacity_ = capacity, .blocking_pool_ = pool});
    const auto loop = attachment.loop();
    if constexpr (std::invocable<fn_type, event_loop_attachment&, const worker_ref&>) {
        run_worker_tasks(attachment, std::forward<fn_type>(fn)(attachment, loop.worker()));
    } else if constexpr (std::invocable<fn_type, asio::io_context&, event_loop_attachment&, const worker_ref&>) {
        run_worker_tasks(attachment, std::forward<fn_type>(fn)(io, attachment, loop.worker()));
    } else if constexpr (std::invocable<fn_type, asio::io_context&, const worker_ref&>) {
        run_worker_tasks(attachment, std::forward<fn_type>(fn)(io, loop.worker()));
    } else {
        run_worker_tasks(attachment, std::forward<fn_type>(fn)(loop.worker()));
    }
}

// Posts a synchronous callback onto a fresh io_context and drives attachment.run().
// Callbacks taking only (const worker_ref&) auto-stop the attachment upon return.
template <typename fn_type>
inline void post_on_io_loop(fn_type&& fn, std::size_t capacity = 8) {
    handoff_worker owner(capacity);
    asio::post(owner.io_, [&owner, callback = std::forward<fn_type>(fn)]() mutable {
        using cb_type = std::decay_t<fn_type>;
        if constexpr (std::invocable<cb_type&, asio::io_context&, event_loop_attachment&, const worker_ref&>) {
            callback(owner.io_, owner.attachment_, owner.worker_);
        } else if constexpr (std::invocable<cb_type&, event_loop_attachment&, const worker_ref&>) {
            callback(owner.attachment_, owner.worker_);
        } else {
            callback(owner.worker_);
            owner.attachment_.request_stop();
        }
    });
    owner.attachment_.run();
}

struct destroyed_probe final {
    explicit destroyed_probe(int& destroyed) noexcept :
        destroyed_(&destroyed) {}
    destroyed_probe(destroyed_probe&& other) noexcept :
        destroyed_(std::exchange(other.destroyed_, nullptr)) {}
    ~destroyed_probe() {
        if (destroyed_ != nullptr) {
            ++*destroyed_;
        }
    }

    int* destroyed_;
};

struct payload_tracker final {
    [[nodiscard]] std::size_t live() const noexcept {
        return allocations_ - deallocations_;
    }

    std::size_t allocations_{};
    std::size_t deallocations_{};
};

struct leave_probe final {
    int& count_;
    void notify() const noexcept {
        ++count_;
    }
    void mutate() noexcept {
        ++count_;
    }
};

template <typename t_type>
// Not final: Asio executors keep an allocator as an empty base.
struct counting_allocator {
    using value_type = t_type;

    explicit counting_allocator(payload_tracker& tracker) noexcept :
        tracker_(&tracker) {}
    template <typename other_type>
    counting_allocator(const counting_allocator<other_type>& other) noexcept :
        tracker_(other.tracker_) {}

    [[nodiscard]] t_type* allocate(std::size_t count) {
        ++tracker_->allocations_;
        return std::allocator<t_type>{}.allocate(count);
    }
    void deallocate(t_type* pointer, std::size_t count) noexcept {
        ++tracker_->deallocations_;
        std::allocator<t_type>{}.deallocate(pointer, count);
    }
    template <typename other_type>
    friend bool operator==(const counting_allocator& left, const counting_allocator<other_type>& right) noexcept {
        return left.tracker_ == right.tracker_;
    }

    payload_tracker* tracker_;
};

inline void arm_death_watchdog(std::chrono::seconds timeout = std::chrono::seconds(5)) {
    std::thread([timeout] {
        std::this_thread::sleep_for(timeout);
        std::_Exit(2);
    }).detach();
}

inline void exit_success_on_terminate() noexcept {
    std::set_terminate([] {
        std::_Exit(EXIT_SUCCESS);
    });
}

}  // namespace ruvia::test
