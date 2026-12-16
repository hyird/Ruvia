#pragma once

#include <condition_variable>
#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>

#include <asio/executor_work_guard.hpp>
#include <asio/io_context.hpp>

#include "ruvia/move_only_function.h"

namespace ruvia::detail {

class worker_dispatcher;

// The one stop/finalize sequence of a worker, shared by worker_runtime and by
// event loops attached to a caller-owned io_context.
//
// request_stop() closes dispatcher admission. Once the shutdown notification
// batch has completed, the owner thread runs the stop control: stop_admission_
// (or an immediate finalize() without one), then timer cancellation.
// finalize() makes the owner run finalize_ and then release the work guard
// that keeps the context running. The io_context is never stopped.
class worker_stop_chain final {
public:
    struct hooks_type final {
        move_only_function<void() noexcept> stop_admission_{};
        // The chain's last access to itself happens before this hook, which
        // may destroy the chain; the work guard is released after it returns.
        move_only_function<void() noexcept> finalize_{};
    };

    explicit worker_stop_chain(worker_dispatcher& dispatcher);

    worker_stop_chain(const worker_stop_chain&) = delete;
    worker_stop_chain& operator=(const worker_stop_chain&) = delete;
    worker_stop_chain(worker_stop_chain&&) = delete;
    worker_stop_chain& operator=(worker_stop_chain&&) = delete;

    // Once, before the chain is published or stopped; nothing else touches
    // the hooks yet, so they move in without the chain mutex.
    void configure(hooks_type hooks) noexcept;
    void request_stop(std::weak_ptr<const void> owner) noexcept;
    // The first call wins; it also requests stop.
    void finalize(std::weak_ptr<const void> owner) noexcept;
    // Cold-path owner control. Returns false once the work guard is released;
    // an accepted control is queued while the guard still keeps the context
    // running, but moves into the queue without the chain mutex.
    [[nodiscard]] bool post_control(move_only_function<void()>&& control) noexcept;
    // The context is shutting down and will run no further handler: cancels
    // timers and releases the work guard without finalize_.
    void abandon() noexcept;

private:
    using work_guard_type = asio::executor_work_guard<asio::io_context::executor_type>;

    // Queues a control whose post was counted in control_posts_ under the
    // chain mutex; the post itself runs unlocked.
    void post_counted_control(move_only_function<void()>&& control) noexcept;
    void post_stop_control() noexcept;
    // Refuses further controls, waits out accepted ones still being queued,
    // and hands the work guard to the caller to release unlocked.
    void release_work_locked(std::unique_lock<std::mutex>& lock, std::optional<work_guard_type>& work) noexcept;
    void apply_stop() noexcept;

    worker_dispatcher& dispatcher_;
    std::mutex mutex_;
    work_guard_type work_;
    hooks_type hooks_;
    bool stop_requested_{};
    // At most one stop control is pending at a time, so finalize_ may destroy
    // the chain: finalize() defers another only after the first one has run.
    bool stop_control_ran_{};
    bool finalization_requested_{};
    bool work_released_{};
    // Accepted post_control() calls still queuing their control unlocked.
    std::size_t control_posts_{};
    std::condition_variable control_posts_drained_;
    // Owner thread only.
    bool stop_applied_{};
};

}  // namespace ruvia::detail
