#include <array>
#include <cmath>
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

}  // namespace
