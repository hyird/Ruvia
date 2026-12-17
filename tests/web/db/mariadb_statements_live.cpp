#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "db_test_harness.h"
#include "ruvia/db_executor.h"
#include "ruvia/db_query.h"
#include "ruvia/db_schema.h"
#include "ruvia/stop_token.h"
#include "ruvia/task_group.h"
#include "web/db/mariadb_statements_support.h"
#include "worker_task_fixture.h"

namespace mariadb_statement_test {
namespace {
inline ruvia::task<void> expect_statement_counts(ruvia::db_executor db, std::size_t executions, std::optional<std::size_t> prepares = std::nullopt) {
    const auto status = co_await db.query(prepares
            ? "SHOW SESSION STATUS WHERE Variable_name IN ('Com_stmt_execute', 'Com_stmt_prepare')"
            : "SHOW SESSION STATUS LIKE 'Com_stmt_execute'");
    if (prepares) {
        EXPECT_EQ(values(status), (std::vector<std::optional<std::string>>{"Com_stmt_execute", std::to_string(executions), "Com_stmt_prepare", std::to_string(*prepares)}));
    } else {
        EXPECT_EQ(values(status), (std::vector<std::optional<std::string>>{"Com_stmt_execute", std::to_string(executions)}));
    }
}

inline void expect_execution_delta(const ruvia::db_rows& before, const ruvia::db_rows& after, unsigned expected) {
    ASSERT_EQ(before.size(), 1U);
    ASSERT_EQ(after.size(), 1U);
    const auto count = before.front().at("Value").as<unsigned>();
    ASSERT_TRUE(count);
    EXPECT_EQ(after.front().at("Value").as<unsigned>(), *count + expected);
}

// Each borrowed row must be checked before the next read invalidates it.
template <typename index_type, typename check_type>
ruvia::task<void> expect_stream_rows(ruvia::db_stream_result& stream, index_type first, index_type end, check_type check) {
    for (auto i = first; i < end; ++i) {
        const auto row = co_await stream.read();
        if (!row) {
            ADD_FAILURE() << "Premature EOF before row " << i;
            break;
        }
        check(*row, i);
    }
    if (stream.active()) {
        EXPECT_FALSE(co_await stream.read());
    }
}

inline void expect_text_row(const ruvia::db_row& row, std::span<const std::string_view> names, std::span<const std::optional<std::string_view>> expected) {
    for (std::size_t i = 0; i < names.size(); ++i) {
        SCOPED_TRACE(names[i]);
        const auto field = row.at(names[i]);
        EXPECT_EQ(field.type(), expected[i] ? ruvia::db_value_type::string : ruvia::db_value_type::null);
        EXPECT_EQ(field.raw_text(), expected[i]);
    }
}

template <std::size_t width, std::size_t count>
void expect_text_rows(const ruvia::db_rows& rows, const std::array<std::string_view, width>& names, const std::array<std::array<std::optional<std::string_view>, width>, count>& expected) {
    ASSERT_TRUE(std::ranges::equal(rows.column_names(), names));
    ASSERT_EQ(rows.size(), count);
    for (std::size_t i = 0; i < count; ++i) {
        SCOPED_TRACE(i);
        expect_text_row(rows[i], names, expected[i]);
    }
}

template <typename run_type>
void with_live_mariadb(run_type&& run, std::size_t pool_size = 1) {
    using namespace ruvia;
    const auto live_config = test::live_db_config("RUVIA_MARIA_PREPARED_PORT", db_driver::mariadb, pool_size);
    if (!live_config) {
        GTEST_SKIP() << "Set RUVIA_MARIA_PREPARED_PORT to an isolated MariaDB instance (database, user and password: ruvia)";
    }
    test::run_db_client(*live_config, {.queue_capacity_ = 8}, [&run](db_client& connected) {
        return run(connected.executor());
    });
}

}  // namespace
}  // namespace mariadb_statement_test

TEST(Ruvia, db_mariadb_live_prepared_affected_rows_and_empty_selects) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](const db_executor db) -> task<void> {
        (void)co_await db.execute("CREATE TEMPORARY TABLE prepared_affected_rows (id INT PRIMARY KEY, v INT NOT NULL)");
        (void)co_await db.execute("INSERT INTO prepared_affected_rows VALUES (1, 7), (2, 8)");

        // MariaDB reports changed, not matched, rows without CLIENT_FOUND_ROWS.
        constexpr std::string_view update = "UPDATE prepared_affected_rows SET v = ? WHERE id >= ?";
        EXPECT_EQ((co_await db.execute(update, 8, 1)).affected_rows(), 1U);
        EXPECT_EQ((co_await db.execute(update, 8, 1)).affected_rows(), 0U);
        EXPECT_EQ((co_await db.execute(update, 8, 3)).affected_rows(), 0U);

        constexpr std::string_view upsert = "INSERT INTO prepared_affected_rows VALUES (?, ?) ON DUPLICATE KEY UPDATE v = VALUES(v)";
        EXPECT_EQ((co_await db.execute(upsert, 3, 9)).affected_rows(), 1U);
        EXPECT_EQ((co_await db.execute(upsert, 3, 8)).affected_rows(), 2U);
        EXPECT_EQ((co_await db.execute(upsert, 3, 8)).affected_rows(), 0U);

        constexpr std::string_view select = "SELECT id, v FROM prepared_affected_rows WHERE id = ?";
        const auto empty = co_await db.query(select, 4);
        EXPECT_TRUE(empty.empty());
        constexpr std::array<std::string_view, 2> names{"id", "v"};
        EXPECT_TRUE(std::ranges::equal(empty.column_names(), names));
        for (const auto id : {4, 3}) {
            SCOPED_TRACE(id);
            try {
                (void)co_await db.execute(select, id);
                ADD_FAILURE() << "execute() accepted a SELECT result set";
            } catch (const std::invalid_argument&) {
            }
        }
        try {
            (void)co_await db.query(update, 8, 3);
            ADD_FAILURE() << "query() accepted an UPDATE without a result set";
        } catch (const std::invalid_argument&) {
        }

        // The temporary table also ensures these results came from the same session.
        EXPECT_EQ((co_await db.execute(update, 10, 3)).affected_rows(), 1U);
        const auto rows = co_await db.query(select, 3);
        EXPECT_EQ(mariadb_statement_test::values(rows), (std::vector<std::optional<std::string>>{"3", "10"}));
        co_await mariadb_statement_test::expect_statement_counts(db, 12, 3);

        (void)co_await db.execute("CREATE TEMPORARY TABLE insert_metadata (id INT AUTO_INCREMENT PRIMARY KEY, v INT NOT NULL) AUTO_INCREMENT=40");
        const auto text_insert = co_await db.execute("INSERT INTO insert_metadata (v) VALUES (20), (21)");
        EXPECT_EQ(text_insert.affected_rows(), 2U);
        EXPECT_EQ(text_insert.last_insert_id(), 40U);
        const auto prepared_insert = co_await db.execute("INSERT INTO insert_metadata (v) VALUES (?)", 22);
        EXPECT_EQ(prepared_insert.affected_rows(), 1U);
        EXPECT_EQ(prepared_insert.last_insert_id(), 42U);
    });
}

TEST(Ruvia, db_mariadb_live_cached_prepared_select_refreshes_metadata_after_ddl) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](const db_executor db) -> task<void> {
        const auto table = test::isolated_name("prepared_reparse");
        const auto select = "SELECT t.id AS item_id, t.* FROM " + table + " AS t WHERE t.id >= ? ORDER BY t.id";
        const auto drop_table = "DROP TABLE IF EXISTS " + table;
        (void)co_await db.execute(drop_table);
        (void)co_await db.execute("CREATE TABLE " + table + " (id INT PRIMARY KEY, amount INT NULL)");

        std::exception_ptr failure;
        try {
            (void)co_await db.execute("INSERT INTO " + table + " VALUES (1, 42), (2, NULL)");
            constexpr std::array<std::string_view, 3> initial_names{"item_id", "id", "amount"};
            constexpr std::array<std::string_view, 4> added_names{"item_id", "id", "note", "amount"};
            constexpr std::array<std::string_view, 4> retyped_names{"item_id", "id", "note", "quantity"};
            constexpr std::array<std::string_view, 3> final_names{"item_id", "id", "quantity"};
            constexpr auto large_quantity = std::uint64_t{1} << 63;
            const auto check_rows = [&](const db_rows& rows, std::span<const std::string_view> names, db_value_type amount_type, auto expected_amount) {
                const auto actual_names = rows.column_names();
                ASSERT_EQ(actual_names.size(), names.size());
                for (std::size_t i = 0; i < names.size(); ++i) {
                    ASSERT_EQ(actual_names[i], names[i]) << "column " << i;
                }
                ASSERT_EQ(rows.size(), 2U);
                EXPECT_EQ(rows[0].at("item_id").as<int>(), 1);
                EXPECT_EQ(rows[1].at("item_id").as<int>(), 2);
                if (names.size() == added_names.size()) {
                    EXPECT_EQ(rows[0].at("note").raw_text(), "ready");
                    EXPECT_TRUE(rows[1].at("note").is_null());
                }
                const auto amount = names.back();
                EXPECT_EQ(rows[0].at(amount).type(), amount_type);
                EXPECT_EQ(rows[0].at(amount).as<decltype(expected_amount)>(), expected_amount);
                EXPECT_TRUE(rows[1].at(amount).is_null());
            };

            const auto expect_width_change = [&]() -> task<void> {
                try {
                    (void)co_await db.query(select, 1);
                    ADD_FAILURE() << "The cached statement accepted a different column count";
                } catch (const db_error& error) {
                    EXPECT_EQ(error.code(), backend_error_code::command_failed);
                    EXPECT_EQ(error.vendor_code(), 2057);  // CR_NEW_STMT_METADATA
                }
            };
            const auto session_before = co_await db.query("SELECT CONNECTION_ID() AS session_id");
            check_rows(co_await db.query(select, 1), initial_names, db_value_type::signed_value, 42);

            // Keep the prepared handle on one session without a transaction
            // or a DDL-blocking metadata lock between calls.
            (void)co_await db.execute("ALTER TABLE " + table + " ADD COLUMN note VARCHAR(12) NULL AFTER id");
            (void)co_await db.execute("UPDATE " + table + " SET note = 'ready' WHERE id = 1");
            co_await expect_width_change();
            const auto added = co_await db.query(select, 1);
            check_rows(added, added_names, db_value_type::signed_value, 42);

            const auto before = co_await db.query(
                "SHOW STATUS WHERE Variable_name IN ('Com_stmt_execute', 'Com_stmt_prepare', 'Com_stmt_reprepare')");
            (void)co_await db.execute("ALTER TABLE " + table + " CHANGE COLUMN amount quantity BIGINT UNSIGNED NULL");
            (void)co_await db.execute("UPDATE " + table + " SET quantity = 9223372036854775808 WHERE id = 1");
            for (int use = 0; use < 3; ++use) {
                SCOPED_TRACE(use);
                check_rows(co_await db.query(select, 1), retyped_names, db_value_type::unsigned_value, large_quantity);
            }
            const auto after = co_await db.query(
                "SHOW SESSION STATUS WHERE Variable_name IN ('Com_stmt_execute', 'Com_stmt_prepare', 'Com_stmt_reprepare')");
            // MariaDB counts the automatic reprepare in both totals: three
            // client executions without replay and only one new client prepare.
            EXPECT_EQ(after[0].at("Value").as<int>(), before[0].at("Value").as<int>().value() + 4);
            EXPECT_EQ(after[1].at("Value").as<int>(), before[1].at("Value").as<int>().value() + 2);
            EXPECT_EQ(after[2].at("Value").as<int>(), before[2].at("Value").as<int>().value() + 1);
            check_rows(added, added_names, db_value_type::signed_value, 42);

            (void)co_await db.execute("ALTER TABLE " + table + " DROP COLUMN note");
            co_await expect_width_change();
            check_rows(co_await db.query(select, 1), final_names, db_value_type::unsigned_value, large_quantity);
            const auto session_after = co_await db.query("SELECT CONNECTION_ID() AS session_id");
            EXPECT_EQ(session_after[0].at("session_id").as<std::uint64_t>(), session_before[0].at("session_id").as<std::uint64_t>());
        } catch (...) {
            failure = std::current_exception();
        }
        (void)co_await db.execute(drop_table);
        if (failure != nullptr) {
            std::rethrow_exception(failure);
        }
    });
}

TEST(Ruvia, db_mariadb_live_cached_prepared_select_refreshes_types_without_renaming_aliases) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](const db_executor db) -> task<void> {
        const auto table = test::isolated_name("prepared_retype");
        const auto drop_table = "DROP TABLE IF EXISTS " + table;
        const auto select =
            "SELECT amount AS item, real_value AS fraction, data_value AS payload, instant AS moment, padded AS padded_item "
            "FROM " +
            table + " WHERE id >= ? ORDER BY id";
        (void)co_await db.execute(drop_table);
        (void)co_await db.execute(
            "CREATE TABLE " + table + " (id INT PRIMARY KEY, amount INT, real_value DECIMAL(8,3), data_value VARCHAR(12), instant DATETIME, padded INT)");

        std::exception_ptr failure;
        try {
            (void)co_await db.execute(
                "INSERT INTO " + table + " VALUES (1, 42, 1.250, 'hello', '2024-02-29 12:03:04', 42), (2, NULL, NULL, NULL, NULL, NULL)");
            const auto check_rows = [](const db_rows& rows, bool retyped) {
                constexpr std::array<std::string_view, 5> names{"item", "fraction", "payload", "moment", "padded_item"};
                ASSERT_TRUE(std::ranges::equal(rows.column_names(), names));
                ASSERT_EQ(rows.size(), 2U);
                const auto row = rows[0];
                EXPECT_EQ(row.at("item").type(), retyped ? db_value_type::unsigned_value : db_value_type::signed_value);
                EXPECT_EQ(row.at("item").as<std::uint64_t>(), retyped ? std::uint64_t{1} << 63 : 42U);
                EXPECT_EQ(row.at("fraction").type(), retyped ? db_value_type::double_ : db_value_type::decimal);
                EXPECT_EQ(row.at("fraction").as<double>(), 1.25);
                EXPECT_EQ(row.at("payload").type(), retyped ? db_value_type::bytes : db_value_type::string);
                if (retyped) {
                    EXPECT_FALSE(row.at("payload").raw_text().has_value());
                    EXPECT_TRUE(row.at("payload").raw_bytes() && std::ranges::equal(*row.at("payload").raw_bytes(), as_bytes(std::string_view("hello"))));
                } else {
                    EXPECT_EQ(row.at("payload").raw_text(), "hello");
                }
                EXPECT_EQ(row.at("moment").type(), db_value_type::utc_microseconds);
                EXPECT_FALSE(row.at("moment").raw_text().has_value());
                EXPECT_EQ(row.at("moment").as<std::string>(), retyped ? "2024-02-29T12:03:04.123000Z" : "2024-02-29T12:03:04.000000Z");
                EXPECT_EQ(row.at("padded_item").type(), retyped ? db_value_type::string : db_value_type::signed_value);
                EXPECT_EQ(row.at("padded_item").as<std::string>(), retyped ? "00042" : "42");
                for (const auto name : names) {
                    EXPECT_TRUE(rows[1].at(name).is_null()) << name;
                }
            };
            check_rows(co_await db.query(select, 1), false);
            const auto before = co_await db.query(
                "SHOW STATUS WHERE Variable_name IN ('Com_stmt_prepare', 'Com_stmt_reprepare', 'Resultset_metadata_skipped')");
            (void)co_await db.execute(
                "ALTER TABLE " + table +
                " MODIFY amount BIGINT UNSIGNED, MODIFY real_value DOUBLE, MODIFY data_value VARBINARY(12), "
                "MODIFY instant DATETIME(6), MODIFY padded INT(5) ZEROFILL");
            (void)co_await db.execute("UPDATE " + table + " SET amount = 9223372036854775808, instant = '2024-02-29 12:03:04.123000' WHERE id = 1");
            for (int use = 0; use < 3; ++use) {
                SCOPED_TRACE(use);
                check_rows(co_await db.query(select, 1), true);
            }
            const auto after = co_await db.query(
                "SHOW SESSION STATUS WHERE Variable_name IN ('Com_stmt_prepare', 'Com_stmt_reprepare', 'Resultset_metadata_skipped')");
            // The only prepare is the server's automatic reprepare. The
            // following executions reuse it with omitted result metadata.
            EXPECT_EQ(after[0].at("Value").as<int>(), before[0].at("Value").as<int>().value() + 1);
            EXPECT_EQ(after[1].at("Value").as<int>(), before[1].at("Value").as<int>().value() + 1);
            EXPECT_GE(after[2].at("Value").as<int>(), before[2].at("Value").as<int>().value() + 2);
        } catch (...) {
            failure = std::current_exception();
        }
        (void)co_await db.execute(drop_table);
        if (failure != nullptr) {
            std::rethrow_exception(failure);
        }
    });
}

TEST(Ruvia, db_mariadb_live_prepared_pipeline_orders_nullable_aliases_like_transactions) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](const db_executor db) -> task<void> {
        (void)co_await db.execute(
            "CREATE TEMPORARY TABLE prepared_pipeline_order (id INT PRIMARY KEY, tier INT, score INT) ENGINE=InnoDB");
        (void)co_await db.execute(
            "INSERT INTO prepared_pipeline_order VALUES (1, NULL, 10), (2, 1, 7), (3, 1, NULL), (4, NULL, NULL), (5, 1, 7), (6, 2, 99)");
        const auto make_page = [](int first_id) {
            const auto id = db_expr::column("id");
            db_query page;
            page.select({id.as("item_id"), db_expr::column("tier").as("bucket"), db_expr::column("score").as("rank_score")})
                .from("prepared_pipeline_order")
                .where(id >= first_id)
                .order_by(db_expr::column("bucket"), order_direction::asc, db_nulls_order::last)
                .add_order_by(db_expr::column("rank_score"), order_direction::desc, db_nulls_order::first)
                .add_order_by(id)
                .limit(5);
            return page;
        };
        struct ranked_row final {
            int id_;
            std::optional<int> bucket_;
            std::optional<int> score_;
        };
        constexpr std::array<ranked_row, 5> all{{{3, 1, {}}, {2, 1, 7}, {5, 1, 7}, {6, 2, 99}, {4, {}, {}}}};
        constexpr std::array<ranked_row, 4> tail{{{3, 1, {}}, {5, 1, 7}, {6, 2, 99}, {4, {}, {}}}};
        const auto expect_page = [](const db_rows& rows, std::span<const ranked_row> expected) {
            constexpr std::array<std::string_view, 3> columns{"item_id", "bucket", "rank_score"};
            EXPECT_TRUE(std::ranges::equal(rows.column_names(), columns));
            ASSERT_EQ(rows.size(), expected.size());
            for (std::size_t i = 0; i < expected.size(); ++i) {
                SCOPED_TRACE(i);
                EXPECT_EQ(rows[i].at("item_id").as<int>(), expected[i].id_);
                EXPECT_EQ(rows[i].at("bucket").as<int>(), expected[i].bucket_);
                EXPECT_EQ(rows[i].at("rank_score").as<int>(), expected[i].score_);
            }
        };
        constexpr std::string_view insert = "INSERT INTO prepared_pipeline_order VALUES (?, ?, ?)";
        const auto duplicate = [insert](auto commands) -> task<void> {
            try {
                (void)co_await commands.execute(insert, 2, 9, 9);
                ADD_FAILURE() << "MariaDB accepted a duplicate primary key";
            } catch (const db_error& error) {
                EXPECT_EQ(error.code(), backend_error_code::command_failed);
                EXPECT_EQ(error.vendor_code(), 1062);
                EXPECT_EQ(error.sqlstate(), "23000");
            }
        };
        const auto first_page = make_page(1);
        const auto tail_page = make_page(3);
        const auto before = co_await db.query("SHOW SESSION STATUS LIKE 'Com_stmt_execute'");
        // Prime the prepared handles before joining the shared lane concurrently.
        expect_page(co_await db.query(first_page), all);
        co_await duplicate(db);
        const auto collect = [&](const db_query& page, std::span<const ranked_row> expected) -> task<void> {
            expect_page(co_await db.query(page), expected);
        };
        task_group queries(db.worker());
        queries.spawn(collect(first_page, all));
        queries.spawn(duplicate(db));
        queries.spawn(collect(tail_page, tail));
        co_await queries.join();
        const auto after = co_await db.query("SHOW SESSION STATUS WHERE Variable_name = 'Com_stmt_execute'");
        EXPECT_EQ(after[0].at("Value").as<int>(), before[0].at("Value").as<int>().value() + 5);

        co_await db.in_transaction([&](db_transaction& tx) -> task<void> {
            expect_page(co_await tx.query(first_page), all);
            expect_page(co_await tx.query(tail_page), tail);
            EXPECT_EQ((co_await tx.execute(insert, 7, 0, nullptr)).affected_rows(), 1U);
            constexpr std::array<ranked_row, 5> staged{{{7, 0, {}}, {3, 1, {}}, {2, 1, 7}, {5, 1, 7}, {6, 2, 99}}};
            expect_page(co_await tx.query(first_page), staged);
            co_await tx.rollback();
        });
        // The temporary table survives the successful rollback, but its staged row does not.
        expect_page(co_await db.query(first_page), all);

        // A direct error without a savepoint rolls back the transaction
        // before the connection returns to the shared lane.
        constexpr std::string_view session = "SELECT @@in_transaction AS in_tx WHERE ? = 1";
        co_await db.in_transaction([&](db_transaction& failed) -> task<void> {
            EXPECT_EQ((co_await failed.execute(insert, 7, 0, nullptr)).affected_rows(), 1U);
            co_await duplicate(failed.with_options({}));
            EXPECT_FALSE(failed.active());
            if (failed.active()) {
                co_await failed.rollback();
            }
        });
        const auto recovered = co_await db.query(session, 1);
        EXPECT_EQ(recovered[0].at("in_tx").as<int>(), 0);
        expect_page(co_await db.query(first_page), all);
    });
}

TEST(Ruvia, db_mariadb_live_prepared_cancellation_retires_session_after_transaction) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](const db_executor db) -> task<void> {
        // Hold the second lease throughout so session identity is meaningful
        // on both sides of the cancellation.
        co_await db.in_transaction([&](db_transaction& observer) -> task<void> {
            constexpr std::string_view session = "SELECT CONNECTION_ID() AS id, @@in_transaction AS in_tx, @@autocommit AS autocommit WHERE ? = 1";
            for (const bool exclusive : {false, true}) {
                SCOPED_TRACE(exclusive ? "exclusive" : "shared");
                std::uint64_t id = 0;
                const auto observe_session = [&](bool blocked) -> task<bool> {
                    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
                    do {
                        const auto rows = co_await observer.query("SELECT STATE FROM information_schema.PROCESSLIST WHERE ID = ?", id);
                        if (blocked ? !rows.empty() && rows[0].at("STATE").raw_text() == "User lock" : rows.empty()) {
                            co_return true;
                        }
                        (void)co_await sleep_for(db.worker(), std::chrono::milliseconds(10));
                    } while (std::chrono::steady_clock::now() < deadline);
                    co_return false;
                };
                const auto wait = [](std::string gate_name, auto commands) -> task<void> {
                    try {
                        // Only a cancellation should end the wait in this test.
                        (void)co_await commands.query("SELECT GET_LOCK(?, 25)", gate_name);
                        ADD_FAILURE() << "The blocked MariaDB query completed without cancellation";
                    } catch (const db_error& error) {
                        EXPECT_EQ(error.code(), backend_error_code::cancelled);
                    }
                };
                bool entered = false;
                std::string gate;
                const auto cancel_wait = [&](auto& commands) -> task<void> {
                    gate = "ruvia_prepared_cancel_" + std::to_string(id);
                    const auto locked = co_await observer.query("SELECT GET_LOCK(?, 0) AS acquired", gate);
                    EXPECT_EQ(locked[0].at("acquired").template as<int>(), 1);
                    stop_source stop;
                    task_group pending(db.worker());
                    pending.spawn(wait(gate, commands.with_options({.stop_token_ = stop.token()})));
                    entered = co_await observe_session(true);
                    EXPECT_TRUE(entered) << "The prepared statement never reached the server lock wait";
                    stop.request_stop();
                    co_await pending.join();
                };
                co_await db.in_transaction([&](db_transaction& tx) -> task<void> {
                    const auto before = co_await tx.query(session, 1);
                    id = before[0].at("id").as<std::uint64_t>().value();
                    EXPECT_EQ(before[0].at("in_tx").as<int>(), 1);
                    if (!exclusive) {
                        co_await tx.commit();
                        co_return;
                    }
                    co_await cancel_wait(tx);
                    EXPECT_FALSE(tx.active());
                    if (tx.active()) {
                        co_await tx.rollback();
                    }
                });
                if (!exclusive) {
                    co_await cancel_wait(db);
                }
                const auto released = co_await observer.query("SELECT RELEASE_LOCK(?) AS released", gate);
                EXPECT_EQ(released[0].at("released").as<int>(), 1);
                if (!entered) {
                    co_await observer.rollback();
                    co_return;
                }
                EXPECT_TRUE(co_await observe_session(false));
                const auto after = co_await db.query(session, 1);
                EXPECT_NE(after[0].at("id").as<std::uint64_t>(), id);
                EXPECT_EQ(after[0].at("in_tx").as<int>(), 0);
                EXPECT_EQ(after[0].at("autocommit").as<int>(), 1);
            }
            co_await observer.rollback();
        });
    }, 2);
}

TEST(Ruvia, db_mariadb_live_prepared_retry_after_nested_savepoint_constraint_failure) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](const db_executor db) -> task<void> {
        (void)co_await db.execute(
            "CREATE TEMPORARY TABLE prepared_savepoint_rows ("
            "id BIGINT UNSIGNED PRIMARY KEY, payload VARCHAR(32) NOT NULL CHECK (CHAR_LENGTH(payload) > 0)) ENGINE=InnoDB");
        constexpr fixed_string insert = "INSERT INTO prepared_savepoint_rows VALUES (?, ?)";
        constexpr std::string_view select = "SELECT id, payload FROM prepared_savepoint_rows ORDER BY id";
        constexpr auto scratch_id = std::numeric_limits<std::uint64_t>::max();
        constexpr auto retry_id = scratch_id - 1;

        co_await db.in_transaction([&](db_transaction& transaction) -> task<void> {
            (void)co_await transaction.execute<insert>(std::uint64_t{1}, std::string_view("original"));
            co_await transaction.savepoint("batch");
            (void)co_await transaction.execute<insert>(std::uint64_t{2}, std::string_view("staged"));
            try {
                co_await transaction.in_savepoint("attempt", [&]() -> task<void> {
                    (void)co_await transaction.execute<insert>(scratch_id, std::string_view("discarded"));
                    (void)co_await transaction.execute<insert>(retry_id, std::string_view{});
                });
                ADD_FAILURE() << "MariaDB accepted a row violating the CHECK constraint";
            } catch (const db_error& error) {
                EXPECT_EQ(error.code(), backend_error_code::command_failed);
                EXPECT_EQ(error.vendor_code(), 4025);
                EXPECT_EQ(error.sqlstate(), "23000");
            }

            const auto recovered = co_await transaction.query(select);
            EXPECT_EQ(mariadb_statement_test::values(recovered), (std::vector<std::optional<std::string>>{"1", "original", "2", "staged"}));

            // The failed scope rolls back its writes without discarding the outer savepoint.
            co_await transaction.rollback_to_savepoint("batch");
            EXPECT_EQ((co_await transaction.execute<insert>(retry_id, std::string_view("retried"))).affected_rows(), 1U);
            co_await transaction.release_savepoint("batch");
            co_await transaction.commit();
        });

        // The temporary table proves the pool returned the same connection.
        // The counters show both savepoints were released and the prepared handle stayed cached.
        EXPECT_EQ((co_await db.execute<insert>(scratch_id, std::string_view("pooled"))).affected_rows(), 1U);
        const auto status = co_await db.query(
            "SHOW SESSION STATUS WHERE Variable_name IN ('Com_release_savepoint', 'Com_stmt_execute', 'Com_stmt_prepare')");
        EXPECT_EQ(mariadb_statement_test::values(status), (std::vector<std::optional<std::string>>{"Com_release_savepoint", "2", "Com_stmt_execute", "6", "Com_stmt_prepare", "1"}));
        const auto committed = co_await db.query(select);
        EXPECT_EQ(mariadb_statement_test::values(committed), (std::vector<std::optional<std::string>>{"1", "original", std::to_string(retry_id), "retried", std::to_string(scratch_id), "pooled"}));
    });
}

TEST(Ruvia, db_mariadb_live_nested_savepoints_release_before_outer_rollback_and_reuse) {
    using namespace ruvia;
    using mariadb_statement_test::values;
    using fields = std::vector<std::optional<std::string>>;
    mariadb_statement_test::with_live_mariadb([](const db_executor db) -> task<void> {
        (void)co_await db.execute("CREATE TEMPORARY TABLE prepared_savepoint_order (id INT PRIMARY KEY) ENGINE=InnoDB");
        constexpr std::string_view insert = "INSERT INTO prepared_savepoint_order VALUES (?)";
        constexpr std::string_view select = "SELECT id FROM prepared_savepoint_order ORDER BY id";
        (void)co_await db.execute(insert, 1);

        for (const bool commit : {false, true}) {
            SCOPED_TRACE(commit ? "commit" : "rollback");
            bool tx_active = true;
            co_await db.in_transaction([&](db_transaction& tx) -> task<void> {
                co_await tx.savepoint("outer_stage");
                (void)co_await tx.execute(insert, 2);
                const auto kept = co_await tx.in_savepoint("inner_stage", [&]() -> task<db_exec_result> {
                    (void)co_await tx.execute(insert, 3);
                    co_await tx.rollback_to_savepoint("inner_stage");
                    co_return co_await tx.execute(insert, 4);
                });
                EXPECT_EQ(kept.affected_rows(), 1U);
                EXPECT_EQ(values(co_await tx.query(select)), (fields{"1", "2", "4"}));

                // Releasing the inner savepoint preserves its writes until the
                // outer savepoint is rolled back.
                co_await tx.rollback_to_savepoint("outer_stage");
                EXPECT_EQ(values(co_await tx.query(select)), (fields{"1"}));
                (void)co_await tx.execute(insert, 5);
                co_await tx.release_savepoint("outer_stage");
                if (commit) {
                    co_await tx.commit();
                } else {
                    co_await tx.rollback();
                }
                tx_active = tx.active();
            });
            EXPECT_FALSE(tx_active);

            // The temporary table survives only on the original connection.
            EXPECT_EQ(values(co_await db.query(select)), (commit ? fields{"1", "5"} : fields{"1"}));
        }
        const auto releases = co_await db.query("SHOW SESSION STATUS LIKE 'Com_release_savepoint'");
        EXPECT_EQ(values(releases), (fields{"Com_release_savepoint", "4"}));
    });
}

TEST(Ruvia, db_mariadb_live_prepared_values_keep_types_and_lengths_on_reuse) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](const db_executor db) -> task<void> {
        const std::string wide_text = std::string(70 * 1024, 'w') + "\xF0\x9F\x8C\x8D";
        constexpr std::string_view short_text = "\xC3\xA9";
        std::vector<std::byte> wide_bytes(70 * 1024, std::byte{0xff});
        wide_bytes.back() = std::byte{0};
        constexpr std::array short_bytes{std::byte{0}, std::byte{0xff}, std::byte{0x80}};
        const auto check = [](const db_row& row, std::string_view expected_text, byte_view expected_bytes, double expected_real) {
            EXPECT_EQ(row[0].type(), db_value_type::string);
            EXPECT_EQ(row[0].raw_text(), expected_text);
            EXPECT_EQ(row[1].type(), db_value_type::bytes);
            const auto raw = row[1].raw_bytes();
            ASSERT_TRUE(raw.has_value());
            EXPECT_TRUE(std::ranges::equal(*raw, expected_bytes));
            EXPECT_TRUE(row[2].is_null());
            EXPECT_EQ(row[3].type(), db_value_type::double_);
            const auto real = row[3].as<double>();
            ASSERT_TRUE(real.has_value());
            EXPECT_EQ(*real, expected_real);
            EXPECT_EQ(std::signbit(*real), std::signbit(expected_real));
        };
        const auto check_result = [&check](const db_rows& rows, std::string_view text, byte_view bytes, double real) {
            ASSERT_EQ(rows.size(), std::size_t{1});
            check(rows.front(), text, bytes, real);
        };
        constexpr std::string_view sql = "SELECT ?, ?, ?, ?";
        const auto wide = co_await db.query(sql, std::string_view(wide_text), byte_view(wide_bytes), nullptr, -0.0);
        const auto empty = co_await db.query(sql, std::string_view{}, byte_view{}, nullptr, 0.0);
        const auto small = co_await db.query(sql, short_text, byte_view(short_bytes), nullptr, -1.25);
        // MariaDB's binary result encoder normalizes negative zero; the
        // parameter's sign bit is independently checked by the wire test above.
        check_result(wide, wide_text, wide_bytes, 0.0);
        check_result(empty, {}, {}, 0.0);
        check_result(small, short_text, short_bytes, -1.25);
        co_await mariadb_statement_test::expect_statement_counts(db, 3, 1);
        auto stream = co_await db.query_stream(sql, std::string_view(wide_text), byte_view(wide_bytes), nullptr, -0.0);
        if (const auto row = co_await stream.read()) {
            check(*row, wide_text, wide_bytes, 0.0);
        } else {
            ADD_FAILURE() << "Prepared query returned no row";
        }
        EXPECT_FALSE((co_await stream.read()).has_value());
        const auto after_stream = co_await db.query(sql, short_text, byte_view(short_bytes), nullptr, -1.25);
        check_result(after_stream, short_text, short_bytes, -1.25);

        (void)co_await db.execute("CREATE TEMPORARY TABLE prepared_binary_types (bits BIT(12), fraction FLOAT)");
        (void)co_await db.execute("INSERT INTO prepared_binary_types VALUES (0xabc, ?)", 0.125);
        const auto typed = co_await db.query("SELECT bits, fraction FROM prepared_binary_types WHERE fraction = ?", 0.125);
        if (typed.size() == 1) {
            const auto row = typed.front();
            EXPECT_EQ(row[0].type(), db_value_type::bytes);
            const auto bits = row[0].raw_bytes();
            constexpr std::array expected_bits{std::byte{0x0a}, std::byte{0xbc}};
            EXPECT_TRUE(bits && std::ranges::equal(*bits, expected_bits));
            EXPECT_EQ(row[1].type(), db_value_type::double_);
            EXPECT_EQ(row[1].as<float>(), 0.125F);
        } else {
            ADD_FAILURE() << "Prepared BIT/FLOAT query returned " << typed.size() << " rows";
        }
    });
}

TEST(Ruvia, db_mariadb_live_prepared_unsigned_keys_preserve_fixed_width_nullable_results) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](const db_executor db) -> task<void> {
        (void)co_await db.execute(
            "CREATE TEMPORARY TABLE prepared_unsigned_keys (id BIGINT UNSIGNED PRIMARY KEY, "
            "amount DECIMAL(30, 10), flags BIT(64), marker BINARY(4))");
        constexpr auto signed_max = static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)());
        constexpr auto unsigned_max = (std::numeric_limits<std::uint64_t>::max)();
        struct expected_row final {
            std::uint64_t id_;
            std::string_view id_text_;
            std::optional<std::string_view> amount_;
            std::uint64_t flags_;
            std::string_view flag_bytes_;
        };
        constexpr std::array<expected_row, 5> expected{{
            {0, "0", "0.0000000000", 0, std::string_view("\0\0\0\0\0\0\0\0", 8)},
            {signed_max, "9223372036854775807", "-9223372036854775807.0000000001", 1, std::string_view("\0\0\0\0\0\0\0\x01", 8)},
            {signed_max + 1, "9223372036854775808", std::nullopt, 0, {}},
            {unsigned_max - 1, "18446744073709551614", "18446744073709551614.0000000001", signed_max + 1, std::string_view("\x80\0\0\0\0\0\0\0", 8)},
            {unsigned_max, "18446744073709551615", "18446744073709551615.0000000000", unsigned_max, "\xff\xff\xff\xff\xff\xff\xff\xff"},
        }};
        for (const auto& row : expected) {
            if (row.amount_) {
                (void)co_await db.execute("INSERT INTO prepared_unsigned_keys VALUES (?, ?, ?, 'x')", row.id_, *row.amount_, row.flags_);
            } else {
                (void)co_await db.execute("INSERT INTO prepared_unsigned_keys VALUES (?, NULL, NULL, NULL)", row.id_);
            }
        }

        constexpr std::string_view select = "SELECT id AS item_id, amount, flags, marker FROM prepared_unsigned_keys WHERE id = ?";
        constexpr std::array<std::string_view, 4> names{"item_id", "amount", "flags", "marker"};
        const auto check = [](const db_row& row, const expected_row& expected_value) {
            const auto id = row.at("item_id");
            EXPECT_EQ(id.type(), db_value_type::unsigned_value);
            EXPECT_EQ(id.as<std::uint64_t>(), expected_value.id_);
            EXPECT_EQ(id.as<std::string>(), expected_value.id_text_);
            if (expected_value.id_ > signed_max) {
                EXPECT_THROW((void)id.as<std::int64_t>(), conversion_error);
            }
            if (!expected_value.amount_) {
                for (const auto name : {"amount", "flags", "marker"}) {
                    EXPECT_TRUE(row.at(name).is_null()) << name;
                    EXPECT_FALSE(row.at(name).raw_text()) << name;
                    EXPECT_FALSE(row.at(name).raw_bytes()) << name;
                }
                return;
            }
            EXPECT_EQ(row.at("amount").type(), expected_value.id_ == 0 ? db_value_type::decimal : db_value_type::string);
            EXPECT_EQ(row.at("amount").as<std::string>(), expected_value.amount_);
            EXPECT_EQ(row.at("flags").type(), db_value_type::bytes);
            EXPECT_TRUE(row.at("flags").raw_bytes() && std::ranges::equal(*row.at("flags").raw_bytes(), as_bytes(expected_value.flag_bytes_)));
            EXPECT_EQ(row.at("marker").type(), db_value_type::bytes);
            EXPECT_TRUE(row.at("marker").raw_bytes() && std::ranges::equal(*row.at("marker").raw_bytes(), as_bytes(std::string_view("x\0\0\0", 4))));
        };
        for (const auto& row : expected) {
            SCOPED_TRACE(row.id_);
            const auto rows = co_await db.query(select, row.id_);
            EXPECT_TRUE(std::ranges::equal(rows.column_names(), names));
            EXPECT_EQ(rows.size(), 1U);
            if (rows.size() == 1) {
                check(rows.front(), row);
            }
        }
        co_await mariadb_statement_test::expect_statement_counts(db, 10, 3);

        for (const auto& row : expected) {
            SCOPED_TRACE(row.id_);
            auto stream = co_await db.query_stream(select, row.id_);
            EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
            if (const auto streamed = co_await stream.read()) {
                check(*streamed, row);
                EXPECT_FALSE(co_await stream.read());
            } else {
                ADD_FAILURE() << "Prepared stream did not find the indexed key";
            }
        }
        co_await mariadb_statement_test::expect_statement_counts(db, 15);
    });
}

TEST(Ruvia, db_mariadb_live_bit_widths_preserve_raw_bytes_in_text_and_prepared_results) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](const db_executor db) -> task<void> {
        (void)co_await db.execute(
            "CREATE TEMPORARY TABLE native_bit_widths (id INT PRIMARY KEY, "
            "b1 BIT(1), b8 BIT(8), b9 BIT(9), b17 BIT(17))");
        (void)co_await db.execute(
            "INSERT INTO native_bit_widths VALUES (1, 1, 165, 451, 66214), "
            "(2, 0, 0, 3, 165), (3, NULL, NULL, NULL, NULL)");

        constexpr std::array<std::string_view, 4> names{"b1", "b8", "b9", "b17"};
        using expected_row = std::array<std::optional<std::string_view>, names.size()>;
        constexpr std::array expected{
            expected_row{"\x01", "\xa5", "\x01\xc3", "\x01\x02\xa6"},
            expected_row{std::string_view("\0", 1), std::string_view("\0", 1), std::string_view("\0\x03", 2), std::string_view("\0\0\xa5", 3)},
            expected_row{},
        };
        constexpr std::string_view select = "SELECT b1, b8, b9, b17 FROM native_bit_widths ORDER BY id";
        // The first parameterless execution uses COM_QUERY, the second uses MYSQL_STMT.
        for (const bool prepared : {false, true}) {
            SCOPED_TRACE(prepared ? "prepared protocol" : "text protocol");
            const auto rows = co_await db.query(select);
            EXPECT_TRUE(std::ranges::equal(rows.column_names(), names));
            EXPECT_EQ(rows.size(), expected.size());
            for (std::size_t i = 0; i < (std::min)(rows.size(), expected.size()); ++i) {
                SCOPED_TRACE(i);
                const auto& row = rows[i];
                for (std::size_t j = 0; j < names.size(); ++j) {
                    SCOPED_TRACE(names[j]);
                    const auto field = row.at(names[j]);
                    const auto raw = field.raw_bytes();
                    if (const auto value = expected[i][j]) {
                        if (prepared) {
                            EXPECT_EQ(field.type(), db_value_type::bytes);
                        }
                        EXPECT_TRUE(raw && std::ranges::equal(*raw, as_bytes(*value)));
                    } else {
                        EXPECT_TRUE(field.is_null());
                        EXPECT_FALSE(raw);
                    }
                }
            }
        }
    });
}

TEST(Ruvia, db_mariadb_live_boolean_and_tinyint_truth_values_in_text_and_prepared_results) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](const db_executor db) -> task<void> {
        (void)co_await db.execute(
            "CREATE TEMPORARY TABLE native_truth_values (id INT PRIMARY KEY, flag BOOLEAN, signal_value TINYINT(1))");
        (void)co_await db.execute(
            "INSERT INTO native_truth_values VALUES (1, TRUE, 1), (2, FALSE, 0), (3, NULL, NULL), (4, TRUE, -2)");

        constexpr std::string_view select =
            "SELECT flag AS stored_flag, signal_value AS stored_signal, signal_value = TRUE AS equals_true, "
            "signal_value IS TRUE AS is_truthy FROM native_truth_values ORDER BY id";
        constexpr std::array<std::string_view, 4> names{"stored_flag", "stored_signal", "equals_true", "is_truthy"};
        using expected_row = std::array<std::optional<std::int64_t>, names.size()>;
        constexpr std::array expected{
            expected_row{1, 1, 1, 1},
            expected_row{0, 0, 0, 0},
            expected_row{std::nullopt, std::nullopt, std::nullopt, 0},
            expected_row{1, -2, 0, 1},
        };
        const auto check = [&](const db_rows& rows, bool prepared) {
            EXPECT_TRUE(std::ranges::equal(rows.column_names(), names));
            ASSERT_EQ(rows.size(), expected.size());
            for (std::size_t i = 0; i < expected.size(); ++i) {
                SCOPED_TRACE(i);
                for (std::size_t j = 0; j < names.size(); ++j) {
                    SCOPED_TRACE(names[j]);
                    const auto field = rows[i].at(names[j]);
                    const auto value = expected[i][j];
                    EXPECT_EQ(field.as<std::int64_t>(), value);
                    if (!value) {
                        EXPECT_TRUE(field.is_null());
                        EXPECT_FALSE(field.raw_text());
                        EXPECT_FALSE(field.as<bool>().has_value());
                        continue;
                    }
                    EXPECT_EQ(field.as<std::string>(), std::to_string(*value));
                    if (!prepared) {
                        EXPECT_EQ(field.type(), db_value_type::string);
                    } else if (j < 2) {
                        EXPECT_EQ(field.type(), db_value_type::signed_value);
                    } else {
                        EXPECT_TRUE(field.type() == db_value_type::signed_value || field.type() == db_value_type::unsigned_value);
                    }
                    if (*value == 0 || *value == 1) {
                        EXPECT_EQ(field.as<bool>(), *value == 1);
                    } else {
                        // SQL IS TRUE accepts nonzero integers; C++ boolean conversion accepts only 0 and 1.
                        EXPECT_THROW((void)field.as<bool>(), conversion_error);
                    }
                }
            }
        };
        check(co_await db.query(select), false);
        check(co_await db.query(select), true);
    });
}

TEST(Ruvia, db_mariadb_live_prepared_numeric_pages_respect_ordinal_null_order) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](const db_executor db) -> task<void> {
        db_schema schema({.driver_ = db_driver::mariadb});
        schema.create_table({
            .name_ = "prepared_numeric_pages",
            .columns_ = {
                {.name_ = "id", .type_ = {.data_type_ = db_data_type::big_int}},
                {.name_ = "amount", .type_ = {.data_type_ = db_data_type::numeric, .precision_ = 65, .scale_ = 38}, .nullable_ = true},
                {.name_ = "weight", .type_ = {.data_type_ = db_data_type::double_}, .nullable_ = true},
            },
            .temporary_ = true,
        });
        const auto migrations = schema.compile("prepared_numeric_pages");
        (void)co_await db.execute(migrations.front().sql());
        constexpr std::string_view insert = "INSERT INTO prepared_numeric_pages VALUES (?, ?, ?)";
        constexpr std::int64_t wide_id = 9007199254740993;
        constexpr std::string_view lower = "9007199254740992.00000000000000000000000000000000000001";
        constexpr std::string_view upper = "9007199254740992.00000000000000000000000000000000000002";
        (void)co_await db.execute(insert, wide_id, lower, 1.25);
        (void)co_await db.execute(insert, 7, nullptr, 2.5);
        (void)co_await db.execute(insert, 8, upper, nullptr);
        (void)co_await db.execute(insert, 3, std::string_view("1"), -3.125);

        const auto id = db_expr::column("id");
        const auto amount = db_expr::case_when({{id > 0, db_expr::column("amount")}});
        db_query query;
        query.select({id.as("row_id"), amount.as("3"), db_expr::column("weight")})
            .from("prepared_numeric_pages")
            .where(id >= 3)
            .limit(2);

        const auto check_ascending = [&](const db_rows& rows) {
            ASSERT_EQ(rows.size(), 2U);
            EXPECT_EQ(rows[0].at("row_id").as<std::int64_t>(), wide_id);
            EXPECT_EQ(rows[0].at("3").raw_text(), lower);
            EXPECT_EQ(rows[0].at("weight").as<double>(), 1.25);
            EXPECT_EQ(rows[1].at("row_id").as<std::int64_t>(), 8);
            EXPECT_EQ(rows[1].at("3").raw_text(), upper);
            EXPECT_TRUE(rows[1].at("weight").is_null());
        };
        const auto check_descending = [&](const db_rows& rows) {
            ASSERT_EQ(rows.size(), 2U);
            EXPECT_EQ(rows[0].at("row_id").as<std::int64_t>(), 7);
            EXPECT_TRUE(rows[0].at("3").is_null());
            EXPECT_EQ(rows[0].at("weight").as<double>(), 2.5);
            EXPECT_EQ(rows[1].at("row_id").as<std::int64_t>(), 8);
            EXPECT_EQ(rows[1].at("3").raw_text(), upper);
        };
        // The alias "3" names projection two, not the third projection.
        const std::array orders{db_expr::column("3"), db_expr::raw_sql(" (+02) "), db_expr::value(2), db_expr::value(std::uint64_t{2})};
        for (std::size_t i = 0; i < orders.size(); ++i) {
            SCOPED_TRACE(i);
            query.order_by(orders[i], order_direction::asc, db_nulls_order::last).offset(1);
            check_ascending(co_await db.query(query));
            query.order_by(orders[i], order_direction::desc, db_nulls_order::first).offset(0);
            check_descending(co_await db.query(query));
        }
        // A bound double is a scalar constant, not a positional sort key.
        query.order_by(db_expr::value(2.0), order_direction::asc, db_nulls_order::last).add_order_by(id).offset(1);
        const auto scalar_order = co_await db.query(query);
        EXPECT_EQ(scalar_order.size(), 2U);
        if (scalar_order.size() == 2U) {
            EXPECT_EQ(scalar_order[0].at("row_id").as<std::int64_t>(), 7);
            EXPECT_EQ(scalar_order[1].at("row_id").as<std::int64_t>(), 8);
        }

        db_query wildcard;
        wildcard.select({db_expr::star()}).from("prepared_numeric_pages").order_by(db_expr::value(2), order_direction::asc, db_nulls_order::last);
        EXPECT_THROW((void)wildcard.compile(db_driver::mariadb), std::invalid_argument);
        wildcard.order_by(db_expr::value(2), order_direction::asc, db_nulls_order::first).limit(1);
        const auto native_null_order = co_await db.query(wildcard);
        EXPECT_EQ(native_null_order.size(), 1U);
        if (!native_null_order.empty()) {
            EXPECT_EQ(native_null_order[0].at("id").as<std::int64_t>(), 7);
        }
    });
}

TEST(Ruvia, db_mariadb_live_buffered_and_streamed_prepared_payloads_match) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](const db_executor db) -> task<void> {
        // Exercise the same prepared SELECT in both modes with variable-width
        // columns on either side of the stream's initial result buffer size.
        (void)co_await db.execute(
            "CREATE TEMPORARY TABLE prepared_payloads ("
            "id INT PRIMARY KEY, payload BLOB, token VARBINARY(1200), amount DECIMAL(65,38))");
        constexpr std::array lengths{257U, 0U, 0U, 256U, 1025U, 255U};
        constexpr std::size_t null_id = 2;
        constexpr std::array<std::string_view, 2> amounts{
            "-123456789012345678901234567.00012345678901234567890123456789000000",
            "0.00000000000000000000000000000000000001",
        };
        const auto make_bytes = [](std::size_t length, unsigned int step) {
            std::vector<std::byte> result(length);
            for (std::size_t i = 0; i < length; ++i) {
                result[i] = static_cast<std::byte>((i * step) % 256);
            }
            return result;
        };
        constexpr std::string_view insert = "INSERT INTO prepared_payloads VALUES (?, ?, ?, ?)";
        std::array<std::vector<std::byte>, lengths.size()> payloads;
        std::array<std::vector<std::byte>, lengths.size()> tokens;
        for (std::size_t id = 0; id < lengths.size(); ++id) {
            if (id == null_id) {
                (void)co_await db.execute(insert, id, nullptr, nullptr, nullptr);
                continue;
            }
            payloads[id] = make_bytes(lengths[id], 11);
            tokens[id] = make_bytes(lengths[id], 13);
            (void)co_await db.execute(insert, id, byte_view(payloads[id]), byte_view(tokens[id]), amounts[id % amounts.size()]);
        }
        constexpr std::array<std::string_view, 4> names{"id", "payload", "token", "amount"};
        const auto check_payload = [&](const db_row& row, std::size_t id) {
            SCOPED_TRACE(id);
            EXPECT_TRUE(std::ranges::equal(row.column_names(), names));
            EXPECT_EQ(row.at("id").as<std::size_t>(), id);
            if (id == null_id) {
                for (const auto name : {"payload", "token", "amount"}) {
                    EXPECT_TRUE(row.at(name).is_null()) << name;
                    EXPECT_FALSE(row.at(name).raw_text().has_value()) << name;
                    EXPECT_FALSE(row.at(name).raw_bytes().has_value()) << name;
                }
                return;
            }
            EXPECT_EQ(row.at("payload").type(), db_value_type::bytes);
            EXPECT_EQ(row.at("token").type(), db_value_type::bytes);
            const auto payload = row.at("payload").raw_bytes();
            const auto token = row.at("token").raw_bytes();
            EXPECT_TRUE(payload && std::ranges::equal(*payload, payloads[id]));
            EXPECT_TRUE(token && std::ranges::equal(*token, tokens[id]));
            EXPECT_EQ(row.at("amount").type(), db_value_type::string);
            EXPECT_EQ(row.at("amount").raw_text(), amounts[id % amounts.size()]);
        };
        constexpr std::string_view payload_query = "SELECT id, payload, token, amount FROM prepared_payloads WHERE id >= ? ORDER BY id";
        for (const auto first : {std::size_t{0}, std::size_t{3}, lengths.size(), std::size_t{1}}) {
            SCOPED_TRACE(first);
            const auto buffered = co_await db.query(payload_query, first);
            EXPECT_EQ(buffered.size(), lengths.size() - first);
            for (std::size_t i = 0; i < (std::min)(buffered.size(), lengths.size() - first); ++i) {
                SCOPED_TRACE("buffered");
                check_payload(buffered[i], first + i);
            }
            auto streamed = co_await db.query_stream(payload_query, first);
            EXPECT_TRUE(std::ranges::equal(streamed.column_names(), names));
            SCOPED_TRACE("streamed");
            co_await mariadb_statement_test::expect_stream_rows(streamed, first, lengths.size(), check_payload);
            EXPECT_FALSE(streamed.active());
            EXPECT_TRUE(std::ranges::equal(streamed.column_names(), names));
        }
    });
}

TEST(Ruvia, db_mariadb_live_prepared_float_and_double_round_trip) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](const db_executor db) -> task<void> {
        (void)co_await db.execute(
            "CREATE TEMPORARY TABLE prepared_reals (id INT PRIMARY KEY, f FLOAT, d DOUBLE)");
        // MariaDB 11.8 stores both zero signs as positive zero in these columns.
        const std::array<std::pair<std::optional<float>, std::optional<double>>, 5> expected{{
            {1.0F, 1.0},
            {std::nextafter(1.0F, 2.0F), std::nextafter(1.0, 2.0)},
            {std::nullopt, -1.2345678901234567},
            {-0.1F, std::nullopt},
            {0.0F, 0.0},
        }};
        const auto before = co_await db.query("SHOW SESSION STATUS LIKE 'Com_stmt_execute'");
        constexpr std::string_view insert = "INSERT INTO prepared_reals VALUES (?, ?, ?)";
        for (std::size_t id = 0; id < expected.size(); ++id) {
            const auto& [f, d] = expected[id];
            (void)co_await db.execute(insert, id, f ? db_value(*f) : db_value(nullptr), d ? db_value(*d) : db_value(nullptr));
        }

        const auto check_real = []<typename real_type>(const db_field& field, std::optional<real_type> expected_value) {
            if (!expected_value) {
                EXPECT_EQ(field.type(), db_value_type::null);
                EXPECT_TRUE(field.is_null());
                EXPECT_FALSE(field.raw_text());
                EXPECT_FALSE(field.as<real_type>());
                return;
            }
            EXPECT_EQ(field.type(), db_value_type::double_);
            const auto value = field.as<real_type>();
            ASSERT_TRUE(value);
            EXPECT_EQ(*value, *expected_value);
            EXPECT_EQ(std::signbit(*value), std::signbit(*expected_value));

            // The field's decimal representation must also round-trip at
            // the column's own precision rather than collapsing adjacent values.
            const auto text = field.as<std::string>();
            ASSERT_TRUE(text);
            real_type parsed{};
            const auto [end, error] = std::from_chars(text->data(), text->data() + text->size(), parsed);
            EXPECT_EQ(error, std::errc{});
            EXPECT_EQ(end, text->data() + text->size());
            EXPECT_EQ(parsed, *expected_value);
            EXPECT_EQ(std::signbit(parsed), std::signbit(*expected_value));
        };
        const auto check_row = [&](const db_row& row, std::size_t id) {
            SCOPED_TRACE(id);
            EXPECT_EQ(row.at("id").as<std::size_t>(), id);
            check_real(row.at("f"), expected[id].first);
            check_real(row.at("d"), expected[id].second);
        };
        constexpr std::string_view select = "SELECT id, f, d FROM prepared_reals WHERE id >= ? ORDER BY id";
        {
            SCOPED_TRACE("buffered");
            const auto rows = co_await db.query(select, 0);
            EXPECT_EQ(rows.size(), expected.size());
            for (std::size_t id = 0; id < (std::min)(rows.size(), expected.size()); ++id) {
                check_row(rows[id], id);
            }
        }
        {
            SCOPED_TRACE("streamed");
            auto stream = co_await db.query_stream(select, 0);
            co_await mariadb_statement_test::expect_stream_rows(stream, std::size_t{0}, expected.size(), check_row);
        }

        // Read the counter with different SQL so the read itself stays on
        // COM_QUERY. The inserts and both SELECT modes must execute natively.
        const auto after = co_await db.query("SHOW SESSION STATUS WHERE Variable_name = 'Com_stmt_execute'");
        EXPECT_EQ(before.size(), 1U);
        EXPECT_EQ(after.size(), 1U);
        if (before.size() == 1 && after.size() == 1) {
            const auto start = before.front()[1].as<std::size_t>();
            EXPECT_TRUE(start);
            if (start) {
                EXPECT_EQ(after.front()[1].as<std::size_t>(), *start + expected.size() + 2);
            }
        }
    });
}

TEST(Ruvia, db_mariadb_live_prepared_fixed_binary_padding_distinguishes_empty_and_null) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](const db_executor db) -> task<void> {
        (void)co_await db.execute(
            "CREATE TEMPORARY TABLE prepared_binary_widths ("
            "id INT PRIMARY KEY, fixed_bytes BINARY(255), varying_bytes VARBINARY(255))");
        constexpr std::array raw{std::byte{0xff}, std::byte{0}, std::byte{0x20}};
        std::array<std::byte, 255> padded{};
        std::ranges::copy(raw, padded.begin());
        constexpr std::array<std::byte, 255> empty_padded{};
        constexpr std::string_view insert = "INSERT INTO prepared_binary_widths VALUES (?, ?, ?)";
        (void)co_await db.execute(insert, 0, byte_view(raw), byte_view(raw));
        (void)co_await db.execute(insert, 1, byte_view{}, byte_view{});
        (void)co_await db.execute(insert, 2, nullptr, byte_view{});
        (void)co_await db.execute(insert, 3, byte_view{}, nullptr);
        (void)co_await db.execute(insert, 4, byte_view(raw), byte_view(raw));

        constexpr std::array<std::string_view, 3> names{"row_id", "padded", "unpadded"};
        const auto check_bytes = [](const db_field& field, std::optional<byte_view> expected) {
            EXPECT_EQ(field.type(), expected ? db_value_type::bytes : db_value_type::null);
            const auto actual = field.raw_bytes();
            if (expected) {
                EXPECT_TRUE(actual && std::ranges::equal(*actual, *expected));
            } else {
                EXPECT_FALSE(actual);
            }
        };
        const std::array<std::optional<byte_view>, 5> fixed{byte_view(padded), byte_view(empty_padded), std::nullopt, byte_view(empty_padded), byte_view(padded)};
        const std::array<std::optional<byte_view>, 5> varying{byte_view(raw), byte_view{}, byte_view{}, std::nullopt, byte_view(raw)};
        const auto check_row = [&](const db_row& row, std::size_t id) {
            SCOPED_TRACE(id);
            ASSERT_TRUE(std::ranges::equal(row.column_names(), names));
            EXPECT_EQ(row.at("row_id").as<std::size_t>(), id);
            check_bytes(row.at("padded"), fixed[id]);
            check_bytes(row.at("unpadded"), varying[id]);
        };
        constexpr std::string_view select =
            "SELECT id AS row_id, fixed_bytes AS padded, varying_bytes AS unpadded "
            "FROM prepared_binary_widths WHERE id >= ? ORDER BY id";
        for (const auto first : {std::size_t{0}, std::size_t{1}}) {
            SCOPED_TRACE(first);
            const auto buffered = co_await db.query(select, first);
            EXPECT_EQ(buffered.size(), fixed.size() - first);
            for (std::size_t i = 0; i < (std::min)(buffered.size(), fixed.size() - first); ++i) {
                SCOPED_TRACE("buffered");
                check_row(buffered[i], first + i);
            }

            auto stream = co_await db.query_stream(select, first);
            EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
            SCOPED_TRACE("streamed");
            co_await mariadb_statement_test::expect_stream_rows(stream, first, fixed.size(), check_row);
        }
    });
}

TEST(Ruvia, db_mariadb_live_prepared_char_and_binary_casts_keep_result_types_and_lengths) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](const db_executor db) -> task<void> {
        constexpr std::string_view sql =
            "SELECT CAST(? AS CHAR(3) CHARACTER SET utf8mb4) COLLATE utf8mb4_bin AS utf8_text, "
            "CAST(? AS BINARY(5)) AS padded, CAST(? AS BINARY) AS unpadded, "
            "CAST(? AS CHAR CHARACTER SET binary) AS binary_charset, "
            "CAST(NULL AS CHAR) AS missing_text, CAST(NULL AS BINARY(5)) AS missing_bytes";
        constexpr std::array<std::string_view, 6> names{"utf8_text", "padded", "unpadded", "binary_charset", "missing_text", "missing_bytes"};
        constexpr std::string_view text("\xC3\xA9 \0z", 5);
        constexpr std::string_view truncated("\xC3\xA9 \0", 4);
        constexpr std::array raw{std::byte{0xff}, std::byte{0}, std::byte{0x20}};
        const std::vector wide(300, std::byte{0x20});

        const auto check = [&](const db_row& row, std::string_view input_text, byte_view expected_bytes) {
            ASSERT_TRUE(std::ranges::equal(row.column_names(), names));
            EXPECT_EQ(row.at("utf8_text").type(), db_value_type::string);
            EXPECT_EQ(row.at("utf8_text").raw_text(), input_text.empty() ? std::string_view{} : truncated);

            std::array<std::byte, 5> padded{};
            std::ranges::copy(expected_bytes.first((std::min)(expected_bytes.size(), padded.size())), padded.begin());
            const auto check_bytes = [&](std::string_view name, byte_view expected) {
                SCOPED_TRACE(name);
                const auto field = row.at(name);
                EXPECT_EQ(field.type(), db_value_type::bytes);
                const auto actual = field.raw_bytes();
                EXPECT_TRUE(actual && std::ranges::equal(*actual, expected));
            };
            check_bytes("padded", byte_view(padded));
            check_bytes("unpadded", expected_bytes);
            check_bytes("binary_charset", as_bytes(input_text));
            for (const auto name : {"missing_text", "missing_bytes"}) {
                SCOPED_TRACE(name);
                EXPECT_EQ(row.at(name).type(), db_value_type::null);
                EXPECT_FALSE(row.at(name).raw_text());
                EXPECT_FALSE(row.at(name).raw_bytes());
            }
        };

        for (const auto input : {byte_view(raw), byte_view{}, byte_view(wide)}) {
            SCOPED_TRACE(input.size());
            const auto input_text = input.empty() ? std::string_view{} : text;
            // Result classification comes from the cast, not the bound type.
            const auto rows = co_await db.query(sql, as_bytes(input_text), input, input, input_text);
            EXPECT_EQ(rows.size(), 1U);
            if (rows.size() == 1) {
                check(rows.front(), input_text, input);
            }
        }

        // All three buffered executions use one native statement, despite
        // changing result lengths and going through an empty value.
        co_await mariadb_statement_test::expect_statement_counts(db, 3, 1);

        auto stream = co_await db.query_stream(sql, as_bytes(text), byte_view(wide), byte_view(wide), text);
        EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
        if (const auto row = co_await stream.read()) {
            check(*row, text, byte_view(wide));
            EXPECT_FALSE(co_await stream.read());
        } else {
            ADD_FAILURE() << "Prepared cast query returned no row";
        }
    });
}

TEST(Ruvia, db_mariadb_live_prepared_decimal_parameters_preserve_sign_scale_and_precision) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](const db_executor db) -> task<void> {
        constexpr std::string_view sql =
            "SELECT amount, amount = 12345678901234567890.12345678 AS exact_match, "
            "amount = 12345678901234567890.12345679 AS adjacent_match "
            "FROM (SELECT CAST(? AS DECIMAL(28,8)) AS amount) AS bound";

        struct decimal_case final {
            std::optional<decimal> input_;
            std::optional<std::string_view> result_;
            bool exact_match_ = false;
            bool adjacent_match_ = false;
        };
        const std::array cases{
            decimal_case{decimal("12345678901234567890.12345678"), "12345678901234567890.12345678", true},
            decimal_case{decimal(-7), "-7.00000000"},
            decimal_case{std::nullopt, std::nullopt},
            decimal_case{decimal("12345678901234567890.12345679"), "12345678901234567890.12345679", false, true},
            decimal_case{decimal("0.125"), "0.12500000"},
            decimal_case{decimal("-12345678901234567890.12345678"), "-12345678901234567890.12345678"},
            decimal_case{std::nullopt, std::nullopt},
            decimal_case{decimal(0), "0.00000000"},
        };

        for (std::size_t i = 0; i < cases.size(); ++i) {
            SCOPED_TRACE(i);
            const auto& expected = cases[i];
            const auto rows = co_await db.query(sql, expected.input_ ? db_value(*expected.input_) : db_value(nullptr));
            const auto check = [&] {
                ASSERT_EQ(rows.size(), 1U);
                const auto row = rows.front();
                EXPECT_EQ(row.at("amount").template as<std::string>(), expected.result_);
                EXPECT_EQ(row.at("amount").template as<decimal>(), expected.input_);
                if (expected.input_) {
                    EXPECT_EQ(row.at("amount").type(), db_value_type::decimal);
                    EXPECT_FALSE(row.at("amount").raw_text().has_value());
                    EXPECT_EQ(row.at("exact_match").template as<bool>(), expected.exact_match_);
                    EXPECT_EQ(row.at("adjacent_match").template as<bool>(), expected.adjacent_match_);
                } else {
                    EXPECT_TRUE(row.at("amount").is_null());
                    EXPECT_TRUE(row.at("exact_match").is_null());
                    EXPECT_TRUE(row.at("adjacent_match").is_null());
                }
            };
            check();
        }

        // Decimal text and SQL NULL have distinct binding signatures, but a
        // change of decimal length, sign or scale must reuse the same statement.
        co_await mariadb_statement_test::expect_statement_counts(db, cases.size(), 2);
    });
}

TEST(Ruvia, db_mariadb_live_prepared_text_preserves_nulls_charsets_and_binary_values) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](const db_executor db) -> task<void> {
        constexpr std::string_view accent = "\xC3\xA9";
        constexpr std::string_view latin1_accent = "\xE9";
        const std::string wide = std::string(64, 'x') + "\xE6\xBC\xA2" + std::string(64, 'y') + "\xF0\x9F\x8C\x8D" + std::string(128, 'z');
        constexpr std::array raw{std::byte{0}, std::byte{0xff}, std::byte{0x80}, std::byte{0}};
        (void)co_await db.execute(
            "CREATE TEMPORARY TABLE prepared_text (id INT PRIMARY KEY, "
            "txt TEXT CHARACTER SET utf8mb4 COLLATE utf8mb4_bin, "
            "legacy VARCHAR(8) CHARACTER SET latin1 COLLATE latin1_bin, payload VARBINARY(8))");
        constexpr std::string_view insert = "INSERT INTO prepared_text VALUES (?, ?, ?, ?)";
        (void)co_await db.execute(insert, 0, wide, accent, byte_view(raw));
        (void)co_await db.execute(insert, 1, std::string_view{}, std::string_view{}, byte_view{});
        (void)co_await db.execute(insert, 2, nullptr, nullptr, nullptr);
        (void)co_await db.execute(insert, 3, accent, accent, byte_view(raw));
        constexpr std::string_view status = "SHOW SESSION STATUS LIKE 'Com_stmt_execute'";
        const auto before = co_await db.query(status);

        // A binary collation still denotes text, unlike VARBINARY. The
        // long UTF-8 value also exceeds the stream's initial column buffer.
        constexpr std::string_view select = "SELECT id, txt, legacy, payload FROM prepared_text WHERE id >= ? ORDER BY id";
        constexpr std::array<std::string_view, 4> names{"id", "txt", "legacy", "payload"};
        const auto check = [&](const db_row& row, int id, std::string_view expected_legacy, std::string_view expected_accent) {
            SCOPED_TRACE(id);
            EXPECT_EQ(row.at("id").as<int>(), id);
            if (id == 2) {
                for (const auto name : {"txt", "legacy", "payload"}) {
                    EXPECT_TRUE(row.at(name).is_null()) << name;
                    EXPECT_FALSE(row.at(name).raw_text()) << name;
                    EXPECT_FALSE(row.at(name).raw_bytes()) << name;
                }
                return;
            }
            EXPECT_EQ(row.at("txt").type(), db_value_type::string);
            const auto text = id == 0 ? std::string_view(wide) : expected_accent;
            EXPECT_EQ(row.at("txt").raw_text(), id == 1 ? std::string_view{} : text);
            EXPECT_EQ(row.at("legacy").type(), db_value_type::string);
            EXPECT_EQ(row.at("legacy").raw_text(), id == 1 ? std::string_view{} : expected_legacy);
            EXPECT_EQ(row.at("payload").type(), db_value_type::bytes);
            const auto bytes = row.at("payload").raw_bytes();
            EXPECT_TRUE(bytes && std::ranges::equal(*bytes, id == 1 ? byte_view{} : byte_view(raw)));
        };
        const auto check_results = [&](int first, std::string_view expected_legacy, std::string_view expected_accent) -> task<void> {
            SCOPED_TRACE(first);
            const auto rows = co_await db.query(select, first);
            EXPECT_TRUE(std::ranges::equal(rows.column_names(), names));
            EXPECT_EQ(rows.size(), static_cast<std::size_t>(4 - first));
            for (std::size_t index = 0; index < rows.size(); ++index) {
                check(rows[index], first + static_cast<int>(index), expected_legacy, expected_accent);
            }
            auto stream = co_await db.query_stream(select, first);
            EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
            co_await mariadb_statement_test::expect_stream_rows(stream, first, 4, [&](const db_row& row, int id) {
                check(row, id, expected_legacy, expected_accent);
            });
            EXPECT_FALSE(stream.active());
            EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
        };
        (void)co_await db.execute("SET character_set_results = utf8mb4");
        co_await check_results(0, accent, accent);
        co_await check_results(4, accent, accent);
        co_await check_results(1, accent, accent);
        (void)co_await db.execute("SET collation_connection = utf8mb4_bin, character_set_results = NULL");
        co_await check_results(0, latin1_accent, accent);
        (void)co_await db.execute("SET character_set_results = latin1");
        co_await check_results(1, latin1_accent, latin1_accent);
        (void)co_await db.execute("SET character_set_results = utf8mb4");
        co_await check_results(0, accent, accent);

        const auto after = co_await db.query(status);
        EXPECT_EQ(before.size(), std::size_t{1});
        EXPECT_EQ(after.size(), std::size_t{1});
        if (before.size() == 1 && after.size() == 1) {
            const auto start = before.front()[1].as<unsigned int>();
            EXPECT_TRUE(start);
            if (start) {
                EXPECT_EQ(after.front()[1].as<unsigned int>(), *start + 12);  // Both modes for each of the six queries.
            }
        }
    });
}

TEST(Ruvia, db_mariadb_live_multibyte_substring_of_coalesced_text_stays_nullable) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](const db_executor db) -> task<void> {
        (void)co_await db.execute(
            "CREATE TEMPORARY TABLE native_text_scalars (id INT PRIMARY KEY, "
            "preferred VARCHAR(16) CHARACTER SET utf8mb4 COLLATE utf8mb4_bin, "
            "alternate VARCHAR(16) CHARACTER SET utf8mb4 COLLATE utf8mb4_bin)");
        (void)co_await db.execute(
            "INSERT INTO native_text_scalars VALUES "
            "(1, '\xC3\xA9\xE6\xBC\xA2\xF0\x9F\x8C\x8D!', 'ignored'), "
            "(2, '', 'ignored'), (3, NULL, 'x\xC3\xA9z'), (4, NULL, NULL)");

        constexpr std::string_view select =
            "SELECT SUBSTRING(COALESCE(preferred, alternate), 2, 2) AS `Selected Text` "
            "FROM native_text_scalars ORDER BY id";
        static constexpr std::array<std::string_view, 1> names{"Selected Text"};
        static constexpr std::array<std::array<std::optional<std::string_view>, 1>, 4> expected{{
            {"\xE6\xBC\xA2\xF0\x9F\x8C\x8D"},
            {""},
            {"\xC3\xA9z"},
            {std::nullopt},
        }};
        mariadb_statement_test::expect_text_rows(co_await db.query(select), names, expected);  // Text protocol.
        mariadb_statement_test::expect_text_rows(co_await db.query(select), names, expected);  // Prepared protocol.
        co_await mariadb_statement_test::expect_statement_counts(db, 1);
    });
}

TEST(Ruvia, db_mariadb_live_multibyte_concat_ws_and_trim_distinguish_blank_and_null) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](const db_executor db) -> task<void> {
        (void)co_await db.execute(
            "CREATE TEMPORARY TABLE native_text_join (id INT PRIMARY KEY, "
            "separator_text VARCHAR(8), first_text VARCHAR(16), second_text VARCHAR(16)) "
            "DEFAULT CHARACTER SET utf8mb4 COLLATE utf8mb4_bin");
        (void)co_await db.execute(
            "INSERT INTO native_text_join VALUES "
            "(1, ' \xC2\xB7 ', ' \xC3\xA9 ', '\xE6\xBC\xA2\xF0\x9F\x8C\x8D'), "
            "(2, '\xC2\xB7', '   ', '\xE6\xBC\xA2'), "
            "(3, '\xC2\xB7', NULL, '\xE6\xBC\xA2'), "
            "(4, '\xC2\xB7', NULL, NULL), "
            "(5, NULL, ' \xC3\xA9 ', '\xE6\xBC\xA2')");

        constexpr std::string_view select =
            "SELECT CONCAT_WS(TRIM(separator_text), TRIM(first_text), second_text) AS `Joined Text`, "
            "TRIM(first_text) AS `Trimmed Text` FROM native_text_join ORDER BY id LIMIT ?";
        constexpr auto text_select = select.substr(0, select.rfind(" LIMIT ?"));
        static constexpr std::array<std::string_view, 2> names{"Joined Text", "Trimmed Text"};
        static constexpr std::array<std::array<std::optional<std::string_view>, 2>, 5> expected{{
            {"\xC3\xA9\xC2\xB7\xE6\xBC\xA2\xF0\x9F\x8C\x8D", "\xC3\xA9"},
            {"\xC2\xB7\xE6\xBC\xA2", ""},
            {"\xE6\xBC\xA2", std::nullopt},
            {"", std::nullopt},
            {std::nullopt, "\xC3\xA9"},
        }};
        mariadb_statement_test::expect_text_rows(co_await db.query(text_select), names, expected);
        mariadb_statement_test::expect_text_rows(co_await db.query(select, expected.size()), names, expected);
        auto stream = co_await db.query_stream(select, expected.size());
        EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
        co_await mariadb_statement_test::expect_stream_rows(stream, std::size_t{0}, expected.size(), [](const db_row& row, std::size_t i) {
            SCOPED_TRACE(i);
            mariadb_statement_test::expect_text_row(row, names, expected[i]);
        });
        co_await mariadb_statement_test::expect_statement_counts(db, 2);
    });
}

TEST(Ruvia, db_mariadb_live_multibyte_padding_counts_characters_in_text_and_prepared_results) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](const db_executor db) -> task<void> {
        (void)co_await db.execute(
            "CREATE TEMPORARY TABLE native_text_padding (id INT PRIMARY KEY, "
            "source_text VARCHAR(16), target_chars INT) "
            "DEFAULT CHARACTER SET utf8mb4 COLLATE utf8mb4_bin");
        (void)co_await db.execute(
            "INSERT INTO native_text_padding VALUES "
            "(1, '\xC3\xA9', 4), "
            "(2, '\xF0\x9F\x8C\x8D\xC3\xA9z', 2), "
            "(3, '', 1), "
            "(4, NULL, 1)");

        // The first row takes one full pad and only its first character again.
        constexpr std::string_view select =
            "SELECT LPAD(source_text, target_chars, '\xE6\xBC\xA2\xF0\x9F\x8C\x8D') AS `Left Padded`, "
            "RPAD(source_text, target_chars, '\xE6\xBC\xA2\xF0\x9F\x8C\x8D') AS `Right Padded` "
            "FROM native_text_padding ORDER BY id";
        static constexpr std::array<std::string_view, 2> names{"Left Padded", "Right Padded"};
        static constexpr std::array<std::array<std::optional<std::string_view>, 2>, 4> expected{{
            {"\xE6\xBC\xA2\xF0\x9F\x8C\x8D\xE6\xBC\xA2\xC3\xA9", "\xC3\xA9\xE6\xBC\xA2\xF0\x9F\x8C\x8D\xE6\xBC\xA2"},
            {"\xF0\x9F\x8C\x8D\xC3\xA9", "\xF0\x9F\x8C\x8D\xC3\xA9"},
            {"\xE6\xBC\xA2", "\xE6\xBC\xA2"},
            {std::nullopt, std::nullopt},
        }};
        mariadb_statement_test::expect_text_rows(co_await db.query(select), names, expected);  // Text protocol.
        mariadb_statement_test::expect_text_rows(co_await db.query(select), names, expected);  // Prepared protocol.
        co_await mariadb_statement_test::expect_statement_counts(db, 1);
    });
}

TEST(Ruvia, db_mariadb_live_prepared_text_and_blob_preserve_embedded_nuls_on_reuse) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](const db_executor db) -> task<void> {
        (void)co_await db.execute(
            "CREATE TEMPORARY TABLE prepared_nul_payloads (id INT PRIMARY KEY, "
            "body TEXT CHARACTER SET utf8mb4 COLLATE utf8mb4_bin, payload BLOB)");

        // Both widths share more than the initial stream buffer, with a NUL
        // before that boundary and distinct suffixes after it.
        const auto prefix = std::string(255, 'p') + '\0' + "suffix:";
        const auto text = prefix + "\xC3\xA9";
        const auto binary = prefix + '\xff';
        const auto wide_text = prefix + std::string(36 * 1024, 't') + '\0' + "end";
        const auto wide_binary = prefix + std::string(36 * 1024, '\xff') + '\0';
        struct payload_row final {
            std::optional<std::string_view> text_;
            std::optional<std::string_view> binary_;
        };
        constexpr std::string_view empty;
        const std::array payloads{
            payload_row{text, binary},
            payload_row{wide_text, wide_binary},
            payload_row{empty, empty},
            payload_row{empty, empty},
            payload_row{std::nullopt, binary},
            payload_row{text, std::nullopt},
        };
        const auto as_bytes = [](std::string_view value) {
            return std::as_bytes(std::span(value));
        };
        constexpr std::string_view insert = "INSERT INTO prepared_nul_payloads VALUES (?, ?, ?)";
        for (std::size_t id = 0; id < payloads.size(); ++id) {
            const auto& [body, blob] = payloads[id];
            (void)co_await db.execute(insert, id, body ? db_value(*body) : db_value(nullptr), blob ? db_value(as_bytes(*blob)) : db_value(nullptr));
        }

        constexpr std::array<std::string_view, 3> names{"row_key", "body_alias", "payload_alias"};
        const auto check_row = [&](const db_row& row, std::size_t id) {
            SCOPED_TRACE(id);
            ASSERT_TRUE(std::ranges::equal(row.column_names(), names));
            EXPECT_EQ(row.at("row_key").as<std::size_t>(), id);
            const auto& expected = payloads[id];
            EXPECT_EQ(row.at("body_alias").type(), expected.text_ ? db_value_type::string : db_value_type::null);
            EXPECT_EQ(row.at("body_alias").raw_text(), expected.text_);
            const auto blob = row.at("payload_alias");
            EXPECT_EQ(blob.type(), expected.binary_ ? db_value_type::bytes : db_value_type::null);
            const auto raw = blob.raw_bytes();
            if (expected.binary_) {
                EXPECT_TRUE(raw && std::ranges::equal(*raw, as_bytes(*expected.binary_)));
            } else {
                EXPECT_FALSE(raw);
            }
        };
        constexpr std::string_view select =
            "SELECT id AS row_key, body AS body_alias, payload AS payload_alias "
            "FROM prepared_nul_payloads WHERE id >= ? AND id < ? ORDER BY id";

        const auto buffered = co_await db.query(select, std::size_t{0}, payloads.size());
        EXPECT_TRUE(std::ranges::equal(buffered.column_names(), names));
        EXPECT_EQ(buffered.size(), payloads.size());
        for (std::size_t id = 0; id < (std::min)(buffered.size(), payloads.size()); ++id) {
            check_row(buffered[id], id);
        }

        auto streamed = co_await db.query_stream(select, std::size_t{0}, payloads.size());
        EXPECT_TRUE(std::ranges::equal(streamed.column_names(), names));
        co_await mariadb_statement_test::expect_stream_rows(streamed, std::size_t{0}, payloads.size(), check_row);
        EXPECT_FALSE(streamed.active());
        EXPECT_TRUE(std::ranges::equal(streamed.column_names(), names));

        auto partial = co_await db.query_stream(select, std::size_t{1}, payloads.size());
        if (const auto row = co_await partial.read()) {
            check_row(*row, 1);
        } else {
            ADD_FAILURE() << "Missing wide row before early close";
        }
        co_await partial.close();
        EXPECT_FALSE(partial.active());
        EXPECT_TRUE(std::ranges::equal(partial.column_names(), names));

        // The same session must still have its temporary table and the
        // same prepared query must return two non-NULL zero-length values.
        const auto narrow = co_await db.query(select, std::size_t{2}, std::size_t{4});
        EXPECT_EQ(narrow.size(), 2U);
        for (std::size_t i = 0; i < (std::min)(narrow.size(), std::size_t{2}); ++i) {
            check_row(narrow[i], 2 + i);
        }
        if (buffered.size() > 1) {
            check_row(buffered[1], 1);
        }
        const auto status = co_await db.query("SHOW SESSION STATUS WHERE Variable_name IN ('Com_stmt_close', 'Com_stmt_execute', 'Com_stmt_prepare')");
        // Both streams close their handles, while both buffered SELECTs
        // reuse one. The INSERT has three different parameter type signatures.
        EXPECT_EQ(mariadb_statement_test::values(status),
            (std::vector<std::optional<std::string>>{"Com_stmt_close", "2", "Com_stmt_execute", std::to_string(payloads.size() + 4), "Com_stmt_prepare", "6"}));
    });
}

TEST(Ruvia, db_mariadb_live_blob_family_keeps_text_and_bytes_distinct) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](const db_executor db) -> task<void> {
        (void)co_await db.execute(
            "CREATE TEMPORARY TABLE native_blob_family (id INT PRIMARY KEY, "
            "tiny_text TINYTEXT, medium_text MEDIUMTEXT, long_text LONGTEXT, "
            "tiny_blob TINYBLOB, medium_blob MEDIUMBLOB, long_blob LONGBLOB) "
            "DEFAULT CHARACTER SET utf8mb4 COLLATE utf8mb4_bin");

        // The TINYTEXT value fits exactly 255 bytes, including the final
        // multibyte character. The LONG columns have large declared lengths
        // but need only small buffers for the values in these rows.
        const auto tiny_text = std::string(251, 't') + "\xF0\x9F\x8C\x8D";
        const auto medium_text = std::string(257, 'm') + "\xC3\xA9";
        const std::array<std::string_view, 3> text{tiny_text, medium_text, "\xE6\xBC\xA2"};
        const std::array bytes{
            std::string_view("a\0\xff", 3),
            std::string_view("\0b\x80\0", 4),
            std::string_view("\xff\0c", 3),
        };
        const auto as_bytes = [](std::string_view value) {
            return std::as_bytes(std::span(value));
        };
        (void)co_await db.execute("INSERT INTO native_blob_family VALUES (0, ?, ?, ?, ?, ?, ?)",
            text[0], text[1], text[2], as_bytes(bytes[0]), as_bytes(bytes[1]), as_bytes(bytes[2]));
        (void)co_await db.execute(
            "INSERT INTO native_blob_family VALUES (1, '', '', '', X'', X'', X''), "
            "(2, NULL, NULL, NULL, NULL, NULL, NULL)");

        constexpr std::array<std::string_view, 7> names{
            "id", "tiny_text", "medium_text", "long_text", "tiny_blob", "medium_blob", "long_blob"
        };
        const auto check_row = [&](const db_row& row, int id, bool prepared) {
            SCOPED_TRACE(id);
            ASSERT_TRUE(std::ranges::equal(row.column_names(), names));
            EXPECT_EQ(row.at("id").as<int>(), id);
            for (std::size_t i = 0; i < text.size(); ++i) {
                const auto text_name = names[i + 1];
                const auto blob_name = names[i + 1 + text.size()];
                const auto body = row.at(text_name);
                const auto blob = row.at(blob_name);
                if (id == 2) {
                    EXPECT_TRUE(body.is_null()) << text_name;
                    EXPECT_TRUE(blob.is_null()) << blob_name;
                    EXPECT_FALSE(body.raw_text()) << text_name;
                    EXPECT_FALSE(blob.raw_bytes()) << blob_name;
                } else {
                    EXPECT_EQ(body.type(), db_value_type::string) << text_name;
                    EXPECT_EQ(body.raw_text(), id == 0 ? text[i] : std::string_view{}) << text_name;
                    if (prepared) {
                        EXPECT_EQ(blob.type(), db_value_type::bytes) << blob_name;
                    }
                    const auto raw = blob.raw_bytes();
                    EXPECT_TRUE(raw && std::ranges::equal(*raw, as_bytes(id == 0 ? bytes[i] : std::string_view{}))) << blob_name;
                }
            }
        };

        constexpr std::string_view select =
            "SELECT id, tiny_text, medium_text, long_text, tiny_blob, medium_blob, long_blob "
            "FROM native_blob_family ORDER BY id";
        constexpr int row_count = 3;
        const auto check_buffered = [&](const db_rows& rows, bool prepared) {
            ASSERT_EQ(rows.size(), static_cast<std::size_t>(row_count));
            for (int id = 0; id < row_count; ++id) {
                check_row(rows[static_cast<std::size_t>(id)], id, prepared);
            }
        };
        {
            SCOPED_TRACE("buffered text");
            check_buffered(co_await db.query(select), false);
        }
        {
            SCOPED_TRACE("buffered prepared");
            check_buffered(co_await db.query(select), true);
        }
        {
            SCOPED_TRACE("streamed prepared");
            const auto stream_select = std::string(select) + " LIMIT ?";
            auto stream = co_await db.query_stream(stream_select, row_count);
            EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
            co_await mariadb_statement_test::expect_stream_rows(stream, 0, row_count, [&](const db_row& row, int id) {
                check_row(row, id, true);
            });
            EXPECT_FALSE(stream.active());
        }

        // The parameterized INSERT and both prepared SELECTs use the binary protocol.
        co_await mariadb_statement_test::expect_statement_counts(db, 3);
    });
}

TEST(Ruvia, db_mariadb_live_prepared_enum_set_and_json_keep_native_text_and_nulls) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](const db_executor db) -> task<void> {
        (void)co_await db.execute(
            "CREATE TEMPORARY TABLE prepared_native_text ("
            "id INT PRIMARY KEY, body TEXT, state ENUM('', 'draft', 'ready'), "
            "tags SET('alpha', 'beta'), document JSON) DEFAULT CHARACTER SET utf8mb4");
        using text = std::optional<std::string_view>;
        struct input final {
            text body_;
            text state_;
            text tags_;
            text document_;
            text hex_;
        };
        constexpr std::array inputs{
            input{"", "", "", "null", ""},
            input{"plain", "draft", "beta,alpha", R"({"label":"plain"})", "706C61696E"},
            input{"A\xC3\xA9\xE6\xBC\xA2\xF0\x9F\x8C\x8D", "ready", "beta", "{\"label\":\"A\xC3\xA9\xE6\xBC\xA2\xF0\x9F\x8C\x8D\"}", "41C3A9E6BCA2F09F8C8D"},
            input{std::nullopt, std::nullopt, std::nullopt, std::nullopt, std::nullopt},
            input{"\xE6\xBC\xA2", "draft", "", "[]", "E6BCA2"},
        };
        const auto bind = [](text value) {
            return value ? db_value(*value) : db_value(nullptr);
        };
        constexpr std::string_view insert = "INSERT INTO prepared_native_text VALUES (?, ?, ?, ?, ?)";
        for (std::size_t id = 0; id < inputs.size(); ++id) {
            const auto& in = inputs[id];
            const auto result = co_await db.execute(insert, id, bind(in.body_), bind(in.state_), bind(in.tags_), bind(in.document_));
            EXPECT_EQ(result.affected_rows(), 1U) << id;
        }

        constexpr std::string_view select =
            "SELECT id, body, state, tags, document, HEX(body) AS body_hex "
            "FROM prepared_native_text WHERE id >= ? ORDER BY id";
        static constexpr std::array<std::string_view, 6> names{"id", "body", "state", "tags", "document", "body_hex"};
        const auto check_row = [](const db_row& row, std::size_t id, const input& in) {
            SCOPED_TRACE(id);
            EXPECT_EQ(row.at("id").template as<std::size_t>(), id);
            const std::array<text, 5> expected{in.body_, in.state_, id == 1 ? text("alpha,beta") : in.tags_, in.document_, in.hex_};
            for (std::size_t i = 0; i < expected.size(); ++i) {
                const auto name = names[i + 1];
                EXPECT_EQ(row.at(name).type(), expected[i] ? db_value_type::string : db_value_type::null) << name;
                EXPECT_EQ(row.at(name).raw_text(), expected[i]) << name;
            }
        };
        const auto rows = co_await db.query(select, std::size_t{0});
        EXPECT_TRUE(std::ranges::equal(rows.column_names(), names));
        EXPECT_EQ(rows.size(), inputs.size());
        for (std::size_t id = 0; id < (std::min)(rows.size(), inputs.size()); ++id) {
            check_row(rows[id], id, inputs[id]);
        }
        const auto empty = co_await db.query(select, inputs.size());
        EXPECT_TRUE(empty.empty());
        EXPECT_TRUE(std::ranges::equal(empty.column_names(), names));
        const auto last = co_await db.query(select, inputs.size() - 1);
        EXPECT_EQ(last.size(), 1U);
        EXPECT_TRUE(std::ranges::equal(last.column_names(), names));
        if (last.size() == 1) {
            check_row(last.front(), inputs.size() - 1, inputs.back());
        }
        // Two INSERT signatures (text and NULL), plus one reused SELECT.
        co_await mariadb_statement_test::expect_statement_counts(db, inputs.size() + 3, 3);
    });
}

TEST(Ruvia, db_mariadb_live_prepared_signed_temporals_match_text_and_stream) {
    using namespace std::chrono;
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](const db_executor db) -> task<void> {
        (void)co_await db.execute("SET SESSION time_zone = '+00:00', sql_mode = 'STRICT_ALL_TABLES,NO_ZERO_DATE,NO_ZERO_IN_DATE'");
        (void)co_await db.execute(
            "CREATE TEMPORARY TABLE prepared_temporals ("
            "id INT PRIMARY KEY, elapsed TIME(6), day DATE, recorded DATETIME(6))");
        constexpr std::string_view insert = "INSERT INTO prepared_temporals VALUES (?, ?, ?, ?)";
        const civil_date before_epoch = year{1969} / 12 / 31;
        const civil_date leap_day = year{2024} / 2 / 29;
        const auto before_midnight = sys_days{before_epoch} + days{1} - microseconds{1};
        const auto after_midnight = sys_days{leap_day} + microseconds{7};
        (void)co_await db.execute(insert, 1, "-00:00:00.000001", before_epoch, before_midnight);
        (void)co_await db.execute(insert, 2, nullptr, nullptr, nullptr);
        (void)co_await db.execute(insert, 3, "838:59:59.000007", leap_day, after_midnight);
        (void)co_await db.execute(insert, 4, "-25:01:02.003400", leap_day, after_midnight);

        const auto check_temporals = [&](const db_row& row, int id, bool native) {
            SCOPED_TRACE(id);
            EXPECT_EQ(row.at("id").as<int>(), id);
            if (id == 2) {
                for (const auto name : {"elapsed", "day", "recorded"}) {
                    EXPECT_TRUE(row.at(name).is_null()) << name;
                    EXPECT_FALSE(row.at(name).raw_text()) << name;
                }
                return;
            }
            constexpr std::array<std::string_view, 4> durations{"-00:00:00.000001", "", "838:59:59.000007", "-25:01:02.003400"};
            EXPECT_EQ(row.at("elapsed").raw_text(), durations[static_cast<std::size_t>(id - 1)]);
            const auto expected = id == 1 ? before_midnight : after_midnight;
            EXPECT_EQ(row.at("day").type(), native ? db_value_type::civil_date : db_value_type::string);
            EXPECT_EQ(row.at("day").as<std::string>(), id == 1 ? "1969-12-31" : "2024-02-29");
            EXPECT_EQ(row.at("day").as<civil_date>(), id == 1 ? before_epoch : leap_day);
            EXPECT_EQ(row.at("recorded").type(), native ? db_value_type::utc_microseconds : db_value_type::string);
            if (native) {
                EXPECT_FALSE(row.at("recorded").raw_text().has_value());
            } else {
                EXPECT_EQ(row.at("recorded").raw_text(), id == 1 ? "1969-12-31 23:59:59.999999" : "2024-02-29 00:00:00.000007");
            }
            EXPECT_EQ(row.at("recorded").as<utc_microseconds>(), expected);
            EXPECT_EQ(row.at("recorded").as<utc_milliseconds>(), floor<milliseconds>(expected));
            EXPECT_EQ(row.at("recorded").as<ruvia::utc_seconds>(), floor<seconds>(expected));
        };
        const auto check_rows = [&](const db_rows& rows, bool native) {
            ASSERT_EQ(rows.size(), 4U);
            for (int id = 1; id <= 4; ++id) {
                check_temporals(rows[static_cast<std::size_t>(id - 1)], id, native);
            }
        };

        // The first parameterless query provides the text baseline. The
        // parameterized query uses MYSQL_STMT in both buffered and stream modes.
        check_rows(co_await db.query("SELECT id, elapsed, day, recorded FROM prepared_temporals ORDER BY id"), false);
        const auto before = co_await db.query("SHOW SESSION STATUS LIKE 'Com_stmt_execute'");
        constexpr std::string_view query = "SELECT id, elapsed, day, recorded FROM prepared_temporals WHERE id >= ? ORDER BY id";
        check_rows(co_await db.query(query, 1), true);
        auto stream = co_await db.query_stream(query, 1);
        co_await mariadb_statement_test::expect_stream_rows(stream, 1, 5, [&](const db_row& row, int id) {
            check_temporals(row, id, true);
        });
        EXPECT_FALSE(stream.active());

        // Use a different SQL string so the counter read itself stays on COM_QUERY.
        const auto after = co_await db.query("SHOW SESSION STATUS WHERE Variable_name = 'Com_stmt_execute'");
        EXPECT_EQ(before.size(), 1U);
        EXPECT_EQ(after.size(), 1U);
        if (before.size() == 1 && after.size() == 1) {
            const auto start = before.front()[1].as<unsigned int>();
            EXPECT_TRUE(start);
            if (start) {
                EXPECT_EQ(after.front()[1].as<unsigned int>(), *start + 2);
            }
        }
    });
}

TEST(Ruvia, db_mariadb_live_prepared_temporal_casts_keep_declared_precision_on_reuse) {
    using namespace std::chrono;
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](const db_executor db) -> task<void> {
        constexpr std::string_view query = "SELECT CAST(? AS TIME(3)) AS elapsed, CAST(? AS DATETIME(2)) AS recorded";
        const utc_microseconds whole = sys_days{year{2024} / 2 / 29} + hours{12} + minutes{34} + seconds{56};
        const auto fractional = whole + milliseconds{40};
        const auto check_case = [&](std::string_view text_sql, std::array<db_value, 2> params,
                                    std::optional<std::string_view> elapsed, std::optional<std::string_view> recorded,
                                    std::optional<utc_microseconds> instant) -> task<void> {
            const auto check = [&](const db_row& row, bool native) {
                EXPECT_EQ(row.at("elapsed").raw_text(), elapsed);
                EXPECT_EQ(row.at("elapsed").is_null(), !elapsed.has_value());
                EXPECT_EQ(row.at("recorded").is_null(), !recorded.has_value());
                if (recorded) {
                    if (native) {
                        EXPECT_EQ(row.at("recorded").type(), db_value_type::utc_microseconds);
                        EXPECT_FALSE(row.at("recorded").raw_text().has_value());
                    } else {
                        EXPECT_EQ(row.at("recorded").type(), db_value_type::string);
                        EXPECT_EQ(row.at("recorded").raw_text(), recorded);
                    }
                }
                EXPECT_EQ(row.at("recorded").as<utc_microseconds>(), instant);
            };
            const auto check_buffered = [&](const db_rows& rows, bool native) {
                ASSERT_EQ(rows.size(), 1U);
                check(rows.front(), native);
            };
            {
                SCOPED_TRACE("text");
                check_buffered(co_await db.query(text_sql), false);
            }
            const std::span<const db_value> bindings(params);
            {
                SCOPED_TRACE("prepared");
                check_buffered(co_await db.query(query, bindings), true);
            }
            {
                SCOPED_TRACE("prepared stream");
                auto stream = co_await db.query_stream(query, bindings);
                if (const auto row = co_await stream.read()) {
                    check(*row, true);
                    EXPECT_FALSE(co_await stream.read());
                } else {
                    ADD_FAILURE() << "No row for " << text_sql;
                }
            }
        };
        const auto before = co_await db.query("SHOW SESSION STATUS LIKE 'Com_stmt_execute'");
        co_await check_case("SELECT CAST('09:10:11.24' AS TIME(3)) AS elapsed, CAST('2024-02-29 12:34:56.04' AS DATETIME(2)) AS recorded",
            {db_value("09:10:11.24"), db_value(fractional)}, "09:10:11.240", "2024-02-29 12:34:56.04", fractional);
        co_await check_case("SELECT CAST(NULL AS TIME(3)) AS elapsed, CAST(NULL AS DATETIME(2)) AS recorded",
            {db_value(nullptr), db_value(nullptr)}, std::nullopt, std::nullopt, std::nullopt);
        co_await check_case("SELECT CAST('09:10:11' AS TIME(3)) AS elapsed, CAST('2024-02-29 12:34:56' AS DATETIME(2)) AS recorded",
            {db_value("09:10:11"), db_value(whole)}, "09:10:11.000", "2024-02-29 12:34:56.00", whole);
        // A different status query itself uses COM_QUERY, so only the six
        // executions of the temporal CASTs count here.
        const auto after = co_await db.query("SHOW SESSION STATUS WHERE Variable_name = 'Com_stmt_execute'");
        mariadb_statement_test::expect_execution_delta(before, after, 6);
    });
}

TEST(Ruvia, db_mariadb_live_prepared_interval_results_keep_calendar_types_and_precision) {
    using namespace std::chrono;
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](const db_executor db) -> task<void> {
        constexpr std::string_view query =
            "SELECT DATE '2024-01-31' + INTERVAL ? MONTH AS billing_date, "
            "TIMESTAMP '2024-02-29 23:59:59.999998' + INTERVAL ? MICROSECOND AS recorded";
        const auto check = [](const db_row& row, std::string_view date_text, civil_date date,
                               std::string_view timestamp_text, utc_microseconds timestamp, bool native) {
            EXPECT_EQ(row.at("billing_date").type(), native ? db_value_type::civil_date : db_value_type::string);
            if (!native) {
                EXPECT_EQ(row.at("billing_date").raw_text(), date_text);
            } else {
                EXPECT_FALSE(row.at("billing_date").raw_text().has_value());
            }
            EXPECT_EQ(row.at("billing_date").as<civil_date>(), date);
            EXPECT_EQ(row.at("recorded").type(), native ? db_value_type::utc_microseconds : db_value_type::string);
            if (!native) {
                EXPECT_EQ(row.at("recorded").raw_text(), timestamp_text);
            } else {
                EXPECT_FALSE(row.at("recorded").raw_text().has_value());
            }
            EXPECT_EQ(row.at("recorded").as<utc_microseconds>(), timestamp);
        };

        const auto before = co_await db.query("SHOW SESSION STATUS LIKE 'Com_stmt_execute'");
        const auto text = co_await db.query(
            "SELECT DATE '2024-01-31' + INTERVAL 1 MONTH AS billing_date, "
            "TIMESTAMP '2024-02-29 23:59:59.999998' + INTERVAL 5 MICROSECOND AS recorded");
        const auto prepared = co_await db.query(query, 1, 5);
        const auto march = sys_days{year{2024} / 3 / 1};
        if (text.size() != 1) {
            ADD_FAILURE() << "Expected one interval result row, got " << text.size();
        } else {
            check(text.front(), "2024-02-29", year{2024} / 2 / 29, "2024-03-01 00:00:00.000003", march + microseconds{3}, false);
        }
        if (prepared.size() != 1) {
            ADD_FAILURE() << "Expected one interval result row, got " << prepared.size();
        } else {
            check(prepared.front(), "2024-02-29", year{2024} / 2 / 29, "2024-03-01 00:00:00.000003", march + microseconds{3}, true);
        }

        // Reuse the integer bindings with a negative month and an exact
        // midnight: DATETIME(6) must still include all six fractional digits.
        auto stream = co_await db.query_stream(query, -1, 2);
        if (const auto row = co_await stream.read()) {
            check(*row, "2023-12-31", year{2023} / 12 / 31, "2024-03-01 00:00:00.000000", march, true);
            EXPECT_FALSE(co_await stream.read());
        } else {
            ADD_FAILURE() << "Missing streamed interval result";
        }

        const auto nulls = co_await db.query(query, nullptr, nullptr);
        if (nulls.size() == 1) {
            EXPECT_TRUE(nulls.front().at("billing_date").is_null());
            EXPECT_TRUE(nulls.front().at("recorded").is_null());
        } else {
            ADD_FAILURE() << "Missing nullable interval result";
        }
        // Different SQL keeps the counter read on COM_QUERY.
        const auto after = co_await db.query("SHOW SESSION STATUS WHERE Variable_name = 'Com_stmt_execute'");
        mariadb_statement_test::expect_execution_delta(before, after, 3);
    });
}
