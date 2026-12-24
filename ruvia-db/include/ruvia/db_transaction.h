#pragma once

#ifdef RUVIA_ENABLE_DATABASE

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include "ruvia/capability_scope.h"
#include "ruvia/db_command_set.h"
#include "ruvia/db_config.h"
#include "ruvia/db_pipeline.h"
#include "ruvia/function_ref.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"

namespace ruvia {

template <typename entity_type, typename executor_type = db_executor>
class db_repository;

namespace detail {
template <typename t_type>
struct db_task_result_traits {
    static constexpr bool is_task = false;
};

template <typename result_type>
struct db_task_result_traits<task<result_type>> {
    static constexpr bool is_task = true;
    using value_type = result_type;
};
}  // namespace detail

template <typename fn_type>
concept db_savepoint_callback =
    std::move_constructible<fn_type> &&
    std::invocable<fn_type&> &&
    detail::db_task_result_traits<std::invoke_result_t<fn_type&>>::is_task;

template <db_savepoint_callback fn_type>
using db_savepoint_result_t = typename detail::db_task_result_traits<std::invoke_result_t<fn_type&>>::value_type;

template <typename fn_type>
concept db_transaction_callback =
    std::move_constructible<fn_type> &&
    std::invocable<fn_type&, db_transaction&> &&
    detail::db_task_result_traits<std::invoke_result_t<fn_type&, db_transaction&>>::is_task;

template <db_transaction_callback fn_type>
using db_transaction_result_t = typename detail::db_task_result_traits<std::invoke_result_t<fn_type&, db_transaction&>>::value_type;

// Statement and completion operations are lazy. Inputs are owned before the
// entry returns, so cold operations may be prepared while a statement runs.
// Only starting overlapping operations throws std::logic_error; that rejected
// operation does not abort the statement already holding the transaction.
//
// The transaction holds its connection under db_config::transaction_timeout_,
// counted from in_transaction() holding the connection, including the time
// between operations. Each operation runs under the earlier of its own
// deadline and the remaining transaction time. Once that has passed while no
// operation runs, the connection is closed, so the server rolls back and
// releases the transaction's locks; the next operation (commit() and
// rollback() included) fails with backend_error_code::timeout and ends the
// transaction.
//
// Because an open transaction exclusively pins a Worker-local DB pool slot,
// transaction callbacks MUST NOT await external remote network I/O (HTTP,
// Redis, RPC) or re-enter the same-alias outer db_executor. Transactions have
// no result-cache policy; write invalidation (including implicit MariaDB DDL
// commits) runs only after the DB pool slot has been released or closed.
class db_transaction final : public db_command_set<db_transaction> {
public:
    db_transaction(const db_transaction&) = delete;
    db_transaction& operator=(const db_transaction&) = delete;
    // Operations borrow the address-stable state owned by this object, so a
    // move transfers the state without invalidating a cold or running frame.
    db_transaction(db_transaction&& other) noexcept;
    db_transaction& operator=(db_transaction&&) = delete;
    ~db_transaction();

    [[nodiscard]] bool active() const noexcept;

    // Views and builders follow moves. Only prepared operations borrow the lease.
    [[nodiscard]] db_transaction_operations with_options(operation_options options) &;
    [[nodiscard]] db_transaction_operations with_statement_policy(db_statement_policy policy) &;
    [[nodiscard]] db_pipeline pipeline(operation_options options = {}) &;

    template <typename entity_type>
    [[nodiscard]] db_repository<entity_type, db_transaction_operations> repository() &;

    [[nodiscard]] task<void> commit(operation_options options = {}) & RUVIA_LIFETIMEBOUND;
    [[nodiscard]] task<void> rollback(operation_options options = {}) & RUVIA_LIFETIMEBOUND;
    [[nodiscard]] task<void> savepoint(std::string_view name, operation_options options = {}) & RUVIA_LIFETIMEBOUND;
    [[nodiscard]] task<void> rollback_to_savepoint(std::string_view name, operation_options options = {}) & RUVIA_LIFETIMEBOUND;
    [[nodiscard]] task<void> release_savepoint(std::string_view name, operation_options options = {}) & RUVIA_LIFETIMEBOUND;

    // Runs `fn()` inside a named savepoint under a single deadline resolved at
    // entry. On failure, if the connection remains active, rollback and release
    // use the outer transaction's remaining budget and stop token, not any
    // enclosing savepoint's local options. The original failure is rethrown.
    template <db_savepoint_callback fn_type>
    [[nodiscard]] task<db_savepoint_result_t<fn_type>> in_savepoint(std::string_view name, fn_type fn, operation_options options = {}) & RUVIA_LIFETIMEBOUND {
        auto pending = prepare_savepoint(name);
        auto& scope = pending.scope();
        return scope.attach(run_in_savepoint<fn_type, db_savepoint_result_t<fn_type>>(std::move(pending), std::string(name), std::move(fn), std::move(options)));
    }

private:
    friend class db_executor;
    friend class db_command_set<db_transaction>;
    friend class db_transaction_operations;
    template <typename driver_type>
    friend class detail::db_pool;

    using state_type = detail::db_transaction_state;

    class savepoint_guard final {
    public:
        savepoint_guard(const savepoint_guard&) = delete;
        savepoint_guard& operator=(const savepoint_guard&) = delete;
        savepoint_guard(savepoint_guard&& other) noexcept :
            state_(std::exchange(other.state_, nullptr)) {}
        savepoint_guard& operator=(savepoint_guard&&) = delete;
        ~savepoint_guard();
        [[nodiscard]] capability_scope& scope() const;

    private:
        friend class db_transaction;
        explicit savepoint_guard(state_type& state) noexcept;
        state_type* state_;
    };

    db_transaction(detail::db_pool_ref_type client, std::size_t slot, operation_options options, detail::db_query_cache_state* cache, db_statement_policy default_policy = db_statement_policy::cached);
    [[nodiscard]] state_type& state() const;
    [[nodiscard]] savepoint_guard prepare_savepoint(std::string_view name);
    template <typename fn_type, typename result_type>
    static task<void> invoke_savepoint_callback(fn_type& fn, std::optional<result_type>& out) {
        out.emplace(co_await std::invoke(fn));
    }

    template <typename fn_type, typename result_type>
    struct savepoint_callback_invoker final {
        fn_type& fn_;
        std::optional<result_type>& out_;

        [[nodiscard]] task<void> operator()() const {
            return invoke_savepoint_callback<fn_type, result_type>(fn_, out_);
        }
    };

    template <typename fn_type>
    struct void_savepoint_callback_invoker final {
        fn_type& fn_;

        [[nodiscard]] task<void> operator()() const {
            return std::invoke(fn_);
        }
    };

    static task<void> execute_in_savepoint(
        savepoint_guard pending,
        std::string name,
        function_ref<task<void>()> callback,
        operation_options options);

    template <typename fn_type, typename result_type>
    static task<result_type> run_in_savepoint(savepoint_guard pending, std::string name, fn_type fn, operation_options options) {
        if constexpr (std::is_void_v<result_type>) {
            void_savepoint_callback_invoker<fn_type> invoker{.fn_ = fn};
            co_await execute_in_savepoint(std::move(pending), std::move(name), function_ref<task<void>()>(invoker), std::move(options));
        } else {
            std::optional<result_type> result;
            savepoint_callback_invoker<fn_type, result_type> invoker{.fn_ = fn, .out_ = result};
            co_await execute_in_savepoint(std::move(pending), std::move(name), function_ref<task<void>()>(invoker), std::move(options));
            co_return std::move(*result);
        }
    }
    void reset() noexcept;
    void bind_capability_scope(capability_scope& scope, request_io_metrics* io_metrics, std::unique_ptr<const linked_operation_options> request_link, stop_token request_stop);

    // Only the owner keeps this state alive. Views and queued batches hold weak references.
    std::shared_ptr<state_type> state_;
    db_statement_policy statement_policy_{db_statement_policy::cached};
};

// A copyable option snapshot, not an operation or a lease. Expiry is checked
// synchronously before each command creates its own cold operation guard.
class db_transaction_operations final : public db_command_set<db_transaction_operations> {
public:
    db_transaction_operations(const db_transaction_operations&) noexcept = default;
    db_transaction_operations& operator=(const db_transaction_operations&) = delete;
    [[nodiscard]] db_transaction_operations with_options(operation_options options) const;
    [[nodiscard]] db_transaction_operations with_statement_policy(db_statement_policy policy) const;
    [[nodiscard]] db_pipeline pipeline(operation_options options = {}) const;
    template <typename entity_type>
    [[nodiscard]] db_repository<entity_type, db_transaction_operations> repository() const;

private:
    friend class db_transaction;
    friend class db_command_set<db_transaction_operations>;
    friend class db_statement_runner;
    friend class pg_transaction;

    db_transaction_operations(const std::shared_ptr<detail::db_transaction_state>& state, operation_options options, db_statement_policy policy) noexcept;
    [[nodiscard]] std::shared_ptr<detail::db_transaction_state> lock_state() const;

    std::weak_ptr<detail::db_transaction_state> state_;
    operation_options options_;
    db_statement_policy statement_policy_;
};

}  // namespace ruvia

#endif  // RUVIA_ENABLE_DATABASE
