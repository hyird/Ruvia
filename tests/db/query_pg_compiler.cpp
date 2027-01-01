#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "ruvia/db_entity.h"
#include "ruvia/db_executor.h"
#include "ruvia/db_pg_query.h"
#include "ruvia/db_query.h"
#include "ruvia/model_containers.h"

namespace db_query_compile_time_split_test {
using namespace ruvia;

template <typename q>
concept has_distinct_on = requires(q& x, const db_expr& e) { x.distinct_on({e}); };
template <typename q>
concept has_from_function = requires(q& x, const db_expr& e) { x.from_function(e, "f"); };
template <typename q>
concept has_join_function = requires(q& x, const db_expr& e) { x.join_function(pg_join_type::cross, e, "f"); };
template <typename q>
concept has_update_from = requires(q& x) { x.update_from("src", "s"); };
template <typename q>
concept has_delete_using = requires(q& x) { x.delete_using("src", "s"); };
template <typename q>
concept compile_accepts_driver = requires(const q& x) { x.compile(db_driver::mariadb); };
template <typename e>
concept has_clock_timestamp = requires { e::clock_timestamp(); };
template <typename e>
concept has_interval = requires { e::interval("1 day"); };
template <typename e>
concept has_array = requires(const db_expr& x) { e::array({x}); };
template <typename e>
concept has_jsonb_set = requires(const db_expr& x) { e::jsonb_set(x, {"k"}, x); };
template <typename e>
concept has_member_at_time_zone = requires(const e& x) { x.at_time_zone("UTC"); };
template <typename e>
concept has_member_filter = requires(const e& x, const db_predicate& p) { x.filter(p); };
template <typename e>
concept has_member_within_group = requires(const e& x, const db_order_term& o) { x.within_group({o}); };
template <typename e>
concept has_member_subscript = requires(const e& x) { x.subscript(1); };
template <typename e>
concept has_member_ilike = requires(const e& x) { x.ilike("a%"); };
template <typename e>
concept has_member_json_get = requires(const e& x) { x.json_get("k"); };
template <typename q>
concept accepts_any_unique_key = requires(q& x) { x.on_conflict(db_any_unique_key{}); };

static_assert(!has_distinct_on<db_query> && !has_from_function<db_query> && !has_join_function<db_query> && !has_update_from<db_query> && !has_delete_using<db_query>);
static_assert(has_distinct_on<pg_query> && has_from_function<pg_query> && has_join_function<pg_query> && has_update_from<pg_query> && has_delete_using<pg_query>);
static_assert(!compile_accepts_driver<pg_query> && compile_accepts_driver<db_query>);
static_assert(!has_clock_timestamp<db_expr> && !has_interval<db_expr> && !has_array<db_expr> && !has_jsonb_set<db_expr>);
static_assert(!has_member_at_time_zone<db_expr> && !has_member_filter<db_expr> && !has_member_within_group<db_expr> && !has_member_subscript<db_expr> && !has_member_ilike<db_expr> && !has_member_json_get<db_expr>);
static_assert(has_clock_timestamp<pg_expr> && has_interval<pg_expr> && has_array<pg_expr> && has_jsonb_set<pg_expr>);
static_assert(!accepts_any_unique_key<pg_query> && accepts_any_unique_key<db_query>);
static_assert(std::is_same_v<decltype(pg_lock_options::wait_), db_row_lock_wait>);
static_assert(!std::is_default_constructible_v<pg_conflict_options>);

RUVIA_MODEL(
    dialect_probe_entity,
    RUVIA_DB_TABLE("dialect_probe"),
    RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_PK),
    RUVIA_REQUIRED_FIELD(name, std::string),
    RUVIA_REQUIRED_FIELD(tags, model_array<std::string>),
    RUVIA_REQUIRED_FIELD(meta, std::string, RUVIA_DB_TYPE(db_data_type::jsonb)));

template <typename c>
concept has_sql_assign_op = requires(c x) { x = 1; } || requires(c x, const db_expr& e) { x = e; };
template <typename c>
concept has_compound_assign_op = requires(c x) { x += 1; } || requires(c x) { x -= 1; };
template <typename c>
concept has_pg_text_predicates = requires(const c& x) { x.ilike("a%"); } || requires(const c& x) { x.not_ilike("a%"); } || requires(const c& x) { x.regex("^a"); } || requires(const c& x) { x.iregex("^a"); };
template <typename c>
concept has_pg_array_predicates = requires(const c& x) { x.array_contains({"a"}); };
template <typename c>
concept has_pg_json_predicates = requires(const c& x) { x.json_contains("{}"); } || requires(const c& x) { x.json_has_key("k"); };

static_assert(!has_sql_assign_op<decltype(db_column<dialect_probe_entity, "id">())> && !has_compound_assign_op<decltype(db_column<dialect_probe_entity, "id">())>);
static_assert(!has_pg_text_predicates<decltype(db_column<dialect_probe_entity, "name">())>);
static_assert(!has_pg_array_predicates<decltype(db_column<dialect_probe_entity, "tags">())>);
static_assert(!has_pg_json_predicates<decltype(db_column<dialect_probe_entity, "meta">())>);
static_assert(has_pg_text_predicates<decltype(pg_column<dialect_probe_entity, "name">())>);
static_assert(has_pg_array_predicates<decltype(pg_column(db_column<dialect_probe_entity, "tags">()))>);
static_assert(has_pg_json_predicates<decltype(pg_column<dialect_probe_entity, "meta">())>);

}  // namespace db_query_compile_time_split_test

namespace pg_enum_array_regression_test {
enum class user_role : std::uint8_t { viewer,
    editor,
    admin };
RUVIA_ENUM(user_role, RUVIA_ENUM_VALUE(user_role::viewer, "viewer"), RUVIA_ENUM_VALUE(user_role::editor, "editor"), RUVIA_ENUM_VALUE(user_role::admin, "admin"));
RUVIA_MODEL(role_members_entity, RUVIA_DB_TABLE("role_members"), RUVIA_REQUIRED_FIELD(roles, ruvia::model_array<user_role>, RUVIA_DB_ENUM("user_role")));
RUVIA_MODEL(qualified_role_members_entity, RUVIA_DB_TABLE("qualified_role_members"), RUVIA_REQUIRED_FIELD(roles, ruvia::model_array<user_role>, RUVIA_DB_ENUM("app.user_role")));
}  // namespace pg_enum_array_regression_test

namespace {
using namespace ruvia;
using op_type = db_binary_operator;

std::string sql_of(const db_query& q, db_driver driver = db_driver::postgresql, db_parameter_mode mode = db_parameter_mode::bound) {
    const auto stmt = q.compile(driver, mode);
    return std::string(stmt.sql());
}
std::string sql_of(const pg_query& q, db_parameter_mode mode = db_parameter_mode::bound) {
    const auto stmt = q.compile(mode);
    return std::string(stmt.sql());
}

RUVIA_MODEL(pgc_uuids, RUVIA_DB_TABLE("uuid_tags"), RUVIA_REQUIRED_FIELD(tags, model_array<std::string>, RUVIA_DB_TYPE(db_data_type::uuid)));
RUVIA_MODEL(pgc_codes, RUVIA_DB_TABLE("codes"), RUVIA_REQUIRED_FIELD(values, model_array<std::string>, RUVIA_DB_TYPE(db_data_type::varchar), RUVIA_DB_LENGTH(32)));
RUVIA_MODEL(pgc_chars, RUVIA_DB_TABLE("char_codes"), RUVIA_REQUIRED_FIELD(values, model_array<std::string>, RUVIA_DB_TYPE(db_data_type::char_), RUVIA_DB_LENGTH(8)));
RUVIA_MODEL(
    pgc_user,
    RUVIA_DB_TABLE("users"),
    RUVIA_REQUIRED_FIELD(id, std::string, RUVIA_DB_TYPE(db_data_type::uuid), RUVIA_PK),
    RUVIA_OPTIONAL_FIELD(department_id, std::string, RUVIA_DB_TYPE(db_data_type::uuid), RUVIA_NULLABLE),
    RUVIA_OPTIONAL_FIELD(nickname, std::string, RUVIA_NULLABLE),
    RUVIA_REQUIRED_FIELD(active, bool),
    RUVIA_REQUIRED_FIELD(revision, std::int64_t),
    RUVIA_REQUIRED_FIELD(config, std::string, RUVIA_DB_TYPE(db_data_type::jsonb)),
    RUVIA_REQUIRED_FIELD(updated_at, std::string, RUVIA_DB_TYPE(db_data_type::timestamp_tz)));
RUVIA_MODEL(
    pgc_dept,
    RUVIA_DB_TABLE("departments"),
    RUVIA_REQUIRED_FIELD(id, std::string, RUVIA_DB_TYPE(db_data_type::uuid), RUVIA_PK),
    RUVIA_REQUIRED_FIELD(name, std::string));
RUVIA_MODEL(
    pgc_alert,
    RUVIA_DB_TABLE("alert_state"),
    RUVIA_REQUIRED_FIELD(device_id, std::string, RUVIA_DB_TYPE(db_data_type::uuid), RUVIA_PK),
    RUVIA_REQUIRED_FIELD(observed_at_ms, std::int64_t),
    RUVIA_REQUIRED_FIELD(message_id, std::string, RUVIA_DB_TYPE(db_data_type::uuid)),
    RUVIA_REQUIRED_FIELD(data, std::string, RUVIA_DB_TYPE(db_data_type::jsonb)),
    RUVIA_REQUIRED_FIELD(previous_data, std::string, RUVIA_DB_TYPE(db_data_type::jsonb)),
    RUVIA_REQUIRED_FIELD(tags, model_array<std::string>));

TEST(Ruvia, pg_query_parameter_casts_numeric_and_call_syntax_guards) {
    db_query q;
    const auto name = db_expr::column("name"), payload = db_expr::column("payload");
    q.select({
                 db_expr::call("json_build_object", {db_expr::value("k"), db_expr::value(5), db_expr::value("on"), db_expr::value(true)}),
                 db_expr::call("concat", {name, db_expr::value("-"), db_expr::value(1.5)}),
                 db_expr::call("left", {name, db_expr::value(3)}),
                 db_expr::call("pg_catalog.round", {db_expr::column("price"), db_expr::value(2)}),
                 db_expr::call("date_trunc", {db_expr::value("day"), db_expr::column("created_at")}),
                 db_expr::binary(db_expr::value("a"), op_type::concat, db_expr::value("b")),
                 db_expr::binary(db_expr::value(2), op_type::multiply, db_expr::value(3)),
                 pg_expr::binary(payload, pg_binary_operator::json_get, db_expr::value(0)),
                 pg_expr::binary(payload, pg_binary_operator::json_get_text, db_expr::value("key")),
                 db_expr::call("abs", {db_expr::value(-3)}),
                 db_expr::greatest({db_expr::value(1), db_expr::value(2)}),
                 db_expr::call("generate_series", {db_expr::column("start_at"), db_expr::value("2026-01-02 00:00:00"), db_expr::value("1 day")}),
                 db_expr::call("concat_ws", {db_expr::value(","), db_expr::value(1)}),
                 db_expr::unary(db_unary_operator::is_true, db_expr::value("true")),
                 db_expr::unary(db_unary_operator::is_null, db_expr::value(7)),
                 db_expr::binary(db_expr::value("x"), op_type::equal, db_expr::value("y")),
             })
        .from("items")
        .where(db_expr::binary(db_expr::column("ratio"), op_type::greater, db_expr::value(0.25)));
    const auto s = q.compile(db_driver::postgresql);
    EXPECT_EQ(s.sql(),
        R"(SELECT "json_build_object"($1::text, $2::int8, $3::text, $4::bool), "concat"("name", $5::text, $6::float8), )"
        R"("left"("name", $7::int4), "pg_catalog"."round"("price", $8::int4), "date_trunc"($9, "created_at"), )"
        R"(($10 || $11), ($12::int8 * $13::int8), ("payload" -> $14::int4), ("payload" ->> $15), "abs"($16::int8), )"
        R"(GREATEST($17::int8, $18::int8), "generate_series"("start_at", $19, $20), "concat_ws"($21, $22::int8), )"
        R"(($23 IS TRUE), ($24::int8 IS NULL), ($25 = $26) FROM "items" WHERE ("ratio" > $27))");

    // Explicit casts, UINT64_MAX numeric COALESCE, and MariaDB cast rules.
    db_query wide, num_cast, ts_cast, custom_cast, char_cast;
    wide.select(db_expr::coalesce({db_expr::value((std::numeric_limits<std::uint64_t>::max)()), db_expr::value(std::uint64_t{1})}));
    EXPECT_EQ(sql_of(wide), "SELECT COALESCE($1::numeric, $2::numeric)");
    EXPECT_EQ(sql_of(wide, db_driver::postgresql, db_parameter_mode::literal), "SELECT COALESCE(18446744073709551615, 1)");
    num_cast.select(db_expr::value("1.5").cast(db_type_definition{.data_type_ = db_data_type::numeric}));
    ts_cast.select(db_expr::value("2026-01-01 00:00:00.5").cast(db_type_definition{.data_type_ = db_data_type::timestamp}));
    custom_cast.select(db_expr::value(7).cast(db_type_definition{.custom_name_ = "app_code"}));
    char_cast.select(db_expr::value("x").cast(db_type_definition{.data_type_ = db_data_type::char_, .length_ = 64}));
    EXPECT_EQ(sql_of(num_cast), "SELECT CAST($1 AS DECIMAL)");
    EXPECT_THROW((void)num_cast.compile(db_driver::mariadb), std::exception);
    EXPECT_EQ(sql_of(ts_cast, db_driver::mariadb), "SELECT CAST(? AS DATETIME(6))");
    EXPECT_EQ(sql_of(custom_cast), R"(SELECT CAST($1 AS "app_code"))");
    EXPECT_THROW((void)custom_cast.compile(db_driver::mariadb), std::exception);
    EXPECT_EQ(sql_of(char_cast), "SELECT CAST($1 AS CHAR(64))");
    EXPECT_EQ(sql_of(char_cast, db_driver::mariadb), "SELECT CAST(? AS CHAR(64))");
    EXPECT_THROW((void)db_query().select(db_expr::value("x").cast(db_type_definition{.data_type_ = db_data_type::char_, .length_ = 10485761})).compile(db_driver::postgresql), std::exception);

    // Unqualified SQL keyword functions rejected by PG call(); qualified/MariaDB allowed.
    const auto lhs = db_expr::column("left"), rhs = db_expr::column("right");
    for (const std::string_view fn : {"coalesce", "NuLlIf", "GREATEST", "least"}) {
        EXPECT_THROW((void)db_query().select(db_expr::call(fn, {lhs, rhs})).compile(db_driver::postgresql), std::invalid_argument);
    }
    const std::array args{lhs, rhs};
    EXPECT_THROW((void)pg_expr::render(pg_expr::call("NULLIF", args, {})), std::invalid_argument);
    EXPECT_EQ(db_query::render_expression(db_expr::call("app.nullif", args), db_driver::postgresql), R"("app"."nullif"("left", "right"))");
    EXPECT_EQ(db_query::render_expression(db_expr::call("nullif", args), db_driver::mariadb), "nullif(`left`, `right`)");
}

TEST(Ruvia, pg_query_ctes_windows_frames_lateral_and_expression_builders) {
    // Materialized / recursive CTEs, duplicate CTE strong guarantee, LATERAL / WITH ORDINALITY / record columns.
    pg_query cte_q;
    {
        db_query incoming;
        incoming.values({db_expr::null(), db_expr::value(7), db_expr::value("first")});
        std::string col("name");
        const borrowed_text cols[]{"note", "id", col};
        cte_q.with("incoming", incoming, {.materialization_ = pg_materialization::materialized, .columns_ = cols});
        col = "gone";
    }
    db_query filt;
    filt.select(db_expr::column("id")).from("incoming").where(db_expr::column("name") == "first");
    cte_q.select(db_expr::value(11)).from(filt, "filtered");
    EXPECT_EQ(sql_of(cte_q), R"(WITH "incoming" ("note", "id", "name") AS MATERIALIZED (VALUES (NULL, $1, $2)) SELECT $3 FROM (SELECT "id" FROM "incoming" WHERE ("name" = $4)) AS "filtered")");

    db_query seed;
    seed.select(db_expr::value(1)).from("cq_seed");
    pg_query rec;
    const borrowed_text rcols[]{"n"};
    rec.with("numbers", seed, {.recursive_ = true, .materialization_ = pg_materialization::not_materialized, .columns_ = rcols}).select(db_expr::column("n")).from("numbers");
    EXPECT_NE(sql_of(rec).find(R"(WITH RECURSIVE "numbers" ("n") AS NOT MATERIALIZED)"), std::string::npos);
    EXPECT_THROW((void)rec.query().compile(db_driver::mariadb), std::exception);
    db_query dup_cte;
    dup_cte.with("one", seed).select(db_selection::star()).from("one");
    const auto before = sql_of(dup_cte, db_driver::postgresql, db_parameter_mode::literal);
    EXPECT_THROW(dup_cte.with("one", std::move(seed)), std::invalid_argument);
    EXPECT_EQ(sql_of(dup_cte, db_driver::postgresql, db_parameter_mode::literal), before);
    EXPECT_EQ(sql_of(seed, db_driver::postgresql, db_parameter_mode::literal), R"(SELECT 1 FROM "cq_seed")");

    // Window OVER + FILTER + ordered aggregate + WITHIN GROUP + LATERAL + WITH ORDINALITY + AT TIME ZONE + named args.
    pg_query win_q;
    const auto ts = db_expr::table_column("e", "ts"), id = db_expr::table_column("e", "id");
    const db_expr parts[]{id};
    const db_order_term w_ord[]{{ts, order_direction::desc}};
    const std::array agg_args{id};
    const std::array agg_ord{db_order_term{ts, order_direction::asc}};
    const std::array wg_ord{db_order_term{db_expr::column("score"), order_direction::desc}};
    const std::array<pg_named_argument, 1> named_args{pg_named_argument{"precision", db_expr::value(2)}};
    const auto local_ts = pg_expr::at_time_zone(ts, "Asia/Shanghai");
    const auto off_ts = pg_expr::at_time_zone(ts, pg_expr::interval("08:00:00"));
    win_q.select({
                     db_expr::call("row_number").over({.partition_by_ = parts, .order_by_ = w_ord}).as("rank"),
                     pg_expr::filter(pg_expr::ordered_aggregate("array_agg", agg_args, agg_ord, db_set_quantifier::all), id.is_not_null()),
                     pg_expr::within_group(db_expr::aggregate("percentile_cont", {db_expr::value(0.5)}), wg_ord),
                     pg_expr::call("round", {}, named_args),
                     pg_expr::subscript(db_expr::column("tags"), db_expr::value(1)),
                     local_ts,
                     off_ts,
                 })
        .from("events", "e")
        .join_function(pg_join_type::cross, db_expr::call("jsonb_each", {db_expr::table_column("e", "data")}), "kv", {}, {.lateral_ = true})
        .join_using(db_join_type::left, "hourly", "h", {"hour"})
        .group_by({local_ts, off_ts});
    const auto ws = win_q.compile();
    for (const std::string_view tok : {
             R"("row_number"() OVER (PARTITION BY "e"."id" ORDER BY "e"."ts" DESC))",
             R"("array_agg"("e"."id" ORDER BY "e"."ts" ASC) FILTER (WHERE ("e"."id" IS NOT NULL)))",
             R"("percentile_cont"($1) WITHIN GROUP (ORDER BY "score" DESC))",
             R"("precision" => $2)",
             R"(("tags")[$3])",
             R"(("e"."ts" AT TIME ZONE $4::text))",
             R"(("e"."ts" AT TIME ZONE CAST($5 AS INTERVAL)))",
             R"(CROSS JOIN LATERAL "jsonb_each"("e"."data") AS "kv")",
             R"(LEFT JOIN "hourly" AS "h" USING ("hour"))",
         }) {
        EXPECT_NE(ws.sql().find(tok), std::string_view::npos) << tok;
    }
    EXPECT_EQ(ws.params().size(), 5U);
    EXPECT_THROW((void)win_q.query().compile(db_driver::mariadb), std::exception);

    // Record columns, WITH ORDINALITY validation, window frames/boundaries, date_part, and empty-input rejections.
    pg_query fn_src, rec_src;
    const pg_source_column alias_cols[]{{.name_ = "key"}, {.name_ = "value"}};
    fn_src.select(db_selection::star("kv")).from_function(db_expr::call("jsonb_each", {db_expr::column("payload")}), "kv", {.lateral_ = true, .with_ordinality_ = true, .columns_ = alias_cols});
    EXPECT_NE(sql_of(fn_src).find(R"(FROM LATERAL "jsonb_each"("payload") WITH ORDINALITY AS "kv" ("key", "value"))"), std::string::npos);
    const pg_source_column rec_cols[]{{.name_ = "id", .type_ = {.data_type_ = db_data_type::integer}}, {.name_ = "name", .type_ = {.data_type_ = db_data_type::varchar, .length_ = 8}}};
    rec_src.select(db_selection::star("r")).from_function(db_expr::call("jsonb_to_record", {db_expr::value(R"({"id":1})")}), "r", {.lateral_ = true, .columns_ = rec_cols});
    EXPECT_NE(sql_of(rec_src).find(R"(AS "r" ("id" INTEGER, "name" VARCHAR(8)))"), std::string::npos);
    EXPECT_THROW((void)pg_query().select(db_selection::star("r")).from_function(db_expr::call("jsonb_to_record", {db_expr::value(R"({"id":1})")}), "r", {.with_ordinality_ = true, .columns_ = rec_cols}).compile(), std::exception);
    EXPECT_THROW((void)pg_query().select(db_selection::star("d")).from(seed, "d", {.with_ordinality_ = true}).compile(), std::exception);

    db_query groups_frame, epoch_q;
    groups_frame.select(pg_expr::over(db_expr::call("row_number"), {.frame_ = pg_window_frame_options{.kind_ = pg_window_frame::groups, .start_ = {db_frame_boundary::preceding, 2}, .end_ = {db_frame_boundary::unbounded_following, 0}}})).from("w");
    EXPECT_NE(sql_of(groups_frame).find("GROUPS BETWEEN 2 PRECEDING AND UNBOUNDED FOLLOWING"), std::string::npos);
    EXPECT_THROW((void)groups_frame.compile(db_driver::mariadb), std::exception);
    epoch_q.select(pg_expr::extract(pg_date_part::epoch, db_expr::column("created_at"))).from("w");
    EXPECT_NE(sql_of(epoch_q).find("EPOCH"), std::string::npos);
    EXPECT_THROW((void)epoch_q.compile(db_driver::mariadb), std::exception);
    EXPECT_THROW((void)(db_window_boundary{db_frame_boundary::preceding, std::int64_t{-1}}), std::exception);
    EXPECT_THROW((void)(db_window_boundary{db_frame_boundary::following, static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)()) + 1}), std::exception);
    EXPECT_THROW((void)db_query().select(db_expr::call("row_number").over({.frame_ = db_window_frame_options{.start_ = {db_frame_boundary::current_row, 1}}})).compile(db_driver::postgresql), std::exception);
    EXPECT_THROW((void)db_query().select(db_expr::call("row_number").over({.frame_ = db_window_frame_options{.start_ = {db_frame_boundary::following, 0}, .end_ = {db_frame_boundary::preceding, 0}}})).compile(db_driver::postgresql), std::exception);
    EXPECT_THROW((void)db_query::render_expression(db_expr::coalesce({}), db_driver::postgresql), std::exception);
    EXPECT_THROW((void)pg_expr::render(pg_expr::within_group(id, {})), std::exception);
    EXPECT_THROW((void)db_query().select(db_expr(db_tuple{})).compile(db_driver::postgresql), std::exception);
    const std::array<pg_named_argument, 2> dup_args{pg_named_argument{"x", db_expr::value(1)}, pg_named_argument{"x", db_expr::value(2)}};
    EXPECT_THROW((void)pg_expr::render(pg_expr::call("round", {}, dup_args)), std::exception);
}

TEST(Ruvia, pg_query_dml_distinct_on_locks_joins_set_ops_and_validation) {
    // UPDATE ... FROM, DELETE ... USING, INSERT ... SELECT, DEFAULT VALUES, ON CONFLICT variants.
    db_query src;
    src.select({db_expr::table_column("s", "id"), db_expr::table_column("s", "name")}).from("source", "s");
    db_query ins_from, defs;
    ins_from.insert_into("archive", {"id", "name"}).insert_from(src).returning({db_expr::column("id")});
    EXPECT_EQ(sql_of(ins_from), R"(INSERT INTO "archive" ("id", "name") SELECT "s"."id", "s"."name" FROM "source" AS "s" RETURNING "id")");
    defs.insert_into("cq_devices");
    EXPECT_NE(sql_of(defs).find("DEFAULT VALUES"), std::string::npos);
    EXPECT_NE(sql_of(defs, db_driver::mariadb).find("() VALUES ()"), std::string::npos);

    pg_query upd, del, upsert;
    upd.update("target", "t").set("name", db_expr::value("changed")).update_from(src, "s").where(db_expr::table_column("t", "id") == db_expr::table_column("s", "id"));
    del.delete_from("target", "t").delete_using(src, "s").where(db_expr::table_column("t", "id") == db_expr::table_column("s", "id"));
    EXPECT_NE(sql_of(upd).find(R"(UPDATE "target" AS "t" SET "name" = $1 FROM (SELECT)"), std::string::npos);
    EXPECT_NE(sql_of(del).find(R"(DELETE FROM "target" AS "t" USING (SELECT)"), std::string::npos);
    EXPECT_THROW((void)del.query().compile(db_driver::mariadb), std::exception);

    const borrowed_text target_cols[]{"id"};
    db_updates upd_set;
    upd_set.set("payload", pg_expr::json_concat(db_expr::column("payload"), db_expr::excluded("payload")));
    upsert.insert_into("events", {"id", "payload"}, "e").values({db_expr::value(1), pg_expr::jsonb_build_object({db_expr::value("ts"), pg_expr::clock_timestamp()})}).on_conflict(db_do_update{db_conflict_columns{target_cols, pg_expr::ilike(db_expr::column("kind"), "metric%")}, {.updates_ = upd_set, .update_where_ = pg_expr::json_get_text(db_expr::table_column("e", "payload"), "locked") != "true"}}).returning({db_expr::column("id")});
    const auto us = upsert.compile();
    EXPECT_NE(us.sql().find(R"("clock_timestamp"())"), std::string_view::npos);
    EXPECT_NE(us.sql().find(R"(ON CONFLICT ("id") WHERE ("kind" ILIKE )"), std::string_view::npos);
    EXPECT_NE(us.sql().find(R"(DO UPDATE SET "payload" = ("payload" || excluded."payload"))"), std::string_view::npos);
    pg_query conflict_constraint;
    conflict_constraint.insert_into("d", {"id"}).values({db_expr::value(1)}).on_conflict(db_do_nothing{db_conflict_constraint{"d_pkey"}});
    EXPECT_NE(sql_of(conflict_constraint).find(R"(ON CONSTRAINT "d_pkey" DO NOTHING)"), std::string::npos);
    db_updates upd_id;
    upd_id.excluded("id");
    conflict_constraint.on_conflict(db_do_update{db_conflict_constraint{"d_pkey"}, {.updates_ = upd_id}});
    EXPECT_NE(sql_of(conflict_constraint).find(R"(ON CONSTRAINT "d_pkey" DO UPDATE SET "id" = excluded."id")"), std::string::npos);

    // DISTINCT ON parameter reuse & signed-zero preservation.
    const auto bucket = db_expr::binary(db_expr::column("account_id"), op_type::divide, db_expr::value(10));
    pg_query dist;
    dist.select({bucket.as("bucket"), db_expr::binary(db_expr::column("account_id"), op_type::divide, db_expr::value(std::uint64_t{10})).as("u_bucket"), db_expr::column("id")}).from("events").distinct_on({bucket}).order_by(bucket).add_order_by(db_expr::column("id"), order_direction::desc);
    const auto ds = dist.compile();
    EXPECT_EQ(ds.sql(), R"(SELECT DISTINCT ON (("account_id" / $1)) ("account_id" / $1) AS "bucket", ("account_id" / $2) AS "u_bucket", "id" FROM "events" ORDER BY ("account_id" / $1) ASC, "id" DESC)");
    EXPECT_THROW((void)dist.query().compile(db_driver::mariadb), std::exception);

    const auto angle = [](double z) {
        return db_expr::call("atan2", {db_expr::value(z).cast(db_data_type::double_), db_expr::value(-1).cast(db_data_type::double_)});
    };
    pg_query zq;
    zq.select({angle(0.0).as("a"), angle(-0.0).as("b")}).distinct_on({angle(0.0)}).order_by(db_expr::column("a"));
    const auto zs = zq.compile();
    const auto zp = zs.params();
    ASSERT_EQ(zp.size(), 4U);
    EXPECT_FALSE(std::signbit(zp[0].double_value()));
    EXPECT_TRUE(std::signbit(zp[2].double_value()));

    // FULL JOIN, row locks (PG vs MariaDB), INTERSECT ALL, MariaDB NULLS LAST + CONCAT, statement-kind & dotted-alias rejections.
    pg_query full_j;
    full_j.select(db_selection::star("a")).from("a", "a").join(pg_join_type::full, "b", "b", db_expr::table_column("a", "id") == db_expr::table_column("b", "id"));
    EXPECT_NE(sql_of(full_j).find(" FULL JOIN "), std::string::npos);
    EXPECT_THROW((void)full_j.query().compile(db_driver::mariadb), std::exception);
    EXPECT_THROW((void)db_query().from("a", "a").join(db_join_type::cross, "c", "c", db_expr::column("id")).compile(db_driver::postgresql), std::exception);

    const borrowed_text ltables[]{"d"};
    pg_query lock_q;
    lock_q.select(db_selection::star("d")).from("app.devices", "d").lock({.mode_ = pg_row_lock::no_key_update, .wait_ = db_row_lock_wait::nowait, .tables_ = ltables});
    EXPECT_EQ(sql_of(lock_q), R"(SELECT "d".* FROM "app"."devices" AS "d" FOR NO KEY UPDATE OF "d" NOWAIT)");
    EXPECT_THROW((void)lock_q.query().compile(db_driver::mariadb), std::exception);
    db_query share_q, skip_q;
    share_q.select(db_selection::star()).from("d").lock({.mode_ = db_row_lock::share});
    skip_q.select(db_selection::star()).from("d").lock({.mode_ = db_row_lock::share, .wait_ = db_row_lock_wait::skip_locked});
    EXPECT_EQ(sql_of(share_q, db_driver::mariadb), "SELECT * FROM `d` LOCK IN SHARE MODE");
    EXPECT_THROW((void)skip_q.compile(db_driver::mariadb), std::exception);
    EXPECT_EQ(sql_of(skip_q), R"(SELECT * FROM "d" FOR SHARE SKIP LOCKED)");
    skip_q.lock({.wait_ = db_row_lock_wait::skip_locked});
    EXPECT_EQ(sql_of(skip_q, db_driver::mariadb), "SELECT * FROM `d` FOR UPDATE SKIP LOCKED");

    pg_query set_q;
    set_q.select(db_expr::value(1)).combine(pg_set_operation::intersect_all, src);
    EXPECT_NE(sql_of(set_q).find(" INTERSECT ALL "), std::string::npos);
    EXPECT_THROW((void)set_q.query().compile(db_driver::mariadb), std::exception);

    db_query maria_ord;
    maria_ord.select(db_expr::binary(db_expr::column("name"), op_type::concat, db_expr::value("s"))).from("user").order_by(db_expr::column("name"), order_direction::asc, db_nulls_order::last).offset(2);
    EXPECT_EQ(sql_of(maria_ord, db_driver::mariadb), "SELECT CONCAT(`name`, ?) FROM `user` ORDER BY (`name` IS NULL) ASC, `name` ASC LIMIT 18446744073709551615 OFFSET ?");

    // Statement kind change & dotted alias/CTE/lock-target rejections.
    db_query kind_q;
    kind_q.from("users", "u").where(db_expr::table_column("u", "id") == 1);
    EXPECT_THROW(kind_q.delete_from("users"), std::exception);
    EXPECT_THROW(kind_q.update("users"), std::exception);
    EXPECT_THROW(kind_q.insert_into("users"), std::exception);
    const borrowed_text dotted[]{"u.v"};
    EXPECT_THROW(pg_query().from("users", "u.v"), std::exception);
    EXPECT_THROW(pg_query().with("w.x", src), std::exception);
    EXPECT_THROW(pg_query().lock({.tables_ = dotted}), std::exception);
    EXPECT_THROW(db_query().update("users", "u.v"), std::exception);
}

TEST(Ruvia, pg_query_operators_predicates_arrays_json_tuples_and_enum_arrays) {
    // Dialect operator matrix: common vs PG-only.
    for (const auto& [op, pg_tok, m_tok] : {std::tuple{op_type::concat, " || ", "CONCAT("}, std::tuple{op_type::is_distinct_from, " IS DISTINCT FROM ", "<=>"}, std::tuple{op_type::bit_xor, " # ", " ^ "}}) {
        db_query q;
        q.select(db_expr::binary(db_expr::column("lhs"), op, db_expr::column("rhs"))).from("t");
        EXPECT_NE(sql_of(q).find(pg_tok), std::string::npos);
        EXPECT_NE(sql_of(q, db_driver::mariadb).find(m_tok), std::string::npos);
    }
    for (const auto& [op, tok] : {std::pair{pg_binary_operator::i_like, " ILIKE "}, std::pair{pg_binary_operator::json_get, " -> "}, std::pair{pg_binary_operator::array_contains, " @> "}, std::pair{pg_binary_operator::regex, " ~ "}, std::pair{pg_binary_operator::inet_contains, " >> "}}) {
        db_query q;
        q.select(pg_expr::binary(db_expr::column("lhs"), op, db_expr::column("rhs"))).from("t");
        EXPECT_NE(sql_of(q).find(tok), std::string::npos);
        EXPECT_THROW((void)q.compile(db_driver::mariadb), std::exception);
    }

    // Typed field references, JSONB/regex/array predicates, symmetric ops, vector IN, assignments, tuples.
    using probe = db_query_compile_time_split_test::dialect_probe_entity;
    const auto id_c = db_column<probe, "id">("d");
    const auto name_c = db_column<probe, "name">("d");
    const std::vector<std::int64_t> ids{10, 20};
    const std::vector<std::string> names{"ada", "grace"};
    const std::vector<std::string> tags{"core", "db"};
    db_query sym_q;
    sym_q.select({(10 - id_c).as("delta"), (3 * id_c).as("scaled")}).from("dialect_probe", "d").where((1 == id_c) && (2 != id_c) && (3 < id_c) && (4 <= id_c) && (5 > id_c) && (6 >= id_c) && id_c.in(ids) && name_c.in(names) && pg_column<probe, "tags">("d").array_contains(tags));
    const auto sym_s = sym_q.compile(db_driver::postgresql);
    for (const std::string_view tok : {R"(($1 - "d"."id") AS "delta")", R"(($3 = "d"."id"))", R"(($8 >= "d"."id"))", R"( @> CAST(ARRAY[)"}) {
        EXPECT_NE(sym_s.sql().find(tok), std::string_view::npos) << tok;
    }
    EXPECT_THROW((void)sym_q.compile(db_driver::mariadb), std::exception);

    db_predicate dyn;
    dyn.and_where(db_column<pgc_user, "department_id">("u") == db_column<pgc_dept, "id">("d"))
        .and_where(db_column<pgc_user, "nickname">("u").not_like("tmp%"))
        .and_where(pg_column<pgc_user, "nickname">("u").not_ilike("bot%"))
        .and_where(pg_column<pgc_user, "nickname">("u").iregex("^[a-z0-9]+$"))
        .and_where(db_column<pgc_user, "revision">("u").not_between(10, 20))
        .and_where(pg_column<pgc_user, "config">("u").json_contains(R"({"enabled":true})"))
        .and_where(pg_column<pgc_user, "config">("u").json_has_key("mode"))
        .and_where(pg_column<pgc_user, "config">("u").json_has_any_key({"a", "b"}))
        .and_where(pg_column<pgc_user, "config">("u").json_has_all_keys({"c", "d"}))
        .and_where(pg_column<pgc_user, "config">("u").json_text_equals("env", "prod"))
        .and_where(pg_column<pgc_user, "config">("u").json_path_text_equals({"limits", "tier"}, "gold"));
    db_query uq, upd_q;
    uq.select({db_column<pgc_user, "id">("u").select(), db_column<pgc_user, "department_id">("u").coalesce_text("")}).from("users", "u").where(dyn.expression(uq));
    const auto us = sql_of(uq);
    for (const std::string_view tok : {"NOT ILIKE", " ~* ", " ? ", " ?| CAST(ARRAY[", " ?& CAST(ARRAY[", " #>> CAST(ARRAY[", R"(COALESCE(CAST("u"."department_id" AS TEXT), )"}) {
        EXPECT_NE(us.find(tok), std::string::npos) << tok;
    }
    const std::vector<db_assignment> assigns{db_column<pgc_user, "nickname">().set("Ada"), db_column<pgc_user, "department_id">().set_null_if_empty(""), db_column<pgc_user, "revision">().increment(1), db_column<pgc_user, "updated_at">().set_now()};
    upd_q.update("users").set(assigns).where(db_column<pgc_user, "id">());
    EXPECT_EQ(sql_of(upd_q), R"(UPDATE "users" SET "nickname" = $1, "department_id" = CAST(NULLIF($2::text, $3::text) AS UUID), "revision" = ("users"."revision" + $4), "updated_at" = "now"() WHERE "users"."id")");

    // Tuple comparisons, jsonb_set, jsonb_agg FILTER, and typed array casts (UUID[], VARCHAR(32)[], CHAR(8)[], enum[]).
    const auto newer = db_tuple{db_column<pgc_alert, "observed_at_ms">().excluded(), db_column<pgc_alert, "message_id">().excluded()} > db_tuple{db_column<pgc_alert, "observed_at_ms">(), db_column<pgc_alert, "message_id">()};
    db_query aq;
    aq.select({db_expr::case_when({{newer, db_column<pgc_alert, "data">()}}, db_column<pgc_alert, "previous_data">()).as("prev"), pg_expr::jsonb_set(db_column<pgc_alert, "data">(), {"meta", "updated"}, pg_expr::jsonb_build_object({db_expr::value("at"), db_expr::now()})).as("patched"), pg_expr::filter(pg_expr::jsonb_agg(db_column<pgc_alert, "device_id">().to_expr().cast(db_data_type::text), {db_column<pgc_alert, "observed_at_ms">().to_expr().desc()}), db_column<pgc_alert, "observed_at_ms">() > 0).as("devices")}).from("alert_state").where(db_tuple{db_column<pgc_alert, "device_id">(), db_column<pgc_alert, "message_id">()}.in({db_tuple{db_expr::value("a"), db_expr::value("m1")}}).expression(aq));
    const auto as = sql_of(aq);
    EXPECT_NE(as.find(R"(ROW(excluded."observed_at_ms", excluded."message_id") > ROW("alert_state"."observed_at_ms", "alert_state"."message_id"))"), std::string::npos);
    EXPECT_NE(as.find(R"("jsonb_set"("alert_state"."data", CAST(ARRAY[)"), std::string::npos);
    EXPECT_NE(as.find(R"(ROW("alert_state"."device_id", "alert_state"."message_id") IN (ROW()"), std::string::npos);

    using namespace pg_enum_array_regression_test;
    auto check_array = [](const db_predicate& pred, std::string_view tbl, std::string_view expected_sql) {
        db_query q;
        q.from(tbl).where(pred.expression(q));
        EXPECT_EQ(sql_of(q), expected_sql);
    };
    check_array(pg_column<pgc_uuids, "tags">().array_overlap({"12345678-1234-1234-1234-123456789abc"}), "uuid_tags", R"(SELECT * FROM "uuid_tags" WHERE ("uuid_tags"."tags" && CAST(ARRAY[$1] AS UUID[])))");
    check_array(pg_column<pgc_codes, "values">().array_contains({"zone-a"}), "codes", R"(SELECT * FROM "codes" WHERE ("codes"."values" @> CAST(ARRAY[$1] AS VARCHAR(32)[])))");
    check_array(pg_column<pgc_chars, "values">().array_contains({"zone-a"}), "char_codes", R"(SELECT * FROM "char_codes" WHERE ("char_codes"."values" @> CAST(ARRAY[$1] AS CHAR(8)[])))");
    const auto roles = pg_column<role_members_entity, "roles">();
    check_array(roles.array_contains({user_role::editor, user_role::admin}), "role_members", R"(SELECT * FROM "role_members" WHERE ("role_members"."roles" @> CAST(ARRAY[$1, $2] AS "user_role"[])))");
    check_array(roles.array_contained_by({}), "role_members", R"(SELECT * FROM "role_members" WHERE ("role_members"."roles" <@ CAST(ARRAY[] AS "user_role"[])))");
    check_array(pg_column<qualified_role_members_entity, "roles">().array_contains({user_role::admin}), "qualified_role_members", R"(SELECT * FROM "qualified_role_members" WHERE ("qualified_role_members"."roles" @> CAST(ARRAY[$1] AS "app"."user_role"[])))");
}

TEST(Ruvia, pg_query_state_cloning_and_backtick_operator) {
    db_query state;
    EXPECT_TRUE(state.returns_rows() && !state.has_where() && !state.has_grouping());
    state.select(db_expr::value(1)).from("d").limit(5).offset(2);
    EXPECT_THROW(state.limit(std::int64_t{-1}), std::exception);
    EXPECT_THROW(state.offset((std::numeric_limits<std::int64_t>::min)()), std::exception);
    auto clone = state.clone();
    EXPECT_EQ(sql_of(clone), sql_of(state));
    db_query moved = std::move(clone);
    EXPECT_THROW((void)clone.returns_rows(), std::exception);
    EXPECT_TRUE(moved.returns_rows());

    // Backtick in PostgreSQL is an operator, not a quote delimiter.
    EXPECT_THROW((void)db_query().select(db_expr::raw_sql("a ` $1")).from("items").compile(db_driver::postgresql), std::exception);
    EXPECT_EQ(sql_of(db_query().select(db_expr::raw_sql("a ` b")).from("items")), R"(SELECT (a ` b) FROM "items")");
    const auto check_pg = [](const db_executor& db) -> task<db_rows> {
        return db.query<"SELECT a ` $1 FROM items", db_driver::postgresql>(42);
    };
    const auto check_any = [](const db_executor& db) -> task<db_rows> {
        return db.query<"SELECT a ` $1 FROM items">(42);
    };
    (void)check_pg;
    (void)check_any;
}

}  // namespace
