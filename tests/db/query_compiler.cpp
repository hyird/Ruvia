#include <array>
#include <cfloat>
#include <cstdint>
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

#include "ruvia/db_entity.h"
#include "ruvia/db_query.h"

namespace {
using namespace ruvia;
using op_type = db_binary_operator;

RUVIA_MODEL(qc_device, RUVIA_DB_TABLE("device"), RUVIA_REQUIRED_FIELD(id, std::int64_t), RUVIA_REQUIRED_FIELD(name, std::string));
RUVIA_MODEL(qc_projection_schema, RUVIA_REQUIRED_FIELD(id, std::int64_t), RUVIA_REQUIRED_FIELD(label, std::string));

static_assert(!std::is_constructible_v<db_expr, db_expression, std::string>);
static_assert(std::is_constructible_v<db_expr, db_expression, const std::string&>);
static_assert(std::is_constructible_v<db_expr, db_expression, std::string_view>);
static_assert(!std::is_constructible_v<query_row_count, bool>);
static_assert(!std::is_constructible_v<query_row_count, char>);
static_assert(std::is_same_v<decltype(db_lock_options::wait_), db_row_lock_wait>);
static_assert(!std::is_default_constructible_v<db_conflict_options>);
static_assert(!std::is_constructible_v<db_conflict_target, db_conflict_columns, db_conflict_constraint>);
static_assert(!std::is_constructible_v<db_conflict_constraint, borrowed_text, db_predicate>);
static_assert(!std::is_constructible_v<db_do_nothing, db_conflict_target, db_conflict_update>);
static_assert(!std::is_constructible_v<db_do_nothing, db_any_unique_key>);
static_assert(!std::is_constructible_v<db_do_update, db_any_unique_key, db_conflict_update>);
static_assert(!std::is_constructible_v<decltype(db_conflict_update::updates_), db_updates&&>);
static_assert(db_entity<qc_device> && db_projection<qc_device>);
static_assert(!db_entity<qc_projection_schema> && db_projection<qc_projection_schema>);
static_assert(db_table_name<qc_device>() == "device");
static_assert(db_column<qc_device, "id">().name() == "id");
static_assert(db_column<qc_device, "name">().name() == "name");

std::string sql_of(const db_query& q, db_driver driver = db_driver::postgresql, db_parameter_mode mode = db_parameter_mode::bound) {
    const auto stmt = q.compile(driver, mode);
    return std::string(stmt.sql());
}

TEST(Ruvia, db_query_parameters_ownership_limits_and_floating_overflow) {
    const auto stmt = [] {
        db_query q;
        const std::string text(128, 'x');
        q.select({db_expr::value(text), db_expr::value(-42), db_expr::value((std::numeric_limits<std::uint64_t>::max)()), db_expr::value(1.25), db_expr::value(true)});
        return q.compile(db_driver::postgresql);
    }();
    const db_value null_v(nullptr);
    EXPECT_EQ(null_v.type(), db_value_type::null);
    EXPECT_THROW((void)null_v.text(), std::bad_variant_access);
    const auto params = stmt.params();
    ASSERT_EQ(params.size(), 5U);
    EXPECT_EQ(params[0].text(), std::string(128, 'x'));
    EXPECT_EQ(params[1].signed_value(), -42);
    EXPECT_EQ(params[2].unsigned_value(), (std::numeric_limits<std::uint64_t>::max)());
    EXPECT_EQ(params[3].double_value(), 1.25);
    EXPECT_TRUE(params[4].bool_value());
    EXPECT_THROW((void)params[0].signed_value(), std::bad_variant_access);
    EXPECT_THROW((void)params[1].unsigned_value(), std::bad_variant_access);

    // Value ownership across expression re-import and db_value copies.
    for (const bool via_expr : {false, true}) {
        db_query dst, other;
        const auto expr = db_expr::value(params[0]);
        dst.select(via_expr ? db_expr(expr.expression(other)) : expr);
        const auto c = dst.compile(db_driver::postgresql);
        ASSERT_EQ(c.params().size(), 1U);
        EXPECT_EQ(c.params()[0].text(), std::string(128, 'x'));
    }
    std::optional<db_value> copied;
    {
        db_query q;
        q.select(db_expr::value(std::string(4096, 'v')));
        const auto c = q.compile(db_driver::postgresql);
        copied.emplace(c.params()[0]);
    }
    const db_value second(*copied);
    EXPECT_EQ(second.text(), std::string(4096, 'v'));

    // Long double finite overflow rejected; in-range long double matches double.
#if LDBL_MAX_EXP > DBL_MAX_EXP
    EXPECT_THROW((void)db_value((std::numeric_limits<long double>::max)()), std::out_of_range);
    EXPECT_THROW((void)db_value(-(std::numeric_limits<long double>::max)()), std::out_of_range);
#endif
    const auto dmax = (std::numeric_limits<double>::max)();
    db_query ld_q, d_q;
    ld_q.select({db_expr::value(db_value(1.5L)), db_expr::value(db_value(static_cast<long double>(dmax))), db_expr::value(db_value(-static_cast<long double>(dmax)))});
    d_q.select({db_expr::value(1.5), db_expr::value(dmax), db_expr::value(-dmax)});
    for (const auto driver : {db_driver::postgresql, db_driver::mariadb}) {
        EXPECT_EQ(sql_of(ld_q, driver, db_parameter_mode::literal), sql_of(d_q, driver, db_parameter_mode::literal));
    }

    // Wire-order binding, zero limit, INT64_MAX boundary, and > INT64_MAX rejection.
    constexpr auto i64_max = static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)());
    db_query wire;
    const auto id = db_expr::table_column("u", "id");
    wire.select(db_expr::value(9)).from("users", "u").where(db_expr::binary(id, op_type::equal, db_expr::value("O'Reilly $1 ?"))).order_by(id, order_direction::desc).limit(0).lock({.wait_ = db_row_lock_wait::nowait});
    const auto wire_s = wire.compile(db_driver::postgresql);
    EXPECT_EQ(wire_s.sql(), R"(SELECT $1 FROM "users" AS "u" WHERE ("u"."id" = $2) ORDER BY "u"."id" DESC LIMIT $3 FOR UPDATE NOWAIT)");
    EXPECT_EQ(wire_s.params().size(), 3U);

    db_query boundary;
    boundary.from("device").limit(i64_max).offset(i64_max);
    const auto pg_b = boundary.compile(db_driver::postgresql);
    EXPECT_EQ(pg_b.sql(), R"(SELECT * FROM "device" LIMIT $1 OFFSET $2)");
    EXPECT_EQ(pg_b.params()[0].signed_value(), (std::numeric_limits<std::int64_t>::max)());
    const auto m_b = boundary.compile(db_driver::mariadb);
    EXPECT_EQ(m_b.sql(), "SELECT * FROM `device` LIMIT ? OFFSET ?");
    EXPECT_EQ(m_b.params()[0].unsigned_value(), i64_max);
    for (const std::uint64_t bad : {i64_max + std::uint64_t{1}, (std::numeric_limits<std::uint64_t>::max)()}) {
        EXPECT_THROW(boundary.limit(bad), std::invalid_argument);
        EXPECT_THROW(boundary.offset(bad), std::invalid_argument);
    }
}

TEST(Ruvia, db_query_raw_sql_identifiers_quoting_like_and_collation) {
    // Raw SQL parameter binding, comment-token spacing, and positional $n rejection.
    db_query target;
    target.update("device").set("payload", db_expr::raw_sql({"jsonb_set(", ", '{label}', to_jsonb(", "::text))"}, {db_expr::column("payload"), db_expr::value("x'); DELETE FROM device; --")})).returning({db_expr::column("id")});
    const auto s = target.compile(db_driver::postgresql);
    EXPECT_EQ(s.sql(), R"(UPDATE "device" SET "payload" = (jsonb_set("payload", '{label}', to_jsonb($1::text))) RETURNING "id")");
    EXPECT_EQ(s.params().size(), 1U);
    EXPECT_THROW(target.where(db_expr::raw_sql({"one"}, {db_expr::value(1)})), std::invalid_argument);
    EXPECT_THROW(target.where(db_expr::raw_sql(std::string_view("x\0y", 3))), std::invalid_argument);

    for (const auto driver : {db_driver::postgresql, db_driver::mariadb}) {
        EXPECT_EQ(db_query::render_expression(db_expr::raw_sql({"(10 -", ")"}, {db_expr::value(-5)}), driver), "((10 - -5))");
        EXPECT_EQ(db_query::render_expression(db_expr::raw_sql({"10 /", ""}, {db_expr::star()}), driver), "(10 / *)");
    }
    db_query pos, trailing, ident_dollar;
    pos.select(db_expr::raw_sql({"$1 + ", ""}, {db_expr::value(1)}));
    trailing.select(db_expr::raw_sql({"", " = $2"}, {db_expr::value(1)}));
    ident_dollar.select(db_expr::raw_sql("price$1")).from("items");
    EXPECT_THROW((void)pos.compile(db_driver::postgresql), std::invalid_argument);
    EXPECT_THROW((void)trailing.compile(db_driver::postgresql), std::invalid_argument);
    EXPECT_EQ(sql_of(pos, db_driver::postgresql, db_parameter_mode::literal), "SELECT ($1 + 1)");
    EXPECT_EQ(sql_of(pos, db_driver::mariadb), "SELECT ($1 + ?)");
    EXPECT_EQ(sql_of(ident_dollar), R"(SELECT (price$1) FROM "items")");

    // Native functions, injection-safe identifier quoting, PG 63-byte vs MariaDB 64-char limits, UTF-8, COLLATE, LIKE escaping.
    db_query fn_q;
    const db_order_term win_ord[]{{db_expr::table_column("s", "id"), order_direction::asc}};
    fn_q.select({db_expr::aggregate("count", {db_expr::star()}), db_expr::aggregate("sum", {db_expr::table_column("s", "amount")}), db_expr::call("row_number").over({.order_by_ = win_ord}), db_expr::call("lower", {db_expr::table_column("s", "name")})}).from("sales", "s");
    EXPECT_EQ(sql_of(fn_q), R"(SELECT "count"(*), "sum"("s"."amount"), "row_number"() OVER (ORDER BY "s"."id" ASC), "lower"("s"."name") FROM "sales" AS "s")");
    const auto m_fn = sql_of(fn_q, db_driver::mariadb);
    EXPECT_NE(m_fn.find("count(*)"), std::string::npos);
    EXPECT_EQ(m_fn.find("`count`"), std::string::npos);
    EXPECT_NE(m_fn.find("lower(`s`.`name`)"), std::string::npos);

    db_query dangerous;
    const auto dcol = db_expr::table_column("tenant.schema", "name\"; DROP TABLE users --");
    dangerous.select({db_expr::call("pkg.weird\"function", {dcol}), db_expr::call("weird`fn--", {dcol})}).from("tenant.schema", "s");
    EXPECT_NE(sql_of(dangerous).find(R"("tenant"."schema"."name""; DROP TABLE users --")"), std::string::npos);
    EXPECT_NE(sql_of(dangerous, db_driver::mariadb).find("`weird``fn--`"), std::string::npos);
    EXPECT_THROW((void)db_query().select(db_expr::column(std::string_view("bad\0name", 8))), std::invalid_argument);

    db_query overlong;
    overlong.select(db_expr::call(std::string(65, 'x'))).from("events");
    EXPECT_THROW((void)overlong.compile(db_driver::postgresql), std::invalid_argument);
    EXPECT_THROW((void)overlong.compile(db_driver::mariadb), std::invalid_argument);
    std::string accented;
    for (int i = 0; i < 64; ++i) {
        accented += "\xC3\xA9";
    }
    db_query acc_q, acc_over, bad_utf8;
    acc_q.select(db_expr::call(accented)).from("events");
    acc_over.select(db_expr::call(accented + "x")).from("events");
    bad_utf8.select(db_expr::call("bad\xC3name")).from("events");
    EXPECT_NE(sql_of(acc_q, db_driver::mariadb).find(accented), std::string::npos);
    EXPECT_THROW((void)acc_q.compile(db_driver::postgresql), std::invalid_argument);
    EXPECT_THROW((void)acc_over.compile(db_driver::mariadb), std::invalid_argument);
    EXPECT_THROW((void)bad_utf8.compile(db_driver::mariadb), std::invalid_argument);

    for (const std::string_view bad_col : {"a..b", "a.", ".b"}) {
        EXPECT_THROW((void)db_query().select(db_expr::column("name").collate(bad_col)), std::invalid_argument);
    }
    EXPECT_EQ(db_query::render_expression(db_expr::column("name").collate("pg_catalog.C"), db_driver::postgresql), R"(("name" COLLATE "pg_catalog"."C"))");

    const auto pat = "%" + escape_like_pattern(R"(A%_\O'Reilly)") + "%";
    EXPECT_TRUE(escape_like_pattern("").empty());
    for (const auto driver : {db_driver::postgresql, db_driver::mariadb}) {
        db_query lq;
        lq.select(db_expr::column("name")).from("device").where(db_column<qc_device, "name">().like(pat));
        const auto ls = lq.compile(driver);
        EXPECT_EQ(ls.params().front().text(), R"(%A\%\_\\O'Reilly%)");
    }
}

TEST(Ruvia, db_query_dml_set_insert_widening_upsert_returning_and_set_ops) {
    // Batch set strong exception guarantee & last-duplicate wins.
    for (const auto driver : {db_driver::postgresql, db_driver::mariadb}) {
        db_query q;
        q.update("accounts").set("balance", db_expr::value(100)).where(db_expr::binary(db_expr::column("id"), op_type::equal, db_expr::value(7)));
        const auto before = sql_of(q, driver, db_parameter_mode::literal);
        EXPECT_THROW(q.set({{"balance", db_expr::value(0)}, {"", db_expr::value(1)}}), std::invalid_argument);
        EXPECT_EQ(sql_of(q, driver, db_parameter_mode::literal), before);
        q.set({{"balance", db_expr::value(1)}, {"revision", db_expr::value(2)}, {"balance", db_expr::value(3)}});
        EXPECT_EQ(sql_of(q, driver, db_parameter_mode::literal), driver == db_driver::postgresql ? R"(UPDATE "accounts" SET "balance" = 3, "revision" = 2 WHERE ("id" = 7))" : "UPDATE `accounts` SET `balance` = 3, `revision` = 2 WHERE (`id` = 7)");
    }

    // Insert widening, rejected batch preservation, and shared parameter reuse.
    db_query ins;
    ins.insert_into("pairs", {"a"}).values({db_expr::value(11)});
    const auto ins_orig = sql_of(ins, db_driver::postgresql, db_parameter_mode::literal);
    const std::array<std::string_view, 1> col_b{"b"};
    const std::array val_22{db_expr::value(22)};
    db_query src;
    src.select(db_expr::value(9));
    EXPECT_THROW(ins.insert_into("pairs", {"b"}), std::exception);
    EXPECT_THROW(ins.insert_rows(col_b, val_22, 2), std::exception);
    EXPECT_THROW(ins.insert_from(src), std::exception);
    EXPECT_EQ(sql_of(ins, db_driver::postgresql, db_parameter_mode::literal), ins_orig);
    ins.insert_rows(col_b, val_22, 1);
    const auto shared = db_expr::value(33).expression(ins);
    const std::array<std::string_view, 2> extra_cols{"c", "a"};
    const std::array extra_vals{db_expr(shared), db_expr::value(44), db_expr(shared), db_expr::value(55)};
    ins.insert_rows(extra_cols, extra_vals, 2);
    EXPECT_EQ(sql_of(ins.clone()), R"(INSERT INTO "pairs" ("a", "b", "c") VALUES ($1, DEFAULT, DEFAULT), (DEFAULT, $2, DEFAULT), ($3, DEFAULT, $4), ($5, DEFAULT, $4))");
    EXPECT_EQ(sql_of(ins, db_driver::mariadb, db_parameter_mode::literal), "INSERT INTO `pairs` (`a`, `b`, `c`) VALUES (11, DEFAULT, DEFAULT), (DEFAULT, 22, DEFAULT), (44, DEFAULT, 33), (55, DEFAULT, 33)");

    // Bulk upsert & RETURNING rules (PG vs MariaDB).
    db_query pg_ups;
    const borrowed_text conflict_cols[]{"id"};
    db_updates pg_upd;
    pg_upd.set("revision", db_expr::table_column("excluded", "revision")).excluded("id");
    pg_ups.insert_into("device", {"id", "revision"}, "d").values({db_expr::value(7), db_expr::value(2)}).values({db_expr::value(8), db_expr::default_value()}).on_conflict(db_do_update{db_conflict_columns{conflict_cols}, {.updates_ = pg_upd, .update_where_ = db_expr::table_column("excluded", "revision") > db_expr::table_column("d", "revision")}}).returning({db_expr::column("id")});
    const auto pg_ups_s = pg_ups.clone().compile(db_driver::postgresql);
    EXPECT_EQ(pg_ups_s.sql(), R"(INSERT INTO "device" AS "d" ("id", "revision") VALUES ($1, $2), ($3, DEFAULT) ON CONFLICT ("id") DO UPDATE SET "revision" = "excluded"."revision", "id" = excluded."id" WHERE ("excluded"."revision" > "d"."revision") RETURNING "id")");
    EXPECT_TRUE(pg_ups_s.returns_rows());
    EXPECT_THROW((void)pg_ups.compile(db_driver::mariadb), std::exception);
    EXPECT_THROW((void)db_conflict_columns(std::span<const borrowed_text>{}), std::invalid_argument);
    EXPECT_THROW((void)db_conflict_constraint(""), std::invalid_argument);
    db_query ignore;
    ignore.insert_into("device", {"id"}).values({db_expr::value(1)}).on_conflict(db_do_nothing{});
    EXPECT_EQ(sql_of(ignore), R"(INSERT INTO "device" ("id") VALUES ($1) ON CONFLICT DO NOTHING)");
    ignore.on_conflict(db_do_nothing{db_conflict_columns{conflict_cols, db_expr::column("active") == true}});
    EXPECT_EQ(sql_of(ignore.clone()), R"(INSERT INTO "device" ("id") VALUES ($1) ON CONFLICT ("id") WHERE ("active" = $2) DO NOTHING)");

    db_query m_ups, m_del, m_upd;
    db_updates m_set;
    m_set.excluded("revision");
    m_ups.insert_into("device", {"id", "revision"}).values({db_expr::value(7), db_expr::value(2)}).on_conflict(db_any_unique_key{.updates_ = m_set}).returning({db_expr::column("id"), db_expr::column("revision").as("rev")});
    EXPECT_EQ(sql_of(m_ups.clone(), db_driver::mariadb), "INSERT INTO `device` (`id`, `revision`) VALUES (?, ?) ON DUPLICATE KEY UPDATE `revision` = VALUES(`revision`) RETURNING `id`, `revision` AS `rev`");
    m_set.excluded("revision");
    EXPECT_THROW(m_ups.on_conflict(db_any_unique_key{.updates_ = m_set}), std::invalid_argument);
    const db_updates::entry invalid[]{{"revision", db_expr{}}};
    EXPECT_THROW(m_ups.on_conflict(db_any_unique_key{.updates_ = invalid}), std::invalid_argument);
    EXPECT_THROW((void)m_ups.compile(db_driver::postgresql), std::invalid_argument);
    m_del.delete_from("device").where(db_expr::binary(db_expr::column("id"), op_type::equal, db_expr::value(7))).returning({db_expr::column("id")});
    EXPECT_EQ(sql_of(m_del, db_driver::mariadb), "DELETE FROM `device` WHERE (`id` = ?) RETURNING `id`");
    m_upd.update("device").set("revision", db_expr::value(3)).returning({db_expr::column("id")});
    EXPECT_TRUE(m_upd.compile(db_driver::postgresql).returns_rows());
    EXPECT_THROW((void)m_upd.compile(db_driver::mariadb), std::exception);

    // Set operations preserve grouping and nested limits.
    db_query f, s2, t;
    f.select(db_expr::value(1));
    s2.select(db_expr::value(2)).limit(1);
    t.select(db_expr::value(3));
    f.combine(db_set_operation::union_all, s2).combine(db_set_operation::intersect, t).limit(4);
    EXPECT_EQ(sql_of(f), "(SELECT $1 UNION ALL (SELECT $2 LIMIT $3)) INTERSECT (SELECT $4) LIMIT $5");
    EXPECT_EQ(sql_of(f, db_driver::mariadb), "(SELECT ? UNION ALL (SELECT ? LIMIT ?)) INTERSECT (SELECT ?) LIMIT ?");
}

TEST(Ruvia, db_query_union_all_flat_runs_and_operand_scopes) {
    db_query rows, second, third;
    rows.select(db_expr::value(7));
    second.select(db_expr::value(3));
    third.select(db_expr::value(19));
    rows.combine(db_set_operation::union_all, second).combine(db_set_operation::union_all, std::move(third)).combine(db_set_operation::union_all, second);
    db_query nested;
    nested.select(db_expr::null()).combine(db_set_operation::union_all, rows);
    for (const auto driver : {db_driver::postgresql, db_driver::mariadb}) {
        const auto stmt = rows.compile(driver);
        EXPECT_EQ(stmt.sql(), driver == db_driver::postgresql ? "SELECT $1 UNION ALL SELECT $2 UNION ALL SELECT $3 UNION ALL SELECT $4" : "SELECT ? UNION ALL SELECT ? UNION ALL SELECT ? UNION ALL SELECT ?");
        constexpr std::array expected{7, 3, 19, 3};
        ASSERT_EQ(stmt.params().size(), expected.size());
        for (std::size_t i = 0; i < expected.size(); ++i) {
            EXPECT_EQ(stmt.params()[i].signed_value(), expected[i]);
        }
        EXPECT_EQ(sql_of(nested, driver, db_parameter_mode::literal), "SELECT NULL UNION ALL (SELECT 7 UNION ALL SELECT 3 UNION ALL SELECT 19 UNION ALL SELECT 3)");
    }

    // Each local clause needs its own scope; the final ORDER BY/LIMIT apply to all branches.
    const auto id = db_expr::column("id");
    db_query seed, scoped, ordered, skipped, combined;
    seed.select(db_expr::value(5).as("id"));
    scoped.with("seed", seed).from("seed");
    ordered.from("recent").order_by(id, order_direction::desc);
    skipped.from("archived").offset(2);
    combined.from("active").combine(db_set_operation::union_all, scoped).combine(db_set_operation::union_all, ordered).combine(db_set_operation::union_all, skipped).order_by(id).limit(8);
    EXPECT_EQ(sql_of(combined), R"(SELECT * FROM "active" UNION ALL (WITH "seed" AS (SELECT $1 AS "id") SELECT * FROM "seed") UNION ALL (SELECT * FROM "recent" ORDER BY "id" DESC) UNION ALL (SELECT * FROM "archived" OFFSET $2) ORDER BY "id" ASC LIMIT $3)");
    EXPECT_EQ(sql_of(combined, db_driver::mariadb), "SELECT * FROM `active` UNION ALL (WITH `seed` AS (SELECT ? AS `id`) SELECT * FROM `seed`) UNION ALL (SELECT * FROM `recent` ORDER BY `id` DESC) UNION ALL (SELECT * FROM `archived` LIMIT 18446744073709551615 OFFSET ?) ORDER BY `id` ASC LIMIT ?");

    db_query jobs, locked;
    locked.from("pending").lock({});
    jobs.from("ready").combine(db_set_operation::union_all, locked);
    EXPECT_EQ(sql_of(jobs, db_driver::mariadb), "SELECT * FROM `ready` UNION ALL (SELECT * FROM `pending` FOR UPDATE)");
}

TEST(Ruvia, db_query_parameter_typing_literals_bitwise_unary_and_null_semantics) {
    // Numeric predicates & count parameter typing.
    db_query num_q;
    const auto two = db_expr::value(2);
    num_q.select({db_expr::binary(two, op_type::less, db_expr::value(10)), db_expr(two.between(1, 10)), db_expr::binary(two, op_type::in, db_expr::list({db_expr::value(2.0), db_expr::value(std::uint64_t{7})})), db_expr::count(db_expr::value("item"), db_set_quantifier::distinct)});
    EXPECT_EQ(sql_of(num_q), R"(SELECT ($1::int8 < $2::int8), ($3::int8 BETWEEN $4::int8 AND $5::int8), ($6::int8 IN ($7::float8, $8::numeric)), "count"(DISTINCT $9::text))");
    EXPECT_EQ(sql_of(num_q, db_driver::mariadb), "SELECT (? < ?), (? BETWEEN ? AND ?), (? IN (?, ?)), count(DISTINCT ?)");

    // Literal doubles keep float8/DOUBLE type; unary minus keeps negative literals out of `--` comments.
    db_query dbl_q;
    dbl_q.select({db_expr::binary(db_expr::column("qty"), op_type::divide, db_expr::value(2.0)), db_expr::value(2.5), db_expr::value(-0.5), db_expr::value(1e20)}).from("items");
    EXPECT_EQ(sql_of(dbl_q, db_driver::postgresql, db_parameter_mode::literal), R"(SELECT ("qty" / CAST('2' AS DOUBLE PRECISION)), CAST('2.5' AS DOUBLE PRECISION), CAST('-0.5' AS DOUBLE PRECISION), CAST('1e+20' AS DOUBLE PRECISION) FROM "items")");
    EXPECT_EQ(sql_of(dbl_q, db_driver::mariadb, db_parameter_mode::literal), "SELECT (`qty` / 2e0), 2.5e0, -0.5e0, 1e+20 FROM `items`");
    EXPECT_EQ(db_query::render_expression(db_expr::unary(db_unary_operator::negate, db_expr::value(-2.0)), db_driver::mariadb), "(- -2e0)");
    for (const auto driver : {db_driver::postgresql, db_driver::mariadb}) {
        EXPECT_EQ(db_query::render_expression(db_expr::unary(db_unary_operator::negate, db_expr::value(-5)), driver), "(- -5)");
        EXPECT_EQ(db_query::render_expression(db_expr::unary(db_unary_operator::bit_not, db_expr::value(-5)), driver), driver == db_driver::postgresql ? "(~ (-5)::int8)" : "(~ -5)");
    }

    // Bitwise PG int8 overloads, overflow rejection (> INT64_MAX), and column/explicit-cast contexts.
    for (const auto& [val, lit] : {std::pair{db_value((std::numeric_limits<std::int64_t>::min)()), std::string_view("-9223372036854775808")}, std::pair{db_value(static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)())), std::string_view("9223372036854775807")}}) {
        db_query bq;
        const auto op = db_expr::value(val), mask = db_expr::value(std::uint64_t{1});
        bq.select({db_expr::binary(op, op_type::bit_and, mask), db_expr::binary(op, op_type::bit_or, mask), db_expr::binary(op, op_type::bit_xor, mask), db_expr::unary(db_unary_operator::bit_not, op)});
        EXPECT_EQ(sql_of(bq), "SELECT ($1::int8 & $2::int8), ($3::int8 | $4::int8), ($5::int8 # $6::int8), (~ $7::int8)");
        EXPECT_NE(sql_of(bq, db_driver::postgresql, db_parameter_mode::literal).find("(" + std::string(lit) + ")::int8"), std::string::npos);
    }
    const auto overflow_val = static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)()) + 1;
    for (const auto mode : {db_parameter_mode::bound, db_parameter_mode::literal}) {
        for (const auto op : {op_type::bit_and, op_type::bit_or, op_type::bit_xor}) {
            db_query q1, q2;
            q1.select(db_expr::binary(db_expr::value(overflow_val), op, db_expr::value(std::uint64_t{1})));
            q2.select(db_expr::binary(db_expr::value(std::uint64_t{1}), op, db_expr::value(overflow_val)));
            EXPECT_THROW((void)q1.compile(db_driver::postgresql, mode), std::invalid_argument);
            EXPECT_THROW((void)q2.compile(db_driver::postgresql, mode), std::invalid_argument);
        }
        for (const auto fn : {"bit_and", "bit_or", "bit_xor"}) {
            db_query aq;
            aq.select(db_expr::aggregate(fn, {db_expr::value(overflow_val)}));
            EXPECT_THROW((void)aq.compile(db_driver::postgresql, mode), std::invalid_argument);
        }
        db_query uq, rq;
        const auto ov = db_expr::value(overflow_val);
        uq.select(db_expr::unary(db_unary_operator::bit_not, ov));
        rq.select({db_expr::coalesce({ov, ov}), db_expr::unary(db_unary_operator::bit_not, ov)});
        EXPECT_THROW((void)uq.compile(db_driver::postgresql, mode), std::invalid_argument);
        EXPECT_THROW((void)rq.compile(db_driver::postgresql, mode), std::invalid_argument);
    }
    db_query bit_ctx;
    const auto umax = db_expr::value((std::numeric_limits<std::uint64_t>::max)());
    const auto cast_v = umax.cast(db_type_definition{.custom_name_ = "app_flags"});
    bit_ctx.select({db_expr::binary(db_expr::column("flags"), op_type::bit_and, umax), db_expr::binary(cast_v, op_type::bit_xor, umax), db_expr::unary(db_unary_operator::bit_not, cast_v)}).from("items");
    EXPECT_EQ(sql_of(bit_ctx), R"(SELECT ("flags" & $1), (CAST($2 AS "app_flags") # $3), (~ CAST($4 AS "app_flags")) FROM "items")");

    // NULL comparisons, empty IN/NOT IN, unary operators, literal string escaping, and empty operand rejection.
    db_query null_q;
    const auto id = db_expr::column("id");
    null_q.select({db_expr::binary(id, op_type::equal, db_expr::null()), db_expr::binary(db_expr::null(), op_type::not_equal, id), db_expr::binary(id, op_type::in, db_expr::list({})), db_expr::binary(id, op_type::not_in, db_expr::list({}))}).from("devices");
    EXPECT_EQ(sql_of(null_q), R"(SELECT ("id" IS NULL), ("id" IS NOT NULL), FALSE, TRUE FROM "devices")");
    const auto v7 = db_expr::value(7);
    for (const auto driver : {db_driver::postgresql, db_driver::mariadb}) {
        db_query a, b;
        a.select(db_expr(v7 == nullptr));
        b.select(db_expr::unary(db_unary_operator::is_null, v7));
        EXPECT_EQ(sql_of(a, driver), sql_of(b, driver));
        db_query c, d;
        c.select(db_expr(db_expr::null() != v7));
        d.select(db_expr::unary(db_unary_operator::is_not_null, v7));
        EXPECT_EQ(sql_of(c, driver), sql_of(d, driver));
    }
    EXPECT_EQ(db_query::render_expression(db_expr::value("O'Reilly"), db_driver::postgresql), "E'O''Reilly'");
    EXPECT_EQ(db_query::render_expression(db_expr::value("O'Reilly"), db_driver::mariadb), "CONVERT(X'4f275265696c6c79' USING utf8mb4)");
    EXPECT_THROW((void)db_query::render_expression(db_expr::unary(db_unary_operator::not_, {}), db_driver::postgresql), std::exception);
    EXPECT_THROW((void)db_query::render_expression(db_expr::binary({}, op_type::equal, db_expr::value(1)), db_driver::postgresql), std::exception);
}

TEST(Ruvia, db_query_expression_import_and_correlated_subquery_scoping) {
    // 1. Correlated subquery qualifier rewrite without mutating source.
    {
        db_query sub, main_q;
        sub.select(db_expr::value(1)).from("orders", "o").where(db_expr::binary(db_expr::table_column("o", "user_id"), op_type::equal, db_expr::table_column("users", "id")));
        main_q.select(db_expr::table_column("u", "id")).from("users", "u").where(db_predicate::exists(sub).expression(main_q, "users", "u"));
        EXPECT_EQ(sql_of(main_q), R"(SELECT "u"."id" FROM "users" AS "u" WHERE EXISTS (SELECT $1 FROM "orders" AS "o" WHERE ("o"."user_id" = "u"."id")))");
    }

    // 2. Schema-qualified local bindings (FROM and JOIN) and nested shadowing are preserved.
    for (const std::string_view qual : {"users", "public.users"}) {
        db_query sub, main_q;
        sub.select(db_expr::value(1)).from("public.users").where(db_expr::binary(db_expr::table_column(qual, "id"), op_type::equal, db_expr::value(10)));
        main_q.select(db_expr::table_column("u", "id")).from("users", "u").where(db_predicate::exists(sub).expression(main_q, qual, "u"));
        const auto expected_col = qual == "users" ? R"("users"."id")" : R"("public"."users"."id")";
        EXPECT_NE(sql_of(main_q).find(expected_col), std::string::npos);
    }
    {
        db_query inner, middle, main_q;
        inner.select(db_expr::value(1)).from("orders", "u").where(db_expr::binary(db_expr::table_column("u", "user_id"), op_type::equal, db_expr::table_column("users", "id")));
        middle.select(db_expr::table_column("users", "id")).from("public.users").where(db_predicate::exists(inner));
        main_q.select(db_expr::table_column("u", "id")).from("users", "u").where(db_predicate::exists(middle).expression(main_q, "users", "u"));
        EXPECT_EQ(sql_of(main_q), R"(SELECT "u"."id" FROM "users" AS "u" WHERE EXISTS (SELECT "users"."id" FROM "public"."users" WHERE EXISTS (SELECT $1 FROM "orders" AS "u" WHERE ("u"."user_id" = "users"."id"))))");
    }
    {
        db_query inner, middle, main_q;
        inner.select(db_expr::table_column("users", "id")).from("items", "i");
        middle.select(db_expr::table_column("o", "id")).from("orders", "o").where(db_predicate::exists(inner));
        main_q.select(db_expr::table_column("u", "id")).from("users", "u").where(db_predicate::exists(middle).expression(main_q, "users", "u"));
        EXPECT_EQ(sql_of(main_q), R"(SELECT "u"."id" FROM "users" AS "u" WHERE EXISTS (SELECT "o"."id" FROM "orders" AS "o" WHERE EXISTS (SELECT "u"."id" FROM "items" AS "i")))");
    }

    // 3. Independent set-operand, CTE-body, and schema-qualified join scopes.
    {
        db_query cte, sub, main_q;
        cte.select(db_expr::table_column("users", "id")).from("orders", "o");
        sub.with("matched", cte).select(db_expr::table_column("users", "id")).from("public.users");
        main_q.select(db_expr::table_column("u", "id")).from("users", "u").where(db_predicate::exists(sub).expression(main_q, "users", "u"));
        EXPECT_EQ(sql_of(main_q), R"(SELECT "u"."id" FROM "users" AS "u" WHERE EXISTS (WITH "matched" AS (SELECT "u"."id" FROM "orders" AS "o") SELECT "users"."id" FROM "public"."users"))");

        db_query branch, set_sub, set_main;
        branch.select(db_expr::table_column("users", "id")).from("orders", "o");
        set_sub.select(db_expr::table_column("users", "id")).from("public.users").combine(db_set_operation::union_all, branch);
        set_main.select(db_expr::table_column("u", "id")).from("users", "u").where(db_predicate::exists(set_sub).expression(set_main, "users", "u"));
        EXPECT_EQ(sql_of(set_main), R"(SELECT "u"."id" FROM "users" AS "u" WHERE EXISTS (SELECT "users"."id" FROM "public"."users" UNION ALL SELECT "u"."id" FROM "orders" AS "o"))");

        db_query join_sub, join_main;
        join_sub.select(db_expr::table_column("users", "id")).from("orders", "o").join(db_join_type::inner, "public.users", db_expr::binary(db_expr::table_column("o", "user_id"), op_type::equal, db_expr::table_column("users", "id")));
        join_main.select(db_expr::table_column("u", "id")).from("users", "u").where(db_predicate::exists(join_sub).expression(join_main, "users", "u"));
        EXPECT_NE(sql_of(join_main).find(R"(INNER JOIN "public"."users" ON ("o"."user_id" = "users"."id"))"), std::string::npos);
    }

    // 4. Rejects captured correlated references (direct, enclosing, qualified table, join target), while ignoring abandoned predicates.
    {
        db_query cap_sub, main_q;
        cap_sub.select(db_expr::value(1)).from("orders", "u").where(db_expr::binary(db_expr::table_column("u", "user_id"), op_type::equal, db_expr::table_column("users", "id")));
        EXPECT_THROW((void)db_predicate::exists(cap_sub).expression(main_q, "users", "u"), std::invalid_argument);
        cap_sub.where(db_expr::binary(db_expr::table_column("u", "user_id"), op_type::equal, db_expr::value(7)));
        main_q.select(db_expr::table_column("u", "id")).from("users", "u").where(db_predicate::exists(cap_sub).expression(main_q, "users", "u"));
        EXPECT_NE(sql_of(main_q).find(R"(WHERE ("u"."user_id" = $2))"), std::string::npos);

        db_query enc_inner, enc_mid, qual_sub, join_sub;
        enc_inner.select(db_expr::table_column("users", "id")).from("items", "i");
        enc_mid.select(db_expr::table_column("u", "id")).from("orders", "u").where(db_predicate::exists(enc_inner));
        qual_sub.select(db_expr::table_column("users", "id")).from("public.u");
        join_sub.select(db_expr::table_column("users", "id")).from("orders", "o").join(db_join_type::cross, "items", "u");
        for (const auto* bad : {&enc_mid, &qual_sub, &join_sub}) {
            db_query dst;
            EXPECT_THROW((void)db_predicate::exists(*bad).expression(dst, "users", "u"), std::invalid_argument);
        }
    }

    // 5. clone_expression ownership, explicit_alias vs remappable, stored foreign table non-rebind, and self-import.
    {
        db_expr owned_expr, aliased_expr;
        db_predicate owned_pred;
        {
            db_query src;
            const auto col = db_expr::table_column("users", "nickname").expression(src);
            const auto pred = db_expr::binary(col, op_type::equal, db_expr::value(std::string(200, 'a'))).expression(src);
            owned_expr = db_expr::clone_expression(col, std::string("users"), db_qualifier_binding::remappable);
            aliased_expr = db_expr::clone_expression(db_expr::table_column("u", "nickname").expression(src), std::string("u"), db_qualifier_binding::explicit_alias);
            owned_pred = db_predicate::clone_expression(pred);
        }
        db_query dst;
        dst.select({db_expr(owned_expr.expression(dst, {}, "u")), db_expr(aliased_expr.expression(dst, "u", "ignored"))}).from("users", "u").where(owned_pred.expression(dst, "users", "u"));
        EXPECT_EQ(sql_of(dst), R"(SELECT "u"."nickname", "u"."nickname" FROM "users" AS "u" WHERE ("u"."nickname" = $1))");

        db_query src2;
        const auto foreign = db_expr::clone_expression(db_expr::binary(db_expr::table_column("orders", "tenant_id"), op_type::equal, db_expr::value(7)).expression(src2), "orders");
        db_query users_q, orders_q;
        users_q.select(db_selection::star("u")).from("users", "u").where(foreign.expression(users_q, "users", "u"));
        orders_q.select(db_selection::star("o")).from("orders", "o").where(foreign.expression(orders_q, {}, "o"));
        EXPECT_EQ(sql_of(users_q), R"(SELECT "u".* FROM "users" AS "u" WHERE ("orders"."tenant_id" = $1))");
        EXPECT_EQ(sql_of(orders_q), R"(SELECT "o".* FROM "orders" AS "o" WHERE ("o"."tenant_id" = $1))");

        db_query self_q;
        const auto expr = db_expr::binary(db_expr::table_column("src", "id"), op_type::equal, db_expr::table_column("other", "id")).expression(self_q);
        self_q.select(db_expr(db_expr(expr).expression(self_q, "src", "dst"))).from("items", "dst");
        EXPECT_EQ(sql_of(self_q), R"(SELECT ("dst"."id" = "other"."id") FROM "items" AS "dst")");
    }
}

TEST(Ruvia, db_query_predicates_flat_chains_parameter_reuse_and_cap) {
    // Predicate moves, self-merge, empty tuple IN/NOT IN, clear_where/having, bitwise operators.
    auto p1 = db_column<qc_device, "name">() == std::string(200, 'x');
    auto p2 = db_column<qc_device, "id">() == 9;
    db_predicate moved(std::move(p1));
    p2 = std::move(moved);
    EXPECT_TRUE(p1.empty());
    EXPECT_TRUE(moved.empty());
    EXPECT_THROW((void)!std::move(p1), std::exception);
    auto self_p = db_expr::column("id") == 1;
    self_p.and_where(self_p);
    self_p.or_where(self_p);
    db_query pq;
    pq.select({((db_expr::column("flags") & 3) | 4) ^ 1}).from("items").where(self_p.expression(pq)).group_by({db_expr::column("id")}).having(db_expr::column("id") > 0);
    EXPECT_TRUE(pq.has_where());
    EXPECT_EQ(sql_of(pq), R"(SELECT ((("flags" & $1) | $2) # $3) FROM "items" WHERE ((("id" = $4) AND ("id" = $5)) OR (("id" = $6) AND ("id" = $7))) GROUP BY "id" HAVING ("id" > $8))");
    pq.clear_where().clear_having();
    EXPECT_FALSE(pq.has_where());
    EXPECT_EQ(sql_of(pq), R"(SELECT ((("flags" & $1) | $2) # $3) FROM "items" GROUP BY "id")");

    db_query tin, tnin;
    tin.select(db_expr::value(1)).where(db_tuple{db_expr::value(1)}.in({}).expression(tin));
    tnin.select(db_expr::value(1)).where(db_tuple{db_expr::value(1)}.not_in({}).expression(tnin));
    EXPECT_EQ(sql_of(tin), "SELECT $1 WHERE FALSE");
    EXPECT_EQ(sql_of(tnin), "SELECT $1 WHERE TRUE");

    // 300-conjunct flat AND chain avoids hitting the 256-level recursion cap (including correlated subqueries).
    db_predicate filter;
    db_query built, corr;
    corr.select(db_expr::value(1)).from("events", "e");
    for (int i = 0; i < 300; ++i) {
        filter.and_where(db_expr::column("id") != i);
        built.and_where(db_expr::binary(db_expr::column("id"), op_type::not_equal, db_expr::value(i)));
        corr.and_where(db_expr::binary(db_expr::table_column("src", "owner"), op_type::not_equal, db_expr::value(i)));
    }
    db_query owned, target;
    owned.select(db_selection::star()).from("items").where(filter.expression(owned));
    built.select(db_selection::star()).from("items");
    const auto os = owned.compile(db_driver::postgresql);
    EXPECT_EQ(os.params().size(), 300U);
    EXPECT_EQ(sql_of(built.clone()), os.sql());
    target.select(db_selection::star()).from("items", "dst").where(db_predicate::exists(corr).expression(target, "src", "dst"));
    EXPECT_EQ(sql_of(target).find(R"("src")"), std::string::npos);

    // PG parameter deduplication for repeated GROUP BY expressions and 65535 parameter cap.
    db_query grouped;
    std::vector<db_selection> projs;
    std::vector<db_expr> groups;
    for (int i = 0; i < 40; ++i) {
        const auto expr = db_expr::column("id") + i;
        projs.push_back(expr);
        groups.push_back(expr);
    }
    grouped.select(projs).from("events").group_by(groups);
    const auto gs = grouped.compile(db_driver::postgresql);
    EXPECT_EQ(gs.params().size(), 40U);
    EXPECT_TRUE(gs.sql().ends_with(R"(("id" + $40))"));
    const auto m_gs = grouped.compile(db_driver::mariadb);
    EXPECT_EQ(m_gs.params().size(), 80U);

    db_query bulk;
    bulk.insert_into("events", {"id"});
    std::vector<db_expr> vals;
    vals.reserve(65536);
    for (std::int64_t i = 0; i < 65536; ++i) {
        vals.push_back(db_expr::value(i));
    }
    const std::string_view cols[]{"id"};
    bulk.insert_rows(cols, std::span<const db_expr>(vals).first(65535), 65535);
    const auto b_stmt = bulk.compile(db_driver::postgresql);
    EXPECT_EQ(b_stmt.params().size(), 65535U);
    bulk.insert_rows(cols, std::span<const db_expr>(vals).last(1), 1);
    EXPECT_THROW((void)bulk.compile(db_driver::postgresql), std::length_error);
    const auto l_stmt = bulk.compile(db_driver::postgresql, db_parameter_mode::literal);
    EXPECT_TRUE(l_stmt.params().empty());
}

enum class qc_comp : std::uint8_t { scalar,
    exists,
    source,
    join,
    insert,
    cte,
    combine };

db_query make_comp_target(qc_comp op) {
    db_query target;
    if (op == qc_comp::insert) {
        db_query init;
        init.select(db_expr::value(7));
        target.insert_into("items", {"id"}).insert_from(std::move(init));
    } else {
        target.select(db_expr::value(9)).from("items");
    }
    return target;
}

template <typename query_type>
std::optional<db_expr> apply_comp(db_query& target, query_type&& source, qc_comp op) {
    constexpr std::array<borrowed_text, 1> cols{"nested_col"};
    switch (op) {
        case qc_comp::scalar:
            return db_expr::subquery(source);
        case qc_comp::exists:
            return db_expr(db_predicate::exists(source));
        case qc_comp::source:
            target.from(std::forward<query_type>(source), "nested_alias");
            break;
        case qc_comp::join:
            target.join(db_join_type::cross, std::forward<query_type>(source), "nested_alias");
            break;
        case qc_comp::insert:
            target.insert_from(std::forward<query_type>(source));
            break;
        case qc_comp::cte:
            target.with("nested_alias", std::forward<query_type>(source), {.columns_ = cols});
            break;
        case qc_comp::combine:
            target.combine(db_set_operation::union_all, std::forward<query_type>(source));
            break;
    }
    return std::nullopt;
}

TEST(Ruvia, db_query_cte_join_ownership_write_admission_and_rvalue_composition) {
    // Appended CTE and JOIN metadata remain owned after source strings mutate.
    db_query q;
    q.select(db_expr::column("id")).from("base_rows");
    for (int i = 0; i < 4; ++i) {
        std::string s = "src_" + std::to_string(i), c = "col_" + std::to_string(i), a = "al_" + std::to_string(i);
        db_query body;
        body.select(db_expr::value(i));
        const borrowed_text cols[]{c};
        q.with(s, body, {.columns_ = cols}).join_using(db_join_type::inner, s, a, {c});
        s = c = a = "gone";
        body.select(db_expr::value(-1));
    }
    const auto snap_s = q.clone().compile(db_driver::postgresql);
    EXPECT_EQ(snap_s.params().size(), 4U);
    EXPECT_EQ(snap_s.sql().find("gone"), std::string_view::npos);

    // Incompatible clauses and write-DML subquery/nested-CTE/set-operand admission rejection.
    db_query bad_join;
    bad_join.from("one").join(db_join_type::left, "two");
    EXPECT_THROW((void)bad_join.compile(db_driver::postgresql), std::exception);

    db_query removed, branch, combined, top_cte, nested_cte;
    removed.delete_from("device").returning({db_expr::column("id")});
    branch.select(db_expr::value(1)).with("removed", removed);
    combined.select(db_expr::value(0)).combine(db_set_operation::union_all, branch);
    EXPECT_TRUE(combined.has_writes());
    EXPECT_TRUE(combined.clone().has_writes());
    db_query moved_w(std::move(combined));
    EXPECT_TRUE(moved_w.has_writes());
    for (const auto* w : {&removed, &moved_w}) {
        db_query outer, ins;
        outer.select(db_expr::value(7)).from("retained");
        ins.insert_into("archive", {"id"});
        EXPECT_THROW((void)db_expr::subquery(*w), std::invalid_argument);
        EXPECT_THROW(outer.from(*w, "h"), std::invalid_argument);
        EXPECT_THROW(outer.join(db_join_type::cross, *w, "h"), std::invalid_argument);
        EXPECT_THROW(ins.insert_from(*w), std::invalid_argument);
        EXPECT_FALSE(outer.has_writes());
        EXPECT_EQ(sql_of(outer, db_driver::postgresql, db_parameter_mode::literal), R"(SELECT 7 FROM "retained")");
    }
    top_cte.with("removed", removed).from("removed");
    EXPECT_TRUE(top_cte.compile(db_driver::postgresql).returns_rows());
    EXPECT_THROW(nested_cte.from(top_cte, "nested"), std::invalid_argument);
    nested_cte.with("nested", top_cte).from("nested");
    EXPECT_THROW((void)nested_cte.compile(db_driver::postgresql), std::exception);

    // Rvalue and self-composition match copying and leave moved-from clause sources invalid.
    for (const auto op : {qc_comp::scalar, qc_comp::exists, qc_comp::source, qc_comp::join, qc_comp::insert, qc_comp::cte, qc_comp::combine}) {
        auto target = make_comp_target(op);
        auto expected = target.clone();
        db_query src;
        src.select(db_expr::value(17)).from("source_rows");
        if (const auto e = apply_comp(expected, std::as_const(src), op)) {
            expected.select(*e);
        }
        if (const auto e = apply_comp(target, std::move(src), op)) {
            target.select(*e);
        }
        if (op != qc_comp::scalar && op != qc_comp::exists) {
            EXPECT_THROW((void)src.returns_rows(), std::logic_error);
        }
        EXPECT_EQ(sql_of(target, db_driver::postgresql, db_parameter_mode::literal), sql_of(expected, db_driver::postgresql, db_parameter_mode::literal));

        if (op != qc_comp::insert) {
            auto self = make_comp_target(op);
            auto self_exp = self.clone();
            if (const auto e = apply_comp(self_exp, std::as_const(self), op)) {
                self_exp.select(*e);
            }
            if (const auto e = apply_comp(self, std::move(self), op)) {
                self.select(*e);
            }
            EXPECT_EQ(sql_of(self, db_driver::postgresql, db_parameter_mode::literal), sql_of(self_exp, db_driver::postgresql, db_parameter_mode::literal));
        }
    }
}

}  // namespace
