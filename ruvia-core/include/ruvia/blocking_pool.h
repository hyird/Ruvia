#pragma once

// Offloading blocking work off a worker thread.
//
// A Ruvia worker is one thread driving one io_context, and every connection it
// accepted is dispatched on that thread. A handler that blocks -- hashing a
// password, calling a synchronous third-party SDK, rendering a template,
// touching a slow file -- freezes every other connection on that worker for as
// long as it blocks. Nothing about the coroutine machinery can hide that: the
// thread is simply not running the event loop any more.
//
// A blocking_pool is the escape hatch: a fixed set of ordinary threads with a
// bounded queue. run_blocking() hands the callable to that pool, suspends the
// calling coroutine, and resumes it on its own worker once the result comes
// back -- so the worker keeps serving other connections meanwhile.
//
// The callable runs on a foreign thread and outlives nothing: it must own
// everything it touches (capture by value or move), and it must not touch the
// context or any other worker-owned state. Nothing in C++
// enforces that -- the pool cannot see through a lambda's captures -- and a
// worker that stops while a task is still running does not wait for it, so a
// captured reference into a request is a use-after-free waiting to happen.
//
// A pool task must not wait on the same pool. The threads are a fixed set, so
// tasks that block until other tasks finish can occupy every one of them at
// once and deadlock -- the queue would drain only once a running task returns,
// and none can. Submitting without waiting is fine; waiting is not.

#include <concepts>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

#include "ruvia/blocking_pool_options.h"
#include "ruvia/delivery_result.h"
#include "ruvia/failure_report.h"
#include "ruvia/function_ref.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/move_only_function.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/suspend_race.h"
#include "ruvia/task.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"

namespace ruvia {

template <typename t_type>
concept blocking_result_value = std::is_void_v<t_type> || (std::is_object_v<t_type> && !std::is_const_v<t_type> && !std::is_volatile_v<t_type> && std::move_constructible<t_type>);

template <blocking_result_value t_type>
class blocking_result;

namespace detail {
struct blocking_pool_access;

template <typename t_type>
struct blocking_payload;

template <blocking_result_value t_type>
[[nodiscard]] blocking_result<t_type> completed_blocking_result(blocking_payload<t_type>&& payload_value);
}  // namespace detail

struct blocking_pool_stats final {
    // Tasks waiting for a free thread, and tasks a thread is running right now.
    std::size_t queued_{0};
    std::size_t running_{0};
    // Tasks that ran to completion, whether or not the callable threw.
    std::uint64_t completed_{0};
    // Tasks refused because no thread and no queue slot were free. This is the
    // sizing signal: a growing count means thread_count or queue_capacity is too
    // small for the offered load.
    std::uint64_t rejected_{0};
    // Tasks that never ran because the pool was stopping -- dropped from the
    // queue by request_stop(), or posted after it. Shutdown accounting, kept apart
    // from `rejected` so it cannot be mistaken for overload.
    std::uint64_t discarded_{0};
};

// Fixed threads, bounded queue. Construction starts the threads. Destruction
// and join() stop accepting work, discard queued tasks, and wait for every
// thread to finish. Self-locking join() throws std::logic_error when called on
// a pool thread, during a reserved post, or on a worker currently bound to
// this pool; destroying the pool from those contexts terminates.
// A cold offload observes the original pool state without retaining its queue.
class blocking_pool final {
public:
    explicit blocking_pool(blocking_pool_options options = {});
    ~blocking_pool();

    blocking_pool(const blocking_pool&) = delete;
    blocking_pool& operator=(const blocking_pool&) = delete;
    blocking_pool(blocking_pool&&) = delete;
    blocking_pool& operator=(blocking_pool&&) = delete;

    [[nodiscard]] std::size_t thread_count() const noexcept;
    [[nodiscard]] std::size_t queue_capacity() const noexcept;
    [[nodiscard]] blocking_pool_stats stats() const noexcept;

    // Safe from any thread. Admission is reserved before the callable moves
    // into the queue; a rejection (queue_full, or stopping, including a
    // stop that lands during that move) returns the callable untouched in the
    // result, so the caller decides where it is destroyed. Callable moves and
    // destruction may query stats(), post(), or request_stop(). Admission
    // includes posts whose callable move has not finished.
    [[nodiscard]] post_result<> post(move_only_function<void()> work);

    // Stops accepting, discards tasks that have not started, and wakes the
    // threads. Tasks already running are not interrupted -- a blocking call
    // cannot be -- but nothing waits for their queued successors. Idempotent
    // and safe from any thread.
    void request_stop() noexcept;
    // Stops the pool and waits for its threads to leave their loops. Throws
    // std::logic_error before changing the pool's state if called on a pool
    // thread, during a reserved post, or on a worker currently bound to this
    // pool.
    void join();

private:
    friend struct detail::blocking_pool_access;

    struct impl_type;
    std::shared_ptr<impl_type> impl_;
};

enum class blocking_status : std::uint8_t {
    // Execution and result delivery both succeeded.
    completed,
    // Execution or result delivery raised an exception.
    failed,
    // The pool's queue was full. The callable never ran.
    queue_full,
    // The pool was stopped before a thread picked the task up. Never ran.
    pool_stopped,
    // The worker stopped while the task was outstanding, so there is nobody
    // left to deliver a result to. The callable may or may not have run; its
    // result, if any, was discarded on the pool thread.
    worker_stopping,
    // The caller's stop token fired first. The callable may still be running;
    // its eventual result is discarded just like a timed-out result.
    cancelled,
    // The caller stopped waiting first. The callable keeps running -- a
    // blocking call cannot be interrupted -- and its result is discarded when
    // it finishes. This releases the caller's request, not the pool thread.
    timed_out,
    // The worker's event loop was given no blocking pool. The callable never ran.
    unavailable,
    // The result was moved from and no longer holds an outcome.
    moved_from,
};

[[nodiscard]] std::string_view describe_blocking_status(blocking_status status) noexcept;

// Thrown when a blocking operation produced no result of its own: the pool
// refused it or the worker went away. A callable's own exception is rethrown
// unchanged instead -- it is the operation's result.
class blocking_operation_rejected final : public std::runtime_error {
public:
    [[nodiscard]] blocking_status status() const noexcept {
        return status_;
    }

private:
    template <blocking_result_value>
    friend class blocking_result;

    explicit blocking_operation_rejected(blocking_status status);

    blocking_status status_;
};

namespace detail {

template <typename t_type>
struct blocking_payload final {
    using value_storage_type = std::conditional_t<std::is_void_v<t_type>, std::monostate, t_type>;
    // Index 0: completed value (or std::monostate for void);
    // index 1: failed non-null exception_ptr;
    // index 2: rejection blocking_status (never completed or failed).
    using outcome_type = std::variant<value_storage_type, std::exception_ptr, blocking_status>;

    blocking_payload() noexcept = default;

    template <std::size_t index, typename... args_type>
    explicit blocking_payload(std::in_place_index_t<index>, args_type&&... args) noexcept(std::is_nothrow_constructible_v<outcome_type, std::in_place_index_t<index>, args_type&&...>) :
        outcome_(std::in_place_index<index>, std::forward<args_type>(args)...) {}

    outcome_type outcome_{std::in_place_index<2>, blocking_status::pool_stopped};
};

enum class blocking_wait_mode : std::uint8_t {
    detach,
    join,
    retained_io,
};

enum class blocking_offload_phase : std::uint8_t {
    pending,
    running,
    ready,
    consumed,
    cancelled,
    timed_out,
    worker_stopping,
    abandoned,
};

template <typename t_type>
class blocking_offload_wait;

// Dedicated single-waiter offload exchange without one_shot virtual close hooks
// or double-wait arming. Once a joined offload enters `running`, timeout,
// cancellation, and worker stop leave the waiter attached in mandatory-drain
// mode until the pool thread destroys its captures and publishes the outcome.
template <typename t_type>
struct blocking_offload_state final {
    using waiter_type = blocking_offload_wait<t_type>;

    blocking_offload_state(worker_ref worker_value, operation_deadline deadline, stop_token stop_token_value, blocking_wait_mode mode) :
        worker_(std::move(worker_value)),
        deadline_(deadline),
        stop_token_(std::move(stop_token_value)),
        mode_(mode) {}

    blocking_offload_state(const blocking_offload_state&) = delete;
    blocking_offload_state& operator=(const blocking_offload_state&) = delete;

    [[nodiscard]] const worker_ref& worker() const noexcept {
        return worker_;
    }

    [[nodiscard]] operation_options wait_options() const noexcept {
        return {.timeout_ = deadline_.timeout(), .stop_token_ = stop_token_};
    }

    void worker_stopping() noexcept {
        waiter_type* wake = nullptr;
        {
            const std::lock_guard lock(mutex_);
            if (phase_ != blocking_offload_phase::pending &&
                !(phase_ == blocking_offload_phase::running && mode_ != blocking_wait_mode::join)) {
                return;
            }
            wake = finish_without_payload_locked(blocking_offload_phase::worker_stopping, blocking_status::worker_stopping);
        }
        if (wake != nullptr) {
            wake->wake();
        }
    }

    [[nodiscard]] bool try_start() noexcept {
        waiter_type* wake = nullptr;
        {
            const std::lock_guard lock(mutex_);
            if (phase_ != blocking_offload_phase::pending) {
                return false;
            }
            if (!worker_accepts_locked()) {
                wake = finish_without_payload_locked(blocking_offload_phase::worker_stopping, blocking_status::worker_stopping);
            } else if (stop_token_.stop_requested()) {
                wake = finish_without_payload_locked(blocking_offload_phase::cancelled, blocking_status::cancelled);
            } else if (deadline_.expired()) {
                wake = finish_without_payload_locked(blocking_offload_phase::timed_out, blocking_status::timed_out);
            } else {
                phase_ = blocking_offload_phase::running;
                return true;
            }
        }
        if (wake != nullptr) {
            wake->wake();
        }
        return false;
    }

    void publish_payload(blocking_payload<t_type>&& payload_value) noexcept {
        waiter_type* wake = nullptr;
        {
            const std::lock_guard lock(mutex_);
            if (!can_publish_locked(wake)) {
                if (wake == nullptr) {
                    return;
                }
            }
        }
        if (wake != nullptr) {
            wake->wake();
            return;
        }
        try {
            payload_.emplace(std::move(payload_value));
        } catch (...) {
            payload_.emplace(std::in_place_index<1>, std::current_exception());
        }
        bool discard = false;
        {
            const std::lock_guard lock(mutex_);
            if (!can_publish_locked(wake)) {
                discard = true;
            } else if (waiter_ != nullptr) {
                phase_ = blocking_offload_phase::consumed;
                auto* const waiter = std::exchange(waiter_, nullptr);
                wake = waiter->complete_result(blocking_status::completed) ? waiter : nullptr;
            } else {
                phase_ = blocking_offload_phase::ready;
            }
        }
        if (wake != nullptr) {
            wake->wake();
        }
        if (discard) {
            payload_.reset();
        }
    }

    [[nodiscard]] bool worker_accepts_locked() const noexcept {
        return mode_ == blocking_wait_mode::retained_io || worker_.accepting();
    }

    [[nodiscard]] bool mandatory_drain_locked() const noexcept {
        return mode_ == blocking_wait_mode::join && phase_ == blocking_offload_phase::running;
    }

    [[nodiscard]] waiter_type* finish_without_payload_locked(blocking_offload_phase next_phase, blocking_status outcome) noexcept {
        phase_ = next_phase;
        if (auto* const waiter = std::exchange(waiter_, nullptr)) {
            return waiter->complete_result(outcome) ? waiter : nullptr;
        }
        return nullptr;
    }

    [[nodiscard]] bool can_publish_locked(waiter_type*& wake) noexcept {
        if (phase_ != blocking_offload_phase::running && phase_ != blocking_offload_phase::pending) {
            return false;
        }
        if (mode_ == blocking_wait_mode::join && phase_ == blocking_offload_phase::running) {
            return true;
        }
        if (!worker_accepts_locked()) {
            wake = finish_without_payload_locked(blocking_offload_phase::worker_stopping, blocking_status::worker_stopping);
            return false;
        }
        if (stop_token_.stop_requested()) {
            wake = finish_without_payload_locked(blocking_offload_phase::cancelled, blocking_status::cancelled);
            return false;
        }
        if (deadline_.expired()) {
            wake = finish_without_payload_locked(blocking_offload_phase::timed_out, blocking_status::timed_out);
            return false;
        }
        return true;
    }

    // First member: unlinks from the worker registry after every other member is gone.
    worker_shutdown_registration shutdown_registration_;
    worker_ref worker_;
    const operation_deadline deadline_;
    const stop_token stop_token_;
    const blocking_wait_mode mode_;
    std::mutex mutex_;
    blocking_offload_phase phase_{blocking_offload_phase::pending};
    waiter_type* waiter_{nullptr};
    std::optional<blocking_payload<t_type>> payload_;
};

template <typename fn_type>
class blocking_job final {
public:
    using result_type = std::invoke_result_t<fn_type&>;

    blocking_job(std::shared_ptr<blocking_offload_state<result_type>> state, fn_type&& fn) noexcept(std::is_nothrow_move_constructible_v<fn_type>) :
        state_(std::move(state)),
        call_(std::move(fn)) {}

    blocking_job(const blocking_job&) = delete;
    blocking_job& operator=(const blocking_job&) = delete;
    blocking_job(blocking_job&&) noexcept(std::is_nothrow_move_constructible_v<fn_type>) = default;
    blocking_job& operator=(blocking_job&&) = delete;

    ~blocking_job() {
        // A discarded queue entry still owes its waiter a result. Retire all
        // captures before publication, just as on the invocation path.
        if (auto state = std::exchange(state_, nullptr)) {
            call_.reset();
            state->publish_payload(blocking_payload<result_type>(std::in_place_index<2>, blocking_status::pool_stopped));
        }
    }

    void operator()() {
        auto state = std::exchange(state_, nullptr);
        if (!state->try_start()) {
            call_.reset();
            return;
        }
        blocking_payload<result_type> payload_value;
        try {
            if constexpr (std::is_void_v<result_type>) {
                (*call_)();
                payload_value.outcome_.template emplace<0>();
            } else {
                payload_value.outcome_.template emplace<0>((*call_)());
            }
        } catch (...) {
            payload_value.outcome_.template emplace<1>(std::current_exception());
        }
        call_.reset();
        state->publish_payload(std::move(payload_value));
    }

private:
    std::shared_ptr<blocking_offload_state<result_type>> state_;
    std::optional<fn_type> call_;
};

}  // namespace detail

// A blocking operation's value, exception, or rejection before execution.
// The outcome category is fixed after construction. Moving transfers the
// outcome and leaves the source in blocking_status::moved_from (valid() == false).
// Replace an owning optional by emplacing a new result.
// from_value(), from_error() and from_status() build the same outcomes for a
// composed offload.
template <blocking_result_value t_type>
class blocking_result final {
public:
    blocking_result(const blocking_result&) = delete;
    blocking_result& operator=(const blocking_result&) = delete;
    blocking_result(blocking_result&& other) noexcept(std::is_void_v<t_type> || std::is_nothrow_move_constructible_v<t_type>) :
        payload_(std::move(other.payload_)) {
        other.payload_.outcome_.template emplace<2>(blocking_status::moved_from);
    }
    blocking_result& operator=(blocking_result&&) = delete;

    [[nodiscard]] bool valid() const noexcept {
        return status() != blocking_status::moved_from;
    }

    [[nodiscard]] blocking_status status() const noexcept {
        if (const auto* const rejected_status = std::get_if<2>(&payload_.outcome_)) {
            return *rejected_status;
        }
        return payload_.outcome_.index() == 0 ? blocking_status::completed : blocking_status::failed;
    }

    // True when execution and result delivery both completed without error.
    [[nodiscard]] bool completed() const noexcept {
        return payload_.outcome_.index() == 0;
    }

    [[nodiscard]] bool ok() const noexcept {
        return completed();
    }

    // Execution or result delivery failed; value() rethrows the exception.
    [[nodiscard]] bool failed() const noexcept {
        return payload_.outcome_.index() == 1;
    }

    [[nodiscard]] std::exception_ptr error() const noexcept {
        if (const auto* const err = std::get_if<1>(&payload_.outcome_)) {
            return *err;
        }
        return {};
    }

    // Rethrows the stored error, or throws blocking_operation_rejected if the
    // operation was rejected.
    template <typename self_type = t_type>
        requires(std::same_as<self_type, t_type> && !std::is_void_v<self_type>)
    [[nodiscard]] const self_type& value() const& RUVIA_LIFETIMEBOUND {
        rethrow_if_not_completed();
        return std::get<0>(payload_.outcome_);
    }

    void value() const&
        requires std::is_void_v<t_type>
    {
        rethrow_if_not_completed();
    }

    template <typename self_type = t_type>
        requires(std::same_as<self_type, t_type> && !std::is_void_v<self_type>)
    const self_type& value() const&& = delete;
    void value() const&&
        requires std::is_void_v<t_type>
    = delete;

    [[nodiscard]] t_type take_value() &&
        requires(!std::is_void_v<t_type>)
    {
        rethrow_if_not_completed();
        return std::move(std::get<0>(payload_.outcome_));
    }

    void take_value() &&
        requires std::is_void_v<t_type>
    {
        rethrow_if_not_completed();
    }

    // The callable completed with this value.
    template <typename u_type>
        requires(!std::is_void_v<t_type> && std::constructible_from<t_type, u_type&&>)
    [[nodiscard]] static blocking_result from_value(u_type&& value) noexcept(std::is_nothrow_constructible_v<t_type, u_type&&>) {
        return blocking_result(std::in_place_index<0>, std::forward<u_type>(value));
    }

    [[nodiscard]] static blocking_result from_value() noexcept
        requires std::is_void_v<t_type>
    {
        return blocking_result(std::in_place_index<0>);
    }

    // Execution or result delivery failed with this non-null exception.
    [[nodiscard]] static blocking_result from_error(std::exception_ptr error) {
        if (error == nullptr) {
            throw std::invalid_argument("blocking error result requires an exception");
        }
        return blocking_result(std::in_place_index<1>, std::move(error));
    }

    // The operation produced no result of its own; rejection statuses only.
    [[nodiscard]] static blocking_result from_status(blocking_status status) {
        switch (status) {
            case blocking_status::queue_full:
            case blocking_status::pool_stopped:
            case blocking_status::worker_stopping:
            case blocking_status::cancelled:
            case blocking_status::timed_out:
            case blocking_status::unavailable:
                return blocking_result(std::in_place_index<2>, status);
            case blocking_status::completed:
            case blocking_status::failed:
            case blocking_status::moved_from:
                break;
        }
        throw std::invalid_argument("blocking status result requires a rejection status");
    }

private:
    friend blocking_result detail::completed_blocking_result<t_type>(detail::blocking_payload<t_type>&&);

    template <std::size_t index, typename... args_type>
    explicit blocking_result(std::in_place_index_t<index>, args_type&&... args) noexcept(std::is_nothrow_constructible_v<detail::blocking_payload<t_type>, std::in_place_index_t<index>, args_type&&...>) :
        payload_(std::in_place_index<index>, std::forward<args_type>(args)...) {}

    explicit blocking_result(detail::blocking_payload<t_type>&& payload_value) noexcept(std::is_nothrow_move_constructible_v<detail::blocking_payload<t_type>>) :
        payload_(std::move(payload_value)) {}

    void rethrow_if_not_completed() const {
        if (const auto* const err = std::get_if<1>(&payload_.outcome_)) {
            std::rethrow_exception(*err);
        }
        if (const auto* const rejected_status = std::get_if<2>(&payload_.outcome_)) {
            if (*rejected_status == blocking_status::moved_from) {
                throw std::logic_error("blocking_result has been moved from");
            }
            throw blocking_operation_rejected(*rejected_status);
        }
    }

    detail::blocking_payload<t_type> payload_;
};

namespace detail {

struct blocking_pool_access final {
    using state_type = blocking_pool::impl_type;

    [[nodiscard]] static const std::shared_ptr<state_type>& state(blocking_pool& pool RUVIA_LIFETIMEBOUND) noexcept {
        return pool.impl_;
    }

    [[nodiscard]] static post_status post_factory(std::shared_ptr<state_type> owner, function_ref<move_only_function<void()>()> factory);
    [[nodiscard]] static const char* join_rejection(const blocking_pool& pool) noexcept;
};

// A delivered payload already holds its value, its non-null error, or its
// rejection status.
template <blocking_result_value t_type>
[[nodiscard]] blocking_result<t_type> completed_blocking_result(blocking_payload<t_type>&& payload_value) {
    return blocking_result<t_type>(std::move(payload_value));
}

}  // namespace detail

template <typename fn_type>
concept blocking_callable = (!std::is_reference_v<fn_type>) && (!detail::is_reference_wrapper_v<std::remove_cv_t<fn_type>>) && std::move_constructible<fn_type> && std::invocable<fn_type&> && blocking_result_value<std::invoke_result_t<fn_type&>>;

namespace detail {

template <typename t_type>
class blocking_offload_wait final : private worker_completion_node {
public:
    explicit blocking_offload_wait(std::shared_ptr<blocking_offload_state<t_type>> state) noexcept :
        worker_completion_node{nullptr, &run_completion},
        state_(std::move(state)),
        bounds_(state_->wait_options()) {}

    blocking_offload_wait(const blocking_offload_wait&) = delete;
    blocking_offload_wait& operator=(const blocking_offload_wait&) = delete;
    blocking_offload_wait(blocking_offload_wait&&) = delete;
    blocking_offload_wait& operator=(blocking_offload_wait&&) = delete;
    void operator&() const = delete;

    ~blocking_offload_wait() {
        if (settled_) {
            return;
        }
        stop_registration_.reset();
        if (!state_) {
            return;
        }
        bool discard_payload = false;
        {
            const std::lock_guard lock(state_->mutex_);
            if (completion_.unconsumed_after_suspend()) {
                std::terminate();
            }
            if (state_->waiter_ == this) {
                state_->waiter_ = nullptr;
                if (state_->phase_ == blocking_offload_phase::pending) {
                    state_->phase_ = blocking_offload_phase::abandoned;
                }
            }
            if (const auto ready = completion_.take_ready_before_suspend(); ready && *ready == blocking_status::completed) {
                discard_payload = true;
            }
        }
        bounds_.cancel_deadline();
        if (discard_payload) {
            state_->payload_.reset();
        }
    }

    [[nodiscard]] bool await_ready() {
        bounds_.start(state_->worker(), "blocking work must be awaited on its bound worker");
        const std::lock_guard lock(state_->mutex_);
        switch (state_->phase_) {
            case blocking_offload_phase::ready:
                state_->phase_ = blocking_offload_phase::consumed;
                (void)complete_result(blocking_status::completed);
                return true;
            case blocking_offload_phase::cancelled:
                (void)complete_result(blocking_status::cancelled);
                return true;
            case blocking_offload_phase::timed_out:
                (void)complete_result(blocking_status::timed_out);
                return true;
            case blocking_offload_phase::worker_stopping:
                (void)complete_result(blocking_status::worker_stopping);
                return true;
            case blocking_offload_phase::consumed:
            case blocking_offload_phase::abandoned:
                std::terminate();
            case blocking_offload_phase::pending:
            case blocking_offload_phase::running:
                break;
        }
        const bool mandatory_drain = state_->mandatory_drain_locked();
        if (!mandatory_drain) {
            if (const auto ended = bounds_.ended()) {
                const auto status = *ended == wait_status::cancelled ? blocking_status::cancelled : blocking_status::timed_out;
                const auto phase = *ended == wait_status::cancelled ? blocking_offload_phase::cancelled : blocking_offload_phase::timed_out;
                state_->phase_ = phase;
                (void)complete_result(status);
                return true;
            }
        }
        arm_bounds_ = !mandatory_drain;
        state_->waiter_ = this;
        return false;
    }

    [[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation) {
        bool armed = true;
        if (arm_bounds_) {
            try {
                if (state_->mode_ == blocking_wait_mode::retained_io) {
                    armed = wait_bounds_access::arm_io_deadline<blocking_offload_wait, &blocking_offload_wait::on_end>(bounds_, *this);
                } else {
                    armed = bounds_.arm_deadline<blocking_offload_wait, &blocking_offload_wait::on_end>(*this);
                }
            } catch (...) {
                auto failure = std::current_exception();
                const std::lock_guard lock(state_->mutex_);
                if (state_->mode_ == blocking_wait_mode::join && state_->phase_ != blocking_offload_phase::pending) {
                    // Already claimed by a pool thread: transition this waiter
                    // into mandatory-drain mode and rethrow after drain finishes.
                    infra_failure_ = std::move(failure);
                    return completion_.suspend(continuation);
                }
                if (state_->waiter_ == this) {
                    state_->waiter_ = nullptr;
                    state_->phase_ = blocking_offload_phase::abandoned;
                    throw;
                }
                return completion_.suspend(continuation);
            }
        }

        bool cancel_timer = false;
        bool register_stop = false;
        bool suspended = false;
        {
            const std::lock_guard lock(state_->mutex_);
            if (!armed) {
                if (state_->waiter_ == this && !state_->mandatory_drain_locked()) {
                    state_->waiter_ = nullptr;
                    state_->phase_ = blocking_offload_phase::worker_stopping;
                    (void)complete_result(blocking_status::worker_stopping);
                }
            } else if (arm_bounds_ && (state_->waiter_ != this || state_->mandatory_drain_locked())) {
                cancel_timer = true;
            }
            suspended = completion_.suspend(continuation);
            if (!suspended) {
                cancel_timer = arm_bounds_;
            } else if (arm_bounds_ && armed && state_->waiter_ == this && !state_->mandatory_drain_locked()) {
                register_stop = bounds_.token().stoppable();
            }
        }
        if (cancel_timer) {
            bounds_.cancel_deadline();
        }
        if (register_stop) {
            bounds_.token().register_callback(stop_registration_, [this]() noexcept {
                on_end(wait_status::cancelled);
            });
        }
        return suspended;
    }

    [[nodiscard]] blocking_result<t_type> await_resume() {
        stop_registration_.reset();
        const auto outcome = completion_.take_value();
        if (infra_failure_) {
            if (outcome == blocking_status::completed) {
                state_->payload_.reset();
            }
            settled_ = true;
            std::rethrow_exception(infra_failure_);
        }
        if (outcome != blocking_status::completed) {
            settled_ = true;
            return blocking_result<t_type>::from_status(outcome);
        }
        struct payload_guard final {
            std::optional<blocking_payload<t_type>>& slot_;
            bool& settled_;
            ~payload_guard() {
                slot_.reset();
                settled_ = true;
            }
        } retire{state_->payload_, settled_};
        try {
            return completed_blocking_result<t_type>(std::move(*state_->payload_));
        } catch (...) {
            return blocking_result<t_type>::from_error(std::current_exception());
        }
    }

private:
    friend struct blocking_offload_state<t_type>;

    static void run_completion(worker_completion_node* node) noexcept {
        auto* const waiter = static_cast<blocking_offload_wait*>(node);
        waiter->bounds_.cancel_deadline();
        waiter->completion_.continuation().resume();
    }

    [[nodiscard]] bool complete_result(blocking_status status) noexcept {
        return completion_.complete(std::move(status));
    }

    void wake() noexcept {
        const auto worker = state_->worker();
        this->next_ = nullptr;
        worker.enqueue_completion_or_terminate(*this);
    }

    void on_end(wait_status status) noexcept {
        blocking_offload_wait* wake_target = nullptr;
        {
            const std::lock_guard lock(state_->mutex_);
            if (state_->waiter_ != this || state_->mandatory_drain_locked()) {
                return;
            }
            const auto outcome = status == wait_status::cancelled
                ? blocking_status::cancelled
                : (status == wait_status::timed_out ? blocking_status::timed_out : blocking_status::worker_stopping);
            const auto next_phase = status == wait_status::cancelled
                ? blocking_offload_phase::cancelled
                : (status == wait_status::timed_out ? blocking_offload_phase::timed_out : blocking_offload_phase::worker_stopping);
            wake_target = state_->finish_without_payload_locked(next_phase, outcome);
        }
        if (wake_target != nullptr) {
            wake_target->wake();
        }
    }

    std::shared_ptr<blocking_offload_state<t_type>> state_;
    wait_bounds bounds_;
    suspend_race_state<blocking_status> completion_;
    std::exception_ptr infra_failure_;
    bool arm_bounds_{true};
    bool settled_{false};
    // Declared last so callback unregistration completes before timer/state teardown.
    stop_registration stop_registration_;
};

class retained_io_token;

// Owner-worker only. Available only while the host retains I/O deadlines.
[[nodiscard]] bool retained_io_available(const worker_ref& worker) noexcept;
[[nodiscard]] bool retained_io_available(retained_io_token token) noexcept;
[[nodiscard]] worker_ref retained_io_worker(retained_io_token token) noexcept;

template <blocking_callable fn_type>
[[nodiscard]] auto run_blocking_impl(worker_ref worker_value, fn_type fn, operation_options options, blocking_wait_mode mode, std::optional<std::weak_ptr<blocking_pool_access::state_type>> explicit_pool = std::nullopt, bool retained_token_checked = false) -> task<blocking_result<std::invoke_result_t<fn_type&>>> {
    using result_type = std::invoke_result_t<fn_type&>;
    using outcome_type = blocking_result<result_type>;
    const operation_deadline deadline(options.timeout_);
    auto stop_token_value = std::move(options.stop_token_);

    // Every outcome the wait would decide without the callable is decided
    // first, so a misplaced, cancelled, or expired call never occupies a pool
    // thread or queue slot for a result nobody receives.
    if (!worker_value.is_current()) {
        throw std::logic_error("blocking work must be awaited on its bound worker");
    }
    // Only an omitted pool selects the worker's pool. Expiry is a stopped
    // explicit destination, not permission to post elsewhere.
    auto* const bound_pool = explicit_pool ? nullptr : worker_value.blocking_pool();
    if (!explicit_pool && bound_pool == nullptr) {
        co_return outcome_type::from_status(blocking_status::unavailable);
    }
    if (stop_token_value.stop_requested()) {
        co_return outcome_type::from_status(blocking_status::cancelled);
    }
    if (deadline.expired()) {
        co_return outcome_type::from_status(blocking_status::timed_out);
    }
    const bool retain_io = mode == blocking_wait_mode::retained_io;
    if (retain_io) {
        if (!deadline.deadline() || (!retained_token_checked && !retained_io_available(worker_value))) {
            co_return outcome_type::from_status(blocking_status::worker_stopping);
        }
    } else if (!worker_value.accepting()) {
        co_return outcome_type::from_status(blocking_status::worker_stopping);
    }

    auto pool = explicit_pool ? explicit_pool->lock() : blocking_pool_access::state(*bound_pool);
    if (!pool) {
        co_return outcome_type::from_status(blocking_status::pool_stopped);
    }

    // Reserve pool capacity before allocating exchange/shutdown state so a
    // saturated or stopped pool pays zero heap allocations or hook locks.
    std::shared_ptr<blocking_offload_state<result_type>> state;
    bool worker_stopped_during_admission = false;
    auto prepare = [&]() -> move_only_function<void()> {
        auto candidate = std::make_shared<blocking_offload_state<result_type>>(worker_value, deadline, std::move(stop_token_value), mode);
        if (!retain_io && !candidate->worker().register_shutdown(candidate, &blocking_offload_state<result_type>::shutdown_registration_)) {
            worker_stopped_during_admission = true;
            return {};
        }
        auto job = function_access::make<void(), blocking_job<fn_type>>(candidate, std::move(fn));
        state = std::move(candidate);
        return job;
    };
    const auto posted = blocking_pool_access::post_factory(std::move(pool), prepare);
    if (worker_stopped_during_admission) {
        co_return outcome_type::from_status(blocking_status::worker_stopping);
    }
    if (posted != post_status::accepted) {
        co_return outcome_type::from_status(posted == post_status::queue_full ? blocking_status::queue_full : blocking_status::pool_stopped);
    }

    co_return co_await blocking_offload_wait<result_type>(std::move(state));
}

template <blocking_callable fn_type, std::same_as<retained_io_token> token_type>
[[nodiscard]] auto run_blocking_impl(worker_ref worker_value, fn_type fn, operation_options options, token_type retained_io, std::optional<std::weak_ptr<blocking_pool_access::state_type>> explicit_pool = std::nullopt) -> task<blocking_result<std::invoke_result_t<fn_type&>>> {
    using result_type = std::invoke_result_t<fn_type&>;
    using outcome_type = blocking_result<result_type>;
    if (!worker_value.is_current()) {
        throw std::logic_error("blocking work must be awaited on its bound worker");
    }
    const auto token_worker = retained_io_worker(retained_io);
    if (!retained_io_available(retained_io) || token_worker.id() != worker_value.id()) {
        auto* const bound_pool = explicit_pool ? nullptr : worker_value.blocking_pool();
        if (!explicit_pool && bound_pool == nullptr) {
            co_return outcome_type::from_status(blocking_status::unavailable);
        }
        if (options.stop_token_.stop_requested()) {
            co_return outcome_type::from_status(blocking_status::cancelled);
        }
        if (operation_deadline(options.timeout_).expired()) {
            co_return outcome_type::from_status(blocking_status::timed_out);
        }
        co_return outcome_type::from_status(blocking_status::worker_stopping);
    }
    co_return co_await run_blocking_impl(std::move(worker_value), std::move(fn), std::move(options), blocking_wait_mode::retained_io, std::move(explicit_pool), true);
}

template <std::same_as<retained_io_token> token_type, blocking_callable fn_type>
[[nodiscard]] auto run_blocking_impl(token_type retained_io, fn_type fn, operation_options options = {}, std::optional<std::weak_ptr<blocking_pool_access::state_type>> explicit_pool = std::nullopt) -> task<blocking_result<std::invoke_result_t<fn_type&>>> {
    auto worker_value = retained_io_worker(retained_io);
    return run_blocking_impl(std::move(worker_value), std::move(fn), std::move(options), retained_io, std::move(explicit_pool));
}

}  // namespace detail

// Runs `fn` on the blocking pool the worker's event loop borrows and resumes
// the caller on `worker` with a typed result. Queue pressure, a worker without
// a pool, shutdown, cancellation and timeout remain inspectable statuses; the
// callable's own exception is retained in the result.
//
// The returned task must be awaited on `worker` -- that is the thread the
// coroutine resumes on and the only thread the result is touched from;
// awaiting it elsewhere throws std::logic_error before `fn` is posted. `fn`
// is moved into the pool and runs on a foreign thread: it must own everything
// it uses (see the file header).
//
// options.timeout_ bounds the caller, not a started callable: a blocking call
// cannot be interrupted, so an already-started pool thread stays occupied until
// `fn` returns. A queued callable whose wait ends before a pool thread picks it
// up is skipped without running. A relative timeout starts when the task
// starts; an absolute one shares a deadline with the caller's other phases.
// options.stop_token_ cancels the wait the same way.
//
// Never throws for a rejection; the status says what happened. A worker
// without a pool, a stop token that is already stopped, or a deadline that has
// passed rejects without posting `fn`. Use std::move(result).take_value()
// to turn a rejection into an exception and to rethrow the callable's own
// exception.
template <blocking_callable fn_type>
[[nodiscard]] auto run_blocking(worker_ref worker_value, fn_type fn, operation_options options = {}) -> task<blocking_result<std::invoke_result_t<fn_type&>>> {
    if (detail::is_null_callable(fn)) {
        throw std::invalid_argument("blocking operation requires a callable");
    }
    return detail::run_blocking_impl(std::move(worker_value), std::move(fn), std::move(options), detail::blocking_wait_mode::detach);
}

template <blocking_callable fn_type>
[[nodiscard]] auto run_blocking(blocking_pool& pool, worker_ref worker_value, fn_type fn, operation_options options = {}) -> task<blocking_result<std::invoke_result_t<fn_type&>>> {
    if (detail::is_null_callable(fn)) {
        throw std::invalid_argument("blocking operation requires a callable");
    }
    // Snapshot before moving fn: its move constructor may retire the pool.
    std::weak_ptr target = detail::blocking_pool_access::state(pool);
    return detail::run_blocking_impl(std::move(worker_value), std::move(fn), std::move(options), detail::blocking_wait_mode::detach, std::move(target));
}

// Like run_blocking(), except options.timeout_, options.stop_token_, and
// `worker_value` stopping only end the call before a pool thread starts
// executing `fn`. Once a pool thread has claimed `fn`, the caller stays
// suspended until `fn` finishes executing and its captures are destroyed
// (even if `worker_value` stops in the meantime), so exclusive files,
// buffers, or leases touched by `fn` are not accessed concurrently by the
// caller's cleanup path.
template <blocking_callable fn_type>
[[nodiscard]] auto run_blocking_joined(worker_ref worker_value, fn_type fn, operation_options options = {}) -> task<blocking_result<std::invoke_result_t<fn_type&>>> {
    if (detail::is_null_callable(fn)) {
        throw std::invalid_argument("blocking operation requires a callable");
    }
    return detail::run_blocking_impl(std::move(worker_value), std::move(fn), std::move(options), detail::blocking_wait_mode::join);
}

template <blocking_callable fn_type>
[[nodiscard]] auto run_blocking_joined(blocking_pool& pool, worker_ref worker_value, fn_type fn, operation_options options = {}) -> task<blocking_result<std::invoke_result_t<fn_type&>>> {
    if (detail::is_null_callable(fn)) {
        throw std::invalid_argument("blocking operation requires a callable");
    }
    std::weak_ptr target = detail::blocking_pool_access::state(pool);
    return detail::run_blocking_impl(std::move(worker_value), std::move(fn), std::move(options), detail::blocking_wait_mode::join, std::move(target));
}

}  // namespace ruvia
