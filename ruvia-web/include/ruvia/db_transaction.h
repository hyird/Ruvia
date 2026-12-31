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
#include "ruvia/worker_ref.h"

namespace ruvia {

template <typename entity_type>
class db_repository;

namespace detail {
struct pg_transaction_access;

template <typename t_type>
struct db_task_result_traits {
    static constexpr bool is_task = false;
};

template <typename result_type>
struct db_task_result_traits<task<result_type>> {
    static constexpr bool is_task = true;
    using value_type = result_type;
};

// Lives beside fn in the outer coroutine frame until the transaction or
// savepoint has finished. A failed commit may replay a completed callback.
template <typename result_type, typename fn_type, typename... args_type>
struct db_callback_result final {
    fn_type& fn_;
    std::optional<result_type> result_{};

    [[nodiscard]] task<void> operator()(args_type&... args) {
        result_.reset();
        result_.emplace(co_await std::invoke(fn_, args...));
    }
};

template <typename fn_type, typename... args_type>
struct db_callback_result<void, fn_type, args_type...> final {
    fn_type& fn_;

    [[nodiscard]] task<void> operator()(args_type&... args) const {
        return std::invoke(fn_, args...);
    }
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

// Lightweight copyable handle to a live transaction owned by
// db_executor::in_transaction(). All copies and derived option handles expire
// automatically when the transaction commits, rolls back, or leaves the
// callback.
//
// Statement and completion operations are lazy. Inputs are owned before the
// entry returns, so cold operations may be prepared while a statement runs.
// Only starting overlapping operations throws std::logic_error; that rejected
// operation does not abort the statement already holding the transaction.
//
// The transaction holds its connection under db_config::transaction_timeout_,
// counted from in_transaction() holding the connection, including the time
// between operations. Each operation runs under the earlier of its own
// deadline and the remaining transaction time.
//
// Because an open transaction exclusively pins a Worker-local DB pool slot,
// transaction callbacks MUST NOT await external remote network I/O (HTTP,
// Redis, RPC) or re-enter the same-alias outer db_executor. Transactions have
// no result-cache policy; write invalidation (including implicit MariaDB DDL
// commits) runs only after the DB pool slot has been released or closed.
class db_transaction final : public db_command_set<db_transaction> {
public:
    db_transaction(const db_transaction&) noexcept = default;
    db_transaction& operator=(const db_transaction&) = delete;
    db_transaction(db_transaction&&) noexcept = default;
    db_transaction& operator=(db_transaction&&) = delete;
    ~db_transaction() = default;

    [[nodiscard]] bool active() const noexcept;
    [[nodiscard]] db_driver driver() const;
    [[nodiscard]] const worker_ref& worker() const& RUVIA_LIFETIMEBOUND;
    const worker_ref& worker() const&& = delete;
    [[nodiscard]] db_statement_policy statement_policy() const noexcept {
        return statement_policy_;
    }

    [[nodiscard]] db_transaction with_options(operation_options options) const;
    [[nodiscard]] db_transaction with_statement_policy(db_statement_policy policy) const;
    [[nodiscard]] db_pipeline pipeline() const;

    template <typename entity_type>
    [[nodiscard]] db_repository<entity_type> repository() const;

    [[nodiscard]] task<void> commit(operation_options options = {}) const;
    [[nodiscard]] task<void> rollback(operation_options options = {}) const;
    [[nodiscard]] task<void> savepoint(std::string_view name, operation_options options = {}) const;
    [[nodiscard]] task<void> rollback_to_savepoint(std::string_view name, operation_options options = {}) const;
    [[nodiscard]] task<void> release_savepoint(std::string_view name, operation_options options = {}) const;

    // Runs `fn()` inside a named savepoint under a single deadline resolved at
    // entry. On failure, if the connection remains active, rollback and release
    // use the outer transaction's remaining budget and stop token, not any
    // enclosing savepoint's local options. The original failure is rethrown.
    template <db_savepoint_callback fn_type>
    [[nodiscard]] task<db_savepoint_result_t<fn_type>> in_savepoint(std::string_view name, fn_type fn, operation_options options = {}) const {
        auto effective = override_operation_options(options_, std::move(options));
        auto pending = prepare_savepoint(name);
        auto& scope = pending.scope();
        return scope.attach(run_in_savepoint<fn_type, db_savepoint_result_t<fn_type>>(std::move(pending), std::string(name), std::move(fn), std::move(effective)));
    }

private:
    friend class db_executor;
    friend class db_command_set<db_transaction>;
    friend class detail::db_statement_runner;
    friend struct detail::pg_transaction_access;

    using state_type = detail::db_transaction_state;

    class savepoint_guard final {
    public:
        savepoint_guard(const savepoint_guard&) = delete;
        savepoint_guard& operator=(const savepoint_guard&) = delete;
        savepoint_guard(savepoint_guard&& other) noexcept :
            state_(std::move(other.state_)) {}
        savepoint_guard& operator=(savepoint_guard&&) = delete;
        ~savepoint_guard();
        [[nodiscard]] capability_scope& scope() const;

    private:
        friend class db_transaction;
        explicit savepoint_guard(std::shared_ptr<state_type> state) noexcept;
        std::shared_ptr<state_type> state_;
    };

    db_transaction(const std::shared_ptr<state_type>& state, operation_options options, db_statement_policy policy) noexcept;
    [[nodiscard]] std::shared_ptr<state_type> lock_state() const;
    [[nodiscard]] savepoint_guard prepare_savepoint(std::string_view name) const;
    static task<void> execute_in_savepoint(
        savepoint_guard pending,
        std::string name,
        function_ref<task<void>()> callback,
        operation_options options);

    template <typename fn_type, typename result_type>
    static task<result_type> run_in_savepoint(savepoint_guard pending, std::string name, fn_type fn, operation_options options) {
        detail::db_callback_result<result_type, fn_type> callback{fn};
        co_await execute_in_savepoint(std::move(pending), std::move(name), callback, std::move(options));
        if constexpr (!std::is_void_v<result_type>) {
            co_return std::move(*callback.result_);
        }
    }

    std::weak_ptr<state_type> state_;
    operation_options options_;
    db_statement_policy statement_policy_{db_statement_policy::cached};
};

}  // namespace ruvia

#endif  // RUVIA_ENABLE_DATABASE
