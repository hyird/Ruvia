#pragma once

#ifdef RUVIA_ENABLE_DATABASE

#include <concepts>
#include <functional>
#include <memory>
#include <type_traits>
#include <utility>

#include "ruvia/db_command_set.h"
#include "ruvia/db_config.h"
#include "ruvia/db_pipeline.h"
#include "ruvia/db_transaction.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/operation_options.h"
#include "ruvia/task.h"

namespace ruvia {

class db_session;
class db_session_operations;

template <typename fn_type>
concept db_session_callback =
    std::move_constructible<fn_type> &&
    std::invocable<fn_type&, db_session&> &&
    detail::db_task_result_traits<std::invoke_result_t<fn_type&, db_session&>>::is_task;

template <db_session_callback fn_type>
using db_session_result_t = typename detail::db_task_result_traits<std::invoke_result_t<fn_type&, db_session&>>::value_type;

// A dedicated non-transactional SQL session pinning one Worker-local DB pool
// slot without starting a transaction. Useful for session-scoped operations
// such as PostgreSQL session advisory locks, MariaDB GET_LOCK, temporary
// tables, or session-level SET parameters.
//
// Only the executor owns the lease. This non-movable callback borrow, all
// derived views and any unstarted operations expire at callback exit. The
// physical connection is closed before the slot is returned to the pool.
//
// Like db_transaction, a session pins a pool slot for its duration and MUST
// NOT await external remote network I/O or re-enter the same-alias outer
// db_executor.
class db_session final : public db_command_set<db_session> {
public:
    db_session(const db_session&) = delete;
    db_session& operator=(const db_session&) = delete;
    db_session(db_session&&) = delete;
    db_session& operator=(db_session&&) = delete;
    ~db_session() = default;

    [[nodiscard]] bool active() const noexcept;

    [[nodiscard]] db_session_operations with_options(operation_options options) &;
    [[nodiscard]] db_session_operations with_statement_policy(db_statement_policy policy) &;
    [[nodiscard]] db_pipeline pipeline(operation_options options = {}) &;

    template <typename entity_type>
    [[nodiscard]] db_repository<entity_type, db_session_operations> repository() &;

private:
    friend class db_executor;
    friend class db_command_set<db_session>;

    using state_type = detail::db_transaction_state;

    db_session(const std::shared_ptr<state_type>& state RUVIA_LIFETIMEBOUND, db_statement_policy policy) noexcept;
    [[nodiscard]] state_type& state() const;

    const std::shared_ptr<state_type>& state_;
    db_statement_policy statement_policy_{db_statement_policy::cached};
};

// Copyable option snapshot borrowing a live db_session.
class db_session_operations final : public db_command_set<db_session_operations> {
public:
    db_session_operations(const db_session_operations&) noexcept = default;
    db_session_operations& operator=(const db_session_operations&) = delete;

    [[nodiscard]] db_session_operations with_options(operation_options options) const;
    [[nodiscard]] db_session_operations with_statement_policy(db_statement_policy policy) const;
    [[nodiscard]] db_pipeline pipeline(operation_options options = {}) const;

    template <typename entity_type>
    [[nodiscard]] db_repository<entity_type, db_session_operations> repository() const;

private:
    friend class db_session;
    friend class db_command_set<db_session_operations>;
    friend class db_statement_runner;
    friend class pg_session;

    db_session_operations(const std::shared_ptr<detail::db_transaction_state>& state, operation_options options, db_statement_policy policy) noexcept;
    [[nodiscard]] std::shared_ptr<detail::db_transaction_state> lock_state() const;

    std::weak_ptr<detail::db_transaction_state> state_;
    operation_options options_;
    db_statement_policy statement_policy_;
};

}  // namespace ruvia

#endif  // RUVIA_ENABLE_DATABASE
