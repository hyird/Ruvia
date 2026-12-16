#include <array>
#include <chrono>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include "db_test_harness.h"
#include "ruvia/db_entity.h"
#include "ruvia/db_executor.h"
#ifdef RUVIA_ENABLE_POSTGRESQL
#include "ruvia/db_pg_query.h"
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
