#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "backend_client_fixture.h"
#include "ruvia/db_executor.h"
#include "ruvia/db_pg.h"
#include "ruvia/db_query.h"
#include "ruvia/db_repository.h"
#include "ruvia/db_schema.h"
#include "ruvia/utf8.h"
#include "worker_task_fixture.h"

using ruvia::db_data_type;
using ruvia::db_driver;
using ruvia::db_expr;
using ruvia::db_generated_type;
using ruvia::db_index_definition;
using ruvia::db_schema;
using ruvia::db_schema_column;
using ruvia::db_schema_constraint;
using ruvia::db_table_definition;
using ruvia::pg_drop_behavior;
using ruvia::pg_expr;
using ruvia::pg_function_definition;
using ruvia::pg_function_language;
using ruvia::pg_function_volatility;
using ruvia::pg_identity;
using ruvia::pg_index_definition;
using ruvia::pg_index_method;
using ruvia::pg_procedure;
using ruvia::pg_schema;
using ruvia::pg_schema_column;
using ruvia::pg_schema_constraint;
using ruvia::pg_table_definition;
using ruvia::pg_table_lock_mode;
using ruvia::pg_table_option;
using ruvia::pg_timescale;
using ruvia::pg_trigger_definition;
using ruvia::pg_trigger_event;
using ruvia::pg_trigger_timing;

namespace {

template <typename fn_type>
[[nodiscard]] bool throws_on(fn_type&& fn) {
    try {
        fn();
        return false;
    } catch (const std::exception&) {
        return true;
    }
}

}  // namespace

namespace db_schema_compile_time_split_test {

template <typename schema_type>
concept has_create_enum = requires(schema_type& s, std::span<const std::string_view> v) { s.create_enum("status", v); };
template <typename schema_type>
concept has_add_enum_value = requires(schema_type& s) { s.add_enum_value("status", "x"); };
template <typename schema_type>
concept has_drop_enum = requires(schema_type& s) { s.drop_enum("status"); };
template <typename schema_type>
concept has_create_extension = requires(schema_type& s) { s.create_extension("hstore"); };
template <typename schema_type>
concept has_alter_column_type = requires(schema_type& s, const ruvia::db_type_definition& t) { s.alter_column_type("t", "c", t); };
template <typename schema_type>
concept has_set_column_nullable = requires(schema_type& s) { s.set_column_nullable("t", "c", ruvia::pg_column_nullability::nullable); };
template <typename schema_type>
concept has_validate_constraint = requires(schema_type& s) { s.validate_constraint("t", "fk"); };
template <typename schema_type>
concept has_drop_index = requires(schema_type& s) { s.drop_index("idx"); };
template <typename schema_type>
concept has_two_arg_drop_index = requires(schema_type& s) { s.drop_index("users", "idx"); };
template <typename schema_type>
concept has_create_materialized_view = requires(schema_type& s, const ruvia::db_query& q) { s.create_materialized_view("mv", q); };
template <typename schema_type>
concept has_perform = requires(schema_type& s, const db_expr& e) { s.perform(e); };
template <typename schema_type>
concept has_run_procedure = requires(schema_type& s, const pg_procedure& p) { s.run(p); };
template <typename schema_type>
concept has_create_trigger = requires(schema_type& s, const pg_trigger_definition& t) { s.create_trigger(t); };
template <typename schema_type>
concept has_create_function = requires(schema_type& s, const pg_function_definition& f) { s.create_function(f); };
template <typename schema_type>
concept has_lock_table = requires(schema_type& s) { s.lock_table("t"); };
template <typename schema_type>
concept has_set_table_options = requires(schema_type& s, std::span<const pg_table_option> o) { s.set_table_options("t", o); };
template <typename schema_type>
concept has_set_database_option = requires(schema_type& s) { s.set_database_option("d", {"x", "y"}); };
template <typename schema_type>
concept has_timescale = requires(schema_type& s) { s.timescale(); };

template <typename table_type>
concept has_unlogged_field = requires(const table_type& t) { t.unlogged_; };
template <typename constraint_type>
concept has_deferrable_field = requires(const constraint_type& c) { c.deferrable_; };
template <typename constraint_type>
concept has_not_valid_field = requires(const constraint_type& c) { c.not_valid_; };
template <typename index_type>
concept has_concurrently_field = requires(const index_type& i) { i.concurrently_; };
template <typename index_type>
concept has_index_method_field = requires(const index_type& i) { i.method_; };
template <typename index_key_type>
concept has_index_expression_field = requires(const index_key_type& k) { k.expression_; };
template <typename schema_type>
concept procedure_accepts_schema = requires(pg_procedure& p, const schema_type& s) { p.apply(s); };

// Portable db_schema excludes PostgreSQL-exclusive DDL at compile time.
static_assert(!has_create_enum<db_schema>);
static_assert(!has_add_enum_value<db_schema>);
static_assert(!has_drop_enum<db_schema>);
static_assert(!has_create_extension<db_schema>);
static_assert(!has_alter_column_type<db_schema>);
static_assert(!has_set_column_nullable<db_schema>);
static_assert(!has_validate_constraint<db_schema>);
static_assert(!has_drop_index<db_schema>);
static_assert(!has_create_materialized_view<db_schema>);
static_assert(!has_perform<db_schema>);
static_assert(!has_run_procedure<db_schema>);
static_assert(!has_create_trigger<db_schema>);
static_assert(!has_create_function<db_schema>);
static_assert(!has_lock_table<db_schema>);
static_assert(!has_set_table_options<db_schema>);
static_assert(!has_set_database_option<db_schema>);
static_assert(!has_timescale<db_schema>);

// pg_schema exposes all PostgreSQL-exclusive DDL.
static_assert(has_create_enum<pg_schema>);
static_assert(has_add_enum_value<pg_schema>);
static_assert(has_drop_enum<pg_schema>);
static_assert(has_create_extension<pg_schema>);
static_assert(has_alter_column_type<pg_schema>);
static_assert(has_set_column_nullable<pg_schema>);
static_assert(has_validate_constraint<pg_schema>);
static_assert(has_drop_index<pg_schema>);
static_assert(has_create_materialized_view<pg_schema>);
static_assert(has_perform<pg_schema>);
static_assert(has_run_procedure<pg_schema>);
static_assert(has_create_trigger<pg_schema>);
static_assert(has_create_function<pg_schema>);
static_assert(has_lock_table<pg_schema>);
static_assert(has_set_table_options<pg_schema>);
static_assert(has_set_database_option<pg_schema>);
static_assert(has_timescale<pg_schema>);
static_assert(!has_two_arg_drop_index<pg_schema>);
static_assert(has_two_arg_drop_index<db_schema>);

// PG-only DDL fields live exclusively on pg_* definitions.
static_assert(!has_unlogged_field<db_table_definition>);
static_assert(has_unlogged_field<pg_table_definition>);
static_assert(!has_deferrable_field<db_schema_constraint>);
static_assert(!has_not_valid_field<db_schema_constraint>);
static_assert(has_deferrable_field<pg_schema_constraint>);
static_assert(has_not_valid_field<pg_schema_constraint>);
static_assert(!has_concurrently_field<db_index_definition>);
static_assert(!has_index_method_field<db_index_definition>);
static_assert(has_concurrently_field<pg_index_definition>);
static_assert(has_index_method_field<pg_index_definition>);
static_assert(!has_index_expression_field<ruvia::db_index_key>);
static_assert(has_index_expression_field<ruvia::pg_index_key>);

// PL/pgSQL and TimescaleDB reject portable db_schema and temporary pg_schema at compile time.
static_assert(!procedure_accepts_schema<db_schema>);
static_assert(procedure_accepts_schema<pg_schema>);
static_assert(!std::is_constructible_v<pg_timescale, db_schema&>);
static_assert(!std::is_constructible_v<pg_timescale, pg_schema&&>);
static_assert(std::is_constructible_v<pg_timescale, pg_schema&>);

}  // namespace db_schema_compile_time_split_test

RUVIA_DB_ENTITY(enum_entity_type, "enum_events", ruvia::db_column<"state", std::string, ruvia::db_column_options{.enum_name_ = ruvia::fixed_string{"app.event_state"}, .default_expression_ = ruvia::fixed_string{"'pending'::app.event_state"}}>, ruvia::db_column<"created_at", std::string, ruvia::db_column_options{.data_type_ = db_data_type::timestamp_tz, .default_expression_ = ruvia::fixed_string{"now()"}}>);

TEST(Ruvia, db_schema_entity_named_enum_and_default_expressions) {
    pg_schema schema;
    schema.create_table<enum_entity_type>();
    const auto migrations = schema.compile("enum_defaults");
    EXPECT_TRUE(migrations[0].sql().find("\"state\" \"app\".\"event_state\" NOT NULL DEFAULT ('pending'::app.event_state)") != std::string_view::npos);
    EXPECT_TRUE(migrations[0].sql().find("DEFAULT (now())") != std::string_view::npos);
    db_schema maria({.driver_ = db_driver::mariadb});
    EXPECT_TRUE(throws_on([&] {
        maria.create_table<enum_entity_type>();
    }));
    EXPECT_TRUE(throws_on([&] {
        schema.create_table<enum_entity_type>({.defaults_ = {{"state", db_expr::value("ready")}}});
    }));
}

RUVIA_DB_ENTITY(schema_target_type, "schema_targets", ruvia::db_column<"id", std::int64_t, ruvia::db_column_options{.primary_key_ = true}>, ruvia::db_column<"tenant_id", std::int64_t, ruvia::db_column_options{.primary_key_ = true}>);
RUVIA_DB_ENTITY(schema_owner_type, "schema_owners", ruvia::db_column<"id", std::int64_t, ruvia::db_column_options{.primary_key_ = true}>, ruvia::db_column<"parent_id", std::int64_t>, ruvia::db_column<"parent_tenant_id", std::int64_t>, ruvia::db_column<"peer_id", std::int64_t>, ruvia::db_many_to_one<"parent", schema_target_type, ruvia::db_join_column<"parent_id", "id">, ruvia::db_join_column<"parent_tenant_id", "tenant_id">>, ruvia::db_one_to_one<"peer", schema_target_type, ruvia::db_join_column<"peer_id", "id">>, ruvia::db_one_to_many<"children", schema_target_type, "parent">, ruvia::db_many_to_many<"labels", schema_target_type, ruvia::db_join_table<"owner_labels", ruvia::db_join_columns<ruvia::db_join_column<"owner_id", "id">>, ruvia::db_join_columns<ruvia::db_join_column<"label_id", "id">, ruvia::db_join_column<"label_tenant_id", "tenant_id">>>>);

TEST(Ruvia, db_schema_create_table_composite_foreign_key_and_nullable_default) {
    for (const auto driver : {db_driver::postgresql, db_driver::mariadb}) {
        db_schema schema({.driver_ = driver});
        db_table_definition table_value{.name_ = "tenant_users", .columns_ = {db_schema_column{.name_ = "tenant_id", .type_ = {.data_type_ = db_data_type::big_int}}, db_schema_column{.name_ = "user_id", .type_ = {.data_type_ = db_data_type::big_int}, .nullable_ = true}}, .constraints_ = {db_schema_constraint{.name_ = "tenant_users_pk", .kind_ = ruvia::db_constraint_kind::primary_key, .columns_ = {"tenant_id", "user_id"}}, db_schema_constraint{.name_ = "tenant_fk", .kind_ = ruvia::db_constraint_kind::foreign_key, .columns_ = {"tenant_id", "user_id"}, .referenced_table_ = "tenants", .referenced_columns_ = {"id", "id"}, .on_delete_ = ruvia::db_referential_action::cascade}}};
        schema.create_table(table_value);
        const auto migrations = schema.compile("001_create");
        EXPECT_EQ(migrations.size(), std::size_t{1});
        EXPECT_TRUE(migrations[0].sql().find("PRIMARY KEY") != std::string_view::npos);
        EXPECT_TRUE(migrations[0].sql().find("FOREIGN KEY") != std::string_view::npos);
        EXPECT_TRUE(migrations[0].sql().find("ON DELETE CASCADE") != std::string_view::npos);
    }
}

TEST(Ruvia, db_schema_partial_gin_index_quotes_identifiers_and_literals) {
    pg_schema schema;
    const auto value = db_expr::value(ruvia::db_value(std::string_view("x' OR 1=1")));
    const auto predicate = db_expr::binary(db_expr::column("state"), ruvia::db_binary_operator::equal, value);
    schema.create_index(pg_index_definition{.name_ = "events_idx", .table_ = "events", .keys_ = {{.column_ = "payload"}}, .method_ = pg_index_method::gin, .where_ = predicate});
    const auto migrations = schema.compile("002_index");
    EXPECT_TRUE(migrations[0].sql().find("USING gin") != std::string_view::npos);
    EXPECT_TRUE(migrations[0].sql().find("x'' OR 1=1") != std::string_view::npos);
    EXPECT_TRUE(migrations[0].sql().find("DROP TABLE") == std::string_view::npos);
}

TEST(Ruvia, db_schema_postgresql_batch_is_atomic_and_unwrapped_isolated) {
    pg_schema schema;
    schema.create_schema("one");
    schema.create_schema("two");
    auto migrations = schema.compile("003_batch");
    EXPECT_EQ(migrations.size(), std::size_t{1});
    EXPECT_TRUE(migrations[0].sql().find("DO $ruvia$ BEGIN") == 0);

    pg_schema invalid;
    invalid.create_schema("one");
    invalid.create_index(pg_index_definition{.name_ = "idx", .table_ = "t", .keys_ = {{.column_ = "x"}}, .concurrently_ = true});
    EXPECT_TRUE(throws_on([&] {
        (void)invalid.compile("004_invalid");
    }));
}

TEST(Ruvia, db_schema_enum_operations_render_and_isolate_unwrapped_add_value) {
    pg_schema schema;
    const std::array<std::string_view, 2> values{"open", "closed"};
    schema.create_enum("status", values);
    auto migrations = schema.compile("005_enum");
    EXPECT_EQ(migrations.size(), std::size_t{1});
    pg_schema addition;
    addition.add_enum_value("status", "paused");
    const auto added = addition.compile("006_enum_value");
    EXPECT_TRUE(added[0].atomicity() == ruvia::db_migration_atomicity::unwrapped);
}

RUVIA_DB_ENTITY(app_events_entity_type, "app.events", ruvia::db_column<"id", std::int64_t, ruvia::db_column_options{.primary_key_ = true, .identity_ = true}>, ruvia::db_column<"payloads", std::vector<std::string>, ruvia::db_column_options{.data_type_ = db_data_type::jsonb}>);

TEST(Ruvia, db_schema_entity_metadata_preserves_explicit_array_element_types) {
    using entity_type = app_events_entity_type;
    pg_schema schema;
    schema.create_table<entity_type>();
    const auto migrations = schema.compile("entity");
    EXPECT_EQ(migrations[0].sql(), "CREATE TABLE \"app\".\"events\" (\"id\" BIGINT GENERATED BY DEFAULT AS IDENTITY NOT NULL, \"payloads\" JSONB[] NOT NULL, CONSTRAINT \"events_pkey\" PRIMARY KEY (\"id\"))");
}

RUVIA_DB_ENTITY(char_records_entity_type, "char_records", ruvia::db_column<"code", std::string, ruvia::db_column_options{.data_type_ = db_data_type::char_, .length_ = 64}>, ruvia::db_column<"codes", std::vector<std::string>, ruvia::db_column_options{.data_type_ = db_data_type::char_, .length_ = 8}>);

TEST(Ruvia, db_schema_char_entity_and_column_operations_render_with_dialect_limits) {
    using entity_type = char_records_entity_type;
    pg_schema pg;
    pg.create_table<entity_type>();
    pg.alter_column_type("char_records", "code", {.data_type_ = db_data_type::char_, .length_ = 32});
    const auto pg_migrations = pg.compile("char_pg");
    EXPECT_TRUE(pg_migrations[0].sql().find("\"code\" CHAR(64) NOT NULL") != std::string_view::npos);
    EXPECT_TRUE(pg_migrations[0].sql().find("\"codes\" CHAR(8)[] NOT NULL") != std::string_view::npos);
    EXPECT_TRUE(pg_migrations[0].sql().find("ALTER TABLE \"char_records\" ALTER COLUMN \"code\" TYPE CHAR(32)") != std::string_view::npos);

    db_schema maria({.driver_ = db_driver::mariadb});
    maria.create_table({.name_ = "char_records", .columns_ = {{.name_ = "code", .type_ = {.data_type_ = db_data_type::char_, .length_ = 255}}}});
    EXPECT_TRUE(maria.compile("char_maria")[0].sql().find("`code` CHAR(255) NOT NULL") != std::string_view::npos);

    db_schema pg_limit({.driver_ = db_driver::postgresql});
    pg_limit.create_table({.name_ = "char_limit", .columns_ = {{.name_ = "code", .type_ = {.data_type_ = db_data_type::char_, .length_ = 10485760}}}});
    EXPECT_TRUE(pg_limit.compile("char_pg_limit")[0].sql().find("\"code\" CHAR(10485760) NOT NULL") != std::string_view::npos);

    EXPECT_TRUE(throws_on([&] {
        db_schema invalid({.driver_ = db_driver::postgresql});
        invalid.create_table({.name_ = "invalid_char", .columns_ = {{.name_ = "code", .type_ = {.data_type_ = db_data_type::char_}}}});
    }));
    EXPECT_TRUE(throws_on([&] {
        db_schema invalid({.driver_ = db_driver::postgresql});
        invalid.create_table({.name_ = "invalid_char", .columns_ = {{.name_ = "code", .type_ = {.data_type_ = db_data_type::char_, .length_ = 10485761}}}});
    }));
    EXPECT_TRUE(throws_on([&] {
        db_schema invalid({.driver_ = db_driver::mariadb});
        invalid.create_table({.name_ = "invalid_char", .columns_ = {{.name_ = "code", .type_ = {.data_type_ = db_data_type::char_, .length_ = 256}}}});
    }));
    EXPECT_TRUE(throws_on([&] {
        db_schema invalid({.driver_ = db_driver::postgresql});
        invalid.create_table({.name_ = "invalid_char", .columns_ = {{.name_ = "code", .type_ = {.data_type_ = db_data_type::char_, .length_ = 8, .precision_ = 2}}}});
    }));
    EXPECT_TRUE(throws_on([&] {
        db_schema invalid({.driver_ = db_driver::postgresql});
        invalid.create_table({.name_ = "invalid_char", .columns_ = {{.name_ = "code", .type_ = {.data_type_ = db_data_type::text, .length_ = 8}}}});
    }));
    EXPECT_TRUE(throws_on([&] {
        db_schema invalid({.driver_ = db_driver::mariadb});
        invalid.create_table({.name_ = "invalid_decimal", .columns_ = {{.name_ = "amount", .type_ = {.data_type_ = db_data_type::numeric}}}});
    }));
    db_schema timestamps({.driver_ = db_driver::mariadb});
    timestamps.create_table({.name_ = "events", .columns_ = {{.name_ = "at", .type_ = {.data_type_ = db_data_type::timestamp}}}});
    EXPECT_TRUE(timestamps.compile("timestamps")[0].sql().find("`at` DATETIME(6)") != std::string_view::npos);
}

TEST(Ruvia, db_schema_column_types_respect_backend_precision) {
    db_schema maria({.driver_ = db_driver::mariadb});
    maria.create_table({.name_ = "measurements", .columns_ = {{.name_ = "sample", .type_ = {.data_type_ = db_data_type::real}}, {.name_ = "result", .type_ = {.data_type_ = db_data_type::double_}}, {.name_ = "exact", .type_ = {.data_type_ = db_data_type::numeric, .precision_ = 65, .scale_ = 38}}}});
    EXPECT_THROW(maria.add_column("measurements", {.name_ = "invalid", .type_ = {.data_type_ = db_data_type::numeric, .precision_ = 65, .scale_ = 39}}), std::invalid_argument);
    const auto maria_migrations = maria.compile("measurement_types");
    ASSERT_EQ(maria_migrations.size(), 1U);
    EXPECT_NE(maria_migrations[0].sql().find("`sample` FLOAT NOT NULL"), std::string_view::npos);
    EXPECT_NE(maria_migrations[0].sql().find("`result` DOUBLE NOT NULL"), std::string_view::npos);
    EXPECT_NE(maria_migrations[0].sql().find("`exact` DECIMAL(65,38) NOT NULL"), std::string_view::npos);

    pg_schema pg;
    pg.create_table(pg_table_definition{.name_ = "measurements", .columns_ = {{.name_ = "exact", .type_ = {.data_type_ = db_data_type::numeric, .precision_ = 3, .scale_ = 5}}}});
    EXPECT_THROW(pg.add_column("measurements", pg_schema_column{.name_ = "invalid", .type_ = {.data_type_ = db_data_type::numeric, .scale_ = 5}}), std::invalid_argument);
    const auto pg_migrations = pg.compile("measurement_types");
    ASSERT_EQ(pg_migrations.size(), 1U);
    EXPECT_NE(pg_migrations[0].sql().find("\"exact\" DECIMAL(3,5) NOT NULL"), std::string_view::npos);
}

RUVIA_DB_ENTITY(computed_events_entity_type, "computed_events", ruvia::db_column<"first_name", ruvia::string>, ruvia::db_column<"last_name", ruvia::string>, ruvia::db_column<"display_name", ruvia::string, ruvia::db_column_options{.generated_type_ = db_generated_type::stored}>);
RUVIA_DB_ENTITY(maria_computed_entity_type, "maria_computed", ruvia::db_column<"value", std::int64_t>, ruvia::db_column<"double_value", std::int64_t, ruvia::db_column_options{.generated_type_ = db_generated_type::virtual_, .nullable_ = true}>);

TEST(Ruvia, db_schema_entity_computed_columns_render_and_validate) {
    using entity_type = computed_events_entity_type;
    auto generated = db_expr::binary(db_expr::column("first_name"), ruvia::db_binary_operator::concat, db_expr::column("last_name"));
    db_schema schema({.driver_ = db_driver::postgresql});
    schema.create_table<entity_type>({.generated_columns_ = {{.column_ = "display_name", .expression_ = generated}}});
    const auto migrations = schema.compile("computed");
    const auto sql = migrations[0].sql();
    EXPECT_TRUE(sql.find("\"display_name\" TEXT GENERATED ALWAYS AS") != std::string_view::npos);
    EXPECT_TRUE(sql.find(" STORED") != std::string_view::npos);
    EXPECT_TRUE(throws_on([&] {
        schema.create_table<entity_type>();
    }));

    using maria_entity_type = maria_computed_entity_type;
    auto doubled = db_expr::binary(db_expr::column("value"), ruvia::db_binary_operator::multiply, db_expr::value(2));
    db_schema maria({.driver_ = db_driver::mariadb});
    maria.create_table<maria_entity_type>({.generated_columns_ = {{.column_ = "double_value", .expression_ = doubled}}});
    EXPECT_TRUE(maria.compile("maria_computed")[0].sql().find(" VIRTUAL") != std::string_view::npos);
    EXPECT_TRUE(throws_on([&] {
        maria.add_column("maria_computed", {.name_ = "invalid", .type_ = {.data_type_ = db_data_type::big_int}, .generated_type_ = db_generated_type::stored, .as_expression_ = doubled});
    }));
    EXPECT_TRUE(throws_on([&] {
        db_schema pg({.driver_ = db_driver::postgresql});
        pg.create_table<maria_entity_type>({.generated_columns_ = {{.column_ = "double_value", .expression_ = doubled}}});
    }));
}

RUVIA_DB_ENTITY(invalid_computed_type, "invalid_computed", ruvia::db_column<"value", std::int64_t>, ruvia::db_column<"total", std::int64_t, ruvia::db_column_options{.generated_type_ = db_generated_type::stored}>);

namespace db_schema_column_option_test {

template <typename value_type, auto options>
concept declarable_db_column = ruvia::valid_db_column_options<value_type>(options);

static_assert(declarable_db_column<std::int64_t, ruvia::db_column_options{.primary_key_ = true, .identity_ = true}>);
static_assert(declarable_db_column<std::string, ruvia::db_column_options{.read_only_ = true}>);
static_assert(declarable_db_column<std::string, ruvia::db_column_options{.read_only_ = true, .create_date_ = true}>);
static_assert(declarable_db_column<std::int32_t, ruvia::db_column_options{.version_ = true}>);
static_assert(declarable_db_column<std::string, ruvia::db_column_options{.delete_date_ = true}>);
// Identity and computed generation exclude each other and read-only columns.
static_assert(!declarable_db_column<std::int64_t, ruvia::db_column_options{.identity_ = true, .generated_type_ = db_generated_type::stored}>);
static_assert(!declarable_db_column<std::int64_t, ruvia::db_column_options{.identity_ = true, .read_only_ = true}>);
static_assert(!declarable_db_column<std::int64_t, ruvia::db_column_options{.generated_type_ = db_generated_type::stored, .read_only_ = true}>);
// Identity needs a non-null integer.
static_assert(!declarable_db_column<std::string, ruvia::db_column_options{.identity_ = true}>);
static_assert(!declarable_db_column<std::int64_t, ruvia::db_column_options{.identity_ = true, .nullable_ = true}>);
// A named enum type replaces the scalar type.
static_assert(!declarable_db_column<std::string, ruvia::db_column_options{.data_type_ = db_data_type::text, .enum_name_ = ruvia::fixed_string{"app.state"}}>);
// version_ is a non-null integer concurrency token.
static_assert(!declarable_db_column<std::string, ruvia::db_column_options{.version_ = true}>);
static_assert(!declarable_db_column<std::int64_t, ruvia::db_column_options{.nullable_ = true, .version_ = true}>);
// Primary keys cannot be nullable or soft-delete markers.
static_assert(!declarable_db_column<std::int64_t, ruvia::db_column_options{.primary_key_ = true, .nullable_ = true}>);
static_assert(!declarable_db_column<std::string, ruvia::db_column_options{.primary_key_ = true, .delete_date_ = true}>);
// One lifecycle role per column, and repository-stamped roles must be writable.
static_assert(!declarable_db_column<std::int64_t, ruvia::db_column_options{.update_date_ = true, .version_ = true}>);
static_assert(!declarable_db_column<std::string, ruvia::db_column_options{.read_only_ = true, .delete_date_ = true}>);
static_assert(!declarable_db_column<std::string, ruvia::db_column_options{.generated_type_ = db_generated_type::stored, .update_date_ = true}>);

}  // namespace db_schema_column_option_test

TEST(Ruvia, db_schema_computed_columns_reject_invalid_metadata_and_conflicts) {
    using computed_type = invalid_computed_type;
    const auto expression = db_expr::binary(db_expr::column("value"), ruvia::db_binary_operator::add, db_expr::value(1));
    EXPECT_TRUE(throws_on([&] {
        db_schema schema({.driver_ = db_driver::postgresql});
        schema.create_table<computed_type>({.generated_columns_ = {{.column_ = "missing", .expression_ = expression}}});
    }));
    EXPECT_TRUE(throws_on([&] {
        db_schema schema({.driver_ = db_driver::postgresql});
        schema.create_table<computed_type>({.generated_columns_ = {{"total", expression}, {"total", expression}}});
    }));
    EXPECT_TRUE(throws_on([&] {
        db_schema schema({.driver_ = db_driver::postgresql});
        schema.create_table<computed_type>({.generated_columns_ = {{"value", expression}, {"total", expression}}});
    }));
    EXPECT_TRUE(throws_on([&] {
        db_schema schema({.driver_ = db_driver::postgresql});
        schema.create_table<computed_type>({.generated_columns_ = {{.column_ = "total", .expression_ = {}}}});
    }));
    EXPECT_TRUE(throws_on([&] {
        db_schema schema({.driver_ = db_driver::postgresql});
        schema.create_table<computed_type>({.defaults_ = {{.column_ = "total", .value_ = expression}}, .generated_columns_ = {{.column_ = "total", .expression_ = expression}}});
    }));
}

RUVIA_DB_ENTITY(computed_keys_entity_type, "computed_keys", ruvia::db_column<"source", std::int64_t>, ruvia::db_column<"computed", std::int64_t, ruvia::db_column_options{.primary_key_ = true, .generated_type_ = db_generated_type::stored}>);

TEST(Ruvia, db_schema_mariadb_computed_columns_reject_table_primary_keys) {
    using entity_type = computed_keys_entity_type;
    auto expression = db_expr::column("source");
    db_schema schema({.driver_ = db_driver::mariadb});
    EXPECT_TRUE(throws_on([&] {
        schema.create_table<entity_type>({.generated_columns_ = {{"computed", expression}}});
    }));
    for (const bool composite : {false, true}) {
        db_table_definition table_value{.name_ = "computed_keys", .columns_ = {{.name_ = "source", .type_ = {.data_type_ = db_data_type::big_int}}, {.name_ = "computed", .type_ = {.data_type_ = db_data_type::big_int}, .nullable_ = true, .generated_type_ = db_generated_type::stored, .as_expression_ = expression}}, .constraints_ = {{.name_ = "computed_key", .kind_ = ruvia::db_constraint_kind::primary_key, .columns_ = {"computed"}}}};
        if (composite) {
            table_value.constraints_[0].columns_.push_back("source");
        }
        EXPECT_TRUE(throws_on([&] {
            schema.create_table(table_value);
        }));
    }
}

#ifdef RUVIA_ENABLE_MARIADB
TEST(Ruvia, db_schema_mariadb_live_defaults_and_computed_columns_survive_alter) {
    using namespace ruvia;
    const auto* port_text = std::getenv("MIGRATION_MARIA_PORT");
    if (port_text == nullptr) {
        GTEST_SKIP() << "Set MIGRATION_MARIA_PORT to the isolated MariaDB migration test database port";
    }
    const std::string_view port_input(port_text);
    std::uint16_t port = 0;
    const auto [end, error] = std::from_chars(port_input.data(), port_input.data() + port_input.size(), port);
    ASSERT_EQ(error, std::errc{});
    ASSERT_EQ(end, port_input.data() + port_input.size());
    ASSERT_NE(port, 0);

    const db_config config{.driver_ = db_driver::mariadb, .port_ = port_number(port), .username_ = "ruvia", .password_ = "ruvia", .tls_ = {.mode_ = client_tls_mode::disabled}, .database_ = "ruvia", .connect_timeout_ = std::chrono::seconds(2), .command_timeout_ = std::chrono::seconds(2)};
    decltype(auto) attachment_io = test::new_test_io_context();
    event_loop_attachment attachment(attachment_io);
    db_client client(attachment.loop(), config);
    test::drive_backend_client(attachment, client, [](db_client& connected) -> task<void> {
        constexpr std::string_view table = "schema_live_defaults";
        constexpr std::string_view initial_label = "O'Brien\\pending";
        constexpr std::string_view updated_label = "O'Brien\\ready";
        const auto source = db_expr::column("amount");
        const auto db = connected.executor();
        (void)co_await db.execute("SET SESSION sql_mode = 'STRICT_TRANS_TABLES,ANSI_QUOTES,NO_BACKSLASH_ESCAPES'");
        db_schema creation({.driver_ = db_driver::mariadb});
        creation.create_table({.name_ = table, .columns_ = {
                                                   {.name_ = "id", .type_ = {.data_type_ = db_data_type::integer}, .primary_key_ = true},
                                                   {.name_ = "amount", .type_ = {.data_type_ = db_data_type::integer}, .nullable_ = true, .default_value_ = db_expr::value(-3)},
                                                   {.name_ = "label", .type_ = {.data_type_ = db_data_type::varchar, .length_ = 32}, .nullable_ = true, .default_value_ = db_expr::value(initial_label)},
                                                   {.name_ = "note", .type_ = {.data_type_ = db_data_type::text}, .nullable_ = true, .default_value_ = db_expr::null()},
                                                   {.name_ = "enabled", .type_ = {.data_type_ = db_data_type::boolean}, .default_value_ = db_expr::value(true)},
                                                   {.name_ = "doubled", .type_ = {.data_type_ = db_data_type::integer}, .nullable_ = true, .generated_type_ = db_generated_type::virtual_, .as_expression_ = source * db_expr::value(2)},
                                               },
            .temporary_ = true});
        const auto create = creation.compile("schema_live_create");
        (void)co_await db.execute(create.front().sql());
        // BIT is native MariaDB, not a portable db_data_type, but ALTER DEFAULT applies to it.
        (void)co_await db.execute("ALTER TABLE schema_live_defaults ADD COLUMN flags BIT(5) NOT NULL DEFAULT 3");
        (void)co_await db.execute("INSERT INTO schema_live_defaults (id, amount) VALUES (1, DEFAULT), (2, NULL)");

        db_schema add_stored({.driver_ = db_driver::mariadb});
        add_stored.add_column(table, {.name_ = "tripled", .type_ = {.data_type_ = db_data_type::integer}, .nullable_ = true, .generated_type_ = db_generated_type::stored, .as_expression_ = source * db_expr::value(3)});
        const auto add = add_stored.compile("schema_live_add");
        (void)co_await db.execute(add.front().sql());

        co_await db.in_transaction([](db_transaction& rolled_back) -> task<void> {
            (void)co_await rolled_back.execute("UPDATE schema_live_defaults SET amount = 4 WHERE id = 1");
            co_await rolled_back.rollback();
        });

        db_schema change_defaults({.driver_ = db_driver::mariadb});
        change_defaults.set_column_default(table, "amount", db_expr::value(5) + db_expr::value(2));
        change_defaults.set_column_default(table, "flags", db_expr::value(21));
        change_defaults.set_column_default(table, "label", db_expr::value(updated_label));
        const auto changes = change_defaults.compile("schema_live_set_defaults");
        co_await db.in_transaction([&](db_transaction& implicit_commit) -> task<void> {
            (void)co_await implicit_commit.execute("UPDATE schema_live_defaults SET label = 'explicit' WHERE id = 2");
            // ALTER TABLE implicitly commits even for this temporary table.
            (void)co_await implicit_commit.execute(changes[0].sql());
            co_await implicit_commit.rollback();
        });
        (void)co_await db.execute(changes[1].sql());
        (void)co_await db.execute(changes[2].sql());
        (void)co_await db.execute("INSERT INTO schema_live_defaults (id) VALUES (3)");

        db_schema drop_defaults({.driver_ = db_driver::mariadb});
        drop_defaults.drop_column_default(table, "label");
        const auto drop = drop_defaults.compile("schema_live_drop_default");
        (void)co_await db.execute(drop.front().sql());
        (void)co_await db.execute("INSERT INTO schema_live_defaults (id) VALUES (4)");

        const auto rows = co_await db.query("SELECT amount, label, note, enabled, doubled, tripled, flags + 0 AS bits FROM schema_live_defaults ORDER BY id");
        EXPECT_EQ(rows.size(), 4U);
        if (rows.size() != 4U) {
            co_return;
        }
        EXPECT_EQ(rows[0].at("amount").as<int>(), -3);
        EXPECT_EQ(rows[0].at("label").as<std::string_view>(), initial_label);
        EXPECT_EQ(rows[0].at("doubled").as<int>(), -6);
        EXPECT_EQ(rows[0].at("tripled").as<int>(), -9);
        EXPECT_EQ(rows[0].at("bits").as<int>(), 3);
        EXPECT_TRUE(rows[1].at("amount").is_null());
        EXPECT_TRUE(rows[1].at("doubled").is_null());
        EXPECT_TRUE(rows[1].at("tripled").is_null());
        EXPECT_EQ(rows[1].at("label").as<std::string_view>(), "explicit");
        EXPECT_EQ(rows[2].at("label").as<std::string_view>(), updated_label);
        EXPECT_TRUE(rows[3].at("label").is_null());
        for (const auto index : {2U, 3U}) {
            EXPECT_EQ(rows[index].at("amount").as<int>(), 7);
            EXPECT_EQ(rows[index].at("doubled").as<int>(), 14);
            EXPECT_EQ(rows[index].at("tripled").as<int>(), 21);
            EXPECT_EQ(rows[index].at("bits").as<int>(), 21);
        }
        for (const auto& row : rows) {
            EXPECT_TRUE(row.at("note").is_null());
            EXPECT_EQ(row.at("enabled").as<int>(), 1);
        }
    });
}
#endif

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_schema_postgresql_live_generated_identity_and_default_transitions) {
    using namespace ruvia;
    const auto* port_text = std::getenv("MIGRATION_PG_PORT");
    if (port_text == nullptr) {
        GTEST_SKIP() << "Set MIGRATION_PG_PORT to the isolated PostgreSQL migration test database port";
    }
    const std::string_view port_input(port_text);
    std::uint16_t port = 0;
    const auto [end, error] = std::from_chars(port_input.data(), port_input.data() + port_input.size(), port);
    ASSERT_EQ(error, std::errc{});
    ASSERT_EQ(end, port_input.data() + port_input.size());
    ASSERT_NE(port, 0);

    const db_config config{.driver_ = db_driver::postgresql, .port_ = port_number(port), .username_ = "ruvia", .password_ = "ruvia", .tls_ = {.mode_ = client_tls_mode::disabled}, .database_ = "ruvia", .connect_timeout_ = std::chrono::seconds(2), .command_timeout_ = std::chrono::seconds(2)};
    decltype(auto) attachment_io = test::new_test_io_context();
    event_loop_attachment attachment(attachment_io);
    db_client client(attachment.loop(), config);
    test::drive_backend_client(attachment, client, [](db_client& connected) -> task<void> {
        constexpr std::string_view table = "schema_live_pg_transitions";
        constexpr std::string_view metadata_query = "SELECT column_name, is_generated, is_identity, identity_generation, column_default FROM information_schema.columns WHERE table_schema = (SELECT nspname FROM pg_namespace WHERE oid = pg_my_temp_schema()) AND table_name = 'schema_live_pg_transitions' ORDER BY column_name";
        constexpr db_type_definition integer{.data_type_ = db_data_type::integer};
        const auto db = connected.executor();
        pg_schema creation;
        creation.create_table(pg_table_definition{.name_ = table, .columns_ = {{.name_ = "id", .type_ = integer, .primary_key_ = true}, {.name_ = "amount", .type_ = integer, .nullable_ = true}}, .temporary_ = true});
        const auto create = creation.compile("pg_live_create");
        (void)co_await db.execute(create.front().sql());
        (void)co_await db.execute("INSERT INTO schema_live_pg_transitions (id, amount) VALUES (1, 4), (2, NULL)");

        pg_schema addition;
        addition.add_column(table, pg_schema_column{.name_ = "doubled", .type_ = integer, .nullable_ = true, .generated_type_ = db_generated_type::stored, .as_expression_ = db_expr::column("amount") * db_expr::value(2)});
        addition.add_column(table, pg_schema_column{.name_ = "serial", .type_ = integer, .unique_ = true, .identity_ = pg_identity::always});
        addition.set_column_default(table, "amount", db_expr::value(8) - db_expr::value(1));
        const auto add = addition.compile("pg_live_add");
        (void)co_await db.execute(add.front().sql());
        (void)co_await db.execute("INSERT INTO schema_live_pg_transitions (id) VALUES (3)");

        pg_schema removal;
        removal.drop_column(table, "doubled");
        removal.drop_column(table, "serial");
        removal.drop_column_default(table, "amount");
        const auto drop = removal.compile("pg_live_drop");
        co_await db.in_transaction([&](db_transaction& transaction) -> task<void> {
            (void)co_await transaction.execute(drop.front().sql());
            (void)co_await transaction.execute("UPDATE schema_live_pg_transitions SET amount = 100 WHERE id = 1");
            co_await transaction.rollback();
        });

        const auto metadata = co_await db.query(metadata_query);
        EXPECT_EQ(metadata.size(), 4U);
        if (metadata.size() == 4U) {
            EXPECT_EQ(metadata[0].at("column_name").as<std::string_view>(), "amount");
            EXPECT_FALSE(metadata[0].at("column_default").is_null());
            EXPECT_EQ(metadata[1].at("column_name").as<std::string_view>(), "doubled");
            EXPECT_EQ(metadata[1].at("is_generated").as<std::string_view>(), "ALWAYS");
            EXPECT_EQ(metadata[3].at("column_name").as<std::string_view>(), "serial");
            EXPECT_EQ(metadata[3].at("is_identity").as<std::string_view>(), "YES");
            EXPECT_EQ(metadata[3].at("identity_generation").as<std::string_view>(), "ALWAYS");
        }
        const auto generated = co_await db.query("SELECT amount, doubled, serial FROM schema_live_pg_transitions ORDER BY id");
        EXPECT_EQ(generated.size(), 3U);
        if (generated.size() == 3U) {
            EXPECT_EQ(generated[0].at("amount").as<int>(), 4);
            EXPECT_EQ(generated[0].at("doubled").as<int>(), 8);
            EXPECT_TRUE(generated[1].at("amount").is_null());
            EXPECT_TRUE(generated[1].at("doubled").is_null());
            EXPECT_EQ(generated[2].at("amount").as<int>(), 7);
            EXPECT_EQ(generated[2].at("doubled").as<int>(), 14);
            EXPECT_GT(generated[2].at("serial").as<int>(), generated[0].at("serial").as<int>());
            EXPECT_GT(generated[2].at("serial").as<int>(), generated[1].at("serial").as<int>());
        }

        co_await db.in_transaction([&](db_transaction& committed) -> task<void> {
            (void)co_await committed.execute(drop.front().sql());
            (void)co_await committed.execute("INSERT INTO schema_live_pg_transitions (id) VALUES (4)");
            co_await committed.commit();
        });

        const auto plain = co_await db.query(metadata_query);
        EXPECT_EQ(plain.size(), 2U);
        if (plain.size() == 2U) {
            EXPECT_EQ(plain[0].at("column_name").as<std::string_view>(), "amount");
            EXPECT_TRUE(plain[0].at("column_default").is_null());
            EXPECT_EQ(plain[1].at("column_name").as<std::string_view>(), "id");
        }
        const auto preserved = co_await db.query("SELECT id, amount FROM schema_live_pg_transitions ORDER BY id");
        EXPECT_EQ(preserved.size(), 4U);
        if (preserved.size() == 4U) {
            EXPECT_EQ(preserved[0].at("amount").as<int>(), 4);
            EXPECT_TRUE(preserved[1].at("amount").is_null());
            EXPECT_EQ(preserved[2].at("amount").as<int>(), 7);
            EXPECT_EQ(preserved[3].at("id").as<int>(), 4);
            EXPECT_TRUE(preserved[3].at("amount").is_null());
        }
    });
}
#endif

TEST(Ruvia, db_schema_entity_relations_emit_owning_foreign_keys_and_one_to_one_unique) {
    db_schema schema({.driver_ = db_driver::postgresql});
    schema.create_table<schema_owner_type>();
    const auto migrations = schema.compile("relations");
    const auto sql = migrations[0].sql();
    EXPECT_TRUE(sql.find("FOREIGN KEY (\"parent_id\",\"parent_tenant_id\") REFERENCES \"schema_targets\" (\"id\",\"tenant_id\")") != std::string_view::npos);
    EXPECT_TRUE(sql.find("FOREIGN KEY (\"peer_id\") REFERENCES \"schema_targets\" (\"id\")") != std::string_view::npos);
    EXPECT_TRUE(sql.find("CONSTRAINT \"schema_owners_peer_key\" UNIQUE (\"peer_id\")") != std::string_view::npos);
    EXPECT_TRUE(sql.find("children") == std::string_view::npos);
}

RUVIA_DB_ENTITY(schema_long_name_parent_type, "long_name_parents", ruvia::db_column<"id", std::int64_t, ruvia::db_column_options{.primary_key_ = true}>);
RUVIA_DB_ENTITY(schema_long_name_entity_type,
    "abcdefghijklmn"
    "éééééééééééééééééééééééé"
    "a",
    ruvia::db_column<"id", std::int64_t, ruvia::db_column_options{.primary_key_ = true}>, ruvia::db_column<"first_parent", std::int64_t>, ruvia::db_column<"other_parent", std::int64_t>, ruvia::db_many_to_one<"a_shared_long_constraint_relation_to_parent_one", schema_long_name_parent_type, ruvia::db_join_column<"first_parent", "id">>, ruvia::db_many_to_one<"a_shared_long_constraint_relation_to_parent_two", schema_long_name_parent_type, ruvia::db_join_column<"other_parent", "id">>);

TEST(Ruvia, db_schema_long_table_names_have_distinct_valid_generated_keys) {
    for (const auto driver : {db_driver::postgresql, db_driver::mariadb}) {
        db_schema schema({.driver_ = driver});
        schema.create_table<schema_long_name_entity_type>();
        const auto migrations = schema.compile("long_identifiers");
        ASSERT_EQ(migrations.size(), 1U);
        const auto sql = migrations[0].sql();
        const auto quote = driver == db_driver::postgresql ? '"' : '`';
        EXPECT_NE(sql.find(schema_long_name_entity_type::table_name()), std::string_view::npos);
        std::array<std::string_view, 3> names;
        auto start = std::size_t{0};
        for (auto& name : names) {
            constexpr std::string_view clause = "CONSTRAINT ";
            const auto constraint = sql.find(clause, start);
            ASSERT_NE(constraint, std::string_view::npos);
            const auto quote_at = constraint + clause.size();
            ASSERT_EQ(sql[quote_at], quote);
            start = sql.find(quote, quote_at + 1);
            ASSERT_NE(start, std::string_view::npos);
            name = sql.substr(quote_at + 1, start - quote_at - 1);
            EXPECT_TRUE(ruvia::is_valid_utf8(name));
            if (driver == db_driver::postgresql) {
                EXPECT_LE(name.size(), 63U);
            } else {
                EXPECT_LE(ruvia::utf8_codepoint_count(name), 64U);
                if (name.ends_with("_fkey")) {
                    EXPECT_GT(name.size(), 64U);
                }
            }
        }
        EXPECT_TRUE(names[0].ends_with("_pkey"));
        EXPECT_TRUE(names[1].ends_with("_fkey"));
        EXPECT_TRUE(names[2].ends_with("_fkey"));
        EXPECT_NE(names[1], names[2]);
    }
}

TEST(Ruvia, db_schema_many_to_many_relation_table_has_composite_primary_key_and_two_foreign_keys) {
    db_schema schema({.driver_ = db_driver::postgresql});
    schema.create_relation_tables<schema_owner_type>();
    const auto migrations = schema.compile("relation_tables");
    const auto sql = migrations[0].sql();
    EXPECT_TRUE(sql.find("CREATE TABLE \"owner_labels\"") != std::string_view::npos);
    EXPECT_TRUE(sql.find("PRIMARY KEY (\"owner_id\",\"label_id\",\"label_tenant_id\")") != std::string_view::npos);
    EXPECT_TRUE(sql.find("FOREIGN KEY (\"owner_id\") REFERENCES \"schema_owners\" (\"id\")") != std::string_view::npos);
    EXPECT_TRUE(sql.find("FOREIGN KEY (\"label_id\",\"label_tenant_id\") REFERENCES \"schema_targets\" (\"id\",\"tenant_id\")") != std::string_view::npos);
    EXPECT_TRUE(sql.find("\"label_id\" BIGINT NOT NULL") != std::string_view::npos);
}

TEST(Ruvia, db_schema_qualified_types_and_replace_view_use_valid_ddl_grammar) {
    pg_schema schema;
    const std::array<std::string_view, 2> values{"on", "off"};
    schema.create_enum("app.state", values);
    schema.create_table(pg_table_definition{.name_ = "app.devices", .columns_ = {{.name_ = "state", .type_ = {.custom_name_ = "app.state"}}}});
    ruvia::db_query query;
    query.select(db_expr::column("state")).from("app.devices");
    schema.create_view("app.device_state", query, {.replace_ = true});
    const auto migrations = schema.compile("types");
    EXPECT_TRUE(migrations[0].sql().find("CREATE TYPE \"app\".\"state\" AS ENUM") != std::string_view::npos);
    EXPECT_TRUE(migrations[0].sql().find("\"state\" \"app\".\"state\" NOT NULL") != std::string_view::npos);
    EXPECT_TRUE(migrations[0].sql().find("CREATE OR REPLACE VIEW \"app\".\"device_state\" AS SELECT") != std::string_view::npos);
}

TEST(Ruvia, db_schema_procedure_builds_channel_guard_and_escapes_body_delimiters) {
    pg_procedure body;
    body.declare_row("channel", "link");
    ruvia::db_query channel;
    channel.from("link").where(db_expr::binary(db_expr::column("id"), ruvia::db_binary_operator::equal, db_expr::table_column("new", "link_id"))).lock({.mode_ = ruvia::db_row_lock::share});
    const std::array<std::string_view, 1> targets{"channel"};
    body.select_into(channel, targets, ruvia::pg_select_into_mode::strict);
    body.begin_if(db_expr::binary(db_expr::table_column("channel", "protocol"), ruvia::db_binary_operator::not_equal, db_expr::table_column("new", "protocol")));
    body.raise_exception("channel mismatch $ruvia$ 'quoted'", "23514");
    body.end_if();
    body.assign("new.revision", db_expr::binary(db_expr::table_column("old", "revision"), ruvia::db_binary_operator::add, db_expr::value(1)));
    body.return_value(db_expr::column("new"));
    pg_schema schema;
    schema.create_trigger_function("app.bind_channel", body);
    schema.create_trigger({.name_ = "bind_channel", .table_ = "app.device", .function_ = "app.bind_channel", .events_ = {pg_trigger_event::insert, pg_trigger_event::update}});
    const auto migrations = schema.compile("guard");
    EXPECT_TRUE(migrations[0].sql().find("\"channel\" \"link\"%ROWTYPE") != std::string_view::npos);
    EXPECT_TRUE(migrations[0].sql().find("FOR SHARE INTO STRICT \"channel\"") != std::string_view::npos);
    EXPECT_TRUE(migrations[0].sql().find("AS $ruvia1$") != std::string_view::npos);
    EXPECT_TRUE(migrations[0].sql().find("DO $ruvia2$") == 0);
    EXPECT_TRUE(migrations[0].sql().find("BEFORE INSERT OR UPDATE ON \"app\".\"device\" FOR EACH ROW EXECUTE FUNCTION \"app\".\"bind_channel\"()") != std::string_view::npos);
}

TEST(Ruvia, db_schema_timescale_policies_are_typed_function_calls_and_table_options) {
    auto interval = pg_expr::interval("7 days");
    pg_schema schema;
    auto ts = schema.timescale();
    ts.create_hypertable({.table_ = "telemetry.events", .time_column_ = "ts", .chunk_interval_ = interval, .if_not_exists_ = true});
    ts.set_compression("telemetry.events", {.segment_by_ = {"device_id"}, .order_by_ = {{"ts", ruvia::order_direction::desc}}});
    ts.add_compression_policy("telemetry.events", interval, {.if_not_exists_ = true});
    ts.add_retention_policy("telemetry.events", pg_expr::interval("90 days"));
    const auto migrations = schema.compile("storage");
    EXPECT_TRUE(migrations[0].sql().find("\"create_hypertable\"(E'\"telemetry\".\"events\"', \"by_range\"(E'ts', CAST(E'7 days' AS INTERVAL))") != std::string_view::npos);
    EXPECT_TRUE(migrations[0].sql().find("\"timescaledb\".\"compress\" = true") != std::string_view::npos);
    EXPECT_TRUE(migrations[0].sql().find("\"compress_after\" => CAST(E'7 days' AS INTERVAL)") != std::string_view::npos);
    EXPECT_TRUE(migrations[0].sql().find("\"drop_after\" => CAST(E'90 days' AS INTERVAL)") != std::string_view::npos);
}

TEST(Ruvia, db_schema_single_perform_and_control_flow_have_complete_blocks) {
    pg_schema schema;
    schema.perform(db_expr::call("pg_notify", {db_expr::value("channel"), db_expr::value("body $ruvia$")}));
    const auto migrations = schema.compile("notify");
    EXPECT_TRUE(migrations[0].sql().find("DO $ruvia1$ BEGIN PERFORM") == 0);
    pg_procedure body;
    body.begin_if(db_expr::value(true));
    EXPECT_TRUE(throws_on([&] {
        (void)body.body();
    }));
    body.end_if();
    EXPECT_TRUE(throws_on([&] {
        body.otherwise();
    }));
    ruvia::db_query removed;
    removed.delete_from("t").returning({db_expr::column("id")});
    EXPECT_TRUE(throws_on([&] {
        schema.create_view("v", removed);
    }));
    ruvia::db_query read;
    read.with("removed", removed).from("removed");
    EXPECT_TRUE(throws_on([&] {
        schema.create_view("v", read);
    }));
}

TEST(Ruvia, db_schema_ddl_operations_and_table_options_render_for_both_drivers) {
    const auto pg_default = db_expr::value("pending");
    pg_schema pg;
    pg.create_schema("cs_pg", {.if_not_exists_ = true});
    pg.create_table(pg_table_definition{.name_ = "cs_pg.records", .columns_ = {{.name_ = "id", .type_ = {.data_type_ = db_data_type::big_int}, .identity_ = pg_identity::always}, {.name_ = "name", .type_ = {.data_type_ = db_data_type::varchar, .length_ = 32}, .nullable_ = true, .unique_ = true}, {.name_ = "state", .type_ = {.data_type_ = db_data_type::text}, .default_value_ = pg_default}}, .if_not_exists_ = true, .unlogged_ = true});
    pg.rename_table("cs_pg.records", "records_renamed");
    pg.add_column("cs_pg.records_renamed", pg_schema_column{.name_ = "created_at", .type_ = {.data_type_ = db_data_type::timestamp_tz}, .nullable_ = true}, {.if_not_exists_ = true});
    pg.rename_column("cs_pg.records_renamed", {.from_ = "created_at", .to_ = "created_on"});
    pg.alter_column_type("cs_pg.records_renamed", "state", {.data_type_ = db_data_type::varchar, .length_ = 64}, db_expr::column("state"));
    pg.set_column_nullable("cs_pg.records_renamed", "state", ruvia::pg_column_nullability::nullable);
    pg.set_column_nullable("cs_pg.records_renamed", "state", ruvia::pg_column_nullability::not_null);
    pg.set_column_default("cs_pg.records_renamed", "state", db_expr::value("ready"));
    pg.drop_column_default("cs_pg.records_renamed", "state");
    pg.drop_column("cs_pg.records_renamed", "created_on", {.if_exists_ = true, .behavior_ = pg_drop_behavior::cascade});
    pg.drop_table("cs_pg.records_renamed", {.if_exists_ = true, .behavior_ = pg_drop_behavior::cascade});
    pg.drop_schema("cs_pg", {.if_exists_ = true, .behavior_ = pg_drop_behavior::cascade});
    const auto pg_migrations = pg.compile("cs_pg_ops");
    EXPECT_EQ(pg_migrations.size(), std::size_t{1});
    const auto pg_sql = pg_migrations[0].sql();
    EXPECT_TRUE(pg_sql.find("CREATE SCHEMA IF NOT EXISTS \"cs_pg\"") != std::string_view::npos);
    EXPECT_TRUE(pg_sql.find("CREATE UNLOGGED TABLE IF NOT EXISTS \"cs_pg\".\"records\"") != std::string_view::npos);
    EXPECT_TRUE(pg_sql.find("GENERATED ALWAYS AS IDENTITY") != std::string_view::npos);
    EXPECT_TRUE(pg_sql.find("VARCHAR(32) UNIQUE") != std::string_view::npos);
    EXPECT_TRUE(pg_sql.find("ALTER COLUMN \"state\" TYPE VARCHAR(64) USING \"state\"") != std::string_view::npos);
    EXPECT_TRUE(pg_sql.find("DROP COLUMN IF EXISTS \"created_on\" CASCADE") != std::string_view::npos);
    EXPECT_TRUE(pg_sql.find("DROP SCHEMA IF EXISTS \"cs_pg\" CASCADE") != std::string_view::npos);

    db_schema maria({.driver_ = db_driver::mariadb});
    maria.create_schema("cs_maria", {.if_not_exists_ = true});
    maria.create_table({.name_ = "cs_maria.records", .columns_ = {{.name_ = "id", .type_ = {.data_type_ = db_data_type::big_int}, .identity_ = true}, {.name_ = "state", .type_ = {.data_type_ = db_data_type::varchar, .length_ = 32}, .nullable_ = true, .default_value_ = db_expr::value("ready")}}, .if_not_exists_ = true});
    maria.add_column("cs_maria.records", {.name_ = "note", .type_ = {.data_type_ = db_data_type::text}, .nullable_ = true}, {.if_not_exists_ = true});
    maria.rename_column("cs_maria.records", {.from_ = "note", .to_ = "memo"});
    maria.set_column_default("cs_maria.records", "memo", db_expr::value("n/a"));
    maria.drop_column_default("cs_maria.records", "memo");
    maria.drop_column("cs_maria.records", "memo", {.if_exists_ = true});
    maria.add_constraint("cs_maria.records", {.name_ = "records_state_unique", .kind_ = ruvia::db_constraint_kind::unique, .columns_ = {"state"}});
    maria.drop_constraint("cs_maria.records", "records_state_unique", {.if_exists_ = true});
    maria.rename_table("cs_maria.records", "records_renamed");
    maria.drop_table("cs_maria.records_renamed", {.if_exists_ = true});
    maria.drop_schema("cs_maria", {.if_exists_ = true});
    const auto maria_migrations = maria.compile("cs_maria_ops");
    EXPECT_EQ(maria_migrations.size(), std::size_t{12});
    EXPECT_EQ(maria_migrations[0].id(), "cs_maria_ops_1");
    EXPECT_TRUE(maria_migrations[1].sql().find("CREATE TABLE IF NOT EXISTS `cs_maria`.`records`") != std::string_view::npos);
    EXPECT_TRUE(maria_migrations[1].sql().find("AUTO_INCREMENT") != std::string_view::npos);
    EXPECT_TRUE(maria_migrations[2].sql().find("ADD COLUMN IF NOT EXISTS `note` TEXT") != std::string_view::npos);
    EXPECT_TRUE(maria_migrations[9].sql().find("ALTER TABLE `cs_maria`.`records` RENAME TO `cs_maria`.`records_renamed`") != std::string_view::npos);
    EXPECT_TRUE(maria_migrations[10].sql().find("DROP TABLE IF EXISTS `cs_maria`.`records_renamed`") != std::string_view::npos);
    for (const auto& migration : maria_migrations) {
        EXPECT_TRUE(migration.sql().find("CASCADE") == std::string_view::npos);
    }
}

TEST(Ruvia, db_schema_drop_distinguishes_schema_names_from_qualified_tables) {
    pg_schema pg;
    pg.drop_schema("archive.events", {.if_exists_ = true, .behavior_ = pg_drop_behavior::cascade});
    pg.drop_table("archive.events", {.if_exists_ = true, .behavior_ = pg_drop_behavior::restrict});

    const auto migrations = pg.compile("drop_names");
    ASSERT_EQ(migrations.size(), std::size_t{1});
    const auto sql = migrations.front().sql();
    EXPECT_NE(sql.find("DROP SCHEMA IF EXISTS \"archive.events\" CASCADE"), std::string_view::npos);
    EXPECT_NE(sql.find("DROP TABLE IF EXISTS \"archive\".\"events\""), std::string_view::npos);
}

TEST(Ruvia, db_schema_constraints_cover_actions_deferred_not_valid_and_rejections) {
    pg_schema pg;
    pg.add_constraint("cs_child", pg_schema_constraint{.name_ = "child_fk", .kind_ = ruvia::db_constraint_kind::foreign_key, .columns_ = {"parent_id"}, .referenced_table_ = "cs_parent", .referenced_columns_ = {"id"}, .on_delete_ = ruvia::db_referential_action::set_null, .on_update_ = ruvia::db_referential_action::set_default, .deferrable_ = true, .initially_deferred_ = true, .not_valid_ = true});
    pg.add_constraint("cs_child", pg_schema_constraint{.name_ = "child_unique", .kind_ = ruvia::db_constraint_kind::unique, .columns_ = {"parent_id"}, .deferrable_ = true});
    pg.add_constraint("cs_child", pg_schema_constraint{.name_ = "child_check", .kind_ = ruvia::db_constraint_kind::check, .not_valid_ = true, .check_ = db_expr::binary(db_expr::column("amount"), ruvia::db_binary_operator::greater_equal, db_expr::value(0))});
    pg.validate_constraint("cs_child", "child_fk");
    const auto migrations = pg.compile("cs_constraints");
    EXPECT_EQ(migrations.size(), std::size_t{1});
    const auto sql = migrations[0].sql();
    EXPECT_TRUE(sql.find("ON DELETE SET NULL ON UPDATE SET DEFAULT DEFERRABLE INITIALLY DEFERRED NOT VALID") != std::string_view::npos);
    EXPECT_TRUE(sql.find("CONSTRAINT \"child_unique\" UNIQUE (\"parent_id\") DEFERRABLE") != std::string_view::npos);
    EXPECT_TRUE(sql.find("CONSTRAINT \"child_check\" CHECK ((\"amount\" >= 0)) NOT VALID") != std::string_view::npos);
    EXPECT_TRUE(sql.find("VALIDATE CONSTRAINT \"child_fk\"") != std::string_view::npos);

    pg_table_definition invalid_table{.name_ = "cs_invalid", .columns_ = {{.name_ = "id", .type_ = {.data_type_ = db_data_type::big_int}}}, .constraints_ = {{.name_ = "bad", .kind_ = ruvia::db_constraint_kind::unique, .columns_ = {"id"}, .not_valid_ = true}}};
    EXPECT_TRUE(throws_on([&] {
        pg.create_table(invalid_table);
    }));
    EXPECT_TRUE(throws_on([&] {
        pg.add_constraint("cs_child", pg_schema_constraint{.name_ = "bad", .kind_ = ruvia::db_constraint_kind::unique, .columns_ = {"id"}, .initially_deferred_ = true});
    }));
    EXPECT_TRUE(throws_on([&] {
        pg.add_constraint("cs_child", pg_schema_constraint{.name_ = "bad", .kind_ = ruvia::db_constraint_kind::check, .deferrable_ = true, .check_ = db_expr::value(true)});
    }));
    EXPECT_TRUE(throws_on([&] {
        pg.add_constraint("cs_child", pg_schema_constraint{.name_ = "bad", .kind_ = ruvia::db_constraint_kind::unique, .columns_ = {"id"}, .not_valid_ = true});
    }));
    EXPECT_TRUE(throws_on([&] {
        pg.add_constraint("cs_child", pg_schema_constraint{.name_ = "bad", .kind_ = ruvia::db_constraint_kind::foreign_key, .columns_ = {"id"}, .referenced_table_ = "cs_parent", .referenced_columns_ = {}});
    }));
    EXPECT_TRUE(throws_on([&] {
        pg.add_constraint("cs_child", pg_schema_constraint{.name_ = "bad", .kind_ = ruvia::db_constraint_kind::check});
    }));
}

TEST(Ruvia, db_schema_mariadb_rejects_foreign_key_set_default) {
    using ruvia::db_referential_action;
    const db_schema_column column{.name_ = "parent_id", .type_ = {.data_type_ = db_data_type::big_int}, .default_value_ = db_expr::value(42)};
    db_schema_constraint foreign_key{.name_ = "child_parent_fk", .kind_ = ruvia::db_constraint_kind::foreign_key, .columns_ = {"parent_id"}, .referenced_table_ = "parents", .referenced_columns_ = {"id"}, .on_delete_ = db_referential_action::set_default};
    db_schema schema({.driver_ = db_driver::mariadb});
    EXPECT_THROW(schema.create_table({.name_ = "children", .columns_ = {column}, .constraints_ = {foreign_key}}), std::invalid_argument);
    foreign_key.on_delete_ = db_referential_action::restrict;
    foreign_key.on_update_ = db_referential_action::set_default;
    EXPECT_THROW(schema.add_constraint("children", foreign_key), std::invalid_argument);
    foreign_key.on_update_ = db_referential_action::cascade;
    schema.create_table({.name_ = "children", .columns_ = {column}, .constraints_ = {foreign_key}});
    const auto migrations = schema.compile("children_foreign_key");
    ASSERT_EQ(migrations.size(), std::size_t{1});
    EXPECT_NE(migrations[0].sql().find("DEFAULT 42"), std::string_view::npos);
    EXPECT_NE(migrations[0].sql().find("ON DELETE RESTRICT ON UPDATE CASCADE"), std::string_view::npos);
}

TEST(Ruvia, db_schema_constructor_table_flags_and_compile_boundaries_are_checked) {
    EXPECT_TRUE(throws_on([&] {
        db_schema invalid({});
    }));
    db_schema empty({.driver_ = db_driver::postgresql});
    EXPECT_TRUE(empty.compile("cs_empty").empty());
    EXPECT_TRUE(throws_on([&] {
        (void)empty.compile("");
    }));

    db_schema pg({.driver_ = db_driver::postgresql});
    pg.create_table({.name_ = "cs_temp_pg", .columns_ = {{.name_ = "id", .type_ = {.data_type_ = db_data_type::integer}}}, .temporary_ = true});
    EXPECT_TRUE(pg.compile("cs_temp_pg")[0].sql().find("CREATE TEMPORARY TABLE") != std::string_view::npos);
    db_schema maria({.driver_ = db_driver::mariadb});
    maria.create_table({.name_ = "cs_temp_maria", .columns_ = {{.name_ = "id", .type_ = {.data_type_ = db_data_type::integer}}}, .temporary_ = true});
    EXPECT_TRUE(maria.compile("cs_temp_maria")[0].sql().find("CREATE TEMPORARY TABLE") != std::string_view::npos);
    EXPECT_TRUE(throws_on([&] {
        pg_schema invalid;
        invalid.create_table(pg_table_definition{.name_ = "cs_invalid_flags", .columns_ = {{.name_ = "id", .type_ = {.data_type_ = db_data_type::integer}}}, .temporary_ = true, .unlogged_ = true});
    }));
    EXPECT_TRUE(throws_on([&] {
        pg.create_table({.name_ = "cs_duplicate", .columns_ = {{.name_ = "id", .type_ = {.data_type_ = db_data_type::integer}}, {.name_ = "id", .type_ = {.data_type_ = db_data_type::integer}}}});
    }));
}

TEST(Ruvia, db_schema_index_variants_and_portable_btree_indexes) {
    const auto predicate = db_expr::binary(db_expr::column("active"), ruvia::db_binary_operator::equal, db_expr::value(true));
    pg_schema pg;
    pg.create_index(pg_index_definition{.name_ = "cs_idx", .table_ = "cs_records", .keys_ = {{.column_ = "name", .order_ = ruvia::order_direction::desc, .nulls_ = ruvia::db_nulls_order::last, .operator_class_ = "text_ops"}, {.expression_ = db_expr::column("lower_name")}}, .unique_ = true, .if_not_exists_ = true, .method_ = pg_index_method::btree, .include_ = {"id"}, .where_ = predicate});
    const auto pg_migrations = pg.compile("cs_index");
    EXPECT_EQ(pg_migrations.size(), std::size_t{1});
    EXPECT_TRUE(pg_migrations[0].sql().find("CREATE UNIQUE INDEX IF NOT EXISTS \"cs_idx\" ON \"cs_records\" USING btree") != std::string_view::npos);
    EXPECT_TRUE(pg_migrations[0].sql().find("\"name\" \"text_ops\" DESC NULLS LAST, (\"lower_name\")") != std::string_view::npos);
    EXPECT_TRUE(pg_migrations[0].sql().find("INCLUDE (\"id\") WHERE (\"active\" = TRUE)") != std::string_view::npos);

    pg_schema concurrent;
    concurrent.create_index(pg_index_definition{.name_ = "cs_concurrent", .table_ = "cs_records", .keys_ = {{.column_ = "id"}}, .concurrently_ = true});
    const auto concurrent_migrations = concurrent.compile("cs_concurrent");
    EXPECT_EQ(concurrent_migrations[0].atomicity(), ruvia::db_migration_atomicity::unwrapped);
    pg_schema drop;
    drop.drop_index("cs_records.cs_idx", {.concurrently_ = true, .if_exists_ = true});
    EXPECT_TRUE(drop.compile("cs_drop_index")[0].sql().find("DROP INDEX CONCURRENTLY IF EXISTS \"cs_records\".\"cs_idx\"") != std::string_view::npos);

    EXPECT_TRUE(throws_on([&] {
        pg_schema invalid;
        invalid.create_index(pg_index_definition{.name_ = "bad", .table_ = "t", .keys_ = {{.column_ = "id", .expression_ = db_expr::column("id")}}});
    }));
    EXPECT_TRUE(throws_on([&] {
        pg_schema invalid;
        invalid.create_index(pg_index_definition{.name_ = "bad", .table_ = "t", .keys_ = {{.column_ = "id"}, {.column_ = ""}}});
    }));
    db_schema portable_pg({.driver_ = db_driver::postgresql});
    portable_pg.create_index({.name_ = "cs_pg_idx", .table_ = "cs_records", .keys_ = {{.column_ = "name", .order_ = ruvia::order_direction::desc}}, .unique_ = true, .if_not_exists_ = true});
    EXPECT_TRUE(portable_pg.compile("cs_pg_idx")[0].sql().find("CREATE UNIQUE INDEX IF NOT EXISTS \"cs_pg_idx\" ON \"cs_records\" USING btree") != std::string_view::npos);
    db_schema maria({.driver_ = db_driver::mariadb});
    maria.create_index({.name_ = "cs_maria_idx", .table_ = "cs_records", .keys_ = {{.column_ = "name", .order_ = ruvia::order_direction::desc}}, .unique_ = true, .if_not_exists_ = true});
    EXPECT_TRUE(maria.compile("cs_maria_idx")[0].sql().find("CREATE UNIQUE INDEX IF NOT EXISTS `cs_maria_idx` USING btree ON `cs_records`") != std::string_view::npos);
}

TEST(Ruvia, db_schema_views_enums_extensions_and_commands_cover_dialect_boundaries) {
    ruvia::db_query query;
    query.select(db_expr::column("id")).from("cs_records");
    pg_schema pg;
    const std::array<std::string_view, 2> values{"new", "done"};
    pg.create_enum("cs_status", values);
    pg.drop_enum("cs_status", {.if_exists_ = true, .behavior_ = pg_drop_behavior::cascade});
    pg.create_extension("hstore", {.if_not_exists_ = true});
    pg.create_view("cs_view", query, {.replace_ = true});
    pg.drop_view("cs_view", {.if_exists_ = true, .behavior_ = pg_drop_behavior::cascade});
    pg.create_materialized_view("cs_mat", query);
    pg.drop_materialized_view("cs_mat", {.if_exists_ = true, .behavior_ = pg_drop_behavior::restrict});
    ruvia::db_query command;
    command.update("cs_records").set("state", db_expr::value("done"));
    pg.execute(command);
    const auto migrations = pg.compile("cs_objects");
    EXPECT_EQ(migrations.size(), std::size_t{1});
    const auto sql = migrations[0].sql();
    EXPECT_TRUE(sql.find("CREATE TYPE \"cs_status\" AS ENUM (E'new',E'done')") != std::string_view::npos);
    EXPECT_TRUE(sql.find("DROP TYPE IF EXISTS \"cs_status\" CASCADE") != std::string_view::npos);
    EXPECT_TRUE(sql.find("CREATE EXTENSION IF NOT EXISTS \"hstore\"") != std::string_view::npos);
    EXPECT_TRUE(sql.find("CREATE OR REPLACE VIEW \"cs_view\" AS SELECT") != std::string_view::npos);
    EXPECT_TRUE(sql.find("CREATE MATERIALIZED VIEW \"cs_mat\" AS SELECT") != std::string_view::npos);
    EXPECT_TRUE(sql.find("DROP MATERIALIZED VIEW IF EXISTS \"cs_mat\"") != std::string_view::npos);
    EXPECT_TRUE(sql.find("UPDATE \"cs_records\" SET \"state\" = E'done'") != std::string_view::npos);
    pg_schema enum_addition;
    enum_addition.add_enum_value("cs_status", "archived", {.if_not_exists_ = true});
    const auto enum_migrations = enum_addition.compile("cs_enum_addition");
    EXPECT_EQ(enum_migrations.size(), std::size_t{1});
    EXPECT_TRUE(enum_migrations[0].sql().find("ALTER TYPE \"cs_status\" ADD VALUE IF NOT EXISTS E'archived'") != std::string_view::npos);

    db_schema maria({.driver_ = db_driver::mariadb});
    maria.create_view("cs_view", query);
    maria.drop_view("cs_view", {.if_exists_ = true});
    maria.execute(command);
    EXPECT_TRUE(maria.compile("cs_objects").size() == std::size_t{3});
    EXPECT_TRUE(throws_on([&] {
        pg.create_view("bad", command);
    }));
    EXPECT_TRUE(throws_on([&] {
        pg.create_materialized_view("bad", command);
    }));
    EXPECT_TRUE(throws_on([&] {
        pg.create_enum("empty", {});
    }));
    ruvia::db_query returned;
    returned.delete_from("cs_records").returning({db_expr::column("id")});
    EXPECT_TRUE(throws_on([&] {
        pg.execute(returned);
    }));
}

TEST(Ruvia, db_schema_trigger_variants_cover_events_timing_when_arguments_and_rejections) {
    const auto when = db_expr::binary(db_expr::column("enabled"), ruvia::db_binary_operator::equal, db_expr::value(true));
    pg_procedure procedure;
    procedure.return_value();
    pg_schema pg;
    pg.create_trigger_function("cs_trigger_fn", procedure, {.replace_ = true});
    pg.create_trigger({.name_ = "cs_before_insert", .table_ = "cs_records", .function_ = "cs_trigger_fn", .events_ = {pg_trigger_event::insert}});
    pg.create_trigger({.name_ = "cs_after_update", .table_ = "cs_records", .function_ = "cs_trigger_fn", .timing_ = pg_trigger_timing::after, .events_ = {pg_trigger_event::update}, .update_columns_ = {"state", "enabled"}, .when_ = when, .arguments_ = {"arg 'one'", "two"}});
    pg.create_trigger({.name_ = "cs_statement", .table_ = "cs_records", .function_ = "cs_trigger_fn", .events_ = {pg_trigger_event::delete_, pg_trigger_event::truncate}, .for_each_row_ = false});
    pg.create_trigger({.name_ = "cs_instead", .table_ = "cs_records_view", .function_ = "cs_trigger_fn", .timing_ = pg_trigger_timing::instead_of, .events_ = {pg_trigger_event::insert}});
    pg.drop_trigger("cs_records", "cs_after_update", {.if_exists_ = true});
    pg.drop_trigger_function("cs_trigger_fn", {.if_exists_ = true, .behavior_ = pg_drop_behavior::cascade});
    const auto migrations = pg.compile("cs_triggers");
    EXPECT_EQ(migrations.size(), std::size_t{1});
    const auto sql = migrations[0].sql();
    EXPECT_TRUE(sql.find("CREATE OR REPLACE FUNCTION \"cs_trigger_fn\"() RETURNS trigger LANGUAGE plpgsql") != std::string_view::npos);
    EXPECT_TRUE(sql.find("AFTER UPDATE OF \"state\", \"enabled\" ON \"cs_records\" FOR EACH ROW WHEN ((\"enabled\" = TRUE)) EXECUTE FUNCTION \"cs_trigger_fn\"(E'arg ''one''', E'two')") != std::string_view::npos);
    EXPECT_TRUE(sql.find("DELETE OR TRUNCATE ON \"cs_records\" FOR EACH STATEMENT") != std::string_view::npos);
    EXPECT_TRUE(sql.find("INSTEAD OF INSERT ON \"cs_records_view\" FOR EACH ROW") != std::string_view::npos);
    EXPECT_TRUE(sql.find("DROP TRIGGER IF EXISTS \"cs_after_update\" ON \"cs_records\"") != std::string_view::npos);
    EXPECT_TRUE(sql.find("DROP FUNCTION IF EXISTS \"cs_trigger_fn\"() CASCADE") != std::string_view::npos);

    EXPECT_TRUE(throws_on([&] {
        pg.create_trigger({.name_ = "bad", .table_ = "t", .function_ = "f"});
    }));
    EXPECT_TRUE(throws_on([&] {
        pg.create_trigger({.name_ = "bad", .table_ = "t", .function_ = "f", .events_ = {pg_trigger_event::insert, pg_trigger_event::insert}});
    }));
    EXPECT_TRUE(throws_on([&] {
        pg.create_trigger({.name_ = "bad", .table_ = "t", .function_ = "f", .events_ = {pg_trigger_event::insert}, .update_columns_ = {"x"}});
    }));
    EXPECT_TRUE(throws_on([&] {
        pg.create_trigger({.name_ = "bad", .table_ = "t", .function_ = "f", .events_ = {pg_trigger_event::truncate}});
    }));
    EXPECT_TRUE(throws_on([&] {
        pg.create_trigger({.name_ = "bad", .table_ = "t", .function_ = "f", .timing_ = pg_trigger_timing::instead_of, .events_ = {pg_trigger_event::insert}, .for_each_row_ = false});
    }));
    EXPECT_TRUE(throws_on([&] {
        pg.create_trigger({.name_ = "bad", .table_ = "t", .function_ = "f", .timing_ = pg_trigger_timing::instead_of, .events_ = {pg_trigger_event::insert}, .when_ = when});
    }));
}

TEST(Ruvia, db_schema_timescale_options_cover_direct_settings_and_rejections) {
    const auto interval = pg_expr::interval("1 day");
    pg_schema pg;
    const std::array table_options{pg_table_option{"autovacuum_enabled", true}, pg_table_option{"fillfactor", std::int64_t{80}}, pg_table_option{"toast_tuple_target", "128"}};
    pg.set_table_options("cs_events", table_options);
    pg.set_database_option("cs_db", {.name_ = "timescaledb.max_background_workers", .value_ = "8"});
    pg_timescale ts(pg);
    ts.set_chunk_time_interval("cs_events", interval);
    ts.set_compression("cs_events", {.enabled_ = false});
    ts.remove_compression_policy("cs_events", {.if_exists_ = true});
    ts.remove_retention_policy("cs_events", {.if_exists_ = true});
    const auto migrations = pg.compile("cs_timescale_options");
    EXPECT_EQ(migrations.size(), std::size_t{1});
    const auto sql = migrations[0].sql();
    EXPECT_TRUE(sql.find("ALTER TABLE \"cs_events\" SET (\"autovacuum_enabled\" = true, \"fillfactor\" = 80, \"toast_tuple_target\" = E'128')") != std::string_view::npos);
    EXPECT_TRUE(sql.find("ALTER DATABASE \"cs_db\" SET \"timescaledb\".\"max_background_workers\" TO E'8'") != std::string_view::npos);
    EXPECT_TRUE(sql.find("\"set_chunk_time_interval\"(E'\"cs_events\"', CAST(E'1 day' AS INTERVAL))") != std::string_view::npos);
    EXPECT_TRUE(sql.find("\"timescaledb\".\"compress\" = false") != std::string_view::npos);
    EXPECT_TRUE(sql.find("\"remove_compression_policy\"(E'\"cs_events\"', \"if_exists\" => TRUE)") != std::string_view::npos);
    EXPECT_TRUE(sql.find("\"remove_retention_policy\"(E'\"cs_events\"', \"if_exists\" => TRUE)") != std::string_view::npos);
    EXPECT_TRUE(throws_on([&] {
        pg.set_table_options("cs_events", std::span<const pg_table_option>());
    }));
    const std::array duplicate_options{pg_table_option{"fillfactor", std::int64_t{80}}, pg_table_option{"fillfactor", std::int64_t{90}}};
    EXPECT_TRUE(throws_on([&] {
        pg.set_table_options("cs_events", duplicate_options);
    }));
    EXPECT_TRUE(throws_on([&] {
        ts.set_compression("cs_events", {.enabled_ = false, .segment_by_ = {"device_id"}});
    }));
}

TEST(Ruvia, db_procedure_definitions_render_and_validate) {
    pg_procedure procedure;
    procedure.declare_variable({.name_ = "counter", .type_ = {.data_type_ = db_data_type::integer}, .default_value_ = db_expr::value(0)});
    procedure.declare_row("row_value", "cs_records");
    procedure.declare_record("record_value");
    procedure.assign("counter", db_expr::binary(db_expr::column("counter"), ruvia::db_binary_operator::add, db_expr::value(1)));
    ruvia::db_query select;
    select.select(db_expr::column("id")).from("cs_records");
    const std::array<std::string_view, 1> targets{"row_value"};
    procedure.select_into(select, targets, ruvia::pg_select_into_mode::lax);
    procedure.select_into(select, targets, ruvia::pg_select_into_mode::strict);
    ruvia::db_query command;
    command.update("cs_records").set("state", db_expr::value("done"));
    procedure.execute(command);
    procedure.perform(db_expr::call("pg_notify", {db_expr::value("cs"), db_expr::value("body")}));
    procedure.begin_if(db_expr::column("enabled"));
    procedure.else_if(db_expr::column("fallback"));
    procedure.otherwise();
    procedure.end_if();
    procedure.begin_block();
    procedure.catch_sql_state("23505");
    procedure.end_block();
    procedure.return_value();
    procedure.raise_exception("failed", "P0001");
    const auto body = procedure.body();
    EXPECT_TRUE(body.find("DECLARE\n") == 0);
    EXPECT_TRUE(body.find("\"counter\" INTEGER := 0;") != std::string_view::npos);
    EXPECT_TRUE(body.find("\"row_value\" \"cs_records\"%ROWTYPE;") != std::string_view::npos);
    EXPECT_TRUE(body.find("SELECT \"id\" FROM \"cs_records\" INTO \"row_value\";") != std::string_view::npos);
    EXPECT_TRUE(body.find("INTO STRICT \"row_value\";") != std::string_view::npos);
    EXPECT_TRUE(body.find("ELSIF \"fallback\" THEN") != std::string_view::npos);
    EXPECT_TRUE(body.find("EXCEPTION\nWHEN SQLSTATE E'23505'") != std::string_view::npos);
    EXPECT_TRUE(body.find("RETURN;\nRAISE EXCEPTION USING MESSAGE = E'failed'") != std::string_view::npos);

    pg_schema pg;
    pg.create_schema("cs_nested");
    pg_procedure applied;
    applied.apply(pg);
    EXPECT_TRUE(applied.body().find("CREATE SCHEMA \"cs_nested\";") != std::string_view::npos);
    pg_schema non_transactional;
    non_transactional.create_index(pg_index_definition{.name_ = "cs_idx", .table_ = "cs_records", .keys_ = {{.column_ = "id"}}, .concurrently_ = true});
    EXPECT_TRUE(throws_on([&] {
        applied.apply(non_transactional);
    }));

    EXPECT_TRUE(throws_on([&] {
        procedure.declare_record("counter");
    }));
    EXPECT_TRUE(throws_on([&] {
        pg_procedure invalid;
        invalid.execute(select);
    }));
    EXPECT_TRUE(throws_on([&] {
        pg_procedure invalid;
        invalid.select_into(command, targets);
    }));
    EXPECT_TRUE(throws_on([&] {
        pg_procedure invalid;
        invalid.select_into(select, {});
    }));
    EXPECT_TRUE(throws_on([&] {
        pg_procedure invalid;
        invalid.else_if(db_expr::value(true));
    }));
    EXPECT_TRUE(throws_on([&] {
        pg_procedure invalid;
        invalid.otherwise();
    }));
    EXPECT_TRUE(throws_on([&] {
        pg_procedure invalid;
        invalid.end_if();
    }));
    EXPECT_TRUE(throws_on([&] {
        pg_procedure invalid;
        invalid.catch_sql_state("23505");
    }));
    EXPECT_TRUE(throws_on([&] {
        pg_procedure invalid;
        invalid.begin_block();
        invalid.catch_sql_state("bad");
    }));
    EXPECT_TRUE(throws_on([&] {
        pg_procedure invalid;
        invalid.end_block();
    }));
    EXPECT_TRUE(throws_on([&] {
        pg_procedure invalid;
        invalid.raise_exception("bad", "00000");
    }));
}

RUVIA_DB_ENTITY(devices_read_only_entity, "devices", ruvia::db_column<"id", std::int64_t, ruvia::db_column_options{.primary_key_ = true}>, ruvia::db_column<"protocol_address", std::string, ruvia::db_column_options{.read_only_ = true}>);

TEST(Ruvia, db_schema_trigger_transition_tables_and_read_only_columns_render_and_validate) {
    using read_only_entity = devices_read_only_entity;
    pg_schema schema;
    schema.create_table<read_only_entity>();
    schema.create_trigger({
        .name_ = "devices_live_update",
        .table_ = "devices",
        .function_ = "publish_query_change",
        .timing_ = pg_trigger_timing::after,
        .events_ = {pg_trigger_event::update},
        .for_each_row_ = false,
        .old_table_ = "old_rows",
        .new_table_ = "new_rows",
        .arguments_ = {"device"},
    });
    const auto migrations = schema.compile("transition_trigger");
    EXPECT_EQ(migrations.size(), std::size_t{1});
    EXPECT_TRUE(migrations[0].sql().find("\"protocol_address\" TEXT NOT NULL") != std::string_view::npos);
    EXPECT_TRUE(migrations[0].sql().find("CREATE TRIGGER \"devices_live_update\" AFTER UPDATE ON \"devices\" "
                                         "REFERENCING OLD TABLE AS \"old_rows\" NEW TABLE AS \"new_rows\" "
                                         "FOR EACH STATEMENT EXECUTE FUNCTION \"publish_query_change\"(E'device')") != std::string_view::npos);

    EXPECT_TRUE(throws_on([&] {
        pg_schema invalid;
        invalid.create_trigger({
            .name_ = "bad_before",
            .table_ = "devices",
            .function_ = "fn",
            .timing_ = pg_trigger_timing::before,
            .events_ = {pg_trigger_event::insert},
            .for_each_row_ = false,
            .new_table_ = "new_rows",
        });
    }));
    EXPECT_TRUE(throws_on([&] {
        pg_schema invalid;
        invalid.create_trigger({
            .name_ = "bad_multi_event",
            .table_ = "devices",
            .function_ = "fn",
            .timing_ = pg_trigger_timing::after,
            .events_ = {pg_trigger_event::insert, pg_trigger_event::update},
            .for_each_row_ = false,
            .new_table_ = "new_rows",
        });
    }));
    EXPECT_TRUE(throws_on([&] {
        pg_schema invalid;
        invalid.create_trigger({
            .name_ = "bad_old_insert",
            .table_ = "devices",
            .function_ = "fn",
            .timing_ = pg_trigger_timing::after,
            .events_ = {pg_trigger_event::insert},
            .for_each_row_ = false,
            .old_table_ = "old_rows",
        });
    }));
    EXPECT_TRUE(throws_on([&] {
        pg_schema invalid;
        invalid.create_trigger({
            .name_ = "bad_same_name",
            .table_ = "devices",
            .function_ = "fn",
            .timing_ = pg_trigger_timing::after,
            .events_ = {pg_trigger_event::update},
            .for_each_row_ = false,
            .old_table_ = "rows",
            .new_table_ = "rows",
        });
    }));
}

// Enum values outside the declared enumerators (reachable only through a cast)
// are rejected instead of rendering a default clause.
TEST(Ruvia, db_schema_rejects_unknown_enum_values_instead_of_defaulting) {
    pg_schema pg;
    EXPECT_TRUE(throws_on([&] {
        pg.drop_table("cs_records", {.behavior_ = static_cast<pg_drop_behavior>(7)});
    }));
    EXPECT_TRUE(throws_on([&] {
        pg.add_constraint("cs_child", pg_schema_constraint{.name_ = "child_fk", .kind_ = ruvia::db_constraint_kind::foreign_key, .columns_ = {"parent_id"}, .referenced_table_ = "cs_parent", .referenced_columns_ = {"id"}, .on_delete_ = static_cast<ruvia::db_referential_action>(9)});
    }));
    EXPECT_TRUE(throws_on([&] {
        pg.create_trigger({.name_ = "cs_trigger", .table_ = "cs_records", .function_ = "fn", .timing_ = static_cast<pg_trigger_timing>(9), .events_ = {pg_trigger_event::insert}});
    }));
}

RUVIA_DB_ENTITY(versioned_articles_entity, "versioned_articles", ruvia::db_column<"id", std::int64_t, ruvia::db_column_options{.primary_key_ = true}>, ruvia::db_column<"revision", std::int64_t, ruvia::db_column_options{.version_ = true}>, ruvia::db_column<"created_at", std::string, ruvia::db_column_options{.data_type_ = db_data_type::timestamp_tz, .create_date_ = true}>, ruvia::db_column<"updated_at", std::string, ruvia::db_column_options{.data_type_ = db_data_type::timestamp_tz, .update_date_ = true}>, ruvia::db_column<"deleted_at", std::string, ruvia::db_column_options{.data_type_ = db_data_type::timestamp_tz, .delete_date_ = true}>);

TEST(Ruvia, db_schema_and_procedure_functions_loops_dynamic_sql_and_table_locks) {
    using versioned_entity = versioned_articles_entity;
    pg_schema schema;
    schema.create_table<versioned_entity>();
    schema.lock_table("versioned_articles", pg_table_lock_mode::access_exclusive, ruvia::pg_lock_wait::nowait);

    ruvia::db_query sql_fn_body;
    sql_fn_body.select(db_expr::value(true));
    schema.create_function(
        {
            .name_ = "is_article_ready",
            .parameters_ = {{.name_ = "article_id", .type_ = {.data_type_ = db_data_type::big_int}}},
            .return_type_ = {.data_type_ = db_data_type::boolean},
            .volatility_ = pg_function_volatility::stable,
            .strict_ = true,
            .replace_ = true,
        },
        sql_fn_body);

    ruvia::db_query loop_query;
    loop_query.select(db_expr::column("id")).from("versioned_articles");
    pg_procedure proc;
    proc.declare_record("rec");
    proc.declare_variable({.name_ = "op", .type_ = {.data_type_ = db_data_type::text}});
    proc.lock_table("versioned_articles", pg_table_lock_mode::share);
    ruvia::db_query invalid_query;
    invalid_query.select(db_expr::value("x").cast(ruvia::db_type_definition{.data_type_ = db_data_type::char_, .length_ = 10485761})).from("versioned_articles");
    const auto before_invalid_loop = proc.body();
    EXPECT_THROW(proc.begin_for_query("rec", invalid_query), std::invalid_argument);
    EXPECT_EQ(proc.body(), before_invalid_loop);
    proc.begin_for_query("rec", loop_query);
    proc.begin_foreach("op", pg_expr::array({db_expr::value("INSERT"), db_expr::value("UPDATE")}));
    proc.execute_dynamic(db_expr::call("format", {db_expr::value("SELECT %L, %L"), db_expr::table_column("rec", "id"), db_expr::column("op")}));
    proc.end_loop();
    proc.end_loop();
    schema.run(proc);
    const std::array<ruvia::db_type_definition, 1> drop_params{{{.data_type_ = db_data_type::big_int}}};
    schema.drop_function("is_article_ready", drop_params, {.if_exists_ = true, .behavior_ = pg_drop_behavior::cascade});

    const auto migrations = schema.compile("functions_and_loops");
    EXPECT_EQ(migrations.size(), std::size_t{1});
    const auto sql = migrations[0].sql();
    EXPECT_TRUE(sql.find("\"revision\" BIGINT NOT NULL DEFAULT 1") != std::string_view::npos);
    EXPECT_TRUE(sql.find("\"created_at\" TIMESTAMPTZ NOT NULL DEFAULT \"now\"()") != std::string_view::npos);
    EXPECT_TRUE(sql.find("\"deleted_at\" TIMESTAMPTZ") != std::string_view::npos);
    EXPECT_TRUE(sql.find("LOCK TABLE \"versioned_articles\" IN ACCESS EXCLUSIVE MODE NOWAIT") != std::string_view::npos);
    EXPECT_TRUE(sql.find("CREATE OR REPLACE FUNCTION \"is_article_ready\"(\"article_id\" BIGINT) RETURNS BOOLEAN LANGUAGE sql STABLE STRICT AS") != std::string_view::npos);
    EXPECT_TRUE(sql.find("FOR \"rec\" IN SELECT \"id\" FROM \"versioned_articles\" LOOP") != std::string_view::npos);
    EXPECT_TRUE(sql.find("FOREACH \"op\" IN ARRAY ARRAY[E'INSERT', E'UPDATE'] LOOP") != std::string_view::npos);
    EXPECT_TRUE(sql.find("EXECUTE \"format\"(E'SELECT %L, %L', \"rec\".\"id\", \"op\");") != std::string_view::npos);
    EXPECT_TRUE(sql.find("DROP FUNCTION IF EXISTS \"is_article_ready\"(BIGINT) CASCADE") != std::string_view::npos);
}

TEST(Ruvia, db_schema_function_body_overrides_preserve_the_definition) {
    pg_function_definition definition{
        .name_ = "function_body_override",
        .parameters_ = {{.name_ = "input", .type_ = {.data_type_ = db_data_type::text}, .default_value_ = db_expr::call("lower", {db_expr::value("DEFAULT")})}},
        .return_type_ = {.data_type_ = db_data_type::text},
        .language_ = pg_function_language::sql,
        .volatility_ = pg_function_volatility::stable,
        .body_ = "SELECT 'original body'",
    };
    pg_procedure procedure;
    procedure.return_value(db_expr::column("input"));
    ruvia::db_query query;
    query.select(db_expr::value("replacement body"));
    pg_schema procedural;
    procedural.create_function(definition, procedure);
    pg_schema sql_body;
    sql_body.create_function(definition, query);
    pg_schema original;
    original.create_function(definition);

    const auto procedural_migrations = procedural.compile("procedural");
    const auto sql_migrations = sql_body.compile("sql");
    const auto original_migrations = original.compile("original");
    const std::string prefix = "CREATE FUNCTION \"function_body_override\"(\"input\" TEXT DEFAULT \"lower\"(E'DEFAULT')) RETURNS TEXT LANGUAGE ";
    EXPECT_EQ(procedural_migrations[0].sql(), prefix + "plpgsql STABLE AS $ruvia$BEGIN\nRETURN \"input\";\nEND$ruvia$");
    EXPECT_EQ(sql_migrations[0].sql(), prefix + "sql STABLE AS $ruvia$SELECT E'replacement body'$ruvia$");
    EXPECT_EQ(original_migrations[0].sql(), prefix + "sql STABLE AS $ruvia$SELECT 'original body'$ruvia$");
    EXPECT_EQ(definition.language_, pg_function_language::sql);
    EXPECT_EQ(definition.body_.view(), "SELECT 'original body'");
}
