#pragma once

#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ruvia/capability_scope.h"
#include "ruvia/db_config.h"
#include "ruvia/db_result.h"
#include "ruvia/operation_abort.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/value_or_task.h"
#include "sql/execution/db_connection_lease.h"
#include "sql/query/db_query_plan.h"
#include "sql/transaction/db_operation_state.h"

namespace ruvia::detail {

class db_transaction_state final {
public:
    enum class savepoint_op : std::uint8_t {
        none,
        create,
        rollback_to,
        release,
    };

    // Direct identifier commands validate caller input; savepoint internals
    // reuse the owned name and recovery bypasses the local deadline.
    enum class statement_context : std::uint8_t {
        direct,
        scoped,
        savepoint_recovery,
    };

    struct lease_type final {
        lease_type(db_connection_lease connection, operation_options options, detail::db_query_cache_state* cache, bool session_mode) noexcept :
            connection_(std::move(connection)),
            options_(std::move(options)),
            cache_(cache),
            session_mode_(session_mode) {}

        db_connection_lease connection_;
        operation_options options_;
        std::vector<std::string> savepoints_{};
        detail::db_write_set writes_;
        detail::db_write_set committed_writes_{};
        detail::db_query_cache_state* cache_{nullptr};
        bool session_mode_{false};
    };

    using operation_state_type = db_operation_state<lease_type>;
    using operation_guard_type = db_operation_guard<lease_type>;

    struct savepoint_scope_options final {
        const savepoint_scope_options* parent_{nullptr};
        std::optional<operation_timeout> timeout_{};
        stop_token stop_token_{};
    };

    explicit db_transaction_state(lease_type lease) noexcept :
        operation_(std::move(lease)) {}

    void reset() noexcept;
    void require_active() const;
    [[nodiscard]] db_driver query_driver() const;
    [[nodiscard]] const worker_ref& worker() const;
    [[nodiscard]] task<db_rows> start_query(prepared_db_statement statement, db_statement_policy policy, operation_options options = {});
    [[nodiscard]] task<db_exec_result> start_execute(prepared_db_statement statement, db_statement_policy policy, operation_options options = {});
    [[nodiscard]] task<db_rows> query_task(const db_query& query, db_statement_policy policy, operation_options options = {});
    [[nodiscard]] task<std::pair<db_rows, std::uint64_t>> query_and_count_task(const db_query& query, const db_query& count, db_statement_policy policy, operation_options options = {});
    template <bool commit_lease>
    [[nodiscard]] task<void> start_finish(operation_options options);
    void cancel_idle_session() noexcept;
    void fail_overlapping_savepoint(std::exception_ptr failure) noexcept;
    [[nodiscard]] value_or_task<void> finish_session(std::exception_ptr failure);
    template <typename result_type, bool exec_statement>
    [[nodiscard]] task<result_type> run_statement(prepared_db_statement statement, db_statement_policy policy, operation_options options = {}, savepoint_op sp_op = savepoint_op::none, std::string savepoint_name = {}, statement_context context = statement_context::direct);
    [[nodiscard]] task<void> run_identifier_command(std::string_view prefix, std::string_view name, operation_options options, savepoint_op sp_op = savepoint_op::none, statement_context context = statement_context::direct);
    [[nodiscard]] task<void> recover_savepoint(std::string_view name);
    [[nodiscard]] value_or_task<void> retire_after_savepoint_failure(operation_guard_type& operation, std::exception_ptr failure);

    // The linked token must outlive the operation carrying it. Registration is
    // bound once to this address, never to a movable transaction facade.
    optional_operation_link request_link_;
    operation_state_type operation_;
    // Survives lease retirement: the callback may fail after committing.
    bool retry_allowed_{false};
    const savepoint_scope_options* active_savepoint_scope_{nullptr};
    // A statement still owns the slot when its enclosing callback exits.
    std::exception_ptr savepoint_exit_failure_;
    request_io_metrics* io_metrics_{nullptr};
    capability_registration<&db_transaction_state::reset> registration_;

private:
    template <bool with_count>
    [[nodiscard]] task<db_query_result<with_count>> prepare_query(const db_query& query, const db_query* count, db_statement_policy policy, operation_options options);
    template <bool with_count>
    static task<db_query_result<with_count>> query_plan_prepared(db_transaction_state& state, db_query_plan plan, db_query_backend backend, operation_guard_type pending, operation_options options, db_statement_policy policy);
    template <typename result_type, bool exec_statement>
    static task<result_type> statement_task(db_transaction_state& state, prepared_db_statement statement, db_statement_policy policy, operation_guard_type pending, operation_options options, savepoint_op sp_op, std::string savepoint_name, statement_context context);
    template <bool commit_lease>
    static task<void> finish_task(db_transaction_state& state, operation_guard_type pending, operation_options options);
};

}  // namespace ruvia::detail
