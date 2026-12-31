#include "ruvia/detail/db_statement_runner.h"

#include <cstdint>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "ruvia/db_command_set.h"
#include "ruvia/db_connection.h"
#include "ruvia/db_executor.h"
#include "ruvia/db_transaction.h"
#include "sql/query/db_query_storage.h"

namespace ruvia::detail {

db_statement_runner::db_statement_runner(const db_executor& executor) noexcept :
    target_(std::in_place_type<db_executor>, executor) {}

db_statement_runner::db_statement_runner(const db_cached_executor& executor) noexcept :
    target_(std::in_place_type<db_executor>, executor.executor_),
    cache_(executor.policy_) {}

db_statement_runner::db_statement_runner(const db_transaction& transaction) noexcept :
    target_(std::in_place_type<db_transaction>, transaction) {}

db_statement_runner::db_statement_runner(const db_connection& connection) noexcept :
    target_(std::in_place_type<db_connection>, connection) {}

db_driver db_statement_runner::query_driver() const {
    return std::visit([]<typename surface_type>(const surface_type& target) {
        return db_command_set<surface_type>::query_driver(target);
    }, target_);
}

void db_statement_runner::require_active() const {
    (void)query_driver();
}

void db_statement_runner::require_writable() const {
    if (cache_ != nullptr) {
        throw std::logic_error("write operations are not supported on a cached repository");
    }
}

task<db_rows> db_statement_runner::query(const db_query& query) const {
    return start_query_task(query).attach();
}

task<db_exec_result> db_statement_runner::execute(const db_query& query) const {
    require_writable();
    return std::visit([&](const auto& target) {
        return target.execute(query);
    }, target_);
}

namespace {

task<db_exec_result> make_completed_exec_result(std::uint64_t affected_rows) {
    co_return db_result_access::make_exec_result(affected_rows, std::nullopt);
}

}  // namespace

task<db_exec_result> db_statement_runner::execute_prepared(std::string sql) const {
    require_writable();
    return std::visit([&]<typename surface_type>(const surface_type& target) {
        return db_command_set<surface_type>::execute_prepared(target, std::move(sql));
    }, target_);
}

task<db_exec_result> db_statement_runner::completed_exec_result(std::uint64_t affected_rows) const {
    return std::visit([&]<typename surface_type>(const surface_type& target) {
        return db_command_set<surface_type>::attach_completed_exec(target, make_completed_exec_result(affected_rows));
    }, target_);
}

task<std::pair<db_rows, std::uint64_t>> db_statement_runner::query_and_count(const db_query& query, const db_query& count) const {
    return start_query_and_count_task(query, count).attach();
}

db_statement_runner db_statement_runner::for_preload() const {
    // Each Select-IN batch has its own keys. Never reuse the root cache id.
    return std::visit([](const auto& target) {
        return db_statement_runner(target);
    }, target_);
}

task<db_stream_result> db_statement_runner::query_stream_prepared(std::string sql, std::vector<db_value> params) const {
    if (cache_ != nullptr || !std::holds_alternative<db_executor>(target_)) {
        throw std::logic_error("streaming queries require an uncached pooled db_executor");
    }
    return std::get<db_executor>(target_).start_stream(std::move(sql), std::move(params));
}

db_pending_read<db_rows> db_statement_runner::start_query_task(const db_query& query, db_cache_shape shape) const {
    return std::visit([&]<typename surface_type>(const surface_type& target) {
        return db_command_set<surface_type>::query_compiled(target, query, cache_.get(), shape);
    }, target_);
}

db_pending_read<std::pair<db_rows, std::uint64_t>> db_statement_runner::start_query_and_count_task(const db_query& query, const db_query& count) const {
    return std::visit([&]<typename surface_type>(const surface_type& target) {
        return db_command_set<surface_type>::query_and_count_compiled(target, query, count, cache_.get());
    }, target_);
}

}  // namespace ruvia::detail
