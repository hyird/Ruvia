#include <algorithm>
#include <array>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include "db_test_harness.h"
#include "ruvia/db_client.h"
#include "ruvia/db_entity.h"
#ifdef RUVIA_ENABLE_POSTGRESQL
#include "ruvia/db_pg_query.h"
#endif
#include "ruvia/db_query.h"
#include "worker_task_fixture.h"

namespace db_query_test {
using namespace ruvia;

namespace {

void expect_row_ids(const db_rows& rows, std::initializer_list<std::int64_t> expected) {
    ASSERT_EQ(rows.size(), expected.size());
    std::size_t i = 0;
    for (const auto id : expected) {
        EXPECT_EQ(rows[i++].at("row_id").as<std::int64_t>(), id);
    }
}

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

TEST_P(query_live_test, aggregates_case_coalesce_null_ordering_and_paging) {
    exercise([](db_executor& db) -> task<void> {
        const auto id = db_expr::table_column("r", "id");
        const auto bucket = db_expr::table_column("r", "bucket");
        const auto score = db_expr::table_column("r", "score");
        const auto event_on = db_expr::table_column("r", "event_on");

        // 1. Grouped aggregates with NULL-only and populated groups.
        db_query agg;
        agg.select({bucket.as("Group"), db_expr::count().as("rows_seen"), db_expr::count(score).as("non_null"), db_expr::sum(score).as("total"), db_expr::avg(score).as("mean"), db_expr::min(score).as("smallest"), db_expr::max(score).as("largest"), db_expr::coalesce({db_expr::sum(score), db_expr::value(-1)}).as("total_or_default")}).from("query_live_rows", "r").group_by({bucket}).order_by(db_expr::column("Group"));
        const auto g = co_await db.query(agg);
        EXPECT_EQ(g.size(), 2U);
        if (g.size() == 2U) {
            EXPECT_EQ(g[0].at("non_null").as<std::int64_t>(), 0);
            for (const auto name : {"total", "mean", "smallest", "largest"}) {
                EXPECT_TRUE(g[0].at(name).is_null()) << name;
            }
            EXPECT_EQ(g[0].at("total_or_default").as<double>(), -1.0);
            EXPECT_EQ(g[1].at("total").as<double>(), 14.0);
            EXPECT_NEAR(g[1].at("mean").as<double>().value(), 14.0 / 3.0, 0.0001);
            EXPECT_EQ(g[1].at("smallest").as<std::int64_t>(), 2);
            EXPECT_EQ(g[1].at("largest").as<std::int64_t>(), 10);
        }

        // 2. CASE / COALESCE projection types including UINT64_MAX and DATE fallback.
        const auto wide_val = (std::numeric_limits<std::uint64_t>::max)();
        const auto rank = db_expr::case_when({{id == 4, db_expr::value(10)}, {id == 5, db_expr::value(2)}});
        const auto wide = db_expr::case_when({{id == 4, db_expr::value(wide_val)}}, db_expr::value(std::uint64_t{2}));
        db_query proj;
        proj.select({id.as("row_id"), db_expr::coalesce({rank, db_expr::value(30)}).as("rank"), wide.as("wide"), db_expr(wide > std::uint64_t{10}).as("above_ten"), db_expr::case_when({{event_on.is_not_null(), event_on}}, db_expr::value("2000-01-01")).as("day"), db_expr::coalesce({db_expr::null(), db_expr::value(1.25)}).as("weight")}).from("query_live_rows", "r").where(bucket == 2).order_by(db_expr::column("rank"));
        const auto p = co_await db.query(proj);
        EXPECT_EQ(p.size(), 3U);
        if (p.size() == 3U) {
            const std::array<std::int64_t, 3> exp_ids{5, 4, 6}, exp_ranks{2, 10, 30};
            for (std::size_t i = 0; i < 3; ++i) {
                const bool large = exp_ids[i] == 4;
                EXPECT_EQ(p[i].at("row_id").as<std::int64_t>(), exp_ids[i]);
                EXPECT_EQ(p[i].at("rank").as<std::int64_t>(), exp_ranks[i]);
                EXPECT_EQ(p[i].at("wide").as<std::uint64_t>(), large ? wide_val : std::uint64_t{2});
                EXPECT_EQ(p[i].at("above_ten").as<bool>(), large);
                EXPECT_EQ(p[i].at("day").as<std::string>(), large ? "2027-01-02" : "2000-01-01");
                EXPECT_EQ(p[i].at("weight").as<double>(), 1.25);
            }
        }

        // 3. Explicit NULLS LAST / NULLS FIRST ordering & stable pages including LIMIT 0.
        db_query page;
        page.select({id.as("row_id"), db_expr::case_when({{id != 4, score}}).as("score")}).from("query_live_rows", "r").order_by(db_expr::column("score"), order_direction::asc, db_nulls_order::last).add_order_by(id, order_direction::desc);
        expect_row_ids(co_await db.query(page), {6, 5, 4, 3, 2, 1});
        page.limit(2);
        expect_row_ids(co_await db.query(page), {6, 5});
        page.offset(2);
        expect_row_ids(co_await db.query(page), {4, 3});
        page.limit(std::nullopt).offset(4);
        expect_row_ids(co_await db.query(page), {2, 1});
        page.limit(0);
        EXPECT_TRUE((co_await db.query(page)).empty());
        page.order_by(db_expr::column("score"), order_direction::desc, db_nulls_order::first).add_order_by(id).limit(std::nullopt).offset(std::nullopt);
        expect_row_ids(co_await db.query(page), {1, 2, 3, 4, 5, 6});
    });
}

TEST_P(query_live_test, query_and_count_reports_missing_and_ambiguous_count_columns) {
    exercise([](db_executor& db) -> task<void> {
        db_query page, missing, ambiguous;
        page.select(db_expr::column("id")).from("query_live_rows").limit(1);
        missing.select(db_expr::count().as("total")).from("query_live_rows");
        ambiguous.select({db_expr::count().as("count"), db_expr::count(db_expr::column("score")).as("count")}).from("query_live_rows");
        const auto expect_error = [&](const db_query& count, conversion_error::code_type code) -> task<void> {
            try {
                (void)co_await db.query_and_count(page, count);
                ADD_FAILURE() << "expected count conversion error";
            } catch (const conversion_error& error) {
                EXPECT_EQ(error.code(), code);
            }
        };
        co_await expect_error(missing, conversion_error::code_type::missing_column);
        co_await expect_error(ambiguous, conversion_error::code_type::invalid_format);
    });
}

TEST_P(query_live_test, union_all_duplicates_branch_pages_and_set_precedence) {
    exercise([](db_executor& db) -> task<void> {
        const auto id = db_expr::column("id"), row_id = db_expr::column("row_id");
        db_query rows, low, high;
        rows.select(id.as("row_id")).from("query_live_rows").where(id == 3);
        low.select(id).from("query_live_rows").where(id == 1);
        high.select(id).from("query_live_rows").where(id == 6);
        rows.combine(db_set_operation::union_all, low).combine(db_set_operation::union_all, high).combine(db_set_operation::union_all, low).order_by(row_id);
        expect_row_ids(co_await db.query(rows), {1, 1, 3, 6});

        // INTERSECT must see all four branches. The local page contributes 5 and 4.
        db_query page;
        page.select(id).from("query_live_rows").order_by(id, order_direction::desc).limit(2).offset(1);
        rows.combine(db_set_operation::intersect, low).combine(db_set_operation::union_all, page).combine(db_set_operation::union_all, low).limit(3).offset(1);
        expect_row_ids(co_await db.query(rows), {1, 4, 5});

        // In PostgreSQL the two untyped parameters would resolve to text
        // if combined before the BIGINT column on the right.
        db_query inner, outer;
        inner.select(db_expr::value(2)).combine(db_set_operation::union_all, high);
        outer.select(db_expr::value(4).as("row_id")).combine(db_set_operation::union_all, inner).order_by(row_id);
        expect_row_ids(co_await db.query(outer), {2, 4, 6});
    });
}

#ifdef RUVIA_ENABLE_POSTGRESQL
class pg_query_live_test : public query_live_test {};

TEST_P(pg_query_live_test, bound_aggregates_arrays_null_arithmetic_and_polymorphic_windows) {
    exercise([](db_executor& db) -> task<void> {
        constexpr auto wide = (std::numeric_limits<std::uint64_t>::max)();
        constexpr auto low = (std::numeric_limits<std::int64_t>::min)();
        constexpr auto high = (std::numeric_limits<std::int64_t>::max)();
        const auto id = db_expr::table_column("r", "id"), bucket = db_expr::table_column("r", "bucket"), score = db_expr::table_column("r", "score"), event_on = db_expr::table_column("r", "event_on");
        const auto ver_rows = co_await db.query("SELECT current_setting('server_version_num')::integer AS v");
        const auto ver = ver_rows.front().at("v").as<int>().value();

        // 1. PG16 any_value & strict/unique JSON aggregate variants.
        if (ver >= 160000) {
            const auto arb = db_expr::aggregate("pg_catalog.any_value", {db_expr::value(wide)});
            constexpr std::array<std::string_view, 6> obj_fns{"json_object_agg_strict", "json_object_agg_unique", "json_object_agg_unique_strict", "jsonb_object_agg_strict", "jsonb_object_agg_unique", "jsonb_object_agg_unique_strict"};
            db_query q;
            q.select({arb.as("arb"), db_expr::call("pg_typeof", {arb}).as("arb_t"), db_expr::aggregate("json_agg_strict", {db_expr::value(-7)}).as("ja"), db_expr::aggregate("jsonb_agg_strict", {db_expr::value(false)}).as("jba")});
            for (const auto fn : obj_fns) {
                q.add_select(pg_expr::json_get(db_expr::aggregate(fn, {db_expr::value("m"), db_expr::value(7)}), "m").as(fn));
            }
            const auto r = co_await db.query(q);
            if (!r.empty()) {
                EXPECT_EQ(r.front().at("arb").as<std::uint64_t>(), wide);
                EXPECT_EQ(r.front().at("arb_t").raw_text(), "numeric");
                EXPECT_EQ(r.front().at("ja").raw_text(), "[-7]");
                EXPECT_EQ(r.front().at("jba").raw_text(), "[false]");
                for (const auto fn : obj_fns) {
                    EXPECT_EQ(r.front().at(fn).raw_text(), "7") << fn;
                }
            }
        }

        // 2. Ordered-set aggregates, bitwise & numeric bound aggregates, NULL arithmetic/bitwise, pg_typeof.
        {
            const auto mode = pg_expr::within_group(db_expr::call("pg_catalog.mode", {}), {db_order_term{db_expr::value(wide)}});
            const auto pdisc = pg_expr::within_group(db_expr::aggregate("percentile_disc", {db_expr::value(0.5)}), {db_order_term{db_expr::value(-7)}});
            db_query ord_q;
            ord_q.select({
                             mode.as("mode"),
                             pdisc.as("pdisc"),
                             pg_expr::within_group(db_expr::aggregate("mode", {}), {db_order_term{score}}).as("s_mode"),
                         })
                .from("query_live_rows", "r")
                .where(bucket == 2);
            const auto ord_r = co_await db.query(ord_q);
            if (!ord_r.empty()) {
                const auto& row = ord_r.front();
                EXPECT_EQ(row.at("mode").as<std::uint64_t>(), wide);
                EXPECT_EQ(row.at("pdisc").as<std::int64_t>(), -7);
                EXPECT_EQ(row.at("s_mode").as<std::int64_t>(), 2);
            }
            const auto absent = db_expr::value(nullptr);
            const auto prod = db_expr::binary(absent, db_binary_operator::multiply, db_expr::value(wide));
            const auto mask = db_expr::binary(db_expr::value(std::uint64_t{5}), db_binary_operator::bit_and, absent);
            db_query agg_q;
            agg_q.select({
                db_expr::aggregate("bit_and", {db_expr::value(low)}).as("band"),
                db_expr::aggregate("pg_catalog.bit_or", {db_expr::value(static_cast<std::uint64_t>(high))}).as("bor"),
                db_expr::aggregate("bit_xor", {db_expr::value(-7)}).as("bxor"),
                db_expr::sum(db_expr::value(wide)).as("sum_w"),
                db_expr::avg(db_expr::value(6)).as("avg6"),
                db_expr::min(db_expr::value(-8)).as("min8"),
                db_expr::call("pg_typeof", {prod}).as("prod_t"),
                db_expr::call("pg_typeof", {mask}).as("mask_t"),
                db_expr::call("pg_catalog.pg_typeof", {db_expr::value("reading")}).as("txt_t"),
            });
            const auto r = co_await db.query(agg_q);
            if (!r.empty()) {
                const auto& row = r.front();
                EXPECT_EQ(row.at("band").as<std::int64_t>(), low);
                EXPECT_EQ(row.at("bor").as<std::int64_t>(), high);
                EXPECT_EQ(row.at("bxor").as<std::int64_t>(), -7);
                EXPECT_EQ(row.at("sum_w").as<std::uint64_t>(), wide);
                EXPECT_EQ(row.at("avg6").as<decimal>(), decimal(6));
                EXPECT_EQ(row.at("min8").as<std::int64_t>(), -8);
                EXPECT_EQ(row.at("prod_t").raw_text(), "numeric");
                EXPECT_EQ(row.at("mask_t").raw_text(), "bigint");
                EXPECT_EQ(row.at("txt_t").raw_text(), "text");
            }
        }

        // 3. Domain/named array casts, boolean ANY/ALL unknown propagation, numeric/nested date arrays.
        {
            (void)co_await db.execute("CREATE DOMAIN pg_temp.query_date_list AS date[] CHECK (cardinality(VALUE) = 3)");
            const auto dates = pg_expr::array({db_expr::value(20240102), db_expr::value(20240229), db_expr::null()});
            const auto flags = pg_expr::array({db_expr::value(false), db_expr::null()});
            const auto fval = db_expr::value(false).cast({.data_type_ = db_data_type::boolean});
            const auto tval = db_expr::value(true).cast({.data_type_ = db_data_type::boolean});
            const auto wide_arr = pg_expr::array({db_expr::value(wide), db_expr::null()});
            const auto nested = pg_expr::array({pg_expr::array({db_expr::value(20240102)}), pg_expr::array({db_expr::value(20240103)})}).cast({.data_type_ = db_data_type::date, .array_ = true});
            db_query q;
            q.select({
                         id.as("row_id"),
                         dates.cast({.custom_name_ = "pg_temp.query_date_list"}).as("dom"),
                         dates.cast({.custom_name_ = "pg_catalog._date"}).as("named"),
                         db_expr(fval == pg_expr::any(flags)).as("any_t"),
                         db_expr(tval == pg_expr::any(flags)).as("any_u"),
                         db_expr(tval == pg_expr::all(flags)).as("all_f"),
                         db_expr(id < pg_expr::all(pg_expr::array({db_expr::value(5), db_expr::value(7)}))).as("below"),
                         wide_arr.as("w_arr"),
                         pg_expr::array({event_on, db_expr::value(20000101)}).as("inf_dates"),
                         nested.as("exp_dates"),
                     })
                .from("query_live_rows", "r")
                .where(id == pg_expr::any(pg_expr::array({db_expr::value(4), db_expr::value(6)})))
                .order_by(id);
            const auto r = co_await db.query(q);
            expect_row_ids(r, {4, 6});
            if (r.size() == 2U) {
                EXPECT_EQ(r[0].at("dom").raw_text(), "{2024-01-02,2024-02-29,NULL}");
                EXPECT_EQ(r[0].at("named").raw_text(), "{2024-01-02,2024-02-29,NULL}");
                EXPECT_EQ(r[0].at("any_t").as<bool>(), true);
                EXPECT_TRUE(r[0].at("any_u").is_null());
                EXPECT_EQ(r[0].at("all_f").as<bool>(), false);
                EXPECT_EQ(r[0].at("below").as<bool>(), true);
                EXPECT_EQ(r[1].at("below").as<bool>(), false);
                EXPECT_EQ(r[0].at("w_arr").raw_text(), "{18446744073709551615,NULL}");
                EXPECT_EQ(r[0].at("inf_dates").raw_text(), "{2027-01-02,2000-01-01}");
                EXPECT_EQ(r[0].at("exp_dates").raw_text(), "{{2024-01-02},{2024-01-03}}");
            }
        }

        // 4. Polymorphic window functions: first_value, last_value, nth_value, lag, lead.
        {
            const std::array parts{bucket};
            const std::array ord{db_order_term{id}};
            const db_window_options win{.partition_by_ = parts, .order_by_ = ord};
            db_query q;
            q.select({
                         id.as("row_id"),
                         db_expr::call("first_value", {db_expr::value(wide)}).over(win).as("fv"),
                         db_expr::call("last_value", {db_expr::value(true)}).over(win).as("lv"),
                         db_expr::call("nth_value", {db_expr::value(-7), db_expr::value(2)}).over(win).as("nv"),
                         db_expr::call("pg_catalog.lag", {db_expr::value(wide)}).over(win).as("lag_v"),
                         db_expr::call("lead", {event_on, db_expr::value(1), db_expr::value("2000-01-01")}).over(win).as("lead_d"),
                     })
                .from("query_live_rows", "r")
                .where(bucket == 2)
                .order_by(id);
            const auto r = co_await db.query(q);
            expect_row_ids(r, {4, 5, 6});
            if (r.size() == 3U) {
                EXPECT_EQ(r[0].at("fv").as<std::uint64_t>(), wide);
                EXPECT_EQ(r[0].at("lv").as<bool>(), true);
                EXPECT_TRUE(r[0].at("nv").is_null());
                EXPECT_EQ(r[1].at("nv").as<std::int64_t>(), -7);
                EXPECT_TRUE(r[0].at("lag_v").is_null());
                EXPECT_EQ(r[1].at("lag_v").as<std::uint64_t>(), wide);
                EXPECT_TRUE(r[0].at("lead_d").is_null());
                EXPECT_EQ(r[2].at("lead_d").as<std::string>(), "2000-01-01");
            }
        }
    });
}

TEST_P(pg_query_live_test, overloaded_scalars_math_formatting_regex_series_and_variadics) {
    exercise([](db_executor& db) -> task<void> {
        constexpr auto wide = (std::numeric_limits<std::uint64_t>::max)();
        constexpr auto neg = std::int64_t{-9007199254740993};
        constexpr auto edge = std::int64_t{9007199254740992};
        const auto ver_rows = co_await db.query("SELECT current_setting('server_version_num')::integer AS v");
        const auto ver = ver_rows.front().at("v").as<int>().value();
        const db_type_definition int_dec{.data_type_ = db_data_type::numeric, .precision_ = 38, .scale_ = 0};

        // 1. mod/gcd/lcm, abs/round/trunc/ceil/floor, power/pow, log, width_bucket, to_char, regexp_replace (bound & literal).
        db_query q;
        const auto typed_mod = db_expr::call("mod", {db_expr::value(31).cast(db_data_type::small_int), db_expr::value(7)});
        q.select({
            db_expr::call("pg_catalog.mod", {db_expr::value(wide), db_expr::value(11)}).as("wmod"),
            db_expr::call("mod", {db_expr::value(neg), db_expr::value(10)}).as("smod"),
            typed_mod.as("tmod"),
            db_expr::call("pg_typeof", {typed_mod}).as("tmod_t"),
            db_expr::call("abs", {db_expr::value(neg)}).as("abs_s"),
            db_expr::call("pg_catalog.abs", {db_expr::value(wide)}).as("abs_u"),
            db_expr::call("round", {db_expr::value(1.265), db_expr::value(2)}).as("rnd"),
            db_expr::call("trunc", {db_expr::value(wide), db_expr::value(2)}).as("trn"),
            db_expr::call("ceil", {db_expr::value(neg)}).as("cl"),
            db_expr::call("pg_catalog.power", {db_expr::value(wide), db_expr::value(1)}).cast(int_dec).as("pw_base"),
            db_expr::call("pow", {db_expr::value(3), db_expr::value(40)}).cast(int_dec).as("pw_exact"),
            db_expr::call("log", {db_expr::value(100.0)}).as("log10"),
            db_expr::call("pg_catalog.log", {db_expr::value(2.5), db_expr::value(6.25)}).as("log2"),
            db_expr::call("pg_catalog.width_bucket", {db_expr::value(edge + 1), db_expr::value(edge), db_expr::value(edge + 2), db_expr::value(2)}).as("wb_asc"),
            db_expr::call("width_bucket", {db_expr::value(15), pg_expr::array({db_expr::value(0), db_expr::value(10), db_expr::value(20)})}).as("wb_arr"),
            db_expr::call("pg_catalog.to_char", {db_expr::value(wide), db_expr::value("FM99999999999999999999")}).as("tc_w"),
            db_expr::call("to_char", {db_expr::value("2024-02-29").cast(db_data_type::date), db_expr::value("YYYY-MM-DD")}).as("tc_d"),
            db_expr::call("regexp_replace", {db_expr::value("a-a-a"), db_expr::value("a"), db_expr::value("x"), db_expr::value("g")}).as("re_g"),
        });
        if (ver >= 130000) {
            q.add_select(db_expr::call("gcd", {db_expr::value(30), db_expr::value(wide)}).as("gcd_v"));
            q.add_select(db_expr::call("lcm", {db_expr::value(wide), db_expr::value(2)}).as("lcm_v"));
        }
        if (ver >= 150000) {
            q.add_select(db_expr::call("pg_catalog.regexp_replace", {db_expr::value("\xc3\xa9-a-a"), db_expr::value("a"), db_expr::value("x"), db_expr::value(4)}).as("re_s"));
            q.add_select(db_expr::call("regexp_replace", {db_expr::value("A-a-A"), db_expr::value("a"), db_expr::value("x"), db_expr::value(1), db_expr::value(2U), db_expr::value("i")}).as("re_o"));
        }
        for (const auto mode : {db_parameter_mode::bound, db_parameter_mode::literal}) {
            const auto st = q.compile(db_driver::postgresql, mode);
            const auto r = co_await db.query(st.sql(), st.params());
            if (!r.empty()) {
                const auto& row = r.front();
                EXPECT_EQ(row.at("wmod").as<std::uint64_t>(), 4U);
                EXPECT_EQ(row.at("smod").as<std::int64_t>(), -3);
                EXPECT_EQ(row.at("tmod").as<int>(), 3);
                EXPECT_EQ(row.at("tmod_t").raw_text(), mode == db_parameter_mode::bound ? "smallint" : "integer");
                EXPECT_EQ(row.at("abs_s").as<std::int64_t>(), -neg);
                EXPECT_EQ(row.at("abs_u").as<std::uint64_t>(), wide);
                EXPECT_EQ(row.at("rnd").as<std::string>(), "1.27");
                EXPECT_EQ(row.at("trn").as<std::string>(), "18446744073709551615.00");
                EXPECT_EQ(row.at("cl").as<std::int64_t>(), neg);
                EXPECT_EQ(row.at("pw_base").as<std::string>(), "18446744073709551615");
                EXPECT_EQ(row.at("pw_exact").as<std::string>(), "12157665459056928801");
                EXPECT_EQ(row.at("log10").as<double>(), 2.0);
                EXPECT_EQ(row.at("log2").as<double>(), 2.0);
                EXPECT_EQ(row.at("wb_asc").as<int>(), 2);
                EXPECT_EQ(row.at("wb_arr").as<int>(), 2);
                EXPECT_EQ(row.at("tc_w").raw_text(), "18446744073709551615");
                EXPECT_EQ(row.at("tc_d").raw_text(), "2024-02-29");
                EXPECT_EQ(row.at("re_g").raw_text(), "x-x-x");
                if (ver >= 130000) {
                    EXPECT_EQ(row.at("gcd_v").as<std::uint64_t>(), 15U);
                    EXPECT_EQ(row.at("lcm_v").as<std::string>(), "36893488147419103230");
                }
                if (ver >= 150000) {
                    EXPECT_EQ(row.at("re_s").raw_text(), "\xc3\xa9-a-x");
                    EXPECT_EQ(row.at("re_o").raw_text(), "A-x-A");
                }
            }
        }

        // 2. generate_series (unsigned numeric, descending bigint, typed int, timestamp+interval) & >32 variadic args.
        const auto sample = db_expr::column("sample");
        pg_query gs_u, gs_ts;
        gs_u.select({sample.as("v"), db_expr::call("pg_typeof", {sample}).as("t")}).from_function(db_expr::call("pg_catalog.generate_series", {db_expr::value(wide - 2), db_expr::value(wide)}), "sample").order_by(sample);
        const auto u_rows = co_await db.query(gs_u.query());
        EXPECT_EQ(u_rows.size(), 3U);
        if (u_rows.size() == 3U) {
            EXPECT_EQ(u_rows[2].at("v").as<std::uint64_t>(), wide);
            EXPECT_EQ(u_rows[0].at("t").raw_text(), "numeric");
        }
        gs_ts.select(sample.cast(db_data_type::date).as("day")).from_function(db_expr::call("generate_series", {db_expr::value("2024-02-28 00:00:00").cast(db_data_type::timestamp), db_expr::value("2024-02-29 00:00:00").cast(db_data_type::timestamp), db_expr::value("1 day").cast(db_data_type::interval)}), "sample").order_by(sample);
        const auto ts_rows = co_await db.query(gs_ts.query());
        EXPECT_EQ(ts_rows.size(), 2U);
        if (ts_rows.size() == 2U) {
            EXPECT_EQ(ts_rows[1].at("day").as<std::string>(), "2024-02-29");
        }

        std::vector<db_expr> parts;
        std::string combined, joined;
        for (int n = 1; n <= 35; ++n) {
            parts.push_back(db_expr::value(n));
            if (n > 1) {
                joined += ':';
            }
            const auto t = std::to_string(n);
            combined += t;
            joined += t;
        }
        db_query vq;
        vq.add_select(db_expr::call("concat", std::span<const db_expr>(parts)).as("c"));
        parts.insert(parts.begin(), db_expr::value(":"));
        vq.add_select(db_expr::call("concat_ws", std::span<const db_expr>(parts)).as("j"));
        const auto vr = co_await db.query(vq);
        if (!vr.empty()) {
            EXPECT_EQ(vr.front().at("c").raw_text(), combined);
            EXPECT_EQ(vr.front().at("j").raw_text(), joined);
        }
    });
}

TEST_P(pg_query_live_test, self_import_named_args_and_filtered_aggregate_join_paging) {
    exercise([](db_executor& db) -> task<void> {
        // 1. Self-import with nested named arguments & qualifier rebind.
        const auto month = db_expr::raw_sql({"", " + ", ""}, {db_expr::table_column("src", "bucket").cast(db_data_type::integer), db_expr::value(1)});
        const auto fallback = pg_expr::call("make_date", {db_expr::value(2024)}, {{"month", month}, {"day", db_expr::table_column("src", "id").cast(db_data_type::integer)}});
        db_query self_q;
        const auto rebound = db_expr(db_expr::coalesce({db_expr::table_column("src", "event_on"), fallback}).expression(self_q)).expression(self_q, "src", "r");
        self_q.select(db_expr(rebound).as("day")).from("query_live_rows", "r").where(db_expr::table_column("r", "id") >= 4).order_by(db_expr::table_column("r", "id"));
        const auto sr = co_await db.query(self_q.clone());
        EXPECT_EQ(sr.size(), 3U);
        if (sr.size() == 3U) {
            EXPECT_EQ(sr[0].at("day").as<std::string>(), "2027-01-02");
            EXPECT_EQ(sr[1].at("day").as<std::string>(), "2024-03-05");
            EXPECT_EQ(sr[2].at("day").as<std::string>(), "2024-03-06");
        }

        // 2. LEFT JOIN grouped paging by FILTER(WHERE ...) DISTINCT aggregate alias.
        (void)co_await db.execute("CREATE TEMPORARY TABLE query_live_samples (row_id BIGINT NOT NULL, amount BIGINT, accepted BOOLEAN)");
        (void)co_await db.execute("INSERT INTO query_live_samples VALUES (2,NULL,TRUE), (3,9,TRUE), (3,3,TRUE), (3,NULL,TRUE), (3,80,FALSE), (3,60,NULL), (4,12,TRUE), (4,12,TRUE), (5,2,TRUE), (6,100,FALSE), (6,200,NULL)");
        const auto id = db_expr::table_column("r", "id"), srow = db_expr::table_column("s", "row_id"), amt = db_expr::table_column("s", "amount");
        const auto acc = db_expr::table_column("s", "accepted") == true;
        db_query jq;
        jq.select({id.as("row_id"), db_expr::count(srow).as("matched"), pg_expr::filter(db_expr::count(), acc).as("accepted"), pg_expr::filter(db_expr::sum(amt, db_set_quantifier::distinct), acc).as("score")}).from("query_live_rows", "r").join(db_join_type::left, "query_live_samples", "s", srow == id).group_by({id}).order_by(db_expr::column("score"), order_direction::desc, db_nulls_order::last).add_order_by(db_expr::column("row_id"), order_direction::desc).limit(2);
        struct exp_g {
            std::int64_t id_, matched_, accepted_;
            std::optional<std::int64_t> score_;
        };
        constexpr std::array<exp_g, 6> exp{{{4, 2, 2, 12}, {3, 5, 3, 12}, {5, 1, 1, 2}, {6, 2, 0, std::nullopt}, {2, 1, 1, std::nullopt}, {1, 0, 0, std::nullopt}}};
        for (std::size_t off = 0; off < exp.size(); off += 2) {
            jq.offset(off);
            const auto rows = co_await db.query(jq);
            EXPECT_EQ(rows.size(), 2U);
            for (std::size_t i = 0; i < (std::min)(rows.size(), std::size_t{2}); ++i) {
                EXPECT_EQ(rows[i].at("row_id").as<std::int64_t>(), exp[off + i].id_);
                EXPECT_EQ(rows[i].at("matched").as<std::int64_t>(), exp[off + i].matched_);
                EXPECT_EQ(rows[i].at("accepted").as<std::int64_t>(), exp[off + i].accepted_);
                EXPECT_EQ(rows[i].at("score").as<std::int64_t>(), exp[off + i].score_);
            }
        }
    });
}

INSTANTIATE_TEST_SUITE_P(database, pg_query_live_test, ::testing::Values(db_driver::postgresql));
#endif

#ifdef RUVIA_ENABLE_MARIADB
class maria_query_live_test : public query_live_test {};

RUVIA_MODEL(ql_labeled, RUVIA_DB_TABLE("query_live_labels"), RUVIA_REQUIRED_FIELD(id, std::int64_t), RUVIA_REQUIRED_FIELD(label, std::string, RUVIA_NULLABLE), RUVIA_REQUIRED_FIELD(priority, std::int64_t, RUVIA_NULLABLE));
RUVIA_MODEL(ql_corr_row, RUVIA_DB_TABLE("query_live_rows"), RUVIA_REQUIRED_FIELD(id, std::int64_t), RUVIA_REQUIRED_FIELD(bucket, std::int64_t), RUVIA_REQUIRED_FIELD(score, std::int64_t, RUVIA_NULLABLE));
RUVIA_MODEL(ql_corr_cand, RUVIA_DB_TABLE("query_live_candidates"), RUVIA_REQUIRED_FIELD(id, std::int64_t), RUVIA_REQUIRED_FIELD(bucket, std::int64_t), RUVIA_REQUIRED_FIELD(score, std::int64_t, RUVIA_NULLABLE), RUVIA_REQUIRED_FIELD(priority, std::int64_t, RUVIA_NULLABLE), RUVIA_REQUIRED_FIELD(label, std::string, RUVIA_NULLABLE));

TEST_P(maria_query_live_test, unicode_shadowing_aliases_and_collated_left_join_paging) {
    exercise([](db_executor& db) -> task<void> {
        // 1. Grouped Unicode values paged by shadowing projection alias.
        (void)co_await db.execute("CREATE TEMPORARY TABLE query_live_grp (id BIGINT PRIMARY KEY, bucket BIGINT NOT NULL, sort_label VARCHAR(20) NOT NULL, label VARCHAR(40) CHARACTER SET utf8mb4 COLLATE utf8mb4_bin)");
        (void)co_await db.execute("INSERT INTO query_live_grp VALUES (1,1,'fixed',NULL), (2,2,'fixed','zèbre'), (3,3,'fixed','éLan'), (4,3,'fixed','Élan'), (5,4,'fixed','Äpfel'), (6,5,'fixed','ELAN')");
        const auto b = db_expr::table_column("r", "bucket"), sl = db_expr::table_column("r", "sort_label"), lb = db_expr::table_column("r", "label");
        db_query gq;
        gq.select({sl, db_expr::call("lower", {db_expr::min(lb)}).collate("utf8mb4_unicode_ci").as("sort_label"), db_expr::call("upper", {db_expr::max(lb)}).as("upper_label"), b.as("row_id")}).from("query_live_grp", "r").group_by({b, sl}).order_by(db_expr::column("SORT_LABEL"), order_direction::asc, db_nulls_order::last).add_order_by(db_expr::column("row_id")).limit(2);
        const auto p1 = co_await db.query(gq);
        expect_row_ids(p1, {4, 3});
        if (p1.size() == 2U) {
            EXPECT_EQ(p1[0][1].raw_text(), "äpfel");
            EXPECT_EQ(p1[1].at("upper_label").raw_text(), "ÉLAN");
        }
        gq.offset(2);
        expect_row_ids(co_await db.query(gq), {5, 2});
        gq.limit(std::nullopt).offset(4);
        const auto tail = co_await db.query(gq);
        expect_row_ids(tail, {1});
        if (tail.size() == 1U) {
            EXPECT_TRUE(tail[0][1].is_null());
        }

        // 2. Collated typed LEFT JOIN with NULLs and multi-key tie-breaking.
        (void)co_await db.execute("INSERT INTO query_live_rows VALUES (7,2,NULL,NULL), (8,2,NULL,NULL)");
        (void)co_await db.execute("CREATE TEMPORARY TABLE query_live_labels (id BIGINT PRIMARY KEY, label VARCHAR(20) CHARACTER SET utf8mb4 COLLATE utf8mb4_bin, priority BIGINT)");
        (void)co_await db.execute("INSERT INTO query_live_labels VALUES (2,NULL,10), (3,'Élan',2), (4,'eLan',NULL), (5,'Äpfel',2), (6,'zèbre',2), (7,'elan',10), (8,'ELAN',2)");
        const auto id = db_expr::table_column("r", "id"), jlbl = db_column<ql_labeled, "label">("l").to_expr(), jpri = db_column<ql_labeled, "priority">("l").to_expr(), coll = jlbl.collate("utf8mb4_unicode_ci");
        const auto jid = db_column<ql_labeled, "id">("l");
        db_query jq;
        jq.select({id.as("row_id"), jid.as("label_id"), coll.as("sort_label"), jpri}).from("query_live_rows", "r").join(db_join_type::left, db_table_name<ql_labeled>(), "l", jid == id).where(id > 0).order_by(coll, order_direction::asc, db_nulls_order::last).add_order_by(jpri, order_direction::desc, db_nulls_order::first).add_order_by(id, order_direction::desc).limit(3);
        expect_row_ids(co_await db.query(jq), {5, 4, 7});
        jq.offset(3);
        expect_row_ids(co_await db.query(jq), {8, 3, 6});
        jq.offset(6);
        const auto jtail = co_await db.query(jq);
        expect_row_ids(jtail, {1, 2});
        if (jtail.size() == 2U) {
            EXPECT_TRUE(jtail[0].at("label_id").is_null());
            EXPECT_EQ(jtail[1].at("priority").as<std::int64_t>(), 10);
        }
    });
}

TEST_P(maria_query_live_test, correlated_exists_subquery_and_union_shadowing_paging) {
    exercise([](db_executor& db) -> task<void> {
        // 1. UNION / UNION ALL branches paged by shadowing projection alias (before adding extra rows).
        const auto id = db_expr::table_column("r", "id"), score = db_expr::table_column("r", "score");
        const auto label = db_expr::case_when({{id == 1, db_expr::value("one")}, {id == 2, db_expr::value("two")}, {id == 4, db_expr::value("ten")}, {id == 5, db_expr::value("two-a")}, {id == 6, db_expr::value("two-b")}});
        db_query left, right;
        left.select({score.as("sort_score"), label.as("label")}).from("query_live_rows", "r").where(id <= 5).order_by(id, order_direction::desc).limit(3);
        right.select({score.as("right_score"), label.as("right_label")}).from("query_live_rows", "r").where(id >= 2).order_by(id).limit(4).offset(1);
        for (const auto op : {db_set_operation::union_all, db_set_operation::union_}) {
            db_query comp, page;
            comp.select({db_expr::table_column("l", "sort_score"), db_expr::table_column("l", "label")}).from(left, "l").combine(op, right);
            const auto orig = db_expr::table_column("u", "sort_score");
            const auto proj = db_expr::case_when({{orig.is_null(), db_expr::value(-1)}, {orig == 2, orig}});
            page.select({orig.as("original_score"), proj.as("sort_score"), db_expr::table_column("u", "label")}).from(std::move(comp), "u").order_by(db_expr::column("SORT_SCORE"), order_direction::asc, db_nulls_order::last).add_order_by(db_expr::column("label")).limit(2);
            const auto p1 = co_await db.query(page);
            page.offset(2);
            const auto p2 = co_await db.query(page);
            page.limit(std::nullopt).offset(4);
            const auto tail = co_await db.query(page);
            if (op == db_set_operation::union_all) {
                EXPECT_EQ(p1.size(), 2U);
                EXPECT_EQ(p2.size(), 2U);
                EXPECT_EQ(tail.size(), 3U);
                if (tail.size() == 3U) {
                    EXPECT_EQ(tail[0].at("label").raw_text(), "two-b");
                    EXPECT_TRUE(tail[1].at("sort_score").is_null());
                }
            } else {
                EXPECT_EQ(p1.size(), 2U);
                EXPECT_EQ(p2.size(), 2U);
                EXPECT_TRUE(tail.empty());
                if (p1.size() == 2U) {
                    EXPECT_EQ(p1[1].at("label").raw_text(), "two-a");
                }
            }
        }

        // 2. Correlated EXISTS / NOT EXISTS with top-1 scalar subquery projection.
        (void)co_await db.execute("INSERT INTO query_live_rows VALUES (7,2,50,NULL), (8,3,2,NULL)");
        (void)co_await db.execute("CREATE TEMPORARY TABLE query_live_candidates (id BIGINT PRIMARY KEY, bucket BIGINT NOT NULL, score BIGINT, priority BIGINT, label VARCHAR(40))");
        (void)co_await db.execute("INSERT INTO query_live_candidates VALUES (11,2,2,10,'later tie'), (10,2,2,10,'top match'), (9,2,2,2,'lower priority'), (2,2,2,NULL,'unranked'), (12,2,10,5,NULL), (13,1,NULL,20,'null key'), (14,1,2,20,'other bucket'), (1,2,50,20,'below threshold')");
        db_query cands, cq;
        cands.select(db_column<ql_corr_cand, "label">("c").to_expr()).from(db_table_name<ql_corr_cand>(), "c").where((db_column<ql_corr_cand, "bucket">("c") == db_column<ql_corr_row, "bucket">("r")) && (db_column<ql_corr_cand, "score">("c") == db_column<ql_corr_row, "score">("r")) && (db_column<ql_corr_cand, "id">("c") > 1)).order_by(db_column<ql_corr_cand, "priority">("c").to_expr(), order_direction::desc).add_order_by(db_column<ql_corr_cand, "id">("c").to_expr()).limit(1);
        cq.select({db_column<ql_corr_row, "id">("r").as("row_id"), db_expr::subquery(cands).as("best_label")}).from(db_table_name<ql_corr_row>(), "r").where(db_predicate::exists(cands)).order_by(db_expr::column("best_label")).add_order_by(db_column<ql_corr_row, "id">("r").to_expr(), order_direction::desc).limit(2);
        const auto m = co_await db.query(cq);
        expect_row_ids(m, {4, 6});
        if (m.size() == 2U) {
            EXPECT_TRUE(m[0].at("best_label").is_null());
            EXPECT_EQ(m[1].at("best_label").raw_text(), "top match");
        }
        cq.offset(2);
        expect_row_ids(co_await db.query(cq), {5});
        cq.where(db_predicate::not_exists(cands)).limit(std::nullopt).offset(std::nullopt);
        expect_row_ids(co_await db.query(cq), {8, 7, 3, 2, 1});
    });
}

INSTANTIATE_TEST_SUITE_P(database, maria_query_live_test, ::testing::Values(db_driver::mariadb));
#endif

INSTANTIATE_TEST_SUITE_P(database, query_live_test, ::testing::ValuesIn(test::database_drivers), test::database_driver_name);

}  // namespace
}  // namespace db_query_test
