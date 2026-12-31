#pragma once

#include <concepts>
#include <coroutine>
#include <cstddef>
#include <exception>
#include <functional>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>

#include "ruvia/delivery_result.h"
#include "ruvia/failure_report.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/task_group.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_channel.h"
#include "ruvia/worker_pool.h"
#include "ruvia/worker_ref.h"

namespace ruvia {

// Yields execution back to the bound worker's resume queue so other ready
// continuations and I/O completions run before this coroutine resumes.
class yield_operation final {
public:
    yield_operation(const yield_operation&) = delete;
    yield_operation& operator=(const yield_operation&) = delete;
    yield_operation(yield_operation&& other) noexcept :
        worker_(std::move(other.worker_)),
        awaited_(other.awaited_),
        suspended_(other.suspended_) {
        if (other.awaited_ || other.suspended_) {
            std::terminate();
        }
        other.awaited_ = true;
    }
    yield_operation& operator=(yield_operation&&) = delete;
    void operator&() const = delete;
    ~yield_operation() {
        if (suspended_) {
            std::terminate();
        }
    }

    [[nodiscard]] bool await_ready() {
        if (!worker_.valid() || awaited_) {
            throw std::logic_error("yield operation cannot be awaited");
        }
        if (!worker_.is_current()) {
            throw std::logic_error("yield operation must run on its bound worker");
        }
        awaited_ = true;
        return false;
    }

    void await_suspend(std::coroutine_handle<> continuation) noexcept {
        suspended_ = true;
        worker_.defer_resume(continuation);
    }

    void await_resume() noexcept {
        suspended_ = false;
    }

private:
    friend yield_operation yield(worker_ref worker_value) noexcept;

    explicit yield_operation(worker_ref worker_value) noexcept :
        worker_(std::move(worker_value)) {}

    worker_ref worker_;
    bool awaited_{false};
    bool suspended_{false};
};

[[nodiscard]] inline yield_operation yield(worker_ref worker_value) noexcept {
    return yield_operation(std::move(worker_value));
}

// Runs `body(group)` inside a local task_group. If `body` throws, invokes
// `on_error()`, requests group stop and joins all spawned children before
// rethrowing the original failure. Secondary failures go to the failure sink.
template <typename body_type, typename on_error_type>
    requires std::invocable<body_type&, task_group&> && std::same_as<std::invoke_result_t<body_type&, task_group&>, task<void>> && std::invocable<on_error_type&>
[[nodiscard]] task<void> run_task_group(worker_ref worker_value, body_type body, on_error_type on_error) {
    if (!worker_value.is_current()) {
        throw std::logic_error("run_task_group must run on its bound worker");
    }
    task_group group(worker_value);
    std::exception_ptr failure;
    try {
        co_await std::invoke(body, group);
    } catch (...) {
        failure = std::current_exception();
        try {
            std::invoke(on_error);
        } catch (...) {
            report_unhandled_failure("task group error handler", std::current_exception());
        }
        group.request_stop();
    }
    try {
        co_await group.join();
    } catch (...) {
        if (!failure) {
            throw;
        }
        report_unhandled_failure("task group join", std::current_exception());
    }
    if (failure) {
        std::rethrow_exception(failure);
    }
}

template <typename body_type>
    requires std::invocable<body_type&, task_group&> && std::same_as<std::invoke_result_t<body_type&, task_group&>, task<void>>
[[nodiscard]] task<void> run_task_group(worker_ref worker_value, body_type body) {
    return run_task_group(std::move(worker_value), std::move(body), []() noexcept {});
}

namespace detail {

template <typename t_type>
using combinator_slot_t = std::conditional_t<std::is_void_v<t_type>, std::monostate, t_type>;

template <typename t_type>
[[nodiscard]] task<void> capture_task_result(task<t_type> child, std::optional<combinator_slot_t<t_type>>& slot) {
    if constexpr (std::is_void_v<t_type>) {
        co_await std::move(child);
        slot.emplace();
    } else {
        slot.emplace(co_await std::move(child));
    }
}

// Only the group's worker touches the result. A stop request publishes a
// completed result (or a captured exception), never a reservation for one.
template <std::size_t index, typename variant_type, typename factory_type>
[[nodiscard]] task<void> race_child_task(factory_type& factory, task_group& group, std::optional<variant_type>& winner, std::exception_ptr& failure) {
    try {
        auto token = group.token();
        auto child = std::invoke(factory, std::move(token));
        if constexpr (std::is_void_v<typename decltype(child)::value_type>) {
            co_await std::move(child);
            if (group.stop_requested()) {
                co_return;
            }
            winner.emplace(std::in_place_index<index>);
        } else {
            auto value = co_await std::move(child);
            if (group.stop_requested()) {
                co_return;
            }
            winner.emplace(std::in_place_index<index>, std::move(value));
        }
    } catch (...) {
        auto child_failure = std::current_exception();
        if (group.stop_requested()) {
            if (!is_cancellation_error(child_failure) && (!failure || !equivalent_failures(child_failure, failure))) {
                report_unhandled_failure("when_any cancelled child", std::move(child_failure));
            }
            co_return;
        }
        failure = std::move(child_failure);
    }
    group.request_stop();
}

// The oneshot is consumed on the first send. If moving a user value during
// handoff fails, hand the exception to the caller instead of losing the reply.
template <typename t_type>
struct remote_call_outcome final {
    using payload_type = std::variant<combinator_slot_t<t_type>, std::exception_ptr>;
    payload_type payload_{std::in_place_index<1>};

    remote_call_outcome() noexcept = default;
    remote_call_outcome(remote_call_outcome&& other) noexcept :
        payload_(transfer(std::move(other.payload_))) {}

private:
    static payload_type transfer(payload_type&& payload) noexcept {
        try {
            return std::move(payload);
        } catch (...) {
            return payload_type(std::in_place_index<1>, std::current_exception());
        }
    }
};

template <typename fn_type>
struct remote_task_traits;

template <typename t_type>
struct remote_task_traits<task<t_type>> final {
    static constexpr bool is_task = true;
    using value_type = t_type;
};

template <typename t_type>
struct remote_task_traits final {
    static constexpr bool is_task = false;
    using value_type = t_type;
};

inline void require_active_call(const operation_options& options) {
    if (options.stop_token_.stop_requested()) {
        throw std::system_error(std::make_error_code(std::errc::operation_canceled), "worker call cancelled");
    }
    if (options.timeout_ && operation_deadline(options.timeout_).expired()) {
        throw std::system_error(std::make_error_code(std::errc::timed_out), "worker call timed out");
    }
}

// The target owns its callable until the child coroutine retires. Host-specific
// context arguments are borrowed only for the duration of the admitted job.
template <typename result_type, typename fn_type, typename... context_types>
[[nodiscard]] task<void> run_remote_target_task(fn_type fn, worker_oneshot_sender<remote_call_outcome<result_type>> reply, operation_options options, context_types&... contexts) {
    remote_call_outcome<result_type> outcome;
    try {
        require_active_call(options);
        if constexpr (std::is_void_v<result_type>) {
            co_await std::invoke(fn, contexts...);
            outcome.payload_.template emplace<0>();
        } else {
            outcome.payload_.template emplace<0>(co_await std::invoke(fn, contexts...));
        }
    } catch (...) {
        outcome.payload_.template emplace<1>(std::current_exception());
    }
    (void)std::move(reply).send(std::move(outcome));
}

// Both Core and Web use the same cold admission, deadline and reply protocol.
// The host supplies only the way to enqueue the target's work.
template <typename result_type, typename dispatch_type>
[[nodiscard]] task<result_type> dispatch_worker_call(std::optional<worker_ref> caller, operation_options options, dispatch_type dispatch) {
    if (!caller) {
        caller.emplace(worker_ref::current());
    }
    if (!caller->is_current()) {
        throw std::logic_error("worker call must be awaited on its caller worker");
    }
    options.timeout_ = operation_deadline(options.timeout_).timeout();
    require_active_call(options);
    if (!caller->accepting()) {
        throw std::system_error(std::make_error_code(std::errc::operation_canceled), "caller worker is stopping");
    }
    auto [receiver, sender] = make_worker_oneshot<remote_call_outcome<result_type>>(*caller);
    const auto status = dispatch(std::move(sender), options);
    if (status != post_status::accepted) {
        const auto code = status == post_status::queue_full ? std::errc::resource_unavailable_try_again : std::errc::operation_canceled;
        throw std::system_error(std::make_error_code(code), "target worker rejected call");
    }
    auto response = co_await std::move(receiver).receive(std::move(options));
    if (!response.has_value()) {
        const auto code = response.status() == wait_status::timed_out ? std::errc::timed_out : std::errc::operation_canceled;
        throw std::system_error(std::make_error_code(code), "worker call interrupted");
    }
    auto outcome = std::move(response).take_value();
    if (const auto* failure = std::get_if<1>(&outcome.payload_)) {
        std::rethrow_exception(*failure);
    }
    if constexpr (!std::is_void_v<result_type>) {
        co_return std::get<0>(std::move(outcome.payload_));
    }
}

template <typename result_type, typename fn_type>
[[nodiscard]] task<result_type> run_local_call_on(worker_ref caller, fn_type fn, operation_options options) {
    if (!caller.is_current()) {
        throw std::logic_error("worker call must be awaited on its caller worker");
    }
    options.timeout_ = operation_deadline(options.timeout_).timeout();
    require_active_call(options);
    if (!caller.accepting()) {
        throw std::system_error(std::make_error_code(std::errc::operation_canceled), "caller worker is stopping");
    }
    using traits = remote_task_traits<std::invoke_result_t<fn_type&>>;
    if constexpr (traits::is_task) {
        if constexpr (std::is_void_v<result_type>) {
            co_await std::invoke(fn);
        } else {
            co_return co_await std::invoke(fn);
        }
    } else {
        if constexpr (std::is_void_v<result_type>) {
            std::invoke(fn);
        } else {
            co_return std::invoke(fn);
        }
    }
}

}  // namespace detail

// Runs every task concurrently on `worker_value` and waits for all to finish.
// Rethrows the first child failure after joining every sibling.
template <typename... value_types>
    requires(sizeof...(value_types) > 0)
[[nodiscard]] auto when_all(worker_ref worker_value, task<value_types>... tasks)
    -> task<std::conditional_t<(std::is_void_v<value_types> && ...), void, std::tuple<detail::combinator_slot_t<value_types>...>>> {
    if (!worker_value.is_current()) {
        throw std::logic_error("when_all must run on its bound worker");
    }
    constexpr bool all_void = (std::is_void_v<value_types> && ...);
    std::tuple<std::optional<detail::combinator_slot_t<value_types>>...> slots;
    task_group group(worker_value);
    std::exception_ptr spawn_failure;
    try {
        [&]<std::size_t... indices>(std::index_sequence<indices...>) {
            (group.spawn(detail::capture_task_result(std::move(tasks), std::get<indices>(slots))), ...);
        }(std::index_sequence_for<value_types...>{});
    } catch (...) {
        spawn_failure = std::current_exception();
        group.request_stop();
    }
    try {
        co_await group.join();
    } catch (...) {
        if (!spawn_failure) {
            throw;
        }
        report_unhandled_failure("when_all join", std::current_exception());
    }
    if (spawn_failure) {
        std::rethrow_exception(spawn_failure);
    }
    if constexpr (!all_void) {
        co_return [&]<std::size_t... indices>(std::index_sequence<indices...>) {
            return std::tuple<detail::combinator_slot_t<value_types>...>(std::move(*std::get<indices>(slots))...);
        }(std::index_sequence_for<value_types...>{});
    }
}

// Races factories taking `(stop_token)` concurrently on `worker_value`. As soon
// as the first child completes (with a value or exception), requests stop on
// the shared stop_source and joins every sibling before returning the winner.
template <typename... factory_types>
    requires(sizeof...(factory_types) > 0) && (std::invocable<factory_types&, stop_token> && ...)
[[nodiscard]] auto when_any(worker_ref worker_value, factory_types... factories)
    -> task<std::variant<detail::combinator_slot_t<typename std::invoke_result_t<factory_types&, stop_token>::value_type>...>> {
    if (!worker_value.is_current()) {
        throw std::logic_error("when_any must run on its bound worker");
    }
    using result_variant = std::variant<detail::combinator_slot_t<typename std::invoke_result_t<factory_types&, stop_token>::value_type>...>;
    std::optional<result_variant> winner;
    std::exception_ptr failure;
    task_group group(worker_value);
    try {
        [&]<std::size_t... indices>(std::index_sequence<indices...>) {
            (group.spawn(detail::race_child_task<indices>(factories, group, winner, failure)), ...);
        }(std::index_sequence_for<factory_types...>{});
    } catch (...) {
        auto spawn_failure = std::current_exception();
        if (!winner && !failure) {
            failure = std::move(spawn_failure);
        } else {
            report_unhandled_failure("when_any spawn", std::move(spawn_failure));
        }
        group.request_stop();
    }
    try {
        co_await group.join();
    } catch (...) {
        if (!winner && !failure) {
            throw;
        }
        report_unhandled_failure("when_any join", std::current_exception());
    }
    if (failure) {
        std::rethrow_exception(failure);
    }
    co_return std::move(*winner);
}

// Executes `fn()` on `target` (either a plain callable or a `task<T>` factory)
// and delivers its result or exception back to `caller`. If `caller` and
// `target` are the same worker, runs directly without hopping queues.
// An expired/cancelled call cannot start new work. After start, cancellation
// bounds the caller's wait; the target retains the callable until completion.
template <typename fn_type>
    requires std::invocable<fn_type&>
[[nodiscard]] auto call_on(worker_ref caller, worker_ref target, fn_type fn, operation_options options = {})
    -> task<typename detail::remote_task_traits<std::invoke_result_t<fn_type&>>::value_type> {
    using traits = detail::remote_task_traits<std::invoke_result_t<fn_type&>>;
    using value_type = typename traits::value_type;
    if (!caller.valid()) {
        throw std::invalid_argument("call_on requires a valid caller worker");
    }
    if (!target.valid()) {
        throw std::invalid_argument("call_on requires a valid target worker");
    }
    if (detail::is_null_callable(fn)) {
        throw std::invalid_argument("call_on requires a callable");
    }
    if (caller.id() == target.id() && (!traits::is_task || (!options.timeout_.has_value() && !options.stop_token_.stoppable()))) {
        return detail::run_local_call_on<value_type>(std::move(caller), std::move(fn), std::move(options));
    }
    return detail::dispatch_worker_call<value_type>(std::move(caller), std::move(options), [target = std::move(target), fn = std::move(fn)](auto reply, operation_options bounds) mutable {
        auto run = [target, fn = std::move(fn), reply = std::move(reply), bounds = std::move(bounds)]() mutable {
            if constexpr (traits::is_task) {
                detail::root_task_state<void>::launch_worker_task(target,
                    detail::run_remote_target_task<value_type>(std::move(fn), std::move(reply), std::move(bounds)),
                    [](std::exception_ptr failure) noexcept {
                    if (failure) {
                        report_unhandled_failure("call_on target task", std::move(failure));
                    }
                });
            } else {
                detail::remote_call_outcome<value_type> outcome;
                try {
                    detail::require_active_call(bounds);
                    if constexpr (std::is_void_v<value_type>) {
                        std::invoke(fn);
                        outcome.payload_.template emplace<0>();
                    } else {
                        outcome.payload_.template emplace<0>(std::invoke(fn));
                    }
                } catch (...) {
                    outcome.payload_.template emplace<1>(std::current_exception());
                }
                (void)std::move(reply).send(std::move(outcome));
            }
        };
        if (target.is_current()) {
            run();
            return post_status::accepted;
        }
        return target.post(std::move(run)).status();
    });
}

// Runs one coroutine on a temporary single-worker worker_pool and blocks the
// calling thread until completion, then cleanly joins the pool.
template <typename fn_type>
    requires std::invocable<fn_type&, worker_ref>
[[nodiscard]] auto sync_wait(fn_type&& fn, worker_pool_options options = {}) -> typename std::invoke_result_t<fn_type&, worker_ref>::value_type {
    using result_type = typename std::invoke_result_t<fn_type&, worker_ref>::value_type;
    if (worker_ref::current().valid()) {
        throw std::logic_error("sync_wait cannot block a worker thread");
    }
    if (options.worker_count_ == 0) {
        options.worker_count_ = 1;
    }
    worker_pool pool(std::move(options));
    pool.start();
    const auto worker = pool.worker(0);
    std::exception_ptr failure;
    std::optional<detail::combinator_slot_t<result_type>> value;
    try {
        auto submitted = worker.submit(fn(worker));
        if (!submitted.ok()) {
            throw std::runtime_error("sync_wait failed to submit task to temporary worker pool");
        }
        auto root = std::move(submitted).take_value();
        if constexpr (std::is_void_v<result_type>) {
            std::move(root).take_value();
        } else {
            value.emplace(std::move(root).take_value());
        }
    } catch (...) {
        failure = std::current_exception();
    }
    try {
        pool.join();
    } catch (...) {
        if (!failure) {
            throw;
        }
        report_unhandled_failure("sync_wait pool join", std::current_exception());
    }
    if (failure) {
        std::rethrow_exception(failure);
    }
    if constexpr (!std::is_void_v<result_type>) {
        return std::move(*value);
    }
}

template <typename t_type>
[[nodiscard]] t_type sync_wait(task<t_type>&& task_value, worker_pool_options options = {}) {
    if (worker_ref::current().valid()) {
        throw std::logic_error("sync_wait cannot block a worker thread");
    }
    return sync_wait(
        [task_value = std::move(task_value)](worker_ref) mutable -> task<t_type> {
        return std::move(task_value);
    },
        std::move(options));
}

}  // namespace ruvia
