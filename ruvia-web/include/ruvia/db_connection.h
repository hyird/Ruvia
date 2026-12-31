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
#include "ruvia/worker_ref.h"

namespace ruvia {

class db_connection;

template <typename fn_type>
concept db_connection_callback =
    std::move_constructible<fn_type> &&
    std::invocable<fn_type&, db_connection&> &&
    detail::db_task_result_traits<std::invoke_result_t<fn_type&, db_connection&>>::is_task;

template <db_connection_callback fn_type>
using db_connection_result_t = typename detail::db_task_result_traits<std::invoke_result_t<fn_type&, db_connection&>>::value_type;

namespace detail {
struct pg_connection_access;
}

// A lightweight copyable handle to a dedicated non-transactional SQL
// connection pinning one Worker-local DB pool slot without starting a
// transaction. Useful for session-scoped operations such as PostgreSQL
// session advisory locks, MariaDB GET_LOCK, temporary tables, or session-level
// SET parameters.
//
// Only db_executor::in_connection() owns the lease. All copies and derived
// option handles expire on callback exit, and the physical connection is
// closed before the slot is returned to the pool.
//
// Like db_transaction, a dedicated connection pins a pool slot for its
// duration and MUST NOT await external remote network I/O or re-enter the
// same-alias outer db_executor.
class db_connection final : public db_command_set<db_connection> {
public:
    db_connection(const db_connection&) noexcept = default;
    db_connection& operator=(const db_connection&) = delete;
    db_connection(db_connection&&) noexcept = default;
    db_connection& operator=(db_connection&&) = delete;
    ~db_connection() = default;

    [[nodiscard]] bool active() const noexcept;
    [[nodiscard]] db_driver driver() const;
    [[nodiscard]] const worker_ref& worker() const& RUVIA_LIFETIMEBOUND;
    const worker_ref& worker() const&& = delete;
    [[nodiscard]] db_statement_policy statement_policy() const noexcept {
        return statement_policy_;
    }

    [[nodiscard]] db_connection with_options(operation_options options) const;
    [[nodiscard]] db_connection with_statement_policy(db_statement_policy policy) const;
    [[nodiscard]] db_pipeline pipeline() const;

    template <typename entity_type>
    [[nodiscard]] db_repository<entity_type> repository() const;

private:
    friend class db_executor;
    friend class db_command_set<db_connection>;
    friend class detail::db_statement_runner;
    friend struct detail::pg_connection_access;

    using state_type = detail::db_transaction_state;

    db_connection(const std::shared_ptr<state_type>& state, operation_options options, db_statement_policy policy) noexcept;
    [[nodiscard]] std::shared_ptr<state_type> lock_state() const;

    std::weak_ptr<state_type> state_;
    operation_options options_;
    db_statement_policy statement_policy_{db_statement_policy::cached};
};

}  // namespace ruvia

#endif  // RUVIA_ENABLE_DATABASE
