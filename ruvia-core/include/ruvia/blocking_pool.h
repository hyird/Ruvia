#pragma once

// Offloading blocking work off worker threads onto a fixed-size thread pool.
// Callables run on a foreign thread (must own all state, never touch worker
// state, and must not synchronously wait on the same pool).

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

#include "ruvia/blocking_pool_options.h"
#include "ruvia/delivery_result.h"
#include "ruvia/detail/result_payload.h"
#include "ruvia/detail/worker_io_timer.h"
#include "ruvia/function_ref.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/move_only_function.h"
#include "ruvia/operation_options.h"
#include "ruvia/task.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"
#include "ruvia/worker_wait.h"

namespace ruvia {

template <typename t_type>
concept blocking_result_value = std::is_void_v<t_type> || (std::is_object_v<t_type> && !std::is_const_v<t_type> && !std::is_volatile_v<t_type> && std::move_constructible<t_type>);

template <blocking_result_value t_type>
class blocking_result;

namespace detail {
struct blocking_pool_access;
}  // namespace detail

struct blocking_pool_stats final {
    // Occupied queue capacity, including posts still preparing their callable.
    std::size_t queued_{0};
    std::size_t running_{0};
    std::uint64_t completed_{0};
    // Refused because no thread and no queue slot were free.
    std::uint64_t rejected_{0};
    // Dropped or rejected because the pool was stopping.
    std::uint64_t discarded_{0};
};

// Fixed threads, bounded queue. Construction starts the threads; join() and
// destruction stop accepting, discard queued tasks, and join all threads.
// Self-join from a pool thread, reserved post, or bound worker throws
// std::logic_error (destruction terminates).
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

    // Thread-safe. Reserves admission before moving work; rejection returns
    // work untouched. Callable moves/destruction may reenter stats/post/stop.
    [[nodiscard]] post_result<> post(move_only_function<void()> work);

    // Idempotent, thread-safe. Discards queued tasks; running tasks finish.
    void request_stop() noexcept;
    // Stops and joins threads; throws std::logic_error on self-join contexts.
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

// A blocking operation's value, exception, or rejection before execution.
// The outcome category is fixed after construction and status() remains
// noexcept even after moving or take_value(). Consuming a result sets
// valid() / has_value() to false and leaves value() / take_value() throwing
// std::logic_error.
template <blocking_result_value t_type>
class blocking_result final {
public:
    blocking_result(const blocking_result&) = delete;
    blocking_result& operator=(const blocking_result&) = delete;
    blocking_result(blocking_result&&) = default;
    blocking_result& operator=(blocking_result&&) = delete;

    [[nodiscard]] bool valid() const noexcept {
        return payload_.valid();
    }

    [[nodiscard]] blocking_status status() const noexcept {
        return status_;
    }

    // True when execution and result delivery both completed without error.
    [[nodiscard]] bool completed() const noexcept {
        return status_ == blocking_status::completed;
    }

    [[nodiscard]] bool has_value() const noexcept {
        return payload_.get_if() != nullptr;
    }

    [[nodiscard]] bool ok() const noexcept {
        return completed();
    }

    // Execution or result delivery failed; value() rethrows the exception.
    [[nodiscard]] bool failed() const noexcept {
        return status_ == blocking_status::failed;
    }

    [[nodiscard]] std::exception_ptr error() const noexcept {
        if (const auto* const err = payload_.template get_if<1>()) {
            return *err;
        }
        return {};
    }

    // Rethrows the stored error, or throws blocking_operation_rejected if the
    // operation was rejected.
    [[nodiscard]] std::add_lvalue_reference_t<const t_type> value() const& RUVIA_LIFETIMEBOUND
        requires(!std::is_void_v<t_type>)
    {
        rethrow_failure();
        return payload_.value();
    }

    void value() const&
        requires std::is_void_v<t_type>
    {
        rethrow_failure();
        (void)payload_.value();
    }

    std::add_lvalue_reference_t<const t_type> value() const&& = delete;

    [[nodiscard]] t_type take_value() &&
        requires(!std::is_void_v<t_type>)
    {
        rethrow_failure();
        return std::move(payload_).take();
    }

    void take_value() &&
        requires std::is_void_v<t_type>
    {
        rethrow_failure();
        (void)std::move(payload_).take();
    }

    // The callable completed with this value.
    template <typename u_type>
        requires(!std::is_void_v<t_type> && std::constructible_from<t_type, u_type&&>)
    [[nodiscard]] static blocking_result from_value(u_type&& value) noexcept(std::is_nothrow_constructible_v<t_type, u_type&&>) {
        return blocking_result(blocking_status::completed, std::in_place_index<0>, std::forward<u_type>(value));
    }

    [[nodiscard]] static blocking_result from_value() noexcept
        requires std::is_void_v<t_type>
    {
        return blocking_result(blocking_status::completed, std::in_place_index<0>);
    }

    // Execution or result delivery failed with this non-null exception.
    [[nodiscard]] static blocking_result from_error(std::exception_ptr error) {
        if (error == nullptr) {
            throw std::invalid_argument("blocking error result requires an exception");
        }
        return blocking_result(blocking_status::failed, std::in_place_index<1>, std::move(error));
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
                return blocking_result(status, std::in_place_index<2>);
            case blocking_status::completed:
            case blocking_status::failed:
                break;
        }
        throw std::invalid_argument("blocking status result requires a rejection status");
    }

private:
    using payload_type = detail::result_payload<t_type, std::exception_ptr, void>;

    template <std::size_t index, typename... args_type>
    explicit blocking_result(blocking_status status, std::in_place_index_t<index> tag, args_type&&... args) noexcept(std::is_nothrow_constructible_v<payload_type, std::in_place_index_t<index>, args_type&&...>) :
        status_(status),
        payload_(tag, std::forward<args_type>(args)...) {}

    void rethrow_failure() const {
        if (const auto* error = payload_.template get_if<1>()) {
            std::rethrow_exception(*error);
        }
        if (payload_.template get_if<2>()) {
            throw blocking_operation_rejected(status_);
        }
    }

    blocking_status status_;
    payload_type payload_;
};

namespace detail {

struct blocking_pool_access final {
    using state_type = blocking_pool::impl_type;

    [[nodiscard]] static const std::shared_ptr<state_type>& state(blocking_pool& pool RUVIA_LIFETIMEBOUND) noexcept {
        return pool.impl_;
    }

    [[nodiscard]] static post_status post_factory(std::shared_ptr<state_type> owner, function_ref<move_only_function<void()>()> factory);
    [[nodiscard]] static const char* join_rejection(const blocking_pool& pool) noexcept;
    static void with_join_dependency(const worker_ref& worker, function_ref<void() noexcept> action) noexcept;
};

}  // namespace detail

template <typename fn_type>
concept blocking_callable = (!std::is_reference_v<fn_type>) && (!detail::is_reference_wrapper_v<std::remove_cv_t<fn_type>>) && std::move_constructible<fn_type> && std::invocable<fn_type&> && blocking_result_value<std::invoke_result_t<fn_type&>>;

namespace detail {

template <blocking_callable fn_type>
struct blocking_state final : worker_reply {
    using result_type = blocking_result<std::invoke_result_t<fn_type&>>;

    blocking_state(worker_ref worker, bounded_wait_arm_mode mode, bool joined, fn_type&& fn) :
        worker_reply(std::move(worker), mode),
        joined_(joined),
        payload_(std::in_place_type<fn_type>, std::move(fn)) {}

    // Execution and queue discard compete with cancellation for ownership
    // of the callable. Only an unclaimed joined callable belongs to the worker.
    [[nodiscard]] bool claim() noexcept {
        if (try_claim(joined_)) {
            return true;
        }
        if (!joined_) {
            retire();
        }
        return false;
    }

    void retire() noexcept {
        payload_.template emplace<std::monostate>();
    }

    void run() noexcept {
        auto result = invoke(std::get<fn_type>(payload_));
        retire();
        // Commit an observed interruption now: its notification may still be
        // waiting behind another shutdown observer or an undispatched timer.
        if (!joined_ && !try_claim(false)) {
            return;
        }
        // Moving the result can itself throw or reenter cancellation.
        try {
            payload_.template emplace<result_type>(std::move(result));
        } catch (...) {
            payload_.template emplace<result_type>(result_type::from_error(std::current_exception()));
        }
        if (!finish(wait_status::value)) {
            retire();
        }
    }

    [[nodiscard]] static result_type invoke(fn_type& fn) noexcept {
        try {
            if constexpr (std::is_void_v<std::invoke_result_t<fn_type&>>) {
                fn();
                return result_type::from_value();
            } else {
                return result_type::from_value(fn());
            }
        } catch (...) {
            return result_type::from_error(std::current_exception());
        }
    }

    const bool joined_;
    std::variant<fn_type, std::monostate, result_type> payload_;
};

// The pool's move_only_function is the sole type-erasure boundary.
template <blocking_callable fn_type>
class blocking_job final {
public:
    explicit blocking_job(std::shared_ptr<blocking_state<fn_type>> state) noexcept :
        state_(std::move(state)) {}

    blocking_job(const blocking_job&) = delete;
    blocking_job& operator=(const blocking_job&) = delete;
    blocking_job(blocking_job&&) noexcept = default;
    blocking_job& operator=(blocking_job&&) = delete;

    ~blocking_job() {
        settle([](auto& state) noexcept {
            state.retire();
            state.finish(wait_status::closed);
        });
    }

    void operator()() noexcept {
        settle([](auto& state) noexcept {
            state.run();
        });
    }

private:
    template <typename action_type>
    void settle(action_type action) noexcept {
        auto state = std::move(state_);
        if (!state || !state->claim()) {
            return;
        }
        if (state->joined_) {
            // The caller cannot retire until this job publishes its reply,
            // even when a stop thread is only destroying queued captures.
            const auto complete = [&state, action]() noexcept {
                action(*state);
            };
            blocking_pool_access::with_join_dependency(state->worker(), complete);
        } else {
            action(*state);
        }
    }

    std::shared_ptr<blocking_state<fn_type>> state_;
};

// Only ordinary work may select an explicit pool or join a running job.
// Retained I/O always uses the bound pool and a finite deadline.
struct blocking_pool_target final {
    bool join_started_{false};
    std::optional<std::weak_ptr<blocking_pool_access::state_type>> explicit_pool_{};
};

using blocking_target = std::variant<blocking_pool_target, retained_io_token>;
using blocking_destination = std::variant<std::shared_ptr<blocking_pool_access::state_type>, blocking_status>;

[[nodiscard]] blocking_destination select_blocking_pool(const wait_bounds& bounds, const blocking_target& target);
[[nodiscard]] blocking_status blocking_rejection(wait_status status) noexcept;

template <blocking_callable fn_type>
[[nodiscard]] auto run_blocking_impl(worker_ref worker_value, fn_type fn, operation_options options, blocking_target target) -> task<blocking_result<std::invoke_result_t<fn_type&>>> {
    using state_type = blocking_state<fn_type>;
    using result_type = typename state_type::result_type;
    using job_type = blocking_job<fn_type>;
    static_assert(move_only_function_fits_inline<job_type>);

    std::shared_ptr<state_type> state;
    worker_reply::receiver receiver(std::move(worker_value), std::move(options), "blocking work must be awaited on its bound worker");
    auto destination = select_blocking_pool(receiver.bounds(), target);
    if (const auto* rejected = std::get_if<blocking_status>(&destination)) {
        co_return result_type::from_status(*rejected);
    }

    // The pool reserves capacity before invoking this factory. Arm every
    // fallible wait facility before a queue entry can claim the callable.
    const auto* ordinary = std::get_if<blocking_pool_target>(&target);
    auto prepare = [&receiver, &state, &fn, ordinary]() -> move_only_function<void()> {
        const auto mode = ordinary ? bounded_wait_arm_mode::regular : bounded_wait_arm_mode::retained_io;
        state = std::make_shared<state_type>(receiver.bounds().worker(), mode, ordinary && ordinary->join_started_, std::move(fn));
        if (!receiver.prepare(*state)) {
            return {};
        }
        if (ordinary && !state->worker().register_shutdown(state, &state_type::shutdown_registration_)) {
            state->worker_stopping();
            return {};
        }
        return function_access::make<void(), job_type>(state);
    };
    const auto posted = blocking_pool_access::post_factory(std::get<0>(std::move(destination)), prepare);
    if (!state) {
        co_return result_type::from_status(posted == post_status::queue_full ? blocking_status::queue_full : blocking_status::pool_stopped);
    }

    // Even a pool stop during preparation retires the job through its
    // destructor. Once prepared, every path consumes the same reply.
    const auto status = co_await receiver;
    if (status != wait_status::value) {
        if (state->joined_ && status != wait_status::closed) {
            state->retire();
        }
        co_return result_type::from_status(blocking_rejection(status));
    }
    try {
        co_return std::move(std::get<result_type>(state->payload_));
    } catch (...) {
        state->retire();
        co_return result_type::from_error(std::current_exception());
    }
}

template <blocking_callable fn_type>
void require_blocking_callable(const fn_type& fn) {
    if (is_null_callable(fn)) {
        throw std::invalid_argument("blocking operation requires a callable");
    }
}

template <blocking_callable fn_type>
[[nodiscard]] auto launch_blocking(worker_ref worker_value, fn_type&& fn, operation_options options, blocking_target target) -> task<blocking_result<std::invoke_result_t<fn_type&>>> {
    require_blocking_callable(fn);
    return run_blocking_impl(std::move(worker_value), std::move(fn), std::move(options), std::move(target));
}

}  // namespace detail

// Runs `fn` on the worker's blocking pool (or explicit `pool`) and resumes on
// `worker_value`. Must be awaited on `worker_value` (else throws
// std::logic_error before posting). Rejections return a blocking_status without
// throwing; callable exceptions are retained in blocking_result.
// Timeout/stop_token bound waiting (a started callable runs to completion and
// its result is discarded); empty callables throw std::invalid_argument eagerly.
template <blocking_callable fn_type>
[[nodiscard]] auto run_blocking(worker_ref worker_value, fn_type fn, operation_options options = {}) -> task<blocking_result<std::invoke_result_t<fn_type&>>> {
    return detail::launch_blocking(std::move(worker_value), std::move(fn), std::move(options), detail::blocking_pool_target{});
}

template <blocking_callable fn_type>
[[nodiscard]] auto run_blocking(blocking_pool& pool, worker_ref worker_value, fn_type fn, operation_options options = {}) -> task<blocking_result<std::invoke_result_t<fn_type&>>> {
    // Snapshot before moving fn: its move constructor may retire the pool.
    return detail::launch_blocking(std::move(worker_value), std::move(fn), std::move(options), detail::blocking_pool_target{.explicit_pool_ = detail::blocking_pool_access::state(pool)});
}

// Unlike run_blocking(), always retires `fn` before returning. If cancellation
// beats the pool claim, the waiting worker destroys the unstarted callable
// without waiting for a pool thread. After claim, the caller joins execution
// and capture destruction, even on timeout, cancellation or worker shutdown.
// Joining that worker from the claimed job throws std::logic_error.
template <blocking_callable fn_type>
[[nodiscard]] auto run_blocking_joined(worker_ref worker_value, fn_type fn, operation_options options = {}) -> task<blocking_result<std::invoke_result_t<fn_type&>>> {
    return detail::launch_blocking(std::move(worker_value), std::move(fn), std::move(options), detail::blocking_pool_target{.join_started_ = true});
}

template <blocking_callable fn_type>
[[nodiscard]] auto run_blocking_joined(blocking_pool& pool, worker_ref worker_value, fn_type fn, operation_options options = {}) -> task<blocking_result<std::invoke_result_t<fn_type&>>> {
    return detail::launch_blocking(std::move(worker_value), std::move(fn), std::move(options), detail::blocking_pool_target{.join_started_ = true, .explicit_pool_ = detail::blocking_pool_access::state(pool)});
}

}  // namespace ruvia
