#include <algorithm>
#include <array>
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
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "db/mariadb_statements_support.h"
#include "db_test_harness.h"
#include "ruvia/db_client.h"
#include "ruvia/db_query.h"
#include "ruvia/db_schema.h"
#include "ruvia/decimal_text.h"
#include "ruvia/stop_token.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_timer.h"
#include "worker_task_fixture.h"

namespace mariadb_statement_test {
namespace {

ruvia::task<unsigned> session_status(ruvia::db_executor db, std::string_view sql) {
    const auto rows = co_await db.query(sql);
    EXPECT_EQ(rows.size(), 1U);
    co_return rows.empty() ? 0U : rows.front().at("Value").as<unsigned>().value_or(0U);
}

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

void expect_text_row(const ruvia::db_row& row, std::span<const std::string_view> names, std::span<const std::optional<std::string_view>> expected) {
    for (std::size_t i = 0; i < names.size(); ++i) {
        const auto field = row.at(names[i]);
        EXPECT_EQ(field.type(), expected[i] ? ruvia::db_value_type::string : ruvia::db_value_type::null) << names[i];
        EXPECT_EQ(field.raw_text(), expected[i]) << names[i];
    }
}

template <std::size_t width, std::size_t count>
void expect_text_rows(const ruvia::db_rows& rows, const std::array<std::string_view, width>& names, const std::array<std::array<std::optional<std::string_view>, width>, count>& expected) {
    EXPECT_TRUE(std::ranges::equal(rows.column_names(), names) && rows.size() == count);
    for (std::size_t i = 0; i < (std::min)(rows.size(), count); ++i) {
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

TEST(Ruvia, db_mariadb_live_affected_rows_ddl_metadata_refresh_and_type_reprepare) {
    using namespace ruvia;
    using mariadb_statement_test::values;
    mariadb_statement_test::with_live_mariadb([](const db_executor db) -> task<void> {
        // 1. Prepared affected_rows, upsert (1/2/0), empty selects, shape mismatch, and AUTO_INCREMENT last_insert_id.
        (void)co_await db.execute("CREATE TEMPORARY TABLE prepared_affected_rows (id INT PRIMARY KEY, v INT NOT NULL)");
        (void)co_await db.execute("INSERT INTO prepared_affected_rows VALUES (1, 7), (2, 8)");
        constexpr std::string_view upd = "UPDATE prepared_affected_rows SET v = ? WHERE id >= ?";
        EXPECT_EQ((co_await db.execute(upd, 8, 1)).affected_rows(), 1U);
        EXPECT_EQ((co_await db.execute(upd, 8, 1)).affected_rows(), 0U);
        EXPECT_EQ((co_await db.execute(upd, 8, 3)).affected_rows(), 0U);
        constexpr std::string_view upsert = "INSERT INTO prepared_affected_rows VALUES (?, ?) ON DUPLICATE KEY UPDATE v = VALUES(v)";
        EXPECT_EQ((co_await db.execute(upsert, 3, 9)).affected_rows(), 1U);
        EXPECT_EQ((co_await db.execute(upsert, 3, 8)).affected_rows(), 2U);
        EXPECT_EQ((co_await db.execute(upsert, 3, 8)).affected_rows(), 0U);
        constexpr std::string_view sel = "SELECT id, v FROM prepared_affected_rows WHERE id = ?";
        const auto empty = co_await db.query(sel, 4);
        EXPECT_TRUE(empty.empty() && std::ranges::equal(empty.column_names(), std::array<std::string_view, 2>{"id", "v"}));
        for (const int id : {4, 3}) {
            EXPECT_THROW((void)co_await db.execute(sel, id), std::invalid_argument);
        }
        EXPECT_THROW((void)co_await db.query(upd, 8, 3), std::invalid_argument);
        EXPECT_EQ((co_await db.execute(upd, 10, 3)).affected_rows(), 1U);
        EXPECT_EQ(values(co_await db.query(sel, 3)), (std::vector<std::optional<std::string>>{"3", "10"}));
        const auto st0 = co_await db.query("SHOW SESSION STATUS WHERE Variable_name IN ('Com_stmt_execute', 'Com_stmt_prepare')");
        EXPECT_EQ(values(st0), (std::vector<std::optional<std::string>>{"Com_stmt_execute", "12", "Com_stmt_prepare", "3"}));

        (void)co_await db.execute("CREATE TEMPORARY TABLE insert_metadata (id INT AUTO_INCREMENT PRIMARY KEY, v INT NOT NULL) AUTO_INCREMENT=40");
        const auto t_ins = co_await db.execute("INSERT INTO insert_metadata (v) VALUES (20), (21)");
        const auto p_ins = co_await db.execute("INSERT INTO insert_metadata (v) VALUES (?)", 22);
        EXPECT_TRUE(t_ins.affected_rows() == 2U && t_ins.last_insert_id() == 40U && p_ins.affected_rows() == 1U && p_ins.last_insert_id() == 42U);

        // 2. Cached SELECT metadata refresh across ADD/CHANGE/DROP COLUMN & CR_NEW_STMT_METADATA (2057).
        const auto table = test::isolated_name("prepared_reparse");
        const auto retype_table = test::isolated_name("prepared_retype");
        (void)co_await db.execute("DROP TABLE IF EXISTS " + table);
        (void)co_await db.execute("DROP TABLE IF EXISTS " + retype_table);
        (void)co_await db.execute("CREATE TABLE " + table + " (id INT PRIMARY KEY, amount INT NULL)");
        (void)co_await db.execute("CREATE TABLE " + retype_table + " (id INT PRIMARY KEY, amount INT, real_value DECIMAL(8,3), data_value VARCHAR(12), instant DATETIME, padded INT)");

        std::exception_ptr failure;
        try {
            const auto dsel = "SELECT t.id AS item_id, t.* FROM " + table + " AS t WHERE t.id >= ? ORDER BY t.id";
            (void)co_await db.execute("INSERT INTO " + table + " VALUES (1, 42), (2, NULL)");
            constexpr auto large_qty = std::uint64_t{1} << 63;
            const auto check_ddl = [](const db_rows& rows, std::span<const std::string_view> names, db_value_type t, auto exp) {
                EXPECT_TRUE(std::ranges::equal(rows.column_names(), names) && rows.size() == 2U);
                if (rows.size() == 2U) {
                    EXPECT_TRUE(rows[0].at("item_id").as<int>() == 1 && rows[1].at("item_id").as<int>() == 2);
                    if (names.size() == 4U) {
                        EXPECT_TRUE(rows[0].at("note").raw_text() == "ready" && rows[1].at("note").is_null());
                    }
                    EXPECT_TRUE(rows[0].at(names.back()).type() == t && rows[0].at(names.back()).as<decltype(exp)>() == exp && rows[1].at(names.back()).is_null());
                }
            };
            const auto expect_2057 = [&]() -> task<void> {
                try {
                    (void)co_await db.query(dsel, 1);
                    ADD_FAILURE();
                } catch (const db_error& e) {
                    EXPECT_TRUE(e.code() == backend_error_code::command_failed && e.vendor_code() == 2057);
                }
            };
            const auto sid_before_rows = co_await db.query("SELECT CONNECTION_ID() AS id");
            const auto sid_before = sid_before_rows.front().at("id").as<std::uint64_t>();
            check_ddl(co_await db.query(dsel, 1), std::array<std::string_view, 3>{"item_id", "id", "amount"}, db_value_type::signed_value, 42);
            (void)co_await db.execute("ALTER TABLE " + table + " ADD COLUMN note VARCHAR(12) NULL AFTER id");
            (void)co_await db.execute("UPDATE " + table + " SET note = 'ready' WHERE id = 1");
            co_await expect_2057();
            const auto added = co_await db.query(dsel, 1);
            check_ddl(added, std::array<std::string_view, 4>{"item_id", "id", "note", "amount"}, db_value_type::signed_value, 42);
            const auto b_cnt = co_await db.query("SHOW STATUS WHERE Variable_name IN ('Com_stmt_execute', 'Com_stmt_prepare', 'Com_stmt_reprepare')");
            (void)co_await db.execute("ALTER TABLE " + table + " CHANGE COLUMN amount quantity BIGINT UNSIGNED NULL");
            (void)co_await db.execute("UPDATE " + table + " SET quantity = 9223372036854775808 WHERE id = 1");
            for (int u = 0; u < 3; ++u) {
                check_ddl(co_await db.query(dsel, 1), std::array<std::string_view, 4>{"item_id", "id", "note", "quantity"}, db_value_type::unsigned_value, large_qty);
            }
            const auto a_cnt = co_await db.query("SHOW SESSION STATUS WHERE Variable_name IN ('Com_stmt_execute', 'Com_stmt_prepare', 'Com_stmt_reprepare')");
            EXPECT_EQ(a_cnt[0].at("Value").as<int>(), b_cnt[0].at("Value").as<int>().value() + 4);
            EXPECT_EQ(a_cnt[1].at("Value").as<int>(), b_cnt[1].at("Value").as<int>().value() + 2);
            EXPECT_EQ(a_cnt[2].at("Value").as<int>(), b_cnt[2].at("Value").as<int>().value() + 1);
            check_ddl(added, std::array<std::string_view, 4>{"item_id", "id", "note", "amount"}, db_value_type::signed_value, 42);
            (void)co_await db.execute("ALTER TABLE " + table + " DROP COLUMN note");
            co_await expect_2057();
            check_ddl(co_await db.query(dsel, 1), std::array<std::string_view, 3>{"item_id", "id", "quantity"}, db_value_type::unsigned_value, large_qty);
            const auto sid_after_rows = co_await db.query("SELECT CONNECTION_ID() AS id");
            EXPECT_EQ(sid_after_rows.front().at("id").as<std::uint64_t>(), sid_before);

            // 3. Cached SELECT refreshes column types without renaming aliases (Resultset_metadata_skipped).
            const auto rsel = "SELECT amount AS item, real_value AS fraction, data_value AS payload, instant AS moment, padded AS padded_item FROM " + retype_table + " WHERE id >= ? ORDER BY id";
            (void)co_await db.execute("INSERT INTO " + retype_table + " VALUES (1, 42, 1.250, 'hello', '2024-02-29 12:03:04', 42), (2, NULL, NULL, NULL, NULL, NULL)");
            const auto check_retype = [](const db_rows& rows, bool retyped) {
                constexpr std::array<std::string_view, 5> names{"item", "fraction", "payload", "moment", "padded_item"};
                EXPECT_TRUE(std::ranges::equal(rows.column_names(), names) && rows.size() == 2U);
                if (rows.size() == 2U) {
                    const auto r = rows[0];
                    EXPECT_TRUE(r.at("item").type() == (retyped ? db_value_type::unsigned_value : db_value_type::signed_value) && r.at("item").as<std::uint64_t>() == (retyped ? (std::uint64_t{1} << 63) : 42U));
                    EXPECT_TRUE(r.at("fraction").type() == (retyped ? db_value_type::double_ : db_value_type::decimal) && r.at("fraction").as<double>() == 1.25);
                    EXPECT_EQ(r.at("payload").type(), retyped ? db_value_type::bytes : db_value_type::string);
                    EXPECT_TRUE(r.at("moment").type() == db_value_type::utc_microseconds && r.at("moment").as<std::string>() == (retyped ? "2024-02-29T12:03:04.123000Z" : "2024-02-29T12:03:04.000000Z"));
                    EXPECT_TRUE(r.at("padded_item").type() == (retyped ? db_value_type::string : db_value_type::signed_value) && r.at("padded_item").as<std::string>() == (retyped ? "00042" : "42"));
                    for (const auto n : names) {
                        EXPECT_TRUE(rows[1].at(n).is_null());
                    }
                }
            };
            check_retype(co_await db.query(rsel, 1), false);
            const auto rb = co_await db.query("SHOW STATUS WHERE Variable_name IN ('Com_stmt_prepare', 'Com_stmt_reprepare', 'Resultset_metadata_skipped')");
            (void)co_await db.execute("ALTER TABLE " + retype_table + " MODIFY amount BIGINT UNSIGNED, MODIFY real_value DOUBLE, MODIFY data_value VARBINARY(12), MODIFY instant DATETIME(6), MODIFY padded INT(5) ZEROFILL");
            (void)co_await db.execute("UPDATE " + retype_table + " SET amount = 9223372036854775808, instant = '2024-02-29 12:03:04.123000' WHERE id = 1");
            for (int u = 0; u < 3; ++u) {
                check_retype(co_await db.query(rsel, 1), true);
            }
            const auto ra = co_await db.query("SHOW SESSION STATUS WHERE Variable_name IN ('Com_stmt_prepare', 'Com_stmt_reprepare', 'Resultset_metadata_skipped')");
            EXPECT_EQ(ra[0].at("Value").as<int>(), rb[0].at("Value").as<int>().value() + 1);
            EXPECT_EQ(ra[1].at("Value").as<int>(), rb[1].at("Value").as<int>().value() + 1);
            EXPECT_GE(ra[2].at("Value").as<int>(), rb[2].at("Value").as<int>().value() + 2);
        } catch (...) {
            failure = std::current_exception();
        }
        (void)co_await db.execute("DROP TABLE IF EXISTS " + table);
        (void)co_await db.execute("DROP TABLE IF EXISTS " + retype_table);
        if (failure) {
            std::rethrow_exception(failure);
        }
    });
}

TEST(Ruvia, db_mariadb_live_prepared_ordering_transactions_savepoints_and_cancellation) {
    using namespace ruvia;
    using mariadb_statement_test::values;
    using fields = std::vector<std::optional<std::string>>;

    mariadb_statement_test::with_live_mariadb([](const db_executor db) -> task<void> {
        // 1. Nullable alias ordering, concurrent pipeline + 1062 duplicate, rollback & auto-rollback.
        (void)co_await db.execute("CREATE TEMPORARY TABLE prepared_pipeline_order (id INT PRIMARY KEY, tier INT, score INT) ENGINE=InnoDB");
        (void)co_await db.execute("INSERT INTO prepared_pipeline_order VALUES (1, NULL, 10), (2, 1, 7), (3, 1, NULL), (4, NULL, NULL), (5, 1, 7), (6, 2, 99)");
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
        struct ranked final {
            int id_;
            std::optional<int> b_;
            std::optional<int> s_;
        };
        constexpr std::array<ranked, 5> all{{{3, 1, {}}, {2, 1, 7}, {5, 1, 7}, {6, 2, 99}, {4, {}, {}}}};
        constexpr std::array<ranked, 4> tail{{{3, 1, {}}, {5, 1, 7}, {6, 2, 99}, {4, {}, {}}}};
        const auto expect_page = [](const db_rows& rows, std::span<const ranked> exp) {
            EXPECT_TRUE(std::ranges::equal(rows.column_names(), std::array<std::string_view, 3>{"item_id", "bucket", "rank_score"}) && rows.size() == exp.size());
            for (std::size_t i = 0; i < (std::min)(rows.size(), exp.size()); ++i) {
                EXPECT_TRUE(rows[i].at("item_id").as<int>() == exp[i].id_ && rows[i].at("bucket").as<int>() == exp[i].b_ && rows[i].at("rank_score").as<int>() == exp[i].s_);
            }
        };
        constexpr std::string_view ins = "INSERT INTO prepared_pipeline_order VALUES (?, ?, ?)";
        const auto dup = [](auto cmds, std::string_view sql) -> task<void> {
            try {
                (void)co_await cmds.execute(sql, 2, 9, 9);
                ADD_FAILURE();
            } catch (const db_error& e) {
                EXPECT_TRUE(e.code() == backend_error_code::command_failed && e.vendor_code() == 1062 && e.sqlstate() == "23000");
            }
        };
        const auto p1 = make_page(1), p3 = make_page(3);
        const auto b0 = co_await mariadb_statement_test::session_status(db, "SHOW SESSION STATUS LIKE 'Com_stmt_execute'");
        expect_page(co_await db.query(p1), all);
        co_await dup(db, ins);
        task_group g(db.worker());
        g.spawn([](db_executor ex, const db_query& q, std::span<const ranked> exp, const auto& check) -> task<void> {
            check(co_await ex.query(q), exp);
        }(db, p1, all, expect_page));
        g.spawn(dup(db, ins));
        g.spawn([](db_executor ex, const db_query& q, std::span<const ranked> exp, const auto& check) -> task<void> {
            check(co_await ex.query(q), exp);
        }(db, p3, tail, expect_page));
        co_await g.join();
        EXPECT_EQ(co_await mariadb_statement_test::session_status(db, "SHOW SESSION STATUS WHERE Variable_name = 'Com_stmt_execute'"), b0 + 5U);
        co_await db.in_transaction([&](db_transaction& tx) -> task<void> {
            expect_page(co_await tx.query(p1), all);
            expect_page(co_await tx.query(p3), tail);
            EXPECT_EQ((co_await tx.execute(ins, 7, 0, nullptr)).affected_rows(), 1U);
            constexpr std::array<ranked, 5> staged{{{7, 0, {}}, {3, 1, {}}, {2, 1, 7}, {5, 1, 7}, {6, 2, 99}}};
            expect_page(co_await tx.query(p1), staged);
            co_await tx.rollback();
        });
        expect_page(co_await db.query(p1), all);
        co_await db.in_transaction([&](db_transaction& failed) -> task<void> {
            EXPECT_EQ((co_await failed.execute(ins, 7, 0, nullptr)).affected_rows(), 1U);
            co_await dup(failed.with_options({}), ins);
            EXPECT_FALSE(failed.active());
        });
        const auto in_tx_rows = co_await db.query("SELECT @@in_transaction AS in_tx WHERE ? = 1", 1);
        EXPECT_EQ(in_tx_rows[0].at("in_tx").as<int>(), 0);
        expect_page(co_await db.query(p1), all);

        // 2. Ordinal/alias/double/wildcard NULL order on DECIMAL(65,38).
        db_schema schema({.driver_ = db_driver::mariadb});
        schema.create_table({.name_ = "prepared_numeric_pages", .columns_ = {{.name_ = "id", .type_ = {.data_type_ = db_data_type::big_int}}, {.name_ = "amount", .type_ = {.data_type_ = db_data_type::numeric, .precision_ = 65, .scale_ = 38}, .nullable_ = true}, {.name_ = "weight", .type_ = {.data_type_ = db_data_type::double_}, .nullable_ = true}}, .temporary_ = true});
        const auto mig = schema.compile("prepared_numeric_pages");
        (void)co_await db.execute(mig.front().sql());
        constexpr std::int64_t wide_id = 9007199254740993;
        constexpr std::string_view lower = "9007199254740992.00000000000000000000000000000000000001";
        constexpr std::string_view upper = "9007199254740992.00000000000000000000000000000000000002";
        (void)co_await db.execute("INSERT INTO prepared_numeric_pages VALUES (?, ?, ?)", wide_id, lower, 1.25);
        (void)co_await db.execute("INSERT INTO prepared_numeric_pages VALUES (?, ?, ?)", 7, nullptr, 2.5);
        (void)co_await db.execute("INSERT INTO prepared_numeric_pages VALUES (?, ?, ?)", 8, upper, nullptr);
        (void)co_await db.execute("INSERT INTO prepared_numeric_pages VALUES (?, ?, ?)", 3, std::string_view("1"), -3.125);
        const auto cid = db_expr::column("id");
        db_query num_q;
        num_q.select({cid.as("row_id"), db_expr::case_when({{cid > 0, db_expr::column("amount")}}).as("3"), db_expr::column("weight")}).from("prepared_numeric_pages").where(cid >= 3).limit(2);
        for (const auto& ord : std::array{db_expr::column("3"), db_expr::raw_sql(" (+02) "), db_expr::value(2), db_expr::value(std::uint64_t{2})}) {
            num_q.order_by(ord, order_direction::asc, db_nulls_order::last).offset(1);
            const auto asc = co_await db.query(num_q);
            EXPECT_TRUE(asc.size() == 2U && asc[0].at("row_id").as<std::int64_t>() == wide_id && asc[0].at("3").raw_text() == lower && asc[1].at("row_id").as<std::int64_t>() == 8 && asc[1].at("weight").is_null());
            num_q.order_by(ord, order_direction::desc, db_nulls_order::first).offset(0);
            const auto desc = co_await db.query(num_q);
            EXPECT_TRUE(desc.size() == 2U && desc[0].at("row_id").as<std::int64_t>() == 7 && desc[0].at("3").is_null() && desc[1].at("row_id").as<std::int64_t>() == 8);
        }
        num_q.order_by(db_expr::value(2.0), order_direction::asc, db_nulls_order::last).add_order_by(cid).offset(1);
        const auto sc = co_await db.query(num_q);
        EXPECT_TRUE(sc.size() == 2U && sc[0].at("row_id").as<std::int64_t>() == 7 && sc[1].at("row_id").as<std::int64_t>() == 8);
        db_query wc;
        wc.select({db_expr::star()}).from("prepared_numeric_pages").order_by(db_expr::value(2), order_direction::asc, db_nulls_order::last);
        EXPECT_THROW((void)wc.compile(db_driver::mariadb), std::invalid_argument);
        wc.order_by(db_expr::value(2), order_direction::asc, db_nulls_order::first).limit(1);
        const auto nat = co_await db.query(wc);
        EXPECT_TRUE(nat.size() == 1U && nat[0].at("id").as<std::int64_t>() == 7);

        // 3. Nested savepoints with CHECK 4025 failure, outer rollback/retry, and inner release before outer rollback.
        (void)co_await db.execute("CREATE TEMPORARY TABLE sp_rows (id BIGINT UNSIGNED PRIMARY KEY, payload VARCHAR(32) NOT NULL CHECK (CHAR_LENGTH(payload) > 0)) ENGINE=InnoDB");
        constexpr fixed_string sp_ins = "INSERT INTO sp_rows VALUES (?, ?)";
        constexpr auto max_u64 = (std::numeric_limits<std::uint64_t>::max)();
        const auto rel_before = co_await mariadb_statement_test::session_status(db, "SHOW SESSION STATUS LIKE 'Com_release_savepoint'");
        co_await db.in_transaction([&](db_transaction& tx) -> task<void> {
            (void)co_await tx.execute<sp_ins>(std::uint64_t{1}, std::string_view("original"));
            co_await tx.savepoint("batch");
            (void)co_await tx.execute<sp_ins>(std::uint64_t{2}, std::string_view("staged"));
            try {
                co_await tx.in_savepoint("attempt", [&]() -> task<void> {
                    (void)co_await tx.execute<sp_ins>(max_u64, std::string_view("discarded"));
                    (void)co_await tx.execute<sp_ins>(max_u64 - 1, std::string_view{});
                });
                ADD_FAILURE();
            } catch (const db_error& e) {
                EXPECT_TRUE(e.code() == backend_error_code::command_failed && e.vendor_code() == 4025 && e.sqlstate() == "23000");
            }
            EXPECT_EQ(values(co_await tx.query("SELECT id, payload FROM sp_rows ORDER BY id")), (fields{"1", "original", "2", "staged"}));
            co_await tx.rollback_to_savepoint("batch");
            EXPECT_EQ((co_await tx.execute<sp_ins>(max_u64 - 1, std::string_view("retried"))).affected_rows(), 1U);
            co_await tx.release_savepoint("batch");
            co_await tx.commit();
        });
        EXPECT_EQ((co_await db.execute<sp_ins>(max_u64, std::string_view("pooled"))).affected_rows(), 1U);
        EXPECT_EQ(values(co_await db.query("SELECT id, payload FROM sp_rows ORDER BY id")), (fields{"1", "original", std::to_string(max_u64 - 1), "retried", std::to_string(max_u64), "pooled"}));

        (void)co_await db.execute("CREATE TEMPORARY TABLE sp_order (id INT PRIMARY KEY) ENGINE=InnoDB");
        (void)co_await db.execute("INSERT INTO sp_order VALUES (?)", 1);
        for (const bool commit : {false, true}) {
            co_await db.in_transaction([&](db_transaction& tx) -> task<void> {
                co_await tx.savepoint("outer_stage");
                (void)co_await tx.execute("INSERT INTO sp_order VALUES (?)", 2);
                const auto kept = co_await tx.in_savepoint("inner_stage", [&]() -> task<db_exec_result> {
                    (void)co_await tx.execute("INSERT INTO sp_order VALUES (?)", 3);
                    co_await tx.rollback_to_savepoint("inner_stage");
                    co_return co_await tx.execute("INSERT INTO sp_order VALUES (?)", 4);
                });
                EXPECT_TRUE(kept.affected_rows() == 1U && values(co_await tx.query("SELECT id FROM sp_order ORDER BY id")) == (fields{"1", "2", "4"}));
                co_await tx.rollback_to_savepoint("outer_stage");
                EXPECT_EQ(values(co_await tx.query("SELECT id FROM sp_order ORDER BY id")), (fields{"1"}));
                (void)co_await tx.execute("INSERT INTO sp_order VALUES (?)", 5);
                co_await tx.release_savepoint("outer_stage");
                if (commit) {
                    co_await tx.commit();
                } else {
                    co_await tx.rollback();
                }
                EXPECT_FALSE(tx.active());
            });
            EXPECT_EQ(values(co_await db.query("SELECT id FROM sp_order ORDER BY id")), (commit ? fields{"1", "5"} : fields{"1"}));
        }
        EXPECT_EQ(co_await mariadb_statement_test::session_status(db, "SHOW SESSION STATUS WHERE Variable_name = 'Com_release_savepoint'"), rel_before + 6U);
    });

    // 4. Shared & exclusive prepared GET_LOCK cancellation retires server session on 2-connection pool.
    mariadb_statement_test::with_live_mariadb([](const db_executor db) -> task<void> {
        co_await db.in_transaction([&](db_transaction& observer) -> task<void> {
            constexpr std::string_view sess = "SELECT CONNECTION_ID() AS id, @@in_transaction AS in_tx, @@autocommit AS autocommit WHERE ? = 1";
            for (const bool exclusive : {false, true}) {
                std::uint64_t id = 0;
                const auto observe = [&](bool blocked) -> task<bool> {
                    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
                    do {
                        const auto rows = co_await observer.query("SELECT STATE FROM information_schema.PROCESSLIST WHERE ID = ?", id);
                        if (blocked ? (!rows.empty() && rows[0].at("STATE").raw_text() == "User lock") : rows.empty()) {
                            co_return true;
                        }
                        (void)co_await sleep_for(db.worker(), std::chrono::milliseconds(10));
                    } while (std::chrono::steady_clock::now() < deadline);
                    co_return false;
                };
                const auto wait_lock = [](std::string gate_name, auto cmds) -> task<void> {
                    try {
                        (void)co_await cmds.query("SELECT GET_LOCK(?, 25)", gate_name);
                        ADD_FAILURE();
                    } catch (const db_error& e) {
                        EXPECT_EQ(e.code(), backend_error_code::cancelled);
                    }
                };
                bool entered = false;
                std::string gate;
                const auto cancel_wait = [&](auto& cmds) -> task<void> {
                    gate = "ruvia_prepared_cancel_" + std::to_string(id);
                    const auto locked = co_await observer.query("SELECT GET_LOCK(?, 0) AS acquired", gate);
                    EXPECT_EQ(locked[0].at("acquired").template as<int>(), 1);
                    stop_source stop;
                    task_group pending(db.worker());
                    pending.spawn(wait_lock(gate, cmds.with_options({.stop_token_ = stop.token()})));
                    entered = co_await observe(true);
                    EXPECT_TRUE(entered);
                    stop.request_stop();
                    co_await pending.join();
                };
                co_await db.in_transaction([&](db_transaction& tx) -> task<void> {
                    const auto before = co_await tx.query(sess, 1);
                    id = before[0].at("id").as<std::uint64_t>().value();
                    EXPECT_EQ(before[0].at("in_tx").as<int>(), 1);
                    if (!exclusive) {
                        co_await tx.commit();
                        co_return;
                    }
                    co_await cancel_wait(tx);
                    EXPECT_FALSE(tx.active());
                });
                if (!exclusive) {
                    co_await cancel_wait(db);
                }
                const auto rel_rows = co_await observer.query("SELECT RELEASE_LOCK(?) AS released", gate);
                EXPECT_EQ(rel_rows[0].at("released").as<int>(), 1);
                if (!entered) {
                    co_await observer.rollback();
                    co_return;
                }
                EXPECT_TRUE(co_await observe(false));
                const auto after = co_await db.query(sess, 1);
                EXPECT_TRUE(after[0].at("id").as<std::uint64_t>() != id && after[0].at("in_tx").as<int>() == 0 && after[0].at("autocommit").as<int>() == 1);
            }
            co_await observer.rollback();
        });
    }, 2);
}

TEST(Ruvia, db_mariadb_live_integers_booleans_reals_decimals_and_year) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](const db_executor db) -> task<void> {
        // 1. Narrow integer bounds & narrowing throws across text, prepared, and streamed.
        (void)co_await db.execute("CREATE TEMPORARY TABLE narrow_ints (id INT PRIMARY KEY, s8 TINYINT, u8 TINYINT UNSIGNED, s16 SMALLINT, u16 SMALLINT UNSIGNED, s24 MEDIUMINT, u24 MEDIUMINT UNSIGNED, s32 INT, u32 INT UNSIGNED)");
        (void)co_await db.execute("INSERT INTO narrow_ints VALUES (1,-128,255,-32768,65535,-8388608,16777215,-2147483648,4294967295), (2,127,0,32767,0,8388607,0,2147483647,0)");
        constexpr std::array<std::array<std::int64_t, 8>, 2> nv{{{-128, 255, -32768, 65535, -8388608, 16777215, -2147483648LL, 4294967295LL}, {127, 0, 32767, 0, 8388607, 0, 2147483647, 0}}};
        const auto check_narrow = [&](const db_row& row, std::size_t idx, bool nat) {
            for (std::size_t c = 0; c < 8; ++c) {
                EXPECT_TRUE(row[c].type() == (nat ? (c % 2 == 0 ? db_value_type::signed_value : db_value_type::unsigned_value) : db_value_type::string) && row[c].as<std::int64_t>() == nv[idx][c] && row[c].as<std::string>() == std::to_string(nv[idx][c]));
            }
            EXPECT_TRUE(row.at("s8").as<std::int8_t>() == nv[idx][0] && row.at("u8").as<std::uint8_t>() == nv[idx][1] && row.at("s16").as<std::int16_t>() == nv[idx][2] && row.at("u16").as<std::uint16_t>() == nv[idx][3] && row.at("s32").as<std::int32_t>() == nv[idx][6] && row.at("u32").as<std::uint32_t>() == nv[idx][7]);
            EXPECT_THROW((void)row.at("s24").as<std::int16_t>(), conversion_error);
            if (idx == 0) {
                EXPECT_THROW((void)row.at("s8").as<std::uint8_t>(), conversion_error);
                EXPECT_THROW((void)row.at("u8").as<std::int8_t>(), conversion_error);
                EXPECT_THROW((void)row.at("u32").as<std::int32_t>(), conversion_error);
            }
        };
        constexpr std::string_view n_txt = "SELECT s8,u8,s16,u16,s24,u24,s32,u32 FROM narrow_ints WHERE id >= 1 ORDER BY id";
        for (const bool nat : {false, true}) {
            const auto r = co_await db.query(n_txt);
            for (std::size_t i = 0; i < 2; ++i) {
                check_narrow(r[i], i, nat);
            }
        }
        auto nst = co_await db.query_stream("SELECT s8,u8,s16,u16,s24,u24,s32,u32 FROM narrow_ints WHERE id >= ? ORDER BY id", 1);
        co_await mariadb_statement_test::expect_stream_rows(nst, std::size_t{0}, std::size_t{2}, [&](const db_row& r, std::size_t i) {
            check_narrow(r, i, true);
        });

        // 2. CASE INT64_MIN/UINT64_MAX aliases, BIGINT UNSIGNED keys, BIT widths, BOOLEAN/TINYINT(1), and YEAR.
        constexpr std::string_view case_nat = "SELECT CAST(CASE s WHEN 1 THEN -9223372036854775808 WHEN 3 THEN 9007199254740993 END AS SIGNED) AS `Signed Choice`, CAST(CASE s WHEN 1 THEN 18446744073709551615 WHEN 2 THEN 9223372036854775809 END AS UNSIGNED) AS `Unsigned Choice` FROM (SELECT 1 AS s UNION ALL SELECT 2 UNION ALL SELECT 3) AS t ORDER BY s LIMIT ?";
        const auto cr = co_await db.query(case_nat, 3);
        EXPECT_TRUE(cr.size() == 3U && cr[0].at("Signed Choice").as<std::int64_t>() == INT64_MIN && cr[0].at("Unsigned Choice").as<std::uint64_t>() == UINT64_MAX && cr[1].at("Signed Choice").is_null() && cr[1].at("Unsigned Choice").as<std::uint64_t>() == 9223372036854775809ULL && cr[2].at("Signed Choice").as<std::int64_t>() == 9007199254740993LL && cr[2].at("Unsigned Choice").is_null());

        (void)co_await db.execute("CREATE TEMPORARY TABLE u64_keys (id BIGINT UNSIGNED PRIMARY KEY, amount DECIMAL(30,10), flags BIT(64), marker BINARY(4))");
        constexpr auto smax = static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)());
        constexpr auto umax = (std::numeric_limits<std::uint64_t>::max)();
        (void)co_await db.execute("INSERT INTO u64_keys VALUES (?, ?, ?, 'x')", std::uint64_t{0}, "0.0000000000", std::uint64_t{0});
        (void)co_await db.execute("INSERT INTO u64_keys VALUES (?, NULL, NULL, NULL)", smax + 1);
        (void)co_await db.execute("INSERT INTO u64_keys VALUES (?, ?, ?, 'x')", umax, "18446744073709551615.0000000000", umax);
        for (const auto id : {std::uint64_t{0}, smax + 1, umax}) {
            const auto rows = co_await db.query("SELECT id AS item_id, amount, flags, marker FROM u64_keys WHERE id = ?", id);
            EXPECT_EQ(rows.size(), 1U);
            if (rows.size() != 1U) {
                continue;
            }
            const auto r = rows.front();
            EXPECT_TRUE(r.at("item_id").type() == db_value_type::unsigned_value && r.at("item_id").as<std::uint64_t>() == id);
            if (id > smax) {
                EXPECT_THROW((void)r.at("item_id").as<std::int64_t>(), conversion_error);
            }
            if (id == smax + 1) {
                EXPECT_TRUE(r.at("amount").is_null() && r.at("flags").is_null() && r.at("marker").is_null());
            } else {
                EXPECT_EQ(r.at("amount").type(), id == 0 ? db_value_type::decimal : db_value_type::string);
                EXPECT_TRUE(r.at("marker").type() == db_value_type::bytes && std::ranges::equal(*r.at("marker").raw_bytes(), as_bytes(std::string_view("x\0\0\0", 4))));
            }
        }

        (void)co_await db.execute("CREATE TEMPORARY TABLE bit_widths (id INT PRIMARY KEY, b1 BIT(1), b8 BIT(8), b9 BIT(9), b17 BIT(17))");
        (void)co_await db.execute("INSERT INTO bit_widths VALUES (1, 1, 165, 451, 66214), (2, 0, 0, 3, 165), (3, NULL, NULL, NULL, NULL)");
        for (const bool prep : {false, true}) {
            const auto br = co_await db.query("SELECT b1, b8, b9, b17 FROM bit_widths ORDER BY id");
            EXPECT_TRUE(br.size() == 3U && std::ranges::equal(*br[0].at("b17").raw_bytes(), as_bytes(std::string_view("\x01\x02\xa6", 3))) && std::ranges::equal(*br[1].at("b17").raw_bytes(), as_bytes(std::string_view("\0\0\xa5", 3))) && br[2].at("b1").is_null());
            if (prep) {
                EXPECT_EQ(br[0].at("b1").type(), db_value_type::bytes);
            }
        }

        (void)co_await db.execute("CREATE TEMPORARY TABLE truth_vals (id INT PRIMARY KEY, flag BOOLEAN, sig TINYINT(1))");
        (void)co_await db.execute("INSERT INTO truth_vals VALUES (1, TRUE, 1), (2, FALSE, 0), (3, NULL, NULL), (4, TRUE, -2)");
        for (const bool prep : {false, true}) {
            const auto tr = co_await db.query("SELECT flag, sig, sig = TRUE AS eq_t, sig IS TRUE AS is_t FROM truth_vals ORDER BY id");
            EXPECT_TRUE(tr.size() == 4U && tr[0].at("flag").as<bool>() == true && tr[1].at("sig").as<bool>() == false && !tr[2].at("flag").as<bool>() && tr[2].at("is_t").as<bool>() == false && tr[3].at("eq_t").as<bool>() == false && tr[3].at("is_t").as<bool>() == true);
            EXPECT_THROW((void)tr[3].at("sig").as<bool>(), conversion_error);
            if (prep) {
                EXPECT_EQ(tr[0].at("flag").type(), db_value_type::signed_value);
            }
        }

        (void)co_await db.execute("CREATE TEMPORARY TABLE model_years (id INT PRIMARY KEY, y YEAR)");
        (void)co_await db.execute("INSERT INTO model_years VALUES (1, 0), (2, 1901), (3, 2155), (4, NULL)");
        const auto yr = co_await db.query("SELECT y AS stored_year, COALESCE(y, NULL) AS selected_year FROM model_years WHERE id >= ? ORDER BY id", 1);
        EXPECT_TRUE(yr.size() == 4U && yr[0].at("stored_year").raw_text() == "0000" && yr[0].at("selected_year").type() == db_value_type::unsigned_value && yr[0].at("selected_year").as<std::uint16_t>() == 0U && yr[2].at("selected_year").as<std::uint16_t>() == 2155U && yr[3].at("stored_year").is_null());

        // 3. FLOAT/DOUBLE exact round-trip (nextafter) & DECIMAL(65,30)/ZEROFILL/params/SIGN/MOD/NULLIF.
        (void)co_await db.execute("CREATE TEMPORARY TABLE prep_reals (id INT PRIMARY KEY, f FLOAT, d DOUBLE)");
        const std::array<std::pair<std::optional<float>, std::optional<double>>, 4> rexp{{{1.0F, 1.0}, {std::nextafter(1.0F, 2.0F), std::nextafter(1.0, 2.0)}, {std::nullopt, -1.2345678901234567}, {-0.1F, std::nullopt}}};
        for (std::size_t id = 0; id < rexp.size(); ++id) {
            (void)co_await db.execute("INSERT INTO prep_reals VALUES (?, ?, ?)", id, rexp[id].first ? db_value(*rexp[id].first) : db_value(nullptr), rexp[id].second ? db_value(*rexp[id].second) : db_value(nullptr));
        }
        const auto check_real = []<typename T>(const db_field& f, std::optional<T> exp) {
            if (!exp) {
                EXPECT_TRUE(f.is_null() && !f.as<T>());
                return;
            }
            const auto v = f.as<T>();
            const auto t = f.as<std::string>();
            EXPECT_TRUE(v == exp && t && ruvia::parse_finite_float<T>(*t) == *exp);
        };
        const auto rr = co_await db.query("SELECT id, f, d FROM prep_reals WHERE id >= ? ORDER BY id", 0);
        for (std::size_t i = 0; i < rexp.size(); ++i) {
            check_real(rr[i].at("f"), rexp[i].first);
            check_real(rr[i].at("d"), rexp[i].second);
        }

        (void)co_await db.execute("CREATE TEMPORARY TABLE dec_vals (id INT PRIMARY KEY, bal DECIMAL(65,30), chg DECIMAL(8,3) UNSIGNED ZEROFILL, amt DECIMAL(6,3), units INT)");
        (void)co_await db.execute("INSERT INTO dec_vals VALUES (1, -12345678901234567890123456789012345.123456789012345678901234567890, 12.5, -7.250, 8), (2, NULL, 0, NULL, 6), (3, 0, NULL, 7.250, -8)");
        const auto dr = co_await db.query("SELECT bal, chg, CAST(chg AS DECIMAL(9,5)) AS adj, SIGN(amt) AS sgn, MOD(amt, 3) AS dmod, MOD(units, 3) AS imod, NULLIF(amt, 7.2500) AS nif FROM dec_vals WHERE id >= ? ORDER BY id", 1);
        EXPECT_TRUE(dr.size() == 3U && dr[0].at("bal").raw_text() == "-12345678901234567890123456789012345.123456789012345678901234567890" && dr[0].at("chg").raw_text() == "00012.500" && dr[0].at("adj").type() == db_value_type::decimal && dr[0].at("adj").as<std::string>() == "12.50000");
        EXPECT_TRUE(dr[0].at("sgn").as<std::int64_t>() == -1 && dr[0].at("dmod").as<std::string>() == "-1.250" && dr[0].at("imod").as<std::int64_t>() == 2 && dr[0].at("nif").as<std::string>() == "-7.250");
        EXPECT_TRUE(dr[1].at("sgn").is_null() && dr[1].at("dmod").is_null() && dr[1].at("imod").as<std::int64_t>() == 0 && dr[2].at("nif").is_null());

        constexpr std::string_view dec_param_sql = "SELECT amount, amount = 12345678901234567890.12345678 AS exact_match FROM (SELECT CAST(? AS DECIMAL(28,8)) AS amount) AS b";
        const auto dp0 = co_await db.query(dec_param_sql, db_value(decimal("12345678901234567890.12345678")));
        const auto dp1 = co_await db.query(dec_param_sql, db_value(decimal("12345678901234567890.12345679")));
        const auto dp2 = co_await db.query(dec_param_sql, db_value(nullptr));
        EXPECT_TRUE(dp0[0].at("amount").as<std::string>() == "12345678901234567890.12345678" && dp0[0].at("exact_match").as<bool>() == true);
        EXPECT_TRUE(dp1[0].at("amount").as<std::string>() == "12345678901234567890.12345679" && dp1[0].at("exact_match").as<bool>() == false && dp2[0].at("amount").is_null());
    });
}

TEST(Ruvia, db_mariadb_live_text_charsets_blobs_binary_padding_enum_set_and_json) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](const db_executor db) -> task<void> {
        // 1. 70KB wide text/bytes, empty, short, BIT(12), FLOAT reuse & streaming.
        const std::string wide_text = std::string(70 * 1024, 'w') + "\xF0\x9F\x8C\x8D";
        std::vector<std::byte> wide_bytes(70 * 1024, std::byte{0xff});
        wide_bytes.back() = std::byte{0};
        constexpr std::string_view sel4 = "SELECT ?, ?, ?, ?";
        const auto w0 = co_await db.query(sel4, std::string_view(wide_text), byte_view(wide_bytes), nullptr, -0.0);
        const auto w1 = co_await db.query(sel4, std::string_view{}, byte_view{}, nullptr, -1.25);
        EXPECT_TRUE(w0[0][0].raw_text() == wide_text && std::ranges::equal(*w0[0][1].raw_bytes(), wide_bytes) && w0[0][2].is_null() && w0[0][3].as<double>() == 0.0);
        EXPECT_TRUE(w1[0][0].raw_text() == "" && w1[0][1].raw_bytes()->empty() && w1[0][3].as<double>() == -1.25);
        auto wst = co_await db.query_stream(sel4, std::string_view(wide_text), byte_view(wide_bytes), nullptr, -0.0);
        const auto wsr = co_await wst.read();
        EXPECT_TRUE(wsr && (*wsr)[0].raw_text() == wide_text && std::ranges::equal(*(*wsr)[1].raw_bytes(), wide_bytes));
        EXPECT_FALSE(co_await wst.read());
        (void)co_await db.execute("CREATE TEMPORARY TABLE bin_t (bits BIT(12), frac FLOAT)");
        (void)co_await db.execute("INSERT INTO bin_t VALUES (0xabc, ?)", 0.125);
        const auto bt = co_await db.query("SELECT bits, frac FROM bin_t WHERE frac = ?", 0.125);
        EXPECT_TRUE(bt.size() == 1U && std::ranges::equal(*bt[0][0].raw_bytes(), std::array{std::byte{0x0a}, std::byte{0xbc}}) && bt[0][1].as<float>() == 0.125F);

        // Both row protocols carry the native geometry (SRID followed by WKB), not WKT.
        (void)co_await db.execute("CREATE TEMPORARY TABLE spatial_values (p POINT)");
        (void)co_await db.execute("INSERT INTO spatial_values VALUES (ST_GeomFromText('POINT(1 2)', 4326))");
        const auto check_point = [](const db_rows& rows) {
            ASSERT_EQ(rows.size(), 1U);
            const auto point = rows.front().at("p");
            ASSERT_TRUE(point.raw_bytes().has_value());
            constexpr std::string_view encoded("\xe6\x10\0\0\x01\x01\0\0\0\0\0\0\0\0\0\xf0\x3f\0\0\0\0\0\0\0\x40", 25);
            EXPECT_TRUE(std::ranges::equal(*point.raw_bytes(), as_bytes(encoded)));
        };
        check_point(co_await db.query("SELECT p FROM spatial_values"));
        check_point(co_await db.query("SELECT p FROM spatial_values WHERE ST_SRID(p) = ?", 4326));

        // 2. Variable-width BLOB/VARBINARY(1200) across stream buffer sizes (255/256/257/1025), BINARY(255), CHAR padding & casts.
        (void)co_await db.execute("CREATE TEMPORARY TABLE payloads (id INT PRIMARY KEY, payload BLOB, token VARBINARY(1200), fixed BINARY(255))");
        constexpr std::array lens{257U, 0U, 256U, 1025U, 255U};
        std::array<std::vector<std::byte>, lens.size()> pdata;
        for (std::size_t i = 0; i < lens.size(); ++i) {
            pdata[i].resize(lens[i]);
            for (std::size_t j = 0; j < lens[i]; ++j) {
                pdata[i][j] = static_cast<std::byte>((j * 11 + i) % 256);
            }
            (void)co_await db.execute("INSERT INTO payloads VALUES (?, ?, ?, ?)", i, byte_view(pdata[i]), byte_view(pdata[i]), i == 1 ? db_value(nullptr) : db_value(byte_view(pdata[i]).first((std::min)(pdata[i].size(), std::size_t{3}))));
        }
        auto pst = co_await db.query_stream("SELECT id, payload, token, fixed FROM payloads WHERE id >= ? ORDER BY id", 0);
        co_await mariadb_statement_test::expect_stream_rows(pst, std::size_t{0}, lens.size(), [&](const db_row& r, std::size_t i) {
            EXPECT_TRUE(std::ranges::equal(*r.at("payload").raw_bytes(), pdata[i]) && std::ranges::equal(*r.at("token").raw_bytes(), pdata[i]));
            if (i == 1) {
                EXPECT_TRUE(r.at("fixed").is_null());
            } else {
                EXPECT_EQ(r.at("fixed").raw_bytes()->size(), 255U);
            }
        });

        (void)co_await db.execute("CREATE TEMPORARY TABLE fixed_vals (id INT PRIMARY KEY, label CHAR(4) CHARACTER SET utf8mb4 COLLATE utf8mb4_bin, token BINARY(5))");
        (void)co_await db.execute("INSERT INTO fixed_vals VALUES (1, ' a ', X'410020'), (2, ' ', X''), (3, NULL, NULL)");
        for (const bool pad : {false, true}) {
            (void)co_await db.execute(pad ? "SET SESSION sql_mode = 'PAD_CHAR_TO_FULL_LENGTH'" : "SET SESSION sql_mode = ''");
            const auto fr = co_await db.query("SELECT label, token FROM fixed_vals WHERE id >= ? ORDER BY id", 1);
            EXPECT_TRUE(fr[0].at("label").raw_text() == (pad ? " a  " : " a") && fr[1].at("label").raw_text() == (pad ? "    " : "") && fr[2].at("label").is_null() && std::ranges::equal(*fr[0].at("token").raw_bytes(), as_bytes(std::string_view("A\0 \0\0", 5))));
        }
        (void)co_await db.execute("SET SESSION sql_mode = ''");

        constexpr std::string_view cast_sql = "SELECT CAST(? AS CHAR(3) CHARACTER SET utf8mb4) COLLATE utf8mb4_bin AS u, CAST(? AS BINARY(5)) AS p, CAST(? AS CHAR CHARACTER SET binary) AS bc, CAST(NULL AS BINARY(5)) AS m";
        constexpr std::string_view ctxt("\xC3\xA9 \0z", 5), ctrunc("\xC3\xA9 \0", 4);
        constexpr std::array craw{std::byte{0xff}, std::byte{0}, std::byte{0x20}};
        const auto cr = co_await db.query(cast_sql, as_bytes(ctxt), byte_view(craw), ctxt);
        EXPECT_TRUE(cr[0].at("u").raw_text() == ctrunc && cr[0].at("p").raw_bytes()->size() == 5U && std::ranges::equal(*cr[0].at("bc").raw_bytes(), as_bytes(ctxt)) && cr[0].at("m").is_null());

        // 3. TINY/MEDIUM/LONG TEXT & BLOB, embedded NULs across 36KB + partial stream close.
        (void)co_await db.execute("CREATE TEMPORARY TABLE blob_fam (id INT PRIMARY KEY, tt TINYTEXT, mt MEDIUMTEXT, lt LONGTEXT, tb TINYBLOB, mb MEDIUMBLOB, lb LONGBLOB) DEFAULT CHARACTER SET utf8mb4 COLLATE utf8mb4_bin");
        const auto tiny_t = std::string(251, 't') + "\xF0\x9F\x8C\x8D";
        const auto med_t = std::string(255, 'p') + '\0' + std::string(36 * 1024, 'm') + '\0' + "end";
        const auto med_b = std::string(255, 'p') + '\0' + std::string(36 * 1024, '\xff') + '\0';
        (void)co_await db.execute("INSERT INTO blob_fam VALUES (0, ?, ?, ?, ?, ?, ?)", tiny_t, med_t, "\xE6\xBC\xA2", as_bytes(std::string_view("a\0\xff", 3)), as_bytes(med_b), as_bytes(std::string_view("\xff\0c", 3)));
        (void)co_await db.execute("INSERT INTO blob_fam VALUES (1, '', '', '', X'', X'', X''), (2, NULL, NULL, NULL, NULL, NULL, NULL)");
        const auto bfr = co_await db.query("SELECT id, tt, mt, lt, tb, mb, lb FROM blob_fam WHERE id >= ? ORDER BY id", 0);
        EXPECT_TRUE(bfr[0].at("tt").raw_text() == tiny_t && bfr[0].at("mt").raw_text() == med_t && std::ranges::equal(*bfr[0].at("mb").raw_bytes(), as_bytes(med_b)) && bfr[1].at("mt").raw_text() == "" && bfr[2].at("mb").is_null());
        auto partial = co_await db.query_stream("SELECT id, mt, mb FROM blob_fam WHERE id >= ? ORDER BY id", 0);
        const auto pr0 = co_await partial.read();
        EXPECT_TRUE(pr0 && pr0->at("mt").raw_text() == med_t);
        co_await partial.close();
        EXPECT_FALSE(partial.active());

        // 4. character_set_results (utf8mb4 / NULL / latin1), multibyte SUBSTRING/CONCAT_WS/TRIM/LPAD/RPAD, UTF-8 aliases, ENUM/SET/JSON.
        constexpr std::string_view accent = "\xC3\xA9", latin1_accent = "\xE9";
        (void)co_await db.execute("CREATE TEMPORARY TABLE cs_text (id INT PRIMARY KEY, txt TEXT CHARACTER SET utf8mb4 COLLATE utf8mb4_bin, leg VARCHAR(8) CHARACTER SET latin1 COLLATE latin1_bin, pay VARBINARY(8))");
        (void)co_await db.execute("INSERT INTO cs_text VALUES (0, ?, ?, ?)", accent, accent, std::array{std::byte{0}, std::byte{0xff}});
        (void)co_await db.execute("SET collation_connection = utf8mb4_bin, character_set_results = NULL");
        const auto cs_null = co_await db.query("SELECT txt, leg, pay FROM cs_text WHERE id = ?", 0);
        EXPECT_TRUE(cs_null[0].at("txt").raw_text() == accent && cs_null[0].at("leg").raw_text() == latin1_accent && cs_null[0].at("pay").type() == db_value_type::bytes);
        (void)co_await db.execute("SET character_set_results = latin1");
        const auto cs_l1 = co_await db.query("SELECT txt, leg FROM cs_text WHERE id = ?", 0);
        EXPECT_TRUE(cs_l1[0].at("txt").raw_text() == latin1_accent && cs_l1[0].at("leg").raw_text() == latin1_accent);
        (void)co_await db.execute("SET character_set_results = utf8mb4");

        const auto mb = co_await db.query(
            "SELECT SUBSTRING('\xC3\xA9\xE6\xBC\xA2\xF0\x9F\x8C\x8D!', 2, 2) AS sub, "
            "CONCAT_WS(TRIM(' \xC2\xB7 '), TRIM(' \xC3\xA9 '), '\xE6\xBC\xA2\xF0\x9F\x8C\x8D') AS joined, "
            "LPAD('\xC3\xA9', 4, '\xE6\xBC\xA2\xF0\x9F\x8C\x8D') AS lp, RPAD('\xC3\xA9', 4, '\xE6\xBC\xA2\xF0\x9F\x8C\x8D') AS rp, "
            "CONCAT('海', CAST(? AS CHAR CHARACTER SET utf8mb4)) AS `水面`, UPPER('été') AS `Étiquette`, LOWER('ÉTÉ') AS `étiquette`",
            std::string_view("🌊"));
        EXPECT_TRUE(mb[0].at("sub").raw_text() == "\xE6\xBC\xA2\xF0\x9F\x8C\x8D" && mb[0].at("joined").raw_text() == "\xC3\xA9\xC2\xB7\xE6\xBC\xA2\xF0\x9F\x8C\x8D");
        EXPECT_TRUE(mb[0].at("lp").raw_text() == "\xE6\xBC\xA2\xF0\x9F\x8C\x8D\xE6\xBC\xA2\xC3\xA9" && mb[0].at("rp").raw_text() == "\xC3\xA9\xE6\xBC\xA2\xF0\x9F\x8C\x8D\xE6\xBC\xA2");
        EXPECT_TRUE(mb[0].at("水面").raw_text() == "海🌊" && mb[0].at("Étiquette").raw_text() == "ÉTÉ" && mb[0].at("étiquette").raw_text() == "été" && mb[0].find("ÉTIQUETTE").status_ == unique_lookup_status::absent);

        (void)co_await db.execute("CREATE TEMPORARY TABLE esj (id INT PRIMARY KEY, state ENUM('', 'draft', 'ready'), tags SET('zulu', 'alpha', 'mike'), doc JSON) DEFAULT CHARACTER SET utf8mb4");
        (void)co_await db.execute("INSERT INTO esj VALUES (1, 'draft', 'mike,zulu,alpha', ?), (2, NULL, '', 'null'), (3, '', NULL, NULL)", R"({"label":"Aé漢🌍"})");
        const auto esjr = co_await db.query("SELECT state, tags, doc FROM esj WHERE id >= ? ORDER BY id", 1);
        mariadb_statement_test::expect_text_rows(esjr, std::array<std::string_view, 3>{"state", "tags", "doc"},
            std::array<std::array<std::optional<std::string_view>, 3>, 3>{{{"draft", "zulu,alpha,mike", R"({"label":"Aé漢🌍"})"}, {std::nullopt, "", "null"}, {"", std::nullopt, std::nullopt}}});
    });
}

TEST(Ruvia, db_mariadb_live_temporals_time_zones_precision_casts_and_intervals) {
    using namespace std::chrono;
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](const db_executor db) -> task<void> {
        // 1. Session time_zone preserves TIMESTAMP instant & DATETIME wall time across text, prepared, stream.
        (void)co_await db.execute("SET SESSION time_zone = '+00:00'");
        (void)co_await db.execute("CREATE TEMPORARY TABLE sess_tz (id INT PRIMARY KEY, ts TIMESTAMP NOT NULL, dt DATETIME NOT NULL)");
        (void)co_await db.execute("INSERT INTO sess_tz VALUES (1, '2024-01-02 01:20:30', '2024-01-02 01:20:30')");
        constexpr auto stored = sys_days{year{2024} / January / 2} + hours(1) + minutes(20) + seconds(30);
        constexpr std::array zones{
            std::tuple<std::string_view, minutes, std::string_view>{"SET SESSION time_zone = '+00:00'", minutes(0), "2024-01-02 01:20:30"},
            std::tuple<std::string_view, minutes, std::string_view>{"SET SESSION time_zone = '-03:30'", minutes(-210), "2024-01-01 21:50:30"},
            std::tuple<std::string_view, minutes, std::string_view>{"SET SESSION time_zone = '+05:45'", minutes(345), "2024-01-02 07:05:30"},
        };
        for (const auto& [set_z, off, ts_txt] : zones) {
            (void)co_await db.execute(set_z);
            const auto tr = co_await db.query("SELECT ts, dt, UNIX_TIMESTAMP(ts) AS tse, UNIX_TIMESTAMP(dt) AS dte FROM sess_tz");
            const auto pr = co_await db.query("SELECT ts, dt, UNIX_TIMESTAMP(ts) AS tse, UNIX_TIMESTAMP(dt) AS dte FROM sess_tz WHERE id = ?", 1);
            EXPECT_TRUE(tr[0].at("ts").raw_text() == ts_txt && tr[0].at("dt").raw_text() == "2024-01-02 01:20:30");
            EXPECT_TRUE(pr[0].at("ts").type() == db_value_type::utc_microseconds && pr[0].at("ts").as<ruvia::utc_seconds>() == stored + off && pr[0].at("dt").as<ruvia::utc_seconds>() == stored);
            EXPECT_TRUE(pr[0].at("tse").as<std::int64_t>() == stored.time_since_epoch().count() && pr[0].at("dte").as<std::int64_t>() == (stored - off).time_since_epoch().count());
        }
        (void)co_await db.execute("SET SESSION time_zone = '+00:00', sql_mode = 'STRICT_TRANS_TABLES'");

        // 2. TIMESTAMP(0) truncation, nullable DATE/TIME(2/4) COALESCE, and signed TIME(6)/pre-epoch DATE/DATETIME(6).
        (void)co_await db.execute("CREATE TEMPORARY TABLE sec_prec (id INT PRIMARY KEY, rec TIMESTAMP(0) NOT NULL)");
        (void)co_await db.execute("INSERT INTO sec_prec VALUES (1, '2024-04-18 12:34:59.999999')");
        const auto sp_t = co_await db.query("SELECT rec FROM sec_prec WHERE id = 1");
        const auto sp_p = co_await db.query("SELECT rec FROM sec_prec WHERE id = ?", 1);
        EXPECT_TRUE(sp_t[0].at("rec").raw_text() == "2024-04-18 12:34:59" && sp_p[0].at("rec").as<std::string>() == "2024-04-18T12:34:59Z");

        (void)co_await db.execute("CREATE TEMPORARY TABLE temp_aliases (id INT PRIMARY KEY, fin DATETIME, m TIME(2), e TIME(4))");
        (void)co_await db.execute("INSERT INTO temp_aliases VALUES (1,'2024-02-29 12:34:56','33:15:00.25',NULL),(2,NULL,'00:00:00',NULL),(3,'2024-03-01 00:00:00',NULL,NULL),(4,'2024-03-02 12:34:56',NULL,'-01:02:03.0040')");
        const auto ta = co_await db.query("SELECT CAST(fin AS DATE) AS `Finish Date`, COALESCE(m, e) AS `Elapsed Time`, EXTRACT(DAY FROM fin) AS `Day` FROM temp_aliases WHERE id >= ? ORDER BY id", 1);
        EXPECT_TRUE(ta.size() == 4U && ta[0].at("Finish Date").as<civil_date>() == (year{2024} / February / 29) && ta[0].at("Elapsed Time").raw_text() == "33:15:00.2500" && ta[1].at("Finish Date").is_null() && ta[1].at("Elapsed Time").raw_text() == "00:00:00.0000" && ta[2].at("Elapsed Time").is_null() && ta[3].at("Elapsed Time").raw_text() == "-01:02:03.0040");

        (void)co_await db.execute("SET SESSION sql_mode = 'STRICT_ALL_TABLES,NO_ZERO_DATE,NO_ZERO_IN_DATE'");
        (void)co_await db.execute("CREATE TEMPORARY TABLE prep_temps (id INT PRIMARY KEY, elapsed TIME(6), day DATE, rec DATETIME(6))");
        const civil_date pre = year{1969} / 12 / 31, leap = year{2024} / 2 / 29;
        const auto pre_us = sys_days{pre} + days{1} - microseconds{1}, leap_us = sys_days{leap} + microseconds{7};
        (void)co_await db.execute("INSERT INTO prep_temps VALUES (?, ?, ?, ?)", 1, "-00:00:00.000001", pre, pre_us);
        (void)co_await db.execute("INSERT INTO prep_temps VALUES (?, ?, ?, ?)", 2, nullptr, nullptr, nullptr);
        (void)co_await db.execute("INSERT INTO prep_temps VALUES (?, ?, ?, ?)", 3, "838:59:59.000007", leap, leap_us);
        (void)co_await db.execute("INSERT INTO prep_temps VALUES (?, ?, ?, ?)", 4, "-25:01:02.003400", leap, leap_us);
        const auto pt = co_await db.query("SELECT id, elapsed, day, rec FROM prep_temps WHERE id >= ? ORDER BY id", 1);
        EXPECT_TRUE(pt.size() == 4U && pt[0].at("elapsed").raw_text() == "-00:00:00.000001" && pt[0].at("day").as<civil_date>() == pre && pt[0].at("rec").as<utc_microseconds>() == pre_us && pt[0].at("rec").as<ruvia::utc_seconds>() == floor<seconds>(pre_us));
        EXPECT_TRUE(pt[1].at("elapsed").is_null() && pt[2].at("elapsed").raw_text() == "838:59:59.000007" && pt[3].at("elapsed").raw_text() == "-25:01:02.003400" && pt[3].at("rec").as<utc_microseconds>() == leap_us);
        auto pt_st = co_await db.query_stream("SELECT id, elapsed, day, rec FROM prep_temps WHERE id >= ? ORDER BY id", 1);
        co_await mariadb_statement_test::expect_stream_rows(pt_st, 1, 5, [&](const db_row& r, int id) {
            EXPECT_EQ(r.at("id").as<int>(), id);
            if (id == 1) {
                EXPECT_EQ(r.at("rec").as<utc_microseconds>(), pre_us);
            }
        });

        // 3. CAST(? AS TIME(3)/DATETIME(2)) precision on reuse & INTERVAL month/microsecond/NULL.
        constexpr std::string_view csql = "SELECT CAST(? AS TIME(3)) AS elapsed, CAST(? AS DATETIME(2)) AS rec";
        const utc_microseconds whole = sys_days{year{2024} / 2 / 29} + hours{12} + minutes{34} + seconds{56};
        const auto frac = whole + milliseconds{40};
        const auto c0 = co_await db.query(csql, "09:10:11.24", frac);
        const auto c1 = co_await db.query(csql, nullptr, nullptr);
        const auto c2 = co_await db.query(csql, "09:10:11", whole);
        EXPECT_TRUE(c0[0].at("elapsed").raw_text() == "09:10:11.240" && c0[0].at("rec").as<utc_microseconds>() == frac);
        EXPECT_TRUE(c1[0].at("elapsed").is_null() && c1[0].at("rec").is_null() && c2[0].at("elapsed").raw_text() == "09:10:11.000" && c2[0].at("rec").as<utc_microseconds>() == whole);

        constexpr std::string_view ivsql = "SELECT DATE '2024-01-31' + INTERVAL ? MONTH AS d, TIMESTAMP '2024-02-29 23:59:59.999998' + INTERVAL ? MICROSECOND AS t";
        const auto march = sys_days{year{2024} / 3 / 1};
        const auto iv0 = co_await db.query(ivsql, 1, 5);
        EXPECT_TRUE(iv0[0].at("d").as<civil_date>() == (year{2024} / 2 / 29) && iv0[0].at("t").as<utc_microseconds>() == march + microseconds{3});
        auto ivst = co_await db.query_stream(ivsql, -1, 2);
        const auto ivsr = co_await ivst.read();
        EXPECT_TRUE(ivsr && ivsr->at("d").as<civil_date>() == (year{2023} / 12 / 31) && ivsr->at("t").as<utc_microseconds>() == march && !(co_await ivst.read()));
        const auto ivn = co_await db.query(ivsql, nullptr, nullptr);
        EXPECT_TRUE(ivn[0].at("d").is_null() && ivn[0].at("t").is_null());
    });
}
