#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <gtest/gtest.h>

#include "backend_client_fixture.h"
#include "ruvia/db_entity.h"
#include "ruvia/db_executor.h"
#ifdef RUVIA_ENABLE_POSTGRESQL
#include "ruvia/db_pg.h"
#endif
#include "ruvia/db_query.h"
#include "worker_task_fixture.h"

namespace db_query_test {
using namespace ruvia;

class query_live_test : public ::testing::TestWithParam<db_driver> {
protected:
    void SetUp() override {
        config_.driver_ = GetParam();
        const auto env = config_.driver_ == db_driver::postgresql ? "QUERY_PG_PORT" : "QUERY_MARIA_PORT";
        const auto port = test::backend_port(env);
        if (!port) {
            GTEST_SKIP() << "Set " << env << " to the local query integration database port";
        }
        config_.port_ = port_number(*port);
    }

    template <typename callback_type>
    void exercise(callback_type&& callback) {
        test::run_db_client(config_, {.queue_capacity_ = 8}, [&](db_client& connected) -> task<void> {
            auto db = connected.executor();
            (void)co_await db.execute("CREATE TEMPORARY TABLE query_live_rows (id BIGINT PRIMARY KEY, bucket BIGINT NOT NULL, score BIGINT, event_on DATE)");
            (void)co_await db.execute("INSERT INTO query_live_rows VALUES (4,2,10,'2027-01-02'), (1,1,NULL,NULL), (6,2,2,NULL), (2,1,NULL,NULL), (5,2,2,NULL), (3,1,NULL,NULL)");
            co_await callback(db);
        });
    }

private:
    db_config config_{.username_ = "ruvia", .password_ = "ruvia", .tls_ = {.mode_ = client_tls_mode::disabled}, .database_ = "ruvia"};
};

TEST_P(query_live_test, groups_aliases_and_preserves_null_aggregates) {
    exercise([](db_executor& db) -> task<void> {
        const auto bucket = db_expr::table_column("r", "bucket");
        const auto score = db_expr::table_column("r", "score");
        db_query query;
        query.select({
                         bucket.as("Group"),
                         db_expr::count().as("rows_seen"),
                         db_expr::count(score).as("non_null"),
                         db_expr::sum(score).as("total"),
                         db_expr::avg(score).as("mean"),
                         db_expr::min(score).as("smallest"),
                         db_expr::max(score).as("largest"),
                         db_expr::coalesce({db_expr::sum(score), db_expr::value(-1)}).as("total_or_default"),
                     })
            .from("query_live_rows", "r")
            .group_by({bucket})
            .order_by(db_expr::column("Group"));
        const auto rows = co_await db.query(query);
        EXPECT_EQ(rows.size(), 2u);
        if (rows.size() != 2) {
            co_return;
        }
        const auto& all_null = rows[0];
        EXPECT_EQ(all_null.at("Group").as<std::int64_t>(), 1);
        EXPECT_EQ(all_null.at("rows_seen").as<std::int64_t>(), 3);
        EXPECT_EQ(all_null.at("non_null").as<std::int64_t>(), 0);
        for (const auto name : {"total", "mean", "smallest", "largest"}) {
            EXPECT_TRUE(all_null.at(name).is_null()) << name;
        }
        EXPECT_EQ(all_null.at("total_or_default").as<double>(), -1.0);
        const auto& filled = rows[1];
        EXPECT_EQ(filled.at("Group").as<std::int64_t>(), 2);
        EXPECT_EQ(filled.at("rows_seen").as<std::int64_t>(), 3);
        EXPECT_EQ(filled.at("non_null").as<std::int64_t>(), 3);
        EXPECT_EQ(filled.at("total").as<double>(), 14.0);
        EXPECT_NEAR(filled.at("mean").as<double>().value(), 14.0 / 3.0, 0.0001);
        EXPECT_EQ(filled.at("smallest").as<std::int64_t>(), 2);
        EXPECT_EQ(filled.at("largest").as<std::int64_t>(), 10);
        EXPECT_EQ(filled.at("total_or_default").as<double>(), 14.0);
    });
}

TEST_P(query_live_test, preserves_case_and_coalesce_projection_types) {
    exercise([](db_executor& db) -> task<void> {
        const auto id = db_expr::table_column("r", "id");
        const auto event_on = db_expr::table_column("r", "event_on");
        const auto rank = db_expr::case_when({{id == 4, db_expr::value(10)}, {id == 5, db_expr::value(2)}});
        const auto wide_value = (std::numeric_limits<std::uint64_t>::max)();
        const auto wide = db_expr::case_when({{id == 4, db_expr::value(wide_value)}}, db_expr::value(std::uint64_t{2}));
        const auto fallback = db_expr::coalesce({rank, db_expr::value(30)});
        const auto keep_date = db_expr::case_when({{event_on.is_not_null(), event_on}}, db_expr::value("2000-01-01"));
        db_query query;
        query.select({
                         id.as("row_id"),
                         fallback.as("rank"),
                         wide.as("wide"),
                         db_expr(wide > std::uint64_t{10}).as("above_ten"),
                         keep_date.as("day"),
                         db_expr::coalesce({db_expr::null(), db_expr::value(1.25)}).as("weight"),
                     })
            .from("query_live_rows", "r")
            .where(db_expr::table_column("r", "bucket") == 2)
            .order_by(db_expr::column("rank"));
        const auto rows = co_await db.query(query);
        EXPECT_EQ(rows.size(), 3u);
        if (rows.size() != 3) {
            co_return;
        }
        const std::array<std::int64_t, 3> expected_ids{5, 4, 6};
        const std::array<std::int64_t, 3> expected_ranks{2, 10, 30};
        for (std::size_t i = 0; i < expected_ids.size(); ++i) {
            SCOPED_TRACE(i);
            const bool large = expected_ids[i] == 4;
            const std::string_view expected_day = large ? "2027-01-02" : "2000-01-01";
            EXPECT_EQ(rows[i].at("row_id").as<std::int64_t>(), expected_ids[i]);
            EXPECT_EQ(rows[i].at("rank").as<std::int64_t>(), expected_ranks[i]);
            EXPECT_EQ(rows[i].at("wide").as<std::uint64_t>(), large ? wide_value : std::uint64_t{2});
            EXPECT_EQ(rows[i].at("above_ten").as<bool>(), large);
            EXPECT_EQ(rows[i].at("day").as<std::string>(), expected_day);
            EXPECT_EQ(rows[i].at("weight").as<double>(), 1.25);
        }
    });
}

void expect_row_ids(const db_rows& rows, std::initializer_list<std::int64_t> expected) {
    ASSERT_EQ(rows.size(), expected.size());
    std::size_t i = 0;
    for (const auto id : expected) {
        EXPECT_EQ(rows[i++].at("row_id").as<std::int64_t>(), id);
    }
}

TEST_P(query_live_test, orders_aliases_with_explicit_null_placement_and_stable_pages) {
    exercise([](db_executor& db) -> task<void> {
        const auto id = db_expr::table_column("r", "id");
        const auto score = db_expr::table_column("r", "score");
        const auto rank = db_expr::case_when({{id != 4, score}});
        db_query query;
        query.select({id.as("row_id"), rank.as("score")})
            .from("query_live_rows", "r")
            .order_by(db_expr::column("score"), order_direction::asc, db_nulls_order::last)
            .add_order_by(id, order_direction::desc);
        expect_row_ids(co_await db.query(query), {6, 5, 4, 3, 2, 1});
        query.limit(2);
        expect_row_ids(co_await db.query(query), {6, 5});
        query.offset(2);
        expect_row_ids(co_await db.query(query), {4, 3});
        query.limit(std::nullopt).offset(4);
        expect_row_ids(co_await db.query(query), {2, 1});
        query.limit(0);
        EXPECT_TRUE((co_await db.query(query)).empty());
        query.order_by(db_expr::column("score"), order_direction::desc, db_nulls_order::first)
            .add_order_by(id)
            .limit(std::nullopt)
            .offset(std::nullopt);
        expect_row_ids(co_await db.query(query), {1, 2, 3, 4, 5, 6});
    });
}

#ifdef RUVIA_ENABLE_POSTGRESQL
class pg_query_live_test : public query_live_test {};

TEST_P(pg_query_live_test, types_bound_inputs_for_any_value_and_json_aggregate_variants) {
    bool supported = false;
    exercise([&](db_executor& db) -> task<void> {
        const auto version = co_await db.query("SELECT current_setting('server_version_num')::integer AS version");
        supported = version.front().at("version").as<int>().value() >= 160000;
        if (!supported) {
            co_return;
        }
        constexpr auto wide = (std::numeric_limits<std::uint64_t>::max)();
        const auto arbitrary = db_expr::aggregate("pg_catalog.any_value", {db_expr::value(wide)});
        constexpr std::array<std::string_view, 6> object_variants{
            "json_object_agg_strict", "json_object_agg_unique", "json_object_agg_unique_strict",
            "jsonb_object_agg_strict", "jsonb_object_agg_unique", "jsonb_object_agg_unique_strict"
        };
        db_query query;
        query.select({
            arbitrary.as("arbitrary"),
            db_expr::call("pg_typeof", {arbitrary}).as("arbitrary_type"),
            db_expr::aggregate("json_agg_strict", {db_expr::value(-7)}).as("signed_array"),
            db_expr::aggregate("jsonb_agg_strict", {db_expr::value(false)}).as("boolean_array"),
        });
        for (const auto function : object_variants) {
            const auto object = db_expr::aggregate(function, {db_expr::value("metric"), db_expr::value(7)});
            query.add_select(pg_expr::json_get(object, "metric").as(function));
        }
        const auto rows = co_await db.query(query);
        EXPECT_EQ(rows.size(), 1U);
        if (!rows.empty()) {
            const auto& row = rows.front();
            EXPECT_EQ(row.at("arbitrary").as<std::uint64_t>(), wide);
            EXPECT_EQ(row.at("arbitrary_type").raw_text(), "numeric");
            EXPECT_EQ(row.at("signed_array").raw_text(), "[-7]");
            EXPECT_EQ(row.at("boolean_array").raw_text(), "[false]");
            for (const auto function : object_variants) {
                EXPECT_EQ(row.at(function).raw_text(), "7") << function;
            }
        }
    });
    if (!supported) {
        GTEST_SKIP() << "These aggregate variants require PostgreSQL 16";
    }
}

TEST_P(pg_query_live_test, resolves_bound_sort_values_for_polymorphic_ordered_aggregates) {
    exercise([](db_executor& db) -> task<void> {
        const auto score = db_expr::table_column("r", "score");
        constexpr auto wide = (std::numeric_limits<std::uint64_t>::max)();
        const auto mode = pg_expr::within_group(db_expr::call("pg_catalog.mode", {}), {db_order_term{db_expr::value(wide)}});
        const auto percentile = pg_expr::within_group(db_expr::aggregate("percentile_disc", {db_expr::value(0.5)}), {db_order_term{db_expr::value(-7)}});
        const auto score_mode = pg_expr::within_group(db_expr::aggregate("mode", {}), {db_order_term{score}});
        db_query query;
        query.select({
                         mode.as("bound_mode"),
                         percentile.as("bound_percentile"),
                         score_mode.as("score_mode"),
                         db_expr::call("pg_typeof", {mode}).as("bound_mode_type"),
                         db_expr::call("pg_typeof", {percentile}).as("bound_percentile_type"),
                     })
            .from("query_live_rows", "r")
            .where(db_expr::table_column("r", "bucket") == 2);
        const auto rows = co_await db.query(query);
        EXPECT_EQ(rows.size(), 1U);
        if (!rows.empty()) {
            const auto& row = rows.front();
            EXPECT_EQ(row.at("bound_mode").as<std::uint64_t>(), wide);
            EXPECT_EQ(row.at("bound_percentile").as<std::int64_t>(), -7);
            EXPECT_EQ(row.at("score_mode").as<std::int64_t>(), 2);
            EXPECT_EQ(row.at("bound_mode_type").raw_text(), "numeric");
            EXPECT_EQ(row.at("bound_percentile_type").raw_text(), "bigint");
        }
    });
}

TEST_P(pg_query_live_test, preserves_type_context_when_casting_arrays_to_named_types) {
    exercise([](db_executor& db) -> task<void> {
        (void)co_await db.execute("CREATE DOMAIN pg_temp.query_date_list AS date[] CHECK (cardinality(VALUE) = 3)");
        const auto dates = pg_expr::array({db_expr::value(20240102), db_expr::value(20240229), db_expr::null()});
        db_query query;
        query.select({
            dates.cast({.custom_name_ = "pg_temp.query_date_list"}).as("domain_dates"),
            dates.cast({.custom_name_ = "pg_catalog._date"}).as("named_dates"),
        });
        const auto rows = co_await db.query(query);
        EXPECT_EQ(rows.size(), 1U);
        if (!rows.empty()) {
            EXPECT_EQ(rows.front().at("domain_dates").raw_text(), "{2024-01-02,2024-02-29,NULL}");
            EXPECT_EQ(rows.front().at("named_dates").raw_text(), "{2024-01-02,2024-02-29,NULL}");
        }
    });
}

TEST_P(pg_query_live_test, infers_bound_boolean_arrays_and_preserves_unknown_comparisons) {
    exercise([](db_executor& db) -> task<void> {
        const auto flags = pg_expr::array({db_expr::value(false), db_expr::null()});
        const auto false_value = db_expr::value(false).cast({.data_type_ = db_data_type::boolean});
        const auto true_value = db_expr::value(true).cast({.data_type_ = db_data_type::boolean});
        db_query query;
        query.select({
            db_expr::call("pg_typeof", {flags}).as("array_type"),
            db_expr(false_value == pg_expr::any(flags)).as("any_match"),
            db_expr(true_value == pg_expr::any(flags)).as("any_unknown"),
            db_expr(true_value == pg_expr::all(flags)).as("all_false"),
            db_expr(false_value == pg_expr::all(flags)).as("all_unknown"),
        });
        const auto rows = co_await db.query(query);
        EXPECT_EQ(rows.size(), 1U);
        if (!rows.empty()) {
            const auto& row = rows.front();
            EXPECT_EQ(row.at("array_type").raw_text(), "boolean[]");
            EXPECT_EQ(row.at("any_match").as<bool>(), true);
            EXPECT_TRUE(row.at("any_unknown").is_null());
            EXPECT_EQ(row.at("all_false").as<bool>(), false);
            EXPECT_TRUE(row.at("all_unknown").is_null());
        }
    });
}

TEST_P(pg_query_live_test, infers_bound_numeric_arrays_without_overriding_explicit_types) {
    exercise([](db_executor& db) -> task<void> {
        const auto id = db_expr::table_column("r", "id");
        const auto event_on = db_expr::table_column("r", "event_on");
        const auto ids = pg_expr::array({db_expr::value(4), db_expr::value(6)});
        const auto upper_bounds = pg_expr::array({db_expr::value(5), db_expr::value(7)});
        const auto wide = pg_expr::array({db_expr::value((std::numeric_limits<std::uint64_t>::max)()), db_expr::null()});
        const auto inferred_dates = pg_expr::array({event_on, db_expr::value(20000101)});
        const auto nested_dates = pg_expr::array({pg_expr::array({db_expr::value(20240102)}), pg_expr::array({db_expr::value(20240103)})});
        const auto explicit_dates = nested_dates.cast({.data_type_ = db_data_type::date, .array_ = true});
        db_query query;
        query.select({
                         id.as("row_id"),
                         db_expr(id < pg_expr::all(upper_bounds)).as("below_all"),
                         db_expr::call("pg_typeof", {wide}).as("wide_type"),
                         wide.as("wide_values"),
                         inferred_dates.as("inferred_dates"),
                         explicit_dates.as("explicit_dates"),
                     })
            .from("query_live_rows", "r")
            .where(id == pg_expr::any(ids))
            .order_by(id);
        const auto rows = co_await db.query(query);
        expect_row_ids(rows, {4, 6});
        if (rows.size() == 2) {
            EXPECT_EQ(rows[0].at("below_all").as<bool>(), true);
            EXPECT_EQ(rows[1].at("below_all").as<bool>(), false);
            EXPECT_EQ(rows.front().at("wide_type").raw_text(), "numeric[]");
            EXPECT_EQ(rows.front().at("wide_values").raw_text(), "{18446744073709551615,NULL}");
            EXPECT_EQ(rows.front().at("inferred_dates").raw_text(), "{2027-01-02,2000-01-01}");
            EXPECT_EQ(rows.front().at("explicit_dates").raw_text(), "{{2024-01-02},{2024-01-03}}");
        }
    });
}

TEST_P(pg_query_live_test, aggregates_bound_integers_with_postgresql_bitwise_functions) {
    exercise([](db_executor& db) -> task<void> {
        constexpr auto low = (std::numeric_limits<std::int64_t>::min)();
        constexpr auto high = (std::numeric_limits<std::int64_t>::max)();
        const auto all = db_expr::aggregate("bit_and", {db_expr::value(low)});
        const auto any = db_expr::aggregate("pg_catalog.bit_or", {db_expr::value(static_cast<std::uint64_t>(high))});
        const auto parity = db_expr::aggregate("bit_xor", {db_expr::value(-7)});
        const auto bits = db_expr::aggregate("bit_or", {db_expr::raw_sql({"B'101'"}, {})});
        db_query query;
        query.select({all.as("all_bits"), any.as("any_bits"), parity.as("parity"), bits.as("bit_string")});
        const auto rows = co_await db.query(query);
        EXPECT_EQ(rows.size(), 1U);
        if (!rows.empty()) {
            const auto& row = rows.front();
            EXPECT_EQ(row.at("all_bits").as<std::int64_t>(), low);
            EXPECT_EQ(row.at("any_bits").as<std::int64_t>(), high);
            EXPECT_EQ(row.at("parity").as<std::int64_t>(), -7);
            EXPECT_EQ(row.at("bit_string").raw_text(), "101");
        }
    });
}

TEST_P(pg_query_live_test, resolves_exact_integer_pairs_for_overloaded_scalar_functions) {
    exercise([](db_executor& db) -> task<void> {
        constexpr auto wide = (std::numeric_limits<std::uint64_t>::max)();
        constexpr auto negative = std::int64_t{-9007199254740993};
        const auto small = db_expr::value(31).cast(db_data_type::small_int);
        const auto typed_mod = db_expr::call("mod", {small, db_expr::value(7)});
        const auto version = co_await db.query("SELECT current_setting('server_version_num')::integer AS version");
        const bool has_gcd_lcm = version.front().at("version").as<int>().value() >= 130000;

        db_query query;
        query.select({
            db_expr::call("pg_catalog.mod", {db_expr::value(wide), db_expr::value(11)}).as("wide_remainder"),
            db_expr::call("mod", {db_expr::value(negative), db_expr::value(10)}).as("signed_remainder"),
            db_expr::call("mod", {db_expr::null(), db_expr::value(7)}).as("null_remainder"),
            typed_mod.as("typed_remainder"),
            db_expr::call("pg_typeof", {typed_mod}).as("typed_type"),
        });
        if (has_gcd_lcm) {
            query.add_select(db_expr::call("gcd", {db_expr::value(30), db_expr::value(wide)}).as("common_divisor"));
            query.add_select(db_expr::call("lcm", {db_expr::value(wide), db_expr::value(2)}).as("common_multiple"));
        }

        const auto rows = co_await db.query(query);
        EXPECT_EQ(rows.size(), 1U);
        if (!rows.empty()) {
            const auto& row = rows.front();
            EXPECT_EQ(row.at("wide_remainder").as<std::uint64_t>(), 4U);
            EXPECT_EQ(row.at("signed_remainder").as<std::int64_t>(), -3);
            EXPECT_TRUE(row.at("null_remainder").is_null());
            EXPECT_EQ(row.at("typed_remainder").as<int>(), 3);
            EXPECT_EQ(row.at("typed_type").raw_text(), "smallint");
            if (has_gcd_lcm) {
                EXPECT_EQ(row.at("common_divisor").as<std::uint64_t>(), 15U);
                EXPECT_EQ(row.at("common_multiple").as<std::string>(), "36893488147419103230");
            }
        }
    });
}

TEST_P(pg_query_live_test, keeps_bound_integers_exact_in_numeric_scalar_functions) {
    exercise([](db_executor& db) -> task<void> {
        constexpr auto signed_value = std::int64_t{-9007199254740993};
        constexpr auto wide = (std::numeric_limits<std::uint64_t>::max)();
        constexpr std::array<std::string_view, 5> rounding{"ceil", "ceiling", "floor", "round", "trunc"};
        const auto floating = db_expr::call("round", {db_expr::value(2.5)});
        db_query query;
        query.select({
            db_expr::call("abs", {db_expr::value(signed_value)}).as("absolute_signed"),
            db_expr::call("pg_catalog.abs", {db_expr::value(wide)}).as("absolute_unsigned"),
            db_expr::call("pg_typeof", {floating}).as("float_type"),
            db_expr::call("round", {db_expr::value(1.265), db_expr::value(2)}).as("scaled_float"),
            db_expr::call("trunc", {db_expr::value(wide), db_expr::value(2)}).as("scaled_integer"),
        });
        for (const auto function : rounding) {
            query.add_select(db_expr::call(function, {db_expr::value(signed_value)}).as(function));
        }
        for (const auto mode : {db_parameter_mode::bound, db_parameter_mode::literal}) {
            const auto statement = query.compile(db_driver::postgresql, mode);
            const auto rows = co_await db.query(statement.sql(), statement.params());
            EXPECT_EQ(rows.size(), 1U);
            if (!rows.empty()) {
                const auto& row = rows.front();
                EXPECT_EQ(row.at("absolute_signed").as<std::int64_t>(), -signed_value);
                EXPECT_EQ(row.at("absolute_unsigned").as<std::uint64_t>(), wide);
                EXPECT_EQ(row.at("float_type").raw_text(), "double precision");
                EXPECT_EQ(row.at("scaled_float").as<std::string>(), "1.27");
                EXPECT_EQ(row.at("scaled_integer").as<std::string>(), "18446744073709551615.00");
                for (const auto function : rounding) {
                    EXPECT_EQ(row.at(function).as<std::int64_t>(), signed_value) << function;
                }
            }
        }
    });
}

TEST_P(pg_query_live_test, preserves_integer_precision_in_power_and_pow) {
    exercise([](db_executor& db) -> task<void> {
        constexpr auto wide = (std::numeric_limits<std::uint64_t>::max)();
        const db_type_definition integer_decimal{.data_type_ = db_data_type::numeric, .precision_ = 38, .scale_ = 0};
        const auto power = db_expr::call("pg_catalog.power", {db_expr::value(wide), db_expr::value(1)});
        const auto pow = db_expr::call("pow", {db_expr::value(3), db_expr::value(40)});
        const auto mixed = db_expr::call("power", {db_expr::value(2.0), db_expr::value(5)});
        const auto typed = db_expr::call("pow", {db_expr::value(2).cast(db_data_type::double_), db_expr::value(5)});
        db_query query;
        query.select({
            power.cast(integer_decimal).as("exact_base"),
            pow.cast(integer_decimal).as("exact_power"),
            mixed.as("mixed_value"),
            db_expr::call("pg_typeof", {mixed}).as("mixed_type"),
            db_expr::call("pg_typeof", {typed}).as("explicit_type"),
        });
        for (const auto mode : {db_parameter_mode::bound, db_parameter_mode::literal}) {
            const auto statement = query.compile(db_driver::postgresql, mode);
            const auto rows = co_await db.query(statement.sql(), statement.params());
            EXPECT_EQ(rows.size(), 1U);
            if (!rows.empty()) {
                const auto& row = rows.front();
                EXPECT_EQ(row.at("exact_base").as<std::string>(), "18446744073709551615");
                EXPECT_EQ(row.at("exact_power").as<std::string>(), "12157665459056928801");
                EXPECT_EQ(row.at("mixed_value").as<double>(), 32.0);
                EXPECT_EQ(row.at("mixed_type").raw_text(), "double precision");
                EXPECT_EQ(row.at("explicit_type").raw_text(), "double precision");
            }
        }
    });
}

TEST_P(pg_query_live_test, two_argument_log_accepts_direct_floating_values) {
    exercise([](db_executor& db) -> task<void> {
        const auto unary = db_expr::call("log", {db_expr::value(100.0)});
        const auto binary = db_expr::call("pg_catalog.log", {db_expr::value(2.5), db_expr::value(6.25)});
        const auto typed_base = db_expr::value(4).cast(db_data_type::numeric);
        db_query query;
        query.select({
            unary.as("common_log"),
            db_expr::call("pg_typeof", {unary}).as("common_type"),
            binary.as("fractional_base_log"),
            db_expr::call("pg_typeof", {binary}).as("binary_type"),
            db_expr::call("log", {typed_base, db_expr::value(2.0)}).as("typed_base_log"),
        });
        for (const auto mode : {db_parameter_mode::bound, db_parameter_mode::literal}) {
            const auto statement = query.compile(db_driver::postgresql, mode);
            const auto rows = co_await db.query(statement.sql(), statement.params());
            EXPECT_EQ(rows.size(), 1U);
            if (!rows.empty()) {
                const auto& row = rows.front();
                EXPECT_EQ(row.at("common_log").as<double>(), 2.0);
                EXPECT_EQ(row.at("common_type").raw_text(), "double precision");
                EXPECT_EQ(row.at("fractional_base_log").as<double>(), 2.0);
                EXPECT_EQ(row.at("binary_type").raw_text(), "numeric");
                EXPECT_EQ(row.at("typed_base_log").as<double>(), 0.5);
            }
        }
    });
}

TEST_P(pg_query_live_test, width_bucket_keeps_integer_boundaries_exact) {
    exercise([](db_executor& db) -> task<void> {
        constexpr auto edge = std::int64_t{9007199254740992};
        constexpr auto wide = (std::numeric_limits<std::uint64_t>::max)();
        const auto value = db_expr::value(edge + 1);
        const auto low = db_expr::value(edge);
        const auto high = db_expr::value(edge + 2);
        const auto bucket = [](const db_expr& sample, const db_expr& first, const db_expr& last) {
            return db_expr::call("pg_catalog.width_bucket", {sample, first, last, db_expr::value(2)});
        };
        const auto thresholds = pg_expr::array({db_expr::value(0), db_expr::value(10), db_expr::value(20)});
        db_query query;
        query.select({
            bucket(value, low, high).as("ascending"),
            bucket(value, high, low).as("descending"),
            bucket(db_expr::value(wide - 4096), db_expr::value(wide - 8191), db_expr::value(wide)).as("unsigned"),
            bucket(value.cast(db_data_type::double_), low, high).as("explicit_float"),
            db_expr::call("width_bucket", {db_expr::value(15), thresholds}).as("threshold_array"),
        });
        for (const auto mode : {db_parameter_mode::bound, db_parameter_mode::literal}) {
            const auto statement = query.compile(db_driver::postgresql, mode);
            const auto rows = co_await db.query(statement.sql(), statement.params());
            EXPECT_EQ(rows.size(), 1U);
            if (!rows.empty()) {
                const auto& row = rows.front();
                EXPECT_EQ(row.at("ascending").as<int>(), 2);
                EXPECT_EQ(row.at("descending").as<int>(), 2);
                EXPECT_EQ(row.at("unsigned").as<int>(), 1);
                EXPECT_EQ(row.at("explicit_float").as<int>(), 1);
                EXPECT_EQ(row.at("threshold_array").as<int>(), 2);
            }
        }
    });
}

TEST_P(pg_query_live_test, to_char_formats_direct_numeric_values_without_losing_precision) {
    exercise([](db_executor& db) -> task<void> {
        constexpr auto wide = (std::numeric_limits<std::uint64_t>::max)();
        constexpr auto negative = std::int64_t{-9007199254740993};
        const auto digits = db_expr::value("FM99999999999999999999");
        const auto day = db_expr::value("2024-02-29").cast(db_data_type::date);
        const auto duration = db_expr::value("3 hours 4 minutes").cast(db_data_type::interval);
        db_query query;
        query.select({
            db_expr::call("pg_catalog.to_char", {db_expr::value(wide), digits}).as("wide"),
            db_expr::call("to_char", {db_expr::value(negative), digits}).as("signed"),
            db_expr::call("to_char", {db_expr::value(1.25), db_expr::value("FM9.00")}).as("fractional"),
            db_expr::call("to_char", {day, db_expr::value("YYYY-MM-DD")}).as("day"),
            db_expr::call("to_char", {duration, db_expr::value("HH24:MI")}).as("duration"),
        });
        for (const auto mode : {db_parameter_mode::bound, db_parameter_mode::literal}) {
            const auto statement = query.compile(db_driver::postgresql, mode);
            const auto rows = co_await db.query(statement.sql(), statement.params());
            EXPECT_EQ(rows.size(), 1U);
            if (!rows.empty()) {
                const auto& row = rows.front();
                EXPECT_EQ(row.at("wide").raw_text(), "18446744073709551615");
                EXPECT_EQ(row.at("signed").raw_text(), "-9007199254740993");
                EXPECT_EQ(row.at("fractional").raw_text(), "1.25");
                EXPECT_EQ(row.at("day").raw_text(), "2024-02-29");
                EXPECT_EQ(row.at("duration").raw_text(), "03:04");
            }
        }
    });
}

TEST_P(pg_query_live_test, regexp_replace_distinguishes_bound_start_from_flags) {
    exercise([](db_executor& db) -> task<void> {
        const auto version = co_await db.query("SELECT current_setting('server_version_num')::integer AS version");
        const bool has_positions = version.front().at("version").as<int>().value() >= 150000;
        const auto pattern = db_expr::value("a");
        const auto replacement = db_expr::value("x");
        db_query query;
        query.select(db_expr::call("regexp_replace", {db_expr::value("a-a-a"), pattern, replacement, db_expr::value("g")}).as("flags"));
        if (has_positions) {
            query.add_select(db_expr::call("pg_catalog.regexp_replace", {db_expr::value("\xc3\xa9-a-a"), pattern, replacement, db_expr::value(4)}).as("start"));
            query.add_select(db_expr::call("regexp_replace", {db_expr::value("A-a-A"), pattern, replacement, db_expr::value(1), db_expr::value(2U), db_expr::value("i")}).as("occurrence"));
        }
        for (const auto mode : {db_parameter_mode::bound, db_parameter_mode::literal}) {
            const auto statement = query.compile(db_driver::postgresql, mode);
            const auto rows = co_await db.query(statement.sql(), statement.params());
            EXPECT_EQ(rows.size(), 1U);
            if (!rows.empty()) {
                const auto& row = rows.front();
                EXPECT_EQ(row.at("flags").raw_text(), "x-x-x");
                if (has_positions) {
                    EXPECT_EQ(row.at("start").raw_text(), "\xc3\xa9-a-x");
                    EXPECT_EQ(row.at("occurrence").raw_text(), "A-x-A");
                }
            }
        }
    });
}

TEST_P(pg_query_live_test, generates_bound_integer_series_without_overriding_typed_inputs) {
    exercise([](db_executor& db) -> task<void> {
        const auto sample = db_expr::column("sample");
        const auto series = [&sample](const db_expr& function, order_direction direction) {
            pg_query query;
            query.select({sample.as("value"), db_expr::call("pg_typeof", {sample}).as("type")})
                .from_function(function, "sample")
                .order_by(sample, direction);
            return query;
        };
        constexpr auto wide = (std::numeric_limits<std::uint64_t>::max)();
        const auto ascending = series(
            db_expr::call("pg_catalog.generate_series", {db_expr::value(wide - 2), db_expr::value(wide)}), order_direction::asc);
        const auto ascending_rows = co_await db.query(ascending.query());
        EXPECT_EQ(ascending_rows.size(), 3U);
        for (std::size_t index = 0; index < (std::min)(ascending_rows.size(), std::size_t{3}); ++index) {
            EXPECT_EQ(ascending_rows[index].at("value").as<std::uint64_t>(), wide - 2 + index);
            EXPECT_EQ(ascending_rows[index].at("type").raw_text(), "numeric");
        }

        constexpr auto edge = std::int64_t{9007199254740992};
        const auto descending = series(db_expr::call("generate_series", {db_expr::value(edge + 3), db_expr::value(edge - 1), db_expr::value(-2)}),
            order_direction::desc);
        const auto descending_rows = co_await db.query(descending.query());
        constexpr std::array descending_values{edge + 3, edge + 1, edge - 1};
        EXPECT_EQ(descending_rows.size(), descending_values.size());
        for (std::size_t index = 0; index < (std::min)(descending_rows.size(), descending_values.size()); ++index) {
            EXPECT_EQ(descending_rows[index].at("value").as<std::int64_t>(), descending_values[index]);
            EXPECT_EQ(descending_rows[index].at("type").raw_text(), "bigint");
        }

        const auto typed_step = db_expr::value(2).cast(db_data_type::integer);
        const auto typed = series(
            db_expr::call("generate_series", {db_expr::value(1), db_expr::value(3), typed_step}), order_direction::asc);
        const auto typed_rows = co_await db.query(typed.query());
        EXPECT_EQ(typed_rows.size(), 2U);
        if (typed_rows.size() == 2U) {
            EXPECT_EQ(typed_rows[0].at("value").as<int>(), 1);
            EXPECT_EQ(typed_rows[1].at("value").as<int>(), 3);
            EXPECT_EQ(typed_rows[0].at("type").raw_text(), "integer");
        }

        const auto start = db_expr::value("2024-02-28 00:00:00").cast(db_data_type::timestamp);
        const auto stop = db_expr::value("2024-02-29 00:00:00").cast(db_data_type::timestamp);
        const auto day = db_expr::value("1 day").cast(db_data_type::interval);
        pg_query calendar;
        calendar.select(sample.cast(db_data_type::date).as("day"))
            .from_function(db_expr::call("generate_series", {start, stop, day}), "sample")
            .order_by(sample);
        const auto dates = co_await db.query(calendar.query());
        EXPECT_EQ(dates.size(), 2U);
        if (dates.size() == 2U) {
            EXPECT_EQ(dates[0].at("day").as<std::string>(), "2024-02-28");
            EXPECT_EQ(dates[1].at("day").as<std::string>(), "2024-02-29");
        }
    });
}

TEST_P(pg_query_live_test, aggregates_bound_numbers_without_an_explicit_sql_type) {
    exercise([](db_executor& db) -> task<void> {
        constexpr auto wide = (std::numeric_limits<std::uint64_t>::max)();
        const auto sum = db_expr::sum(db_expr::value(wide));
        const auto avg = db_expr::avg(db_expr::value(6));
        const auto min = db_expr::min(db_expr::value(-8));
        const auto max = db_expr::aggregate("pg_catalog.max", {db_expr::value(wide)});
        db_query query;
        query.select({
            sum.as("total"),
            avg.as("mean"),
            min.as("smallest"),
            max.as("largest"),
            db_expr::call("pg_typeof", {min}).as("min_type"),
            db_expr::call("pg_typeof", {max}).as("max_type"),
        });
        const auto rows = co_await db.query(query);
        EXPECT_EQ(rows.size(), 1U);
        if (!rows.empty()) {
            const auto& row = rows.front();
            EXPECT_EQ(row.at("total").as<std::uint64_t>(), wide);
            EXPECT_EQ(row.at("mean").as<decimal>(), decimal(6));
            EXPECT_EQ(row.at("smallest").as<std::int64_t>(), -8);
            EXPECT_EQ(row.at("largest").as<std::uint64_t>(), wide);
            EXPECT_EQ(row.at("min_type").raw_text(), "bigint");
            EXPECT_EQ(row.at("max_type").raw_text(), "numeric");
        }
    });
}

TEST_P(pg_query_live_test, infers_arithmetic_and_bitwise_types_next_to_null) {
    exercise([](db_executor& db) -> task<void> {
        const auto absent = db_expr::value(nullptr);
        const auto product = db_expr::binary(absent, db_binary_operator::multiply, db_expr::value((std::numeric_limits<std::uint64_t>::max)()));
        const auto sum = db_expr::binary(db_expr::value(0.5), db_binary_operator::add, absent);
        const auto mask = db_expr::binary(db_expr::value(std::uint64_t{5}), db_binary_operator::bit_and, absent);
        db_query query;
        query.select({
            product.as("product"),
            sum.as("sum"),
            mask.as("mask"),
            db_expr::call("pg_typeof", {product}).as("product_type"),
            db_expr::call("pg_typeof", {sum}).as("sum_type"),
            db_expr::call("pg_typeof", {mask}).as("mask_type"),
        });
        const auto rows = co_await db.query(query);
        EXPECT_EQ(rows.size(), 1U);
        if (!rows.empty()) {
            const auto& row = rows.front();
            EXPECT_TRUE(row.at("product").is_null());
            EXPECT_TRUE(row.at("sum").is_null());
            EXPECT_TRUE(row.at("mask").is_null());
            EXPECT_EQ(row.at("product_type").raw_text(), "numeric");
            EXPECT_EQ(row.at("sum_type").raw_text(), "double precision");
            EXPECT_EQ(row.at("mask_type").raw_text(), "bigint");
        }
    });
}

TEST_P(pg_query_live_test, preserves_types_of_polymorphic_window_values) {
    exercise([](db_executor& db) -> task<void> {
        const auto id = db_expr::table_column("r", "id");
        const auto bucket = db_expr::table_column("r", "bucket");
        const std::array partitions{bucket};
        const std::array window_order{db_order_term{id}};
        const db_window_options window{.partition_by_ = partitions, .order_by_ = window_order};
        constexpr auto wide = (std::numeric_limits<std::uint64_t>::max)();
        const auto first = db_expr::call("first_value", {db_expr::value(wide)}).over(window);
        const auto last = db_expr::call("last_value", {db_expr::value(true)}).over(window);
        const auto second = db_expr::call("nth_value", {db_expr::value(-7), db_expr::value(2)}).over(window);
        db_query query;
        query.select({
                         id.as("row_id"),
                         first.as("first_value"),
                         last.as("last_value"),
                         second.as("second_value"),
                         db_expr::call("pg_typeof", {first}).as("first_type"),
                         db_expr::call("pg_typeof", {last}).as("last_type"),
                         db_expr::call("pg_typeof", {second}).as("second_type"),
                     })
            .from("query_live_rows", "r")
            .where(bucket == 2)
            .order_by(id);
        const auto rows = co_await db.query(query);
        expect_row_ids(rows, {4, 5, 6});
        if (rows.size() != 3) {
            co_return;
        }
        for (std::size_t i = 0; i < rows.size(); ++i) {
            SCOPED_TRACE(i);
            const auto& row = rows[i];
            EXPECT_EQ(row.at("first_type").raw_text(), "numeric");
            EXPECT_EQ(row.at("last_type").raw_text(), "boolean");
            EXPECT_EQ(row.at("second_type").raw_text(), "bigint");
            EXPECT_EQ(row.at("first_value").as<std::uint64_t>(), wide);
            EXPECT_EQ(row.at("last_value").as<bool>(), true);
            if (i == 0) {
                EXPECT_TRUE(row.at("second_value").is_null());
            } else {
                EXPECT_EQ(row.at("second_value").as<std::int64_t>(), -7);
            }
        }
    });
}

TEST_P(pg_query_live_test, resolves_bound_values_for_lag_and_lead_without_overriding_column_types) {
    exercise([](db_executor& db) -> task<void> {
        const auto id = db_expr::table_column("r", "id");
        const auto event_on = db_expr::table_column("r", "event_on");
        const std::array order{db_order_term{id}};
        const db_window_options window{.order_by_ = order};
        constexpr auto wide = (std::numeric_limits<std::uint64_t>::max)();
        const auto wide_lag = db_expr::call("pg_catalog.lag", {db_expr::value(wide)}).over(window);
        const auto flag_lead = db_expr::call("lead", {db_expr::value(true), db_expr::value(1), db_expr::value(false)}).over(window);
        const auto date_lead = db_expr::call("lead", {event_on, db_expr::value(1), db_expr::value("2000-01-01")}).over(window);
        db_query query;
        query.select({
                         id.as("row_id"),
                         wide_lag.as("previous_value"),
                         flag_lead.as("next_flag"),
                         db_expr::call("pg_typeof", {flag_lead}).as("flag_type"),
                         date_lead.as("next_date"),
                     })
            .from("query_live_rows", "r")
            .where(id >= 4 && id < 6)
            .order_by(id);
        const auto rows = co_await db.query(query);
        expect_row_ids(rows, {4, 5});
        if (rows.size() != 2) {
            co_return;
        }
        EXPECT_TRUE(rows[0].at("previous_value").is_null());
        EXPECT_EQ(rows[1].at("previous_value").as<std::uint64_t>(), wide);
        EXPECT_EQ(rows[0].at("flag_type").raw_text(), "boolean");
        EXPECT_EQ(rows[0].at("next_flag").as<bool>(), true);
        EXPECT_EQ(rows[1].at("next_flag").as<bool>(), false);
        EXPECT_TRUE(rows[0].at("next_date").is_null());
        EXPECT_EQ(rows[1].at("next_date").as<std::string>(), "2000-01-01");
    });
}

TEST_P(pg_query_live_test, resolves_bound_values_for_pg_typeof) {
    exercise([](db_executor& db) -> task<void> {
        db_query query;
        query.select({
            db_expr::call("pg_catalog.pg_typeof", {db_expr::value((std::numeric_limits<std::uint64_t>::max)())}).as("unsigned_type"),
            db_expr::call("pg_typeof", {db_expr::value(-7)}).as("signed_type"),
            db_expr::call("pg_typeof", {db_expr::value(true)}).as("bool_type"),
            db_expr::call("pg_typeof", {db_expr::value("reading")}).as("text_type"),
        });
        const auto rows = co_await db.query(query);
        EXPECT_EQ(rows.size(), 1U);
        if (!rows.empty()) {
            const auto& row = rows.front();
            EXPECT_EQ(row.at("unsigned_type").raw_text(), "numeric");
            EXPECT_EQ(row.at("signed_type").raw_text(), "bigint");
            EXPECT_EQ(row.at("bool_type").raw_text(), "boolean");
            EXPECT_EQ(row.at("text_type").raw_text(), "text");
        }
    });
}

TEST_P(pg_query_live_test, self_import_preserves_nested_named_arguments_and_rebinds_columns_in_a_snapshot) {
    exercise([](db_executor& db) -> task<void> {
        const auto bucket = db_expr::table_column("src", "bucket").cast(db_data_type::integer);
        const auto id = db_expr::table_column("src", "id").cast(db_data_type::integer);
        const auto month = db_expr::raw_sql({"", " + ", ""}, {bucket, db_expr::value(1)});
        const auto fallback = pg_expr::call("make_date", {db_expr::value(2024)}, {{"month", month}, {"day", id}});
        db_query query;
        const auto date = db_expr::coalesce({db_expr::table_column("src", "event_on"), fallback}).expression(query);
        const auto rebound = db_expr(date).expression(query, "src", "r");
        const auto row_id = db_expr::table_column("r", "id");
        query.select(db_expr(rebound).as("day")).from("query_live_rows", "r").where(row_id >= 4).order_by(row_id);

        const auto snapshot = query.clone();
        const auto rows = co_await db.query(snapshot);
        EXPECT_EQ(rows.size(), 3u);
        if (rows.size() == 3) {
            EXPECT_EQ(rows[0].at("day").as<std::string>(), "2027-01-02");
            EXPECT_EQ(rows[1].at("day").as<std::string>(), "2024-03-05");
            EXPECT_EQ(rows[2].at("day").as<std::string>(), "2024-03-06");
        }
    });
}

TEST_P(pg_query_live_test, resolves_postgresql_variadic_arguments_past_the_first_32) {
    exercise([](db_executor& db) -> task<void> {
        std::vector<db_expr> parts;
        std::string combined;
        std::string joined;
        for (int number = 1; number <= 35; ++number) {
            parts.push_back(db_expr::value(number));
            if (number > 1) {
                joined += ':';
            }
            const auto text = std::to_string(number);
            combined += text;
            joined += text;
        }
        db_query query;
        query.add_select(db_expr::call("concat", std::span<const db_expr>(parts)).as("combined"));
        parts.insert(parts.begin(), db_expr::value(":"));
        query.add_select(db_expr::call("concat_ws", std::span<const db_expr>(parts)).as("joined"));
        const auto rows = co_await db.query(query);
        EXPECT_EQ(rows.size(), 1U);
        if (!rows.empty()) {
            EXPECT_EQ(rows.front().at("combined").raw_text(), combined);
            EXPECT_EQ(rows.front().at("joined").raw_text(), joined);
        }
    });
}

TEST_P(pg_query_live_test, pages_left_join_groups_by_filtered_aggregate_alias) {
    exercise([](db_executor& db) -> task<void> {
        (void)co_await db.execute("CREATE TEMPORARY TABLE query_live_samples (row_id BIGINT NOT NULL, amount BIGINT, accepted BOOLEAN)");
        (void)co_await db.execute("INSERT INTO query_live_samples VALUES (2,NULL,TRUE), (3,9,TRUE), (3,3,TRUE), (3,NULL,TRUE), (3,80,FALSE), (3,60,NULL), (4,12,TRUE), (4,12,TRUE), (5,2,TRUE), (6,100,FALSE), (6,200,NULL)");

        const auto id = db_expr::table_column("r", "id");
        const auto sample_row = db_expr::table_column("s", "row_id");
        const auto amount = db_expr::table_column("s", "amount");
        const auto accepted = db_expr::table_column("s", "accepted") == true;
        db_query query;
        query.select({
                         id.as("row_id"),
                         db_expr::count(sample_row).as("matched"),
                         pg_expr::filter(db_expr::count(), accepted).as("accepted"),
                         pg_expr::filter(db_expr::sum(amount, db_set_quantifier::distinct), accepted).as("score"),
                     })
            .from("query_live_rows", "r")
            .join(db_join_type::left, "query_live_samples", "s", sample_row == id)
            .group_by({id})
            // Bare ORDER BY names resolve to the output aliases, not r.score or s.row_id.
            .order_by(db_expr::column("score"), order_direction::desc, db_nulls_order::last)
            .add_order_by(db_expr::column("row_id"), order_direction::desc);

        struct expected_group final {
            std::int64_t id_;
            std::int64_t matched_;
            std::int64_t accepted_;
            std::optional<std::int64_t> score_;
        };
        constexpr std::array<expected_group, 6> expected{{
            {4, 2, 2, 12},
            {3, 5, 3, 12},
            {5, 1, 1, 2},
            {6, 2, 0, std::nullopt},
            {2, 1, 1, std::nullopt},
            {1, 0, 0, std::nullopt},
        }};
        constexpr std::size_t page_size = 2;
        query.limit(page_size);
        for (std::size_t offset = 0; offset < expected.size(); offset += page_size) {
            SCOPED_TRACE(offset);
            query.offset(offset);
            const auto rows = co_await db.query(query);
            EXPECT_EQ(rows.size(), page_size);
            if (rows.size() != page_size) {
                co_return;
            }
            for (std::size_t i = 0; i < page_size; ++i) {
                SCOPED_TRACE(i);
                const auto& group = expected[offset + i];
                const auto& row = rows[i];
                EXPECT_EQ(row.at("row_id").as<std::int64_t>(), group.id_);
                EXPECT_EQ(row.at("matched").as<std::int64_t>(), group.matched_);
                EXPECT_EQ(row.at("accepted").as<std::int64_t>(), group.accepted_);
                if (group.score_) {
                    EXPECT_EQ(row.at("score").as<std::int64_t>(), group.score_);
                } else {
                    EXPECT_TRUE(row.at("score").is_null());
                }
            }
        }
    });
}

INSTANTIATE_TEST_SUITE_P(database, pg_query_live_test, ::testing::Values(db_driver::postgresql));
#endif

#ifdef RUVIA_ENABLE_MARIADB
class maria_query_live_test : public query_live_test {};

TEST_P(maria_query_live_test, pages_grouped_unicode_values_by_shadowing_projection_alias) {
    exercise([](db_executor& db) -> task<void> {
        (void)co_await db.execute("CREATE TEMPORARY TABLE query_live_labels (id BIGINT PRIMARY KEY, bucket BIGINT NOT NULL, sort_label VARCHAR(20) NOT NULL, label VARCHAR(40) CHARACTER SET utf8mb4 COLLATE utf8mb4_bin)");
        (void)co_await db.execute("INSERT INTO query_live_labels VALUES (1,1,'fixed',NULL), (2,2,'fixed','zèbre'), (3,3,'fixed','éLan'), (4,3,'fixed','Élan'), (5,4,'fixed','Äpfel'), (6,5,'fixed','ELAN')");

        const auto bucket = db_expr::table_column("r", "bucket");
        const auto sort_label = db_expr::table_column("r", "sort_label");
        const auto label = db_expr::table_column("r", "label");
        const auto lower_label = db_expr::call("lower", {db_expr::min(label)}).collate("utf8mb4_unicode_ci");
        const auto upper_label = db_expr::call("upper", {db_expr::max(label)});
        db_query query;
        query.select({sort_label, lower_label.as("sort_label"), upper_label.as("upper_label"), bucket.as("row_id")})
            .from("query_live_labels", "r")
            .group_by({bucket, sort_label})
            .order_by(db_expr::column("SORT_LABEL"), order_direction::asc, db_nulls_order::last)
            .add_order_by(db_expr::column("row_id"))
            .limit(2);

        const auto first_page = co_await db.query(query);
        expect_row_ids(first_page, {4, 3});
        if (first_page.size() == 2) {
            EXPECT_EQ(first_page[0][1].raw_text(), "äpfel");
            EXPECT_EQ(first_page[1].at("upper_label").raw_text(), "ÉLAN");
        }
        query.offset(2);
        expect_row_ids(co_await db.query(query), {5, 2});
        query.limit(std::nullopt).offset(4);
        const auto tail = co_await db.query(query);
        expect_row_ids(tail, {1});
        if (tail.size() == 1) {
            EXPECT_TRUE(tail[0][1].is_null());
        }
        query.order_by(db_expr::column("SORT_LABEL"), order_direction::desc, db_nulls_order::first)
            .add_order_by(db_expr::column("row_id"))
            .limit(2)
            .offset(0);
        expect_row_ids(co_await db.query(query), {1, 2});
    });
}

RUVIA_DB_ENTITY(labeled_query_row, "query_live_labels",
    db_column<"id", std::int64_t>,
    db_column<"label", std::string, db_column_options{.nullable_ = true}>,
    db_column<"priority", std::int64_t, db_column_options{.nullable_ = true}>);

TEST_P(maria_query_live_test, pages_collated_typed_left_join_keys_with_nulls) {
    exercise([](db_executor& db) -> task<void> {
        (void)co_await db.execute("INSERT INTO query_live_rows VALUES (7,2,NULL,NULL), (8,2,NULL,NULL)");
        (void)co_await db.execute("CREATE TEMPORARY TABLE query_live_labels (id BIGINT PRIMARY KEY, label VARCHAR(20) CHARACTER SET utf8mb4 COLLATE utf8mb4_bin, priority BIGINT)");
        (void)co_await db.execute("INSERT INTO query_live_labels VALUES (2,NULL,10), (3,'Élan',2), (4,'eLan',NULL), (5,'Äpfel',2), (6,'zèbre',2), (7,'elan',10), (8,'ELAN',2)");

        const auto id = db_expr::table_column("r", "id");
        const auto joined_id = labeled_query_row::column<"id">("l");
        const auto label = labeled_query_row::column<"label">("l").to_expr();
        const auto priority = labeled_query_row::column<"priority">("l").to_expr();
        const auto collated = label.collate("utf8mb4_unicode_ci");
        db_query query;
        query.select({id.as("row_id"), joined_id.as("label_id"), collated.as("sort_label"), priority})
            .from("query_live_rows", "r")
            .join(db_join_type::left, labeled_query_row::table_name(), "l", joined_id == id)
            .where(id > 0)
            .order_by(label)
            .add_order_by(id);
        expect_row_ids(co_await db.query(query), {1, 2, 8, 4, 7, 6, 5, 3});

        // The four spellings of Élan tie under the override; the nullable
        // numeric key and then the unique ID determine their order across pages.
        query.order_by(collated, order_direction::asc, db_nulls_order::last)
            .add_order_by(priority, order_direction::desc, db_nulls_order::first)
            .add_order_by(id, order_direction::desc)
            .limit(3);
        expect_row_ids(co_await db.query(query), {5, 4, 7});
        query.offset(3);
        expect_row_ids(co_await db.query(query), {8, 3, 6});
        query.offset(6);
        const auto tail = co_await db.query(query);
        expect_row_ids(tail, {1, 2});
        if (tail.size() == 2) {
            EXPECT_TRUE(tail[0].at("label_id").is_null());
            EXPECT_TRUE(tail[0].at("sort_label").is_null());
            EXPECT_TRUE(tail[0].at("priority").is_null());
            EXPECT_EQ(tail[1].at("label_id").as<std::int64_t>(), 2);
            EXPECT_TRUE(tail[1].at("sort_label").is_null());
            EXPECT_EQ(tail[1].at("priority").as<std::int64_t>(), 10);
        }

        query.order_by(db_expr::column("sort_label"), order_direction::desc, db_nulls_order::first)
            .add_order_by(priority, order_direction::asc, db_nulls_order::last)
            .add_order_by(id)
            .limit(std::nullopt)
            .offset(std::nullopt);
        expect_row_ids(co_await db.query(query), {2, 1, 6, 3, 8, 7, 4, 5});
    });
}

RUVIA_DB_ENTITY(correlated_query_row, "query_live_rows",
    db_column<"id", std::int64_t>,
    db_column<"bucket", std::int64_t>,
    db_column<"score", std::int64_t, db_column_options{.nullable_ = true}>);

RUVIA_DB_ENTITY(correlated_query_candidate, "query_live_candidates",
    db_column<"id", std::int64_t>,
    db_column<"bucket", std::int64_t>,
    db_column<"score", std::int64_t, db_column_options{.nullable_ = true}>,
    db_column<"priority", std::int64_t, db_column_options{.nullable_ = true}>,
    db_column<"label", std::string, db_column_options{.nullable_ = true}>);

TEST_P(maria_query_live_test, filters_correlated_exists_and_projects_the_top_match) {
    exercise([](db_executor& db) -> task<void> {
        (void)co_await db.execute("INSERT INTO query_live_rows VALUES (7,2,50,NULL), (8,3,2,NULL)");
        (void)co_await db.execute("CREATE TEMPORARY TABLE query_live_candidates (id BIGINT PRIMARY KEY, bucket BIGINT NOT NULL, score BIGINT, priority BIGINT, label VARCHAR(40))");
        (void)co_await db.execute(
            "INSERT INTO query_live_candidates VALUES "
            "(11,2,2,10,'later tie'), (10,2,2,10,'top match'), (9,2,2,2,'lower priority'), "
            "(2,2,2,NULL,'unranked'), (12,2,10,5,NULL), (13,1,NULL,20,'null key'), (14,1,2,20,'other bucket'), (1,2,50,20,'below threshold')");

        const auto id = correlated_query_row::column<"id">("r");
        const auto bucket = correlated_query_row::column<"bucket">("r");
        const auto score = correlated_query_row::column<"score">("r");
        const auto candidate_id = correlated_query_candidate::column<"id">("c");
        const auto candidate_bucket = correlated_query_candidate::column<"bucket">("c");
        const auto candidate_score = correlated_query_candidate::column<"score">("c");
        const auto priority = correlated_query_candidate::column<"priority">("c");
        const auto label = correlated_query_candidate::column<"label">("c");

        db_query candidates;
        candidates.select(label.to_expr())
            .from(correlated_query_candidate::table_name(), "c")
            .where((candidate_bucket == bucket) && (candidate_score == score) && (candidate_id > 1))
            .order_by(priority.to_expr(), order_direction::desc)
            .add_order_by(candidate_id.to_expr())
            .limit(1);

        db_query query;
        query.select({id.as("row_id"), db_expr::subquery(candidates).as("best_label")})
            .from(correlated_query_row::table_name(), "r")
            .where(db_predicate::exists(candidates))
            .order_by(db_expr::column("best_label"))
            .add_order_by(id.to_expr(), order_direction::desc)
            .limit(2);
        const auto matches = co_await db.query(query);
        expect_row_ids(matches, {4, 6});
        if (matches.size() == 2) {
            // A matching row can project NULL; EXISTS tests rows, not values.
            EXPECT_TRUE(matches[0].at("best_label").is_null());
            EXPECT_EQ(matches[1].at("best_label").raw_text(), "top match");
        }
        query.offset(2);
        expect_row_ids(co_await db.query(query), {5});

        query.where(db_predicate::not_exists(candidates)).limit(std::nullopt).offset(std::nullopt);
        expect_row_ids(co_await db.query(query), {8, 7, 3, 2, 1});
    });
}

TEST_P(maria_query_live_test, pages_union_branches_by_shadowing_projection_alias) {
    exercise([](db_executor& db) -> task<void> {
        const auto id = db_expr::table_column("r", "id");
        const auto score = db_expr::table_column("r", "score");
        const auto label = db_expr::case_when({
            {id == 1, db_expr::value("one")},
            {id == 2, db_expr::value("two")},
            {id == 4, db_expr::value("ten")},
            {id == 5, db_expr::value("two-a")},
            {id == 6, db_expr::value("two-b")},
        });
        db_query left;
        left.select({score.as("sort_score"), label.as("label")})
            .from("query_live_rows", "r")
            .where(id <= 5)
            .order_by(id, order_direction::desc)
            .limit(3);
        db_query right;
        right.select({score.as("right_score"), label.as("right_label")})
            .from("query_live_rows", "r")
            .where(id >= 2)
            .order_by(id)
            .limit(4)
            .offset(1);

        struct page_row final {
            std::optional<std::int64_t> original_;
            std::optional<std::int64_t> projected_;
            std::optional<std::string_view> label_;
        };
        const auto expect_page = [](const db_rows& rows, std::initializer_list<page_row> expected) {
            ASSERT_EQ(rows.size(), expected.size());
            std::size_t i = 0;
            for (const auto& row : expected) {
                SCOPED_TRACE(i);
                EXPECT_EQ(rows[i].at("original_score").as<std::int64_t>(), row.original_);
                EXPECT_EQ(rows[i].at("sort_score").as<std::int64_t>(), row.projected_);
                EXPECT_EQ(rows[i].at("label").raw_text(), row.label_);
                ++i;
            }
        };
        constexpr page_row missing{std::nullopt, -1, std::nullopt};
        constexpr page_row two_a{2, 2, "two-a"};
        constexpr page_row two_b{2, 2, "two-b"};
        constexpr page_row ten{10, std::nullopt, "ten"};
        for (const auto operation : {db_set_operation::union_all, db_set_operation::union_}) {
            const bool preserves_duplicates = operation == db_set_operation::union_all;
            SCOPED_TRACE(preserves_duplicates ? "UNION ALL" : "UNION DISTINCT");
            db_query compound;
            compound.select({db_expr::table_column("l", "sort_score"), db_expr::table_column("l", "label")})
                .from(left, "l")
                .combine(operation, right);

            // Reverse the nullness of the outer key relative to the source for
            // missing scores and tens so the null sort must use the projection.
            const auto original = db_expr::table_column("u", "sort_score");
            const auto projected = db_expr::case_when({{original.is_null(), db_expr::value(-1)}, {original == 2, original}});
            db_query page;
            page.select({original.as("original_score"), projected.as("sort_score"), db_expr::table_column("u", "label")})
                .from(std::move(compound), "u")
                .order_by(db_expr::column("SORT_SCORE"), order_direction::asc, db_nulls_order::last)
                .add_order_by(db_expr::column("label"))
                .limit(2);

            const auto first = co_await db.query(page);
            page.offset(2);
            const auto second = co_await db.query(page);
            page.limit(std::nullopt).offset(4);
            const auto tail = co_await db.query(page);
            if (preserves_duplicates) {
                expect_page(first, {missing, missing});
                expect_page(second, {two_a, two_a});
                expect_page(tail, {two_b, ten, ten});
            } else {
                expect_page(first, {missing, two_a});
                expect_page(second, {two_b, ten});
                expect_page(tail, {});
            }
        }
    });
}

INSTANTIATE_TEST_SUITE_P(database, maria_query_live_test, ::testing::Values(db_driver::mariadb));
#endif

INSTANTIATE_TEST_SUITE_P(database, query_live_test, ::testing::ValuesIn(test::database_drivers),
    [](const auto& param_info) {
        return param_info.param == db_driver::postgresql ? "PostgreSQL" : "MariaDB";
    });

}  // namespace db_query_test

namespace {
using namespace ruvia;
namespace testing = ::ruvia::test;
using op_type = db_binary_operator;
RUVIA_DB_ENTITY(entity_type, "device", db_column<"id", std::int64_t>, db_column<"name", std::string>);

TEST(Ruvia, db_public_parameters_preserve_types_and_own_compiled_text) {
    const auto statement = [] {
        db_query query;
        const std::string text(128, 'x');
        query.select({db_expr::value(text), db_expr::value(-42), db_expr::value((std::numeric_limits<std::uint64_t>::max)()), db_expr::value(1.25), db_expr::value(true)});
        return query.compile(db_driver::postgresql);
    }();
    const db_value null_value(nullptr);
    EXPECT_EQ(null_value.type(), db_value_type::null);
    EXPECT_THROW((void)null_value.text(), std::bad_variant_access);
    const auto parameters = statement.params();
    ASSERT_EQ(parameters.size(), std::size_t{5});
    EXPECT_EQ(parameters[0].type(), db_value_type::string);
    EXPECT_EQ(parameters[0].text(), std::string(128, 'x'));
    EXPECT_EQ(parameters[1].type(), db_value_type::signed_value);
    EXPECT_EQ(parameters[1].signed_value(), -42);
    EXPECT_EQ(parameters[2].type(), db_value_type::unsigned_value);
    EXPECT_EQ(parameters[2].unsigned_value(), (std::numeric_limits<std::uint64_t>::max)());
    EXPECT_EQ(parameters[3].type(), db_value_type::double_);
    EXPECT_EQ(parameters[3].double_value(), 1.25);
    EXPECT_EQ(parameters[4].type(), db_value_type::bool_);
    EXPECT_TRUE(parameters[4].bool_value());
    EXPECT_THROW((void)parameters[0].signed_value(), std::bad_variant_access);
    EXPECT_THROW((void)parameters[1].unsigned_value(), std::bad_variant_access);
    EXPECT_THROW((void)parameters[2].double_value(), std::bad_variant_access);
    EXPECT_THROW((void)parameters[3].bool_value(), std::bad_variant_access);
}

TEST(Ruvia, db_expression_values_and_db_value_copies_own_parameter_text) {
    const std::string value(128, 'v');
    ruvia::db_query source_value;
    source_value.select(ruvia::db_expr::value(value));
    const auto statement = source_value.compile(ruvia::db_driver::postgresql);
    ASSERT_EQ(statement.params().size(), std::size_t{1});

    for (const bool through_expressions : {false, true}) {
        ruvia::db_query destination;
        ruvia::db_query other;
        const auto expression = ruvia::db_expr::value(statement.params()[0]);
        destination.select(through_expressions ? ruvia::db_expr(expression.expression(other)) : expression);
        const auto compiled = destination.compile(ruvia::db_driver::postgresql);
        ASSERT_EQ(compiled.params().size(), std::size_t{1});
        EXPECT_EQ(compiled.params()[0].text(), value);
    }

    std::optional<ruvia::db_value> copied;
    {
        const std::string text(4096, 'v');
        ruvia::db_query query;
        query.select(ruvia::db_expr::value(text));
        const auto compiled = query.compile(ruvia::db_driver::postgresql);
        ASSERT_EQ(compiled.params().size(), std::size_t{1});
        copied.emplace(compiled.params()[0]);
    }
    const ruvia::db_value second(*copied);
    EXPECT_EQ(second.text(), std::string(4096, 'v'));
}

TEST(Ruvia, db_query_sql_expression_import_preserves_syntax_and_parameter_binding) {
    {
        db_query target;
        {
            const auto expression = db_expr::raw_sql({"jsonb_set(", ", '{label}', to_jsonb(", "::text))"}, {db_expr::column("payload"), db_expr::value("x'); DELETE FROM device; --")});
            target.update("device").set("payload", expression);
            target.returning({db_expr::column("id")});
        }
        auto statement = target.compile(db_driver::postgresql);
        EXPECT_EQ(statement.sql(), "UPDATE \"device\" SET \"payload\" = (jsonb_set(\"payload\", '{label}', to_jsonb($1::text))) RETURNING \"id\"");
        EXPECT_EQ(statement.params().size(), std::size_t{1});
        EXPECT_TRUE(testing::throws_on([&] {
            target.where(db_expr::raw_sql({"one"}, {db_expr::value(1)}));
        }));
        EXPECT_TRUE(testing::throws_on([&] {
            target.where(db_expr::raw_sql(std::string_view("x\0y", 3)));
        }));
    }
}

template <typename fn_type>
std::string compile_sql(fn_type&& fn) {
    auto statement = fn();
    return std::string(statement.sql());
}

TEST(Ruvia, db_query_batch_set_rejects_partial_updates_and_keeps_last_duplicate) {
    for (const auto driver : {db_driver::postgresql, db_driver::mariadb}) {
        db_query query;
        query.update("accounts").set("balance", db_expr::value(100));
        query.where(db_expr::binary(db_expr::column("id"), op_type::equal, db_expr::value(7)));
        const auto original = compile_sql([&] {
            return query.compile(driver, db_parameter_mode::literal);
        });
        bool rejected = false;
        try {
            query.set({{"balance", db_expr::value(0)}, {"", db_expr::value(1)}});
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
        EXPECT_TRUE(rejected);
        EXPECT_EQ(compile_sql([&] {
            return query.compile(driver, db_parameter_mode::literal);
        }),
            original);
        query.set({{"balance", db_expr::value(1)}, {"revision", db_expr::value(2)}, {"balance", db_expr::value(3)}});
        const auto committed = query.compile(driver, db_parameter_mode::literal);
        EXPECT_EQ(committed.sql(), driver == db_driver::postgresql ? "UPDATE \"accounts\" SET \"balance\" = 3, \"revision\" = 2 WHERE (\"id\" = 7)" : "UPDATE `accounts` SET `balance` = 3, `revision` = 2 WHERE (`id` = 7)");
    }
}

TEST(Ruvia, db_query_insert_target_cannot_reinterpret_rows_and_rejected_batches_preserve_them) {
    db_query query;
    query.insert_into("pairs", {"a"}).values({db_expr::value(11)});
    const auto original = compile_sql([&] {
        return query.compile(db_driver::postgresql, db_parameter_mode::literal);
    });
    EXPECT_TRUE(testing::throws_on([&] {
        query.insert_into("pairs", {"b"});
    }));
    const std::array<std::string_view, 1> columns{"b"};
    const std::array values{db_expr::value(22)};
    EXPECT_TRUE(testing::throws_on([&] {
        query.insert_rows(columns, values, 2);
    }));
    db_query source;
    source.select(db_expr::value(9));
    EXPECT_TRUE(testing::throws_on([&] {
        query.insert_from(source);
    }));
    EXPECT_EQ(compile_sql([&] {
        return query.compile(db_driver::postgresql, db_parameter_mode::literal);
    }),
        original);
    query.insert_rows(columns, values, 1);
    const auto committed = query.compile(db_driver::postgresql, db_parameter_mode::literal);
    EXPECT_EQ(committed.sql(), "INSERT INTO \"pairs\" (\"a\", \"b\") VALUES (11, DEFAULT), (DEFAULT, 22)");

    // Widen several rows at once, with an input order different from the
    // target order and a value shared across the new rows.
    const auto shared = db_expr::value(33).expression(query);
    const std::array<std::string_view, 2> extra_columns{"c", "a"};
    const std::array extra_values{db_expr(shared), db_expr::value(44), db_expr(shared), db_expr::value(55)};
    query.insert_rows(extra_columns, extra_values, 2);
    const auto widened = query.clone().compile(db_driver::postgresql);
    EXPECT_EQ(widened.sql(), "INSERT INTO \"pairs\" (\"a\", \"b\", \"c\") VALUES ($1, DEFAULT, DEFAULT), (DEFAULT, $2, DEFAULT), ($3, DEFAULT, $4), ($5, DEFAULT, $4)");
    const auto literal = query.compile(db_driver::mariadb, db_parameter_mode::literal);
    EXPECT_EQ(literal.sql(), "INSERT INTO `pairs` (`a`, `b`, `c`) VALUES (11, DEFAULT, DEFAULT), (DEFAULT, 22, DEFAULT), (44, DEFAULT, 33), (55, DEFAULT, 33)");
}

TEST(Ruvia, db_query_reuses_postgresql_parameters_for_grouped_expressions) {
    db_query query;
    const auto bucket = db_expr::binary(db_expr::column("id"), op_type::add, db_expr::value(1)).expression(query);
    query.select({db_expr(bucket), db_expr::aggregate("count", {db_expr::star()})}).from("events").group_by({bucket});
    const auto postgres = query.compile(db_driver::postgresql);
    EXPECT_EQ(postgres.sql(), "SELECT (\"id\" + $1), \"count\"(*) FROM \"events\" GROUP BY (\"id\" + $1)");
    EXPECT_EQ(postgres.params().size(), std::size_t{1});
    const auto maria = query.compile(db_driver::mariadb);
    EXPECT_EQ(maria.params().size(), std::size_t{2});
}

TEST(Ruvia, db_query_binds_values_in_wire_order_and_preserves_zero_limit) {
    db_query query;
    const auto second = db_expr::value(db_value("O'Reilly $1 ?"));
    const auto first = db_expr::value(db_value(9));
    const auto id = db_expr::table_column("u", "id");
    query.select(first).from("users", "u").where(db_expr::binary(id, op_type::equal, second));
    query.order_by(id, order_direction::desc).limit(0).lock({.nowait_ = true});
    const auto statement = query.compile(db_driver::postgresql);
    EXPECT_EQ(statement.sql(), "SELECT $1 FROM \"users\" AS \"u\" WHERE (\"u\".\"id\" = $2) ORDER BY \"u\".\"id\" DESC LIMIT $3 FOR UPDATE NOWAIT");
    EXPECT_EQ(statement.params().size(), std::size_t{3});
}

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_query_nested_ctes_are_owned_and_use_one_parameter_sequence) {
    pg_query query;
    {
        db_query incoming;
        const std::array row{db_expr::null(), db_expr::value(db_value(7)), db_expr::value(db_value("first"))};
        incoming.values(row);
        std::string column_name("name");
        const borrowed_text columns[]{"note", "id", column_name};
        const pg_cte_options options{.materialization_ = pg_materialization::materialized, .columns_ = columns};
        query.with("incoming", incoming, options);
        column_name.assign("gone");
        incoming.values(row);
    }
    db_query filter;
    filter.select(db_expr::column("id")).from("incoming").where(db_expr::binary(db_expr::column("name"), op_type::equal, db_expr::value(db_value("first"))));
    query.select(db_expr::value(db_value(11))).from(filter, "filtered");
    const auto statement = query.compile();
    EXPECT_EQ(statement.sql(), "WITH \"incoming\" (\"note\", \"id\", \"name\") AS MATERIALIZED (VALUES (NULL, $1, $2)) SELECT $3 FROM (SELECT \"id\" FROM \"incoming\" WHERE (\"name\" = $4)) AS \"filtered\"");
    EXPECT_EQ(statement.params().size(), std::size_t{4});
}
#endif

TEST(Ruvia, db_query_appended_join_and_cte_metadata_remain_owned) {
    db_query query;
    query.select(db_expr::column("id")).from("base_rows");
    std::string expected_ctes = "WITH ";
    std::string expected_joins;
    for (int i = 0; i < 6; ++i) {
        std::string source_name = "long_query_source_" + std::to_string(i);
        std::string column_name = "long_identity_column_" + std::to_string(i);
        std::string alias = "long_join_source_alias_" + std::to_string(i);
        db_query source;
        source.select(db_expr::value(i));
        const borrowed_text columns[]{column_name};
        query.with(source_name, source, {.columns_ = columns});
        query.join_using(db_join_type::inner, source_name, alias, {column_name});
        if (i != 0) {
            expected_ctes += ", ";
        }
        expected_ctes += "\"" + source_name + "\" (\"" + column_name + "\") AS (SELECT $" + std::to_string(i + 1) + ")";
        expected_joins += " INNER JOIN \"" + source_name + "\" AS \"" + alias + "\" USING (\"" + column_name + "\")";
        source_name.assign("gone");
        column_name.assign("gone");
        alias.assign("gone");
        source.select(db_expr::value(-1));
    }
    const auto expected = expected_ctes + " SELECT \"id\" FROM \"base_rows\"" + expected_joins;
    auto snapshot = query.clone();
    query.select(db_expr::value(-1));
    const auto statement = snapshot.compile(db_driver::postgresql);
    EXPECT_EQ(statement.sql(), expected);
    ASSERT_EQ(statement.params().size(), std::size_t{6});
    for (std::size_t i = 0; i < statement.params().size(); ++i) {
        EXPECT_EQ(statement.params()[i].signed_value(), static_cast<std::int64_t>(i));
    }
}

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_query_postgresql_casts_bound_values_only_where_nothing_types_them) {
    db_query query;
    const auto name = db_expr::column("name");
    const auto payload = db_expr::column("payload");
    const std::array<db_selection, 20> projections{
        // "any" arguments give an untyped parameter nothing to resolve against.
        db_expr::call("json_build_object", {db_expr::value("k"), db_expr::value(5), db_expr::value("on"), db_expr::value(true)}),
        db_expr::call("concat", {name, db_expr::value("-"), db_expr::value(1.5)}),
        // int4-only signatures are typed int4 explicitly.
        db_expr::call("left", {name, db_expr::value(3)}),
        db_expr::call("pg_catalog.round", {db_expr::column("price"), db_expr::value(2)}),
        // Other arguments keep the type of their context (uuid, json, timestamp...).
        db_expr::call("date_trunc", {db_expr::value("day"), db_expr::column("created_at")}),
        // Arithmetic over two bound operands selects no overload; one typed
        // operand types the other. unknown || unknown resolves to text.
        db_expr::binary(db_expr::value("a"), op_type::concat, db_expr::value("b")),
        db_expr::binary(name, op_type::concat, db_expr::value("b")),
        db_expr::binary(db_expr::column("created_on"), op_type::add, db_expr::value(1)),
        db_expr::binary(db_expr::value(2), op_type::multiply, db_expr::value(3)),
        // An integer jsonb subscript is an array index, never a text key.
        pg_expr::binary(payload, pg_binary_operator::json_get, db_expr::value(0)),
        pg_expr::binary(payload, pg_binary_operator::json_get_text, db_expr::value("key")),
        // A bound integer must select the exact abs overload.
        db_expr::call("abs", {db_expr::value(-3)}),
        db_expr::unary(db_unary_operator::negate, db_expr::value(4)),
        db_expr::greatest({db_expr::value(1), db_expr::value(2)}),
        // The timestamp overload types the stop and step arguments.
        db_expr::call("generate_series", {db_expr::column("start_at"), db_expr::value("2026-01-02 00:00:00"), db_expr::value("1 day")}),
        // A separator is text; the "any" arguments after it are not.
        db_expr::call("concat_ws", {db_expr::value(","), db_expr::value(1)}),
        // Boolean predicates and logical operators type their operands.
        db_expr::unary(db_unary_operator::is_true, db_expr::value("true")),
        db_expr::binary(db_expr::value(true), op_type::and_, db_expr::value(false)),
        // The null predicates accept every type, so nothing types the operand.
        db_expr::unary(db_unary_operator::is_null, db_expr::value(7)),
        // Comparing two bound strings resolves as text.
        db_expr::binary(db_expr::value("x"), op_type::equal, db_expr::value("y")),
    };
    query.select(projections).from("items").where(db_expr::binary(db_expr::column("ratio"), op_type::greater, db_expr::value(0.25)));
    const auto statement = query.compile(db_driver::postgresql);
    EXPECT_EQ(statement.sql(),
        "SELECT \"json_build_object\"($1::text, $2::int8, $3::text, $4::bool), \"concat\"(\"name\", $5::text, $6::float8), "
        "\"left\"(\"name\", $7::int4), \"pg_catalog\".\"round\"(\"price\", $8::int4), \"date_trunc\"($9, \"created_at\"), "
        "($10 || $11), (\"name\" || $12), (\"created_on\" + $13), ($14::int8 * $15::int8), "
        "(\"payload\" -> $16::int4), (\"payload\" ->> $17), \"abs\"($18::int8), (- $19::int8), GREATEST($20::int8, $21::int8), "
        "\"generate_series\"(\"start_at\", $22, $23), \"concat_ws\"($24, $25::int8), ($26 IS TRUE), ($27 AND $28), "
        "($29::int8 IS NULL), ($30 = $31) "
        "FROM \"items\" WHERE (\"ratio\" > $32)");
    EXPECT_EQ(statement.params().size(), std::size_t{32});
    // An explicit cast names the type, so the placeholder stays untyped.
    db_query cast;
    cast.select(db_expr::value(7).cast(db_type_definition{.custom_name_ = "app_code"})).from("items");
    const auto cast_statement = cast.compile(db_driver::postgresql);
    EXPECT_EQ(cast_statement.sql(), "SELECT CAST($1 AS \"app_code\") FROM \"items\"");
    // Concatenation never forces a category (int8 || int8 does not exist).
    db_query reuse;
    const std::array<db_selection, 2> reuse_projections{db_expr::binary(db_expr::value(1), op_type::concat, db_expr::value(2)), db_expr::value("1.5").cast(db_type_definition{.data_type_ = db_data_type::numeric})};
    reuse.select(reuse_projections).from("items");
    const auto reuse_statement = reuse.compile(db_driver::postgresql);
    EXPECT_EQ(reuse_statement.sql(), "SELECT ($1 || $2), CAST($3 AS DECIMAL) FROM \"items\"");
    db_query maria_cast;
    maria_cast.select(db_expr::value("1.5").cast(db_type_definition{.data_type_ = db_data_type::numeric}));
    EXPECT_TRUE(testing::throws_on([&] {
        (void)maria_cast.compile(db_driver::mariadb);
    }));
    db_query maria_time;
    maria_time.select(db_expr::value("2026-01-01 00:00:00.5").cast(db_type_definition{.data_type_ = db_data_type::timestamp}));
    const auto maria_time_statement = maria_time.compile(db_driver::mariadb);
    EXPECT_EQ(maria_time_statement.sql(), "SELECT CAST(? AS DATETIME(6))");
    // Unsigned values span beyond bigint, so their category is numeric:
    // COALESCE over UINT64_MAX must not narrow it to int8.
    db_query wide;
    wide.select(db_expr::coalesce({db_expr::value(std::numeric_limits<std::uint64_t>::max()), db_expr::value(std::uint64_t{1})})).from("items");
    const auto wide_statement = wide.compile(db_driver::postgresql);
    EXPECT_EQ(wide_statement.sql(), "SELECT COALESCE($1::numeric, $2::numeric) FROM \"items\"");
    EXPECT_EQ(wide_statement.params().size(), std::size_t{2});
    const auto wide_literal = wide.compile(db_driver::postgresql, db_parameter_mode::literal);
    EXPECT_EQ(wide_literal.sql(), "SELECT COALESCE(18446744073709551615, 1) FROM \"items\"");
    EXPECT_TRUE(wide_literal.params().empty());
    // MariaDB placeholders carry no casts.
    db_query maria;
    maria.select(db_expr::call("left", {db_expr::column("name"), db_expr::value(3)})).from("items").where(db_expr::binary(db_expr::column("ratio"), op_type::greater, db_expr::value(0.25)));
    const auto maria_statement = maria.compile(db_driver::mariadb);
    EXPECT_EQ(maria_statement.sql(), "SELECT left(`name`, ?) FROM `items` WHERE (`ratio` > ?)");
}
#endif

TEST(Ruvia, db_query_postgresql_preserves_numeric_predicates_and_count_parameters) {
    db_query query;
    const auto two = db_expr::value(2);
    const auto ten = db_expr::value(10);
    query.select({
        db_expr::binary(two, op_type::less, ten),
        db_expr(two.between(1, 10)),
        db_expr::binary(two, op_type::in, db_expr::list({db_expr::value(2.0), db_expr::value(std::uint64_t{7})})),
        db_expr::count(db_expr::value("item"), db_set_quantifier::distinct),
    });
    const auto postgres = query.compile(db_driver::postgresql);
    EXPECT_EQ(postgres.sql(), R"(SELECT ($1::int8 < $2::int8), ($3::int8 BETWEEN $4::int8 AND $5::int8), ($6::int8 IN ($7::float8, $8::numeric)), "count"(DISTINCT $9::text))");
    const auto params = postgres.params();
    ASSERT_EQ(params.size(), std::size_t{9});
    const std::array<std::int64_t, 6> integers{2, 10, 2, 1, 10, 2};
    for (std::size_t i = 0; i < integers.size(); ++i) {
        EXPECT_EQ(params[i].signed_value(), integers[i]);
    }
    EXPECT_EQ(params[6].double_value(), 2.0);
    EXPECT_EQ(params[7].unsigned_value(), std::uint64_t{7});
    EXPECT_EQ(params[8].text(), "item");
    const auto maria = query.compile(db_driver::mariadb);
    EXPECT_EQ(maria.sql(), "SELECT (? < ?), (? BETWEEN ? AND ?), (? IN (?, ?)), count(DISTINCT ?)");
}

TEST(Ruvia, db_query_literal_doubles_keep_the_bound_double_type) {
    // Bound doubles are float8/DOUBLE; a literal 2 would make "qty / 2" integer
    // division and a literal 2.5 is exact NUMERIC/DECIMAL in both dialects.
    db_query query;
    query.select({db_expr::binary(db_expr::column("qty"), op_type::divide, db_expr::value(2.0)), db_expr::value(2.5), db_expr::value(-0.5), db_expr::value(1e20)}).from("items");
    const auto postgres = query.compile(db_driver::postgresql, db_parameter_mode::literal);
    EXPECT_EQ(postgres.sql(),
        "SELECT (\"qty\" / CAST('2' AS DOUBLE PRECISION)), CAST('2.5' AS DOUBLE PRECISION), "
        "CAST('-0.5' AS DOUBLE PRECISION), CAST('1e+20' AS DOUBLE PRECISION) FROM \"items\"");
    const auto maria = query.compile(db_driver::mariadb, db_parameter_mode::literal);
    EXPECT_EQ(maria.sql(), "SELECT (`qty` / 2e0), 2.5e0, -0.5e0, 1e+20 FROM `items`");
    EXPECT_EQ(db_query::render_expression(db_expr::unary(db_unary_operator::negate, db_expr::value(-2.0)), db_driver::mariadb), "(- -2e0)");
}

TEST(Ruvia, db_value_rejects_finite_floating_overflow_before_query_construction) {
    if constexpr (std::numeric_limits<long double>::max_exponent > std::numeric_limits<double>::max_exponent) {
        for (const auto input : {std::numeric_limits<long double>::max(), -std::numeric_limits<long double>::max()}) {
            bool rejected = false;
            try {
                (void)db_value(input);
            } catch (const std::out_of_range&) {
                rejected = true;
            }
            EXPECT_TRUE(rejected);
        }
    }
    const auto maximum = std::numeric_limits<double>::max();
    db_query converted;
    converted.select({db_expr::value(db_value(1.5L)), db_expr::value(db_value(static_cast<long double>(maximum))), db_expr::value(db_value(-static_cast<long double>(maximum)))});
    db_query reference;
    reference.select({db_expr::value(1.5), db_expr::value(maximum), db_expr::value(-maximum)});
    for (const auto driver : {db_driver::postgresql, db_driver::mariadb}) {
        const auto actual = converted.compile(driver, db_parameter_mode::literal);
        const auto expected = reference.compile(driver, db_parameter_mode::literal);
        EXPECT_EQ(actual.sql(), expected.sql());
    }
}

TEST(Ruvia, db_query_postgresql_bitwise_parameters_use_integer_overloads) {
    struct integer_case final {
        db_value value_;
        std::string_view literal_;
    };
    const std::array values{
        integer_case{db_value(std::numeric_limits<std::int64_t>::min()), "-9223372036854775808"},
        integer_case{db_value(static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())), "9223372036854775807"},
    };
    for (const auto& item : values) {
        db_query query;
        const auto operand = db_expr::value(item.value_);
        const auto mask = db_expr::value(std::uint64_t{1});
        const auto inverted = db_expr::unary(db_unary_operator::bit_not, operand);
        query.select({db_expr::binary(operand, op_type::bit_and, mask), db_expr::binary(operand, op_type::bit_or, mask), db_expr::binary(operand, op_type::bit_xor, mask), inverted});
        const auto statement = query.compile(db_driver::postgresql);
        EXPECT_EQ(statement.sql(), "SELECT ($1::int8 & $2::int8), ($3::int8 | $4::int8), ($5::int8 # $6::int8), (~ $7::int8)");
        EXPECT_EQ(statement.params().size(), std::size_t{7});
        const auto literal = query.compile(db_driver::postgresql, db_parameter_mode::literal);
        const auto operand_literal = "(" + std::string(item.literal_) + ")::int8";
        const auto literal_sql = std::string("SELECT (") + operand_literal + std::string(" & (1)::int8), (") + operand_literal + std::string(" | (1)::int8), (") + operand_literal + std::string(" # (1)::int8), (~ ") + operand_literal + ")";
        EXPECT_EQ(literal.sql(), std::string_view(literal_sql));
        EXPECT_TRUE(literal.params().empty());
        const auto inverted_sql = std::string("(~ ") + operand_literal + ")";
        EXPECT_EQ(db_query::render_expression(inverted, db_driver::postgresql), std::string_view(inverted_sql));
    }
}

TEST(Ruvia, db_query_collate_validates_qualified_collation_names) {
    for (const std::string_view invalid : {"a..b", "a.", ".b"}) {
        db_query query;
        bool rejected = false;
        try {
            query.select(db_expr::column("name").collate(invalid));
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
        EXPECT_TRUE(rejected);
    }
    const auto collated = db_expr::column("name").collate("pg_catalog.C");
    EXPECT_EQ(db_query::render_expression(collated, db_driver::postgresql), std::string_view(R"(("name" COLLATE "pg_catalog"."C"))"));
}

TEST(Ruvia, db_query_postgresql_bitwise_parameters_reject_unsigned_overflow_in_both_modes) {
    const std::array values{
        static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) + 1,
    };
    for (const auto value : values) {
        for (const auto mode : {db_parameter_mode::bound, db_parameter_mode::literal}) {
            for (const auto op : {op_type::bit_and, op_type::bit_or, op_type::bit_xor}) {
                for (const bool overflow_on_left : {true, false}) {
                    db_query query;
                    const auto overflow = db_expr::value(value);
                    const auto mask = db_expr::value(std::uint64_t{1});
                    query.select(db_expr::binary(overflow_on_left ? overflow : mask, op, overflow_on_left ? mask : overflow));
                    bool rejected = false;
                    try {
                        (void)query.compile(db_driver::postgresql, mode);
                    } catch (const std::invalid_argument&) {
                        rejected = true;
                    }
                    EXPECT_TRUE(rejected);
                }
            }
            for (const auto function : {"bit_and", "bit_or", "bit_xor"}) {
                db_query aggregate;
                aggregate.select(db_expr::aggregate(function, {db_expr::value(value)}));
                EXPECT_THROW((void)aggregate.compile(db_driver::postgresql, mode), std::invalid_argument) << function;
            }
            db_query query;
            query.select(db_expr::unary(db_unary_operator::bit_not, db_expr::value(value)));
            bool rejected = false;
            try {
                (void)query.compile(db_driver::postgresql, mode);
            } catch (const std::invalid_argument&) {
                rejected = true;
            }
            EXPECT_TRUE(rejected);
            db_query reused;
            const auto overflow = db_expr::value(value);
            reused.select({db_expr::coalesce({overflow, overflow}), db_expr::unary(db_unary_operator::bit_not, overflow)});
            bool reused_rejected = false;
            try {
                (void)reused.compile(db_driver::postgresql, mode);
            } catch (const std::invalid_argument&) {
                reused_rejected = true;
            }
            EXPECT_TRUE(reused_rejected);
        }
    }
}

TEST(Ruvia, db_query_postgresql_bitwise_values_keep_column_and_explicit_cast_contexts) {
    db_query query;
    const auto value = db_expr::value(std::numeric_limits<std::uint64_t>::max());
    const auto flags = db_expr::column("flags");
    const auto cast = value.cast(db_type_definition{.custom_name_ = "app_flags"});
    query.select({db_expr::binary(flags, op_type::bit_and, value), db_expr::binary(value, op_type::bit_or, flags), db_expr::binary(cast, op_type::bit_xor, value), db_expr::unary(db_unary_operator::bit_not, cast)}).from("items");
    const auto statement = query.compile(db_driver::postgresql);
    EXPECT_EQ(statement.sql(), "SELECT (\"flags\" & $1), ($2 | \"flags\"), (CAST($3 AS \"app_flags\") # $4), (~ CAST($5 AS \"app_flags\")) FROM \"items\"");
    EXPECT_EQ(statement.params().size(), std::size_t{5});
    const auto literal = query.compile(db_driver::postgresql, db_parameter_mode::literal);
    EXPECT_EQ(literal.sql(),
        "SELECT (\"flags\" & 18446744073709551615), (18446744073709551615 | \"flags\"), "
        "(CAST(18446744073709551615 AS \"app_flags\") # 18446744073709551615), (~ CAST(18446744073709551615 AS \"app_flags\")) FROM \"items\"");
    EXPECT_TRUE(literal.params().empty());
}

TEST(Ruvia, db_query_null_comparisons_and_empty_membership_have_defined_semantics) {
    db_query query;
    const auto id = db_expr::column("id");
    const std::array<db_selection, 4> projections{db_expr::binary(id, op_type::equal, db_expr::null()), db_expr::binary(db_expr::null(), op_type::not_equal, id), db_expr::binary(id, op_type::in, db_expr::list({})), db_expr::binary(id, op_type::not_in, db_expr::list({}))};
    query.select(projections).from("devices");
    const auto statement = query.compile(db_driver::postgresql);
    EXPECT_EQ(statement.sql(), "SELECT (\"id\" IS NULL), (\"id\" IS NOT NULL), FALSE, TRUE FROM \"devices\"");
    EXPECT_TRUE(statement.params().empty());
}

TEST(Ruvia, db_query_null_comparisons_share_unary_parameter_typing) {
    const auto value = db_expr::value(7);
    const auto null = db_expr::null();
    const std::array predicates{value == nullptr, null == value, value != nullptr, null != value, value.is_null(), value.is_not_null()};
    for (const auto driver : {db_driver::postgresql, db_driver::mariadb}) {
        for (const auto mode : {db_parameter_mode::bound, db_parameter_mode::literal}) {
            for (std::size_t i = 0; i < predicates.size(); ++i) {
                const bool negate = i == 2 || i == 3 || i == 5;
                const auto op = negate ? db_binary_operator::not_equal : db_binary_operator::equal;
                db_query expected;
                expected.select(db_expr::unary(negate ? db_unary_operator::is_not_null : db_unary_operator::is_null, db_expr::value(7)));
                const auto reference = expected.compile(driver, mode);
                db_query owned;
                owned.select(db_expr(predicates[i]));
                const auto owned_statement = owned.compile(driver, mode);
                EXPECT_EQ(owned_statement.sql(), reference.sql());
                EXPECT_EQ(owned_statement.params().size(), reference.params().size());
                db_query direct;
                const auto operand = db_expr::value(7);
                const auto null_value = db_expr::null();
                direct.select(i == 1 || i == 3 ? db_expr::binary(null_value, op, operand) : db_expr::binary(operand, op, null_value));
                const auto direct_statement = direct.compile(driver, mode);
                EXPECT_EQ(direct_statement.sql(), reference.sql());
                EXPECT_EQ(direct_statement.params().size(), reference.params().size());
                if (driver == db_driver::postgresql && mode == db_parameter_mode::bound) {
                    EXPECT_TRUE(reference.sql().find("$1::int8 IS ") != std::string_view::npos);
                }
            }
        }
    }
}

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_query_window_aggregate_filter_and_lateral_source) {
    pg_query query;
    const auto ts = db_expr::table_column("e", "ts");
    const auto id = db_expr::table_column("e", "id");
    const db_expr partitions[]{id};
    const db_order_term window_order[]{{ts, order_direction::desc}};
    const auto rank = db_expr::call("row_number").over({.partition_by_ = partitions, .order_by_ = window_order});
    const std::array args{id};
    const std::array order{db_order_term{ts, order_direction::asc}};
    const auto aggregate = pg_expr::filter(pg_expr::ordered_aggregate("array_agg", args, order, db_set_quantifier::all), id.is_not_null());
    const std::array<db_selection, 2> projections{rank.as("rank"), aggregate};
    query.select(projections).from("events", "e");
    query.join_function(pg_join_type::cross, db_expr::call("jsonb_each", {db_expr::table_column("e", "data")}), "kv", {}, {.lateral_ = true});
    const auto statement = query.compile();
    EXPECT_TRUE(statement.sql().find("\"row_number\"() OVER (PARTITION BY \"e\".\"id\" ORDER BY \"e\".\"ts\" DESC)") != std::string_view::npos);
    EXPECT_TRUE(statement.sql().find("\"array_agg\"(\"e\".\"id\" ORDER BY \"e\".\"ts\" ASC) FILTER (WHERE (\"e\".\"id\" IS NOT NULL))") != std::string_view::npos);
    EXPECT_TRUE(statement.sql().find("CROSS JOIN LATERAL \"jsonb_each\"(\"e\".\"data\") AS \"kv\"") != std::string_view::npos);
}
#endif

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_query_postgresql_call_rejects_unqualified_sql_syntax) {
    const auto lhs = db_expr::column("left");
    const auto rhs = db_expr::column("right");
    for (std::string_view function : {"coalesce", "NuLlIf", "GREATEST", "least"}) {
        SCOPED_TRACE(function);
        db_query query;
        query.select(db_expr::call(function, {lhs, rhs}));
        EXPECT_THROW((void)query.compile(db_driver::postgresql), std::invalid_argument);
    }

    const std::array args{lhs, rhs};
    EXPECT_THROW((void)pg_expr::render(pg_expr::call("NULLIF", args, {})), std::invalid_argument);
    EXPECT_EQ(db_query::render_expression(db_expr::call("app.nullif", args), db_driver::postgresql), "\"app\".\"nullif\"(\"left\", \"right\")");
    EXPECT_EQ(db_query::render_expression(db_expr::call("nullif", args), db_driver::mariadb), "nullif(`left`, `right`)");
}
#endif

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_query_expression_builders_render_postgresql_and_reject_empty_inputs) {
    pg_query query;
    const auto left = db_expr::column("left");
    const auto right = db_expr::column("right");
    const std::array ordered_by{db_order_term{db_expr::column("score"), order_direction::desc}};
    const auto ordered = pg_expr::within_group(db_expr::aggregate("percentile_cont", {db_expr::value(0.5)}), ordered_by);
    const auto branches = std::array{db_case_branch{db_expr::binary(left, op_type::greater, db_expr::value(0)), db_expr::value("positive")}};
    const std::array<db_selection, 10> projections{
        db_expr::coalesce({db_expr::null(), left}),
        db_expr::null_if(left, right),
        db_expr::greatest({left, right}),
        db_expr::least({left, right}),
        db_expr(db_tuple{left, right}),
        db_expr::case_when(branches, db_expr::value("zero")),
        ordered,
        db_expr::column("created_at").extract(db_date_part::year),
        pg_expr::subscript(db_expr::column("tags"), db_expr::value(1)),
        db_expr::column("name").collate("C"),
    };
    query.select(projections).from("metrics");

    const auto statement = query.compile();
    EXPECT_EQ(statement.sql(), "SELECT COALESCE(NULL, \"left\"), NULLIF(\"left\", \"right\"), GREATEST(\"left\", \"right\"), LEAST(\"left\", \"right\"), ROW(\"left\", \"right\"), CASE WHEN (\"left\" > $1) THEN $2 ELSE $3 END, \"percentile_cont\"($4) WITHIN GROUP (ORDER BY \"score\" DESC), EXTRACT(YEAR FROM \"created_at\"), (\"tags\")[$5], (\"name\" COLLATE \"C\") FROM \"metrics\"");
    EXPECT_EQ(statement.params().size(), std::size_t{5});

    db_query maria_array;
    maria_array.select(pg_expr::array({db_expr::value(1)})).from("metrics");
    EXPECT_TRUE(testing::throws_on([&] {
        (void)maria_array.compile(db_driver::mariadb);
    }));

    db_query maria_within_group;
    const auto aggregate = db_expr::aggregate("percentile_cont", {db_expr::value(0.5)});
    const std::array maria_order{db_order_term{db_expr::column("score"), order_direction::asc}};
    maria_within_group.select(pg_expr::within_group(aggregate, maria_order)).from("metrics");
    EXPECT_TRUE(testing::throws_on([&] {
        (void)maria_within_group.compile(db_driver::mariadb);
    }));

    EXPECT_TRUE(testing::throws_on([] {
        (void)db_query::render_expression(db_expr::coalesce({}), db_driver::postgresql);
    }));
    EXPECT_TRUE(testing::throws_on([] {
        (void)db_query::render_expression(db_expr::greatest({}), db_driver::postgresql);
    }));
    EXPECT_TRUE(testing::throws_on([] {
        (void)db_query::render_expression(db_expr::least({}), db_driver::postgresql);
    }));
    EXPECT_TRUE(testing::throws_on([&] {
        (void)pg_expr::render(pg_expr::within_group(left, {}));
    }));
    EXPECT_TRUE(testing::throws_on([] {
        db_query empty_tuple;
        empty_tuple.select(db_expr(db_tuple{})).from("metrics");
        (void)empty_tuple.compile(db_driver::postgresql);
    }));
}
#endif

TEST(Ruvia, db_query_native_functions_and_identifier_quoting_are_dialect_safe) {
    db_query query;
    const auto amount = db_expr::table_column("s", "amount");
    const auto name = db_expr::table_column("s", "name");
    const auto count = db_expr::aggregate("count", {db_expr::star()});
    const auto sum = db_expr::aggregate("sum", {amount});
    const db_order_term window_order[]{{db_expr::table_column("s", "id"), order_direction::asc}};
    const auto row_number = db_expr::call("row_number").over({.order_by_ = window_order});
    const auto scalar = db_expr::call("lower", {name});
    query.select({count, sum, row_number, scalar}).from("sales", "s");

    const auto postgres = query.compile(db_driver::postgresql);
    EXPECT_EQ(postgres.sql(), "SELECT \"count\"(*), \"sum\"(\"s\".\"amount\"), \"row_number\"() OVER (ORDER BY \"s\".\"id\" ASC), \"lower\"(\"s\".\"name\") FROM \"sales\" AS \"s\"");

    const auto maria = query.compile(db_driver::mariadb);
    EXPECT_TRUE(maria.sql().find("count(*)") != std::string_view::npos);
    EXPECT_TRUE(maria.sql().find("sum(`s`.`amount`)") != std::string_view::npos);
    EXPECT_TRUE(maria.sql().find("row_number() OVER (ORDER BY `s`.`id` ASC)") != std::string_view::npos);
    EXPECT_TRUE(maria.sql().find("lower(`s`.`name`)") != std::string_view::npos);
    EXPECT_TRUE(maria.sql().find("`count`") == std::string_view::npos);

    db_query identifiers;
    const auto dangerous_column = db_expr::table_column("tenant.schema", "name\"; DROP TABLE users --");
    const auto dangerous_function = db_expr::call("pkg.weird\"function", {dangerous_column});
    const auto special_function = db_expr::call("weird`fn--", {dangerous_column});
    identifiers.select({dangerous_function, special_function}).from("tenant.schema", "s");
    const auto safe_postgres = identifiers.compile(db_driver::postgresql);
    EXPECT_TRUE(safe_postgres.sql().find("\"tenant\".\"schema\".\"name\"\"; DROP TABLE users --\"") != std::string_view::npos);
    EXPECT_TRUE(safe_postgres.sql().find("\"pkg\".\"weird\"\"function\"") != std::string_view::npos);
    const auto safe_maria = identifiers.compile(db_driver::mariadb);
    EXPECT_TRUE(safe_maria.sql().find("`tenant`.`schema`.`name\"; DROP TABLE users --`") != std::string_view::npos);
    EXPECT_TRUE(safe_maria.sql().find("`pkg`.`weird\"function`") != std::string_view::npos);
    EXPECT_TRUE(safe_maria.sql().find("`weird``fn--`") != std::string_view::npos);
    EXPECT_TRUE(testing::throws_on([] {
        db_query invalid;
        invalid.select(db_expr::column(std::string_view("bad\0name", 8)));
    }));

    const std::string overlong(65, 'x');
    db_query overlong_query;
    overlong_query.select(db_expr::call(overlong)).from("events");
    EXPECT_TRUE(testing::throws_on([&] {
        (void)overlong_query.compile(db_driver::postgresql);
    }));
    EXPECT_TRUE(testing::throws_on([&] {
        (void)overlong_query.compile(db_driver::mariadb);
    }));

    // MariaDB counts characters, PostgreSQL counts bytes: 64 two-byte "é"
    // fit MariaDB but not PostgreSQL's 63 bytes.
    std::string accented{};
    for (int i = 0; i < 64; ++i) {
        accented += "\xC3\xA9";
    }
    db_query accented_query;
    accented_query.select(db_expr::call(accented)).from("events");
    const auto accented_statement = accented_query.compile(db_driver::mariadb);
    EXPECT_TRUE(accented_statement.sql().find(accented) != std::string_view::npos);
    EXPECT_TRUE(testing::throws_on([&] {
        (void)accented_query.compile(db_driver::postgresql);
    }));
    db_query too_many_characters;
    too_many_characters.select(db_expr::call(accented + "x")).from("events");
    EXPECT_TRUE(testing::throws_on([&] {
        (void)too_many_characters.compile(db_driver::mariadb);
    }));
    db_query ill_formed;
    ill_formed.select(db_expr::call("bad\xC3name")).from("events");
    EXPECT_TRUE(testing::throws_on([&] {
        (void)ill_formed.compile(db_driver::mariadb);
    }));
}

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_query_dml_sources_distinct_and_query_joins_compile) {
    db_query source;
    source.select({db_expr::table_column("s", "id"), db_expr::table_column("s", "name")}).from("source", "s");

    db_query insert;
    insert.insert_into("archive", {"id", "name"}).insert_from(source).returning({db_expr::column("id")});
    const auto inserted = insert.compile(db_driver::postgresql);
    EXPECT_EQ(inserted.sql(), "INSERT INTO \"archive\" (\"id\", \"name\") SELECT \"s\".\"id\", \"s\".\"name\" FROM \"source\" AS \"s\" RETURNING \"id\"");

    pg_query update;
    update.update("target", "t").set("name", db_expr::value("changed"));
    update.update_from("source", "s").where(db_expr::binary(db_expr::table_column("t", "id"), op_type::equal, db_expr::table_column("s", "id")));
    const auto updated = update.compile();
    EXPECT_EQ(updated.sql(), "UPDATE \"target\" AS \"t\" SET \"name\" = $1 FROM \"source\" AS \"s\" WHERE (\"t\".\"id\" = \"s\".\"id\")");

    pg_query removed;
    removed.delete_from("target", "t").delete_using("source", "s");
    removed.where(db_expr::binary(db_expr::table_column("t", "id"), op_type::equal, db_expr::table_column("s", "id")));
    const auto deleted = removed.compile();
    EXPECT_EQ(deleted.sql(), "DELETE FROM \"target\" AS \"t\" USING \"source\" AS \"s\" WHERE (\"t\".\"id\" = \"s\".\"id\")");

    pg_query distinct;
    distinct.select({db_expr::column("account_id"), db_expr::column("id")}).distinct_on({db_expr::column("account_id")}).from("events");
    const auto distinct_statement = distinct.compile();
    EXPECT_EQ(distinct_statement.sql(), "SELECT DISTINCT ON (\"account_id\") \"account_id\", \"id\" FROM \"events\"");
    EXPECT_TRUE(testing::throws_on([&] {
        (void)distinct.query().compile(db_driver::mariadb);
    }));

    db_query joined;
    joined.select(db_selection::star("base")).from("base", "base");
    const auto join_on = db_expr::binary(db_expr::table_column("base", "id"), op_type::equal, db_expr::table_column("derived", "id"));
    joined.join(db_join_type::left, source, "derived", join_on);
    const std::array<std::string_view, 1> using_columns{"id"};
    joined.join_using(db_join_type::inner, "same_ids", "same_ids", using_columns);
    const auto joined_statement = joined.compile(db_driver::postgresql);
    EXPECT_EQ(joined_statement.sql(), "SELECT \"base\".* FROM \"base\" AS \"base\" LEFT JOIN (SELECT \"s\".\"id\", \"s\".\"name\" FROM \"source\" AS \"s\") AS \"derived\" ON (\"base\".\"id\" = \"derived\".\"id\") INNER JOIN \"same_ids\" AS \"same_ids\" USING (\"id\")");

    pg_query function_source;
    const auto function = db_expr::call("jsonb_each", {db_expr::column("payload")});
    const pg_source_column function_columns[]{{.name_ = "key"}, {.name_ = "value"}};
    function_source.select(db_selection::star("kv")).from_function(function, "kv", {.lateral_ = true, .with_ordinality_ = true, .columns_ = function_columns});
    const auto function_statement = function_source.compile();
    EXPECT_TRUE(function_statement.sql().find("FROM LATERAL \"jsonb_each\"(\"payload\") WITH ORDINALITY AS \"kv\" (\"key\", \"value\")") != std::string_view::npos);
}
#endif

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_query_distinct_on_matches_bound_order_expressions_and_output_aliases) {
    const auto id = db_expr::column("id");
    const auto account = db_expr::column("account_id");
    const auto bucket = [&] {
        return db_expr::binary(account, op_type::divide, db_expr::value(10));
    };
    const std::array orders{
        std::pair{bucket(), "(\"account_id\" / $1)"},
        std::pair{db_expr::column("bucket"), "\"bucket\""},
    };
    const auto other_bucket = db_expr::binary(account, op_type::divide, db_expr::value(20));
    const auto unsigned_bucket = db_expr::binary(account, op_type::divide, db_expr::value(std::uint64_t{10}));
    for (const auto& [order_key, ordering] : orders) {
        pg_query query;
        query.select({bucket().as("bucket"), other_bucket.as("other"), unsigned_bucket.as("unsigned_bucket"), id}).from("events").distinct_on({bucket()});
        query.where(id > 4).order_by(order_key).add_order_by(id, order_direction::desc).limit(3).offset(1);
        const auto statement = query.compile();
        EXPECT_EQ(statement.sql(), std::string("SELECT DISTINCT ON ((\"account_id\" / $1)) (\"account_id\" / $1) AS \"bucket\", (\"account_id\" / $2) AS \"other\", (\"account_id\" / $3) AS \"unsigned_bucket\", \"id\" FROM \"events\" WHERE (\"id\" > $4) ORDER BY ") + ordering + " ASC, \"id\" DESC LIMIT $5 OFFSET $6");
        const auto params = statement.params();
        ASSERT_EQ(params.size(), std::size_t{6});
        EXPECT_EQ(params[0].signed_value(), 10);
        EXPECT_EQ(params[1].signed_value(), 20);
        EXPECT_EQ(params[2].unsigned_value(), 10U);
        EXPECT_EQ(params[3].signed_value(), 4);
        EXPECT_EQ(params[4].signed_value(), 3);
        EXPECT_EQ(params[5].signed_value(), 1);
    }
}
#endif

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_query_distinct_on_preserves_signed_zero_in_other_projections) {
    const auto angle = [](double zero) {
        return db_expr::call("atan2", {db_expr::value(zero).cast(db_data_type::double_), db_expr::value(-1).cast(db_data_type::double_)});
    };
    pg_query query;
    query.select({angle(0.0).as("angle"), angle(-0.0).as("other")}).distinct_on({angle(0.0)}).order_by(db_expr::column("angle"));
    const auto statement = query.compile();
    const auto params = statement.params();
    ASSERT_EQ(params.size(), std::size_t{4});
    EXPECT_FALSE(std::signbit(params[0].double_value()));
    EXPECT_TRUE(std::signbit(params[2].double_value()));
}
#endif

TEST(Ruvia, db_query_bulk_upsert_conditions_and_returning) {
    db_query query;
    const std::array<std::string_view, 2> columns{"id", "revision"};
    query.insert_into("device", columns, "d");
    const std::array first{db_expr::value(db_value(7)), db_expr::value(db_value(2))};
    const std::array second{db_expr::value(db_value(8)), db_expr::default_value()};
    query.values(first).values(second);
    const auto revision = db_expr::table_column("excluded", "revision");
    const borrowed_text conflict_columns[]{"id"};
    const db_assignment updates[]{{"revision", revision}};
    query.on_conflict({.conflict_target_ = conflict_columns, .update_set_ = updates, .update_where_ = revision > db_expr::table_column("d", "revision")});
    const std::array<db_selection, 1> returned{db_expr::column("id")};
    query.returning(returned);
    const auto statement = query.compile(db_driver::postgresql);
    EXPECT_EQ(statement.sql(), "INSERT INTO \"device\" AS \"d\" (\"id\", \"revision\") VALUES ($1, $2), ($3, DEFAULT) ON CONFLICT (\"id\") DO UPDATE SET \"revision\" = \"excluded\".\"revision\" WHERE (\"excluded\".\"revision\" > \"d\".\"revision\") RETURNING \"id\"");
    EXPECT_TRUE(statement.returns_rows());
    EXPECT_EQ(statement.params().size(), std::size_t{3});
}

TEST(Ruvia, db_query_mariadb_returning_on_insert_and_delete_but_not_update) {
    db_query upsert;
    const std::array<std::string_view, 2> columns{"id", "revision"};
    upsert.insert_into("device", columns);
    const std::array row{db_expr::value(db_value(7)), db_expr::value(db_value(2))};
    upsert.values(row);
    const db_assignment updates[]{{"revision", db_expr::excluded("revision")}};
    upsert.on_conflict({.update_set_ = updates, .any_unique_key_ = true});
    const std::array<db_selection, 2> returned{db_expr::column("id"), db_expr::column("revision").as("rev")};
    upsert.returning(returned);
    const auto inserted = upsert.compile(db_driver::mariadb);
    EXPECT_EQ(inserted.sql(), "INSERT INTO `device` (`id`, `revision`) VALUES (?, ?) ON DUPLICATE KEY UPDATE `revision` = VALUES(`revision`) RETURNING `id`, `revision` AS `rev`");
    EXPECT_TRUE(inserted.returns_rows());

    db_query removed;
    removed.delete_from("device").where(db_expr::binary(db_expr::column("id"), op_type::equal, db_expr::value(db_value(7))));
    const std::array<db_selection, 1> removed_columns{db_expr::column("id")};
    removed.returning(removed_columns);
    const auto deleted = removed.compile(db_driver::mariadb);
    EXPECT_EQ(deleted.sql(), "DELETE FROM `device` WHERE (`id` = ?) RETURNING `id`");

    db_query updated;
    updated.update("device").set("revision", db_expr::value(db_value(3)));
    const std::array<db_selection, 1> updated_columns{db_expr::column("id")};
    updated.returning(updated_columns);
    const auto updated_postgres = updated.compile(db_driver::postgresql);
    EXPECT_TRUE(updated_postgres.returns_rows());
    EXPECT_TRUE(testing::throws_on([&] {
        (void)updated.compile(db_driver::mariadb);
    }));
}

TEST(Ruvia, db_query_set_operations_preserve_grouping_and_nested_limits) {
    db_query first, second, third;
    first.select(db_expr::value(db_value(1)));
    second.select(db_expr::value(db_value(2))).limit(1);
    third.select(db_expr::value(db_value(3)));
    first.combine(db_set_operation::union_all, second).combine(db_set_operation::intersect, third).limit(4);
    const auto statement = first.compile(db_driver::postgresql);
    EXPECT_EQ(statement.sql(), "((SELECT $1) UNION ALL (SELECT $2 LIMIT $3)) INTERSECT (SELECT $4) LIMIT $5");
    EXPECT_EQ(statement.params().size(), std::size_t{5});
}

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_query_mariadb_uses_its_own_placeholders_and_null_ordering) {
    db_query query;
    const auto name = db_expr::column("name");
    query.select(db_expr::binary(name, op_type::concat, db_expr::value(db_value("suffix")))).from("user");
    query.order_by(name, order_direction::asc, db_nulls_order::last).offset(2);
    const auto statement = query.compile(db_driver::mariadb);
    EXPECT_EQ(statement.sql(), "SELECT CONCAT(`name`, ?) FROM `user` ORDER BY (`name` IS NULL) ASC, `name` ASC LIMIT 18446744073709551615 OFFSET ?");
    query.where(pg_expr::binary(name, pg_binary_operator::i_like, db_expr::value(db_value("needle"))));
    EXPECT_TRUE(testing::throws_on([&] {
        (void)query.compile(db_driver::mariadb);
    }));
}
#endif

TEST(Ruvia, db_query_copies_foreign_expressions_and_rejects_incompatible_clauses) {
    db_query first, second;
    const auto foreign = db_expr::column("id").expression(first);
    EXPECT_FALSE(testing::throws_on([&] {
        second.where(foreign);
    }));
    second.insert_into("device");
    EXPECT_TRUE(testing::throws_on([&] {
        (void)second.compile(db_driver::postgresql);
    }));
    db_query invalid_join;
    invalid_join.from("one").join(db_join_type::left, "two");
    EXPECT_TRUE(testing::throws_on([&] {
        (void)invalid_join.compile(db_driver::postgresql);
    }));
}

TEST(Ruvia, db_query_data_modifications_require_top_level_or_cte_placement) {
    db_query removed;
    removed.delete_from("device").returning({db_expr::column("id")});
    db_query query;
    EXPECT_TRUE(testing::throws_on([&] {
        (void)db_expr::subquery(removed);
    }));
    EXPECT_TRUE(testing::throws_on([&] {
        query.from(removed, "removed");
    }));
    EXPECT_TRUE(testing::throws_on([&] {
        query.join(db_join_type::cross, removed, "removed");
    }));
    db_query insert;
    insert.insert_into("archive", {"id"});
    EXPECT_TRUE(testing::throws_on([&] {
        insert.insert_from(removed);
    }));
    query.with("removed", removed).from("removed");
    EXPECT_EQ(query.compile(db_driver::postgresql).returns_rows(), true);
    db_query nested;
    EXPECT_TRUE(testing::throws_on([&] {
        nested.from(query, "nested");
    }));
    nested.with("nested", query).from("nested");
    EXPECT_TRUE(testing::throws_on([&] {
        (void)nested.compile(db_driver::postgresql);
    }));
}

TEST(Ruvia, db_query_set_operands_cannot_hide_write_ctes_from_subquery_admission) {
    db_query removed;
    removed.delete_from("device").returning({db_expr::column("id")});
    db_query branch;
    branch.select(db_expr::value(1)).with("removed", removed);
    db_query combined;
    combined.select(db_expr::value(0)).combine(db_set_operation::union_all, branch);
    EXPECT_TRUE(combined.has_writes());
    EXPECT_TRUE(combined.clone().has_writes());
    db_query moved(std::move(combined));
    EXPECT_TRUE(moved.has_writes());
    for (unsigned operation = 0; operation != 4; ++operation) {
        db_query outer;
        outer.select(db_expr::value(7)).from("retained");
        bool rejected = false;
        try {
            switch (operation) {
                case 0:
                    outer.from(moved, "hidden");
                    break;
                case 1:
                    (void)db_expr::subquery(moved);
                    break;
                case 2:
                    outer.join(db_join_type::cross, moved, "hidden");
                    break;
                case 3: {
                    db_query insert;
                    insert.insert_into("archive", {"id"}).insert_from(moved);
                    break;
                }
            }
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
        EXPECT_TRUE(rejected);
        if (operation != 3) {
            EXPECT_TRUE(!outer.has_writes());
            const auto statement = outer.compile(db_driver::postgresql, db_parameter_mode::literal);
            EXPECT_EQ(statement.sql(), "SELECT 7 FROM \"retained\"");
        }
    }
}

TEST(Ruvia, db_predicate_composes_typed_fields_and_literal_parameters) {
    std::string name(150, 'a');
    auto condition = (entity_type::column<"id">() >= 7) && (entity_type::column<"name">() == name);
    name.assign(150, 'z');
    db_query query;
    query.from("device").where(condition.expression(query));
    const auto statement = query.compile(db_driver::postgresql);
    EXPECT_EQ(statement.sql(), "SELECT * FROM \"device\" WHERE ((\"device\".\"id\" >= $1) AND (\"device\".\"name\" = $2))");
}

RUVIA_DB_ENTITY(tagged_type, "tagged", db_column<"id", std::int64_t>, db_column<"tags", std::vector<std::string>>);
RUVIA_DB_ENTITY(uuids_type, "uuid_tags", db_column<"tags", std::vector<std::string>, db_column_options{.data_type_ = db_data_type::uuid}>);
RUVIA_DB_ENTITY(codes_type, "codes", db_column<"values", std::vector<std::string>, db_column_options{.data_type_ = db_data_type::varchar, .length_ = 32}>);

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_predicate_between_and_array_operators_bind_owned_typed_values) {
    std::array<std::string, 2> input{std::string(200, 'a'), std::string("zone-b")};
    auto condition = tagged_type::column<"id">().between(3, 8) && pg_column(tagged_type::column<"tags">()).array_contains(std::span<const std::string>(input));
    input[0].assign(200, 'z');
    db_query query;
    query.from("tagged").where(condition.expression(query));
    const auto statement = query.compile(db_driver::postgresql);
    EXPECT_EQ(statement.sql(), "SELECT * FROM \"tagged\" WHERE ((\"tagged\".\"id\" BETWEEN $1 AND $2) AND (\"tagged\".\"tags\" @> CAST(ARRAY[$3, $4] AS TEXT[])))");
    EXPECT_TRUE(testing::throws_on([&] {
        (void)query.compile(db_driver::mariadb);
    }));

    db_query contained;
    auto subset = pg_column(tagged_type::column<"tags">()).array_contained_by({});
    contained.from("tagged").where(subset.expression(contained));
    const auto empty = contained.compile(db_driver::postgresql);
    EXPECT_EQ(empty.sql(), "SELECT * FROM \"tagged\" WHERE (\"tagged\".\"tags\" <@ CAST(ARRAY[] AS TEXT[]))");
    EXPECT_TRUE(empty.params().empty());

    db_query overlap;
    auto any = pg_column(uuids_type::column<"tags">()).array_overlap({"12345678-1234-1234-1234-123456789abc"});
    overlap.from("uuid_tags").where(any.expression(overlap));
    const auto typed = overlap.compile(db_driver::postgresql);
    EXPECT_EQ(typed.sql(), "SELECT * FROM \"uuid_tags\" WHERE (\"uuid_tags\".\"tags\" && CAST(ARRAY[$1] AS UUID[]))");
    db_query codes;
    auto code = pg_column(codes_type::column<"values">()).array_contains({"zone-a"});
    codes.from("codes").where(code.expression(codes));
    const auto sized = codes.compile(db_driver::postgresql);
    EXPECT_TRUE(sized.sql().find("AS VARCHAR(32)[]") != std::string_view::npos);
}
#endif

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_query_binary_operator_families_cover_postgresql_and_mariadb_dialects) {
    struct binary_case final {
        op_type op_;
        std::string_view postgres_token_;
        std::string_view maria_token_;
        bool list_right_{false};
    };
    const std::array common{
        binary_case{op_type::equal, " = ", " = "},
        binary_case{op_type::concat, " || ", "CONCAT("},
        binary_case{op_type::in, " IN ", " IN ", true},
        binary_case{op_type::is_distinct_from, " IS DISTINCT FROM ", "<=>"},
        binary_case{op_type::bit_xor, " # ", " ^ "},
    };
    for (const auto& item : common) {
        db_query query;
        const auto lhs = db_expr::column("lhs");
        const auto rhs = item.list_right_ ? db_expr::list({db_expr::value(1), db_expr::value(2)}) : db_expr::column("rhs");
        query.select(db_expr::binary(lhs, item.op_, rhs)).from("cq_operator_matrix");
        const auto postgres = query.compile(db_driver::postgresql);
        EXPECT_TRUE(postgres.sql().find(item.postgres_token_) != std::string_view::npos);
        const auto maria = query.compile(db_driver::mariadb);
        EXPECT_TRUE(maria.sql().find(item.maria_token_) != std::string_view::npos);
    }

    struct postgres_only_case final {
        pg_binary_operator op_;
        std::string_view token_;
    };
    const std::array postgres_only{
        postgres_only_case{pg_binary_operator::i_like, " ILIKE "},
        postgres_only_case{pg_binary_operator::json_get, " -> "},
        postgres_only_case{pg_binary_operator::array_contains, " @> "},
        postgres_only_case{pg_binary_operator::regex, " ~ "},
        postgres_only_case{pg_binary_operator::inet_contains, " >> "},
    };
    for (const auto& item : postgres_only) {
        db_query query;
        query.select(pg_expr::binary(db_expr::column("lhs"), item.op_, db_expr::column("rhs"))).from("cq_operator_matrix");
        const auto postgres = query.compile(db_driver::postgresql);
        EXPECT_TRUE(postgres.sql().find(item.token_) != std::string_view::npos);
        EXPECT_TRUE(testing::throws_on([&] {
            (void)query.compile(db_driver::mariadb);
        }));
    }

    db_query invalid_in;
    invalid_in.select(db_expr::binary(db_expr::column("id"), op_type::in, db_expr::value(1))).from("cq_operator_matrix");
    EXPECT_TRUE(testing::throws_on([&] {
        (void)invalid_in.compile(db_driver::postgresql);
    }));
}
#endif

TEST(Ruvia, db_query_unary_operators_and_parameter_modes_cover_all_semantics) {
    struct unary_case final {
        db_unary_operator op_;
        std::string_view token_;
    };
    const std::array cases{
        unary_case{db_unary_operator::not_, "NOT"},
        unary_case{db_unary_operator::is_null, "IS NULL"},
        unary_case{db_unary_operator::is_true, "IS TRUE"},
    };
    for (const auto& item : cases) {
        db_query query;
        query.select(db_expr::unary(item.op_, db_expr::column("value"))).from("cq_unary_matrix");
        const auto postgres = query.compile(db_driver::postgresql);
        EXPECT_TRUE(postgres.sql().find(item.token_) != std::string_view::npos);
        const auto maria = query.compile(db_driver::mariadb);
        EXPECT_TRUE(maria.sql().find(item.token_) != std::string_view::npos);
    }

    db_query literal;
    const auto literal_value = db_expr::value(db_value("O'Reilly"));
    literal.select(literal_value).from("cq_unary_matrix");
    const auto bound = literal.compile(db_driver::postgresql, db_parameter_mode::bound);
    EXPECT_EQ(bound.params().size(), std::size_t{1});
    const auto rendered = literal.compile(db_driver::postgresql, db_parameter_mode::literal);
    EXPECT_EQ(rendered.params().size(), std::size_t{0});
    EXPECT_TRUE(rendered.sql().find("E'O''Reilly'") != std::string_view::npos);
    const auto maria_rendered = literal.compile(db_driver::mariadb, db_parameter_mode::literal);
    EXPECT_TRUE(maria_rendered.sql().find("CONVERT(X'4f275265696c6c79' USING utf8mb4)") != std::string_view::npos);
    EXPECT_EQ(db_query::render_expression(literal_value, db_driver::postgresql), "E'O''Reilly'");

    EXPECT_TRUE(testing::throws_on([] {
        (void)db_query::render_expression(db_expr::unary(db_unary_operator::not_, {}), db_driver::postgresql);
    }));
    EXPECT_TRUE(testing::throws_on([] {
        (void)db_query::render_expression(db_expr::binary({}, op_type::equal, db_expr::value(1)), db_driver::postgresql);
    }));
}

TEST(Ruvia, db_query_unary_minus_and_bit_not_keep_negative_literals_out_of_comments) {
    const auto negated = db_expr::unary(db_unary_operator::negate, db_expr::value(-5));
    const auto inverted = db_expr::unary(db_unary_operator::bit_not, db_expr::value(-5));
    for (const auto driver : {db_driver::postgresql, db_driver::mariadb}) {
        const auto negated_sql = db_query::render_expression(negated, driver);
        EXPECT_EQ(negated_sql, "(- -5)");
        EXPECT_TRUE(negated_sql.find("--") == std::string_view::npos);
        EXPECT_EQ(db_query::render_expression(inverted, driver), driver == db_driver::postgresql ? "(~ (-5)::int8)" : "(~ -5)");
    }
}

RUVIA_DB_ENTITY(cq_device_type, "cq_device", db_column<"id", std::int64_t>, db_column<"name", std::string>, db_column<"tags", std::vector<std::string>>);

TEST(Ruvia, db_query_escapes_literal_like_pattern_before_binding) {
    const auto pattern = "%" + escape_like_pattern(R"(A%_\O'Reilly)") + "%";
    for (const auto driver : {db_driver::postgresql, db_driver::mariadb}) {
        db_query query;
        query.select(db_expr::column("name")).from("cq_device").where(cq_device_type::column<"name">().like(pattern));
        const auto statement = query.compile(driver);
        const auto params = statement.params();
        ASSERT_EQ(params.size(), std::size_t{1});
        EXPECT_EQ(params.front().text(), R"(%A\%\_\\O'Reilly%)");
    }
    EXPECT_TRUE(escape_like_pattern("").empty());
}

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_predicate_public_overloads_cover_comparisons_membership_nulls_and_aliases) {
    using tagged_type = cq_device_type;
    EXPECT_EQ(tagged_type::column<"id">().name(), std::string_view("id"));

    const auto compile = [](db_predicate predicate, db_driver driver) {
        db_query query;
        query.from("cq_device", "d").where(predicate.expression(query, "cq_device", "d"));
        return query.compile(driver);
    };
    const auto check_comparison = [&](db_predicate predicate, std::string_view token) {
        const auto statement = compile(std::move(predicate), db_driver::postgresql);
        EXPECT_TRUE(statement.sql().find(token) != std::string_view::npos);
        EXPECT_TRUE(statement.sql().find("\"d\".\"id\"") != std::string_view::npos);
    };
    check_comparison(tagged_type::column<"id">() == 1, " = ");
    check_comparison(tagged_type::column<"id">() != 1, " <> ");
    check_comparison(tagged_type::column<"id">() < 1, " < ");
    check_comparison(tagged_type::column<"id">() <= 1, " <= ");
    check_comparison(tagged_type::column<"id">() > 1, " > ");
    check_comparison(tagged_type::column<"id">() >= 1, " >= ");

    const auto like = compile(tagged_type::column<"name">().like("A%"), db_driver::postgresql);
    EXPECT_TRUE(like.sql().find(" LIKE ") != std::string_view::npos);
    const auto ilike = compile(pg_column(tagged_type::column<"name">()).ilike("a%"), db_driver::postgresql);
    EXPECT_TRUE(ilike.sql().find(" ILIKE ") != std::string_view::npos);
    EXPECT_TRUE(testing::throws_on([&] {
        (void)compile(pg_column(tagged_type::column<"name">()).ilike("a%"), db_driver::mariadb);
    }));
    EXPECT_TRUE(compile_sql([&] {
        return compile(tagged_type::column<"id">().is_null(), db_driver::postgresql);
    }).find(" IS NULL") != std::string_view::npos);
    EXPECT_TRUE(compile_sql([&] {
        return compile(tagged_type::column<"id">().is_not_null(), db_driver::postgresql);
    }).find(" IS NOT NULL") != std::string_view::npos);

    const std::array ids{1, 2, 3};
    const auto in_span = compile(tagged_type::column<"id">().in(std::span<const int>(ids)), db_driver::postgresql);
    EXPECT_TRUE(in_span.sql().find(" IN ($1, $2, $3)") != std::string_view::npos);
    const auto in_list = compile(tagged_type::column<"id">().in({4, 5}), db_driver::postgresql);
    EXPECT_TRUE(in_list.sql().find(" IN ($1, $2)") != std::string_view::npos);
    const std::span<const int> no_ids;
    const auto empty_in = compile(tagged_type::column<"id">().in(no_ids), db_driver::postgresql);
    EXPECT_TRUE(empty_in.sql().find("FALSE") != std::string_view::npos);

    const auto between = compile(tagged_type::column<"id">().between(2, 8), db_driver::postgresql);
    EXPECT_TRUE(between.sql().find(" BETWEEN ") != std::string_view::npos);
    const std::array<std::string_view, 2> tag_values{"one", "two"};
    const auto contains = compile(pg_column(tagged_type::column<"tags">()).array_contains(std::span<const std::string_view>(tag_values)), db_driver::postgresql);
    EXPECT_TRUE(contains.sql().find(" @> CAST(ARRAY[$1, $2]") != std::string_view::npos);
    const auto contained = compile(pg_column(tagged_type::column<"tags">()).array_contained_by({"one", "two"}), db_driver::postgresql);
    EXPECT_TRUE(contained.sql().find(" <@ CAST(ARRAY[$1, $2]") != std::string_view::npos);
    const auto overlap = compile(pg_column(tagged_type::column<"tags">()).array_overlap({"two"}), db_driver::postgresql);
    EXPECT_TRUE(overlap.sql().find(" && CAST(ARRAY[$1]") != std::string_view::npos);
    EXPECT_TRUE(testing::throws_on([&] {
        (void)compile(pg_column(tagged_type::column<"tags">()).array_contains({"one"}), db_driver::mariadb);
    }));

    auto combined = (tagged_type::column<"id">() == 1) || !(tagged_type::column<"name">().like("%x%"));
    const auto combined_statement = compile(std::move(combined), db_driver::postgresql);
    EXPECT_TRUE(combined_statement.sql().find(" OR ") != std::string_view::npos);
    EXPECT_TRUE(combined_statement.sql().find("NOT") != std::string_view::npos);

    db_predicate empty;
    db_query query;
    EXPECT_TRUE(empty.empty());
    EXPECT_TRUE(empty.expression(query).empty());
    db_predicate owned = tagged_type::column<"id">() == 1;
    EXPECT_TRUE(!owned.empty());
    db_predicate moved = std::move(owned);
    EXPECT_TRUE(owned.empty());
    EXPECT_TRUE(owned.expression(query).empty());
    db_predicate reassigned;
    reassigned = std::move(moved);
    EXPECT_TRUE(moved.empty());
    EXPECT_TRUE(moved.expression(query).empty());
    EXPECT_TRUE(!reassigned.empty());
    db_predicate empty_and;
    db_predicate empty_or;
    EXPECT_TRUE(testing::throws_on([&] {
        (void)(std::move(empty_and) && (tagged_type::column<"id">() == 1));
    }));
    EXPECT_TRUE(testing::throws_on([&] {
        (void)(std::move(empty_or) || (tagged_type::column<"id">() == 1));
    }));
    EXPECT_TRUE(testing::throws_on([&] {
        (void)!std::move(empty);
    }));
}
#endif

TEST(Ruvia, db_predicate_moves_keep_expression_with_its_owner) {
    {
        auto source = entity_type::column<"name">() == std::string(200, 'x');
        auto destination = entity_type::column<"id">() == 9;
        {
            db_predicate moved(std::move(source));
            destination = std::move(moved);
            EXPECT_TRUE(moved.empty());
        }
        {
            db_query query;
            query.from("device").where(destination.expression(query));
            const auto statement = query.compile(db_driver::postgresql);
            EXPECT_EQ(statement.sql(), "SELECT * FROM \"device\" WHERE (\"device\".\"name\" = $1)");
            EXPECT_EQ(statement.params().size(), std::size_t{1});
        }
        destination = db_predicate{};
        db_query query;
        EXPECT_TRUE(source.empty());
        EXPECT_TRUE(source.expression(query).empty());
        EXPECT_TRUE(testing::throws_on([&] {
            (void)!std::move(source);
        }));
        source = entity_type::column<"id">() == 1;
        query.from("device").where(source.expression(query));
        const auto statement = query.compile(db_driver::postgresql);
        EXPECT_EQ(statement.sql(), "SELECT * FROM \"device\" WHERE (\"device\".\"id\" = $1)");
    }
}

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_query_clause_source_and_join_methods_cover_state_and_dialect_rules) {
    db_query query;
    const auto id = db_expr::table_column("e", "id");
    const auto kind = db_expr::table_column("e", "kind");
    query.select(db_selection::star("e")).add_select(db_expr::table_column("e", "id").as("selected_id")).from("cq_events", "e").where(db_expr::binary(id, op_type::greater, db_expr::value(0))).and_where(db_expr::binary(kind, op_type::not_equal, db_expr::value("archived"))).or_where(db_expr::binary(id, op_type::equal, db_expr::value(99))).group_by({id}).add_group_by(kind).having(db_expr::binary(db_expr::aggregate("count", {db_expr::star()}), op_type::greater, db_expr::value(0))).and_having(db_expr::binary(kind, op_type::like, db_expr::value("%live%"))).order_by(id, order_direction::desc, db_nulls_order::first).add_order_by(kind, order_direction::asc, db_nulls_order::last).limit(10).offset(2).distinct();
    EXPECT_TRUE(query.has_where());
    EXPECT_TRUE(query.has_grouping());
    const auto statement = query.compile(db_driver::postgresql);
    EXPECT_TRUE(statement.sql().find("SELECT DISTINCT ") != std::string_view::npos);
    EXPECT_TRUE(statement.sql().find("GROUP BY \"e\".\"id\", \"e\".\"kind\"") != std::string_view::npos);
    EXPECT_TRUE(statement.sql().find("HAVING") != std::string_view::npos);
    EXPECT_TRUE(statement.sql().find("NULLS FIRST") != std::string_view::npos);
    EXPECT_TRUE(statement.sql().find("NULLS LAST") != std::string_view::npos);
    EXPECT_TRUE(statement.sql().find("LIMIT") != std::string_view::npos);
    EXPECT_TRUE(statement.sql().find("OFFSET") != std::string_view::npos);

    query.clear_order().limit(std::nullopt).offset(std::nullopt).distinct(db_set_quantifier::all);
    const auto cleared = query.compile(db_driver::postgresql);
    EXPECT_TRUE(cleared.sql().find(" ORDER BY ") == std::string_view::npos);
    EXPECT_TRUE(cleared.sql().find(" LIMIT ") == std::string_view::npos);
    EXPECT_TRUE(cleared.sql().find(" OFFSET ") == std::string_view::npos);
    EXPECT_TRUE(cleared.sql().find("DISTINCT") == std::string_view::npos);
    query.limit(7).offset(3);
    for (const auto invalid : {std::numeric_limits<std::int64_t>::min(), std::numeric_limits<std::int64_t>::min() + 5, std::int64_t{-1}}) {
        EXPECT_TRUE(testing::throws_on([&] {
            query.limit(invalid);
        }));
        EXPECT_TRUE(testing::throws_on([&] {
            query.offset(invalid);
        }));
    }
    const auto retained_pagination = query.compile(db_driver::postgresql);
    EXPECT_TRUE(retained_pagination.sql().find(" LIMIT $6 OFFSET $7") != std::string_view::npos);
    EXPECT_EQ(retained_pagination.params().size(), std::size_t{7});
    query.limit(std::nullopt).offset(std::nullopt);

    db_query derived;
    derived.select(db_expr::column("id")).from("cq_source");
    db_query source_options;
    const borrowed_text derived_columns[]{"id"};
    source_options.select(db_selection::star("d")).from(derived, "d", {.columns_ = derived_columns});
    const auto source_statement = source_options.compile(db_driver::postgresql);
    EXPECT_TRUE(source_statement.sql().find("FROM (SELECT \"id\" FROM \"cq_source\") AS \"d\" (\"id\")") != std::string_view::npos);
    const auto maria_source_statement = source_options.compile(db_driver::mariadb);
    EXPECT_TRUE(maria_source_statement.sql().find("FROM (SELECT `id` FROM `cq_source`) AS `d` (`id`)") != std::string_view::npos);

    pg_query record_source;
    const auto record_function = db_expr::call("jsonb_to_record", {db_expr::value(R"({"id":1})")});
    const pg_source_column record_columns[]{{.name_ = "id", .type_ = {.data_type_ = db_data_type::integer}}, {.name_ = "name", .type_ = {.data_type_ = db_data_type::varchar, .length_ = 8}}};
    record_source.select(db_selection::star("r")).from_function(record_function, "r", {.columns_ = record_columns});
    const auto record_statement = record_source.compile();
    EXPECT_TRUE(record_statement.sql().find("AS \"r\" (\"id\" INTEGER, \"name\" VARCHAR(8))") != std::string_view::npos);
    EXPECT_TRUE(testing::throws_on([&] {
        (void)record_source.query().compile(db_driver::mariadb);
    }));

    pg_query lateral;
    lateral.select(db_selection::star("d")).from(derived, "d", {.lateral_ = true});
    EXPECT_TRUE(compile_sql([&] {
        return lateral.compile();
    }).find("FROM LATERAL") != std::string_view::npos);
    EXPECT_TRUE(testing::throws_on([&] {
        (void)lateral.query().compile(db_driver::mariadb);
    }));
    pg_query bad_ordinality;
    bad_ordinality.select(db_selection::star("d")).from(derived, "d", {.with_ordinality_ = true});
    EXPECT_TRUE(testing::throws_on([&] {
        (void)bad_ordinality.compile();
    }));

    const std::array joins{
        std::pair{pg_join_type::left, std::string_view(" LEFT JOIN ")},
        std::pair{pg_join_type::full, std::string_view(" FULL JOIN ")},
    };
    for (const auto& [type, token] : joins) {
        pg_query joined;
        joined.select(db_selection::star("a")).from("cq_a", "a");
        const auto on = db_expr::binary(db_expr::table_column("a", "id"), op_type::equal, db_expr::table_column("b", "id"));
        joined.join(type, "cq_b", "b", on);
        const auto postgres = joined.compile();
        EXPECT_TRUE(postgres.sql().find(token) != std::string_view::npos);
        if (type == pg_join_type::full) {
            EXPECT_TRUE(testing::throws_on([&] {
                (void)joined.query().compile(db_driver::mariadb);
            }));
        } else {
            const auto maria = joined.query().compile(db_driver::mariadb);
            EXPECT_TRUE(maria.sql().find(token) != std::string_view::npos);
        }
    }
    db_query cross;
    cross.select(db_selection::star("a")).from("cq_a", "a").join(db_join_type::cross, "cq_b", "b");
    EXPECT_TRUE(compile_sql([&] {
        return cross.compile(db_driver::postgresql);
    }).find(" CROSS JOIN ") != std::string_view::npos);
    cross.join(db_join_type::cross, "cq_c", "c", db_expr::column("id"));
    EXPECT_TRUE(testing::throws_on([&] {
        (void)cross.compile(db_driver::postgresql);
    }));
}
#endif

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_query_dml_and_conflict_overloads_cover_postgresql_and_mariadb) {
    db_query insert;
    const std::array<std::string_view, 2> columns{"id", "name"};
    insert.insert_into("cq_devices", std::span<const std::string_view>(columns), "d");
    const std::array row{db_expr::value(1), db_expr::value("first")};
    insert.values(std::span<const db_expr>(row));
    const auto inserted = insert.compile(db_driver::postgresql);
    EXPECT_TRUE(inserted.sql().find("INSERT INTO \"cq_devices\" AS \"d\"") != std::string_view::npos);
    EXPECT_TRUE(!inserted.returns_rows());

    db_query defaults;
    defaults.insert_into("cq_devices");
    const auto default_pg = defaults.compile(db_driver::postgresql);
    EXPECT_TRUE(default_pg.sql().find("DEFAULT VALUES") != std::string_view::npos);
    EXPECT_TRUE(compile_sql([&] {
        return defaults.compile(db_driver::mariadb);
    }).find("() VALUES ()") != std::string_view::npos);

    db_query source;
    source.select({db_expr::column("id"), db_expr::column("name")}).from("cq_source");
    db_query insert_from;
    insert_from.insert_into("cq_devices", {"id", "name"}).insert_from(source);
    EXPECT_TRUE(compile_sql([&] {
        return insert_from.compile(db_driver::postgresql);
    }).find("SELECT \"id\", \"name\"") != std::string_view::npos);

    db_query do_nothing;
    do_nothing.insert_into("cq_devices", {"id", "name"}).values({db_expr::value(1), db_expr::value("x")});
    const borrowed_text conflict_columns[]{"id"};
    do_nothing.on_conflict({.conflict_target_ = conflict_columns, .do_nothing_ = true});
    EXPECT_TRUE(compile_sql([&] {
        return do_nothing.compile(db_driver::postgresql);
    }).find("ON CONFLICT (\"id\") DO NOTHING") != std::string_view::npos);

    db_query constraint;
    constraint.insert_into("cq_devices", {"id", "name"}).values({db_expr::value(1), db_expr::value("x")});
    constraint.on_conflict({.constraint_ = "cq_devices_pkey", .do_nothing_ = true});
    EXPECT_TRUE(compile_sql([&] {
        return constraint.compile(db_driver::postgresql);
    }).find("ON CONSTRAINT \"cq_devices_pkey\" DO NOTHING") != std::string_view::npos);

    db_query targeted;
    targeted.insert_into("cq_devices", {"id", "name"}).values({db_expr::value(1), db_expr::value("x")});
    const auto active = db_expr::column("active") == db_expr::value(true);
    const db_assignment targeted_updates[]{{"name", db_expr::excluded("name")}};
    targeted.on_conflict({.conflict_target_ = conflict_columns, .index_predicate_ = active, .update_set_ = targeted_updates, .update_where_ = db_expr::column("name") != db_expr::excluded("name")});
    const auto targeted_statement = targeted.compile(db_driver::postgresql);
    EXPECT_TRUE(targeted_statement.sql().find("ON CONFLICT (\"id\") WHERE (\"active\" = $3) DO UPDATE SET") != std::string_view::npos);
    EXPECT_TRUE(targeted_statement.sql().find("WHERE (\"name\" <> ") != std::string_view::npos);
    EXPECT_TRUE(targeted_statement.sql().find("excluded.\"name\")") != std::string_view::npos || targeted_statement.sql().find("\"excluded\".\"name\")") != std::string_view::npos);

    db_query maria_upsert;
    maria_upsert.insert_into("cq_devices", {"id", "name"}).values({db_expr::value(1), db_expr::value("x")});
    const db_assignment maria_updates[]{{"name", db_expr::excluded("name")}};
    maria_upsert.on_conflict({.update_set_ = maria_updates, .any_unique_key_ = true});
    const auto maria_statement = maria_upsert.compile(db_driver::mariadb);
    EXPECT_TRUE(maria_statement.sql().find("ON DUPLICATE KEY UPDATE \"name\"") == std::string_view::npos);
    EXPECT_TRUE(maria_statement.sql().find("ON DUPLICATE KEY UPDATE `name` = VALUES(`name`)") != std::string_view::npos);
    EXPECT_TRUE(testing::throws_on([&] {
        (void)maria_upsert.compile(db_driver::postgresql);
    }));
    db_query invalid_conflict;
    invalid_conflict.insert_into("cq_devices", {"id"}).values({db_expr::value(1)});
    invalid_conflict.on_conflict({.conflict_target_ = conflict_columns, .constraint_ = "other", .do_nothing_ = true});
    EXPECT_TRUE(testing::throws_on([&] {
        (void)invalid_conflict.compile(db_driver::postgresql);
    }));

    pg_query update;
    update.update("cq_devices", "d").set("name", db_expr::value("updated"));
    update.set("name", db_expr::value("updated-again"));
    db_query update_from;
    update_from.select(db_expr::column("id")).from("cq_source");
    update.update_from(update_from, "s").where(db_expr::binary(db_expr::table_column("d", "id"), op_type::equal, db_expr::table_column("s", "id")));
    EXPECT_TRUE(compile_sql([&] {
        return update.compile();
    }).find("FROM (SELECT \"id\" FROM \"cq_source\") AS \"s\"") != std::string_view::npos);

    pg_query remove;
    remove.delete_from("cq_devices", "d");
    db_query delete_source;
    delete_source.select(db_expr::column("id")).from("cq_source");
    remove.delete_using(delete_source, "s").where(db_expr::binary(db_expr::table_column("d", "id"), op_type::equal, db_expr::table_column("s", "id")));
    EXPECT_TRUE(compile_sql([&] {
        return remove.compile();
    }).find("USING (SELECT \"id\" FROM \"cq_source\") AS \"s\"") != std::string_view::npos);
    EXPECT_TRUE(testing::throws_on([&] {
        (void)remove.query().compile(db_driver::mariadb);
    }));

    db_query returning;
    returning.insert_into("cq_devices", {"id"}).values({db_expr::value(1)}).returning({db_expr::column("id")});
    const auto returning_statement = returning.compile(db_driver::postgresql);
    EXPECT_TRUE(returning_statement.returns_rows());
    const auto maria_returning = returning.compile(db_driver::mariadb);
    EXPECT_EQ(maria_returning.sql(), "INSERT INTO `cq_devices` (`id`) VALUES (?) RETURNING `id`");
}
#endif

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_query_lock_cte_and_set_operation_enumerations_cover_supported_and_rejected_paths) {
    struct lock_case final {
        pg_row_lock mode_;
        std::string_view postgres_token_;
        std::string_view maria_token_;
    };
    const std::array locks{
        lock_case{pg_row_lock::update, "FOR UPDATE", "FOR UPDATE"},
        lock_case{pg_row_lock::no_key_update, "FOR NO KEY UPDATE", {}},
        lock_case{pg_row_lock::share, "FOR SHARE", "LOCK IN SHARE MODE"},
    };
    for (const auto& item : locks) {
        pg_query query;
        query.select(db_selection::star("d")).from("cq_devices", "d").lock({.mode_ = item.mode_});
        const auto postgres = query.compile();
        EXPECT_TRUE(postgres.sql().find(item.postgres_token_) != std::string_view::npos);
        if (item.maria_token_.empty()) {
            EXPECT_TRUE(testing::throws_on([&] {
                (void)query.query().compile(db_driver::mariadb);
            }));
        } else {
            EXPECT_TRUE(compile_sql([&] {
                return query.query().compile(db_driver::mariadb);
            }).find(item.maria_token_) != std::string_view::npos);
        }
    }
    pg_query scoped_lock;
    const borrowed_text lock_tables[]{"d"};
    scoped_lock.select(db_selection::star("d")).from("cq_devices", "d").lock({.mode_ = pg_row_lock::update, .nowait_ = true, .tables_ = lock_tables});
    EXPECT_TRUE(compile_sql([&] {
        return scoped_lock.compile();
    }).find("FOR UPDATE OF \"d\" NOWAIT") != std::string_view::npos);
    db_query skip_locked;
    skip_locked.select(db_selection::star()).from("cq_devices").lock({.skip_locked_ = true});
    EXPECT_TRUE(compile_sql([&] {
        return skip_locked.compile(db_driver::postgresql);
    }).find("FOR UPDATE SKIP LOCKED") != std::string_view::npos);
    EXPECT_TRUE(compile_sql([&] {
        return skip_locked.compile(db_driver::mariadb);
    }).find("FOR UPDATE SKIP LOCKED") != std::string_view::npos);
    db_query cleared;
    cleared.select(db_selection::star()).from("cq_devices").lock({}).clear_lock();
    EXPECT_TRUE(compile_sql([&] {
        return cleared.compile(db_driver::postgresql);
    }).find(" FOR ") == std::string_view::npos);
    EXPECT_TRUE(testing::throws_on([&] {
        cleared.lock({.nowait_ = true, .skip_locked_ = true});
    }));
    db_query shared_skip;
    shared_skip.select(db_selection::star()).from("cq_devices").lock({.mode_ = db_row_lock::share, .skip_locked_ = true});
    EXPECT_TRUE(testing::throws_on([&] {
        (void)shared_skip.compile(db_driver::mariadb);
    }));

    db_query cte_body;
    cte_body.select(db_expr::value(1)).from("cq_seed");
    pg_query recursive;
    const borrowed_text cte_columns[]{"n"};
    recursive.with("numbers", cte_body, {.recursive_ = true, .materialization_ = pg_materialization::not_materialized, .columns_ = cte_columns}).select(db_expr::column("n")).from("numbers");
    const auto recursive_statement = recursive.compile();
    EXPECT_TRUE(recursive_statement.sql().find("WITH RECURSIVE \"numbers\" (\"n\") AS NOT MATERIALIZED") != std::string_view::npos);
    EXPECT_TRUE(testing::throws_on([&] {
        (void)recursive.query().compile(db_driver::mariadb);
    }));
    db_query duplicate_cte;
    duplicate_cte.with("one", cte_body).select(db_selection::star()).from("one");
    const auto before_rejection = duplicate_cte.compile(db_driver::postgresql, db_parameter_mode::literal);
    const auto source_before_rejection = cte_body.compile(db_driver::postgresql, db_parameter_mode::literal);
    EXPECT_THROW(duplicate_cte.with("one", std::move(cte_body)), std::invalid_argument);
    const auto after_rejection = duplicate_cte.compile(db_driver::postgresql, db_parameter_mode::literal);
    const auto source_after_rejection = cte_body.compile(db_driver::postgresql, db_parameter_mode::literal);
    EXPECT_EQ(after_rejection.sql(), before_rejection.sql());
    EXPECT_EQ(source_after_rejection.sql(), source_before_rejection.sql());

    struct set_case final {
        pg_set_operation operation_;
        std::string_view postgres_token_;
        bool maria_supported_;
    };
    const std::array set_cases{
        set_case{pg_set_operation::union_all, " UNION ALL ", true},
        set_case{pg_set_operation::intersect_all, " INTERSECT ALL ", false},
    };
    for (const auto& item : set_cases) {
        pg_query first;
        first.select(db_expr::value(1));
        db_query second;
        second.select(db_expr::value(2));
        first.combine(item.operation_, second);
        EXPECT_TRUE(compile_sql([&] {
            return first.compile();
        }).find(item.postgres_token_) != std::string_view::npos);
        if (item.maria_supported_) {
            EXPECT_TRUE(compile_sql([&] {
                return first.query().compile(db_driver::mariadb);
            }).find(item.postgres_token_) != std::string_view::npos);
        } else {
            EXPECT_TRUE(testing::throws_on([&] {
                (void)first.query().compile(db_driver::mariadb);
            }));
        }
    }
}
#endif

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_query_window_frame_and_date_part_enumerations_cover_supported_and_rejected_values) {
    const std::array frames{pg_window_frame::rows, pg_window_frame::groups};
    for (const auto frame : frames) {
        db_query query;
        query.select(pg_expr::over(db_expr::call("row_number"), {.frame_ = pg_window_frame_options{.kind_ = frame, .start_ = {db_frame_boundary::unbounded_preceding, 0}, .end_ = {db_frame_boundary::current_row, 0}}})).from("cq_window");
        const auto postgres = query.compile(db_driver::postgresql);
        const auto token = frame == pg_window_frame::rows ? "ROWS" : (frame == pg_window_frame::range ? "RANGE" : "GROUPS");
        EXPECT_TRUE(postgres.sql().find(token) != std::string_view::npos);
        if (frame == pg_window_frame::groups) {
            EXPECT_TRUE(testing::throws_on([&] {
                (void)query.compile(db_driver::mariadb);
            }));
        } else {
            EXPECT_TRUE(compile_sql([&] {
                return query.compile(db_driver::mariadb);
            }).find(token) != std::string_view::npos);
        }
    }

    const std::array boundaries{
        std::pair{db_frame_boundary::preceding, std::string_view("2 PRECEDING")},
        std::pair{db_frame_boundary::current_row, std::string_view("CURRENT ROW")},
        std::pair{db_frame_boundary::unbounded_following, std::string_view("UNBOUNDED FOLLOWING")},
    };
    for (const auto& [boundary, token] : boundaries) {
        db_query query;
        const auto end = boundary == db_frame_boundary::unbounded_following ? boundary : db_frame_boundary::unbounded_following;
        const auto start = boundary == db_frame_boundary::unbounded_following ? db_frame_boundary::current_row : boundary;
        const auto start_value = start == db_frame_boundary::preceding ? 2U : (start == db_frame_boundary::following ? 3U : 0U);
        const auto end_value = end == db_frame_boundary::preceding ? 2U : (end == db_frame_boundary::following ? 3U : 0U);
        query.select(db_expr::call("row_number").over({.frame_ = db_window_frame_options{.kind_ = db_window_frame::rows, .start_ = {start, start_value}, .end_ = {end, end_value}}})).from("cq_window");
        EXPECT_TRUE(compile_sql([&] {
            return query.compile(db_driver::postgresql);
        }).find(token) != std::string_view::npos);
    }
    db_query invalid_boundary;
    invalid_boundary.select(db_expr::call("row_number").over({.frame_ = db_window_frame_options{.start_ = {db_frame_boundary::current_row, 1}}})).from("cq_window");
    EXPECT_TRUE(testing::throws_on([&] {
        (void)invalid_boundary.compile(db_driver::postgresql);
    }));
    for (const auto invalid : {std::numeric_limits<std::int64_t>::min(), std::int64_t{-1}}) {
        EXPECT_TRUE(testing::throws_on([&] {
            (void)db_window_boundary{db_frame_boundary::preceding, invalid};
        }));
    }
    EXPECT_TRUE(testing::throws_on([&] {
        (void)db_window_boundary{db_frame_boundary::following, static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)()) + 1};
    }));
    db_query reversed;
    reversed.select(db_expr::call("row_number").over({.frame_ = db_window_frame_options{.start_ = {db_frame_boundary::following, 0}, .end_ = {db_frame_boundary::preceding, 0}}})).from("cq_window");
    EXPECT_TRUE(testing::throws_on([&] {
        (void)reversed.compile(db_driver::postgresql);
    }));

    struct date_case final {
        pg_date_part part_;
        std::string_view token_;
        bool maria_supported_;
    };
    const std::array dates{
        date_case{pg_date_part::epoch, "EPOCH", false},
        date_case{pg_date_part::year, "YEAR", true},
    };
    for (const auto& item : dates) {
        db_query query;
        query.select(pg_expr::extract(item.part_, db_expr::column("created_at"))).from("cq_window");
        EXPECT_TRUE(compile_sql([&] {
            return query.compile(db_driver::postgresql);
        }).find(item.token_) != std::string_view::npos);
        if (item.maria_supported_) {
            EXPECT_TRUE(compile_sql([&] {
                return query.compile(db_driver::mariadb);
            }).find(item.token_) != std::string_view::npos);
        } else {
            EXPECT_TRUE(testing::throws_on([&] {
                (void)query.compile(db_driver::mariadb);
            }));
        }
    }
}
#endif

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_query_expression_ownership_import_subquery_cast_and_cache_methods_are_observable) {
    db_query source;
    const auto qualified = db_expr::table_column("source", "id").expression(source);
    db_query target;
    const auto remapped = db_expr(qualified).expression(target, "source", "target");
    target.select(db_expr(remapped)).from("cq_devices", "target");
    EXPECT_EQ(compile_sql([&] {
        return target.compile(db_driver::postgresql);
    }),
        "SELECT \"target\".\"id\" FROM \"cq_devices\" AS \"target\"");
    EXPECT_TRUE(testing::throws_on([&] {
        (void)db_expr().expression(target, "source", "target");
    }));

    db_query child;
    child.select(db_expr::value(1)).from("cq_devices");
    db_query nested;
    const auto exists = db_predicate::exists(child);
    const auto scalar = db_expr::subquery(child);
    nested.select({db_expr(exists), scalar}).from("cq_devices");
    const auto nested_statement = nested.compile(db_driver::postgresql);
    EXPECT_TRUE(nested_statement.sql().find("EXISTS (SELECT $1 FROM \"cq_devices\")") != std::string_view::npos);
    EXPECT_TRUE(nested_statement.sql().find("(SELECT $2 FROM \"cq_devices\")") != std::string_view::npos);
    db_query dml;
    dml.delete_from("cq_devices").returning({db_expr::column("id")});
    EXPECT_TRUE(testing::throws_on([&] {
        (void)db_expr::subquery(dml);
    }));

    db_query typed;
    const auto number = db_expr::value(1).cast(db_data_type::integer);
    const auto sized = db_expr::value("x").cast(db_type_definition{.data_type_ = db_data_type::varchar, .length_ = 8});
    typed.select({number, sized}).from("cq_devices");
    const auto typed_pg = typed.compile(db_driver::postgresql);
    EXPECT_TRUE(typed_pg.sql().find("CAST($1 AS INTEGER)") != std::string_view::npos);
    EXPECT_TRUE(typed_pg.sql().find("CAST($2 AS VARCHAR(8))") != std::string_view::npos);
    db_query named_type;
    named_type.select(db_expr::value(1).cast(db_type_definition{.custom_name_ = "cq_custom_type"})).from("cq_devices");
    EXPECT_TRUE(compile_sql([&] {
        return named_type.compile(db_driver::postgresql);
    }).find("CAST($1 AS \"cq_custom_type\")") != std::string_view::npos);
    EXPECT_TRUE(testing::throws_on([&] {
        (void)named_type.compile(db_driver::mariadb);
    }));

    pg_query named;
    const std::array<pg_named_argument, 1> named_arguments{{pg_named_argument{"precision", db_expr::value(2)}}};
    named.select(pg_expr::call("round", {}, named_arguments)).from("cq_devices");
    EXPECT_TRUE(compile_sql([&] {
        return named.compile();
    }).find("\"precision\" => $1") != std::string_view::npos);
    EXPECT_TRUE(testing::throws_on([&] {
        (void)named.query().compile(db_driver::mariadb);
    }));
    EXPECT_TRUE(testing::throws_on([] {
        const std::array<pg_named_argument, 2> duplicate{{pg_named_argument{"x", db_expr::value(1)}, pg_named_argument{"x", db_expr::value(2)}}};
        (void)pg_expr::render(pg_expr::call("round", {}, duplicate));
    }));

    db_query state;
    EXPECT_TRUE(state.returns_rows());
    EXPECT_TRUE(!state.has_where());
    EXPECT_TRUE(!state.has_grouping());
    state.cache({.enabled_ = false}).cache({.duration_ = std::chrono::milliseconds(50)}).cache({.id_ = "cq-cache", .duration_ = std::chrono::milliseconds(25)});
    state.select(db_expr::value(1)).from("cq_devices");
    const auto state_statement = state.compile(db_driver::postgresql);
    EXPECT_TRUE(state_statement.params().size() == std::size_t{1});
    EXPECT_TRUE(testing::throws_on([&] {
        state.cache({.id_ = "bad", .duration_ = std::chrono::milliseconds(0)});
    }));
    EXPECT_TRUE(testing::throws_on([&] {
        state.cache({.id_ = "bad", .duration_ = std::chrono::milliseconds(-1)});
    }));

    auto clone = state.clone();
    const auto clone_sql = compile_sql([&] {
        return clone.compile(db_driver::postgresql);
    });
    const auto state_sql = compile_sql([&] {
        return state.compile(db_driver::postgresql);
    });
    EXPECT_EQ(clone_sql, state_sql);
    db_query moved = std::move(clone);
    EXPECT_TRUE(testing::throws_on([&] {
        (void)clone.returns_rows();
    }));
    db_query assigned;
    assigned = std::move(moved);
    EXPECT_TRUE(assigned.returns_rows());
    EXPECT_TRUE(testing::throws_on([&] {
        (void)moved.returns_rows();
    }));

    db_query values;
    values.values({db_expr::value(1), db_expr::value(2)});
    EXPECT_TRUE(values.returns_rows());
    db_query dml_insert;
    dml_insert.insert_into("cq_devices", {"id"}).values({db_expr::value(1)});
    EXPECT_TRUE(!dml_insert.returns_rows());
    dml_insert.returning({db_expr::column("id")});
    EXPECT_TRUE(dml_insert.returns_rows());
}
#endif

RUVIA_DB_ENTITY(char_codes_type, "char_codes", db_column<"values", std::vector<std::string>, db_column_options{.data_type_ = db_data_type::char_, .length_ = 8}>);

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_query_char_cast_and_array_predicate_render_for_supported_dialects) {
    db_query casts;
    casts.select(db_expr::value("x").cast(db_type_definition{.data_type_ = db_data_type::char_, .length_ = 64})).from("char_records");
    const auto postgres = casts.compile(db_driver::postgresql);
    EXPECT_TRUE(postgres.sql().find("CAST($1 AS CHAR(64))") != std::string_view::npos);

    const auto maria = casts.compile(db_driver::mariadb);
    EXPECT_TRUE(maria.sql().find("CAST(? AS CHAR(64))") != std::string_view::npos);

    db_query long_maria_cast;
    long_maria_cast.select(db_expr::value("x").cast(db_type_definition{.data_type_ = db_data_type::char_, .length_ = 256})).from("char_records");
    const auto long_maria_statement = long_maria_cast.compile(db_driver::mariadb);
    EXPECT_TRUE(long_maria_statement.sql().find("AS CHAR(256)") != std::string_view::npos);
    EXPECT_TRUE(testing::throws_on([&] {
        db_query invalid;
        invalid.select(db_expr::value("x").cast(db_type_definition{.data_type_ = db_data_type::char_, .length_ = 10485761})).from("char_records");
        (void)invalid.compile(db_driver::postgresql);
    }));

    db_query array;
    auto contains = pg_column(char_codes_type::column<"values">()).array_contains({"zone-a"});
    array.from("char_codes").where(contains.expression(array));
    const auto array_statement = array.compile(db_driver::postgresql);
    EXPECT_TRUE(array_statement.sql().find("AS CHAR(8)[]") != std::string_view::npos);
    EXPECT_TRUE(testing::throws_on([&] {
        (void)array.compile(db_driver::mariadb);
    }));
}
#endif

TEST(Ruvia, db_query_import_expression_rewrites_correlated_subquery_qualifiers) {
    db_query sub;
    sub.select(db_expr::value(1)).from("orders", "o").where(db_expr::binary(db_expr::table_column("o", "user_id"), db_binary_operator::equal, db_expr::table_column("users", "id")));
    db_query builder;
    const auto exists_expr = db_predicate::exists(sub);
    builder.select(db_expr(exists_expr));
    const auto original = compile_sql([&] {
        return builder.compile(db_driver::postgresql);
    });

    db_query main_query;
    main_query.select(db_expr::table_column("u", "id")).from("users", "u").where(exists_expr.expression(main_query, "users", "u"));
    const auto compiled = main_query.compile(db_driver::postgresql);
    EXPECT_EQ(compiled.sql(), "SELECT \"u\".\"id\" FROM \"users\" AS \"u\" WHERE EXISTS (SELECT $1 FROM \"orders\" AS \"o\" WHERE (\"o\".\"user_id\" = \"u\".\"id\"))");
    EXPECT_EQ(compile_sql([&] {
        return builder.compile(db_driver::postgresql);
    }),
        original);
}

TEST(Ruvia, db_query_import_expression_preserves_schema_qualified_local_bindings) {
    for (const std::string_view qualifier : {"users", "public.users"}) {
        db_query main_query;
        main_query.select(db_expr::table_column("u", "id")).from("users", "u");
        {
            db_query sub;
            sub.select(db_expr::value(1)).from("public.users").where(db_expr::binary(db_expr::table_column(qualifier, "id"), op_type::equal, db_expr::value(10)));
            const auto expression = db_predicate::exists(sub);
            main_query.where(expression.expression(main_query, qualifier, "u"));
        }
        const auto compiled = main_query.compile(db_driver::postgresql);
        const std::string expected(qualifier == "users" ? "SELECT \"u\".\"id\" FROM \"users\" AS \"u\" WHERE EXISTS (SELECT $1 FROM \"public\".\"users\" WHERE (\"users\".\"id\" = $2))" : "SELECT \"u\".\"id\" FROM \"users\" AS \"u\" WHERE EXISTS (SELECT $1 FROM \"public\".\"users\" WHERE (\"public\".\"users\".\"id\" = $2))");
        EXPECT_EQ(compiled.sql(), expected);
        EXPECT_EQ(compiled.params().size(), std::size_t{2});
    }
}

TEST(Ruvia, db_query_import_expression_rejects_captured_correlated_references_only) {
    db_query sub;
    sub.select(db_expr::value(1)).from("orders", "u").where(db_expr::binary(db_expr::table_column("u", "user_id"), op_type::equal, db_expr::table_column("users", "id")));
    db_query builder;
    const auto expression = db_predicate::exists(sub);
    builder.select(db_expr(expression));
    const auto original = compile_sql([&] {
        return builder.compile(db_driver::postgresql);
    });
    db_query main_query;
    main_query.select(db_expr::table_column("u", "id")).from("users", "u");
    bool rejected = false;
    try {
        (void)expression.expression(main_query, "users", "u");
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    EXPECT_TRUE(rejected);
    EXPECT_EQ(compile_sql([&] {
        return builder.compile(db_driver::postgresql);
    }),
        original);

    // The abandoned correlated predicate still exists in the subquery's storage,
    // but does not appear in the imported query and must not cause a rejection.
    sub.where(db_expr::binary(db_expr::table_column("u", "user_id"), op_type::equal, db_expr::value(7)));
    main_query.where(db_predicate::exists(sub).expression(main_query, "users", "u"));
    EXPECT_EQ(compile_sql([&] {
        return main_query.compile(db_driver::postgresql);
    }),
        "SELECT \"u\".\"id\" FROM \"users\" AS \"u\" WHERE EXISTS (SELECT $1 FROM \"orders\" AS \"u\" WHERE (\"u\".\"user_id\" = $2))");
}

TEST(Ruvia, db_query_import_expression_preserves_nested_source_shadowing) {
    db_query inner;
    inner.select(db_expr::value(1)).from("orders", "u").where(db_expr::binary(db_expr::table_column("u", "user_id"), op_type::equal, db_expr::table_column("users", "id")));
    db_query middle;
    middle.select(db_expr::table_column("users", "id")).from("public.users").where(db_predicate::exists(inner));
    db_query main_query;
    main_query.select(db_expr::table_column("u", "id")).from("users", "u").where(db_predicate::exists(middle).expression(main_query, "users", "u"));
    EXPECT_EQ(compile_sql([&] {
        return main_query.compile(db_driver::postgresql);
    }),
        "SELECT \"u\".\"id\" FROM \"users\" AS \"u\" WHERE EXISTS (SELECT \"users\".\"id\" FROM \"public\".\"users\" WHERE EXISTS (SELECT $1 FROM \"orders\" AS \"u\" WHERE (\"u\".\"user_id\" = \"users\".\"id\")))");
}

TEST(Ruvia, db_query_import_expression_maps_nested_correlations_without_crossing_local_scopes) {
    db_query inner;
    inner.select(db_expr::table_column("users", "id")).from("public.users");
    db_query middle;
    middle.select(db_expr::table_column("users", "id")).from("orders", "o").where(db_predicate::exists(inner));
    db_query main_query;
    main_query.select(db_expr::table_column("u", "id")).from("users", "u").where(db_predicate::exists(middle).expression(main_query, "users", "u"));
    EXPECT_EQ(compile_sql([&] {
        return main_query.compile(db_driver::postgresql);
    }),
        "SELECT \"u\".\"id\" FROM \"users\" AS \"u\" WHERE EXISTS (SELECT \"u\".\"id\" FROM \"orders\" AS \"o\" WHERE EXISTS (SELECT \"users\".\"id\" FROM \"public\".\"users\"))");
}

TEST(Ruvia, db_query_import_expression_rejects_capture_by_an_enclosing_subquery) {
    db_query inner;
    inner.select(db_expr::table_column("users", "id")).from("items", "i");
    db_query middle;
    middle.select(db_expr::table_column("u", "id")).from("orders", "u").where(db_predicate::exists(inner));
    const auto expression = db_predicate::exists(middle);
    db_query main_query;
    bool rejected = false;
    try {
        (void)expression.expression(main_query, "users", "u");
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    EXPECT_TRUE(rejected);
}

TEST(Ruvia, db_query_import_expression_keeps_set_operand_scopes_independent) {
    for (const std::string_view qualifier : {"users", "u"}) {
        db_query branch;
        branch.select(db_expr::table_column("users", "id")).from("orders", "o");
        db_query sub;
        sub.select(db_expr::table_column(qualifier, "id"));
        if (qualifier == "users") {
            sub.from("public.users");
        } else {
            sub.from("orders", "u");
        }
        sub.combine(db_set_operation::union_all, branch);
        db_query main_query;
        main_query.select(db_expr::table_column("u", "id")).from("users", "u").where(db_predicate::exists(sub).expression(main_query, "users", "u"));
        const std::string expected(qualifier == "users" ? "SELECT \"u\".\"id\" FROM \"users\" AS \"u\" WHERE EXISTS ((SELECT \"users\".\"id\" FROM \"public\".\"users\") UNION ALL (SELECT \"u\".\"id\" FROM \"orders\" AS \"o\"))" : "SELECT \"u\".\"id\" FROM \"users\" AS \"u\" WHERE EXISTS ((SELECT \"u\".\"id\" FROM \"orders\" AS \"u\") UNION ALL (SELECT \"u\".\"id\" FROM \"orders\" AS \"o\"))");
        EXPECT_EQ(compile_sql([&] {
            return main_query.compile(db_driver::postgresql);
        }),
            expected);
    }
}

TEST(Ruvia, db_query_import_expression_keeps_cte_body_scopes_independent) {
    db_query cte;
    cte.select(db_expr::table_column("users", "id")).from("orders", "o");
    db_query sub;
    sub.with("matched", cte).select(db_expr::table_column("users", "id")).from("public.users");
    db_query main_query;
    main_query.select(db_expr::table_column("u", "id")).from("users", "u").where(db_predicate::exists(sub).expression(main_query, "users", "u"));
    EXPECT_EQ(compile_sql([&] {
        return main_query.compile(db_driver::postgresql);
    }),
        "SELECT \"u\".\"id\" FROM \"users\" AS \"u\" WHERE EXISTS (WITH \"matched\" AS (SELECT \"u\".\"id\" FROM \"orders\" AS \"o\") SELECT \"users\".\"id\" FROM \"public\".\"users\")");
}

TEST(Ruvia, db_query_import_expression_preserves_schema_qualified_join_bindings) {
    db_query sub;
    sub.select(db_expr::table_column("users", "id")).from("orders", "o").join(db_join_type::inner, "public.users", db_expr::binary(db_expr::table_column("o", "user_id"), op_type::equal, db_expr::table_column("users", "id")));
    db_query main_query;
    main_query.select(db_expr::table_column("u", "id")).from("users", "u").where(db_predicate::exists(sub).expression(main_query, "users", "u"));
    EXPECT_EQ(compile_sql([&] {
        return main_query.compile(db_driver::postgresql);
    }),
        "SELECT \"u\".\"id\" FROM \"users\" AS \"u\" WHERE EXISTS (SELECT \"users\".\"id\" FROM \"orders\" AS \"o\" INNER JOIN \"public\".\"users\" ON (\"o\".\"user_id\" = \"users\".\"id\"))");
}

TEST(Ruvia, db_query_import_expression_rejects_qualified_table_and_join_target_capture) {
    for (const bool joined : {false, true}) {
        db_query sub;
        sub.select(db_expr::table_column("users", "id"));
        if (joined) {
            sub.from("orders", "o").join(db_join_type::cross, "items", "u");
        } else {
            sub.from("public.u");
        }
        const auto expression = db_predicate::exists(sub);
        db_query main_query;
        bool rejected = false;
        try {
            (void)expression.expression(main_query, "users", "u");
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
        EXPECT_TRUE(rejected);
    }
}

TEST(Ruvia, db_query_import_expression_rewrites_deep_correlated_references) {
    db_query inner;
    inner.select(db_expr::table_column("users", "id")).from("items", "i");
    db_query middle;
    middle.select(db_expr::table_column("o", "id")).from("orders", "o").where(db_predicate::exists(inner));
    db_query main_query;
    main_query.select(db_expr::table_column("u", "id")).from("users", "u").where(db_predicate::exists(middle).expression(main_query, "users", "u"));
    EXPECT_EQ(compile_sql([&] {
        return main_query.compile(db_driver::postgresql);
    }),
        "SELECT \"u\".\"id\" FROM \"users\" AS \"u\" WHERE EXISTS (SELECT \"o\".\"id\" FROM \"orders\" AS \"o\" WHERE EXISTS (SELECT \"u\".\"id\" FROM \"items\" AS \"i\"))");
}

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_query_at_time_zone_and_using_join_render_and_validate) {
    pg_query query;
    const auto local_ts = pg_expr::at_time_zone(db_expr::table_column("e", "created_at"), "Asia/Shanghai");
    const auto offset_ts = pg_expr::at_time_zone(db_expr::table_column("e", "created_at"), pg_expr::interval("08:00:00"));
    query.select({local_ts, offset_ts}).from("events", "e").join_using(db_join_type::left, "hourly_totals", "h", {"hour"}).group_by({local_ts, offset_ts});
    const auto statement = query.compile();
    EXPECT_EQ(statement.sql(),
        "SELECT (\"e\".\"created_at\" AT TIME ZONE $1::text), (\"e\".\"created_at\" AT TIME ZONE CAST($2 AS INTERVAL)) "
        "FROM \"events\" AS \"e\" LEFT JOIN \"hourly_totals\" AS \"h\" USING (\"hour\") "
        "GROUP BY (\"e\".\"created_at\" AT TIME ZONE $1::text), (\"e\".\"created_at\" AT TIME ZONE CAST($2 AS INTERVAL))");
    EXPECT_EQ(statement.params().size(), std::size_t{2});

    const auto literal = query.compile(db_parameter_mode::literal);
    EXPECT_TRUE(literal.sql().find("(\"e\".\"created_at\" AT TIME ZONE E'Asia/Shanghai')") != std::string_view::npos);
    EXPECT_TRUE(testing::throws_on([&] {
        (void)query.query().compile(db_driver::mariadb);
    }));
}
#endif

RUVIA_DB_ENTITY(user_entity, "users", db_column<"id", std::string, db_column_options{.data_type_ = db_data_type::uuid, .primary_key_ = true}>, db_column<"department_id", std::string, db_column_options{.data_type_ = db_data_type::uuid, .nullable_ = true}>, db_column<"nickname", std::string, db_column_options{.nullable_ = true}>, db_column<"active", bool>, db_column<"revision", std::int64_t>, db_column<"config", std::string, db_column_options{.data_type_ = db_data_type::jsonb}>, db_column<"updated_at", std::string, db_column_options{.data_type_ = db_data_type::timestamp_tz}>);
RUVIA_DB_ENTITY(dept_entity, "departments", db_column<"id", std::string, db_column_options{.data_type_ = db_data_type::uuid, .primary_key_ = true}>, db_column<"name", std::string>);

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_field_reference_and_predicate_cover_aliases_columns_json_and_owned_assignments) {
    static_assert(user_entity::column_name<"department_id">() == "department_id");
    EXPECT_EQ(user_entity::column<"id">("u").alias(), std::string_view("u"));
    EXPECT_EQ(user_entity::column<"id">().with_alias("u").alias(), std::string_view("u"));
    EXPECT_EQ(user_entity::column<"id">().table_name(), std::string_view("users"));

    db_predicate dynamic_where;
    EXPECT_TRUE(dynamic_where.empty());
    dynamic_where.and_where(user_entity::column<"department_id">("u") == dept_entity::column<"id">("d")).and_where(user_entity::column<"revision">("u").is_distinct_from(0)).and_where(user_entity::column<"nickname">("u").not_like("tmp%")).and_where(pg_column(user_entity::column<"nickname">("u")).not_ilike("bot%")).and_where(pg_column(user_entity::column<"nickname">("u")).regex("^[a-z]+$")).and_where(pg_column(user_entity::column<"nickname">("u")).iregex("^[a-z0-9]+$")).and_where(user_entity::column<"revision">("u").not_between(10, 20)).and_where(user_entity::column<"revision">("u").not_in({11, 12})).and_where(user_entity::column<"active">("u").is_true()).and_where(pg_column(user_entity::column<"config">("u")).json_contains("{\"enabled\":true}")).and_where(pg_column(user_entity::column<"config">("u")).json_has_key("mode")).and_where(pg_column(user_entity::column<"config">("u")).json_has_any_key({"a", "b"})).and_where(pg_column(user_entity::column<"config">("u")).json_has_all_keys({"c", "d"})).and_where(pg_column(user_entity::column<"config">("u")).json_text_equals("env", "prod")).and_where(pg_column(user_entity::column<"config">("u")).json_path_text_equals({"limits", "tier"}, "gold"));

    db_query sub;
    sub.select(db_expr::column("id")).from("departments");
    dynamic_where.or_where(user_entity::column<"department_id">("u").in(sub) && db_predicate::exists(sub) && db_predicate::not_exists(sub));

    db_query query;
    query
        .select({
            user_entity::column<"id">("u").select(),
            dept_entity::column<"name">("d").as("dept_name"),
            user_entity::column<"nickname">("u").coalesce("anon"),
            user_entity::column<"department_id">("u").coalesce_text(""),
        })
        .from("users", "u")
        .where(dynamic_where.expression(query));
    const auto compiled = query.compile(db_driver::postgresql);
    EXPECT_TRUE(compiled.sql().find("(\"u\".\"department_id\" = \"d\".\"id\")") != std::string_view::npos);
    EXPECT_TRUE(compiled.sql().find("(\"u\".\"revision\" IS DISTINCT FROM $3)") != std::string_view::npos);
    EXPECT_TRUE(compiled.sql().find("NOT LIKE") != std::string_view::npos);
    EXPECT_TRUE(compiled.sql().find("NOT ILIKE") != std::string_view::npos);
    EXPECT_TRUE(compiled.sql().find(" ~ ") != std::string_view::npos);
    EXPECT_TRUE(compiled.sql().find(" ~* ") != std::string_view::npos);
    EXPECT_TRUE(compiled.sql().find("NOT BETWEEN") != std::string_view::npos);
    EXPECT_TRUE(compiled.sql().find("NOT IN") != std::string_view::npos);
    EXPECT_TRUE(compiled.sql().find("(\"u\".\"active\" IS TRUE)") != std::string_view::npos);
    EXPECT_TRUE(compiled.sql().find("@> CAST(") != std::string_view::npos);
    EXPECT_TRUE(compiled.sql().find(" ? ") != std::string_view::npos);
    EXPECT_TRUE(compiled.sql().find(" ?| CAST(ARRAY[") != std::string_view::npos);
    EXPECT_TRUE(compiled.sql().find(" ?& CAST(ARRAY[") != std::string_view::npos);
    EXPECT_TRUE(compiled.sql().find("((\"u\".\"config\" ->> ") != std::string_view::npos);
    EXPECT_TRUE(compiled.sql().find("((\"u\".\"config\" #>> CAST(ARRAY[") != std::string_view::npos);
    EXPECT_TRUE(compiled.sql().find("COALESCE(CAST(\"u\".\"department_id\" AS TEXT), ") != std::string_view::npos);

    std::vector<db_assignment> assignments({
        user_entity::column<"nickname">().set("Ada"),
        user_entity::column<"department_id">().set_null_if_empty(""),
        user_entity::column<"revision">().increment(1),
        user_entity::column<"updated_at">().set_now(),
    });
    const auto copy_of_assignments = decltype(assignments)(assignments);
    db_query update_query;
    update_query.update("users").set(copy_of_assignments).where(user_entity::column<"id">());
    const auto update_compiled = update_query.compile(db_driver::postgresql);
    EXPECT_EQ(update_compiled.sql(),
        "UPDATE \"users\" SET \"nickname\" = $1, \"department_id\" = CAST(NULLIF($2::text, $3::text) AS UUID), "
        "\"revision\" = (\"users\".\"revision\" + $4), \"updated_at\" = \"now\"() WHERE \"users\".\"id\"");
}
#endif

RUVIA_DB_ENTITY(alert_entity, "alert_state", db_column<"device_id", std::string, db_column_options{.data_type_ = db_data_type::uuid, .primary_key_ = true}>, db_column<"observed_at_ms", std::int64_t>, db_column<"message_id", std::string, db_column_options{.data_type_ = db_data_type::uuid}>, db_column<"data", std::string, db_column_options{.data_type_ = db_data_type::jsonb}>, db_column<"previous_data", std::string, db_column_options{.data_type_ = db_data_type::jsonb}>, db_column<"tags", std::vector<std::string>>);

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_expr_and_db_tuple_compose_without_external_query) {
    const auto newer_tuple = db_tuple{alert_entity::column<"observed_at_ms">().excluded(), alert_entity::column<"message_id">().excluded()} > db_tuple{alert_entity::column<"observed_at_ms">(), alert_entity::column<"message_id">()};
    const auto prev_expr = db_expr::case_when({{newer_tuple, alert_entity::column<"data">()}}, alert_entity::column<"previous_data">());
    const auto json_patched = pg_expr::jsonb_set(alert_entity::column<"data">(), {"meta", "updated"}, pg_expr::jsonb_build_object({db_expr::value("at"), db_expr::now(), db_expr::value("first_tag"), pg_expr::subscript(alert_entity::column<"tags">().to_expr(), 1)}));
    const auto filtered_agg = pg_expr::filter(pg_expr::jsonb_agg(alert_entity::column<"device_id">().to_expr().cast(db_data_type::text), {alert_entity::column<"observed_at_ms">().to_expr().desc()}), alert_entity::column<"observed_at_ms">() > 0);
    const db_expr window_partitions[]{alert_entity::column<"device_id">()};
    const db_order_term window_order[]{alert_entity::column<"observed_at_ms">().to_expr().asc()};
    const auto windowed = db_expr::call("lag", {alert_entity::column<"observed_at_ms">()})
                              .over({
                                  .partition_by_ = window_partitions,
                                  .order_by_ = window_order,
                              });
    const auto bracket_where = ((alert_entity::column<"observed_at_ms">() > 100) && ((alert_entity::column<"device_id">() == "a") || (alert_entity::column<"device_id">() == "b"))) &&
        db_tuple{alert_entity::column<"device_id">(), alert_entity::column<"message_id">()}.in({
            db_tuple{db_expr::value("a"), db_expr::value("m1")},
            db_tuple{db_expr::value("b"), db_expr::value("m2")},
        });

    db_query query;
    query
        .select({
            prev_expr.as("prev"),
            json_patched.as("patched"),
            filtered_agg.as("devices"),
            windowed.as("prev_ms"),
        })
        .from("alert_state")
        .where(bracket_where.expression(query));
    const auto compiled = query.compile(db_driver::postgresql);
    EXPECT_TRUE(compiled.sql().find("CASE WHEN (ROW(excluded.\"observed_at_ms\", excluded.\"message_id\") > ROW(\"alert_state\".\"observed_at_ms\", \"alert_state\".\"message_id\")) THEN \"alert_state\".\"data\" ELSE \"alert_state\".\"previous_data\" END AS \"prev\"") != std::string_view::npos);
    EXPECT_TRUE(compiled.sql().find("\"jsonb_set\"(\"alert_state\".\"data\", CAST(ARRAY[") != std::string_view::npos);
    EXPECT_TRUE(compiled.sql().find("(\"alert_state\".\"tags\")[") != std::string_view::npos);
    EXPECT_TRUE(compiled.sql().find("\"jsonb_agg\"(CAST(\"alert_state\".\"device_id\" AS TEXT) ORDER BY \"alert_state\".\"observed_at_ms\" DESC) FILTER (WHERE (\"alert_state\".\"observed_at_ms\" > ") != std::string_view::npos);
    EXPECT_TRUE(compiled.sql().find("\"lag\"(\"alert_state\".\"observed_at_ms\") OVER (PARTITION BY \"alert_state\".\"device_id\" ORDER BY \"alert_state\".\"observed_at_ms\" ASC) AS \"prev_ms\"") != std::string_view::npos);
    EXPECT_TRUE(compiled.sql().find("ROW(\"alert_state\".\"device_id\", \"alert_state\".\"message_id\") IN (ROW(") != std::string_view::npos);
}
#endif

TEST(Ruvia, db_expr_clone_expression_outlives_source_query_and_maps_table_qualifier) {
    db_expr owned_expr;
    db_expr aliased_expr;
    db_predicate owned_pred;
    {
        {
            db_query source;
            const auto col = db_expr::table_column("users", "nickname").expression(source);
            const auto pred = db_expr::binary(col, db_binary_operator::equal, db_expr::value(std::string(200, 'a'))).expression(source);
            owned_expr = db_expr::clone_expression(col, std::string("users"), db_qualifier_binding::remappable);
            aliased_expr = db_expr::clone_expression(db_expr::table_column("u", "nickname").expression(source), std::string("u"), db_qualifier_binding::explicit_alias);
            owned_pred = db_predicate::clone_expression(pred);
        }

        db_query target;
        target
            .select({
                db_expr(owned_expr.expression(target, {}, "u")),
                db_expr(aliased_expr.expression(target, "u", "ignored")),
            })
            .from("users", "u")
            .where(owned_pred.expression(target, "users", "u"));
        const auto compiled = target.compile(db_driver::postgresql);
        EXPECT_EQ(compiled.sql(), R"(SELECT "u"."nickname", "u"."nickname" FROM "users" AS "u" WHERE ("u"."nickname" = $1))");
        EXPECT_EQ(compiled.params().size(), std::size_t{1});

        const auto combined = owned_expr.concat("_suffix");
        db_query combined_target;
        combined_target.select(db_expr(combined.expression(combined_target, {}, "u"))).from("users", "u");
        const auto combined_compiled = combined_target.compile(db_driver::postgresql);
        EXPECT_EQ(combined_compiled.sql(), R"(SELECT ("u"."nickname" || $1) FROM "users" AS "u")");

        owned_expr = {};
        aliased_expr = {};
        owned_pred = {};
    }
}

TEST(Ruvia, db_query_self_import_and_tuple_empty_in_and_predicate_self_merge) {
    {
        db_query query;
        const auto a = db_expr::table_column("src", "id");
        const auto b = db_expr::table_column("other", "id");
        const auto expression = db_expr::binary(a, db_binary_operator::equal, b).expression(query);
        (void)db_expr::value(0).expression(query);
        const auto imported = db_expr(expression).expression(query, "src", "dst");
        query.select(db_expr(imported)).from("items", "dst");
        const auto compiled = query.compile(db_driver::postgresql);
        EXPECT_EQ(compiled.sql(), R"(SELECT ("dst"."id" = "other"."id") FROM "items" AS "dst")");
    }
    {
        db_tuple tuple{db_expr::value(1)};
        const auto empty_in = tuple.in({});
        const auto empty_not_in = tuple.not_in({});
        db_query q1;
        q1.select(db_expr::value(1)).where(empty_in.expression(q1));
        const auto c1 = q1.compile(db_driver::postgresql);
        EXPECT_EQ(c1.sql(), "SELECT $1 WHERE FALSE");
        db_query q2;
        q2.select(db_expr::value(1)).where(empty_not_in.expression(q2));
        const auto c2 = q2.compile(db_driver::postgresql);
        EXPECT_EQ(c2.sql(), "SELECT $1 WHERE TRUE");
    }
    {
        auto pred = db_expr::column("id") == 1;
        pred.and_where(pred);
        pred.or_where(pred);
        db_query query;
        query.select(db_expr::value(1)).from("items").where(pred.expression(query));
        const auto compiled = query.compile(db_driver::postgresql);
        EXPECT_EQ(compiled.sql(), R"(SELECT $1 FROM "items" WHERE ((("id" = $2) AND ("id" = $3)) OR (("id" = $4) AND ("id" = $5))))");
    }
}

RUVIA_DB_PROJECTION(projection_schema_check, db_column<"id", std::int64_t>, db_column<"label", std::string>);

TEST(Ruvia, db_query_clear_and_bitwise_and_projection_schema) {
    static_assert(projection_schema_check::column_index<"id">() == 0);
    static_assert(projection_schema_check::column_index<"label">() == 1);
    static_assert(projection_schema_check::column_name<"id">() == "id");
    static_assert(projection_schema_check::column_name<"label">() == "label");
    const auto bit_expr = ((db_expr::column("flags") & 3) | 4) ^ 1;
    db_query query;
    query.select(bit_expr).from("items").where(db_expr::binary(db_expr::column("id"), db_binary_operator::equal, db_expr::value(1))).group_by({db_expr::column("id")}).having(db_expr::binary(db_expr::column("id"), db_binary_operator::greater, db_expr::value(0)));
    EXPECT_TRUE(query.has_where());
    query.clear_where().clear_having();
    EXPECT_TRUE(!query.has_where());
    auto compiled = query.compile(db_driver::postgresql);
    EXPECT_EQ(compiled.sql(), R"(SELECT ((("flags" & $1) | $2) # $3) FROM "items" GROUP BY "id")");

    db_query other;
    other.select(db_expr::value(42));
    compiled = other.compile(db_driver::postgresql);
    EXPECT_EQ(compiled.sql(), "SELECT $1");
    EXPECT_EQ(compiled.params().size(), std::size_t{1});
}

TEST(Ruvia, db_query_postgresql_numbers_each_parameter_node_once_and_caps_the_count) {
    // Equal grouped expressions imported separately into SELECT and GROUP BY
    // share their numbers, beyond any small fixed table of reused nodes.
    db_query grouped;
    std::vector<db_selection> projections{};
    std::vector<db_expr> groups{};
    for (int bucket = 0; bucket < 40; ++bucket) {
        const auto expression = db_expr::column("id") + bucket;
        projections.push_back(expression);
        groups.push_back(expression);
    }
    grouped.select(projections).from("events").group_by(groups);
    const auto statement = grouped.compile(db_driver::postgresql);
    EXPECT_EQ(statement.params().size(), std::size_t{40});
    EXPECT_TRUE(statement.sql().find("FROM \"events\" GROUP BY (\"id\" + $1), (\"id\" + $2), ") != std::string_view::npos);
    EXPECT_TRUE(statement.sql().ends_with("(\"id\" + $40)"));

    // The PostgreSQL Bind message counts parameters in an Int16.
    db_query bulk;
    bulk.insert_into("events", {"id"});
    std::vector<db_expr> values{};
    values.reserve(65536);
    for (std::int64_t id = 0; id < 65536; ++id) {
        values.push_back(db_expr::value(id));
    }
    const std::string_view columns[]{"id"};
    const std::span<const db_expr> all_values(values);
    bulk.insert_rows(columns, all_values.first(65535), 65535);
    const auto bound = bulk.compile(db_driver::postgresql);
    EXPECT_EQ(bound.params().size(), std::size_t{65535});
    bulk.insert_rows(columns, all_values.last(1), 1);
    bool capped = false;
    try {
        (void)bulk.compile(db_driver::postgresql);
    } catch (const std::length_error&) {
        capped = true;
    }
    EXPECT_TRUE(capped);
    const auto literal = bulk.compile(db_driver::postgresql, db_parameter_mode::literal);
    EXPECT_TRUE(literal.params().empty());
}

TEST(Ruvia, db_expr_stored_table_never_rebinds_a_foreign_table_to_the_caller_alias) {
    db_query source;
    const auto tenant = db_expr::binary(db_expr::table_column("orders", "tenant_id"), op_type::equal, db_expr::value(7)).expression(source);
    const auto owned = db_expr::clone_expression(tenant, "orders");
    const db_expr borrowed(tenant, "orders");
    for (const auto* expression : {&owned, &borrowed}) {
        db_query users;
        users.select(db_selection::star("u")).from("users", "u").where(expression->expression(users, "users", "u"));
        EXPECT_EQ(compile_sql([&] {
            return users.compile(db_driver::postgresql);
        }),
            R"(SELECT "u".* FROM "users" AS "u" WHERE ("orders"."tenant_id" = $1))");
        // Without a caller table, the stored table names the source.
        db_query orders;
        orders.select(db_selection::star("o")).from("orders", "o").where(expression->expression(orders, {}, "o"));
        EXPECT_EQ(compile_sql([&] {
            return orders.compile(db_driver::postgresql);
        }),
            R"(SELECT "o".* FROM "orders" AS "o" WHERE ("o"."tenant_id" = $1))");
    }
}

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_query_statement_kind_change_rejects_clauses_that_would_widen_the_target) {
    db_query query;
    query.from("users", "u").where(db_expr::binary(db_expr::table_column("u", "id"), op_type::equal, db_expr::value(1)));
    EXPECT_TRUE(testing::throws_on([&] {
        query.delete_from("users");
    }));
    EXPECT_TRUE(testing::throws_on([&] {
        query.update("users");
    }));
    EXPECT_TRUE(testing::throws_on([&] {
        query.insert_into("users");
    }));
    EXPECT_EQ(compile_sql([&] {
        return query.compile(db_driver::postgresql);
    }),
        R"(SELECT * FROM "users" AS "u" WHERE ("u"."id" = $1))");

    db_query projected;
    projected.select(db_expr::value(1));
    EXPECT_TRUE(testing::throws_on([&] {
        projected.update("users");
    }));

    // WHERE carries over; re-targeting the same kind and the explicit USING
    // spelling stay available on pg_query.
    pg_query filtered;
    filtered.where(db_expr::binary(db_expr::table_column("a", "id"), op_type::equal, db_expr::value(1))).delete_from("users");
    filtered.delete_from("accounts", "a").delete_using("users", "u");
    EXPECT_EQ(compile_sql([&] {
        return filtered.compile();
    }),
        R"(DELETE FROM "accounts" AS "a" USING "users" AS "u" WHERE ("a"."id" = $1))");
    EXPECT_TRUE(testing::throws_on([&] {
        filtered.update("accounts");
    }));
}
#endif

static_assert(!std::is_constructible_v<db_expr, db_expression, std::string>);
static_assert(std::is_constructible_v<db_expr, db_expression, const std::string&>);
static_assert(std::is_constructible_v<db_expr, db_expression, std::string_view>);

TEST(Ruvia, db_query_raw_sql_keeps_comment_tokens_and_positional_parameters_out) {
    const auto difference = db_expr::raw_sql({"(10 -", ")"}, {db_expr::value(-5)});
    const auto quotient = db_expr::raw_sql({"10 /", ""}, {db_expr::star()});
    for (const auto driver : {db_driver::postgresql, db_driver::mariadb}) {
        EXPECT_EQ(db_query::render_expression(difference, driver), "((10 - -5))");
        EXPECT_EQ(db_query::render_expression(quotient, driver), "(10 / *)");
    }

    db_query positional;
    positional.select(db_expr::raw_sql({"$1 + ", ""}, {db_expr::value(1)}));
    EXPECT_TRUE(testing::throws_on([&] {
        (void)positional.compile(db_driver::postgresql);
    }));
    db_query trailing;
    trailing.select(db_expr::raw_sql({"", " = $2"}, {db_expr::value(1)}));
    EXPECT_TRUE(testing::throws_on([&] {
        (void)trailing.compile(db_driver::postgresql);
    }));
    // Literal output (SQL function bodies) and MariaDB do not number `$n`.
    EXPECT_EQ(compile_sql([&] {
        return positional.compile(db_driver::postgresql, db_parameter_mode::literal);
    }),
        "SELECT ($1 + 1)");
    EXPECT_EQ(compile_sql([&] {
        return positional.compile(db_driver::mariadb);
    }),
        "SELECT ($1 + ?)");
    // A `$` that continues an identifier is not a parameter.
    db_query identifier;
    identifier.select(db_expr::raw_sql("price$1")).from("items");
    EXPECT_EQ(compile_sql([&] {
        return identifier.compile(db_driver::postgresql);
    }),
        R"(SELECT (price$1) FROM "items")");
}

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_query_rejects_dotted_aliases_cte_names_and_lock_targets) {
    pg_query query;
    db_query body;
    body.select(db_expr::value(1));
    const borrowed_text dotted_tables[]{"u.v"};
    EXPECT_TRUE(testing::throws_on([&] {
        query.from("users", "u.v");
    }));
    EXPECT_TRUE(testing::throws_on([&] {
        query.from(body, "s.t");
    }));
    EXPECT_TRUE(testing::throws_on([&] {
        query.join(db_join_type::cross, "accounts", "a.b");
    }));
    EXPECT_TRUE(testing::throws_on([&] {
        query.join(db_join_type::cross, body, "a.b");
    }));
    EXPECT_TRUE(testing::throws_on([&] {
        query.with("w.x", body);
    }));
    EXPECT_TRUE(testing::throws_on([&] {
        query.lock({.tables_ = dotted_tables});
    }));
    EXPECT_TRUE(testing::throws_on([&] {
        db_query().update("users", "u.v");
    }));
    EXPECT_TRUE(testing::throws_on([&] {
        db_query().delete_from("users", "u.v");
    }));
    EXPECT_TRUE(testing::throws_on([&] {
        db_query().insert_into("users", {}, "u.v");
    }));

    // Schema-qualified tables keep working with single-identifier aliases.
    const borrowed_text lock_tables[]{"u"};
    query.from("app.users", "u").lock({.tables_ = lock_tables});
    EXPECT_EQ(compile_sql([&] {
        return query.compile();
    }),
        R"(SELECT * FROM "app"."users" AS "u" FOR UPDATE OF "u")");
}
#endif

TEST(Ruvia, db_query_and_or_chains_are_one_nesting_level) {
    // 300 conjuncts would exceed the 256-level limit if every AND nested.
    db_predicate filter;
    db_query built;
    db_query correlated;
    correlated.select(db_expr::value(1)).from("events", "e");
    for (int index = 0; index < 300; ++index) {
        filter.and_where(db_expr::column("id") != index);
        built.and_where(db_expr::binary(db_expr::column("id"), op_type::not_equal, db_expr::value(index)));
        correlated.and_where(db_expr::binary(db_expr::table_column("src", "owner"), op_type::not_equal, db_expr::value(index)));
    }
    db_query owned;
    owned.select(db_selection::star()).from("items").where(filter.expression(owned));
    const auto owned_statement = owned.compile(db_driver::postgresql);
    EXPECT_EQ(owned_statement.params().size(), std::size_t{300});
    EXPECT_TRUE(owned_statement.sql().starts_with(R"(SELECT * FROM "items" WHERE (("id" <> $1) AND ("id" <> $2) AND ("id" <> $3) AND )"));
    EXPECT_TRUE(owned_statement.sql().ends_with(R"( AND ("id" <> $300)))"));

    built.select(db_selection::star()).from("items");
    EXPECT_EQ(compile_sql([&] {
        return built.clone().compile(db_driver::postgresql);
    }),
        std::string(owned_statement.sql()));

    // Importing with a qualifier mapping walks the chain inside a correlated subquery too.
    const auto exists = db_predicate::exists(correlated);
    db_query target;
    target.select(db_selection::star()).from("items", "dst").where(exists.expression(target, "src", "dst"));
    const auto target_sql = compile_sql([&] {
        return target.compile(db_driver::postgresql);
    });
    EXPECT_TRUE(target_sql.find(R"(WHERE EXISTS (SELECT $1 FROM "events" AS "e" WHERE (("dst"."owner" <> $2) AND ("dst"."owner" <> $3) AND )") != std::string::npos);
    EXPECT_TRUE(target_sql.find(R"("src")") == std::string::npos);
}

TEST(Ruvia, db_query_rvalue_composition_matches_copying_and_consumes_the_argument) {
    const auto make_source = [] {
        db_query source;
        source.select(db_expr::value(1)).from("events");
        return source;
    };
    db_query copied;
    const auto copied_source = make_source();
    copied.select(db_selection::star()).from(copied_source, "s").where(db_predicate::exists(copied_source));
    const auto expected = compile_sql([&] {
        return copied.compile(db_driver::postgresql);
    });

    db_query moved;
    auto adopted = make_source();
    moved.select(db_selection::star()).from(std::move(adopted), "s").where(db_predicate::exists(make_source()));
    EXPECT_EQ(compile_sql([&] {
        return moved.compile(db_driver::postgresql);
    }),
        expected);
    EXPECT_TRUE(testing::throws_on([&] {
        (void)adopted.compile(db_driver::postgresql);
    }));
}

enum class query_composition : std::uint8_t { scalar,
    exists,
    source,
    join,
    insert,
    cte,
    combine };

db_query composition_target(query_composition operation) {
    db_query target;
    if (operation == query_composition::insert) {
        db_query initial;
        initial.select(db_expr::value(7));
        target.insert_into("items", {"id"}).insert_from(std::move(initial));
    } else {
        target.select(db_expr::value(9)).from("items");
    }
    return target;
}

template <typename query_type>
std::optional<db_expr> compose_query(db_query& target, query_type&& source, query_composition operation) {
    constexpr std::string_view alias = "nested_query_with_a_long_alias";
    constexpr std::array<borrowed_text, 1> columns{"nested_column_with_a_long_name"};
    switch (operation) {
        case query_composition::scalar:
            return db_expr::subquery(source);
        case query_composition::exists:
            return db_expr(db_predicate::exists(source));
        case query_composition::source:
            target.from(std::forward<query_type>(source), alias);
            break;
        case query_composition::join:
            target.join(db_join_type::cross, std::forward<query_type>(source), alias);
            break;
        case query_composition::insert:
            target.insert_from(std::forward<query_type>(source));
            break;
        case query_composition::cte:
            target.with(alias, std::forward<query_type>(source), {.columns_ = columns});
            break;
        case query_composition::combine:
            target.combine(db_set_operation::union_all, std::forward<query_type>(source));
            break;
    }
    return std::nullopt;
}

TEST(Ruvia, db_query_rvalue_and_self_composition_preserve_snapshots) {
    for (const auto operation : {query_composition::scalar, query_composition::exists, query_composition::source, query_composition::join, query_composition::insert, query_composition::cte, query_composition::combine}) {
        SCOPED_TRACE(static_cast<int>(operation));
        auto target = composition_target(operation);
        db_query source;
        source.select(db_expr::value(17)).from("source_rows");
        auto expected = target.clone();
        if (const auto expression = compose_query(expected, std::as_const(source), operation)) {
            expected.select(*expression);
        }
        const auto expected_sql = compile_sql([&] {
            return expected.compile(db_driver::postgresql, db_parameter_mode::literal);
        });
        if (const auto expression = compose_query(target, std::move(source), operation)) {
            target.select(*expression);
        }
        // Expression factories copy their query; only clause entry points take it over.
        if (operation != query_composition::scalar && operation != query_composition::exists) {
            EXPECT_THROW((void)source.returns_rows(), std::logic_error);
        }
        EXPECT_EQ(compile_sql([&] {
            return target.compile(db_driver::postgresql, db_parameter_mode::literal);
        }),
            expected_sql);
    }
    for (const auto operation : {query_composition::scalar, query_composition::exists, query_composition::source, query_composition::join, query_composition::cte, query_composition::combine}) {
        SCOPED_TRACE(static_cast<int>(operation));
        auto query = composition_target(operation);
        auto expected = query.clone();
        if (const auto expression = compose_query(expected, std::as_const(query), operation)) {
            expected.select(*expression);
        }
        const auto expected_sql = compile_sql([&] {
            return expected.compile(db_driver::postgresql, db_parameter_mode::literal);
        });
        if (const auto expression = compose_query(query, std::move(query), operation)) {
            query.select(*expression);
        }
        EXPECT_EQ(compile_sql([&] {
            return query.compile(db_driver::postgresql, db_parameter_mode::literal);
        }),
            expected_sql);
    }
}

TEST(Ruvia, db_query_limit_and_offset_above_int64_max_throw_on_entry) {
    static_assert(!std::is_constructible_v<query_row_count, bool>);
    static_assert(!std::is_constructible_v<query_row_count, char>);
    constexpr auto int64_max = static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)());
    constexpr auto above_int64_max = int64_max + 1ULL;
    constexpr auto uint64_max = (std::numeric_limits<std::uint64_t>::max)();

    // INT64_MAX boundary succeeds on both PostgreSQL and MariaDB.
    {
        db_query boundary;
        boundary.from("device").limit(int64_max).offset(int64_max);
        const auto pg = boundary.compile(db_driver::postgresql);
        EXPECT_EQ(pg.sql(), "SELECT * FROM \"device\" LIMIT $1 OFFSET $2");
        ASSERT_EQ(pg.params().size(), std::size_t{2});
        EXPECT_EQ(pg.params()[0].type(), db_value_type::signed_value);
        EXPECT_EQ(pg.params()[0].signed_value(), (std::numeric_limits<std::int64_t>::max)());
        EXPECT_EQ(pg.params()[1].signed_value(), (std::numeric_limits<std::int64_t>::max)());
        const auto maria = boundary.compile(db_driver::mariadb);
        EXPECT_EQ(maria.sql(), "SELECT * FROM `device` LIMIT ? OFFSET ?");
        ASSERT_EQ(maria.params().size(), std::size_t{2});
        EXPECT_EQ(maria.params()[0].type(), db_value_type::unsigned_value);
        EXPECT_EQ(maria.params()[0].unsigned_value(), int64_max);
        EXPECT_EQ(maria.params()[1].unsigned_value(), int64_max);
    }

    // Values above INT64_MAX are rejected immediately by query_row_count.
    for (const std::uint64_t value : {static_cast<std::uint64_t>(above_int64_max), static_cast<std::uint64_t>(uint64_max)}) {
        db_query query;
        query.from("device");
        EXPECT_THROW(query.limit(value), std::invalid_argument);
        EXPECT_THROW(query.offset(value), std::invalid_argument);
    }
}

#ifdef RUVIA_ENABLE_POSTGRESQL
namespace db_query_compile_time_split_test {

template <typename query_type>
concept has_distinct_on = requires(query_type& q, const db_expr& e) { q.distinct_on({e}); };
template <typename query_type>
concept has_from_function = requires(query_type& q, const db_expr& e) { q.from_function(e, "f"); };
template <typename query_type>
concept has_join_function = requires(query_type& q, const db_expr& e) { q.join_function(pg_join_type::cross, e, "f"); };
template <typename query_type>
concept has_update_from = requires(query_type& q) { q.update_from("src", "s"); };
template <typename query_type>
concept has_delete_using = requires(query_type& q) { q.delete_using("src", "s"); };
template <typename query_type>
concept compile_accepts_driver = requires(const query_type& q) { q.compile(db_driver::mariadb); };

template <typename expr_type>
concept has_clock_timestamp = requires { expr_type::clock_timestamp(); };
template <typename expr_type>
concept has_interval = requires { expr_type::interval("1 day"); };
template <typename expr_type>
concept has_array = requires(const db_expr& e) { expr_type::array({e}); };
template <typename expr_type>
concept has_jsonb_set = requires(const db_expr& e) { expr_type::jsonb_set(e, {"k"}, e); };
template <typename expr_type>
concept has_member_at_time_zone = requires(const expr_type& e) { e.at_time_zone("UTC"); };
template <typename expr_type>
concept has_member_filter = requires(const expr_type& e, const db_predicate& p) { e.filter(p); };
template <typename expr_type>
concept has_member_within_group = requires(const expr_type& e, const db_order_term& o) { e.within_group({o}); };
template <typename expr_type>
concept has_member_subscript = requires(const expr_type& e) { e.subscript(1); };
template <typename expr_type>
concept has_member_ilike = requires(const expr_type& e) { e.ilike("a%"); };
template <typename expr_type>
concept has_member_json_get = requires(const expr_type& e) { e.json_get("k"); };
template <typename options_type>
concept has_any_unique_key = requires(const options_type& o) { o.any_unique_key_; };

// Portable db_query excludes PostgreSQL-only clauses at compile time.
static_assert(!has_distinct_on<db_query>);
static_assert(!has_from_function<db_query>);
static_assert(!has_join_function<db_query>);
static_assert(!has_update_from<db_query>);
static_assert(!has_delete_using<db_query>);

// pg_query exposes PostgreSQL-only clauses and locks compilation to PostgreSQL.
static_assert(has_distinct_on<pg_query>);
static_assert(has_from_function<pg_query>);
static_assert(has_join_function<pg_query>);
static_assert(has_update_from<pg_query>);
static_assert(has_delete_using<pg_query>);
static_assert(!compile_accepts_driver<pg_query>);
static_assert(compile_accepts_driver<db_query>);

// PostgreSQL-only expression helpers live exclusively in pg_expr.
static_assert(!has_clock_timestamp<db_expr>);
static_assert(!has_interval<db_expr>);
static_assert(!has_array<db_expr>);
static_assert(!has_jsonb_set<db_expr>);
static_assert(!has_member_at_time_zone<db_expr>);
static_assert(!has_member_filter<db_expr>);
static_assert(!has_member_within_group<db_expr>);
static_assert(!has_member_subscript<db_expr>);
static_assert(!has_member_ilike<db_expr>);
static_assert(!has_member_json_get<db_expr>);
static_assert(has_clock_timestamp<pg_expr>);
static_assert(has_interval<pg_expr>);
static_assert(has_array<pg_expr>);
static_assert(has_jsonb_set<pg_expr>);

// pg_conflict_options excludes MariaDB's any_unique_key_ flag at compile time.
static_assert(!has_any_unique_key<pg_conflict_options>);
static_assert(has_any_unique_key<db_conflict_options>);

RUVIA_DB_ENTITY(
    dialect_probe_entity,
    "dialect_probe",
    db_column<"id", std::int64_t, db_column_options{.primary_key_ = true}>,
    db_column<"name", std::string>,
    db_column<"tags", std::vector<std::string>>,
    db_column<"meta", std::string, db_column_options{.data_type_ = db_data_type::jsonb}>);

template <typename col_type>
concept has_sql_assign_op = requires(col_type c) { c = 1; } || requires(col_type c, const db_expr& e) { c = e; };
template <typename col_type>
concept has_compound_assign_op = requires(col_type c) { c += 1; } || requires(col_type c) { c -= 1; };
template <typename col_type>
concept has_pg_text_predicates =
    requires(const col_type& c) { c.ilike("a%"); } ||
    requires(const col_type& c) { c.not_ilike("a%"); } ||
    requires(const col_type& c) { c.regex("^a"); } ||
    requires(const col_type& c) { c.iregex("^a"); };
template <typename col_type>
concept has_pg_array_predicates = requires(const col_type& c) { c.array_contains({"a"}); };
template <typename col_type>
concept has_pg_json_predicates =
    requires(const col_type& c) { c.json_contains("{}"); } ||
    requires(const col_type& c) { c.json_has_key("k"); };

using id_col_t = decltype(dialect_probe_entity::column<"id">());
using name_col_t = decltype(dialect_probe_entity::column<"name">());
using tags_col_t = decltype(dialect_probe_entity::column<"tags">());
using meta_col_t = decltype(dialect_probe_entity::column<"meta">());

static_assert(!has_sql_assign_op<id_col_t>);
static_assert(!has_compound_assign_op<id_col_t>);
static_assert(!has_pg_text_predicates<name_col_t>);
static_assert(!has_pg_array_predicates<tags_col_t>);
static_assert(!has_pg_json_predicates<meta_col_t>);

static_assert(has_pg_text_predicates<decltype(pg_column(dialect_probe_entity::column<"name">()))>);
static_assert(has_pg_array_predicates<decltype(pg_column(dialect_probe_entity::column<"tags">()))>);
static_assert(has_pg_json_predicates<decltype(pg_column(dialect_probe_entity::column<"meta">()))>);

}  // namespace db_query_compile_time_split_test
#endif

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_field_reference_vector_in_and_symmetric_operators_render_lhs_order) {
    using db_query_compile_time_split_test::dialect_probe_entity;
    const auto id_col = dialect_probe_entity::column<"id">("d");
    const auto name_col = dialect_probe_entity::column<"name">("d");
    const auto tags_col = pg_column(dialect_probe_entity::column<"tags">("d"));

    const std::vector<std::int64_t> ids{10, 20};
    const std::vector<std::string> names{"ada", "grace"};
    const std::vector<std::string> tags{"core", "db"};

    db_query q;
    q.select({(10 - id_col).as("delta"), (2 + db_expr::table_column("d", "id")).as("shifted"), (3 * id_col).as("scaled")})
        .from("dialect_probe", "d")
        .where(
            (1 == id_col) &&
            (2 != id_col) &&
            (3 < id_col) &&
            (4 <= id_col) &&
            (5 > id_col) &&
            (6 >= id_col) &&
            id_col.in(ids) &&
            name_col.in(names) &&
            tags_col.array_contains(tags));
    const auto stmt = q.compile(db_driver::postgresql);
    EXPECT_NE(stmt.sql().find("($1 - \"d\".\"id\") AS \"delta\""), std::string_view::npos);
    EXPECT_NE(stmt.sql().find("($2 + \"d\".\"id\") AS \"shifted\""), std::string_view::npos);
    EXPECT_NE(stmt.sql().find("($3 * \"d\".\"id\") AS \"scaled\""), std::string_view::npos);
    EXPECT_NE(stmt.sql().find("($4 = \"d\".\"id\")"), std::string_view::npos);
    EXPECT_NE(stmt.sql().find("($5 <> \"d\".\"id\")"), std::string_view::npos);
    EXPECT_NE(stmt.sql().find("($6 < \"d\".\"id\")"), std::string_view::npos);
    EXPECT_NE(stmt.sql().find("($7 <= \"d\".\"id\")"), std::string_view::npos);
    EXPECT_NE(stmt.sql().find("($8 > \"d\".\"id\")"), std::string_view::npos);
    EXPECT_NE(stmt.sql().find("($9 >= \"d\".\"id\")"), std::string_view::npos);
    ASSERT_GE(stmt.params().size(), std::size_t{9});
    EXPECT_EQ(stmt.params()[0].signed_value(), 10);
    EXPECT_EQ(stmt.params()[3].signed_value(), 1);
}
#endif

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, pg_query_and_pg_expr_compose_postgresql_extensions_cleanly) {
    pg_query upsert;
    const borrowed_text target_cols[]{"id"};
    const db_assignment updates[]{{"payload", pg_expr::json_concat(db_expr::column("payload"), db_expr::excluded("payload"))}};
    upsert.insert_into("events", {"id", "payload"}, "e")
        .values({db_expr::value(1), pg_expr::jsonb_build_object({db_expr::value("ts"), pg_expr::clock_timestamp()})})
        .on_conflict({
            .conflict_target_ = target_cols,
            .index_predicate_ = pg_expr::ilike(db_expr::column("kind"), "metric%"),
            .update_set_ = updates,
            .update_where_ = pg_expr::json_get_text(db_expr::table_column("e", "payload"), "locked") != "true",
        })
        .returning({db_expr::column("id")});
    const auto statement = upsert.compile();
    EXPECT_TRUE(statement.sql().find("\"clock_timestamp\"()") != std::string_view::npos);
    EXPECT_TRUE(statement.sql().find("ON CONFLICT (\"id\") WHERE (\"kind\" ILIKE ") != std::string_view::npos);
    EXPECT_TRUE(statement.sql().find("DO UPDATE SET \"payload\" = (\"payload\" || excluded.\"payload\")") != std::string_view::npos);
    EXPECT_TRUE(statement.sql().find("WHERE ((\"e\".\"payload\" ->> ") != std::string_view::npos);
}
#endif

}  // namespace
