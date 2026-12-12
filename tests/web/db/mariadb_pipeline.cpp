#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "backend_client_fixture.h"
#include "ruvia/db_executor.h"
#include "ruvia/event_loop.h"
#ifdef RUVIA_ENABLE_REDIS
#include "ruvia/db_query.h"
#include "ruvia/redis_executor.h"
#endif
#include "ruvia/stop_token.h"
#include "ruvia/task_scope.h"
#include "worker_task_fixture.h"

namespace mariadb_pipeline_test {

using pipeline_test::peer_type;
using reply = peer_type::maria_reply;

[[nodiscard]] inline ruvia::db_config config(peer_type& peer) {
    auto value = peer.config();
    value.driver_ = ruvia::db_driver::mariadb;
    value.username_ = "test";
    return value;
}

[[nodiscard]] inline std::optional<ruvia::db_config> live_config() {
    const auto* port_text = std::getenv("RUVIA_MARIA_PREPARED_PORT");
    if (port_text == nullptr) {
        return std::nullopt;
    }
    const std::string_view port_string(port_text);
    std::uint16_t port = 0;
    const auto [end, error] = std::from_chars(port_string.data(), port_string.data() + port_string.size(), port);
    if (error != std::errc{} || end != port_string.data() + port_string.size() || port == 0) {
        throw std::invalid_argument("RUVIA_MARIA_PREPARED_PORT must be a nonzero TCP port");
    }
    std::optional<ruvia::db_config> value(std::in_place);
    value->driver_ = ruvia::db_driver::mariadb;
    value->port_ = ruvia::port_number(port);
    value->username_ = "ruvia";
    value->password_ = "ruvia";
    value->tls_.mode_ = ruvia::client_tls_mode::disabled;
    value->database_ = "ruvia";
    value->pool_size_per_worker_ = 1;
    return value;
}

inline ruvia::task<void> query_with(ruvia::db_executor executor, std::string_view sql, std::string_view param, pipeline_test::outcome& result) {
    try {
        const ruvia::db_rows rows = co_await executor.query(sql, param);
        result.value_ = std::string(rows.front().at("v").as<std::string_view>().value_or(""));
    } catch (const ruvia::db_error& error) {
        pipeline_test::record_failure(error, result);
    }
}

inline ruvia::task<void> transaction_query(ruvia::db_transaction& transaction, pipeline_test::outcome& result, bool& completed) {
    try {
        const auto rows = co_await transaction.query("SELECT v FROM delayed_transaction");
        result.value_ = std::string(rows.front().at("v").as<std::string_view>().value_or(""));
    } catch (const ruvia::db_error& error) {
        pipeline_test::record_failure(error, result);
    }
    completed = true;
}

inline ruvia::task<void> finish_stream(ruvia::db_stream_result& stream, bool close, pipeline_test::outcome& result, bool& completed) {
    try {
        if (close) {
            co_await stream.close();
            result.value_ = "closed";
        } else {
            const auto row = co_await stream.read();
            result.value_ = row ? "unexpected row" : "eof";
        }
    } catch (const ruvia::db_error& error) {
        pipeline_test::record_failure(error, result);
    }
    completed = true;
}

}  // namespace mariadb_pipeline_test

// Concurrent statements on a pool of one connection are all sent before the
// first reply arrives -- the peer answers nothing until it has read all four
// commands -- and each caller gets its own result.
TEST(Ruvia, db_mariadb_concurrent_statements_are_pipelined_on_one_connection) {
    using namespace ruvia;
    using mariadb_pipeline_test::peer_type;
    peer_type peer(std::vector<ruvia::test::backend_startup_peer::maria_reply>({{.rows_ = std::vector<std::string>({std::string("a")}), .batch_ = 4}, {.rows_ = std::vector<std::string>({std::string("b")})}, {.column_ = std::string(""), .affected_rows_ = 3}, {.rows_ = std::vector<std::string>({std::string("d")})}}), peer_type::after_startup::idle);
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), mariadb_pipeline_test::config(peer));
    std::array<pipeline_test::outcome, 4> outcomes;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        task_scope statements(connected.worker());
        statements.spawn(pipeline_test::query(executor, "SELECT v FROM a", outcomes[0]));
        statements.spawn(pipeline_test::query(executor, "SELECT v FROM b", outcomes[1]));
        statements.spawn(pipeline_test::execute(executor, "UPDATE c SET v = 1", outcomes[2]));
        statements.spawn(pipeline_test::query(executor, "SELECT v FROM d", outcomes[3]));
        co_await statements.join();
    });
    EXPECT_TRUE(outcomes[0].value_ == "a");
    EXPECT_TRUE(outcomes[1].value_ == "b");
    EXPECT_EQ(outcomes[2].affected_rows_, std::uint64_t{3});
    EXPECT_TRUE(outcomes[3].value_ == "d");
    EXPECT_TRUE((peer.maria_queries() == std::vector<std::string>({std::string("SELECT v FROM a"), std::string("SELECT v FROM b"), std::string("UPDATE c SET v = 1"), std::string("SELECT v FROM d")})));
    EXPECT_EQ(peer.startups(), std::size_t{1});
}

// The server runs each command on its own, so a statement it rejects fails
// alone with its own error; the statements around it and the connection are
// unaffected.
TEST(Ruvia, db_mariadb_failed_pipelined_statement_does_not_fail_the_others) {
    using namespace ruvia;
    using mariadb_pipeline_test::peer_type;
    peer_type peer(std::vector<ruvia::test::backend_startup_peer::maria_reply>({{.rows_ = std::vector<std::string>({std::string("a")}), .batch_ = 3}, {.error_ = std::string("Table 'bench.b' doesn't exist"), .code_ = 1146, .sql_state_ = std::string("42S02")}, {.rows_ = std::vector<std::string>({std::string("c")})}, {.rows_ = std::vector<std::string>({std::string("d")})}}), peer_type::after_startup::idle);
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), mariadb_pipeline_test::config(peer));
    std::array<pipeline_test::outcome, 4> outcomes;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        task_scope statements(connected.worker());
        statements.spawn(pipeline_test::query(executor, "SELECT v FROM a", outcomes[0]));
        statements.spawn(pipeline_test::query(executor, "SELECT v FROM b", outcomes[1]));
        statements.spawn(pipeline_test::query(executor, "SELECT v FROM c", outcomes[2]));
        co_await statements.join();
        co_await pipeline_test::query(executor, "SELECT v FROM d", outcomes[3]);
    });
    EXPECT_TRUE(outcomes[0].value_ == "a");
    EXPECT_TRUE(outcomes[1].error_ == backend_error_code::command_failed);
    EXPECT_TRUE(outcomes[1].sql_state_ == "42S02");
    EXPECT_TRUE(outcomes[2].value_ == "c");
    EXPECT_TRUE(outcomes[3].value_ == "d");
    EXPECT_EQ(peer.startups(), std::size_t{1});
}

// Affected rows and insert ids are read from each statement's own response,
// in send order.
TEST(Ruvia, db_mariadb_pipelined_executes_report_their_own_affected_rows_and_insert_ids) {
    using namespace ruvia;
    using mariadb_pipeline_test::peer_type;
    peer_type peer(std::vector<ruvia::test::backend_startup_peer::maria_reply>({{.column_ = std::string(""), .affected_rows_ = 1, .insert_id_ = 7, .batch_ = 3}, {.column_ = std::string(""), .affected_rows_ = 2}, {.column_ = std::string(""), .affected_rows_ = 300, .insert_id_ = 9}}), peer_type::after_startup::idle);
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), mariadb_pipeline_test::config(peer));
    std::array<pipeline_test::outcome, 3> outcomes;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        task_scope statements(connected.worker());
        statements.spawn(pipeline_test::execute(executor, "INSERT INTO a (v) VALUES (1)", outcomes[0]));
        statements.spawn(pipeline_test::execute(executor, "UPDATE b SET v = 2", outcomes[1]));
        statements.spawn(pipeline_test::execute(executor, "INSERT INTO c (v) SELECT v FROM d", outcomes[2]));
        co_await statements.join();
    });
    EXPECT_EQ(outcomes[0].affected_rows_, std::uint64_t{1});
    EXPECT_TRUE(outcomes[0].insert_id_ == std::uint64_t{7});
    EXPECT_EQ(outcomes[1].affected_rows_, std::uint64_t{2});
    EXPECT_TRUE(!outcomes[1].insert_id_.has_value());
    EXPECT_EQ(outcomes[2].affected_rows_, std::uint64_t{300});
    EXPECT_TRUE(outcomes[2].insert_id_ == std::uint64_t{9});
}

// A procedure call ends with a status result after its row set; it is read
// before the next statement's response, which follows unaffected.
TEST(Ruvia, db_mariadb_procedure_results_are_drained_before_the_next_statement) {
    using namespace ruvia;
    using mariadb_pipeline_test::peer_type;
    peer_type peer(std::vector<ruvia::test::backend_startup_peer::maria_reply>({{.rows_ = std::vector<std::string>({std::string("p")}), .procedure_ = true, .batch_ = 2}, {.rows_ = std::vector<std::string>({std::string("after")})}}), peer_type::after_startup::idle);
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), mariadb_pipeline_test::config(peer));
    std::array<pipeline_test::outcome, 2> outcomes;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        task_scope statements(connected.worker());
        statements.spawn(pipeline_test::query(executor, "CALL p()", outcomes[0]));
        statements.spawn(pipeline_test::query(executor, "SELECT v FROM t", outcomes[1]));
        co_await statements.join();
    });
    EXPECT_TRUE(outcomes[0].value_ == "p");
    EXPECT_TRUE(outcomes[1].value_ == "after");
    EXPECT_EQ(peer.startups(), std::size_t{1});
}

#ifdef RUVIA_ENABLE_REDIS
TEST(Ruvia, db_query_result_cache_live_mariadb_partial_batch_invalidates_redis) {
    using namespace ruvia;
    const auto config = mariadb_pipeline_test::live_config();
    const auto* port_text = std::getenv("RUVIA_REDIS_COMMANDS_PORT");
    if (!config || !port_text) {
        GTEST_SKIP() << "Set RUVIA_MARIA_PREPARED_PORT and RUVIA_REDIS_COMMANDS_PORT to isolated MariaDB and Redis instances";
    }
    const std::string_view port_string(port_text);
    std::uint16_t port = 0;
    const auto [end, error] = std::from_chars(port_string.data(), port_string.data() + port_string.size(), port);
    ASSERT_EQ(error, std::errc{});
    ASSERT_EQ(end, port_string.data() + port_string.size());
    ASSERT_NE(port, 0);

    decltype(auto) io = test::new_test_io_context();
    event_loop_attachment attachment(io);
    redis_client redis(attachment.loop(), {.port_ = port, .tls_ = {.mode_ = client_tls_mode::disabled}, .pool_size_per_worker_ = 1});
    test::drive_backend_client(attachment, redis, [&](redis_client& connected) -> task<void> {
        const auto store = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        const auto table = test::isolated_name("ruvia_live_partial_batch");
        db_client database(attachment.loop(), *config, store, {.duration_ = std::chrono::minutes(1), .key_prefix_ = table});
        auto exercise = [&](db_client& client) -> task<void> {
            const auto db = client.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            std::exception_ptr failure;
            try {
                const auto expect_value = [](const db_rows& rows, int value) {
                    ASSERT_EQ(rows.size(), 1U);
                    EXPECT_EQ(rows.front().at("v").as<int>(), value);
                };
                (void)co_await db.execute("CREATE TEMPORARY TABLE " + table + " (v INT NOT NULL) ENGINE=InnoDB");
                (void)co_await db.execute("INSERT INTO " + table + " VALUES (1)");
                db_query read;
                read.select(db_selection::star()).from(table).cache({.id_ = table});
                expect_value(co_await db.query(read), 1);
                // The same explicit cache id must hit Redis: this predicate
                // would return no rows if the first result was never stored.
                db_query probe;
                probe.select(db_selection::star()).from(table).where(db_expr::column("v") == -1).cache({.id_ = table});
                expect_value(co_await db.query(probe), 1);

                auto batch = db.pipeline();
                batch.execute("UPDATE " + table + " SET v = 2").query("SELECT nonexistent_batch_column");
                try {
                    (void)co_await batch.flush();
                    ADD_FAILURE() << "MariaDB accepted an unknown column";
                } catch (const db_error& e) {
                    EXPECT_EQ(e.code(), backend_error_code::command_failed);
                }
                expect_value(co_await db.query("SELECT v FROM " + table), 2);
                expect_value(co_await db.query(read), 2);
                auto successful = db.pipeline();
                successful.execute("UPDATE " + table + " SET v = 3");
                (void)co_await successful.flush();
                expect_value(co_await db.query(read), 3);
            } catch (...) {
                failure = std::current_exception();
            }
            // The temporary table goes away with the connection. Remove the
            // test's entry and its otherwise permanent table generation.
            co_await db.query_result_cache().remove(table);
            const auto match = "ruvia:qc:*:gen:" + table;
            std::optional<redis_scan_cursor> cursor;
            do {
                const auto page = co_await store.scan({.cursor_ = cursor, .match_ = match, .count_ = 128});
                cursor = page.next_cursor();
                for (const auto& key : page.entries()) {
                    (void)co_await store.del(key);
                }
            } while (cursor);
            if (failure) {
                std::rethrow_exception(failure);
            }
        };
        co_await test::exercise_backend_client(database, exercise);
    });
}
#endif

TEST(Ruvia, db_mariadb_live_prepared_pipeline_keeps_metadata_and_drains_call_status) {
    using namespace ruvia;
    const auto live_config = mariadb_pipeline_test::live_config();
    if (!live_config) {
        GTEST_SKIP() << "Set RUVIA_MARIA_PREPARED_PORT to an isolated MariaDB instance (database, user and password: ruvia)";
    }

    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), *live_config);
    test::drive_backend_client(attachment, client, [](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        (void)co_await db.execute("CREATE TEMPORARY TABLE pipeline_items (id INT PRIMARY KEY, v INT NOT NULL)");
        (void)co_await db.execute("INSERT INTO pipeline_items VALUES (1, 10), (2, 20)");
        const auto session = co_await db.query("SELECT CONNECTION_ID() AS session_id");
        const auto session_id = session.front().at("session_id").as<std::uint64_t>().value();
        const std::string procedure = "pipeline_result_drain_" + std::to_string(session_id);
        // One CREATE and one CALL, not a multi-statement query. The procedure
        // returns a row set and then reports its UPDATE in the final status.
        (void)co_await db.execute("CREATE PROCEDURE " + procedure +
            "(IN item INT) BEGIN "
            "SELECT v AS previous_value FROM pipeline_items WHERE id = item; "
            "UPDATE pipeline_items SET v = v + 1 WHERE id = item; END");
        std::exception_ptr failure;
        try {
            constexpr std::string_view select = "SELECT id AS item_id, v AS item_value FROM pipeline_items WHERE id = ?";
            constexpr std::array<std::string_view, 2> item_names{"item_id", "item_value"};
            const auto check_item = [&](const db_rows& rows, int id, int value) {
                EXPECT_TRUE(std::ranges::equal(rows.column_names(), item_names));
                ASSERT_EQ(rows.size(), 1U);
                EXPECT_EQ(rows.front().at("item_id").as<int>(), id);
                EXPECT_EQ(rows.front().at("item_value").as<int>(), value);
            };
            const auto warm_rows = co_await db.query(select, 1);
            check_item(warm_rows, 1, 10);

            const std::string call = "CALL " + procedure + "(?)";
            std::optional<db_rows> empty;
            std::optional<db_rows> called;
            std::optional<db_rows> call_status;
            std::optional<db_rows> updated;
            std::optional<db_exec_result> affected;
            const auto read = [](task<db_rows> query, std::optional<db_rows>& result) -> task<void> {
                result.emplace(co_await std::move(query));
            };
            const auto write = [&]() -> task<void> {
                affected.emplace(co_await db.execute("UPDATE pipeline_items SET v = 22 WHERE id = 2"));
            };
            task_scope statements(connected.worker());
            statements.spawn(read(db.query(select, 0), empty));
            statements.spawn(read(db.query(call, 1), called));
            statements.spawn(read(db.query("SELECT ROW_COUNT() AS call_affected"), call_status));
            statements.spawn(write());
            statements.spawn(read(db.query(select, 1), updated));
            co_await statements.join();

            EXPECT_TRUE(empty.value().empty());
            EXPECT_TRUE(std::ranges::equal(empty.value().column_names(), item_names));
            const auto& call_rows = called.value();
            EXPECT_EQ(call_rows.size(), 1U);
            if (!call_rows.empty()) {
                EXPECT_EQ(call_rows.front().at("previous_value").as<int>(), 10);
            }
            const auto& call_status_rows = call_status.value();
            EXPECT_EQ(call_status_rows.size(), 1U);
            if (!call_status_rows.empty()) {
                EXPECT_EQ(call_status_rows.front().at("call_affected").as<int>(), 1);
            }
            EXPECT_EQ(affected.value().affected_rows(), 1U);
            check_item(updated.value(), 1, 11);

            const auto after = co_await db.query("SELECT CONNECTION_ID() AS session_id, v FROM pipeline_items WHERE id = 2");
            EXPECT_EQ(after.size(), 1U);
            if (!after.empty()) {
                EXPECT_EQ(after.front().at("session_id").as<std::uint64_t>(), session_id);
                EXPECT_EQ(after.front().at("v").as<int>(), 22);
            }
            // Three executions of the same SELECT and one parameterized CALL.
            const auto status = co_await db.query("SHOW SESSION STATUS WHERE Variable_name IN ('Com_stmt_execute', 'Com_stmt_prepare')");
            EXPECT_EQ(status.size(), 2U);
            if (status.size() == 2) {
                EXPECT_EQ(status[0].at("Variable_name").raw_text(), "Com_stmt_execute");
                EXPECT_EQ(status[1].at("Variable_name").raw_text(), "Com_stmt_prepare");
                EXPECT_EQ(status[0].at("Value").as<unsigned int>(), 4U);
                EXPECT_EQ(status[1].at("Value").as<unsigned int>(), 2U);
            }
            check_item(warm_rows, 1, 10);
        } catch (...) {
            failure = std::current_exception();
        }
        (void)co_await db.execute("DROP PROCEDURE " + procedure);
        if (failure) {
            std::rethrow_exception(failure);
        }
    });
}

TEST(Ruvia, db_mariadb_live_explicit_pipeline_reuses_only_prepared_no_parameter_statements) {
    using namespace ruvia;
    const auto live_config = mariadb_pipeline_test::live_config();
    if (!live_config) {
        GTEST_SKIP() << "Set RUVIA_MARIA_PREPARED_PORT to an isolated MariaDB instance (database, user and password: ruvia)";
    }

    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), *live_config);
    test::drive_backend_client(attachment, client, [](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        constexpr std::string_view cached_sql = "SELECT -41 AS v, CONNECTION_ID() AS session_id";
        constexpr std::string_view observed_sql = "SELECT -42 AS v, CONNECTION_ID() AS session_id";
        (void)co_await db.query(cached_sql);
        const auto warm = co_await db.query(cached_sql);
        EXPECT_EQ(warm.front().at("v").type(), db_value_type::signed_value);
        const auto session_id = warm.front().at("session_id").as<std::uint64_t>().value();
        (void)co_await db.query(observed_sql);

        const auto batch = co_await db.pipeline().query(observed_sql).query(cached_sql).query(observed_sql).flush();
        [&batch, session_id] {
            ASSERT_EQ(batch.size(), 3U);
            for (std::size_t i = 0; i < batch.size(); ++i) {
                SCOPED_TRACE(i);
                ASSERT_TRUE(batch[i].has_rows());
                const auto& rows = batch[i].rows();
                ASSERT_EQ(rows.size(), 1U);
                const auto row = rows.front();
                EXPECT_EQ(row.at("session_id").as<std::uint64_t>(), session_id);
                EXPECT_EQ(row.at("v").type(), i == 1U ? db_value_type::signed_value : db_value_type::string);
                EXPECT_EQ(row.at("v").as<int>(), i == 1U ? -41 : -42);
            }
        }();
    });
}

TEST(Ruvia, db_mariadb_live_prepared_call_drains_multiple_row_sets) {
    using namespace ruvia;
    const auto live_config = mariadb_pipeline_test::live_config();
    if (!live_config) {
        GTEST_SKIP() << "Set RUVIA_MARIA_PREPARED_PORT to an isolated MariaDB instance (database, user and password: ruvia)";
    }

    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), *live_config);
    test::drive_backend_client(attachment, client, [](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        const auto session = co_await db.query("SELECT CONNECTION_ID() AS session_id");
        const auto session_id = session.front().at("session_id").as<std::uint64_t>().value();
        const std::string procedure = "pipeline_out_rows_" + std::to_string(session_id);
        (void)co_await db.execute("CREATE PROCEDURE " + procedure +
            "(IN item INT, OUT doubled INT) BEGIN "
            "IF item > 0 THEN SELECT item AS v, item + 1 AS v; END IF; "
            "IF item > 1 THEN SELECT item + 2 AS later_value; END IF; "
            "SET doubled = 2 * item; END");
        std::exception_ptr failure;
        try {
            // A user variable receives the OUT value without adding a result set.
            const auto ordinary = co_await db.query("CALL " + procedure + "(?, @doubled)", 1);
            constexpr std::array<std::string_view, 2> aliases{"v", "v"};
            EXPECT_TRUE(std::ranges::equal(ordinary.column_names(), aliases));
            EXPECT_EQ(ordinary.size(), 1U);
            if (ordinary.size() == 1 && ordinary.column_names().size() == aliases.size()) {
                EXPECT_EQ(ordinary.front()[0].as<int>(), 1);
                EXPECT_EQ(ordinary.front()[1].as<int>(), 2);
            }

            // A bound OUT placeholder returns its own row set. With ordinary
            // sets as well, the one-result API must reject the complete response.
            const std::string call = "CALL " + procedure + "(?, ?)";
            for (const int item : {1, 2}) {
                SCOPED_TRACE(item);
                try {
                    (void)co_await db.query(call, item, nullptr);
                    ADD_FAILURE() << "CALL returned more than one result set";
                } catch (const std::invalid_argument& error) {
                    EXPECT_STREQ(error.what(), "SQL must not return more than one result set");
                }
                const auto after = co_await db.query("SELECT CONNECTION_ID() AS session_id, @doubled AS doubled");
                EXPECT_EQ(after.front().at("session_id").as<std::uint64_t>(), session_id);
                EXPECT_EQ(after.front().at("doubled").as<int>(), 2);
            }

            // Reuse the same prepared CALL with only the OUT result this time.
            const auto out = co_await db.query(call, -3, nullptr);
            constexpr std::array<std::string_view, 1> out_alias{"doubled"};
            EXPECT_TRUE(std::ranges::equal(out.column_names(), out_alias));
            EXPECT_EQ(out.size(), 1U);
            if (out.size() == 1) {
                EXPECT_EQ(out.front().at("doubled").as<int>(), -6);
            }
        } catch (...) {
            failure = std::current_exception();
        }
        (void)co_await db.execute("DROP PROCEDURE " + procedure);
        if (failure) {
            std::rethrow_exception(failure);
        }
    });
}

TEST(Ruvia, db_mariadb_live_prepared_stream_preserves_columns_and_releases_waiting_query) {
    using namespace ruvia;
    const auto live_config = mariadb_pipeline_test::live_config();
    if (!live_config) {
        GTEST_SKIP() << "Set RUVIA_MARIA_PREPARED_PORT to an isolated MariaDB instance (database, user and password: ruvia)";
    }
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), *live_config);
    test::drive_backend_client(attachment, client, [](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        (void)co_await db.execute("CREATE TEMPORARY TABLE cursor_items (id INT PRIMARY KEY, item_value INT NOT NULL)");
        (void)co_await db.execute("INSERT INTO cursor_items VALUES (1, 42)");

        constexpr std::string_view select = "SELECT item_value AS `Item Value`, id AS item_id FROM cursor_items WHERE id = ?";
        constexpr std::array<std::string_view, 2> column_names{"Item Value", "item_id"};
        for (const bool close_early : {false, true}) {
            for (const int id : {0, 1}) {
                SCOPED_TRACE(testing::Message() << "id=" << id << ", close_early=" << close_early);
                auto stream = co_await db.query_stream(select, id);
                const auto names = stream.column_names();
                EXPECT_TRUE(std::ranges::equal(names, column_names));
                EXPECT_TRUE(stream.active());

                const auto finish_stream = [&]() -> task<void> {
                    if (!close_early) {
                        if (id == 1) {
                            const auto row = co_await stream.read();
                            EXPECT_TRUE(row.has_value());
                            if (row) {
                                EXPECT_TRUE(std::ranges::equal(row->column_names(), column_names));
                                EXPECT_EQ(row->at("Item Value").as<int>(), 42);
                                EXPECT_EQ(row->at("item_id").as<int>(), 1);
                                EXPECT_TRUE(stream.active());
                            }
                        }
                        if (stream.active()) {
                            EXPECT_FALSE(co_await stream.read());
                        }
                    } else {
                        co_await stream.close();
                    }
                };
                std::optional<db_rows> buffered;
                const auto read_buffered = [&]() -> task<void> {
                    // The temporary table proves reuse of this exact session.
                    buffered.emplace(co_await db.query("SELECT item_value AS buffered_value FROM cursor_items WHERE id = 1"));
                };
                task_scope work(connected.worker());
                work.spawn(read_buffered());
                EXPECT_FALSE(buffered.has_value());
                work.spawn(finish_stream());
                co_await work.join();

                EXPECT_FALSE(stream.active());
                EXPECT_THROW((void)co_await stream.read(), std::logic_error);
                co_await stream.close();
                EXPECT_FALSE(stream.active());
                EXPECT_TRUE(std::ranges::equal(stream.column_names(), column_names));
                EXPECT_TRUE(std::ranges::equal(names, column_names));
                EXPECT_THROW((void)co_await stream.read(), std::logic_error);
                const auto& rows = buffered.value();
                EXPECT_EQ(rows.size(), 1U);
                if (!rows.empty()) {
                    EXPECT_EQ(rows.front().at("buffered_value").as<int>(), 42);
                }
            }
        }
    });
}

TEST(Ruvia, db_mariadb_live_native_transaction_keeps_binary_results_across_empty_reuse) {
    using namespace ruvia;
    const auto live_config = mariadb_pipeline_test::live_config();
    if (!live_config) {
        GTEST_SKIP() << "Set RUVIA_MARIA_PREPARED_PORT to an isolated MariaDB instance (database, user and password: ruvia)";
    }
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), *live_config);
    test::drive_backend_client(attachment, client, [](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        (void)co_await db.execute("CREATE TEMPORARY TABLE transaction_frames (id INT PRIMARY KEY, tag VARBINARY(8), payload BLOB) ENGINE=InnoDB");
        (void)co_await db.execute("INSERT INTO transaction_frames VALUES (1, X'6100FF', NULL), (2, NULL, X''), (3, X'', X'00806200')");

        constexpr std::string_view text_select = "SELECT id AS frame_id, tag, payload FROM transaction_frames WHERE id >= 1 ORDER BY id";
        constexpr std::string_view select = "SELECT id AS frame_id, tag, payload FROM transaction_frames WHERE id >= ? ORDER BY id";
        constexpr std::array<std::string_view, 3> names{"frame_id", "tag", "payload"};
        using field_values = std::array<std::optional<std::string_view>, 2>;
        constexpr std::array original{
            field_values{std::string_view("a\0\xff", 3), std::nullopt},
            field_values{std::nullopt, ""},
            field_values{"", std::string_view("\0\x80\x62\0", 4)},
        };
        constexpr std::array staged{
            field_values{std::string_view("\xff\0", 2), std::nullopt},
            original[2],
        };
        const auto check_row = [](const db_row& row, int id, const field_values& expected, bool /*native*/) {
            SCOPED_TRACE(id);
            EXPECT_EQ(row.at("frame_id").as<int>(), id);
            for (std::size_t i = 0; i < expected.size(); ++i) {
                const auto field = row[i + 1];
                const auto raw = field.raw_bytes();
                EXPECT_EQ(field.is_null(), !expected[i].has_value());
                EXPECT_FALSE(field.raw_text().has_value());
                if (expected[i]) {
                    EXPECT_EQ(field.type(), db_value_type::bytes);
                    EXPECT_TRUE(raw && std::ranges::equal(*raw, as_bytes(*expected[i])));
                } else {
                    EXPECT_FALSE(raw);
                }
            }
        };
        const auto check_rows = [&](const db_rows& rows, int first_id, const auto& expected, bool native) {
            EXPECT_TRUE(std::ranges::equal(rows.column_names(), names));
            ASSERT_EQ(rows.size(), expected.size());
            for (std::size_t i = 0; i < expected.size(); ++i) {
                check_row(rows[i], first_id + static_cast<int>(i), expected[i], native);
            }
        };

        const auto text = co_await db.query(text_select);
        std::optional<db_rows> initial;
        std::optional<db_rows> empty;
        std::optional<db_rows> updated;
        co_await db.in_transaction([&](db_transaction& tx) -> task<void> {
            initial.emplace(co_await tx.query(select, 1));
            empty.emplace(co_await tx.query(select, 4));
            EXPECT_TRUE(empty->empty());
            EXPECT_TRUE(std::ranges::equal(empty->column_names(), names));
            EXPECT_EQ((co_await tx.execute("UPDATE transaction_frames SET tag = X'FF00', payload = NULL WHERE id = 2")).affected_rows(), 1U);
            updated.emplace(co_await tx.query(select, 2));
            co_await tx.rollback();
        });

        const auto read_stream = [&](task<db_stream_result> query, bool native) -> task<void> {
            std::array<std::array<std::optional<ruvia::bytes>, 2>, original.size()> copied{};
            {
                auto stream = co_await std::move(query);
                EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
                for (std::size_t i = 0; i < original.size(); ++i) {
                    const auto row = co_await stream.read();
                    if (!row) {
                        ADD_FAILURE() << "Premature EOF before frame " << i + 1;
                        break;
                    }
                    check_row(*row, static_cast<int>(i) + 1, original[i], native);
                    // Stream rows borrow storage until the next read; keep only owning copies.
                    copied[i] = {row->at("tag").as<ruvia::bytes>(), row->at("payload").as<ruvia::bytes>()};
                }
                if (stream.active()) {
                    EXPECT_FALSE(co_await stream.read());
                }
            }
            for (std::size_t i = 0; i < original.size(); ++i) {
                SCOPED_TRACE(i);
                for (std::size_t j = 0; j < 2; ++j) {
                    EXPECT_EQ(copied[i][j].has_value(), original[i][j].has_value());
                    if (copied[i][j] && original[i][j]) {
                        EXPECT_TRUE(std::ranges::equal(copied[i][j]->view(), as_bytes(*original[i][j])));
                    }
                }
            }
        };
        co_await read_stream(db.query_stream(text_select), false);
        co_await read_stream(db.query_stream(select, 1), true);
        check_rows(co_await db.query(select, 1), 1, original, true);

        check_rows(text, 1, original, false);
        check_rows(*initial, 1, original, true);
        EXPECT_TRUE(empty->empty());
        EXPECT_TRUE(std::ranges::equal(empty->column_names(), names));
        check_rows(*updated, 2, staged, true);
    });
}

TEST(Ruvia, db_mariadb_live_narrow_integer_bounds_match_text_and_native_results) {
    using namespace ruvia;
    const auto live_config = mariadb_pipeline_test::live_config();
    if (!live_config) {
        GTEST_SKIP() << "Set RUVIA_MARIA_PREPARED_PORT to an isolated MariaDB instance (database, user and password: ruvia)";
    }
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), *live_config);
    test::drive_backend_client(attachment, client, [](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        (void)co_await db.execute(
            "CREATE TEMPORARY TABLE narrow_integers (id INT PRIMARY KEY, "
            "s8 TINYINT, u8 TINYINT UNSIGNED, s16 SMALLINT, u16 SMALLINT UNSIGNED, "
            "s24 MEDIUMINT, u24 MEDIUMINT UNSIGNED, s32 INT, u32 INT UNSIGNED)");
        (void)co_await db.execute(
            "INSERT INTO narrow_integers VALUES "
            "(1, -128, 255, -32768, 65535, -8388608, 16777215, -2147483648, 4294967295), "
            "(2, 127, 0, 32767, 0, 8388607, 0, 2147483647, 0)");

        constexpr std::string_view text_select = "SELECT s8, u8, s16, u16, s24, u24, s32, u32 FROM narrow_integers WHERE id >= 1 ORDER BY id";
        constexpr std::string_view native_select = "SELECT s8, u8, s16, u16, s24, u24, s32, u32 FROM narrow_integers WHERE id >= ? ORDER BY id";
        constexpr std::array<std::array<std::int64_t, 8>, 2> values{{
            {-128, 255, -32768, 65535, -8388608, 16777215, -2147483648LL, 4294967295LL},
            {127, 0, 32767, 0, 8388607, 0, 2147483647, 0},
        }};
        const auto check_row = [&](const db_row& row, std::size_t index, bool native) {
            SCOPED_TRACE(index);
            const auto& expected = values[index];
            for (std::size_t column = 0; column < expected.size(); ++column) {
                SCOPED_TRACE(column);
                EXPECT_EQ(row[column].type(), native ? (column % 2 == 0 ? db_value_type::signed_value : db_value_type::unsigned_value) : db_value_type::string);
                EXPECT_EQ(row[column].as<std::int64_t>(), expected[column]);
                EXPECT_EQ(row[column].as<std::string>(), std::to_string(expected[column]));
            }
            EXPECT_EQ(row.at("s8").as<std::int8_t>(), expected[0]);
            EXPECT_EQ(row.at("u8").as<std::uint8_t>(), expected[1]);
            EXPECT_EQ(row.at("s16").as<std::int16_t>(), expected[2]);
            EXPECT_EQ(row.at("u16").as<std::uint16_t>(), expected[3]);
            EXPECT_EQ(row.at("s32").as<std::int32_t>(), expected[6]);
            EXPECT_EQ(row.at("u32").as<std::uint32_t>(), expected[7]);
            EXPECT_THROW((void)row.at("s24").as<std::int16_t>(), conversion_error);
            if (index == 0) {
                EXPECT_THROW((void)row.at("s8").as<std::uint8_t>(), conversion_error);
                EXPECT_THROW((void)row.at("u8").as<std::int8_t>(), conversion_error);
                EXPECT_THROW((void)row.at("u16").as<std::int16_t>(), conversion_error);
                EXPECT_THROW((void)row.at("u24").as<std::uint16_t>(), conversion_error);
                EXPECT_THROW((void)row.at("u32").as<std::int32_t>(), conversion_error);
            }
        };
        const auto check_buffered = [&](const db_rows& rows, bool native) {
            ASSERT_EQ(rows.size(), values.size());
            for (std::size_t index = 0; index < rows.size(); ++index) {
                check_row(rows[index], index, native);
            }
        };
        const auto check_stream = [&](db_stream_result stream, bool native) -> task<void> {
            for (std::size_t index = 0; index < values.size(); ++index) {
                const auto row = co_await stream.read();
                if (!row) {
                    ADD_FAILURE() << "Premature EOF before row " << index;
                    co_return;
                }
                check_row(*row, index, native);
            }
            EXPECT_FALSE(co_await stream.read());
        };

        // The same parameterless query starts in text and then promotes to native preparation.
        check_buffered(co_await db.query(text_select), false);
        check_buffered(co_await db.query(text_select), true);
        co_await check_stream(co_await db.query_stream(text_select), false);
        co_await check_stream(co_await db.query_stream(native_select, 1), true);
    });
}

TEST(Ruvia, db_mariadb_live_case_integer_aliases_preserve_exact_values_in_all_result_modes) {
    using namespace ruvia;
    const auto live_config = mariadb_pipeline_test::live_config();
    if (!live_config) {
        GTEST_SKIP() << "Set RUVIA_MARIA_PREPARED_PORT to an isolated MariaDB instance (database, user and password: ruvia)";
    }
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), *live_config);
    test::drive_backend_client(attachment, client, [](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        constexpr std::string_view native_select =
            "SELECT CAST(CASE sample WHEN 1 THEN -9223372036854775808 WHEN 3 THEN 9007199254740993 END AS SIGNED) AS `Signed Choice`, "
            "CAST(CASE sample WHEN 1 THEN 18446744073709551615 WHEN 2 THEN 9223372036854775809 END AS UNSIGNED) AS `Unsigned Choice` "
            "FROM (SELECT 1 AS sample UNION ALL SELECT 2 UNION ALL SELECT 3) AS samples ORDER BY sample LIMIT ?";
        constexpr auto text_select = native_select.substr(0, native_select.rfind(" LIMIT ?"));
        static constexpr std::array<std::string_view, 2> names{"Signed Choice", "Unsigned Choice"};
        struct expected_row final {
            std::optional<std::int64_t> signed_value_{};
            std::optional<std::uint64_t> unsigned_value_{};
            std::optional<std::string_view> signed_text_{};
            std::optional<std::string_view> unsigned_text_{};
        };
        static constexpr std::array<expected_row, 3> expected{{
            {INT64_MIN, UINT64_MAX, "-9223372036854775808", "18446744073709551615"},
            {std::nullopt, 9223372036854775809ULL, std::nullopt, "9223372036854775809"},
            {9007199254740993LL, std::nullopt, "9007199254740993", std::nullopt},
        }};
        const auto check_row = [](const db_row& row, std::size_t index, bool native) -> void {
            SCOPED_TRACE(index);
            ASSERT_TRUE(std::ranges::equal(row.column_names(), names));
            const auto signed_field = row.at(names[0]);
            const auto unsigned_field = row.at(names[1]);
            const auto& values = expected[index];
            const auto signed_type = native ? db_value_type::signed_value : db_value_type::string;
            const auto unsigned_type = native ? db_value_type::unsigned_value : db_value_type::string;
            EXPECT_EQ(signed_field.type(), values.signed_value_ ? signed_type : db_value_type::null);
            EXPECT_EQ(unsigned_field.type(), values.unsigned_value_ ? unsigned_type : db_value_type::null);
            EXPECT_EQ(signed_field.as<std::int64_t>(), values.signed_value_);
            EXPECT_EQ(unsigned_field.as<std::uint64_t>(), values.unsigned_value_);
            EXPECT_EQ(signed_field.as<std::string>(), values.signed_text_);
            EXPECT_EQ(unsigned_field.as<std::string>(), values.unsigned_text_);
        };
        const auto check_buffered = [&check_row](const db_rows& rows, bool native) -> void {
            SCOPED_TRACE(native ? "buffered prepared" : "buffered text");
            EXPECT_TRUE(std::ranges::equal(rows.column_names(), names));
            ASSERT_EQ(rows.size(), expected.size());
            for (std::size_t index = 0; index < expected.size(); ++index) {
                check_row(rows[index], index, native);
            }
        };
        const auto check_stream = [&check_row](db_stream_result stream, bool native) -> task<void> {
            SCOPED_TRACE(native ? "streamed prepared" : "streamed text");
            EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
            for (std::size_t index = 0; index < expected.size(); ++index) {
                const auto row = co_await stream.read();
                if (!row) {
                    ADD_FAILURE() << "Premature EOF before row " << index;
                    co_return;
                }
                check_row(*row, index, native);
            }
            EXPECT_FALSE(co_await stream.read());
        };

        check_buffered(co_await db.query(text_select), false);
        check_buffered(co_await db.query(native_select, expected.size()), true);
        co_await check_stream(co_await db.query_stream(text_select), false);
        co_await check_stream(co_await db.query_stream(native_select, expected.size()), true);
    });
}

TEST(Ruvia, db_mariadb_live_year_metadata_matches_text_and_native_results) {
    using namespace ruvia;
    const auto live_config = mariadb_pipeline_test::live_config();
    if (!live_config) {
        GTEST_SKIP() << "Set RUVIA_MARIA_PREPARED_PORT to an isolated MariaDB instance (database, user and password: ruvia)";
    }
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), *live_config);
    test::drive_backend_client(attachment, client, [](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        (void)co_await db.execute("CREATE TEMPORARY TABLE model_years (id INT PRIMARY KEY, model_year YEAR)");
        (void)co_await db.execute("INSERT INTO model_years VALUES (1, 0), (2, 1901), (3, 2155), (4, NULL)");

        // COALESCE preserves the server's YEAR type and removes ZEROFILL.
        constexpr std::string_view text_select =
            "SELECT model_year AS stored_year, COALESCE(model_year, NULL) AS selected_year FROM model_years WHERE id >= 1 ORDER BY id";
        constexpr std::string_view native_select =
            "SELECT model_year AS stored_year, COALESCE(model_year, NULL) AS selected_year FROM model_years WHERE id >= ? ORDER BY id";
        constexpr std::array<std::string_view, 2> names{"stored_year", "selected_year"};
        constexpr std::array<std::optional<std::uint16_t>, 4> years{0, 1901, 2155, std::nullopt};
        constexpr std::array<std::optional<std::string_view>, 4> padded{"0000", "1901", "2155", std::nullopt};
        constexpr std::array<std::optional<std::string_view>, 4> unpadded{"0", "1901", "2155", std::nullopt};
        const auto check_row = [&](const db_row& row, std::size_t index, bool native) {
            SCOPED_TRACE(index);
            ASSERT_TRUE(std::ranges::equal(row.column_names(), names));
            const auto stored = row.at("stored_year");
            const auto selected = row.at("selected_year");
            EXPECT_EQ(stored.type(), years[index] ? db_value_type::string : db_value_type::null);
            EXPECT_EQ(selected.type(), years[index] ? (native ? db_value_type::unsigned_value : db_value_type::string) : db_value_type::null);
            EXPECT_EQ(stored.raw_text(), padded[index]);
            EXPECT_EQ(selected.as<std::string>(), unpadded[index]);
            EXPECT_EQ(stored.as<std::uint16_t>(), years[index]);
            EXPECT_EQ(selected.as<std::uint16_t>(), years[index]);
        };
        const auto check_buffered = [&](const db_rows& rows, bool native) {
            ASSERT_EQ(rows.size(), years.size());
            for (std::size_t index = 0; index < years.size(); ++index) {
                check_row(rows[index], index, native);
            }
        };

        check_buffered(co_await db.query(text_select), false);
        check_buffered(co_await db.query(native_select, 1), true);
        auto stream = co_await db.query_stream(native_select, 1);
        EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
        for (std::size_t index = 0; index < years.size(); ++index) {
            const auto row = co_await stream.read();
            if (!row) {
                ADD_FAILURE() << "Premature EOF before YEAR row " << index;
                co_return;
            }
            check_row(*row, index, true);
        }
        EXPECT_FALSE(co_await stream.read());
    });
}

TEST(Ruvia, db_mariadb_live_fixed_width_values_match_text_and_native_results) {
    using namespace ruvia;
    const auto live_config = mariadb_pipeline_test::live_config();
    if (!live_config) {
        GTEST_SKIP() << "Set RUVIA_MARIA_PREPARED_PORT to an isolated MariaDB instance (database, user and password: ruvia)";
    }
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), *live_config);
    test::drive_backend_client(attachment, client, [](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        (void)co_await db.execute("CREATE TEMPORARY TABLE fixed_values (id INT PRIMARY KEY, label CHAR(4) CHARACTER SET utf8mb4 COLLATE utf8mb4_bin, token BINARY(5))");
        (void)co_await db.execute("INSERT INTO fixed_values VALUES (1, ' a ', X'410020'), (2, ' ', X''), (3, NULL, NULL)");

        constexpr std::string_view text_select = "SELECT label, token FROM fixed_values WHERE id >= 1 ORDER BY id";
        // Keep both parameterless queries on the text protocol, even with statement caching.
        constexpr std::string_view padded_text_select = "SELECT label, token FROM fixed_values WHERE id >= 1 ORDER BY id ASC";
        constexpr std::string_view native_select = "SELECT label, token FROM fixed_values WHERE id >= ? ORDER BY id";
        constexpr std::array<std::string_view, 2> names{"label", "token"};
        constexpr std::array<std::optional<std::string_view>, 3> trimmed{" a", "", std::nullopt};
        constexpr std::array<std::optional<std::string_view>, 3> padded{" a  ", "    ", std::nullopt};
        constexpr std::array<std::optional<std::string_view>, 3> tokens{std::string_view("A\0 \0\0", 5), std::string_view("\0\0\0\0\0", 5), std::nullopt};
        const auto check_row = [&](const db_row& row, std::size_t index, bool pad, bool /*native*/) {
            SCOPED_TRACE(index);
            const auto label = row.at("label");
            const auto token = row.at("token");
            const auto expected_label = (pad ? padded : trimmed)[index];
            EXPECT_EQ(label.type(), expected_label ? db_value_type::string : db_value_type::null);
            EXPECT_EQ(label.raw_text(), expected_label);
            EXPECT_EQ(token.type(), tokens[index] ? db_value_type::bytes : db_value_type::null);
            EXPECT_FALSE(token.raw_text().has_value());
            const auto raw = token.raw_bytes();
            if (tokens[index]) {
                EXPECT_TRUE(raw && std::ranges::equal(*raw, as_bytes(*tokens[index])));
            } else {
                EXPECT_FALSE(raw);
            }
        };
        const auto check_buffered = [&](const db_rows& rows, bool pad, bool native) {
            EXPECT_TRUE(std::ranges::equal(rows.column_names(), names));
            ASSERT_EQ(rows.size(), tokens.size());
            for (std::size_t index = 0; index < tokens.size(); ++index) {
                check_row(rows[index], index, pad, native);
            }
        };

        for (const bool pad : {false, true}) {
            SCOPED_TRACE(pad);
            (void)co_await db.execute(pad ? "SET SESSION sql_mode = 'PAD_CHAR_TO_FULL_LENGTH'" : "SET SESSION sql_mode = ''");
            check_buffered(co_await db.query(pad ? padded_text_select : text_select), pad, false);
            check_buffered(co_await db.query(native_select, 1), pad, true);
            auto stream = co_await db.query_stream(native_select, 1);
            EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
            for (std::size_t index = 0; index < tokens.size(); ++index) {
                const auto row = co_await stream.read();
                if (!row) {
                    ADD_FAILURE() << "Premature EOF before fixed-width row " << index;
                    co_return;
                }
                check_row(*row, index, pad, true);
            }
            EXPECT_FALSE(co_await stream.read());
        }
    });
}

TEST(Ruvia, db_mariadb_live_enum_and_set_match_text_and_prepared_stream_results) {
    using namespace ruvia;
    const auto live_config = mariadb_pipeline_test::live_config();
    if (!live_config) {
        GTEST_SKIP() << "Set RUVIA_MARIA_PREPARED_PORT to an isolated MariaDB instance (database, user and password: ruvia)";
    }
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), *live_config);
    test::drive_backend_client(attachment, client, [](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        (void)co_await db.execute(
            "CREATE TEMPORARY TABLE enum_set_values ("
            "id INT PRIMARY KEY, state ENUM('ready', '', 'draft'), tags SET('zulu', 'alpha', 'mike')) "
            "DEFAULT CHARACTER SET utf8mb4 COLLATE utf8mb4_bin");
        // The server emits selected members in declaration order, not input or lexical order.
        (void)co_await db.execute(
            "INSERT INTO enum_set_values VALUES (1, 'draft', 'mike,zulu,alpha'), (2, NULL, ''), (3, '', NULL)");

        constexpr std::string_view text_select = "SELECT state, tags FROM enum_set_values ORDER BY id";
        constexpr std::string_view native_select = "SELECT state, tags FROM enum_set_values WHERE id >= ? ORDER BY id";
        constexpr std::array<std::string_view, 2> names{"state", "tags"};
        using row_values = std::array<std::optional<std::string_view>, names.size()>;
        constexpr std::array expected{row_values{"draft", "zulu,alpha,mike"}, row_values{std::nullopt, ""}, row_values{"", std::nullopt}};
        const auto check_row = [&](const db_row& row, std::size_t index) {
            SCOPED_TRACE(index);
            for (std::size_t column = 0; column < names.size(); ++column) {
                SCOPED_TRACE(names[column]);
                const auto field = row.at(names[column]);
                const auto value = expected[index][column];
                EXPECT_EQ(field.type(), value ? db_value_type::string : db_value_type::null);
                EXPECT_EQ(field.raw_text(), value);
            }
        };
        const auto check_buffered = [&](const db_rows& rows) {
            EXPECT_TRUE(std::ranges::equal(rows.column_names(), names));
            ASSERT_EQ(rows.size(), expected.size());
            for (std::size_t index = 0; index < expected.size(); ++index) {
                check_row(rows[index], index);
            }
        };
        {
            SCOPED_TRACE("buffered text");
            check_buffered(co_await db.query(text_select));
        }
        {
            SCOPED_TRACE("buffered prepared");
            check_buffered(co_await db.query(native_select, 1));
        }
        SCOPED_TRACE("streamed prepared");
        auto stream = co_await db.query_stream(native_select, 1);
        EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
        for (std::size_t index = 0; index < expected.size(); ++index) {
            const auto row = co_await stream.read();
            if (!row) {
                ADD_FAILURE() << "Premature EOF before ENUM/SET row " << index;
                co_return;
            }
            check_row(*row, index);
        }
        EXPECT_FALSE(co_await stream.read());
    });
}

TEST(Ruvia, db_mariadb_live_session_time_zone_preserves_timestamp_instant_and_datetime_wall_time) {
    using namespace ruvia;
    using namespace std::chrono;
    const auto live_config = mariadb_pipeline_test::live_config();
    if (!live_config) {
        GTEST_SKIP() << "Set RUVIA_MARIA_PREPARED_PORT to an isolated MariaDB instance (database, user and password: ruvia)";
    }
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), *live_config);
    test::drive_backend_client(attachment, client, [](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = seconds(5)});
        constexpr std::string_view set_utc = "SET SESSION time_zone = '+00:00'";
        (void)co_await db.execute(set_utc);
        (void)co_await db.execute(
            "CREATE TEMPORARY TABLE session_temporal_values (id INT PRIMARY KEY, ts TIMESTAMP NOT NULL, dt DATETIME NOT NULL)");
        (void)co_await db.execute(
            "INSERT INTO session_temporal_values VALUES (1, '2024-01-02 01:20:30', '2024-01-02 01:20:30')");

        constexpr std::string_view text_select =
            "SELECT ts, dt, CAST(ts AS CHAR) AS ts_text, CAST(dt AS CHAR) AS dt_text, "
            "UNIX_TIMESTAMP(ts) AS ts_epoch, UNIX_TIMESTAMP(dt) AS dt_epoch FROM session_temporal_values";
        const auto prepared_select = std::string(text_select) + " WHERE id = ?";
        constexpr auto stored = sys_days{year{2024} / January / 2} + hours(1) + minutes(20) + seconds(30);
        constexpr std::string_view wall_text = "2024-01-02 01:20:30";
        struct zone_case final {
            std::string_view set_zone_{};
            minutes offset_{};
            std::string_view timestamp_text_{};
        };
        constexpr std::array zones{
            zone_case{set_utc, minutes(0), wall_text},
            zone_case{"SET SESSION time_zone = '-03:30'", minutes(-210), "2024-01-01 21:50:30"},
            zone_case{"SET SESSION time_zone = '+05:45'", minutes(345), "2024-01-02 07:05:30"},
        };
        for (const auto& zone : zones) {
            SCOPED_TRACE(zone.set_zone_);
            (void)co_await db.execute(zone.set_zone_);
            const auto check_row = [&](const db_row& row, bool native) {
                const auto timestamp = row.at("ts");
                const auto datetime = row.at("dt");
                EXPECT_EQ(row.at("ts_text").raw_text(), zone.timestamp_text_);
                EXPECT_EQ(row.at("dt_text").raw_text(), wall_text);
                if (native) {
                    EXPECT_EQ(timestamp.type(), db_value_type::utc_microseconds);
                    EXPECT_EQ(datetime.type(), db_value_type::utc_microseconds);
                    EXPECT_FALSE(timestamp.raw_text().has_value());
                    EXPECT_FALSE(datetime.raw_text().has_value());
                } else {
                    EXPECT_EQ(timestamp.type(), db_value_type::string);
                    EXPECT_EQ(datetime.type(), db_value_type::string);
                    EXPECT_EQ(timestamp.raw_text(), zone.timestamp_text_);
                    EXPECT_EQ(datetime.raw_text(), wall_text);
                }
                // Neither wire representation carries an offset. as<utc_seconds>()
                // interprets the displayed wall time as UTC, not the stored instant.
                EXPECT_EQ(timestamp.as<ruvia::utc_seconds>(), stored + zone.offset_);
                EXPECT_EQ(datetime.as<ruvia::utc_seconds>(), stored);
                EXPECT_EQ(row.at("ts_epoch").as<std::int64_t>(), stored.time_since_epoch().count());
                EXPECT_EQ(row.at("dt_epoch").as<std::int64_t>(), (stored - zone.offset_).time_since_epoch().count());
            };
            const auto check_buffered = [&](const db_rows& rows, bool native) {
                ASSERT_EQ(rows.size(), 1U);
                check_row(rows.front(), native);
            };
            {
                SCOPED_TRACE("buffered text");
                check_buffered(co_await db.query(text_select), false);
            }
            {
                SCOPED_TRACE("buffered prepared");
                check_buffered(co_await db.query(prepared_select, 1), true);
            }
            for (const bool prepared : {false, true}) {
                SCOPED_TRACE(prepared ? "streamed prepared" : "streamed text");
                auto stream = prepared ? co_await db.query_stream(prepared_select, 1) : co_await db.query_stream(text_select);
                const auto row = co_await stream.read();
                if (!row) {
                    ADD_FAILURE() << "Expected the session's temporal values";
                    co_return;
                }
                check_row(*row, prepared);
                EXPECT_FALSE(co_await stream.read());
            }
        }
        (void)co_await db.execute(set_utc);
    });
}

TEST(Ruvia, db_mariadb_live_timestamp_zero_precision_truncates_fraction_in_all_result_modes) {
    using namespace ruvia;
    using namespace std::chrono;
    const auto live_config = mariadb_pipeline_test::live_config();
    if (!live_config) {
        GTEST_SKIP() << "Set RUVIA_MARIA_PREPARED_PORT to an isolated MariaDB instance (database, user and password: ruvia)";
    }
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), *live_config);
    test::drive_backend_client(attachment, client, [](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = seconds(5)});
        // Select truncation explicitly by leaving TIME_ROUND_FRACTIONAL out.
        (void)co_await db.execute("SET SESSION sql_mode = 'STRICT_TRANS_TABLES'");
        (void)co_await db.execute("CREATE TEMPORARY TABLE second_precision (id INT PRIMARY KEY, recorded TIMESTAMP(0) NOT NULL)");
        (void)co_await db.execute("INSERT INTO second_precision VALUES (1, '2024-04-18 12:34:59.999999')");

        constexpr std::string_view text_select = "SELECT recorded FROM second_precision WHERE id = 1";
        constexpr std::string_view native_select = "SELECT recorded FROM second_precision WHERE id = ?";
        constexpr auto stored = sys_days{year{2024} / April / 18} + hours(12) + minutes(34) + seconds(59);
        const auto check_row = [&](const db_row& row, bool native) {
            const auto field = row.at("recorded");
            if (native) {
                EXPECT_EQ(field.type(), db_value_type::utc_microseconds);
                EXPECT_FALSE(field.raw_text().has_value());
                EXPECT_EQ(field.as<std::string>(), "2024-04-18T12:34:59Z");
            } else {
                EXPECT_EQ(field.type(), db_value_type::string);
                EXPECT_EQ(field.raw_text(), "2024-04-18 12:34:59");
            }
            EXPECT_EQ(field.as<ruvia::utc_seconds>(), stored);
        };
        const auto check_buffered = [&](const db_rows& rows, bool native) {
            ASSERT_EQ(rows.size(), 1U);
            check_row(rows.front(), native);
        };
        {
            SCOPED_TRACE("buffered text");
            check_buffered(co_await db.query(text_select), false);
        }
        {
            SCOPED_TRACE("buffered prepared");
            check_buffered(co_await db.query(native_select, 1), true);
        }
        for (const bool prepared : {false, true}) {
            SCOPED_TRACE(prepared ? "streamed prepared" : "streamed text");
            auto stream = prepared ? co_await db.query_stream(native_select, 1) : co_await db.query_stream(text_select);
            const auto row = co_await stream.read();
            EXPECT_TRUE(row);
            if (row) {
                check_row(*row, prepared);
            }
            EXPECT_FALSE(co_await stream.read());
        }
    });
}

TEST(Ruvia, db_mariadb_live_nullable_date_and_time_aliases_keep_native_result_metadata) {
    using namespace ruvia;
    using namespace std::chrono;
    const auto live_config = mariadb_pipeline_test::live_config();
    if (!live_config) {
        GTEST_SKIP() << "Set RUVIA_MARIA_PREPARED_PORT to an isolated MariaDB instance (database, user and password: ruvia)";
    }
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), *live_config);
    test::drive_backend_client(attachment, client, [](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = seconds(5)});
        (void)co_await db.execute(
            "CREATE TEMPORARY TABLE temporal_aliases (id INT PRIMARY KEY, finished_at DATETIME, measured TIME(2), estimated TIME(4))");
        (void)co_await db.execute(
            "INSERT INTO temporal_aliases VALUES (1, '2024-02-29 12:34:56', '33:15:00.25', NULL), "
            "(2, NULL, '00:00:00', NULL), (3, '2024-03-01 00:00:00', NULL, NULL), "
            "(4, '2024-03-02 12:34:56', NULL, '-01:02:03.0040')");

        constexpr std::string_view select =
            "SELECT CAST(finished_at AS DATE) AS `Finish Date`, COALESCE(measured, estimated) AS `Elapsed Time`, "
            "EXTRACT(DAY FROM finished_at) AS `Day of Month` FROM temporal_aliases WHERE id >= ";
        const auto text_select = std::string(select) + "1 ORDER BY id";
        const auto native_select = std::string(select) + "? ORDER BY id";
        static constexpr std::array<std::string_view, 3> names{"Finish Date", "Elapsed Time", "Day of Month"};
        struct expected_row final {
            std::optional<civil_date> date_;
            std::optional<std::string_view> elapsed_;
        };
        // COALESCE promotes TIME(2) to TIME(4). The resulting zero duration is
        // non-NULL even when the DATE and extracted day in that row are NULL.
        static constexpr std::array<expected_row, 4> expected{{
            {year{2024} / February / 29, "33:15:00.2500"},
            {std::nullopt, "00:00:00.0000"},
            {year{2024} / March / 1, std::nullopt},
            {year{2024} / March / 2, "-01:02:03.0040"},
        }};
        const auto check_row = [](const db_row& row, std::size_t index, bool native) -> void {
            SCOPED_TRACE(index);
            const auto date = row.at(names[0]);
            const auto elapsed = row.at(names[1]);
            const auto day_number = row.at(names[2]);
            const auto& values = expected[index];
            EXPECT_EQ(date.type(), values.date_ ? (native ? db_value_type::civil_date : db_value_type::string) : db_value_type::null);
            EXPECT_EQ(date.as<civil_date>(), values.date_);
            EXPECT_EQ(elapsed.type(), values.elapsed_ ? db_value_type::string : db_value_type::null);
            EXPECT_EQ(elapsed.raw_text(), values.elapsed_);
            const auto day_type = native ? db_value_type::signed_value : db_value_type::string;
            EXPECT_EQ(day_number.type(), values.date_ ? day_type : db_value_type::null);
            const auto expected_day = values.date_ ? std::optional(static_cast<unsigned>(values.date_->day())) : std::nullopt;
            EXPECT_EQ(day_number.as<unsigned>(), expected_day);
        };
        const auto check_buffered = [&check_row](const db_rows& rows, bool native) -> void {
            SCOPED_TRACE(native ? "buffered prepared" : "buffered text");
            ASSERT_TRUE(std::ranges::equal(rows.column_names(), names));
            ASSERT_EQ(rows.size(), expected.size());
            for (std::size_t index = 0; index < expected.size(); ++index) {
                check_row(rows[index], index, native);
            }
        };
        check_buffered(co_await db.query(text_select), false);
        check_buffered(co_await db.query(native_select, 1), true);

        for (const bool native : {false, true}) {
            SCOPED_TRACE(native ? "streamed prepared" : "streamed text");
            auto stream = native ? co_await db.query_stream(native_select, 1) : co_await db.query_stream(text_select);
            EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
            for (std::size_t index = 0; index < expected.size(); ++index) {
                const auto row = co_await stream.read();
                if (!row) {
                    ADD_FAILURE() << "Premature EOF before temporal row " << index;
                    co_return;
                }
                check_row(*row, index, native);
            }
            EXPECT_FALSE(co_await stream.read());
        }
    });
}

TEST(Ruvia, db_mariadb_live_decimal_scale_and_padding_match_buffered_and_prepared_stream_results) {
    using namespace ruvia;
    const auto live_config = mariadb_pipeline_test::live_config();
    if (!live_config) {
        GTEST_SKIP() << "Set RUVIA_MARIA_PREPARED_PORT to an isolated MariaDB instance (database, user and password: ruvia)";
    }
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), *live_config);
    test::drive_backend_client(attachment, client, [](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        (void)co_await db.execute(
            "CREATE TEMPORARY TABLE decimal_values ("
            "id INT PRIMARY KEY, balance DECIMAL(65,30), charge DECIMAL(8,3) UNSIGNED ZEROFILL)");
        (void)co_await db.execute(
            "INSERT INTO decimal_values VALUES "
            "(1, -12345678901234567890123456789012345.123456789012345678901234567890, 12.5), "
            "(2, NULL, 0), (3, 0, NULL)");

        constexpr std::string_view text_select =
            "SELECT balance, charge, CAST(charge AS DECIMAL(9,5)) AS adjusted FROM decimal_values WHERE id >= 1 ORDER BY id";
        constexpr std::string_view native_select =
            "SELECT balance, charge, CAST(charge AS DECIMAL(9,5)) AS adjusted FROM decimal_values WHERE id >= ? ORDER BY id";
        constexpr std::array<std::string_view, 3> names{"balance", "charge", "adjusted"};
        using row_values = std::array<std::optional<std::string_view>, names.size()>;
        constexpr std::array expected{
            row_values{"-12345678901234567890123456789012345.123456789012345678901234567890", "00012.500", "12.50000"},
            row_values{std::nullopt, "00000.000", "0.00000"},
            row_values{"0.000000000000000000000000000000", std::nullopt, std::nullopt},
        };
        const auto check_row = [&](const db_row& row, std::size_t index) {
            SCOPED_TRACE(index);
            for (std::size_t column = 0; column < names.size(); ++column) {
                SCOPED_TRACE(names[column]);
                const auto field = row.at(names[column]);
                const auto value = expected[index][column];
                if (column == 2) {
                    EXPECT_EQ(field.type(), value ? db_value_type::decimal : db_value_type::null);
                    EXPECT_FALSE(field.raw_text().has_value());
                    EXPECT_EQ(field.as<std::string>(), value);
                } else {
                    EXPECT_EQ(field.type(), value ? db_value_type::string : db_value_type::null);
                    EXPECT_EQ(field.raw_text(), value);
                }
            }
        };
        const auto check_buffered = [&](const db_rows& rows) {
            EXPECT_TRUE(std::ranges::equal(rows.column_names(), names));
            ASSERT_EQ(rows.size(), expected.size());
            for (std::size_t index = 0; index < expected.size(); ++index) {
                check_row(rows[index], index);
            }
        };
        {
            SCOPED_TRACE("buffered text");
            check_buffered(co_await db.query(text_select));
        }
        {
            SCOPED_TRACE("buffered prepared");
            check_buffered(co_await db.query(native_select, 1));
        }
        SCOPED_TRACE("streamed prepared");
        auto stream = co_await db.query_stream(native_select, 1);
        EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
        for (std::size_t index = 0; index < expected.size(); ++index) {
            const auto row = co_await stream.read();
            if (!row) {
                ADD_FAILURE() << "Premature EOF before DECIMAL row " << index;
                co_return;
            }
            check_row(*row, index);
        }
        EXPECT_FALSE(co_await stream.read());
    });
}

TEST(Ruvia, db_mariadb_live_nullable_decimal_sign_keeps_its_alias_and_integer_type) {
    using namespace ruvia;
    const auto live_config = mariadb_pipeline_test::live_config();
    if (!live_config) {
        GTEST_SKIP() << "Set RUVIA_MARIA_PREPARED_PORT to an isolated MariaDB instance (database, user and password: ruvia)";
    }
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), *live_config);
    test::drive_backend_client(attachment, client, [](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        (void)co_await db.execute(
            "CREATE TEMPORARY TABLE decimal_sign_samples (id INT PRIMARY KEY, amount DECIMAL(6,3))");
        (void)co_await db.execute(
            "INSERT INTO decimal_sign_samples VALUES (1, -0.125), (2, NULL), (3, 0), (4, 0.125)");

        constexpr std::string_view native_select =
            "SELECT SIGN(amount) AS `Amount Sign`, amount AS `Exact Amount` "
            "FROM decimal_sign_samples ORDER BY id LIMIT ?";
        constexpr auto text_select = native_select.substr(0, native_select.rfind(" LIMIT ?"));
        static constexpr std::array<std::string_view, 2> names{"Amount Sign", "Exact Amount"};
        struct expected_row final {
            std::optional<std::int64_t> sign_;
            std::optional<std::string_view> amount_;
        };
        static constexpr std::array<expected_row, 4> expected{{
            {-1, "-0.125"},
            {std::nullopt, std::nullopt},
            {0, "0.000"},
            {1, "0.125"},
        }};
        const auto check_row = [](const db_row& row, std::size_t index, bool native) -> void {
            SCOPED_TRACE(index);
            ASSERT_TRUE(std::ranges::equal(row.column_names(), names));
            const auto sign = row.at(names[0]);
            const auto amount = row.at(names[1]);
            const auto& values = expected[index];
            const auto sign_type = native ? db_value_type::signed_value : db_value_type::string;
            EXPECT_EQ(sign.type(), values.sign_ ? sign_type : db_value_type::null);
            EXPECT_EQ(sign.as<std::int64_t>(), values.sign_);
            EXPECT_EQ(amount.type(), values.amount_ ? db_value_type::decimal : db_value_type::null);
            EXPECT_FALSE(amount.raw_text().has_value());
            EXPECT_EQ(amount.as<std::string>(), values.amount_);
        };
        const auto check_buffered = [&check_row](const db_rows& rows, bool native) -> void {
            SCOPED_TRACE(native ? "buffered prepared" : "buffered text");
            ASSERT_TRUE(std::ranges::equal(rows.column_names(), names));
            ASSERT_EQ(rows.size(), expected.size());
            for (std::size_t index = 0; index < expected.size(); ++index) {
                check_row(rows[index], index, native);
            }
        };
        const auto check_stream = [&check_row](db_stream_result stream, bool native) -> task<void> {
            SCOPED_TRACE(native ? "streamed prepared" : "streamed text");
            EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
            for (std::size_t index = 0; index < expected.size(); ++index) {
                const auto row = co_await stream.read();
                if (!row) {
                    ADD_FAILURE() << "Premature EOF before decimal sign row " << index;
                    co_return;
                }
                check_row(*row, index, native);
            }
            EXPECT_FALSE(co_await stream.read());
        };

        check_buffered(co_await db.query(text_select), false);
        check_buffered(co_await db.query(native_select, expected.size()), true);
        co_await check_stream(co_await db.query_stream(text_select), false);
        co_await check_stream(co_await db.query_stream(native_select, expected.size()), true);
    });
}

TEST(Ruvia, db_mariadb_live_native_modulo_preserves_decimal_scale_integer_type_and_nulls) {
    using namespace ruvia;
    const auto live_config = mariadb_pipeline_test::live_config();
    if (!live_config) {
        GTEST_SKIP() << "Set RUVIA_MARIA_PREPARED_PORT to an isolated MariaDB instance (database, user and password: ruvia)";
    }
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), *live_config);
    test::drive_backend_client(attachment, client, [](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        (void)co_await db.execute(
            "CREATE TEMPORARY TABLE modulo_samples (id INT PRIMARY KEY, amount DECIMAL(6,3), units INT)");
        (void)co_await db.execute(
            "INSERT INTO modulo_samples VALUES (1, 7.250, -8), (2, -7.250, 8), "
            "(3, NULL, 6), (4, 6.000, NULL)");

        constexpr std::string_view select =
            "SELECT MOD(amount, 3) AS `Decimal Remainder`, MOD(units, 3) AS `Integer Remainder` "
            "FROM modulo_samples WHERE id >= ? ORDER BY id";
        static constexpr std::array<std::string_view, 2> names{"Decimal Remainder", "Integer Remainder"};
        struct expected_row final {
            std::optional<std::string_view> decimal_;
            std::optional<std::int64_t> integer_;
        };
        static constexpr std::array<expected_row, 4> expected{{
            {"1.250", -2},
            {"-1.250", 2},
            {std::nullopt, 0},
            {"0.000", std::nullopt},
        }};
        const auto check_row = [](const db_row& row, std::size_t index) {
            SCOPED_TRACE(index);
            ASSERT_TRUE(std::ranges::equal(row.column_names(), names));
            const auto decimal_field = row.at(names[0]);
            const auto integer = row.at(names[1]);
            const auto& values = expected[index];
            EXPECT_EQ(decimal_field.type(), values.decimal_ ? db_value_type::decimal : db_value_type::null);
            EXPECT_FALSE(decimal_field.raw_text().has_value());
            EXPECT_EQ(decimal_field.as<std::string>(), values.decimal_);
            EXPECT_EQ(integer.type(), values.integer_ ? db_value_type::signed_value : db_value_type::null);
            EXPECT_EQ(integer.as<std::int64_t>(), values.integer_);
        };

        {
            SCOPED_TRACE("buffered prepared");
            const auto rows = co_await db.query(select, 1);
            EXPECT_TRUE(std::ranges::equal(rows.column_names(), names));
            EXPECT_EQ(rows.size(), expected.size());
            for (std::size_t index = 0; index < (std::min)(rows.size(), expected.size()); ++index) {
                check_row(rows[index], index);
            }
        }
        SCOPED_TRACE("streamed prepared");
        auto stream = co_await db.query_stream(select, 1);
        EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
        for (std::size_t index = 0; index < expected.size(); ++index) {
            const auto row = co_await stream.read();
            if (!row) {
                ADD_FAILURE() << "Premature EOF before modulo row " << index;
                co_return;
            }
            check_row(*row, index);
        }
        EXPECT_FALSE(co_await stream.read());
    });
}

TEST(Ruvia, db_mariadb_live_native_nullif_preserves_first_decimal_scale_and_nulls) {
    using namespace ruvia;
    const auto live_config = mariadb_pipeline_test::live_config();
    if (!live_config) {
        GTEST_SKIP() << "Set RUVIA_MARIA_PREPARED_PORT to an isolated MariaDB instance (database, user and password: ruvia)";
    }
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), *live_config);
    test::drive_backend_client(attachment, client, [](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        (void)co_await db.execute(
            "CREATE TEMPORARY TABLE nullif_samples (id INT PRIMARY KEY, amount DECIMAL(8,3), cutoff DECIMAL(8,4))");
        (void)co_await db.execute(
            "INSERT INTO nullif_samples VALUES (1, 7.25, 7.2500), (2, -7.25, -7.2501), "
            "(3, NULL, 7.2500), (4, 0, NULL)");

        constexpr std::string_view select =
            "SELECT NULLIF(amount, cutoff) AS `Different Amount` FROM nullif_samples WHERE id >= ? ORDER BY id";
        static constexpr std::array<std::string_view, 1> names{"Different Amount"};
        static constexpr std::array<std::optional<std::string_view>, 4> expected{
            std::nullopt,
            "-7.250",
            std::nullopt,
            "0.000",
        };
        const auto check_row = [](const db_row& row, std::size_t index) {
            SCOPED_TRACE(index);
            ASSERT_TRUE(std::ranges::equal(row.column_names(), names));
            const auto field = row.at(names[0]);
            const auto value = expected[index];
            EXPECT_EQ(field.type(), value ? db_value_type::decimal : db_value_type::null);
            EXPECT_FALSE(field.raw_text().has_value());
            EXPECT_EQ(field.as<std::string>(), value);
        };

        {
            SCOPED_TRACE("buffered prepared");
            const auto rows = co_await db.query(select, 1);
            EXPECT_TRUE(std::ranges::equal(rows.column_names(), names));
            EXPECT_EQ(rows.size(), expected.size());
            for (std::size_t index = 0; index < (std::min)(rows.size(), expected.size()); ++index) {
                check_row(rows[index], index);
            }
        }
        SCOPED_TRACE("streamed prepared");
        auto stream = co_await db.query_stream(select, 1);
        EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
        for (std::size_t index = 0; index < expected.size(); ++index) {
            const auto row = co_await stream.read();
            if (!row) {
                ADD_FAILURE() << "Premature EOF before NULLIF row " << index;
                co_return;
            }
            check_row(*row, index);
        }
        EXPECT_FALSE(co_await stream.read());
    });
}

TEST(Ruvia, db_mariadb_live_utf8_expression_aliases_keep_exact_names_and_positions) {
    using namespace ruvia;
    const auto live_config = mariadb_pipeline_test::live_config();
    if (!live_config) {
        GTEST_SKIP() << "Set RUVIA_MARIA_PREPARED_PORT to an isolated MariaDB instance (database, user and password: ruvia)";
    }
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), *live_config);
    test::drive_backend_client(attachment, client, [](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        (void)co_await db.execute("SET NAMES utf8mb4");

        constexpr std::string_view text_select =
            "SELECT CONCAT('海', '🌊') AS `水面`, UPPER('été') AS `Étiquette`, LOWER('ÉTÉ') AS `étiquette`";
        constexpr std::string_view native_select =
            "SELECT CONCAT('海', CAST(? AS CHAR CHARACTER SET utf8mb4)) AS `水面`, UPPER('été') AS `Étiquette`, LOWER('ÉTÉ') AS `étiquette`";
        constexpr std::array<std::string_view, 3> names{"水面", "Étiquette", "étiquette"};
        constexpr std::array<std::string_view, 3> values{"海🌊", "ÉTÉ", "été"};
        const auto check_row = [&](const db_row& row) {
            ASSERT_EQ(row.size(), names.size());
            EXPECT_TRUE(std::ranges::equal(row.column_names(), names));
            for (std::size_t i = 0; i < names.size(); ++i) {
                SCOPED_TRACE(names[i]);
                EXPECT_EQ(row[i].type(), db_value_type::string);
                EXPECT_EQ(row[i].raw_text(), values[i]);
                const auto lookup = row.find(names[i]);
                EXPECT_EQ(lookup.status_, unique_lookup_status::found);
                EXPECT_EQ(lookup.value_.raw_text(), row[i].raw_text());
            }
            EXPECT_EQ(row.find("ÉTIQUETTE").status_, unique_lookup_status::absent);
        };
        const auto check_buffered = [&](const db_rows& rows) {
            EXPECT_TRUE(std::ranges::equal(rows.column_names(), names));
            ASSERT_EQ(rows.size(), 1U);
            check_row(rows.front());
        };
        {
            SCOPED_TRACE("buffered text");
            check_buffered(co_await db.query(text_select));
        }
        {
            SCOPED_TRACE("buffered prepared");
            check_buffered(co_await db.query(native_select, std::string_view("🌊")));
        }
        SCOPED_TRACE("streamed prepared");
        auto stream = co_await db.query_stream(native_select, std::string_view("🌊"));
        EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
        const auto row = co_await stream.read();
        EXPECT_TRUE(row);
        if (row) {
            check_row(*row);
        }
        EXPECT_FALSE(co_await stream.read());
    });
}

TEST(Ruvia, db_mariadb_live_sql_prepare_replacement_refreshes_execute_aliases) {
    using namespace ruvia;
    const auto live_config = mariadb_pipeline_test::live_config();
    if (!live_config) {
        GTEST_SKIP() << "Set RUVIA_MARIA_PREPARED_PORT to an isolated MariaDB instance (database, user and password: ruvia)";
    }
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), *live_config);
    test::drive_backend_client(attachment, client, [](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        constexpr std::string_view run = "EXECUTE projected_value USING @input_value";
        (void)co_await db.execute("SET @input_value = 41");
        (void)co_await db.execute("PREPARE projected_value FROM 'SELECT CAST(? AS SIGNED) AS original'");
        const auto initial = co_await db.query(run);
        const auto check_initial = [&] {
            constexpr std::array<std::string_view, 1> names{"original"};
            EXPECT_TRUE(std::ranges::equal(initial.column_names(), names));
            ASSERT_EQ(initial.size(), 1U);
            EXPECT_EQ(initial.front().at("original").as<int>(), 41);
        };
        check_initial();

        // MariaDB replaces the definition of the session's named statement.
        // The same EXECUTE text must expose the new aliases and projection.
        (void)co_await db.execute(
            "PREPARE projected_value FROM 'SELECT CAST(? AS SIGNED) + 1 AS updated, NULL AS detail'");
        constexpr std::array<std::string_view, 2> names{"updated", "detail"};
        const auto check_updated = [](const db_row& row) {
            EXPECT_EQ(row.at("updated").as<int>(), 42);
            EXPECT_EQ(row.at("detail").type(), db_value_type::null);
            EXPECT_EQ(row.find("original").status_, unique_lookup_status::absent);
        };
        const auto updated = co_await db.query(run);
        EXPECT_TRUE(std::ranges::equal(updated.column_names(), names));
        EXPECT_EQ(updated.size(), 1U);
        if (updated.size() == 1U) {
            check_updated(updated.front());
        }

        auto stream = co_await db.query_stream(run);
        EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
        const auto row = co_await stream.read();
        EXPECT_TRUE(row);
        if (row) {
            check_updated(*row);
        }
        EXPECT_FALSE(co_await stream.read());
        (void)co_await db.execute("DEALLOCATE PREPARE projected_value");
        check_initial();
    });
}

TEST(Ruvia, db_mariadb_live_prepared_aggregates_keep_metadata_and_types_across_commit_and_rollback) {
    using namespace ruvia;
    const auto live_config = mariadb_pipeline_test::live_config();
    if (!live_config) {
        GTEST_SKIP() << "Set RUVIA_MARIA_PREPARED_PORT to an isolated MariaDB instance (database, user and password: ruvia)";
    }
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), *live_config);
    test::drive_backend_client(attachment, client, [](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        (void)co_await db.execute(
            "CREATE TEMPORARY TABLE transaction_totals (bucket INT NOT NULL, amount DECIMAL(28,8), reading DOUBLE) ENGINE=InnoDB");
        constexpr std::string_view select =
            "SELECT CAST(COUNT(amount) AS UNSIGNED) AS `Entry Count`, SUM(amount) AS exact_total, SUM(reading) AS measured_total "
            "FROM transaction_totals WHERE bucket = ? GROUP BY bucket";
        constexpr std::array<std::string_view, 3> names{"Entry Count", "exact_total", "measured_total"};
        constexpr std::string_view total = "12345678901234567890.12345669";
        const auto check_empty = [&](const db_rows& rows) {
            EXPECT_TRUE(rows.empty());
            EXPECT_TRUE(std::ranges::equal(rows.column_names(), names));
        };
        const auto check_total = [&](const db_rows& rows, std::optional<std::string_view> exact, std::optional<double> measured) {
            ASSERT_TRUE(std::ranges::equal(rows.column_names(), names));
            ASSERT_EQ(rows.size(), 1U);
            const auto& row = rows.front();
            EXPECT_EQ(row.at("Entry Count").type(), db_value_type::unsigned_value);
            EXPECT_EQ(row.at("Entry Count").as<std::uint64_t>(), exact ? 2U : 0U);
            EXPECT_EQ(row.at("exact_total").type(), exact ? db_value_type::decimal : db_value_type::null);
            EXPECT_FALSE(row.at("exact_total").raw_text().has_value());
            EXPECT_EQ(row.at("exact_total").as<std::string>(), exact);
            EXPECT_EQ(row.at("measured_total").type(), measured ? db_value_type::double_ : db_value_type::null);
            EXPECT_EQ(row.at("measured_total").as<double>(), measured);
        };

        const auto before_insert = co_await db.query(select, 17);
        check_empty(before_insert);
        std::optional<db_rows> inserted;
        co_await db.in_transaction([&](db_transaction& insert) -> task<void> {
            EXPECT_EQ((co_await insert.execute(
                           "INSERT INTO transaction_totals VALUES (?, 12345678901234567890.12345678, 1.125), (?, -0.00000009, -0.25)", 17, 17))
                          .affected_rows(),
                2U);
            inserted.emplace(co_await insert.query(select, 17));
            check_total(*inserted, total, 0.875);
            co_await insert.commit();
        });
        check_total(co_await db.query(select, 17), total, 0.875);

        // An existing group with only NULL measures is not an empty result.
        co_await db.in_transaction([&](db_transaction& discard) -> task<void> {
            EXPECT_EQ((co_await discard.execute("UPDATE transaction_totals SET amount = NULL, reading = NULL WHERE bucket = ?", 17)).affected_rows(), 2U);
            check_total(co_await discard.query(select, 17), std::nullopt, std::nullopt);
            EXPECT_EQ((co_await discard.execute("DELETE FROM transaction_totals WHERE bucket = ?", 17)).affected_rows(), 2U);
            check_empty(co_await discard.query(select, 17));
            co_await discard.rollback();
        });

        check_total(co_await db.query(select, 17), total, 0.875);
        check_empty(before_insert);
        check_total(*inserted, total, 0.875);
    });
}

// Both EOF and an explicit close consume the procedure's trailing status
// before buffered queries share the same connection again. Retained rows
// must not borrow either the streamed row storage or a later result.
TEST(Ruvia, db_mariadb_stream_completion_preserves_result_boundaries_and_pipeline_reuse) {
    using namespace ruvia;
    using mariadb_pipeline_test::peer_type;
    for (const bool close_early : {false, true}) {
        for (const bool empty : {false, true}) {
            peer_type peer(std::vector<ruvia::test::backend_startup_peer::maria_reply>({{.rows_ = std::vector<std::string>({std::string("kept"), std::string("also kept")})}, {.rows_ = std::vector<std::string>(empty ? std::vector<std::string>() : std::vector<std::string>({std::string("first"), std::string("second")})), .procedure_ = true}, {.rows_ = std::vector<std::string>({std::string("after a")}), .batch_ = 2}, {.rows_ = std::vector<std::string>({std::string("after b")})}}), peer_type::after_startup::idle);
            decltype(auto) context_value = test::new_test_io_context();
            auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
            db_client client(attachment.loop(), mariadb_pipeline_test::config(peer));
            std::array<pipeline_test::outcome, 2> outcomes;
            test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
                const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
                const auto kept = co_await executor.query("SELECT v FROM retained");
                auto stream = co_await executor.query_stream("CALL streamed_rows()");
                const auto names = stream.column_names();
                EXPECT_EQ(names.size(), std::size_t{1});
                EXPECT_TRUE(!names.empty() && names.front() == "v");
                if (close_early) {
                    co_await stream.close();
                } else {
                    std::vector<std::string> values{};
                    while (auto row = co_await stream.read()) {
                        values.emplace_back(row->at("v").as<std::string_view>().value_or(""));
                    }
                    EXPECT_TRUE((values == (empty ? std::vector<std::string>() : std::vector<std::string>({std::string("first"), std::string("second")}))));
                }
                EXPECT_TRUE(!stream.active());
                co_await stream.close();
                EXPECT_EQ(stream.column_names().data(), names.data());
                EXPECT_TRUE(!names.empty() && names.front() == "v");
                task_scope statements(connected.worker());
                statements.spawn(pipeline_test::query(executor, "SELECT v FROM after_a", outcomes[0]));
                statements.spawn(pipeline_test::query(executor, "SELECT v FROM after_b", outcomes[1]));
                co_await statements.join();
                EXPECT_EQ(kept.size(), std::size_t{2});
                EXPECT_TRUE(kept[0].at("v").as<std::string_view>() == "kept");
                EXPECT_TRUE(kept[1].at("v").as<std::string_view>() == "also kept");
            });
            EXPECT_TRUE(outcomes[0].value_ == "after a");
            EXPECT_TRUE(outcomes[1].value_ == "after b");
            EXPECT_EQ(peer.startups(), std::size_t{1});
        }
    }
}

// Fetching the row-set EOF and draining a CALL's final status belong to the
// same read(). The peer sends legal packets on each side of that boundary:
// resetting the deadline at EOF would let the final OK turn a timeout into EOF.
TEST(Ruvia, db_mariadb_stream_eof_and_procedure_status_share_one_read_deadline) {
    using namespace ruvia;
    using mariadb_pipeline_test::peer_type;
    peer_type peer(std::vector<ruvia::test::backend_startup_peer::maria_reply>({{.rows_ = std::vector<std::string>({std::string("first")}), .procedure_ = true, .row_end_hold_ = 1, .procedure_status_hold_ = 2}, {.rows_ = std::vector<std::string>({std::string("clean")})}}), peer_type::after_startup::reaccept);
    auto config = mariadb_pipeline_test::config(peer);
    config.read_timeout_.reset();
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), config);
    pipeline_test::outcome result;
    pipeline_test::outcome next;
    bool completed = false;
    bool completed_before_status = false;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        auto stream = co_await executor.with_options({.timeout_ = std::chrono::milliseconds(200)}).query_stream("CALL delayed_status()");
        const auto first = co_await stream.read();
        EXPECT_TRUE(first.has_value());
        if (first) {
            EXPECT_TRUE(first->at("v").as<std::string_view>() == "first");
        }
        task_scope reading(connected.worker());
        reading.spawn(mariadb_pipeline_test::finish_stream(stream, false, result, completed));
        (void)co_await sleep_for(connected.worker(), std::chrono::milliseconds(120));
        peer.release_hold(1);
        (void)co_await sleep_for(connected.worker(), std::chrono::milliseconds(160));
        completed_before_status = completed;
        peer.release_hold(2);
        co_await reading.join();
        EXPECT_TRUE(!stream.active());
        co_await stream.close();
        co_await pipeline_test::query(executor, "SELECT v FROM after_stream_timeout", next);
    });
    EXPECT_TRUE(completed_before_status);
    EXPECT_TRUE(result.error_ == backend_error_code::timeout);
    EXPECT_TRUE(result.value_.empty());
    EXPECT_TRUE(next.value_ == "clean");
    EXPECT_EQ(peer.startups(), std::size_t{2});
    EXPECT_TRUE((peer.maria_queries() == std::vector<std::string>({std::string("CALL delayed_status()"), std::string("SELECT v FROM after_stream_timeout")})));
}

// A separate close() gets a fresh operation budget, even after the stream has
// been idle longer than that budget. It still drains both result boundaries.
TEST(Ruvia, db_mariadb_explicit_stream_close_has_its_own_operation_deadline) {
    using namespace ruvia;
    using mariadb_pipeline_test::peer_type;
    peer_type peer(std::vector<ruvia::test::backend_startup_peer::maria_reply>({{.rows_ = std::vector<std::string>({std::string("first")}), .procedure_ = true, .row_end_hold_ = 1, .procedure_status_hold_ = 2}, {.rows_ = std::vector<std::string>({std::string("clean")})}}), peer_type::after_startup::idle);
    auto config = mariadb_pipeline_test::config(peer);
    config.read_timeout_.reset();
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), config);
    pipeline_test::outcome result;
    pipeline_test::outcome next;
    bool completed = false;
    bool completed_before_status = true;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        auto stream = co_await executor.with_options({.timeout_ = std::chrono::milliseconds(200)}).query_stream("CALL close_after_idle()");
        const auto first = co_await stream.read();
        EXPECT_TRUE(first.has_value());
        if (first) {
            EXPECT_TRUE(first->at("v").as<std::string_view>() == "first");
        }
        (void)co_await sleep_for(connected.worker(), std::chrono::milliseconds(250));
        EXPECT_TRUE(stream.active());
        task_scope closing(connected.worker());
        closing.spawn(mariadb_pipeline_test::finish_stream(stream, true, result, completed));
        peer.release_hold(1);
        (void)co_await sleep_for(connected.worker(), std::chrono::milliseconds(80));
        completed_before_status = completed;
        peer.release_hold(2);
        co_await closing.join();
        EXPECT_TRUE(!stream.active());
        co_await stream.close();
        co_await pipeline_test::query(executor, "SELECT v FROM after_explicit_close", next);
    });
    EXPECT_TRUE(!completed_before_status);
    EXPECT_TRUE(!result.error_.has_value());
    EXPECT_TRUE(result.value_ == "closed");
    EXPECT_TRUE(next.value_ == "clean");
    EXPECT_EQ(peer.startups(), std::size_t{1});
    EXPECT_TRUE((peer.maria_queries() == std::vector<std::string>({std::string("CALL close_after_idle()"), std::string("SELECT v FROM after_explicit_close")})));
}

// A rejected result shape still ran its SQL. BEGIN and disabled autocommit
// cannot leak through that error to the next borrower, while an ordinary
// completed write leaves its connection reusable.
TEST(Ruvia, db_mariadb_rowless_stream_checks_session_state_before_releasing_its_connection) {
    using namespace ruvia;
    using mariadb_pipeline_test::peer_type;
    for (const std::uint16_t status : {std::uint16_t{2}, std::uint16_t{3}, std::uint16_t{0}}) {
        const std::string_view sql = status == 3 ? "START TRANSACTION" : (status == 0 ? "SET autocommit = 0" : "UPDATE t SET v = 1");
        peer_type peer(std::vector<ruvia::test::backend_startup_peer::maria_reply>({{.column_ = std::string(""), .status_ = status}, {.rows_ = std::vector<std::string>({std::string("next")})}}), status == 2 ? peer_type::after_startup::idle : peer_type::after_startup::reaccept);
        decltype(auto) context_value = test::new_test_io_context();
        auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
        db_client client(attachment.loop(), mariadb_pipeline_test::config(peer));
        pipeline_test::outcome next;
        bool refused = false;
        test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
            const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            try {
                (void)co_await executor.query_stream(sql);
            } catch (const std::invalid_argument&) {
                refused = true;
            }
            co_await pipeline_test::query(executor, "SELECT v FROM next_borrower", next);
        });
        EXPECT_TRUE(refused);
        EXPECT_TRUE(next.value_ == "next");
        EXPECT_EQ(peer.startups(), status == 2 ? std::size_t{1} : std::size_t{2});
    }
}

// Procedures can return rows and leave a transaction open or autocommit
// disabled. Draining every result is necessary but not sufficient for reuse.
TEST(Ruvia, db_mariadb_stream_completion_retires_transactional_connections) {
    using namespace ruvia;
    using mariadb_pipeline_test::peer_type;
    for (const std::uint16_t status : {std::uint16_t{3}, std::uint16_t{0}}) {
        for (const bool close_early : {false, true}) {
            peer_type peer(std::vector<ruvia::test::backend_startup_peer::maria_reply>({{.rows_ = std::vector<std::string>({std::string("first"), std::string("second")}), .status_ = status, .procedure_ = true}, {.rows_ = std::vector<std::string>({std::string("next")})}}), peer_type::after_startup::reaccept);
            decltype(auto) context_value = test::new_test_io_context();
            auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
            db_client client(attachment.loop(), mariadb_pipeline_test::config(peer));
            pipeline_test::outcome next;
            test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
                const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
                auto stream = co_await executor.query_stream(status == 3 ? "CALL begin_and_select()" : "CALL disable_autocommit_and_select()");
                auto first = co_await stream.read();
                EXPECT_TRUE(first && first->at("v").as<std::string_view>() == "first");
                if (close_early) {
                    co_await stream.close();
                } else {
                    auto second = co_await stream.read();
                    EXPECT_TRUE(second && second->at("v").as<std::string_view>() == "second");
                    EXPECT_TRUE(!(co_await stream.read()));
                }
                EXPECT_TRUE(!stream.active());
                co_await pipeline_test::query(executor, "SELECT v FROM next_borrower", next);
            });
            EXPECT_TRUE(next.value_ == "next");
            EXPECT_EQ(peer.startups(), std::size_t{2});
        }
    }
}

// A row set execute() did not ask for, or a missing one query() needs,
// refuses that statement once its response was read; the next statement on
// the connection is unaffected.
TEST(Ruvia, db_mariadb_pipelined_statement_of_the_wrong_shape_is_refused_alone) {
    using namespace ruvia;
    using mariadb_pipeline_test::peer_type;
    peer_type peer(std::vector<ruvia::test::backend_startup_peer::maria_reply>({{.rows_ = std::vector<std::string>({std::string("x")}), .batch_ = 3}, {.column_ = std::string(""), .affected_rows_ = 1}, {.rows_ = std::vector<std::string>({std::string("z")})}}), peer_type::after_startup::idle);
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), mariadb_pipeline_test::config(peer));
    std::array<pipeline_test::outcome, 3> outcomes;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        task_scope statements(connected.worker());
        statements.spawn(pipeline_test::execute(executor, "SELECT v FROM x", outcomes[0]));
        statements.spawn(pipeline_test::query(executor, "UPDATE y SET v = 1", outcomes[1]));
        statements.spawn(pipeline_test::query(executor, "SELECT v FROM z", outcomes[2]));
        co_await statements.join();
    });
    EXPECT_TRUE(outcomes[0].refused_);
    EXPECT_TRUE(outcomes[1].refused_);
    EXPECT_TRUE(outcomes[2].value_ == "z");
    EXPECT_EQ(peer.startups(), std::size_t{1});
}

// A pending statement whose caller stops it, or whose timeout passes, leaves
// alone with its usual error -- whether it was reading the connection's
// responses (the first) or waiting for another statement to read them (the
// second). One stopped before its command went out is never sent; one already
// sent has its response read and discarded. The connection is kept.
TEST(Ruvia, db_mariadb_abandoned_pipelined_statement_does_not_affect_the_others) {
    using namespace ruvia;
    using mariadb_pipeline_test::peer_type;
    constexpr std::array<std::string_view, 3> sql{"SELECT v FROM a", "SELECT v FROM b", "SELECT v FROM c"};
    constexpr std::array<std::string_view, 3> values{"a", "b", "c"};
    for (const std::size_t abandoned_index : {std::size_t{0}, std::size_t{1}}) {
        for (const bool cancel : {true, false}) {
            // The first statement's command goes out as it arrives; the others
            // wait for the reader's next turn, which comes after the stop.
            const bool unsent = cancel && abandoned_index == 1;
            std::vector<mariadb_pipeline_test::reply> replies({{.rows_ = std::vector<std::string>({std::string("a")}), .deferred_ = true, .batch_ = unsent ? std::size_t{2} : std::size_t{3}}});
            if (!unsent) {
                replies.push_back({.rows_ = {"b"}});
            }
            replies.push_back({.rows_ = {"c"}});
            replies.push_back({.rows_ = {"d"}});
            peer_type peer(std::move(replies), peer_type::after_startup::idle);
            decltype(auto) context_value = test::new_test_io_context();
            auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
            db_client client(attachment.loop(), mariadb_pipeline_test::config(peer));
            std::array<pipeline_test::outcome, 4> outcomes;
            test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
                const auto executor = connected.executor();
                stop_source stop;
                const auto abandoning = cancel ? executor.with_options({.stop_token_ = stop.token()}) : executor.with_options({.timeout_ = std::chrono::milliseconds(100)});
                task_scope others(connected.worker());
                task_scope abandoned(connected.worker());
                for (std::size_t index = 0; index < sql.size(); ++index) {
                    if (index == abandoned_index) {
                        abandoned.spawn(pipeline_test::query(abandoning, sql[index], outcomes[index]));
                    } else {
                        others.spawn(pipeline_test::query(executor, sql[index], outcomes[index]));
                    }
                }
                stop.request_stop();
                // The peer answers nothing before the statement has left.
                co_await abandoned.join();
                peer.release_replies();
                co_await others.join();
                co_await pipeline_test::query(executor, "SELECT v FROM d", outcomes[3]);
            });
            for (std::size_t index = 0; index < sql.size(); ++index) {
                if (index == abandoned_index) {
                    EXPECT_TRUE(outcomes[index].error_ == (cancel ? backend_error_code::cancelled : backend_error_code::timeout));
                    EXPECT_TRUE(outcomes[index].value_.empty());
                } else {
                    EXPECT_TRUE(outcomes[index].value_ == values[index]);
                }
            }
            EXPECT_TRUE(outcomes[3].value_ == "d");
            const auto queries = peer.maria_queries();
            EXPECT_EQ(queries.size(), unsent ? std::size_t{3} : std::size_t{4});
            EXPECT_EQ(peer.startups(), std::size_t{1});
        }
    }
}

// Once every pending statement has been abandoned nobody reads their
// responses, so the connection is closed and the next statement connects
// again.
TEST(Ruvia, db_mariadb_connection_is_closed_when_every_pipelined_statement_is_abandoned) {
    using namespace ruvia;
    using mariadb_pipeline_test::peer_type;
    peer_type peer(std::vector<ruvia::test::backend_startup_peer::maria_reply>({{.rows_ = std::vector<std::string>({std::string("a")}), .deferred_ = true}, {.rows_ = std::vector<std::string>({std::string("c")})}}), peer_type::after_startup::reaccept);
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), mariadb_pipeline_test::config(peer));
    std::array<pipeline_test::outcome, 3> outcomes;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor();
        stop_source stop;
        const auto stoppable = executor.with_options({.stop_token_ = stop.token()});
        task_scope statements(connected.worker());
        statements.spawn(pipeline_test::query(stoppable, "SELECT v FROM a", outcomes[0]));
        statements.spawn(pipeline_test::query(stoppable, "SELECT v FROM b", outcomes[1]));
        stop.request_stop();
        co_await statements.join();
        peer.release_replies();
        co_await pipeline_test::query(executor, "SELECT v FROM c", outcomes[2]);
    });
    EXPECT_TRUE(outcomes[0].error_ == backend_error_code::cancelled);
    EXPECT_TRUE(outcomes[1].error_ == backend_error_code::cancelled);
    EXPECT_TRUE(outcomes[2].value_ == "c");
    // The second statement was stopped before its command went out.
    EXPECT_TRUE((peer.maria_queries() == std::vector<std::string>({std::string("SELECT v FROM a"), std::string("SELECT v FROM c")})));
    EXPECT_EQ(peer.startups(), std::size_t{2});
}

// While a transaction waits for the only connection, shared statements stop
// joining its group, so the group drains to the transaction; statements that
// arrive meanwhile follow it.
TEST(Ruvia, db_mariadb_waiting_transaction_is_not_starved_by_pipelined_statements) {
    using namespace ruvia;
    using mariadb_pipeline_test::peer_type;
    peer_type peer(std::vector<ruvia::test::backend_startup_peer::maria_reply>({{.rows_ = std::vector<std::string>({std::string("a")}), .deferred_ = true}, {.column_ = std::string(""), .status_ = 3}, {.column_ = std::string("")}, {.rows_ = std::vector<std::string>({std::string("b")})}, {.rows_ = std::vector<std::string>({std::string("c")})}, {.rows_ = std::vector<std::string>({std::string("d")})}}), peer_type::after_startup::idle);
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), mariadb_pipeline_test::config(peer));
    std::array<pipeline_test::outcome, 5> outcomes;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        task_scope work(connected.worker());
        work.spawn(pipeline_test::query(executor, "SELECT v FROM a", outcomes[0]));
        work.spawn(pipeline_test::begin_and_commit(executor, outcomes[4]));
        work.spawn(pipeline_test::query(executor, "SELECT v FROM b", outcomes[1]));
        work.spawn(pipeline_test::query(executor, "SELECT v FROM c", outcomes[2]));
        work.spawn(pipeline_test::query(executor, "SELECT v FROM d", outcomes[3]));
        peer.release_replies();
        co_await work.join();
    });
    EXPECT_TRUE(outcomes[4].value_ == "committed");
    EXPECT_TRUE(outcomes[0].value_ == "a");
    EXPECT_TRUE(outcomes[1].value_ == "b");
    EXPECT_TRUE(outcomes[2].value_ == "c");
    EXPECT_TRUE(outcomes[3].value_ == "d");
    EXPECT_TRUE((peer.maria_queries() == std::vector<std::string>({std::string("SELECT v FROM a"), std::string("START TRANSACTION"), std::string("COMMIT"), std::string("SELECT v FROM b"), std::string("SELECT v FROM c"), std::string("SELECT v FROM d")})));
    EXPECT_EQ(peer.startups(), std::size_t{1});
}

// A lost connection fails every statement still in flight on it, whether or
// not statements ahead of them already got their results.
TEST(Ruvia, db_mariadb_lost_connection_fails_every_pipelined_statement) {
    using namespace ruvia;
    using mariadb_pipeline_test::peer_type;
    for (const bool first_answered : {false, true}) {
        std::vector<mariadb_pipeline_test::reply> replies{};
        if (first_answered) {
            replies.push_back({.rows_ = {"a"}});
        }
        replies.push_back({.batch_ = first_answered ? std::size_t{2} : std::size_t{3}, .drop_ = true});
        peer_type peer(std::move(replies), peer_type::after_startup::idle);
        decltype(auto) context_value = test::new_test_io_context();
        auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
        db_client client(attachment.loop(), mariadb_pipeline_test::config(peer));
        std::array<pipeline_test::outcome, 3> outcomes;
        test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
            const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            task_scope statements(connected.worker());
            statements.spawn(pipeline_test::query(executor, "SELECT v FROM a", outcomes[0]));
            statements.spawn(pipeline_test::execute(executor, "UPDATE b SET v = 1", outcomes[1]));
            statements.spawn(pipeline_test::query(executor, "SELECT v FROM c", outcomes[2]));
            co_await statements.join();
        });
        if (first_answered) {
            EXPECT_TRUE(outcomes[0].value_ == "a");
        } else {
            EXPECT_TRUE(outcomes[0].error_ == backend_error_code::io_error);
        }
        EXPECT_TRUE(outcomes[1].error_ == backend_error_code::io_error);
        EXPECT_TRUE(outcomes[2].error_ == backend_error_code::io_error);
    }
}

// close() reaches statements in every phase -- reading the responses, waiting
// for the reader, and parked beyond the pipeline depth -- and the client
// still shuts down cleanly.
TEST(Ruvia, db_mariadb_close_ends_pipelined_statements_in_every_phase) {
    using namespace ruvia;
    using mariadb_pipeline_test::peer_type;
    constexpr std::size_t statement_count = 40;
    peer_type peer(std::vector<ruvia::test::backend_startup_peer::maria_reply>({{.rows_ = std::vector<std::string>({std::string("x")}), .deferred_ = true}}), peer_type::after_startup::idle);
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), mariadb_pipeline_test::config(peer));
    std::vector<pipeline_test::outcome> outcomes(statement_count);
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor();
        task_scope statements(connected.worker());
        for (auto& result : outcomes) {
            statements.spawn(pipeline_test::query(executor, "SELECT v FROM t", result));
        }
        connected.request_stop();
        co_await statements.join();
    });
    for (const auto& result : outcomes) {
        EXPECT_TRUE(result.error_ == backend_error_code::cancelled || result.error_ == backend_error_code::closing);
    }
}

// A read timeout means the connection made no progress: every statement in
// flight on it fails, and the next statement connects again.
TEST(Ruvia, db_mariadb_read_timeout_fails_every_pipelined_statement) {
    using namespace ruvia;
    using mariadb_pipeline_test::peer_type;
    peer_type peer(std::vector<ruvia::test::backend_startup_peer::maria_reply>({{.rows_ = std::vector<std::string>({std::string("a")}), .deferred_ = true, .batch_ = 3}, {.rows_ = std::vector<std::string>({std::string("b")})}, {.rows_ = std::vector<std::string>({std::string("c")})}, {.rows_ = std::vector<std::string>({std::string("d")})}}), peer_type::after_startup::reaccept);
    auto config = mariadb_pipeline_test::config(peer);
    config.read_timeout_ = std::chrono::milliseconds(100);
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), config);
    std::array<pipeline_test::outcome, 4> outcomes;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor();
        task_scope statements(connected.worker());
        statements.spawn(pipeline_test::query(executor, "SELECT v FROM a", outcomes[0]));
        statements.spawn(pipeline_test::query(executor, "SELECT v FROM b", outcomes[1]));
        statements.spawn(pipeline_test::query(executor, "SELECT v FROM c", outcomes[2]));
        // The peer answers only once every statement has failed.
        co_await statements.join();
        peer.release_replies();
        co_await pipeline_test::query(executor, "SELECT v FROM d", outcomes[3]);
    });
    for (std::size_t index = 0; index < 3; ++index) {
        EXPECT_TRUE(outcomes[index].error_ == backend_error_code::timeout);
    }
    EXPECT_TRUE(outcomes[3].value_ == "d");
    EXPECT_EQ(peer.startups(), std::size_t{2});
}

// The transaction's exclusive lane must honor the millisecond socket-wait
// limit, not libmariadb's whole-second native timer or the five-second query
// budget. A late valid reply cannot revive its retired transaction/lease.
TEST(Ruvia, db_mariadb_transaction_read_timeout_is_millisecond_bounded_and_retires_its_lease) {
    using namespace ruvia;
    using mariadb_pipeline_test::peer_type;
    peer_type peer(std::vector<ruvia::test::backend_startup_peer::maria_reply>({{.column_ = std::string(""), .status_ = 3}, {.rows_ = std::vector<std::string>({std::string("late")}), .status_ = 3, .hold_ = 1}, {.rows_ = std::vector<std::string>({std::string("clean")})}}), peer_type::after_startup::reaccept);
    auto config = mariadb_pipeline_test::config(peer);
    config.read_timeout_ = std::chrono::milliseconds(100);
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), config);
    pipeline_test::outcome result;
    pipeline_test::outcome next;
    bool completed = false;
    bool completed_before_reply = false;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        bool tx_retired = false;
        co_await executor.in_transaction([&](db_transaction& transaction) -> task<void> {
            EXPECT_TRUE(transaction.active());
            task_scope querying(connected.worker());
            querying.spawn(mariadb_pipeline_test::transaction_query(transaction, result, completed));
            (void)co_await sleep_for(connected.worker(), std::chrono::milliseconds(350));
            completed_before_reply = completed;
            peer.release_hold(1);
            co_await querying.join();
            tx_retired = !transaction.active();
            EXPECT_TRUE(tx_retired);
        });
        if (tx_retired) {
            co_await pipeline_test::query(executor, "SELECT v FROM after_transaction_timeout", next);
        }
    });
    EXPECT_TRUE(completed_before_reply);
    EXPECT_TRUE(result.error_ == backend_error_code::timeout);
    EXPECT_TRUE(result.value_.empty());
    EXPECT_TRUE(next.value_ == "clean");
    EXPECT_EQ(peer.startups(), std::size_t{2});
    EXPECT_TRUE((peer.maria_queries() == std::vector<std::string>({std::string("START TRANSACTION"), std::string("SELECT v FROM delayed_transaction"), std::string("SELECT v FROM after_transaction_timeout")})));
}

// A statement that leaves its connection inside a transaction (BEGIN through
// execute()) must not hand it to the next caller: the connection is closed
// when its group dissolves.
TEST(Ruvia, db_mariadb_connection_left_inside_a_transaction_is_closed) {
    using namespace ruvia;
    using mariadb_pipeline_test::peer_type;
    peer_type peer(std::vector<ruvia::test::backend_startup_peer::maria_reply>({{.column_ = std::string(""), .status_ = 3}, {.rows_ = std::vector<std::string>({std::string("fresh")})}}), peer_type::after_startup::reaccept);
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), mariadb_pipeline_test::config(peer));
    std::array<pipeline_test::outcome, 2> outcomes;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        co_await pipeline_test::execute(executor, "BEGIN", outcomes[0]);
        co_await pipeline_test::query(executor, "SELECT v FROM t", outcomes[1]);
    });
    EXPECT_TRUE(!outcomes[0].error_.has_value());
    EXPECT_TRUE(outcomes[1].value_ == "fresh");
    EXPECT_EQ(peer.startups(), std::size_t{2});
}

// MariaDB numbers server errors above the client library's range as well
// (4025, a violated CHECK constraint): the statement fails alone with its
// own error, and the connection is kept.
TEST(Ruvia, db_mariadb_pipelined_server_error_above_the_client_range_fails_alone) {
    using namespace ruvia;
    using mariadb_pipeline_test::peer_type;
    peer_type peer(std::vector<ruvia::test::backend_startup_peer::maria_reply>({{.rows_ = std::vector<std::string>({std::string("a")}), .batch_ = 3}, {.error_ = std::string("CONSTRAINT `t.v` failed for `db`.`t`"), .code_ = 4025, .sql_state_ = std::string("23000")}, {.rows_ = std::vector<std::string>({std::string("c")})}, {.rows_ = std::vector<std::string>({std::string("d")})}}), peer_type::after_startup::reaccept);
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), mariadb_pipeline_test::config(peer));
    std::array<pipeline_test::outcome, 4> outcomes;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        task_scope statements(connected.worker());
        statements.spawn(pipeline_test::query(executor, "SELECT v FROM a", outcomes[0]));
        statements.spawn(pipeline_test::execute(executor, "INSERT INTO t (v) VALUES (-1)", outcomes[1]));
        statements.spawn(pipeline_test::query(executor, "SELECT v FROM c", outcomes[2]));
        co_await statements.join();
        co_await pipeline_test::query(executor, "SELECT v FROM d", outcomes[3]);
    });
    EXPECT_TRUE(outcomes[0].value_ == "a");
    EXPECT_TRUE(outcomes[1].error_ == backend_error_code::command_failed);
    EXPECT_TRUE(outcomes[1].sql_state_ == "23000");
    EXPECT_TRUE(outcomes[2].value_ == "c");
    EXPECT_TRUE(outcomes[3].value_ == "d");
    EXPECT_EQ(peer.startups(), std::size_t{1});
}

// A server error after which the server ends the session (1927, the
// connection was killed) leaves nothing to read the next response from: it
// fails as an I/O error, and the connection is not used again.
TEST(Ruvia, db_mariadb_server_error_ending_the_session_closes_the_connection) {
    using namespace ruvia;
    using mariadb_pipeline_test::peer_type;
    peer_type peer(std::vector<ruvia::test::backend_startup_peer::maria_reply>({{.rows_ = std::vector<std::string>({std::string("a")}), .batch_ = 2}, {.error_ = std::string("Connection was killed"), .code_ = 1927, .sql_state_ = std::string("70100")}, {.rows_ = std::vector<std::string>({std::string("fresh")})}}), peer_type::after_startup::reaccept);
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), mariadb_pipeline_test::config(peer));
    std::array<pipeline_test::outcome, 3> outcomes;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        task_scope statements(connected.worker());
        statements.spawn(pipeline_test::query(executor, "SELECT v FROM a", outcomes[0]));
        statements.spawn(pipeline_test::query(executor, "SELECT v FROM b", outcomes[1]));
        co_await statements.join();
        co_await pipeline_test::query(executor, "SELECT v FROM c", outcomes[2]);
    });
    EXPECT_TRUE(outcomes[0].value_ == "a");
    EXPECT_TRUE(outcomes[1].error_ == backend_error_code::io_error);
    EXPECT_TRUE(outcomes[2].value_ == "fresh");
    EXPECT_EQ(peer.startups(), std::size_t{2});
}

// Parameterized statements queued behind an unread COM_QUERY (such as a SET
// changing sql_mode) wait for its response to settle on the wire, then prepare
// under the new session state and reuse the cached handle.
TEST(Ruvia, db_mariadb_statement_behind_an_sql_mode_change_waits_and_executes_prepared) {
    using namespace ruvia;
    using mariadb_pipeline_test::peer_type;
    constexpr std::uint16_t no_backslash_escapes = 512;
    peer_type peer(std::vector<ruvia::test::backend_startup_peer::maria_reply>({{.column_ = std::string(""), .status_ = 2 | no_backslash_escapes, .tracked_ = {{std::string("sql_mode"), std::string("NO_BACKSLASH_ESCAPES")}}}, {.rows_ = std::vector<std::string>({std::string("x")}), .status_ = 2 | no_backslash_escapes}, {.rows_ = std::vector<std::string>({std::string("y")}), .status_ = 2 | no_backslash_escapes}}), peer_type::after_startup::idle);
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), mariadb_pipeline_test::config(peer));
    std::array<pipeline_test::outcome, 3> outcomes;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        task_scope statements(connected.worker());
        statements.spawn(pipeline_test::execute(executor, "SET sql_mode = 'NO_BACKSLASH_ESCAPES'", outcomes[0]));
        statements.spawn(mariadb_pipeline_test::query_with(executor, "SELECT ? AS v", "x' , 1 AS w -- ", outcomes[1]));
        statements.spawn(mariadb_pipeline_test::query_with(executor, "SELECT ? AS v", "y\\' , 2 AS w -- ", outcomes[2]));
        co_await statements.join();
    });
    EXPECT_TRUE(!outcomes[0].error_.has_value());
    EXPECT_TRUE(outcomes[1].value_ == "x");
    EXPECT_TRUE(outcomes[2].value_ == "y");
    EXPECT_TRUE((peer.maria_commands() == std::vector<std::string>({
                                              std::string("query:SET sql_mode = 'NO_BACKSLASH_ESCAPES'"),
                                              std::string("prepare:SELECT ? AS v"),
                                              std::string("execute:1:s:x' , 1 AS w -- "),
                                              std::string("execute:1:s:y\\' , 2 AS w -- "),
                                          })));
}

// MariaDB connections disable LOCAL INFILE (MYSQL_OPT_LOCAL_INFILE = 0), so
// even when a leading LOAD DATA LOCAL INFILE names an existing local file and
// the peer asks for it, the client refuses to send any file bytes, fails only
// that statement, and runs the queued statements around it on the same session.
TEST(Ruvia, db_mariadb_disables_local_infile_even_for_leading_load_command) {
    using namespace ruvia;
    using mariadb_pipeline_test::peer_type;
    test::scoped_temp_directory directory("ruvia-mariadb-infile");
    const auto path = (directory.path() / "load_data_local.txt").generic_string();
    {
        std::ofstream file(path, std::ios::binary | std::ios::trunc);
        file << "row1\nrow2\n";
    }
    const auto load = std::string("LOAD DATA LOCAL INFILE '") + std::string(path) + "' INTO TABLE t";
    peer_type peer(std::vector<ruvia::test::backend_startup_peer::maria_reply>({{.rows_ = std::vector<std::string>({std::string("a")})}, {.column_ = std::string(""), .affected_rows_ = 2, .local_infile_ = std::string(path)}, {.rows_ = std::vector<std::string>({std::string("c")})}, {.rows_ = std::vector<std::string>({std::string("d")})}}), peer_type::after_startup::idle);
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), mariadb_pipeline_test::config(peer));
    std::array<pipeline_test::outcome, 4> outcomes;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        task_scope statements(connected.worker());
        statements.spawn(pipeline_test::query(executor, "SELECT v FROM a", outcomes[0]));
        statements.spawn(pipeline_test::execute(executor, load, outcomes[1]));
        statements.spawn(pipeline_test::query(executor, "SELECT v FROM c", outcomes[2]));
        co_await statements.join();
        co_await pipeline_test::query(executor, "SELECT v FROM d", outcomes[3]);
    });
    EXPECT_TRUE(outcomes[0].value_ == "a");
    EXPECT_TRUE(outcomes[1].error_ == backend_error_code::command_failed);
    EXPECT_TRUE(outcomes[2].value_ == "c");
    EXPECT_TRUE(outcomes[3].value_ == "d");
    EXPECT_TRUE((peer.maria_commands() == std::vector<std::string>({std::string("query:SELECT v FROM a"), std::string("query:") + load, std::string("infile:"), std::string("query:SELECT v FROM c"), std::string("query:SELECT v FROM d")})));
    EXPECT_EQ(peer.startups(), std::size_t{1});
}

// libmariadb sends a file for LOAD DATA LOCAL INFILE only when the command
// starts with LOAD; behind whitespace it answers the server's request with an
// empty file and fails the statement (CR_UNKNOWN_ERROR). Its response was
// read, so only that statement fails: the one behind it, still unsent, runs
// on the same connection.
TEST(Ruvia, db_mariadb_refused_load_data_local_infile_fails_alone) {
    using namespace ruvia;
    using mariadb_pipeline_test::peer_type;
    const auto load = std::string("  LOAD DATA LOCAL INFILE '/nonexistent/ruvia' INTO TABLE t");
    peer_type peer(std::vector<ruvia::test::backend_startup_peer::maria_reply>({{.rows_ = std::vector<std::string>({std::string("a")})}, {.column_ = std::string(""), .local_infile_ = std::string("/nonexistent/ruvia")}, {.rows_ = std::vector<std::string>({std::string("c")})}}), peer_type::after_startup::reaccept);
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), mariadb_pipeline_test::config(peer));
    std::array<pipeline_test::outcome, 3> outcomes;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        task_scope statements(connected.worker());
        statements.spawn(pipeline_test::query(executor, "SELECT v FROM a", outcomes[0]));
        statements.spawn(pipeline_test::execute(executor, load, outcomes[1]));
        statements.spawn(pipeline_test::query(executor, "SELECT v FROM c", outcomes[2]));
        co_await statements.join();
    });
    EXPECT_TRUE(outcomes[0].value_ == "a");
    EXPECT_TRUE(outcomes[1].error_ == backend_error_code::command_failed);
    EXPECT_TRUE(outcomes[2].value_ == "c");
    EXPECT_TRUE((peer.maria_commands() == std::vector<std::string>({std::string("query:SELECT v FROM a"), std::string("query:") + load, std::string("infile:"), std::string("query:SELECT v FROM c")})));
    EXPECT_EQ(peer.startups(), std::size_t{1});
}

// Multibyte, backslash, and embedded-NUL parameters behind SET NAMES gbk or
// untracked sessions travel length-prefixed in the binary protocol without any
// extra SELECT @@character_set_client round-trip.
TEST(Ruvia, db_mariadb_multibyte_and_nul_parameters_execute_in_binary_protocol_without_charset_queries) {
    using namespace ruvia;
    using mariadb_pipeline_test::peer_type;
    peer_type peer(
        std::vector<ruvia::test::backend_startup_peer::maria_reply>({
            {.column_ = std::string("")},
            {.rows_ = std::vector<std::string>({std::string("x")})},
            {.rows_ = std::vector<std::string>({std::string("y")})},
            {.rows_ = std::vector<std::string>({std::string("z")})},
        }),
        peer_type::after_startup::idle, 1, false);
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), mariadb_pipeline_test::config(peer));
    std::array<pipeline_test::outcome, 4> outcomes;
    const std::string nul_param("a\0\\b", 4);
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        task_scope statements(connected.worker());
        statements.spawn(pipeline_test::execute(executor, "SET NAMES gbk", outcomes[0]));
        statements.spawn(mariadb_pipeline_test::query_with(executor, "SELECT ? AS v", "\xbf\\' , 1 -- ", outcomes[1]));
        statements.spawn(mariadb_pipeline_test::query_with(executor, "SELECT ? AS v", nul_param, outcomes[2]));
        co_await statements.join();
        co_await pipeline_test::query(executor, "SELECT v FROM done", outcomes[3]);
    });
    EXPECT_TRUE(!outcomes[0].error_.has_value());
    EXPECT_TRUE(outcomes[1].value_ == "x");
    EXPECT_TRUE(outcomes[2].value_ == "y");
    EXPECT_TRUE(outcomes[3].value_ == "z");
    EXPECT_EQ(peer.maria_commands(), (std::vector<std::string>{
                                         std::string("query:SET NAMES gbk"),
                                         std::string("prepare:SELECT ? AS v"),
                                         std::string("execute:1:s:\xbf\\' , 1 -- "),
                                         std::string("close:1"),
                                         std::string("prepare:SELECT ? AS v"),
                                         std::string("execute:2:s:") + nul_param,
                                         std::string("close:2"),
                                         std::string("query:SELECT v FROM done"),
                                     }));
}

TEST(Ruvia, db_mariadb_explicit_pipeline_drains_batch_errors_and_retires_desynced_multi_results) {
    using namespace ruvia;
    using mariadb_pipeline_test::peer_type;

    // 1. Mid-row command_failed on command 0 of a batched COM_QUERY pipeline
    //    must still drain command 1 so the connection stays synchronized.
    {
        peer_type peer(
            std::vector<peer_type::maria_reply>({
                {.rows_ = {"a"}, .error_ = "double overflow", .code_ = 1690, .sql_state_ = "22003", .batch_ = 2, .error_after_rows_ = true},
                {.rows_ = {"b"}},
                {.rows_ = {"after"}},
            }),
            peer_type::after_startup::idle);
        decltype(auto) context_value = test::new_test_io_context();
        auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
        db_client client(attachment.loop(), mariadb_pipeline_test::config(peer));
        test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
            const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            auto batch = executor.pipeline();
            batch.query("SELECT v FROM a").query("SELECT v FROM b");
            try {
                (void)co_await batch.flush();
                ADD_FAILURE() << "expected command_failed from mid-row error";
            } catch (const db_error& error) {
                EXPECT_EQ(error.code(), backend_error_code::command_failed);
            }
            const auto rows = co_await executor.query("SELECT v FROM after");
            EXPECT_EQ(rows.size(), std::size_t{1});
            if (!rows.empty()) {
                EXPECT_EQ(rows.front().at("v").as<std::string>(), std::optional<std::string>("after"));
            }
        });
        EXPECT_EQ(peer.startups(), std::size_t{1});
    }

    // 2. When finish_mysql_results fails on a multi-result packet with unread
    //    batched COM_QUERY responses still on the wire, the desynced connection
    //    must be retired rather than returned to the pool as reusable.
    {
        peer_type peer(
            std::vector<peer_type::maria_reply>({
                {.column_ = "", .status_ = 2 | 8, .batch_ = 2},
                {.rows_ = {"stale"}},
                {.rows_ = {"fresh"}},
            }),
            peer_type::after_startup::reaccept);
        decltype(auto) context_value = test::new_test_io_context();
        auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
        db_client client(attachment.loop(), mariadb_pipeline_test::config(peer));
        test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
            const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            auto batch = executor.pipeline();
            batch.execute("UPDATE t SET x = 1").query("SELECT v FROM stale");
            try {
                (void)co_await batch.flush();
                ADD_FAILURE() << "expected protocol/io failure on desynced multi-result pipeline";
            } catch (const db_error& error) {
                EXPECT_NE(error.code(), backend_error_code::command_failed);
            }
            const auto rows = co_await executor.query("SELECT v FROM fresh");
            EXPECT_EQ(rows.size(), std::size_t{1});
            if (!rows.empty()) {
                EXPECT_EQ(rows.front().at("v").as<std::string>(), std::optional<std::string>("fresh"));
            }
        });
        EXPECT_EQ(peer.startups(), std::size_t{2});
    }
}
