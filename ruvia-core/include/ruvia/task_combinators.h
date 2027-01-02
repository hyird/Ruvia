#pragma once

#include <concepts>
#include <coroutine>
#include <cstddef>
#include <exception>
#include <functional>
#include <optional>
#include <stdexcept>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>

#include "ruvia/delivery_result.h"
#include "ruvia/detail/worker_call.h"
#include "ruvia/detail/worker_task.h"
#include "ruvia/failure_report.h"
#include "ruvia/move_only_function.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_pool.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"

namespace ruvia {

namespace detail {

// An unbound awaitable can complete a child on a foreign thread. Return to
// the owner before touching worker-local state or resuming the caller.
struct return_to_owner_worker final {
    const worker_ref& worker_;

    [[nodiscard]] bool await_ready() const noexcept {
        return worker_.is_current();
    }
    void await_suspend(std::coroutine_handle<> continuation) const noexcept {
        const auto worker = worker_;
        worker.defer_resume(continuation);
    }
    void await_resume() const noexcept {}
};

}  // namespace detail

// Runs `body(group)` inside a local task_group. If `body` throws, invokes
// `on_error()`, requests group stop and joins all spawned children before
// rethrowing the original failure. Secondary failures go to the failure sink.
template <typename body_type, typename on_error_type>
    requires std::invocable<body_type&, task_group&> && std::same_as<std::invoke_result_t<body_type&, task_group&>, task<void>> && std::invocable<on_error_type&>
[[nodiscard]] task<void> run_task_group(worker_ref worker_value, body_type body, on_error_type on_error) {
    if (!worker_value.is_current()) {
        throw std::logic_error("run_task_group must run on its bound worker");
    }
    if (detail::is_null_callable(body) || detail::is_null_callable(on_error)) {
        throw std::invalid_argument("run_task_group requires a body and an error handler");
    }
    task_group group(worker_value);
    std::exception_ptr failure;
    try {
        co_await std::invoke(body, group);
    } catch (...) {
        failure = std::current_exception();
    }
    co_await detail::return_to_owner_worker{worker_value};
    if (failure) {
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

template <typename variant_type>
struct race_result final {
    const worker_ref& worker_;
    std::optional<variant_type> winner_{};
    std::exception_ptr failure_{};
    bool claimed_{false};

    template <std::size_t index, typename... args_type>
    void publish(task_group& group, args_type&&... args) noexcept {
        // Moving the result can synchronously resume another child. Claim
        // before entering user code, but publish stop only after construction.
        if (std::exchange(claimed_, true)) {
            return;
        }
        try {
            winner_.emplace(std::in_place_index<index>, std::forward<args_type>(args)...);
        } catch (...) {
            failure_ = std::current_exception();
        }
        group.request_stop();
    }
};

template <std::size_t index, typename variant_type, typename factory_type>
[[nodiscard]] task<void> race_child_task(factory_type& factory, task_group& group, race_result<variant_type>& result) {
    std::exception_ptr child_failure;
    try {
        auto token = group.token();
        auto child = std::invoke(factory, std::move(token));
        if constexpr (std::is_void_v<typename decltype(child)::value_type>) {
            co_await std::move(child);
            co_await return_to_owner_worker{result.worker_};
            result.template publish<index>(group);
        } else {
            auto value = co_await std::move(child);
            co_await return_to_owner_worker{result.worker_};
            result.template publish<index>(group, std::move(value));
        }
        co_return;
    } catch (...) {
        child_failure = std::current_exception();
    }
    co_await return_to_owner_worker{result.worker_};
    if (std::exchange(result.claimed_, true)) {
        if (!is_cancellation_error(child_failure) && (!result.failure_ || !equivalent_failures(child_failure, result.failure_))) {
            report_unhandled_failure("when_any cancelled child", std::move(child_failure));
        }
        co_return;
    }
    result.failure_ = std::move(child_failure);
    group.request_stop();
}

// Synchronous targets run in the admitted turn without a coroutine frame.
template <typename result_type, typename fn_type>
void run_remote_target(fn_type& fn, typename worker_call_reply<result_type>::sender reply) {
    if (reply.expired()) {
        return;
    }
    try {
        if constexpr (std::is_void_v<result_type>) {
            std::invoke(fn);
            reply.emplace(std::in_place_index<0>);
        } else {
            reply.emplace(std::in_place_index<0>, std::invoke(fn));
        }
    } catch (...) {
        reply.emplace(std::in_place_index<1>, std::current_exception());
    }
}

template <typename result_type, typename fn_type>
[[nodiscard]] task<result_type> run_local_call_on(worker_ref caller, fn_type fn, operation_options options) {
    wait_bounds bounds(std::move(caller), std::move(options));
    bounds.start(worker_call_affinity);
    require_active_call(bounds);
    if constexpr (remote_task_traits<std::invoke_result_t<fn_type&>>::is_task) {
        std::exception_ptr failure;
        try {
            if constexpr (std::is_void_v<result_type>) {
                co_await std::invoke(fn);
                co_await return_to_owner_worker{bounds.worker()};
                co_return;
            } else {
                auto value = co_await std::invoke(fn);
                co_await return_to_owner_worker{bounds.worker()};
                co_return value;
            }
        } catch (...) {
            failure = std::current_exception();
        }
        co_await return_to_owner_worker{bounds.worker()};
        std::rethrow_exception(failure);
    } else {
        co_return std::invoke(fn);
    }
}

template <typename... value_types>
[[nodiscard]] auto run_when_all(worker_ref worker_value, task<value_types>... tasks)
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

}  // namespace detail

// Runs every task concurrently on `worker_value` and waits for all to finish.
// Rethrows the first child failure after joining every sibling. Reject foreign
// scoped frames before transferring ownership of any input into the cold task.
template <typename... value_types>
    requires(sizeof...(value_types) > 0)
[[nodiscard]] auto when_all(worker_ref worker_value, task<value_types>&&... tasks) {
    (detail::task_start_access::check_worker(tasks, &worker_value), ...);
    return detail::run_when_all(std::move(worker_value), std::move(tasks)...);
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
    if ((detail::is_null_callable(factories) || ...)) {
        throw std::invalid_argument("when_any requires callable factories");
    }
    using result_variant = std::variant<detail::combinator_slot_t<typename std::invoke_result_t<factory_types&, stop_token>::value_type>...>;
    detail::race_result<result_variant> result{worker_value};
    task_group group(worker_value);
    try {
        [&]<std::size_t... indices>(std::index_sequence<indices...>) {
            (group.spawn(detail::race_child_task<indices>(factories, group, result)), ...);
        }(std::index_sequence_for<factory_types...>{});
    } catch (...) {
        auto spawn_failure = std::current_exception();
        if (!std::exchange(result.claimed_, true)) {
            result.failure_ = std::move(spawn_failure);
        } else {
            report_unhandled_failure("when_any spawn", std::move(spawn_failure));
        }
        group.request_stop();
    }
    try {
        co_await group.join();
    } catch (...) {
        if (!result.claimed_) {
            throw;
        }
        report_unhandled_failure("when_any join", std::current_exception());
    }
    if (result.failure_) {
        std::rethrow_exception(result.failure_);
    }
    co_return std::move(*result.winner_);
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
    // Even a synchronous target can cross a deadline or request stop before
    // returning. Bounded calls commit through the same reply on either worker.
    if (caller.id() == target.id() && !options.timeout_ && !options.stop_token_.stoppable()) {
        return detail::run_local_call_on<value_type>(std::move(caller), std::move(fn), std::move(options));
    }
    return detail::dispatch_worker_call<value_type>(std::move(caller), std::move(options), [target = std::move(target), fn = std::move(fn)](auto& prepare_reply) mutable {
        auto prepare = [&target, &fn, &prepare_reply] {
            auto reply = prepare_reply();
            if constexpr (traits::is_task) {
                auto task_value = detail::run_remote_target_task<value_type>(std::move(fn), std::move(reply));
                detail::worker_task execution(std::move(task_value), [](std::exception_ptr failure) noexcept {
                    if (failure) {
                        report_unhandled_failure("call_on target task", std::move(failure));
                    }
                });
                return [target, execution = std::move(execution)]() mutable {
                    if (target.accepting()) {
                        std::move(execution).start(std::move(target));
                    }
                };
            } else {
                return [target, fn = std::move(fn), reply = std::move(reply)]() mutable {
                    if (target.accepting()) {
                        detail::run_remote_target<value_type>(fn, std::move(reply));
                    }
                };
            }
        };
        if (target.is_current()) {
            prepare()();
            return post_status::accepted;
        }
        return target.post_factory(prepare);
    });
}

namespace detail {

inline void require_sync_wait_thread() {
    if (current_worker_dispatcher()) {
        throw std::logic_error("sync_wait cannot block a worker thread");
    }
}

template <typename fn_type>
[[nodiscard]] auto run_sync_wait(fn_type& fn, worker_pool_options options) -> typename std::invoke_result_t<fn_type&, worker_ref>::value_type {
    using result_type = typename std::invoke_result_t<fn_type&, worker_ref>::value_type;
    if (options.worker_count_ == 0) {
        options.worker_count_ = 1;
    }
    worker_pool pool(std::move(options));
    pool.start();
    const auto worker = pool.worker(0);
    // A coroutine factory may borrow its worker_ref&& until completion, or
    // consume it immediately. Keep the argument alive and submission independent.
    auto argument = worker;
    std::exception_ptr failure;
    std::optional<detail::combinator_slot_t<result_type>> value;
    try {
        auto submitted = worker.submit(std::invoke(fn, std::move(argument)));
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

}  // namespace detail

// Runs one coroutine on a temporary single-worker worker_pool and blocks the
// calling thread until completion, then cleanly joins the pool.
template <typename fn_type>
    requires std::invocable<fn_type&, worker_ref>
[[nodiscard]] auto sync_wait(fn_type&& fn, worker_pool_options options = {}) -> typename std::invoke_result_t<fn_type&, worker_ref>::value_type {
    detail::require_sync_wait_thread();
    if (detail::is_null_callable(fn)) {
        throw std::invalid_argument("sync_wait requires a callable factory");
    }
    return detail::run_sync_wait(fn, std::move(options));
}

template <typename t_type>
[[nodiscard]] t_type sync_wait(task<t_type>&& task_value, worker_pool_options options = {}) {
    // Reject a live scoped frame before transferring ownership off its worker.
    detail::require_sync_wait_thread();
    detail::task_start_access::check_worker(task_value);
    // Pool startup can reenter the caller before the factory is invoked.
    auto take = [owned = std::move(task_value)](worker_ref) mutable {
        return std::move(owned);
    };
    return detail::run_sync_wait(take, std::move(options));
}

}  // namespace ruvia
