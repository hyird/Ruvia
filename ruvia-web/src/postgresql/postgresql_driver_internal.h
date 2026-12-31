#pragma once

#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <string_view>

#include <libpq-fe.h>

#include "postgresql/postgresql_driver.h"
#include "ruvia/capability_scope.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/worker_ref.h"
#include "sql/execution/db_config_storage.h"
#include "sql/execution/db_pool.h"

namespace ruvia {
class db_executor;
}  // namespace ruvia

namespace ruvia::detail {

struct pg_listener_binding final {
    worker_ref worker_;
    db_config_storage config_;
    capability_scope* scope_{nullptr};
    operation_options options_{};
    stop_token request_stop_{};
};

[[nodiscard]] pg_listener_binding make_pg_listener_binding(const db_executor& executor, operation_options options);

using postgresql_pool = db_pool<postgresql_driver>;

struct postgresql_result_deleter final {
    void operator()(PGresult* result_value) const noexcept {
        PQclear(result_value);
    }
};

using postgresql_result_owner = std::unique_ptr<PGresult, postgresql_result_deleter>;

enum class postgresql_result_shape : std::uint8_t {
    rows,
    command,
};

enum class postgresql_flight_retry : std::uint8_t {
    forbidden,
    stale_before_execution,
};

enum class postgresql_flight_end : std::uint8_t {
    completed,
    failed,
    output_failed,
    rows_required,
    rows_refused,
    retry,
};

enum class postgresql_boundary : std::uint8_t {
    none,
    commit,
    rollback,
    prepare,
    commit_prepared,
};

struct postgresql_transaction_control final {
    postgresql_boundary boundary_{postgresql_boundary::none};
    bool chains_{false};
};

// Socket/flush/error/sync primitives implemented in postgresql_driver.cpp.
[[nodiscard]] db_slot_socket::native_socket_type postgresql_socket(postgresql_pool& pool, std::size_t slot);
[[nodiscard]] bool flush_postgresql(pg_conn& connection);
[[nodiscard]] bool exchange_postgresql_io(pg_conn& connection, bool output_pending);
[[nodiscard]] db_driver_socket_wait<postgresql_driver> wait_for_postgresql(postgresql_pool& pool, std::size_t index, db_socket_readiness wanted, const operation_deadline& deadline_value);
task<void> flush_output(postgresql_pool& pool, std::size_t index, const operation_deadline& deadline_value);
task<void> wait_until_result_ready(postgresql_pool& pool, std::size_t index, const operation_deadline& deadline_value);
[[nodiscard]] bool postgresql_stale_statement(const PGresult& result_value) noexcept;
[[nodiscard]] bool postgresql_stale_before_execution(const PGresult& result_value) noexcept;
void remember_sql_error(pg_conn& connection, const PGresult& result_value, std::optional<db_error>& failure, std::string_view operation);
[[nodiscard]] bool consume_sync_result(pg_conn& connection, const PGresult* result_value, std::optional<db_error>& failure, bool& awaiting_error_boundary, std::string_view operation);
[[nodiscard]] postgresql_transaction_control postgresql_control(std::string_view sql) noexcept;

// Pipeline / Describe / flight state machine implemented in postgresql_pipeline.cpp.
task<bool> verify_described_shape(postgresql_pool& pool, std::size_t index, postgresql_statement_cache::entry_ref entry_ref, const operation_deadline& deadline_value);
[[nodiscard]] postgresql_flight queue_statement(
    postgresql_pool& pool,
    std::size_t slot_index,
    db_c_str_view sql,
    const postgresql_params& encoded,
    db_statement_policy policy,
    bool force_prepare);
[[nodiscard]] bool consume_flight_result(
    postgresql_pool& pool,
    std::size_t index,
    const postgresql_flight& flight,
    postgresql_flight_results& results,
    PGresult* next_result,
    postgresql_result_shape shape,
    db_rows* output,
    bool require_commit = false);
[[nodiscard]] postgresql_flight_end finish_flight(
    postgresql_statement_cache& statements,
    const postgresql_flight& flight,
    const postgresql_flight_results& results,
    postgresql_result_shape shape,
    postgresql_flight_retry retry) noexcept;
[[nodiscard]] std::exception_ptr flight_failure(postgresql_flight_end end, postgresql_flight_results& results);

}  // namespace ruvia::detail
