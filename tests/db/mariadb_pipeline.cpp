#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "db_pipeline_harness.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/db_client.h"
#include "ruvia/db_pipeline.h"
#include "ruvia/worker_ref.h"
#ifdef RUVIA_ENABLE_REDIS
#include "ruvia/db_query.h"
#include "ruvia/redis_client.h"
#include "ruvia/redis_executor.h"
#endif
#include "ruvia/stop_token.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_timer.h"
#include "worker_task_fixture.h"

namespace mariadb_pipeline_test {
namespace {

using pipeline_test::peer_type;
using reply = peer_type::maria_reply;

ruvia::task<void> query_with(ruvia::db_executor executor, std::string_view sql, std::string_view param, pipeline_test::outcome& result) {
    try {
        const ruvia::db_rows rows = co_await executor.query(sql, param);
        result.value_ = std::string(rows.front().at("v").as<std::string_view>().value_or(""));
    } catch (const ruvia::db_error& error) {
        pipeline_test::record_failure(error, result);
    }
}

ruvia::task<void> transaction_query(ruvia::db_transaction& transaction, pipeline_test::outcome& result, bool& completed) {
    try {
        const auto rows = co_await transaction.query("SELECT v FROM delayed_transaction");
        result.value_ = std::string(rows.front().at("v").as<std::string_view>().value_or(""));
    } catch (const ruvia::db_error& error) {
        pipeline_test::record_failure(error, result);
    }
    completed = true;
}

ruvia::task<void> finish_stream(ruvia::db_stream_result& stream, bool close, pipeline_test::outcome& result, bool& completed) {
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

ruvia::task<void> collect_rows(ruvia::task<ruvia::db_rows> query, std::optional<ruvia::db_rows>& out) {
    out.emplace(co_await std::move(query));
}

ruvia::task<void> collect_exec(ruvia::task<ruvia::db_exec_result> command, std::optional<ruvia::db_exec_result>& out) {
    out.emplace(co_await std::move(command));
}

}  // namespace
}  // namespace mariadb_pipeline_test

TEST(Ruvia, db_mariadb_live_explicit_pipeline_reuses_only_prepared_no_parameter_statements) {
    using namespace ruvia;
    pipeline_test::run_prepared(db_driver::mariadb, {.queue_capacity_ = 8}, [](const db_executor db) -> task<void> {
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

#ifdef RUVIA_ENABLE_REDIS
TEST(Ruvia, db_query_result_cache_live_mariadb_partial_batch_invalidates_redis) {
    using namespace ruvia;
    const auto config = test::live_db_config("RUVIA_MARIA_PREPARED_PORT", db_driver::mariadb);
    const auto port = test::backend_port("RUVIA_REDIS_COMMANDS_PORT");
    if (!config || !port) {
        GTEST_SKIP() << "Set RUVIA_MARIA_PREPARED_PORT and RUVIA_REDIS_COMMANDS_PORT to isolated MariaDB and Redis instances";
    }

    decltype(auto) io = test::new_test_io_context();
    worker_attachment attachment(io);
    redis_client redis(attachment.worker(), {.port_ = *port, .tls_ = {.mode_ = client_tls_mode::disabled}, .pool_size_per_worker_ = 1});
    test::drive_backend_client(attachment, redis, [&](redis_client& connected) -> task<void> {
        const auto store = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        const auto table = test::isolated_name("ruvia_live_partial_batch");
        db_client database(attachment.worker(), *config, store, {.duration_ = std::chrono::minutes(1), .key_prefix_ = table});
        auto exercise = [&](db_client& client) -> task<void> {
            const auto db = client.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            std::exception_ptr failure;
            try {
                const auto expect_v = [](const db_rows& rows, int value) {
                    EXPECT_EQ(rows.size(), 1U);
                    if (rows.size() == 1U) {
                        EXPECT_EQ(rows.front().at("v").as<int>(), value);
                    }
                };
                (void)co_await db.execute("CREATE TEMPORARY TABLE " + table + " (v INT NOT NULL) ENGINE=InnoDB");
                (void)co_await db.execute("INSERT INTO " + table + " VALUES (1)");
                db_query read;
                const auto reads = db.with_cache({.id_ = table});
                read.select(db_selection::star()).from(table);
                expect_v(co_await reads.query(read), 1);
                db_query probe;
                probe.select(db_selection::star()).from(table).where(db_expr::column("v") == -1);
                expect_v(co_await reads.query(probe), 1);

                auto batch = db.pipeline();
                batch.execute("UPDATE " + table + " SET v = 2").query("SELECT nonexistent_batch_column");
                try {
                    (void)co_await batch.flush();
                    ADD_FAILURE() << "MariaDB accepted an unknown column";
                } catch (const db_error& e) {
                    EXPECT_EQ(e.code(), backend_error_code::command_failed);
                }
                expect_v(co_await db.query("SELECT v FROM " + table), 2);
                expect_v(co_await reads.query(read), 2);
                (void)co_await db.pipeline().execute("UPDATE " + table + " SET v = 3").flush();
                expect_v(co_await reads.query(read), 3);
            } catch (...) {
                failure = std::current_exception();
            }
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

TEST(Ruvia, db_mariadb_live_prepared_pipeline_procedures_streams_and_sql_prepare) {
    using namespace ruvia;
    pipeline_test::run_prepared(db_driver::mariadb, {.queue_capacity_ = 8}, [](const db_executor db) -> task<void> {
        const auto session_rows = co_await db.query("SELECT CONNECTION_ID() AS session_id");
        const auto session_id = session_rows.front().at("session_id").as<std::uint64_t>().value();
        const std::string proc_drain = "pipeline_result_drain_" + std::to_string(session_id);
        const std::string proc_out = "pipeline_out_rows_" + std::to_string(session_id);

        // 1. Prepared pipeline preserves metadata, drains CALL status, and keeps counters exact.
        (void)co_await db.execute("CREATE TEMPORARY TABLE pipeline_items (id INT PRIMARY KEY, v INT NOT NULL)");
        (void)co_await db.execute("INSERT INTO pipeline_items VALUES (1, 10), (2, 20)");
        (void)co_await db.execute("CREATE PROCEDURE " + proc_drain +
            "(IN item INT) BEGIN SELECT v AS previous_value FROM pipeline_items WHERE id = item; "
            "UPDATE pipeline_items SET v = v + 1 WHERE id = item; END");
        (void)co_await db.execute("CREATE PROCEDURE " + proc_out +
            "(IN item INT, OUT doubled INT) BEGIN IF item > 0 THEN SELECT item AS v, item + 1 AS v; END IF; "
            "IF item > 1 THEN SELECT item + 2 AS later_value; END IF; SET doubled = 2 * item; END");

        std::exception_ptr failure;
        try {
            constexpr std::string_view select = "SELECT id AS item_id, v AS item_value FROM pipeline_items WHERE id = ?";
            constexpr std::array<std::string_view, 2> item_names{"item_id", "item_value"};
            const auto check_item = [&](const db_rows& rows, int id, int value) {
                EXPECT_TRUE(std::ranges::equal(rows.column_names(), item_names));
                EXPECT_EQ(rows.size(), 1U);
                if (rows.size() == 1U) {
                    EXPECT_EQ(rows.front().at("item_id").as<int>(), id);
                    EXPECT_EQ(rows.front().at("item_value").as<int>(), value);
                }
            };
            const auto warm_rows = co_await db.query(select, 1);
            check_item(warm_rows, 1, 10);

            const std::string call = "CALL " + proc_drain + "(?)";
            std::optional<db_rows> empty, called, call_status, updated;
            std::optional<db_exec_result> affected;
            task_group statements(db.worker());
            statements.spawn(mariadb_pipeline_test::collect_rows(db.query(select, 0), empty));
            statements.spawn(mariadb_pipeline_test::collect_rows(db.query(call, 1), called));
            statements.spawn(mariadb_pipeline_test::collect_rows(db.query("SELECT ROW_COUNT() AS call_affected"), call_status));
            statements.spawn(mariadb_pipeline_test::collect_exec(db.execute("UPDATE pipeline_items SET v = 22 WHERE id = 2"), affected));
            statements.spawn(mariadb_pipeline_test::collect_rows(db.query(select, 1), updated));
            co_await statements.join();

            EXPECT_TRUE(empty->empty() && std::ranges::equal(empty->column_names(), item_names));
            EXPECT_TRUE(called->size() == 1U && called->front().at("previous_value").as<int>() == 10);
            EXPECT_TRUE(call_status->size() == 1U && call_status->front().at("call_affected").as<int>() == 1);
            EXPECT_EQ(affected->affected_rows(), 1U);
            check_item(*updated, 1, 11);

            const auto after = co_await db.query("SELECT CONNECTION_ID() AS session_id, v FROM pipeline_items WHERE id = 2");
            EXPECT_TRUE(after.size() == 1U && after.front().at("session_id").as<std::uint64_t>() == session_id && after.front().at("v").as<int>() == 22);
            const auto status = co_await db.query("SHOW SESSION STATUS WHERE Variable_name IN ('Com_stmt_execute', 'Com_stmt_prepare')");
            EXPECT_EQ(status.size(), 2U);
            if (status.size() == 2U) {
                EXPECT_EQ(status[0].at("Value").as<unsigned int>(), 4U);
                EXPECT_EQ(status[1].at("Value").as<unsigned int>(), 2U);
            }
            check_item(warm_rows, 1, 10);

            // 2. Prepared CALL with OUT params rejects multi-result responses and reuses single OUT set.
            const auto ordinary = co_await db.query("CALL " + proc_out + "(?, @doubled)", 1);
            EXPECT_TRUE(std::ranges::equal(ordinary.column_names(), std::array<std::string_view, 2>{"v", "v"}));
            EXPECT_TRUE(ordinary.size() == 1U && ordinary.front()[0].as<int>() == 1 && ordinary.front()[1].as<int>() == 2);
            const std::string out_call = "CALL " + proc_out + "(?, ?)";
            for (const int item : {1, 2}) {
                SCOPED_TRACE(item);
                try {
                    (void)co_await db.query(out_call, item, nullptr);
                    ADD_FAILURE() << "CALL returned more than one result set";
                } catch (const std::invalid_argument& error) {
                    EXPECT_STREQ(error.what(), "SQL must not return more than one result set");
                }
                const auto check_after = co_await db.query("SELECT CONNECTION_ID() AS session_id, @doubled AS doubled");
                EXPECT_EQ(check_after.front().at("session_id").as<std::uint64_t>(), session_id);
                EXPECT_EQ(check_after.front().at("doubled").as<int>(), 2);
            }
            const auto out = co_await db.query(out_call, -3, nullptr);
            EXPECT_TRUE(std::ranges::equal(out.column_names(), std::array<std::string_view, 1>{"doubled"}));
            EXPECT_TRUE(out.size() == 1U && out.front().at("doubled").as<int>() == -6);

            // A shape error after draining CALL must not discard a clean session.
            for (const bool prepared : {false, true}) {
                for (const bool close_early : {false, true}) {
                    auto stream = prepared ? co_await db.query_stream("CALL " + proc_out + "(?, @doubled)", 2) : co_await db.query_stream("CALL " + proc_out + "(2, @doubled)");
                    if (close_early) {
                        EXPECT_THROW(co_await stream.close(), std::invalid_argument);
                    } else {
                        EXPECT_TRUE((co_await stream.read()).has_value());
                        EXPECT_THROW((void)co_await stream.read(), std::invalid_argument);
                    }
                    EXPECT_FALSE(stream.active());
                    co_await stream.close();
                    const auto after_error = co_await db.query("SELECT CONNECTION_ID() AS session_id");
                    EXPECT_EQ(after_error.front().at("session_id").as<std::uint64_t>(), session_id);
                }
            }

            // 3. Prepared stream preserves columns across EOF/early close and unblocks waiting query.
            (void)co_await db.execute("CREATE TEMPORARY TABLE cursor_items (id INT PRIMARY KEY, item_value INT NOT NULL)");
            (void)co_await db.execute("INSERT INTO cursor_items VALUES (1, 42)");
            constexpr std::string_view cur_sel = "SELECT item_value AS `Item Value`, id AS item_id FROM cursor_items WHERE id = ?";
            constexpr std::array<std::string_view, 2> cur_names{"Item Value", "item_id"};
            for (const bool close_early : {false, true}) {
                for (const int id : {0, 1}) {
                    auto stream = co_await db.query_stream(cur_sel, id);
                    const auto names = stream.column_names();
                    EXPECT_TRUE(std::ranges::equal(names, cur_names) && stream.active());
                    std::optional<db_rows> buffered;
                    task_group work(db.worker());
                    work.spawn(mariadb_pipeline_test::collect_rows(db.query("SELECT item_value AS buffered_value FROM cursor_items WHERE id = 1"), buffered));
                    EXPECT_FALSE(buffered.has_value());
                    work.spawn([](db_stream_result& s, int expected_id, bool early, std::array<std::string_view, 2> cols) -> task<void> {
                        if (!early) {
                            if (expected_id == 1) {
                                const auto row = co_await s.read();
                                EXPECT_TRUE(row && std::ranges::equal(row->column_names(), cols) && row->at("Item Value").as<int>() == 42 && row->at("item_id").as<int>() == 1 && s.active());
                            }
                            if (s.active()) {
                                EXPECT_FALSE(co_await s.read());
                            }
                        } else {
                            co_await s.close();
                        }
                    }(stream, id, close_early, cur_names));
                    co_await work.join();
                    EXPECT_FALSE(stream.active());
                    EXPECT_THROW((void)co_await stream.read(), std::logic_error);
                    co_await stream.close();
                    EXPECT_TRUE(!stream.active() && std::ranges::equal(stream.column_names(), cur_names) && std::ranges::equal(names, cur_names));
                    EXPECT_TRUE(buffered && buffered->size() == 1U && buffered->front().at("buffered_value").as<int>() == 42);
                }
            }

            // 4. SQL PREPARE replacement refreshes EXECUTE aliases in buffered and stream modes.
            constexpr std::string_view run_exec = "EXECUTE projected_value USING @input_value";
            (void)co_await db.execute("SET @input_value = 41");
            (void)co_await db.execute("PREPARE projected_value FROM 'SELECT CAST(? AS SIGNED) AS original'");
            const auto initial = co_await db.query(run_exec);
            EXPECT_TRUE(std::ranges::equal(initial.column_names(), std::array<std::string_view, 1>{"original"}) && initial.size() == 1U && initial.front().at("original").as<int>() == 41);
            (void)co_await db.execute("PREPARE projected_value FROM 'SELECT CAST(? AS SIGNED) + 1 AS updated, NULL AS detail'");
            constexpr std::array<std::string_view, 2> upd_names{"updated", "detail"};
            const auto check_upd = [](const db_row& row) {
                EXPECT_TRUE(row.at("updated").as<int>() == 42 && row.at("detail").type() == db_value_type::null && row.find("original").status_ == unique_lookup_status::absent);
            };
            const auto upd = co_await db.query(run_exec);
            EXPECT_TRUE(std::ranges::equal(upd.column_names(), upd_names) && upd.size() == 1U);
            if (upd.size() == 1U) {
                check_upd(upd.front());
            }
            auto exec_stream = co_await db.query_stream(run_exec);
            EXPECT_TRUE(std::ranges::equal(exec_stream.column_names(), upd_names));
            if (const auto row = co_await exec_stream.read()) {
                check_upd(*row);
            } else {
                ADD_FAILURE();
            }
            EXPECT_FALSE(co_await exec_stream.read());
            (void)co_await db.execute("DEALLOCATE PREPARE projected_value");
            EXPECT_TRUE(initial.size() == 1U && initial.front().at("original").as<int>() == 41);
        } catch (...) {
            failure = std::current_exception();
        }
        (void)co_await db.execute("DROP PROCEDURE IF EXISTS " + proc_drain);
        (void)co_await db.execute("DROP PROCEDURE IF EXISTS " + proc_out);
        if (failure) {
            std::rethrow_exception(failure);
        }
    });
}

TEST(Ruvia, db_mariadb_live_native_transaction_binary_frames_and_aggregates) {
    using namespace ruvia;
    pipeline_test::run_prepared(db_driver::mariadb, {.queue_capacity_ = 8}, [](const db_executor db) -> task<void> {
        // 1. Binary frames across text, prepared, stream, empty reuse, and rollback.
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
        constexpr std::array staged{field_values{std::string_view("\xff\0", 2), std::nullopt}, original[2]};
        const auto check_row = [](const db_row& row, int id, const field_values& expected) {
            EXPECT_EQ(row.at("frame_id").as<int>(), id);
            for (std::size_t i = 0; i < expected.size(); ++i) {
                const auto f = row[i + 1];
                const auto raw = f.raw_bytes();
                EXPECT_EQ(f.is_null(), !expected[i].has_value());
                EXPECT_FALSE(f.raw_text().has_value());
                if (expected[i]) {
                    EXPECT_TRUE(f.type() == db_value_type::bytes && raw && std::ranges::equal(*raw, as_bytes(*expected[i])));
                } else {
                    EXPECT_FALSE(raw);
                }
            }
        };
        const auto check_rows = [&](const db_rows& rows, int first_id, const auto& expected) {
            EXPECT_TRUE(std::ranges::equal(rows.column_names(), names) && rows.size() == expected.size());
            for (std::size_t i = 0; i < (std::min)(rows.size(), expected.size()); ++i) {
                check_row(rows[i], first_id + static_cast<int>(i), expected[i]);
            }
        };

        const auto text = co_await db.query(text_select);
        std::optional<db_rows> initial, empty, updated;
        co_await db.in_transaction([&](db_transaction& tx) -> task<void> {
            initial.emplace(co_await tx.query(select, 1));
            empty.emplace(co_await tx.query(select, 4));
            EXPECT_TRUE(empty->empty() && std::ranges::equal(empty->column_names(), names));
            EXPECT_EQ((co_await tx.execute("UPDATE transaction_frames SET tag = X'FF00', payload = NULL WHERE id = 2")).affected_rows(), 1U);
            updated.emplace(co_await tx.query(select, 2));
            co_await tx.rollback();
        });
        for (const bool native : {false, true}) {
            std::array<std::array<std::optional<std::vector<std::byte>>, 2>, original.size()> copied{};
            {
                auto stream = native ? co_await db.query_stream(select, 1) : co_await db.query_stream(text_select);
                EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
                for (std::size_t i = 0; i < original.size(); ++i) {
                    const auto row = co_await stream.read();
                    if (!row) {
                        ADD_FAILURE();
                        break;
                    }
                    check_row(*row, static_cast<int>(i) + 1, original[i]);
                    copied[i] = {row->at("tag").as<std::vector<std::byte>>(), row->at("payload").as<std::vector<std::byte>>()};
                }
                if (stream.active()) {
                    EXPECT_FALSE(co_await stream.read());
                }
            }
            for (std::size_t i = 0; i < original.size(); ++i) {
                for (std::size_t j = 0; j < 2; ++j) {
                    EXPECT_EQ(copied[i][j].has_value(), original[i][j].has_value());
                    if (copied[i][j] && original[i][j]) {
                        EXPECT_TRUE(std::ranges::equal(*copied[i][j], as_bytes(*original[i][j])));
                    }
                }
            }
        }
        check_rows(co_await db.query(select, 1), 1, original);
        check_rows(text, 1, original);
        check_rows(*initial, 1, original);
        EXPECT_TRUE(empty->empty() && std::ranges::equal(empty->column_names(), names));
        check_rows(*updated, 2, staged);

        // 2. Prepared aggregates across empty groups, commit, NULL-only groups, and rollback.
        (void)co_await db.execute("CREATE TEMPORARY TABLE transaction_totals (bucket INT NOT NULL, amount DECIMAL(28,8), reading DOUBLE) ENGINE=InnoDB");
        constexpr std::string_view agg_sel =
            "SELECT CAST(COUNT(amount) AS UNSIGNED) AS `Entry Count`, SUM(amount) AS exact_total, SUM(reading) AS measured_total "
            "FROM transaction_totals WHERE bucket = ? GROUP BY bucket";
        constexpr std::array<std::string_view, 3> agg_names{"Entry Count", "exact_total", "measured_total"};
        constexpr std::string_view total = "12345678901234567890.12345669";
        const auto check_total = [&](const db_rows& rows, std::optional<std::string_view> exact, std::optional<double> measured) {
            EXPECT_TRUE(std::ranges::equal(rows.column_names(), agg_names) && rows.size() == 1U);
            if (rows.size() == 1U) {
                const auto row = rows.front();
                EXPECT_TRUE(row.at("Entry Count").type() == db_value_type::unsigned_value && row.at("Entry Count").as<std::uint64_t>() == (exact ? 2U : 0U));
                EXPECT_TRUE(row.at("exact_total").type() == (exact ? db_value_type::decimal : db_value_type::null) && !row.at("exact_total").raw_text() && row.at("exact_total").as<std::string>() == exact);
                EXPECT_TRUE(row.at("measured_total").type() == (measured ? db_value_type::double_ : db_value_type::null) && row.at("measured_total").as<double>() == measured);
            }
        };
        const auto before_ins = co_await db.query(agg_sel, 17);
        EXPECT_TRUE(before_ins.empty() && std::ranges::equal(before_ins.column_names(), agg_names));
        std::optional<db_rows> inserted;
        co_await db.in_transaction([&](db_transaction& tx) -> task<void> {
            EXPECT_EQ((co_await tx.execute("INSERT INTO transaction_totals VALUES (?, 12345678901234567890.12345678, 1.125), (?, -0.00000009, -0.25)", 17, 17)).affected_rows(), 2U);
            inserted.emplace(co_await tx.query(agg_sel, 17));
            check_total(*inserted, total, 0.875);
            co_await tx.commit();
        });
        check_total(co_await db.query(agg_sel, 17), total, 0.875);
        co_await db.in_transaction([&](db_transaction& tx) -> task<void> {
            EXPECT_EQ((co_await tx.execute("UPDATE transaction_totals SET amount = NULL, reading = NULL WHERE bucket = ?", 17)).affected_rows(), 2U);
            check_total(co_await tx.query(agg_sel, 17), std::nullopt, std::nullopt);
            EXPECT_EQ((co_await tx.execute("DELETE FROM transaction_totals WHERE bucket = ?", 17)).affected_rows(), 2U);
            const auto gone = co_await tx.query(agg_sel, 17);
            EXPECT_TRUE(gone.empty() && std::ranges::equal(gone.column_names(), agg_names));
            co_await tx.rollback();
        });
        check_total(co_await db.query(agg_sel, 17), total, 0.875);
        EXPECT_TRUE(before_ins.empty());
        check_total(*inserted, total, 0.875);
    });
}

TEST(Ruvia, db_mariadb_pipeline_concurrency_errors_procedures_and_explicit_batch_draining) {
    using namespace ruvia;
    using mariadb_pipeline_test::peer_type;
    using mariadb_pipeline_test::reply;

    // 1. Concurrent pipelining, affected_rows / insert_id ordering, and CALL draining.
    {
        peer_type peer(std::vector<reply>{
                           {.rows_ = {"a"}, .batch_ = 4},
                           {.rows_ = {"b"}},
                           {.column_ = "", .affected_rows_ = 3, .insert_id_ = 7},
                           {.rows_ = {"p"}, .procedure_ = true},
                           {.column_ = "", .affected_rows_ = 2, .batch_ = 2},
                           {.column_ = "", .affected_rows_ = 300, .insert_id_ = 9},
                           {.rows_ = {"after"}},
                       },
            peer_type::after_startup::idle);
        std::array<pipeline_test::outcome, 7> out;
        test::run_db_client(peer.config(db_driver::mariadb), {.queue_capacity_ = 8}, [&](db_client& c) -> task<void> {
            const auto ex = c.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            task_group g(c.worker());
            g.spawn(pipeline_test::query(ex, "SELECT v FROM a", out[0]));
            g.spawn(pipeline_test::query(ex, "SELECT v FROM b", out[1]));
            g.spawn(pipeline_test::execute(ex, "INSERT INTO c (v) VALUES (1)", out[2]));
            g.spawn(pipeline_test::query(ex, "CALL p()", out[3]));
            co_await g.join();
            task_group g2(c.worker());
            g2.spawn(pipeline_test::execute(ex, "UPDATE d SET v = 2", out[4]));
            g2.spawn(pipeline_test::execute(ex, "INSERT INTO e (v) SELECT v FROM f", out[5]));
            co_await g2.join();
            co_await pipeline_test::query(ex, "SELECT v FROM after", out[6]);
        });
        EXPECT_TRUE(out[0].value_ == "a" && out[1].value_ == "b" && out[2].affected_rows_ == 3U && out[2].insert_id_ == 7U && out[3].value_ == "p");
        EXPECT_TRUE(out[4].affected_rows_ == 2U && !out[4].insert_id_.has_value() && out[5].affected_rows_ == 300U && out[5].insert_id_ == 9U && out[6].value_ == "after");
        EXPECT_EQ(peer.startups(), std::size_t{1});
    }

    // 2. Isolated statement errors (1146, 4025 above client range, wrong result shape) keep connection; 1927 retires it.
    {
        peer_type peer(std::vector<reply>{
                           {.rows_ = {"a"}, .batch_ = 5},
                           {.error_ = "Table doesn't exist", .code_ = 1146, .sql_state_ = "42S02"},
                           {.error_ = "CONSTRAINT failed", .code_ = 4025, .sql_state_ = "23000"},
                           {.rows_ = {"x"}},
                           {.column_ = "", .affected_rows_ = 1},
                           {.rows_ = {"z"}, .batch_ = 2},
                           {.error_ = "Connection was killed", .code_ = 1927, .sql_state_ = "70100"},
                           {.rows_ = {"fresh"}},
                       },
            peer_type::after_startup::reaccept);
        std::array<pipeline_test::outcome, 8> out;
        test::run_db_client(peer.config(db_driver::mariadb), {.queue_capacity_ = 8}, [&](db_client& c) -> task<void> {
            const auto ex = c.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            task_group g(c.worker());
            g.spawn(pipeline_test::query(ex, "SELECT v FROM a", out[0]));
            g.spawn(pipeline_test::query(ex, "SELECT v FROM b", out[1]));
            g.spawn(pipeline_test::execute(ex, "INSERT INTO t VALUES (-1)", out[2]));
            g.spawn(pipeline_test::execute(ex, "SELECT v FROM x", out[3]));
            g.spawn(pipeline_test::query(ex, "UPDATE y SET v = 1", out[4]));
            co_await g.join();
            task_group g2(c.worker());
            g2.spawn(pipeline_test::query(ex, "SELECT v FROM z", out[5]));
            g2.spawn(pipeline_test::query(ex, "SELECT v FROM killed", out[6]));
            co_await g2.join();
            co_await pipeline_test::query(ex, "SELECT v FROM c", out[7]);
        });
        EXPECT_TRUE(out[0].value_ == "a" && out[1].error_ == backend_error_code::command_failed && out[1].sql_state_ == "42S02");
        EXPECT_TRUE(out[2].error_ == backend_error_code::command_failed && out[2].sql_state_ == "23000" && out[3].refused_ && out[4].refused_);
        EXPECT_TRUE(out[5].value_ == "z" && out[6].error_ == backend_error_code::io_error && out[7].value_ == "fresh");
        EXPECT_EQ(peer.startups(), std::size_t{2});
    }

    // 3. Explicit pipeline drains mid-row error (reusable) and retires desynced multi-result.
    for (const bool desynced : {false, true}) {
        std::vector<reply> replies = desynced
            ? std::vector<reply>{{.column_ = "", .status_ = 2 | 8, .batch_ = 2}, {.rows_ = {"stale"}}, {.rows_ = {"fresh"}}}
            : std::vector<reply>{{.rows_ = {"a"}, .error_ = "double overflow", .code_ = 1690, .sql_state_ = "22003", .batch_ = 2, .error_after_rows_ = true}, {.rows_ = {"b"}}, {.rows_ = {"after"}}};
        peer_type peer(std::move(replies), desynced ? peer_type::after_startup::reaccept : peer_type::after_startup::idle);
        test::run_db_client(peer.config(db_driver::mariadb), {.queue_capacity_ = 8}, [&](db_client& c) -> task<void> {
            const auto ex = c.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            auto batch = ex.pipeline();
            if (desynced) {
                batch.execute("UPDATE t SET x = 1").query("SELECT v FROM stale");
            } else {
                batch.query("SELECT v FROM a").query("SELECT v FROM b");
            }
            try {
                (void)co_await batch.flush();
                ADD_FAILURE();
            } catch (const db_error& error) {
                if (desynced) {
                    EXPECT_NE(error.code(), backend_error_code::command_failed);
                } else {
                    EXPECT_EQ(error.code(), backend_error_code::command_failed);
                }
            }
            const auto rows = co_await ex.query(desynced ? "SELECT v FROM fresh" : "SELECT v FROM after");
            EXPECT_TRUE(rows.size() == 1U && rows.front().at("v").as<std::string>() == std::optional<std::string>(desynced ? "fresh" : "after"));
        });
        EXPECT_EQ(peer.startups(), desynced ? std::size_t{2} : std::size_t{1});
    }
}

TEST(Ruvia, db_mariadb_stream_protocol_failure_retires_connection) {
    using namespace ruvia;
    using mariadb_pipeline_test::peer_type;
    using mariadb_pipeline_test::reply;
    peer_type peer(std::vector<reply>{{.error_ = "Malformed packet", .code_ = 2027, .sql_state_ = "HY000"}, {.rows_ = {"fresh"}}},
        peer_type::after_startup::reaccept);
    test::run_db_client(peer.config(db_driver::mariadb), {}, [](db_client& client) -> task<void> {
        const auto db = client.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        try {
            (void)co_await db.query_stream("SELECT v FROM broken");
            ADD_FAILURE() << "stream accepted a malformed packet";
        } catch (const db_error& error) {
            EXPECT_EQ(error.code(), backend_error_code::protocol_error);
            EXPECT_EQ(error.kind(), db_error_kind::protocol_mismatch);
            EXPECT_EQ(error.vendor_code(), 2027);
        }
        const auto rows = co_await db.query("SELECT v FROM fresh");
        EXPECT_TRUE(rows.size() == 1U && rows.front().at("v").as<std::string_view>() == "fresh");
    });
    EXPECT_EQ(peer.startups(), 2U);
}

TEST(Ruvia, db_mariadb_stream_deadlines_session_state_and_pipeline_reuse) {
    using namespace ruvia;
    using mariadb_pipeline_test::peer_type;
    using mariadb_pipeline_test::reply;

    // 1. Stream EOF/close drains CALL status, preserves retained rows & column_names(), reuses pipeline.
    for (const bool close_early : {false, true}) {
        for (const bool empty : {false, true}) {
            peer_type peer(std::vector<reply>{
                               {.rows_ = {"kept", "also kept"}},
                               {.rows_ = empty ? std::vector<std::string>{} : std::vector<std::string>{"first", "second"}, .procedure_ = true},
                               {.rows_ = {"after a"}, .batch_ = 2},
                               {.rows_ = {"after b"}},
                           },
                peer_type::after_startup::idle);
            std::array<pipeline_test::outcome, 2> out;
            test::run_db_client(peer.config(db_driver::mariadb), {.queue_capacity_ = 8}, [&](db_client& c) -> task<void> {
                const auto ex = c.executor().with_options({.timeout_ = std::chrono::seconds(5)});
                const auto kept = co_await ex.query("SELECT v FROM retained");
                auto stream = co_await ex.query_stream("CALL streamed_rows()");
                const auto names = stream.column_names();
                EXPECT_TRUE(names.size() == 1U && names.front() == "v");
                if (close_early) {
                    co_await stream.close();
                } else {
                    std::vector<std::string> vals;
                    while (auto row = co_await stream.read()) {
                        vals.emplace_back(row->at("v").as<std::string_view>().value_or(""));
                    }
                    EXPECT_EQ(vals, (empty ? std::vector<std::string>{} : std::vector<std::string>{"first", "second"}));
                }
                EXPECT_FALSE(stream.active());
                co_await stream.close();
                EXPECT_TRUE(stream.column_names().data() == names.data() && names.front() == "v");
                task_group g(c.worker());
                g.spawn(pipeline_test::query(ex, "SELECT v FROM after_a", out[0]));
                g.spawn(pipeline_test::query(ex, "SELECT v FROM after_b", out[1]));
                co_await g.join();
                EXPECT_TRUE(kept.size() == 2U && kept[0].at("v").as<std::string_view>() == "kept" && kept[1].at("v").as<std::string_view>() == "also kept");
            });
            EXPECT_TRUE(out[0].value_ == "after a" && out[1].value_ == "after b" && peer.startups() == 1U);
        }
    }

    // The packet following the last drainable row may report a server error.
    {
        peer_type peer(std::vector<reply>{{.rows_ = std::vector<std::string>(64, "unread"), .error_ = "double overflow", .code_ = 1690, .sql_state_ = "22003", .error_after_rows_ = true}},
            peer_type::after_startup::idle);
        test::run_db_client(peer.config(db_driver::mariadb), {.queue_capacity_ = 8}, [](db_client& c) -> task<void> {
            auto stream = co_await c.executor().query_stream("SELECT v FROM items");
            try {
                co_await stream.close();
                ADD_FAILURE() << "stream close lost the server error";
            } catch (const db_error& error) {
                EXPECT_EQ(error.code(), backend_error_code::command_failed);
                EXPECT_EQ(error.vendor_code(), 1690);
            }
            EXPECT_FALSE(stream.active());
        });
    }

    // 2. Shared read() deadline across EOF + procedure status vs fresh close() deadline after idle.
    for (const bool explicit_close : {false, true}) {
        peer_type peer(std::vector<reply>{
                           {.rows_ = {"first"}, .procedure_ = true, .row_end_hold_ = 1, .procedure_status_hold_ = 2},
                           {.rows_ = {"clean"}},
                       },
            explicit_close ? peer_type::after_startup::idle : peer_type::after_startup::reaccept);
        auto cfg = peer.config(db_driver::mariadb);
        cfg.read_timeout_.reset();
        pipeline_test::outcome res, next;
        bool done = false, done_before_status = explicit_close;
        test::run_db_client(cfg, {.queue_capacity_ = 8}, [&](db_client& c) -> task<void> {
            const auto ex = c.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            auto stream = co_await ex.with_options({.timeout_ = std::chrono::milliseconds(200)}).query_stream(explicit_close ? "CALL close_after_idle()" : "CALL delayed_status()");
            const auto first = co_await stream.read();
            EXPECT_TRUE(first && first->at("v").as<std::string_view>() == "first");
            if (explicit_close) {
                (void)co_await sleep_for(c.worker(), std::chrono::milliseconds(250));
                EXPECT_TRUE(stream.active());
            }
            task_group g(c.worker());
            g.spawn(mariadb_pipeline_test::finish_stream(stream, explicit_close, res, done));
            if (!explicit_close) {
                (void)co_await sleep_for(c.worker(), std::chrono::milliseconds(120));
            }
            peer.release_hold(1);
            (void)co_await sleep_for(c.worker(), std::chrono::milliseconds(explicit_close ? 80 : 160));
            done_before_status = done;
            peer.release_hold(2);
            co_await g.join();
            EXPECT_FALSE(stream.active());
            co_await stream.close();
            co_await pipeline_test::query(ex, "SELECT v FROM after", next);
        });
        EXPECT_EQ(done_before_status, !explicit_close);
        EXPECT_EQ(next.value_, "clean");
        if (explicit_close) {
            EXPECT_TRUE(!res.error_.has_value() && res.value_ == "closed" && peer.startups() == 1U);
        } else {
            EXPECT_TRUE(res.error_ == backend_error_code::timeout && res.value_.empty() && peer.startups() == 2U);
        }
    }

    // 3. Rowless stream and CALL stream check session state (retire in-tx 3 & autocommit=0, keep 2).
    for (const std::uint16_t status : {std::uint16_t{2}, std::uint16_t{3}, std::uint16_t{0}}) {
        const std::string_view sql = status == 3 ? "START TRANSACTION" : (status == 0 ? "SET autocommit = 0" : "UPDATE t SET v = 1");
        peer_type peer(std::vector<reply>{{.column_ = "", .status_ = status}, {.rows_ = {"next"}}},
            status == 2 ? peer_type::after_startup::idle : peer_type::after_startup::reaccept);
        pipeline_test::outcome next;
        bool refused = false;
        test::run_db_client(peer.config(db_driver::mariadb), {.queue_capacity_ = 8}, [&](db_client& c) -> task<void> {
            const auto ex = c.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            try {
                (void)co_await ex.query_stream(sql);
            } catch (const std::invalid_argument&) {
                refused = true;
            }
            co_await pipeline_test::query(ex, "SELECT v FROM next_borrower", next);
        });
        EXPECT_TRUE(refused && next.value_ == "next");
        EXPECT_EQ(peer.startups(), status == 2 ? std::size_t{1} : std::size_t{2});
    }
    for (const std::uint16_t status : {std::uint16_t{3}, std::uint16_t{0}}) {
        for (const bool close_early : {false, true}) {
            peer_type peer(std::vector<reply>{{.rows_ = {"first", "second"}, .status_ = status, .procedure_ = true}, {.rows_ = {"next"}}}, peer_type::after_startup::reaccept);
            pipeline_test::outcome next;
            test::run_db_client(peer.config(db_driver::mariadb), {.queue_capacity_ = 8}, [&](db_client& c) -> task<void> {
                const auto ex = c.executor().with_options({.timeout_ = std::chrono::seconds(5)});
                auto stream = co_await ex.query_stream(status == 3 ? "CALL begin_and_select()" : "CALL disable_autocommit_and_select()");
                const auto first = co_await stream.read();
                EXPECT_TRUE(first && first->at("v").as<std::string_view>() == "first");
                if (close_early) {
                    co_await stream.close();
                } else {
                    const auto second = co_await stream.read();
                    EXPECT_TRUE(second && second->at("v").as<std::string_view>() == "second");
                    EXPECT_FALSE(co_await stream.read());
                }
                EXPECT_FALSE(stream.active());
                co_await pipeline_test::query(ex, "SELECT v FROM next_borrower", next);
            });
            EXPECT_TRUE(next.value_ == "next" && peer.startups() == 2U);
        }
    }
}

TEST(Ruvia, db_mariadb_pipeline_abandonment_timeouts_transactions_and_security) {
    using namespace ruvia;
    using mariadb_pipeline_test::peer_type;
    using mariadb_pipeline_test::reply;

    // 1. Single abandoned pipelined statement (head/follower, cancel/timeout) leaves others & connection intact.
    constexpr std::array<std::string_view, 3> sql{"SELECT v FROM a", "SELECT v FROM b", "SELECT v FROM c"};
    constexpr std::array<std::string_view, 3> vals{"a", "b", "c"};
    enum class interruption {
        local_stop,
        foreign_stop,
        timeout,
    };
    for (const std::size_t ab_idx : {std::size_t{0}, std::size_t{1}}) {
        for (const auto cause : {interruption::local_stop, interruption::foreign_stop, interruption::timeout}) {
            const bool cancel = cause != interruption::timeout;
            const bool unsent = cancel && ab_idx == 1;
            std::vector<reply> replies{{.rows_ = {"a"}, .deferred_ = true, .batch_ = unsent ? std::size_t{2} : std::size_t{3}}};
            if (!unsent) {
                replies.push_back({.rows_ = {"b"}});
            }
            replies.push_back({.rows_ = {"c"}});
            replies.push_back({.rows_ = {"d"}});
            peer_type peer(std::move(replies), peer_type::after_startup::idle);
            std::array<pipeline_test::outcome, 4> out;
            test::run_db_client(peer.config(db_driver::mariadb), {.queue_capacity_ = 8}, [&](db_client& c) -> task<void> {
                const auto ex = c.executor();
                stop_source stop;
                const auto ab = cancel ? ex.with_options({.stop_token_ = stop.token()}) : ex.with_options({.timeout_ = std::chrono::milliseconds(100)});
                task_group others(c.worker()), abandoned(c.worker());
                for (std::size_t i = 0; i < sql.size(); ++i) {
                    (i == ab_idx ? abandoned : others).spawn(pipeline_test::query(i == ab_idx ? ab : ex, sql[i], out[i]));
                }
                if (cause == interruption::foreign_stop) {
                    // The reader already queued its next turn. It must see the
                    // foreign stop before sending a cancelled follower.
                    std::thread sender([&stop] {
                        stop.request_stop();
                    });
                    sender.join();
                } else {
                    stop.request_stop();
                }
                co_await abandoned.join();
                peer.release_replies();
                co_await others.join();
                co_await pipeline_test::query(ex, "SELECT v FROM d", out[3]);
            });
            for (std::size_t i = 0; i < sql.size(); ++i) {
                if (i == ab_idx) {
                    EXPECT_TRUE(out[i].error_ == (cancel ? backend_error_code::cancelled : backend_error_code::timeout) && out[i].value_.empty());
                } else {
                    EXPECT_EQ(out[i].value_, vals[i]);
                }
            }
            EXPECT_TRUE(out[3].value_ == "d" && peer.maria_queries().size() == (unsent ? 3U : 4U) && peer.startups() == 1U);
        }
    }

    // 2. All-abandoned closes connection; waiting transaction avoids starvation.
    {
        peer_type peer(std::vector<reply>{{.rows_ = {"a"}, .deferred_ = true}, {.rows_ = {"c"}}}, peer_type::after_startup::reaccept);
        std::array<pipeline_test::outcome, 3> out;
        test::run_db_client(peer.config(db_driver::mariadb), {.queue_capacity_ = 8}, [&](db_client& c) -> task<void> {
            const auto ex = c.executor();
            stop_source stop;
            const auto st = ex.with_options({.stop_token_ = stop.token()});
            task_group g(c.worker());
            g.spawn(pipeline_test::query(st, "SELECT v FROM a", out[0]));
            g.spawn(pipeline_test::query(st, "SELECT v FROM b", out[1]));
            stop.request_stop();
            co_await g.join();
            peer.release_replies();
            co_await pipeline_test::query(ex, "SELECT v FROM c", out[2]);
        });
        EXPECT_TRUE(out[0].error_ == backend_error_code::cancelled && out[1].error_ == backend_error_code::cancelled && out[2].value_ == "c" && peer.startups() == 2U);
        EXPECT_EQ(peer.maria_queries(), (std::vector<std::string>{"SELECT v FROM a", "SELECT v FROM c"}));
    }
    {
        peer_type peer(std::vector<reply>{{.rows_ = {"a"}, .deferred_ = true}, {.column_ = "", .status_ = 3}, {.column_ = ""}, {.rows_ = {"b"}}, {.rows_ = {"c"}}, {.rows_ = {"d"}}}, peer_type::after_startup::idle);
        std::array<pipeline_test::outcome, 5> out;
        test::run_db_client(peer.config(db_driver::mariadb), {.queue_capacity_ = 8}, [&](db_client& c) -> task<void> {
            const auto ex = c.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            task_group g(c.worker());
            g.spawn(pipeline_test::query(ex, "SELECT v FROM a", out[0]));
            g.spawn(pipeline_test::begin_and_commit(ex, out[4]));
            g.spawn(pipeline_test::query(ex, "SELECT v FROM b", out[1]));
            g.spawn(pipeline_test::query(ex, "SELECT v FROM c", out[2]));
            g.spawn(pipeline_test::query(ex, "SELECT v FROM d", out[3]));
            peer.release_replies();
            co_await g.join();
        });
        EXPECT_TRUE(out[4].value_ == "committed" && out[0].value_ == "a" && out[1].value_ == "b" && out[2].value_ == "c" && out[3].value_ == "d" && peer.startups() == 1U);
        EXPECT_EQ(peer.maria_queries(), (std::vector<std::string>{"SELECT v FROM a", "START TRANSACTION", "COMMIT", "SELECT v FROM b", "SELECT v FROM c", "SELECT v FROM d"}));
    }

    // 3. Lost connection, close() in every phase, pipeline read_timeout_, millisecond tx read_timeout_, and raw BEGIN retirement.
    for (const bool first_answered : {false, true}) {
        std::vector<reply> replies;
        if (first_answered) {
            replies.push_back({.rows_ = {"a"}});
        }
        replies.push_back({.batch_ = first_answered ? std::size_t{2} : std::size_t{3}, .drop_ = true});
        peer_type peer(std::move(replies), peer_type::after_startup::idle);
        std::array<pipeline_test::outcome, 3> out;
        test::run_db_client(peer.config(db_driver::mariadb), {.queue_capacity_ = 8}, [&](db_client& c) -> task<void> {
            const auto ex = c.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            task_group g(c.worker());
            g.spawn(pipeline_test::query(ex, "SELECT v FROM a", out[0]));
            g.spawn(pipeline_test::execute(ex, "UPDATE b SET v = 1", out[1]));
            g.spawn(pipeline_test::query(ex, "SELECT v FROM c", out[2]));
            co_await g.join();
        });
        EXPECT_TRUE(first_answered ? (out[0].value_ == "a") : (out[0].error_ == backend_error_code::io_error));
        EXPECT_TRUE(out[1].error_ == backend_error_code::io_error && out[2].error_ == backend_error_code::io_error);
    }
    {
        peer_type peer(std::vector<reply>{{.rows_ = {"x"}, .deferred_ = true}}, peer_type::after_startup::idle);
        std::vector<pipeline_test::outcome> out(40);
        test::run_db_client(peer.config(db_driver::mariadb), {.queue_capacity_ = 8}, [&](db_client& c) -> task<void> {
            const auto ex = c.executor();
            task_group g(c.worker());
            for (auto& r : out) {
                g.spawn(pipeline_test::query(ex, "SELECT v FROM t", r));
            }
            c.request_stop();
            co_await g.join();
        });
        for (const auto& r : out) {
            EXPECT_TRUE(r.error_ == backend_error_code::cancelled || r.error_ == backend_error_code::closing);
        }
    }
    {
        peer_type peer(std::vector<reply>{{.rows_ = {"a"}, .deferred_ = true, .batch_ = 3}, {.rows_ = {"b"}}, {.rows_ = {"c"}}, {.rows_ = {"d"}}}, peer_type::after_startup::reaccept);
        auto cfg = peer.config(db_driver::mariadb);
        cfg.read_timeout_ = std::chrono::milliseconds(100);
        std::array<pipeline_test::outcome, 4> out;
        test::run_db_client(cfg, {.queue_capacity_ = 8}, [&](db_client& c) -> task<void> {
            const auto ex = c.executor();
            task_group g(c.worker());
            g.spawn(pipeline_test::query(ex, "SELECT v FROM a", out[0]));
            g.spawn(pipeline_test::query(ex, "SELECT v FROM b", out[1]));
            g.spawn(pipeline_test::query(ex, "SELECT v FROM c", out[2]));
            co_await g.join();
            peer.release_replies();
            co_await pipeline_test::query(ex, "SELECT v FROM d", out[3]);
        });
        EXPECT_TRUE(out[0].error_ == backend_error_code::timeout && out[1].error_ == backend_error_code::timeout && out[2].error_ == backend_error_code::timeout && out[3].value_ == "d" && peer.startups() == 2U);
    }
    {
        peer_type peer(std::vector<reply>{{.column_ = "", .status_ = 3}, {.rows_ = {"late"}, .status_ = 3, .hold_ = 1}, {.rows_ = {"clean"}}}, peer_type::after_startup::reaccept);
        auto cfg = peer.config(db_driver::mariadb);
        cfg.read_timeout_ = std::chrono::milliseconds(100);
        pipeline_test::outcome res, next;
        bool done = false, done_before_reply = false;
        test::run_db_client(cfg, {.queue_capacity_ = 8}, [&](db_client& c) -> task<void> {
            const auto ex = c.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            bool tx_retired = false;
            co_await ex.in_transaction([&](db_transaction& tx) -> task<void> {
                EXPECT_TRUE(tx.active());
                task_group g(c.worker());
                g.spawn(mariadb_pipeline_test::transaction_query(tx, res, done));
                (void)co_await sleep_for(c.worker(), std::chrono::milliseconds(350));
                done_before_reply = done;
                peer.release_hold(1);
                co_await g.join();
                tx_retired = !tx.active();
                EXPECT_TRUE(tx_retired);
            });
            if (tx_retired) {
                co_await pipeline_test::query(ex, "SELECT v FROM after_transaction_timeout", next);
            }
        });
        EXPECT_TRUE(done_before_reply && res.error_ == backend_error_code::timeout && res.value_.empty() && next.value_ == "clean" && peer.startups() == 2U);
    }
    {
        peer_type peer(std::vector<reply>{{.column_ = "", .status_ = 3}, {.rows_ = {"fresh"}}}, peer_type::after_startup::reaccept);
        std::array<pipeline_test::outcome, 2> out;
        test::run_db_client(peer.config(db_driver::mariadb), {.queue_capacity_ = 8}, [&](db_client& c) -> task<void> {
            const auto ex = c.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            co_await pipeline_test::execute(ex, "BEGIN", out[0]);
            co_await pipeline_test::query(ex, "SELECT v FROM t", out[1]);
        });
        EXPECT_TRUE(!out[0].error_.has_value() && out[1].value_ == "fresh" && peer.startups() == 2U);
    }

    // 4. SET sql_mode barrier, LOCAL INFILE refusal (leading & whitespace-prefixed), and binary params behind SET NAMES gbk.
    {
        constexpr std::uint16_t no_backslash = 512;
        peer_type peer(std::vector<reply>{
                           {.column_ = "", .status_ = 2 | no_backslash, .tracked_ = {{"sql_mode", "NO_BACKSLASH_ESCAPES"}}},
                           {.rows_ = {"x"}, .status_ = 2 | no_backslash},
                           {.rows_ = {"y"}, .status_ = 2 | no_backslash},
                       },
            peer_type::after_startup::idle);
        std::array<pipeline_test::outcome, 3> out;
        test::run_db_client(peer.config(db_driver::mariadb), {.queue_capacity_ = 8}, [&](db_client& c) -> task<void> {
            const auto ex = c.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            task_group g(c.worker());
            g.spawn(pipeline_test::execute(ex, "SET sql_mode = 'NO_BACKSLASH_ESCAPES'", out[0]));
            g.spawn(mariadb_pipeline_test::query_with(ex, "SELECT ? AS v", "x' , 1 AS w -- ", out[1]));
            g.spawn(mariadb_pipeline_test::query_with(ex, "SELECT ? AS v", "y\\' , 2 AS w -- ", out[2]));
            co_await g.join();
        });
        EXPECT_TRUE(!out[0].error_.has_value() && out[1].value_ == "x" && out[2].value_ == "y");
        EXPECT_EQ(peer.maria_commands(), (std::vector<std::string>{"query:SET sql_mode = 'NO_BACKSLASH_ESCAPES'", "prepare:SELECT ? AS v", "execute:1:s:x' , 1 AS w -- ", "execute:1:s:y\\' , 2 AS w -- "}));
    }
    {
        test::scoped_temp_directory dir("ruvia-mariadb-infile");
        const auto path = (dir.path() / "load_data_local.txt").generic_string();
        {
            std::ofstream file(path, std::ios::binary | std::ios::trunc);
            file << "row1\nrow2\n";
        }
        for (const bool leading : {true, false}) {
            const std::string target = leading ? path : "/nonexistent/ruvia";
            const std::string load = (leading ? "LOAD DATA LOCAL INFILE '" : "  LOAD DATA LOCAL INFILE '") + target + "' INTO TABLE t";
            peer_type peer(std::vector<reply>{{.rows_ = {"a"}}, {.column_ = "", .affected_rows_ = 2, .local_infile_ = target}, {.rows_ = {"c"}}}, peer_type::after_startup::reaccept);
            std::array<pipeline_test::outcome, 3> out;
            test::run_db_client(peer.config(db_driver::mariadb), {.queue_capacity_ = 8}, [&](db_client& c) -> task<void> {
                const auto ex = c.executor().with_options({.timeout_ = std::chrono::seconds(5)});
                task_group g(c.worker());
                g.spawn(pipeline_test::query(ex, "SELECT v FROM a", out[0]));
                g.spawn(pipeline_test::execute(ex, load, out[1]));
                g.spawn(pipeline_test::query(ex, "SELECT v FROM c", out[2]));
                co_await g.join();
            });
            EXPECT_TRUE(out[0].value_ == "a" && out[1].error_ == backend_error_code::command_failed && out[2].value_ == "c" && peer.startups() == 1U);
            EXPECT_EQ(peer.maria_commands(), (std::vector<std::string>{"query:SELECT v FROM a", "query:" + load, "infile:", "query:SELECT v FROM c"}));
        }
    }
    {
        peer_type peer(std::vector<reply>{{.column_ = ""}, {.rows_ = {"x"}}, {.rows_ = {"y"}}, {.rows_ = {"z"}}}, peer_type::after_startup::idle, 1, false);
        std::array<pipeline_test::outcome, 4> out;
        const std::string nul_param("a\0\\b", 4);
        test::run_db_client(peer.config(db_driver::mariadb), {.queue_capacity_ = 8}, [&](db_client& c) -> task<void> {
            const auto ex = c.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            task_group g(c.worker());
            g.spawn(pipeline_test::execute(ex, "SET NAMES gbk", out[0]));
            g.spawn(mariadb_pipeline_test::query_with(ex, "SELECT ? AS v", "\xbf\\' , 1 -- ", out[1]));
            g.spawn(mariadb_pipeline_test::query_with(ex, "SELECT ? AS v", nul_param, out[2]));
            co_await g.join();
            co_await pipeline_test::query(ex, "SELECT v FROM done", out[3]);
        });
        EXPECT_TRUE(!out[0].error_.has_value() && out[1].value_ == "x" && out[2].value_ == "y" && out[3].value_ == "z");
        EXPECT_EQ(peer.maria_commands(), (std::vector<std::string>{
                                             "query:SET NAMES gbk",
                                             "prepare:SELECT ? AS v",
                                             "execute:1:s:\xbf\\' , 1 -- ",
                                             "close:1",
                                             "prepare:SELECT ? AS v",
                                             std::string("execute:2:s:") + nul_param,
                                             "close:2",
                                             "query:SELECT v FROM done",
                                         }));
    }
}
