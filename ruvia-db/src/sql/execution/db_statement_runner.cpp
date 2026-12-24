#include "ruvia/db_statement_runner.h"

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "ruvia/db_command_set.h"
#include "ruvia/db_executor.h"
#include "ruvia/db_transaction.h"

namespace ruvia {

db_statement_runner::db_statement_runner(const db_executor& executor) noexcept :
    target_(std::in_place_type<db_executor>, executor) {}

db_statement_runner::db_statement_runner(const db_cached_executor& executor) noexcept :
    target_(std::in_place_type<db_executor>, executor.executor_),
    cache_(executor.policy_) {}

db_statement_runner::db_statement_runner(db_transaction& transaction) :
    target_(transaction.with_options({})) {}

db_statement_runner::db_statement_runner(const db_transaction_operations& transaction) noexcept :
    target_(std::in_place_type<db_transaction_operations>, transaction) {}

db_driver db_statement_runner::query_driver() const {
    return std::visit([]<typename surface_type>(const surface_type& target) {
        return db_command_set<surface_type>::query_driver(target);
    }, target_);
}

void db_statement_runner::require_active() const {
    (void)query_driver();
}

task<db_rows> db_statement_runner::query(const db_query& query) const {
    return capability_scope().attach(start_query_task(query));
}

task<db_exec_result> db_statement_runner::execute(const db_query& query) const {
    return std::visit([&](const auto& target) {
        return target.execute(query);
    }, target_);
}

task<db_exec_result> db_statement_runner::execute_prepared(std::string sql) const {
    return std::visit([&]<typename surface_type>(const surface_type& target) {
        return db_command_set<surface_type>::execute_prepared(target, std::move(sql));
    }, target_);
}

task<std::pair<db_rows, std::uint64_t>> db_statement_runner::query_and_count(const db_query& query, const db_query& count) const {
    return capability_scope().attach(start_query_and_count_task(query, count));
}

db_statement_runner db_statement_runner::for_preload() const {
    // Each Select-IN batch has its own keys. Never reuse the root cache id.
    return std::visit([](const auto& target) {
        return db_statement_runner(target);
    }, target_);
}

task<db_stream_result> db_statement_runner::query_stream_prepared(std::string sql, std::vector<db_value> params) const {
    const auto& executor = std::get<db_executor>(target_);
    auto& scope = executor.registration_.scope();
    return executor.registration_.attach(db_executor::query_stream_prepared(executor.client_, std::move(sql), std::move(params), executor.statement_policy_, scope, executor.io_metrics_, executor.options_, executor.request_stop_));
}

task<db_rows> db_statement_runner::start_query_task(const db_query& query, detail::db_cache_shape shape) const {
    if (const auto* executor = std::get_if<db_executor>(&target_)) {
        executor->registration_.require_active();
        return executor->query_task(query, executor->statement_policy_, cache_.get(), shape);
    }
    return db_command_set<db_transaction_operations>::query_compiled(std::get<db_transaction_operations>(target_), query, std::nullopt, false);
}

task<std::pair<db_rows, std::uint64_t>> db_statement_runner::start_query_and_count_task(const db_query& query, const db_query& count) const {
    if (const auto* executor = std::get_if<db_executor>(&target_)) {
        executor->registration_.require_active();
        return executor->query_and_count_task(query, count, executor->statement_policy_, cache_.get());
    }
    return db_command_set<db_transaction_operations>::query_and_count_compiled(std::get<db_transaction_operations>(target_), query, count, false);
}

::ruvia::capability_scope& db_statement_runner::capability_scope() const {
    return std::visit([]<typename surface_type>(const surface_type& target) -> ::ruvia::capability_scope& {
        return db_command_set<surface_type>::scope(target);
    }, target_);
}

}  // namespace ruvia
