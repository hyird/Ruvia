#pragma once

#include <chrono>
#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "ruvia/db_executor.h"
#include "ruvia/operation_options.h"
#include "ruvia/task.h"

// Execution of compiled db_query statements: one deadline and one chain for a
// query, or a query and its count, run directly or through the result cache.

namespace ruvia {
class db_query;

namespace detail {

// A statement holding owning SQL and parameters so it outlives the caller's
// arguments: a suspended query keeps borrowing its SQL and parameters long after
// the expression that produced them has ended.
struct prepared_db_statement final {
    std::string sql_;
    std::vector<db_value> params_;
};

// Raw SQL is checked once, where the caller hands it over: it must hold a
// statement, and no NUL byte, since both client libraries read SQL as a C
// string. Compiled SQL is built that way; parameters are checked where they
// are encoded for the client library.
void validate_db_sql_text(std::string_view sql);

[[nodiscard]] prepared_db_statement prepare_db_statement(std::string_view sql, std::span<const db_value> params);
[[nodiscard]] prepared_db_statement prepare_db_statement(std::string_view sql, std::span<db_value> params);

// PostgreSQL NOTIFY as a pg_notify() call, so channel and payload travel as
// bound parameters rather than as SQL text.
[[nodiscard]] prepared_db_statement prepare_db_notify(std::string_view channel, std::string_view payload);

class db_query_cache_state;
struct db_transaction_statement;

// Where a plan is compiled and runs. The transaction's slot and lease state
// are supplied only during execution, not to the cold plan or cache.
struct db_query_backend final {
    db_pool_ref_type pool_;
    // The request's counter block; null outside a request.
    request_io_metrics* io_metrics_{nullptr};
    // Pooled backends only: a transaction's reads may include its own
    // uncommitted writes, which the shared cache must never see or replace.
    db_query_cache_state* cache_{nullptr};
};

struct db_query_step final {
    std::string sql_;
    std::vector<db_value> params_;
    // Present only when a configured cache applies to this statement.
    std::optional<std::string> cache_key_;
    std::optional<std::chrono::milliseconds> cache_duration_;
    std::vector<std::string> cache_tags_;
    std::vector<std::string> precomputed_read_tags_{};
    db_write_set precomputed_writes_{};
    bool has_precomputed_plan_tags_{false};
};

// Preparation owns every statement and cache key before returning a cold task.
// Transaction state and its exclusive lease remain with the outer operation.
struct db_query_plan final {
    db_query_step first_;
    std::optional<db_query_step> second_;
    [[nodiscard]] static db_query_plan prepare(const db_query& query, const db_query* count, const db_query_backend& backend);
};

template <bool with_count>
[[nodiscard]] task<db_query_result<with_count>> execute_db_query_plan(db_query_plan plan, db_query_backend backend, operation_options options, db_transaction_statement* transaction = nullptr, std::optional<db_statement_policy> policy = std::nullopt);

// Runs one statement without a cache. The awaiting frame owns the options
// and any transaction statement state; a pooled statement takes the options
// over, whereas a transaction statement borrows both.
[[nodiscard]] task<db_rows> query_db_backend(const db_query_backend& backend, std::string sql, std::vector<db_value> params, operation_options& options, db_transaction_statement* transaction = nullptr, std::optional<db_statement_policy> policy = std::nullopt);

[[nodiscard]] inline operation_options db_remaining_options(const operation_options& base, const operation_deadline& timeout) {
    auto result_value = base;
    result_value.timeout_ = timeout.timeout();
    return result_value;
}

}  // namespace detail
}  // namespace ruvia
