#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "ruvia/db_command_set.h"
#include "ruvia/db_config.h"
#include "ruvia/db_result.h"
#include "ruvia/operation_options.h"
#include "ruvia/task.h"

// Execution of compiled db_query statements: one deadline and one chain for a
// query, or a query and its count, run directly or through the result cache.

namespace ruvia {
class db_query;
class request_io_metrics;

namespace detail {
struct db_compiled_plan;

// Table generations touched by SQL, independent of the statement's result shape.
struct db_write_set final {
    std::vector<std::string> tables_;
    bool wildcard_{false};
    [[nodiscard]] bool empty() const noexcept {
        return tables_.empty() && !wildcard_;
    }
    void collect(std::string_view sql, db_driver dialect = db_driver::unspecified);
    void merge_from(db_write_set&& other);
};

// An empty set is a known read; only raw or opaque SQL lacks a set.
struct prepared_db_statement final {
    std::string sql_;
    std::vector<db_value> params_;
    std::optional<db_write_set> precomputed_writes_{};

    void collect_writes(db_write_set& writes, db_driver dialect = db_driver::unspecified);
};

struct db_pipeline_command final {
    prepared_db_statement statement_;
    bool returns_rows_{false};
    db_statement_policy policy_{db_statement_policy::cached};
};

template <bool with_count>
using db_query_result = std::conditional_t<with_count, std::pair<db_rows, std::uint64_t>, db_rows>;

[[nodiscard]] prepared_db_statement prepare_compiled_statement(db_compiled_plan&& compiled);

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

// Owned once by the cached executor and its ORM views. The plan consumes this
// snapshot synchronously; only owned keys, tags and durations reach a cold task.
struct db_cache_policy final {
    explicit db_cache_policy(db_cache_options options);
    std::string id_;
    std::optional<std::chrono::milliseconds> duration_;
    std::vector<std::string> tags_;
};

struct db_query_step final {
    prepared_db_statement statement_;
    // Present only when a configured cache applies to this statement.
    std::optional<std::string> cache_key_;
    std::optional<std::chrono::milliseconds> cache_duration_;
    std::vector<std::string> cache_tags_;
    std::optional<std::vector<std::string>> precomputed_read_tags_{};
};

// Preparation owns every statement and cache key before returning a cold task.
// Transaction state and its exclusive lease remain with the outer operation.
struct db_query_plan final {
    db_query_step first_;
    std::optional<db_query_step> second_;
    [[nodiscard]] static db_query_plan prepare(const db_query& query, const db_query* count, const db_query_backend& backend, const db_cache_policy* cache = nullptr, db_cache_shape shape = db_cache_shape::rows);
};

template <bool with_count>
[[nodiscard]] task<db_query_result<with_count>> execute_db_query_plan(db_query_plan plan, db_query_backend backend, operation_options options, db_transaction_statement* transaction = nullptr, std::optional<db_statement_policy> policy = std::nullopt);

// Runs one statement without a cache. The awaiting frame owns the options
// and any transaction statement state; a pooled statement takes the options
// over, whereas a transaction statement borrows both.
[[nodiscard]] task<db_rows> query_db_backend(const db_query_backend& backend, prepared_db_statement statement, operation_options& options, db_transaction_statement* transaction = nullptr, std::optional<db_statement_policy> policy = std::nullopt);

[[nodiscard]] inline operation_options db_remaining_options(const operation_options& base, const operation_deadline& timeout) {
    auto result_value = base;
    result_value.timeout_ = timeout.timeout();
    return result_value;
}

}  // namespace detail
}  // namespace ruvia
