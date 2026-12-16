#pragma once

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <gtest/gtest.h>

#include "db_test_harness.h"

#ifdef RUVIA_ENABLE_DATABASE
// Callers shared by the pipelining tests of every driver.
namespace pipeline_test {

using peer_type = ruvia::test::backend_startup_peer;

template <typename callback_type>
inline void run_prepared(ruvia::db_driver driver, ruvia::event_loop_attachment_options options, callback_type&& callback) {
    const auto* variable = driver == ruvia::db_driver::postgresql ? "RUVIA_PG_PREPARED_PORT" : "RUVIA_MARIA_PREPARED_PORT";
    const auto config = ruvia::test::live_db_config(variable, driver);
    if (!config) {
        GTEST_SKIP() << "Set " << variable << " to an isolated instance (database, user and password: ruvia)";
    }
    ruvia::test::run_db_client(*config, std::move(options), [&callback](ruvia::db_client& connected) {
        return callback(connected.executor().with_options({.timeout_ = std::chrono::seconds(5)}));
    });
}

struct outcome final {
    std::string value_{};
    std::uint64_t affected_rows_{0};
    std::optional<std::uint64_t> insert_id_;
    std::optional<std::error_code> error_;
    std::string sql_state_{};
    bool refused_{false};
};

void record_failure(const ruvia::db_error& error, outcome& result);
ruvia::task<void> query(ruvia::db_executor executor, std::string_view sql, outcome& result);
ruvia::task<void> query_id(ruvia::db_executor executor, std::string_view sql, std::int64_t id, outcome& result);
ruvia::task<void> execute(ruvia::db_executor executor, std::string_view sql, outcome& result);
ruvia::task<void> commit_empty_transaction(ruvia::db_transaction& transaction);
ruvia::task<void> begin_and_commit(ruvia::db_executor executor, outcome& result);

}  // namespace pipeline_test
#endif
