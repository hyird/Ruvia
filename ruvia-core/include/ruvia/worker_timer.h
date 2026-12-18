#pragma once

#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>

#include "ruvia/lifetimebound.h"
#include "ruvia/move_only_function.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/wait_result.h"

namespace ruvia::detail {
class worker_dispatcher;
class worker_timer_queue;
struct wait_bounds_access;
}  // namespace ruvia::detail

namespace ruvia {

class worker_ref;

class worker_timer_cancellation final {
public:
    worker_timer_cancellation() noexcept = default;

    void cancel() const noexcept;
    [[nodiscard]] bool valid() const noexcept {
        return !dispatcher_.expired() && generation_ != 0;
    }

private:
    worker_timer_cancellation(std::weak_ptr<detail::worker_dispatcher> dispatcher, std::size_t slot, std::uint64_t generation) noexcept :
        dispatcher_(std::move(dispatcher)),
        slot_(slot),
        generation_(generation) {}

    std::weak_ptr<detail::worker_dispatcher> dispatcher_{};
    std::size_t slot_{0};
    std::uint64_t generation_{0};

    friend class worker_timer_registration;
};

enum class worker_timer_status : std::uint8_t {
    expired,
    // cancel_and_notify(), a worker_timer_cancellation, or worker shutdown
    // (stop_timers) ended the pending timer.
    cancelled,
};

// Address-stable timer token bound to the worker of its most recent schedule()
// until expiry, cancellation, or release. Rescheduling while pending throws
// std::logic_error; destruction quietly cancels.
class worker_timer_registration final {
public:
    worker_timer_registration() noexcept = default;
    ~worker_timer_registration();

    worker_timer_registration(const worker_timer_registration&) = delete;
    worker_timer_registration& operator=(const worker_timer_registration&) = delete;
    worker_timer_registration(worker_timer_registration&&) = delete;
    worker_timer_registration& operator=(worker_timer_registration&&) = delete;

    // Must run on `worker`. Returns false once the timer queue stopped; throws
    // logic_error if already active, invalid_argument on empty worker/completion.
    [[nodiscard]] bool schedule(const worker_ref& worker, std::chrono::steady_clock::time_point deadline, move_only_function<void(worker_timer_status) noexcept> completion) &;
    bool schedule(const worker_ref&, std::chrono::steady_clock::time_point, move_only_function<void(worker_timer_status) noexcept>) && = delete;

    // Quietly suppresses an unclaimed completion (not a barrier for remote runs).
    void cancel() noexcept;
    // Removes registration and delivers cancelled (posted on worker to avoid reentry).
    void cancel_and_notify() noexcept;
    // Active handle; throws std::logic_error once retired.
    [[nodiscard]] worker_timer_cancellation cancellation() const&;
    worker_timer_cancellation cancellation() const&& = delete;
    [[nodiscard]] bool registered() const noexcept;

private:
    void unregister(bool notify) noexcept;
    void bind(detail::worker_dispatcher& dispatcher, std::size_t slot, std::uint64_t generation) noexcept;
    void release() noexcept;
    [[nodiscard]] bool pending() const noexcept;

    std::weak_ptr<detail::worker_dispatcher> dispatcher_{};
    std::size_t slot_{0};
    std::uint64_t generation_{0};
    struct scheduling_guard;
    scheduling_guard* scheduling_{nullptr};

    friend class detail::worker_dispatcher;
    friend class detail::worker_timer_queue;
};

// Deadline/stop bounds for one worker-bound wait. Declare before the owner's
// stop_registration; call cancel_deadline() only on the bound worker.
// Cold wait_bounds may move; a started one must stay address-stable.
class wait_bounds final {
public:
    explicit wait_bounds(operation_options options) noexcept :
        timeout_(options.timeout_),
        token_(std::move(options.stop_token_)) {}
    wait_bounds(wait_bounds&& other) noexcept;
    wait_bounds(const wait_bounds&) = delete;
    wait_bounds& operator=(const wait_bounds&) = delete;
    wait_bounds& operator=(wait_bounds&&) = delete;

    // The first step of the owner's await_ready, on `worker`, which is borrowed
    // until destruction. Throws std::logic_error(affinity_message) off that
    // worker and std::logic_error when started twice. A relative timeout
    // starts now.
    void start(const worker_ref& worker, const char* affinity_message) &;
    void start(const worker_ref&, const char*) && = delete;
    void start(worker_ref&&, const char*) & = delete;
    void start(const worker_ref&&, const char*) & = delete;

    [[nodiscard]] const stop_token& token() const& noexcept RUVIA_LIFETIMEBOUND {
        return token_;
    }
    const stop_token& token() const&& = delete;
    [[nodiscard]] bool stop_requested() const noexcept {
        return token_.stop_requested();
    }
    [[nodiscard]] bool deadline_passed() const noexcept {
        return deadline_.expired();
    }
    // cancelled, then timed_out; empty while neither bound has ended the wait.
    [[nodiscard]] std::optional<wait_status> ended() const noexcept;

    // Arms the deadline timer: `end` runs on the worker with timed_out at the
    // deadline, or worker_stopping when the timer queue stops first. Without a
    // deadline nothing is armed. Returns false, storing nothing and never
    // running `end`, once the worker's timer queue has stopped; the owner then
    // ends the wait as worker_stopping. Allocation may throw; the owner rolls back.
    template <typename owner_type, void (owner_type::*end)(wait_status) noexcept>
    [[nodiscard]] bool arm_deadline(owner_type& owner) & {
        return arm_deadline(std::addressof(owner), [](void* target, wait_status status) noexcept {
            (static_cast<owner_type*>(target)->*end)(status);
        });
    }
    template <typename owner_type, void (owner_type::*end)(wait_status) noexcept>
    bool arm_deadline(owner_type&) && = delete;

    void cancel_deadline() noexcept {
        timer_.cancel();
    }

    // Cancels the armed timer from any thread; `end` then runs with worker_stopping.
    [[nodiscard]] worker_timer_cancellation deadline_cancellation() const& {
        return timer_.cancellation();
    }
    worker_timer_cancellation deadline_cancellation() const&& = delete;

private:
    using end_type = void (*)(void*, wait_status) noexcept;

    friend struct detail::wait_bounds_access;
    [[nodiscard]] bool arm_deadline(void* owner, end_type end, bool retain_io = false) &;

    std::optional<operation_timeout> timeout_;
    stop_token token_;
    operation_deadline deadline_;
    const worker_ref* worker_{nullptr};
    worker_timer_registration timer_;
};

namespace detail {

struct wait_bounds_access final {
    template <typename owner_type, void (owner_type::*end)(wait_status) noexcept>
    [[nodiscard]] static bool arm_io_deadline(wait_bounds& bounds, owner_type& owner) {
        return bounds.arm_deadline(std::addressof(owner), [](void* target, wait_status status) noexcept {
            (static_cast<owner_type*>(target)->*end)(status);
        }, true);
    }
};

}  // namespace detail

enum class sleep_status : std::uint8_t {
    elapsed,
    // The sleep was cut short because the caller's stop_token was cancelled.
    cancelled,
    // The sleep ended because its bound worker stopped its timer queue.
    worker_stopping,
};

class sleep_operation;

// Suspend on the borrowed `worker_value` (must outlive the operation) until
// elapsed, cancelled via stop_token, or worker_stopping. Non-positive durations
// and past deadlines elapse immediately (unless stopped); durations saturate.
[[nodiscard]] sleep_operation sleep_for(const worker_ref& worker_value RUVIA_LIFETIMEBOUND, timeout_duration duration, stop_token stop_token_value = {}) noexcept;
sleep_operation sleep_for(worker_ref&&, timeout_duration, stop_token = {}) = delete;
sleep_operation sleep_for(const worker_ref&&, timeout_duration, stop_token = {}) = delete;
[[nodiscard]] sleep_operation sleep_until(const worker_ref& worker_value RUVIA_LIFETIMEBOUND, std::chrono::steady_clock::time_point deadline, stop_token stop_token_value = {}) noexcept;
sleep_operation sleep_until(worker_ref&&, std::chrono::steady_clock::time_point, stop_token = {}) = delete;
sleep_operation sleep_until(const worker_ref&&, std::chrono::steady_clock::time_point, stop_token = {}) = delete;

// One sleep on the caller's worker: single-use, movable only before it is
// awaited, and started on the borrowed worker by co_await. An empty stop token
// makes it a plain timer wait; a stoppable one also cancels the timer when stop
// is requested.
class sleep_operation final {
public:
    ~sleep_operation();
    sleep_operation(const sleep_operation&) = delete;
    sleep_operation& operator=(const sleep_operation&) = delete;
    sleep_operation(sleep_operation&& other) noexcept;
    sleep_operation& operator=(sleep_operation&&) = delete;
    void operator&() const = delete;

    [[nodiscard]] bool await_ready();
    [[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation);
    [[nodiscard]] sleep_status await_resume() noexcept;

private:
    friend sleep_operation sleep_for(const worker_ref&, timeout_duration, stop_token) noexcept;
    friend sleep_operation sleep_until(const worker_ref&, std::chrono::steady_clock::time_point, stop_token) noexcept;

    sleep_operation(const worker_ref& worker_value, operation_timeout target, stop_token stop_token_value) noexcept :
        worker_(&worker_value),
        bounds_({.timeout_ = target, .stop_token_ = std::move(stop_token_value)}) {}

    void on_end(wait_status status) noexcept;

    const worker_ref* worker_;
    wait_bounds bounds_;
    std::coroutine_handle<> continuation_{};
    sleep_status result_{sleep_status::elapsed};
    bool suspended_{false};
    worker_timer_cancellation cancellation_;
    // Declared last so callback teardown completes before cancellation_ and
    // the timer registration begin destruction.
    stop_registration stop_registration_;
};

}  // namespace ruvia
