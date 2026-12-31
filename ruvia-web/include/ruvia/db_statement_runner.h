#pragma once

#ifdef RUVIA_ENABLE_DATABASE

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "ruvia/db_command_set.h"
#include "ruvia/db_config.h"
#include "ruvia/db_executor.h"
#include "ruvia/db_result.h"
#include "ruvia/db_session.h"
#include "ruvia/db_stream_result.h"
#include "ruvia/db_transaction.h"
#include "ruvia/task.h"

namespace ruvia {

template <typename entity_type, typename executor_type>
class db_query_builder;
template <typename entity_type>
class db_write_query_builder;

namespace detail {
class db_query_builder_core;
class db_write_builder_core;

// The outer scoped operation owns both the driver task and the mapped result.
// Decoding finishes before db_rows releases its backend storage. Scalar and
// column decoders enforce db_mapped_value and construct owning fields in the
// same operation memory domain; raw mappers transfer db_rows itself.
template <typename result_type, typename mapper_type>
task<result_type> map_db_query(task<db_rows> query, mapper_type mapper) {
    auto rows = co_await std::move(query);
    co_return mapper(std::move(rows));
}

// Both a counted pair and a page start with the mapped rows and the total.
template <typename result_type, typename mapper_type, typename... page_fields>
task<result_type> map_db_query_and_count(task<std::pair<db_rows, std::uint64_t>> query, mapper_type mapper, page_fields... page) {
    auto [rows, total] = co_await std::move(query);
    co_return result_type{mapper(std::move(rows)), total, page...};
}
}  // namespace detail

// Lightweight non-templated statement execution handle shared by ORM
// repositories and query builders across pooled executors, transactions and
// transaction option views.
class db_statement_runner final {
public:
    explicit db_statement_runner(const db_executor& executor) noexcept;
    explicit db_statement_runner(const db_cached_executor& executor) noexcept;
    explicit db_statement_runner(db_transaction& transaction);
    db_statement_runner(db_transaction&&) = delete;
    db_statement_runner(const db_transaction&&) = delete;
    explicit db_statement_runner(const db_transaction_operations& transaction) noexcept;
    explicit db_statement_runner(db_session& session);
    db_statement_runner(db_session&&) = delete;
    db_statement_runner(const db_session&&) = delete;
    explicit db_statement_runner(const db_session_operations& session) noexcept;
    db_statement_runner(const db_statement_runner&) noexcept = default;
    db_statement_runner& operator=(const db_statement_runner&) = delete;
    db_statement_runner(db_statement_runner&&) noexcept = default;
    db_statement_runner& operator=(db_statement_runner&&) = delete;
    ~db_statement_runner() = default;

    [[nodiscard]] db_driver query_driver() const;
    void require_active() const;
    [[nodiscard]] task<db_rows> query(const db_query& query) const;
    [[nodiscard]] task<db_exec_result> execute(const db_query& query) const;
    [[nodiscard]] task<std::pair<db_rows, std::uint64_t>> query_and_count(const db_query& query, const db_query& count) const;

    template <typename result_type, typename mapper_type>
    [[nodiscard]] task<result_type> query_mapped(const db_query& query, mapper_type mapper) const {
        return query_mapped_as<result_type>(query, std::move(mapper), detail::db_cache_shape::rows);
    }

    template <typename result_type, typename mapper_type>
    [[nodiscard]] task<std::pair<result_type, std::uint64_t>> query_mapped_and_count(const db_query& query, const db_query& count, mapper_type mapper) const {
        auto [scope, prepared] = start_query_and_count_task(query, count);
        auto mapped = detail::map_db_query_and_count<std::pair<result_type, std::uint64_t>>(std::move(prepared), std::move(mapper));
        return scope.attach(std::move(mapped));
    }

private:
    template <typename, typename>
    friend class db_repository;
    template <typename, typename>
    friend class db_query_builder;
    template <typename>
    friend class db_write_query_builder;
    friend class detail::db_query_builder_core;
    friend class detail::db_write_builder_core;

    [[nodiscard]] task<db_exec_result> execute_prepared(std::string sql) const;
    [[nodiscard]] task<db_exec_result> completed_exec_result(std::uint64_t affected_rows) const;
    template <typename result_type, typename mapper_type>
    [[nodiscard]] task<result_type> query_mapped_as(const db_query& query, mapper_type&& mapper, detail::db_cache_shape shape) const {
        auto [scope, prepared] = start_query_task(query, shape);
        auto mapped = detail::map_db_query<result_type>(std::move(prepared), std::forward<mapper_type>(mapper));
        return scope.attach(std::move(mapped));
    }
    [[nodiscard]] db_statement_runner for_preload() const;
    [[nodiscard]] task<db_stream_result> query_stream_prepared(std::string sql, std::vector<db_value> params) const;
    [[nodiscard]] detail::db_pending_read<db_rows> start_query_task(const db_query& query, detail::db_cache_shape shape = detail::db_cache_shape::rows) const;
    [[nodiscard]] detail::db_pending_read<std::pair<db_rows, std::uint64_t>> start_query_and_count_task(const db_query& query, const db_query& count) const;

    std::variant<db_executor, db_transaction_operations, db_session_operations> target_;
    std::shared_ptr<const detail::db_cache_policy> cache_;
};

}  // namespace ruvia

#endif  // RUVIA_ENABLE_DATABASE
