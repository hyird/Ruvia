#include <array>
#include <cstdint>
#include <exception>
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

#include "ruvia/db_entity.h"
#include "ruvia/db_executor.h"
#include "ruvia/db_pg_query.h"
#include "ruvia/db_query.h"

namespace {
using namespace ruvia;
namespace query_test_helpers {
template <typename fn_type>
[[nodiscard]] bool throws_on(fn_type&& fn) {
    try {
        fn();
        return false;
    } catch (const std::exception&) {
        return true;
    }
}
}  // namespace query_test_helpers
namespace testing = query_test_helpers;
using op_type = db_binary_operator;

template <typename fn_type>
std::string compile_sql(fn_type&& fn) {
    auto statement = fn();
    return std::string(statement.sql());
}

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

RUVIA_DB_ENTITY(tagged_type, "tagged", db_column<"id", std::int64_t>, db_column<"tags", std::vector<std::string>>);
RUVIA_DB_ENTITY(uuids_type, "uuid_tags", db_column<"tags", std::vector<std::string>, db_column_options{.data_type_ = db_data_type::uuid}>);
RUVIA_DB_ENTITY(codes_type, "codes", db_column<"values", std::vector<std::string>, db_column_options{.data_type_ = db_data_type::varchar, .length_ = 32}>);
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

RUVIA_DB_ENTITY(cq_device_type, "cq_device", db_column<"id", std::int64_t>, db_column<"name", std::string>, db_column<"tags", std::vector<std::string>>);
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

RUVIA_DB_ENTITY(char_codes_type, "char_codes", db_column<"values", std::vector<std::string>, db_column_options{.data_type_ = db_data_type::char_, .length_ = 8}>);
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

RUVIA_DB_ENTITY(user_entity, "users", db_column<"id", std::string, db_column_options{.data_type_ = db_data_type::uuid, .primary_key_ = true}>, db_column<"department_id", std::string, db_column_options{.data_type_ = db_data_type::uuid, .nullable_ = true}>, db_column<"nickname", std::string, db_column_options{.nullable_ = true}>, db_column<"active", bool>, db_column<"revision", std::int64_t>, db_column<"config", std::string, db_column_options{.data_type_ = db_data_type::jsonb}>, db_column<"updated_at", std::string, db_column_options{.data_type_ = db_data_type::timestamp_tz}>);
RUVIA_DB_ENTITY(dept_entity, "departments", db_column<"id", std::string, db_column_options{.data_type_ = db_data_type::uuid, .primary_key_ = true}>, db_column<"name", std::string>);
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

RUVIA_DB_ENTITY(alert_entity, "alert_state", db_column<"device_id", std::string, db_column_options{.data_type_ = db_data_type::uuid, .primary_key_ = true}>, db_column<"observed_at_ms", std::int64_t>, db_column<"message_id", std::string, db_column_options{.data_type_ = db_data_type::uuid}>, db_column<"data", std::string, db_column_options{.data_type_ = db_data_type::jsonb}>, db_column<"previous_data", std::string, db_column_options{.data_type_ = db_data_type::jsonb}>, db_column<"tags", std::vector<std::string>>);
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

}  // namespace

namespace pg_enum_array_regression_test {

enum class user_role : std::uint8_t {
    viewer,
    editor,
    admin,
};

RUVIA_ENUM(
    user_role,
    RUVIA_ENUM_VALUE(user_role::viewer, "viewer"),
    RUVIA_ENUM_VALUE(user_role::editor, "editor"),
    RUVIA_ENUM_VALUE(user_role::admin, "admin"));

RUVIA_DB_ENTITY(
    role_members_entity,
    "role_members",
    ruvia::db_column<"roles", std::vector<user_role>, ruvia::db_column_options{.enum_name_ = ruvia::fixed_string{"user_role"}}>);

RUVIA_DB_ENTITY(
    qualified_role_members_entity,
    "qualified_role_members",
    ruvia::db_column<"roles", std::vector<user_role>, ruvia::db_column_options{.enum_name_ = ruvia::fixed_string{"app.user_role"}}>);

}  // namespace pg_enum_array_regression_test

namespace {

TEST(Ruvia, pg_field_reference_array_predicates_cast_to_named_enum_array) {
    using pg_enum_array_regression_test::qualified_role_members_entity;
    using pg_enum_array_regression_test::role_members_entity;
    using pg_enum_array_regression_test::user_role;

    const auto roles = pg_column(role_members_entity::column<"roles">());
    {
        db_query query;
        const auto pred = roles.array_contains({user_role::editor, user_role::admin});
        query.from("role_members").where(pred.expression(query));
        const auto stmt = query.compile(db_driver::postgresql);
        EXPECT_EQ(stmt.sql(), R"(SELECT * FROM "role_members" WHERE ("role_members"."roles" @> CAST(ARRAY[$1, $2] AS "user_role"[])))");
        ASSERT_EQ(stmt.params().size(), std::size_t{2});
        EXPECT_EQ(stmt.params()[0].text(), "editor");
        EXPECT_EQ(stmt.params()[1].text(), "admin");
    }
    {
        db_query query;
        const auto pred = roles.array_contained_by({});
        query.from("role_members").where(pred.expression(query));
        const auto stmt = query.compile(db_driver::postgresql);
        EXPECT_EQ(stmt.sql(), R"(SELECT * FROM "role_members" WHERE ("role_members"."roles" <@ CAST(ARRAY[] AS "user_role"[])))");
        EXPECT_TRUE(stmt.params().empty());
    }
    {
        db_query query;
        const std::vector<user_role> wanted{user_role::viewer};
        const auto pred = roles.array_overlap(wanted);
        query.from("role_members").where(pred.expression(query));
        const auto stmt = query.compile(db_driver::postgresql);
        EXPECT_EQ(stmt.sql(), R"(SELECT * FROM "role_members" WHERE ("role_members"."roles" && CAST(ARRAY[$1] AS "user_role"[])))");
        ASSERT_EQ(stmt.params().size(), std::size_t{1});
        EXPECT_EQ(stmt.params()[0].text(), "viewer");
    }
    {
        db_query query;
        const auto qualified_roles = pg_column(qualified_role_members_entity::column<"roles">());
        const auto pred = qualified_roles.array_contains({user_role::admin});
        query.from("qualified_role_members").where(pred.expression(query));
        const auto stmt = query.compile(db_driver::postgresql);
        EXPECT_EQ(stmt.sql(), R"(SELECT * FROM "qualified_role_members" WHERE ("qualified_role_members"."roles" @> CAST(ARRAY[$1] AS "app"."user_role"[])))");
        ASSERT_EQ(stmt.params().size(), std::size_t{1});
        EXPECT_EQ(stmt.params()[0].text(), "admin");
    }
}

TEST(Ruvia, postgresql_backtick_operator_does_not_swallow_positional_parameters) {
    // In PostgreSQL '`' is an operator byte, not a quote delimiter, so a
    // positional parameter after '`' must still be detected by raw_sql() and
    // counted by compile-time SQL literal validation.
    db_query rejected;
    rejected.select(db_expr::raw_sql("a ` $1")).from("items");
    EXPECT_TRUE(testing::throws_on([&] {
        (void)rejected.compile(db_driver::postgresql);
    }));

    db_query allowed;
    allowed.select(db_expr::raw_sql("a ` b")).from("items");
    const auto allowed_stmt = allowed.compile(db_driver::postgresql);
    EXPECT_EQ(allowed_stmt.sql(), R"(SELECT (a ` b) FROM "items")");

    // Instantiate compile-time placeholder checking for PostgreSQL backtick operator SQL.
    const auto check_literal = [](const db_executor& db) -> task<db_rows> {
        return db.query<"SELECT a ` $1 FROM items", db_driver::postgresql>(42);
    };
    (void)check_literal;
    const auto check_unspecified_literal = [](const db_executor& db) -> task<db_rows> {
        return db.query<"SELECT a ` $1 FROM items">(42);
    };
    (void)check_unspecified_literal;
}

}  // namespace
