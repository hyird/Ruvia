#include "db_pipeline_harness.h"

#include <stdexcept>

#ifdef RUVIA_ENABLE_DATABASE
namespace pipeline_test {

void record_failure(const ruvia::db_error& error, outcome& result) {
    result.error_ = error.code();
    result.sql_state_ = std::string(error.sqlstate().value_or(""));
}

ruvia::task<void> query(ruvia::db_executor executor, std::string_view sql, outcome& result) {
    try {
        const ruvia::db_rows rows = co_await executor.query(sql);
        const auto field = rows.front().find("v");
        if (field.status_ == ruvia::unique_lookup_status::found) {
            result.value_ = std::string(field.value_.as<std::string_view>().value_or(""));
        }
    } catch (const ruvia::db_error& error) {
        record_failure(error, result);
    } catch (const std::invalid_argument&) {
        result.refused_ = true;
    }
}

ruvia::task<void> query_id(ruvia::db_executor executor, std::string_view sql, std::int64_t id, outcome& result) {
    try {
        const ruvia::db_rows rows = co_await executor.query(sql, id);
        const auto field = rows.front().find("v");
        if (field.status_ == ruvia::unique_lookup_status::found) {
            result.value_ = std::string(field.value_.as<std::string_view>().value_or(""));
        }
    } catch (const ruvia::db_error& error) {
        record_failure(error, result);
    }
}

ruvia::task<void> execute(ruvia::db_executor executor, std::string_view sql, outcome& result) {
    try {
        const auto executed = co_await executor.execute(sql);
        result.affected_rows_ = executed.affected_rows();
        result.insert_id_ = executed.last_insert_id();
    } catch (const ruvia::db_error& error) {
        record_failure(error, result);
    } catch (const std::invalid_argument&) {
        result.refused_ = true;
    }
}

ruvia::task<void> commit_empty_transaction(ruvia::db_transaction& transaction) {
    co_await transaction.commit();
}

ruvia::task<void> begin_and_commit(ruvia::db_executor executor, outcome& result) {
    try {
        co_await executor.in_transaction(commit_empty_transaction);
        result.value_ = "committed";
    } catch (const ruvia::db_error& error) {
        record_failure(error, result);
    }
}

}  // namespace pipeline_test
#endif
