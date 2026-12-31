#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include <gtest/gtest.h>

#include "db_test_harness.h"
#include "ruvia/db_client.h"
#ifdef RUVIA_ENABLE_POSTGRESQL
#include "ruvia/db_pg_query.h"
#include "ruvia/db_pg_schema.h"
#endif
#include "ruvia/db_query.h"
#include "ruvia/db_repository.h"
#include "ruvia/db_schema.h"
#include "ruvia/model_containers.h"
#include "ruvia/utf8.h"
#include "worker_task_fixture.h"

namespace {
using namespace ruvia;

[[nodiscard]] std::string compile_sql(const auto& s, std::string_view name) {
    const auto compiled = s.compile(name);
    return compiled.empty() ? std::string{} : std::string(compiled[0].sql());
}

#ifdef RUVIA_ENABLE_POSTGRESQL
namespace split_checks {
template <typename s>
concept has_pg_ddl =
    requires(s& x, std::span<const std::string_view> v, const db_type_definition& t, const db_query& q, const db_expr& e, const pg_procedure& p, const pg_trigger_definition& tr, const pg_function_definition& fn, std::span<const pg_table_option> o) {
        x.create_enum("st", v);
        x.add_enum_value("st", "x");
        x.drop_enum("st");
        x.create_extension("hstore");
        x.alter_column_type("t", "c", t);
        x.set_column_nullable("t", "c", pg_column_nullability::nullable);
        x.validate_constraint("t", "fk");
        x.drop_index("idx");
        x.create_materialized_view("mv", q);
        x.perform(e);
        x.run(p);
        x.create_trigger(tr);
        x.create_function(fn);
        x.lock_table("t");
        x.set_table_options("t", o);
        x.set_database_option("d", {"x", "y"});
        x.timescale();
    };
template <typename s>
concept has_any_pg_only =
    requires(s& x, std::span<const std::string_view> v) { x.create_enum("st", v); } ||
    requires(s& x) { x.create_extension("hstore"); } ||
    requires(s& x) { x.drop_index("idx"); } ||
    requires(s& x) { x.timescale(); } ||
    requires(s& x) { x.lock_table("t"); };
template <typename s>
concept has_two_arg_drop_index = requires(s& x) { x.drop_index("users", "idx"); };
template <typename t>
concept has_unlogged = requires(const t& x) { x.unlogged_; };
template <typename c>
concept has_pg_constraint_flags = requires(const c& x) { x.deferrable_; x.not_valid_; };
template <typename i>
concept has_pg_index_fields = requires(const i& x) { x.concurrently_; x.method_; };
template <typename k>
concept has_index_expr = requires(const k& x) { x.expression_; };
template <typename s>
concept proc_accepts = requires(pg_procedure& p, const s& x) { p.apply(x); };

static_assert(has_pg_ddl<pg_schema> && !has_any_pg_only<db_schema>);
static_assert(!has_two_arg_drop_index<pg_schema> && has_two_arg_drop_index<db_schema>);
static_assert(!has_unlogged<db_table_definition> && has_unlogged<pg_table_definition>);
static_assert(!has_pg_constraint_flags<db_schema_constraint> && has_pg_constraint_flags<pg_schema_constraint>);
static_assert(!has_pg_index_fields<db_index_definition> && has_pg_index_fields<pg_index_definition>);
static_assert(!has_index_expr<db_index_key> && has_index_expr<pg_index_key>);
static_assert(!proc_accepts<db_schema> && proc_accepts<pg_schema>);
static_assert(!std::is_constructible_v<pg_timescale, db_schema&> && !std::is_constructible_v<pg_timescale, pg_schema&&> && std::is_constructible_v<pg_timescale, pg_schema&>);
}  // namespace split_checks
#endif

namespace entity_option_checks {
RUVIA_MODEL(valid_id_ent, RUVIA_DB_TABLE("t"), RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_PK, RUVIA_DB_IDENTITY), RUVIA_REQUIRED_FIELD(created_at, std::string, RUVIA_READ_ONLY, RUVIA_DB_CREATED_AT), RUVIA_REQUIRED_FIELD(rev, std::int32_t, RUVIA_DB_VERSION), RUVIA_REQUIRED_FIELD(deleted_at, std::string, RUVIA_NULLABLE, RUVIA_DB_DELETED_AT));
RUVIA_MODEL(bad_del_nonnull, RUVIA_DB_TABLE("t"), RUVIA_REQUIRED_FIELD(deleted_at, std::string, RUVIA_DB_DELETED_AT));
RUVIA_MODEL(bad_id_gen, RUVIA_DB_TABLE("t"), RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_DB_IDENTITY, RUVIA_DB_GENERATED(db_generated_type::stored)));
RUVIA_MODEL(bad_id_ro, RUVIA_DB_TABLE("t"), RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_DB_IDENTITY, RUVIA_READ_ONLY));
RUVIA_MODEL(bad_gen_ro, RUVIA_DB_TABLE("t"), RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_DB_GENERATED(db_generated_type::stored), RUVIA_READ_ONLY));
RUVIA_MODEL(bad_id_str, RUVIA_DB_TABLE("t"), RUVIA_REQUIRED_FIELD(id, std::string, RUVIA_DB_IDENTITY));
RUVIA_MODEL(bad_id_null, RUVIA_DB_TABLE("t"), RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_DB_IDENTITY, RUVIA_NULLABLE));
RUVIA_MODEL(bad_enum_type, RUVIA_DB_TABLE("t"), RUVIA_REQUIRED_FIELD(st, std::string, RUVIA_DB_TYPE(db_data_type::text), RUVIA_DB_ENUM("app.state")));
RUVIA_MODEL(bad_ver_str, RUVIA_DB_TABLE("t"), RUVIA_REQUIRED_FIELD(v, std::string, RUVIA_DB_VERSION));
RUVIA_MODEL(bad_ver_null, RUVIA_DB_TABLE("t"), RUVIA_REQUIRED_FIELD(v, std::int64_t, RUVIA_NULLABLE, RUVIA_DB_VERSION));
RUVIA_MODEL(bad_pk_null, RUVIA_DB_TABLE("t"), RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_PK, RUVIA_NULLABLE));
RUVIA_MODEL(bad_multi_life, RUVIA_DB_TABLE("t"), RUVIA_REQUIRED_FIELD(v, std::int64_t, RUVIA_DB_UPDATED_AT, RUVIA_DB_VERSION));
RUVIA_MODEL(bad_del_ro, RUVIA_DB_TABLE("t"), RUVIA_REQUIRED_FIELD(d, std::string, RUVIA_NULLABLE, RUVIA_READ_ONLY, RUVIA_DB_DELETED_AT));
RUVIA_MODEL(bad_gen_upd, RUVIA_DB_TABLE("t"), RUVIA_REQUIRED_FIELD(d, std::string, RUVIA_DB_GENERATED(db_generated_type::stored), RUVIA_DB_UPDATED_AT));

RUVIA_MODEL(rel_parent, RUVIA_DB_TABLE("p"), RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_PK));
RUVIA_MODEL(bad_rel_missing_col, RUVIA_DB_TABLE("c"), RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_PK), RUVIA_DB_MANY_TO_ONE(parent, rel_parent, RUVIA_DB_JOIN_COLUMN(parent_id, id)));
RUVIA_MODEL(bad_rel_type_mismatch, RUVIA_DB_TABLE("c"), RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_PK), RUVIA_REQUIRED_FIELD(parent_id, std::string), RUVIA_DB_MANY_TO_ONE(parent, rel_parent, RUVIA_DB_JOIN_COLUMN(parent_id, id)));
RUVIA_MODEL(bad_rel_missing_inv, RUVIA_DB_TABLE("c"), RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_PK), RUVIA_DB_ONE_TO_MANY(items, rel_parent, nonexistent));

static_assert(db_entity<valid_id_ent>);
static_assert(!db_entity<bad_del_nonnull> && !db_entity<bad_id_gen> && !db_entity<bad_id_ro> && !db_entity<bad_gen_ro>);
static_assert(!db_entity<bad_id_str> && !db_entity<bad_id_null> && !db_entity<bad_enum_type>);
static_assert(!db_entity<bad_ver_str> && !db_entity<bad_ver_null> && !db_entity<bad_pk_null>);
static_assert(!db_entity<bad_multi_life> && !db_entity<bad_del_ro> && !db_entity<bad_gen_upd>);
static_assert(!db_entity<bad_rel_missing_col> && !db_entity<bad_rel_type_mismatch> && !db_entity<bad_rel_missing_inv>);
}  // namespace entity_option_checks

RUVIA_MODEL(
    sc_target,
    RUVIA_DB_TABLE("schema_targets"),
    RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_PK),
    RUVIA_REQUIRED_FIELD(tenant_id, std::int64_t, RUVIA_PK));
RUVIA_MODEL(
    sc_owner,
    RUVIA_DB_TABLE("schema_owners"),
    RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_PK),
    RUVIA_REQUIRED_FIELD(parent_id, std::int64_t),
    RUVIA_REQUIRED_FIELD(parent_tenant_id, std::int64_t),
    RUVIA_REQUIRED_FIELD(peer_id, std::int64_t),
    RUVIA_DB_MANY_TO_ONE(parent, sc_target, RUVIA_DB_JOIN_COLUMN(parent_id, id), RUVIA_DB_JOIN_COLUMN(parent_tenant_id, tenant_id)),
    RUVIA_DB_ONE_TO_ONE(peer, sc_target, RUVIA_DB_JOIN_COLUMN(peer_id, id)),
    RUVIA_DB_MANY_TO_MANY(labels, sc_target, RUVIA_DB_JOIN_TABLE("owner_labels", RUVIA_DB_JOIN_COLUMNS(RUVIA_DB_JOIN_COLUMN(owner_id, id)), RUVIA_DB_JOIN_COLUMNS(RUVIA_DB_JOIN_COLUMN(label_id, id), RUVIA_DB_JOIN_COLUMN(label_tenant_id, tenant_id)))));
RUVIA_MODEL(
    sc_inline_generated,
    RUVIA_DB_TABLE("inline_generated_events"),
    RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_PK),
    RUVIA_REQUIRED_FIELD(type_, std::string, RUVIA_DB_COLUMN("type")),
    RUVIA_REQUIRED_FIELD(a, std::int64_t),
    RUVIA_REQUIRED_FIELD(b, std::int64_t),
    RUVIA_REQUIRED_FIELD(total, std::int64_t, RUVIA_DB_GENERATED(db_generated_type::stored, "a + b")));
RUVIA_MODEL(
    sc_computed,
    RUVIA_DB_TABLE("computed_events"),
    RUVIA_REQUIRED_FIELD(first_name, std::string),
    RUVIA_REQUIRED_FIELD(last_name, std::string),
    RUVIA_REQUIRED_FIELD(display_name, std::string, RUVIA_DB_GENERATED(db_generated_type::stored)));
RUVIA_MODEL(
    sc_maria_computed,
    RUVIA_DB_TABLE("maria_computed"),
    RUVIA_REQUIRED_FIELD(value, std::int64_t),
    RUVIA_OPTIONAL_FIELD(double_value, std::int64_t, RUVIA_DB_GENERATED(db_generated_type::virtual_), RUVIA_NULLABLE));
RUVIA_MODEL(
    sc_computed_pk,
    RUVIA_DB_TABLE("computed_keys"),
    RUVIA_REQUIRED_FIELD(source, std::int64_t),
    RUVIA_REQUIRED_FIELD(computed, std::int64_t, RUVIA_PK, RUVIA_DB_GENERATED(db_generated_type::stored)));
RUVIA_MODEL(
    sc_long_parent,
    RUVIA_DB_TABLE("long_name_parents"),
    RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_PK));
RUVIA_MODEL(
    sc_long_child,
    RUVIA_DB_TABLE("abcdefghijklmnééééééééééééééééééééééééa"),
    RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_PK),
    RUVIA_REQUIRED_FIELD(first_parent, std::int64_t),
    RUVIA_REQUIRED_FIELD(other_parent, std::int64_t),
    RUVIA_DB_MANY_TO_ONE(a_shared_long_constraint_relation_to_parent_one, sc_long_parent, RUVIA_DB_JOIN_COLUMN(first_parent, id)),
    RUVIA_DB_MANY_TO_ONE(a_shared_long_constraint_relation_to_parent_two, sc_long_parent, RUVIA_DB_JOIN_COLUMN(other_parent, id)));
#ifdef RUVIA_ENABLE_POSTGRESQL
RUVIA_MODEL(
    sc_enum_entity,
    RUVIA_DB_TABLE("enum_events"),
    RUVIA_REQUIRED_FIELD(state, std::string, RUVIA_DB_ENUM("app.event_state"), RUVIA_DB_DEFAULT("'pending'::app.event_state")),
    RUVIA_REQUIRED_FIELD(created_at, std::string, RUVIA_DB_TYPE(db_data_type::timestamp_tz), RUVIA_DB_DEFAULT("now()")));
RUVIA_MODEL(
    sc_app_events,
    RUVIA_DB_TABLE("app.events"),
    RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_PK, RUVIA_DB_IDENTITY),
    RUVIA_REQUIRED_FIELD(payloads, model_array<std::string>, RUVIA_DB_TYPE(db_data_type::jsonb)));
RUVIA_MODEL(
    sc_char_records,
    RUVIA_DB_TABLE("char_records"),
    RUVIA_REQUIRED_FIELD(code, std::string, RUVIA_DB_TYPE(db_data_type::char_), RUVIA_DB_LENGTH(64)),
    RUVIA_REQUIRED_FIELD(codes, model_array<std::string>, RUVIA_DB_TYPE(db_data_type::char_), RUVIA_DB_LENGTH(8)));
RUVIA_MODEL(
    sc_readonly_dev,
    RUVIA_DB_TABLE("devices"),
    RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_PK),
    RUVIA_REQUIRED_FIELD(protocol_address, std::string, RUVIA_READ_ONLY));
RUVIA_MODEL(
    sc_versioned,
    RUVIA_DB_TABLE("versioned_articles"),
    RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_PK),
    RUVIA_REQUIRED_FIELD(revision, std::int64_t, RUVIA_DB_VERSION),
    RUVIA_REQUIRED_FIELD(created_at, std::string, RUVIA_DB_TYPE(db_data_type::timestamp_tz), RUVIA_DB_CREATED_AT),
    RUVIA_REQUIRED_FIELD(updated_at, std::string, RUVIA_DB_TYPE(db_data_type::timestamp_tz), RUVIA_DB_UPDATED_AT),
    RUVIA_OPTIONAL_FIELD(deleted_at, std::string, RUVIA_DB_TYPE(db_data_type::timestamp_tz), RUVIA_NULLABLE, RUVIA_DB_DELETED_AT));
#endif

TEST(Ruvia, db_schema_tables_computed_relations_long_keys_and_mariadb_fk_guards) {
    // 1. Composite PK/FK across both dialects.
    for (const auto driver : {db_driver::postgresql, db_driver::mariadb}) {
        db_schema s({.driver_ = driver});
        s.create_table({.name_ = "tenant_users", .columns_ = {{.name_ = "tenant_id", .type_ = {.data_type_ = db_data_type::big_int}}, {.name_ = "user_id", .type_ = {.data_type_ = db_data_type::big_int}, .nullable_ = true}}, .constraints_ = {{.name_ = "pk", .kind_ = db_constraint_kind::primary_key, .columns_ = {"tenant_id", "user_id"}}, {.name_ = "fk", .kind_ = db_constraint_kind::foreign_key, .columns_ = {"tenant_id", "user_id"}, .referenced_table_ = "tenants", .referenced_columns_ = {"id", "id"}, .on_delete_ = db_referential_action::cascade}}});
        const auto m = s.compile("001");
        ASSERT_EQ(m.size(), 1U);
        EXPECT_NE(m[0].sql().find("PRIMARY KEY"), std::string_view::npos);
        EXPECT_NE(m[0].sql().find("ON DELETE CASCADE"), std::string_view::npos);
    }

    // 2. Computed STORED/VIRTUAL columns, invalid metadata, and MariaDB generated-PK rejection.
    const auto concat_e = db_expr::binary(db_expr::column("first_name"), db_binary_operator::concat, db_expr::column("last_name"));
    const auto dbl_e = db_expr::binary(db_expr::column("value"), db_binary_operator::multiply, db_expr::value(2));
    {
        db_schema pg({.driver_ = db_driver::postgresql}), maria({.driver_ = db_driver::mariadb});
        pg.create_table<sc_computed>({.generated_columns_ = {{.column_ = "display_name", .expression_ = concat_e}}});
        EXPECT_NE(pg.compile("c")[0].sql().find(" STORED"), std::string_view::npos);
        EXPECT_THROW(pg.create_table<sc_computed>(), std::exception);
        EXPECT_THROW(pg.create_table<sc_computed>({.generated_columns_ = {{.column_ = "missing", .expression_ = concat_e}}}), std::exception);
        EXPECT_THROW(pg.create_table<sc_computed>({.generated_columns_ = {{"display_name", concat_e}, {"display_name", concat_e}}}), std::exception);
        EXPECT_THROW(pg.create_table<sc_computed>({.defaults_ = {{"display_name", concat_e}}, .generated_columns_ = {{"display_name", concat_e}}}), std::exception);
        EXPECT_THROW(pg.create_table<sc_maria_computed>({.generated_columns_ = {{.column_ = "double_value", .expression_ = dbl_e}}}), std::exception);

        maria.create_table<sc_maria_computed>({.generated_columns_ = {{.column_ = "double_value", .expression_ = dbl_e}}});
        EXPECT_NE(maria.compile("mc")[0].sql().find(" VIRTUAL"), std::string_view::npos);
        EXPECT_THROW(maria.add_column("maria_computed", {.name_ = "inv", .type_ = {.data_type_ = db_data_type::big_int}, .generated_type_ = db_generated_type::stored, .as_expression_ = dbl_e}), std::exception);
        EXPECT_THROW(maria.create_table<sc_computed_pk>({.generated_columns_ = {{"computed", db_expr::column("source")}}}), std::exception);

        // Inline RUVIA_DB_GENERATED(kind, "expr") and RUVIA_DB_COLUMN("type") work directly without extra options.
        db_schema inline_gen({.driver_ = db_driver::postgresql});
        inline_gen.create_table<sc_inline_generated>();
        const auto ig_sql = compile_sql(inline_gen, "ig");
        EXPECT_NE(ig_sql.find(R"("type" TEXT NOT NULL)"), std::string_view::npos);
        EXPECT_NE(ig_sql.find(R"("total" BIGINT GENERATED ALWAYS AS ((a + b)) STORED NOT NULL)"), std::string_view::npos);
    }

    // 3. Entity relations, M:N join table, and long UTF-8 table generated constraint key truncation.
    {
        db_schema rel({.driver_ = db_driver::postgresql});
        rel.create_table<sc_owner>();
        const auto rsql = compile_sql(rel, "rel");
        EXPECT_NE(rsql.find(R"(FOREIGN KEY ("parent_id","parent_tenant_id") REFERENCES "schema_targets" ("id","tenant_id"))"), std::string_view::npos);
        EXPECT_NE(rsql.find(R"(CONSTRAINT "schema_owners_peer_key" UNIQUE ("peer_id"))"), std::string_view::npos);
        EXPECT_EQ(rsql.find("children"), std::string_view::npos);
        db_schema m2m({.driver_ = db_driver::postgresql});
        m2m.create_relation_tables<sc_owner>();
        EXPECT_NE(m2m.compile("m2m")[0].sql().find(R"(PRIMARY KEY ("owner_id","label_id","label_tenant_id"))"), std::string_view::npos);

        for (const auto driver : {db_driver::postgresql, db_driver::mariadb}) {
            db_schema ls({.driver_ = driver});
            ls.create_table<sc_long_child>();
            const auto sql = compile_sql(ls, "long");
            const char q = driver == db_driver::postgresql ? '"' : '`';
            std::array<std::string_view, 3> names;
            std::size_t pos = 0;
            for (auto& name : names) {
                const auto c = sql.find("CONSTRAINT ", pos);
                ASSERT_NE(c, std::string_view::npos);
                const auto qs = c + 11;
                pos = sql.find(q, qs + 1);
                ASSERT_NE(pos, std::string_view::npos);
                name = std::string_view(sql).substr(qs + 1, pos - qs - 1);
                EXPECT_TRUE(is_valid_utf8(name));
                if (driver == db_driver::postgresql) {
                    EXPECT_LE(name.size(), 63U);
                } else {
                    EXPECT_LE(utf8_codepoint_count(name), 64U);
                }
            }
            EXPECT_NE(names[1], names[2]);
        }
    }

    // 4. MariaDB rejects FK SET DEFAULT, accepts RESTRICT/CASCADE.
    {
        const db_schema_column col{.name_ = "parent_id", .type_ = {.data_type_ = db_data_type::big_int}, .default_value_ = db_expr::value(42)};
        db_schema_constraint fk{.name_ = "fk", .kind_ = db_constraint_kind::foreign_key, .columns_ = {"parent_id"}, .referenced_table_ = "parents", .referenced_columns_ = {"id"}, .on_delete_ = db_referential_action::set_default};
        db_schema maria({.driver_ = db_driver::mariadb});
        EXPECT_THROW(maria.create_table({.name_ = "children", .columns_ = {col}, .constraints_ = {fk}}), std::invalid_argument);
        fk.on_delete_ = db_referential_action::restrict;
        fk.on_update_ = db_referential_action::set_default;
        EXPECT_THROW(maria.add_constraint("children", fk), std::invalid_argument);
        fk.on_update_ = db_referential_action::cascade;
        maria.create_table({.name_ = "children", .columns_ = {col}, .constraints_ = {fk}});
        EXPECT_NE(maria.compile("fk")[0].sql().find("ON DELETE RESTRICT ON UPDATE CASCADE"), std::string_view::npos);
    }
}

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_schema_pg_types_ddl_ops_constraints_and_indexes) {
    // 1. Named enums, array element types, CHAR/DECIMAL dialect limits, constructor/flag boundaries.
    pg_schema ent_s;
    ent_s.create_table<sc_enum_entity>();
    ent_s.create_table<sc_app_events>();
    ent_s.create_table<sc_char_records>();
    ent_s.alter_column_type("char_records", "code", {.data_type_ = db_data_type::char_, .length_ = 32});
    const auto esql = compile_sql(ent_s, "ent");
    EXPECT_NE(esql.find(R"("state" "app"."event_state" NOT NULL DEFAULT ('pending'::app.event_state))"), std::string_view::npos);
    EXPECT_NE(esql.find(R"("payloads" JSONB[] NOT NULL)"), std::string_view::npos);
    EXPECT_NE(esql.find(R"("codes" CHAR(8)[] NOT NULL)"), std::string_view::npos);
    EXPECT_NE(esql.find(R"(ALTER COLUMN "code" TYPE CHAR(32))"), std::string_view::npos);
    EXPECT_THROW(db_schema({.driver_ = db_driver::mariadb}).create_table<sc_enum_entity>(), std::exception);
    EXPECT_THROW(ent_s.create_table<sc_enum_entity>({.defaults_ = {{"state", db_expr::value("ready")}}}), std::exception);

    EXPECT_THROW((void)(db_schema({})), std::exception);
    EXPECT_THROW((void)db_schema({.driver_ = db_driver::postgresql}).compile(""), std::exception);
    EXPECT_THROW(pg_schema().create_table(pg_table_definition{.name_ = "bad", .columns_ = {{.name_ = "id", .type_ = {.data_type_ = db_data_type::integer}}}, .temporary_ = true, .unlogged_ = true}), std::exception);
    EXPECT_THROW(db_schema({.driver_ = db_driver::postgresql}).create_table({.name_ = "dup", .columns_ = {{.name_ = "id", .type_ = {.data_type_ = db_data_type::integer}}, {.name_ = "id", .type_ = {.data_type_ = db_data_type::integer}}}}), std::exception);
    EXPECT_THROW(db_schema({.driver_ = db_driver::postgresql}).create_table({.name_ = "bad_c", .columns_ = {{.name_ = "c", .type_ = {.data_type_ = db_data_type::char_, .length_ = 10485761}}}}), std::exception);
    EXPECT_THROW(db_schema({.driver_ = db_driver::mariadb}).create_table({.name_ = "bad_c", .columns_ = {{.name_ = "c", .type_ = {.data_type_ = db_data_type::char_, .length_ = 256}}}}), std::exception);
    EXPECT_THROW(db_schema({.driver_ = db_driver::mariadb}).create_table({.name_ = "bad_d", .columns_ = {{.name_ = "a", .type_ = {.data_type_ = db_data_type::numeric}}}}), std::exception);

    db_schema m_types({.driver_ = db_driver::mariadb});
    m_types.create_table({.name_ = "m", .columns_ = {{.name_ = "s", .type_ = {.data_type_ = db_data_type::real}}, {.name_ = "d", .type_ = {.data_type_ = db_data_type::double_}}, {.name_ = "e", .type_ = {.data_type_ = db_data_type::numeric, .precision_ = 65, .scale_ = 38}}, {.name_ = "at", .type_ = {.data_type_ = db_data_type::timestamp}}}});
    EXPECT_THROW(m_types.add_column("m", {.name_ = "bad", .type_ = {.data_type_ = db_data_type::numeric, .precision_ = 65, .scale_ = 39}}), std::invalid_argument);
    const auto msql = compile_sql(m_types, "mt");
    EXPECT_NE(msql.find("`e` DECIMAL(65,38) NOT NULL"), std::string_view::npos);
    EXPECT_NE(msql.find("`at` DATETIME(6)"), std::string_view::npos);

    // 2. Full DDL ops (PG atomic batch vs MariaDB per-statement migrations) + schema vs qualified table drop.
    pg_schema pg;
    pg.create_schema("cs_pg", {.if_not_exists_ = true});
    pg.create_table(pg_table_definition{.name_ = "cs_pg.records", .columns_ = {{.name_ = "id", .type_ = {.data_type_ = db_data_type::big_int}, .identity_ = pg_identity::always}, {.name_ = "state", .type_ = {.data_type_ = db_data_type::text}, .default_value_ = db_expr::value("pending")}}, .if_not_exists_ = true, .unlogged_ = true});
    pg.rename_table("cs_pg.records", "records_renamed");
    pg.add_column("cs_pg.records_renamed", pg_schema_column{.name_ = "created_at", .type_ = {.data_type_ = db_data_type::timestamp_tz}, .nullable_ = true}, {.if_not_exists_ = true});
    pg.rename_column("cs_pg.records_renamed", {.from_ = "created_at", .to_ = "created_on"});
    pg.alter_column_type("cs_pg.records_renamed", "state", {.data_type_ = db_data_type::varchar, .length_ = 64}, db_expr::column("state"));
    pg.set_column_nullable("cs_pg.records_renamed", "state", pg_column_nullability::nullable);
    pg.set_column_default("cs_pg.records_renamed", "state", db_expr::value("ready"));
    pg.drop_column_default("cs_pg.records_renamed", "state");
    pg.drop_column("cs_pg.records_renamed", "created_on", {.if_exists_ = true, .behavior_ = pg_drop_behavior::cascade});
    pg.drop_schema("archive.events", {.if_exists_ = true, .behavior_ = pg_drop_behavior::cascade});
    pg.drop_table("archive.events", {.if_exists_ = true, .behavior_ = pg_drop_behavior::restrict});
    const auto pg_ops = pg.compile("pg_ops");
    ASSERT_EQ(pg_ops.size(), 1U);
    EXPECT_EQ(pg_ops[0].sql().find("DO $ruvia$ BEGIN"), 0U);
    EXPECT_NE(pg_ops[0].sql().find(R"(DROP SCHEMA IF EXISTS "archive.events" CASCADE)"), std::string_view::npos);
    EXPECT_NE(pg_ops[0].sql().find(R"(DROP TABLE IF EXISTS "archive"."events")"), std::string_view::npos);

    db_schema m_ops({.driver_ = db_driver::mariadb});
    m_ops.create_schema("cs_m", {.if_not_exists_ = true});
    m_ops.create_table({.name_ = "cs_m.r", .columns_ = {{.name_ = "id", .type_ = {.data_type_ = db_data_type::big_int}, .identity_ = true}}, .if_not_exists_ = true});
    m_ops.rename_table("cs_m.r", "r2");
    m_ops.drop_table("cs_m.r2", {.if_exists_ = true});
    const auto mm = m_ops.compile("m_ops");
    ASSERT_EQ(mm.size(), 1U);
    EXPECT_EQ(mm[0].id(), "m_ops");
    ASSERT_EQ(mm[0].statements().size(), 4U);
    EXPECT_NE(mm[0].statements()[1].find("AUTO_INCREMENT"), std::string_view::npos);
    EXPECT_EQ(mm[0].statements()[3].find("CASCADE"), std::string_view::npos);

    // 3. Constraints (DEFERRABLE, NOT VALID, VALIDATE, rejections) and Indexes (GIN, btree INCLUDE/WHERE, CONCURRENTLY unwrapped).
    pg_schema cs;
    cs.add_constraint("child", pg_schema_constraint{.name_ = "fk", .kind_ = db_constraint_kind::foreign_key, .columns_ = {"p"}, .referenced_table_ = "parent", .referenced_columns_ = {"id"}, .on_delete_ = db_referential_action::set_null, .on_update_ = db_referential_action::set_default, .deferrable_ = true, .initially_deferred_ = true, .not_valid_ = true});
    cs.add_constraint("child", pg_schema_constraint{.name_ = "chk", .kind_ = db_constraint_kind::check, .not_valid_ = true, .check_ = db_expr::column("amount") >= 0});
    cs.validate_constraint("child", "fk");
    cs.create_index(pg_index_definition{.name_ = "gin_idx", .table_ = "events", .keys_ = {{.column_ = "payload"}}, .method_ = pg_index_method::gin, .where_ = db_expr::column("state") == "x' OR 1=1"});
    cs.create_index(pg_index_definition{.name_ = "bt_idx", .table_ = "events", .keys_ = {{.column_ = "name", .order_ = order_direction::desc, .nulls_ = db_nulls_order::last, .operator_class_ = "text_ops"}, {.expression_ = db_expr::column("lower_name")}}, .unique_ = true, .if_not_exists_ = true, .include_ = {"id"}});
    const auto csql = compile_sql(cs, "cs");
    EXPECT_NE(csql.find("ON DELETE SET NULL ON UPDATE SET DEFAULT DEFERRABLE INITIALLY DEFERRED NOT VALID"), std::string_view::npos);
    EXPECT_NE(csql.find(R"(VALIDATE CONSTRAINT "fk")"), std::string_view::npos);
    EXPECT_NE(csql.find("USING gin"), std::string_view::npos);
    EXPECT_NE(csql.find("x'' OR 1=1"), std::string_view::npos);
    EXPECT_NE(csql.find(R"(INCLUDE ("id"))"), std::string_view::npos);
    EXPECT_THROW(cs.add_constraint("child", pg_schema_constraint{.name_ = "b", .kind_ = db_constraint_kind::unique, .columns_ = {"id"}, .initially_deferred_ = true}), std::exception);
    EXPECT_THROW(cs.add_constraint("child", pg_schema_constraint{.name_ = "b", .kind_ = db_constraint_kind::check, .deferrable_ = true, .check_ = db_expr::value(true)}), std::exception);
    EXPECT_THROW(cs.create_index(pg_index_definition{.name_ = "b", .table_ = "t", .keys_ = {{.column_ = "id", .expression_ = db_expr::column("id")}}}), std::exception);

    pg_schema conc, bad_mix;
    conc.create_index(pg_index_definition{.name_ = "c", .table_ = "t", .keys_ = {{.column_ = "id"}}, .concurrently_ = true});
    EXPECT_EQ(conc.compile("c")[0].atomicity(), db_migration_atomicity::unwrapped);
    bad_mix.create_schema("one");
    bad_mix.create_index(pg_index_definition{.name_ = "c", .table_ = "t", .keys_ = {{.column_ = "id"}}, .concurrently_ = true});
    EXPECT_THROW((void)bad_mix.compile("bad_mix"), std::exception);
}

TEST(Ruvia, db_schema_pg_objects_triggers_timescale_procedures_and_functions) {
    // 1. Enums, extensions, views, materialized views, unwrapped ADD VALUE, unknown cast-enum rejection.
    db_query sel, upd, ret_del;
    sel.select(db_expr::column("id")).from("r");
    upd.update("r").set("s", db_expr::value("done"));
    ret_del.delete_from("r").returning({db_expr::column("id")});
    pg_schema obj;
    const std::array<std::string_view, 2> vals{"open", "closed"};
    obj.create_enum("app.status", vals);
    obj.create_extension("hstore", {.if_not_exists_ = true});
    obj.create_view("app.v", sel, {.replace_ = true});
    obj.create_materialized_view("mv", sel);
    obj.drop_materialized_view("mv", {.if_exists_ = true});
    obj.execute(upd);
    const auto osql = compile_sql(obj, "obj");
    EXPECT_NE(osql.find(R"(CREATE TYPE "app"."status" AS ENUM (E'open',E'closed'))"), std::string_view::npos);
    EXPECT_NE(osql.find(R"(CREATE EXTENSION IF NOT EXISTS "hstore")"), std::string_view::npos);
    EXPECT_NE(osql.find(R"(CREATE OR REPLACE VIEW "app"."v" AS SELECT)"), std::string_view::npos);
    EXPECT_THROW(obj.create_view("bad", upd), std::exception);
    EXPECT_THROW(obj.create_view("bad", ret_del), std::exception);
    EXPECT_THROW(obj.execute(ret_del), std::exception);
    EXPECT_THROW(obj.create_enum("empty", {}), std::exception);
    EXPECT_THROW(obj.drop_table("r", {.behavior_ = static_cast<pg_drop_behavior>(7)}), std::exception);

    pg_schema add_val;
    add_val.add_enum_value("status", "paused", {.if_not_exists_ = true});
    EXPECT_EQ(add_val.compile("av")[0].atomicity(), db_migration_atomicity::unwrapped);

    // 2. Triggers (events, UPDATE OF, WHEN, INSTEAD OF, transition tables, rejections) & TimescaleDB.
    pg_procedure trig_p;
    trig_p.return_value();
    pg_schema ts_trig;
    ts_trig.create_table<sc_readonly_dev>();
    ts_trig.create_trigger_function("fn", trig_p, {.replace_ = true});
    ts_trig.create_trigger({.name_ = "au", .table_ = "devices", .function_ = "fn", .timing_ = pg_trigger_timing::after, .events_ = {pg_trigger_event::update}, .update_columns_ = {"s"}, .when_ = db_expr::column("enabled") == true, .arguments_ = {"arg '1'"}});
    ts_trig.create_trigger({.name_ = "tr", .table_ = "devices", .function_ = "fn", .timing_ = pg_trigger_timing::after, .events_ = {pg_trigger_event::update}, .for_each_row_ = false, .old_table_ = "old_r", .new_table_ = "new_r"});
    ts_trig.create_trigger({.name_ = "io", .table_ = "v", .function_ = "fn", .timing_ = pg_trigger_timing::instead_of, .events_ = {pg_trigger_event::insert}});
    const std::array opts{pg_table_option{"fillfactor", std::int64_t{80}}, pg_table_option{"autovacuum_enabled", true}};
    ts_trig.set_table_options("devices", opts);
    ts_trig.set_database_option("db", {.name_ = "timescaledb.max_background_workers", .value_ = "8"});
    auto ts = ts_trig.timescale();
    const auto d7 = pg_expr::interval("7 days");
    ts.create_hypertable({.table_ = "telemetry.events", .time_column_ = "ts", .chunk_interval_ = d7, .if_not_exists_ = true});
    ts.set_compression("telemetry.events", {.segment_by_ = {"device_id"}, .order_by_ = {{"ts", order_direction::desc}}});
    ts.add_compression_policy("telemetry.events", d7, {.if_not_exists_ = true});
    ts.add_retention_policy("telemetry.events", pg_expr::interval("90 days"));
    ts.remove_retention_policy("telemetry.events", {.if_exists_ = true});
    const auto tsql = compile_sql(ts_trig, "ts_trig");
    EXPECT_NE(tsql.find(R"(REFERENCING OLD TABLE AS "old_r" NEW TABLE AS "new_r")"), std::string_view::npos);
    EXPECT_NE(tsql.find(R"("create_hypertable"(E'"telemetry"."events"')"), std::string_view::npos);
    EXPECT_NE(tsql.find(R"("timescaledb"."compress" = true)"), std::string_view::npos);
    EXPECT_THROW(ts_trig.create_trigger({.name_ = "b", .table_ = "t", .function_ = "f"}), std::exception);
    EXPECT_THROW(ts_trig.create_trigger({.name_ = "b", .table_ = "t", .function_ = "f", .timing_ = pg_trigger_timing::before, .events_ = {pg_trigger_event::insert}, .for_each_row_ = false, .new_table_ = "n"}), std::exception);
    EXPECT_THROW(ts.set_compression("e", {.enabled_ = false, .segment_by_ = {"id"}}), std::exception);

    // 3. PL/pgSQL procedures, dollar-quote escaping, loops, dynamic SQL, LOCK TABLE, and function body overrides.
    pg_procedure proc;
    proc.declare_variable({.name_ = "counter", .type_ = {.data_type_ = db_data_type::integer}, .default_value_ = db_expr::value(0)});
    proc.declare_row("ch", "link");
    proc.declare_record("rec");
    const std::array<std::string_view, 1> into_t{"ch"};
    proc.select_into(sel, into_t, pg_select_into_mode::strict);
    proc.execute(upd);
    proc.perform(db_expr::call("pg_notify", {db_expr::value("c"), db_expr::value("body $ruvia$")}));
    proc.begin_if(db_expr::column("enabled"));
    proc.else_if(db_expr::column("fallback"));
    proc.otherwise();
    proc.end_if();
    proc.begin_block();
    proc.catch_sql_state("23505");
    proc.raise_exception("mismatch $ruvia$ 'q'", "23514");
    proc.end_block();
    proc.lock_table("versioned_articles", pg_table_lock_mode::share);
    db_query bad_loop;
    bad_loop.select(db_expr::value("x").cast(db_type_definition{.data_type_ = db_data_type::char_, .length_ = 10485761}));
    const auto before_bad = proc.body();
    EXPECT_THROW(proc.begin_for_query("rec", bad_loop), std::invalid_argument);
    EXPECT_EQ(proc.body(), before_bad);
    proc.begin_for_query("rec", sel);
    proc.begin_foreach("op", pg_expr::array({db_expr::value("INSERT"), db_expr::value("UPDATE")}));
    proc.execute_dynamic(db_expr::call("format", {db_expr::value("SELECT %L"), db_expr::table_column("rec", "id")}));
    proc.end_loop();
    proc.end_loop();
    proc.return_value();
    EXPECT_THROW(proc.declare_record("counter"), std::exception);
    EXPECT_THROW(pg_procedure().end_if(), std::exception);
    EXPECT_THROW(pg_procedure().raise_exception("bad", "00000"), std::exception);

    pg_schema fn_s;
    fn_s.create_table<sc_versioned>();
    fn_s.lock_table("versioned_articles", pg_table_lock_mode::access_exclusive, pg_lock_wait::nowait);
    fn_s.run(proc);
    pg_function_definition fdef{.name_ = "f_over", .parameters_ = {{.name_ = "in", .type_ = {.data_type_ = db_data_type::text}, .default_value_ = db_expr::call("lower", {db_expr::value("DEFAULT")})}}, .return_type_ = {.data_type_ = db_data_type::text}, .language_ = pg_function_language::sql, .volatility_ = pg_function_volatility::stable, .body_ = "SELECT 'orig'"};
    pg_procedure ret_in;
    ret_in.return_value(db_expr::column("in"));
    fn_s.create_function(fdef, ret_in);
    const auto fsql = compile_sql(fn_s, "fn_s");
    EXPECT_NE(fsql.find("DO $ruvia1$"), std::string_view::npos);
    EXPECT_NE(fsql.find(R"("revision" BIGINT NOT NULL DEFAULT 1)"), std::string_view::npos);
    EXPECT_NE(fsql.find("LOCK TABLE \"versioned_articles\" IN ACCESS EXCLUSIVE MODE NOWAIT"), std::string_view::npos);
    EXPECT_NE(fsql.find("FOREACH \"op\" IN ARRAY ARRAY[E'INSERT', E'UPDATE'] LOOP"), std::string_view::npos);
    EXPECT_EQ(fdef.language_, pg_function_language::sql);
    EXPECT_EQ(fdef.body_.view(), "SELECT 'orig'");
}
#endif

#ifdef RUVIA_ENABLE_MARIADB
TEST(Ruvia, db_schema_mariadb_live_defaults_and_computed_columns_survive_alter) {
    auto config = test::live_db_config("MIGRATION_MARIA_PORT", db_driver::mariadb);
    if (!config) {
        GTEST_SKIP() << "Set MIGRATION_MARIA_PORT to the isolated MariaDB migration test database port";
    }
    config->connect_timeout_ = std::chrono::seconds(2);
    config->command_timeout_ = std::chrono::seconds(2);
    test::run_db_client(*config, {}, [](db_client& connected) -> task<void> {
        constexpr std::string_view table = "schema_live_defaults", init_lbl = "O'Brien\\pending", upd_lbl = "O'Brien\\ready";
        const auto src = db_expr::column("amount");
        const auto db = connected.executor();
        (void)co_await db.execute("SET SESSION sql_mode = 'STRICT_TRANS_TABLES,ANSI_QUOTES,NO_BACKSLASH_ESCAPES'");
        db_schema cr({.driver_ = db_driver::mariadb});
        cr.create_table({.name_ = table, .columns_ = {{.name_ = "id", .type_ = {.data_type_ = db_data_type::integer}, .primary_key_ = true}, {.name_ = "amount", .type_ = {.data_type_ = db_data_type::integer}, .nullable_ = true, .default_value_ = db_expr::value(-3)}, {.name_ = "label", .type_ = {.data_type_ = db_data_type::varchar, .length_ = 32}, .nullable_ = true, .default_value_ = db_expr::value(init_lbl)}, {.name_ = "note", .type_ = {.data_type_ = db_data_type::text}, .nullable_ = true, .default_value_ = db_expr::null()}, {.name_ = "enabled", .type_ = {.data_type_ = db_data_type::boolean}, .default_value_ = db_expr::value(true)}, {.name_ = "doubled", .type_ = {.data_type_ = db_data_type::integer}, .nullable_ = true, .generated_type_ = db_generated_type::virtual_, .as_expression_ = src * db_expr::value(2)}}, .temporary_ = true});
        (void)co_await db.execute(cr.compile("cr").front().sql());
        (void)co_await db.execute("ALTER TABLE schema_live_defaults ADD COLUMN flags BIT(5) NOT NULL DEFAULT 3");
        (void)co_await db.execute("INSERT INTO schema_live_defaults (id, amount) VALUES (1, DEFAULT), (2, NULL)");

        db_schema add({.driver_ = db_driver::mariadb});
        add.add_column(table, {.name_ = "tripled", .type_ = {.data_type_ = db_data_type::integer}, .nullable_ = true, .generated_type_ = db_generated_type::stored, .as_expression_ = src * db_expr::value(3)});
        (void)co_await db.execute(add.compile("add").front().sql());

        db_schema chg({.driver_ = db_driver::mariadb});
        chg.set_column_default(table, "amount", db_expr::value(5) + db_expr::value(2));
        chg.set_column_default(table, "flags", db_expr::value(21));
        chg.set_column_default(table, "label", db_expr::value(upd_lbl));
        const auto changes = chg.compile("chg");
        EXPECT_EQ(changes.size(), 1U);
        EXPECT_EQ(changes[0].statements().size(), 3U);
        co_await db.in_transaction([&](db_transaction& tx) -> task<void> {
            (void)co_await tx.execute("UPDATE schema_live_defaults SET label = 'explicit' WHERE id = 2");
            (void)co_await tx.execute(changes[0].statements()[0]);
            co_await tx.rollback();
        });
        (void)co_await db.execute(changes[0].statements()[1]);
        (void)co_await db.execute(changes[0].statements()[2]);
        (void)co_await db.execute("INSERT INTO schema_live_defaults (id) VALUES (3)");

        db_schema drp({.driver_ = db_driver::mariadb});
        drp.drop_column_default(table, "label");
        (void)co_await db.execute(drp.compile("drp").front().sql());
        (void)co_await db.execute("INSERT INTO schema_live_defaults (id) VALUES (4)");

        const auto rows = co_await db.query("SELECT amount, label, note, enabled, doubled, tripled, flags + 0 AS bits FROM schema_live_defaults ORDER BY id");
        EXPECT_EQ(rows.size(), 4U);
        if (rows.size() == 4U) {
            EXPECT_EQ(rows[0].at("amount").as<int>(), -3);
            EXPECT_EQ(rows[0].at("label").as<std::string_view>(), init_lbl);
            EXPECT_EQ(rows[0].at("tripled").as<int>(), -9);
            EXPECT_TRUE(rows[1].at("amount").is_null() && rows[1].at("label").as<std::string_view>() == "explicit");
            EXPECT_EQ(rows[2].at("label").as<std::string_view>(), upd_lbl);
            EXPECT_TRUE(rows[3].at("label").is_null());
            EXPECT_EQ(rows[3].at("tripled").as<int>(), 21);
            EXPECT_EQ(rows[3].at("bits").as<int>(), 21);
        }
    });
}
#endif

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_schema_postgresql_live_generated_identity_and_default_transitions) {
    auto config = test::live_db_config("MIGRATION_PG_PORT", db_driver::postgresql);
    if (!config) {
        GTEST_SKIP() << "Set MIGRATION_PG_PORT to the isolated PostgreSQL migration test database port";
    }
    config->connect_timeout_ = std::chrono::seconds(2);
    config->command_timeout_ = std::chrono::seconds(2);
    test::run_db_client(*config, {}, [](db_client& connected) -> task<void> {
        constexpr std::string_view table = "schema_live_pg_transitions";
        constexpr std::string_view meta_q = "SELECT column_name, is_generated, is_identity, identity_generation, column_default FROM information_schema.columns WHERE table_schema = (SELECT nspname FROM pg_namespace WHERE oid = pg_my_temp_schema()) AND table_name = 'schema_live_pg_transitions' ORDER BY column_name";
        constexpr db_type_definition integer{.data_type_ = db_data_type::integer};
        const auto db = connected.executor();
        pg_schema cr, add, rem;
        cr.create_table(pg_table_definition{.name_ = table, .columns_ = {{.name_ = "id", .type_ = integer, .primary_key_ = true}, {.name_ = "amount", .type_ = integer, .nullable_ = true}}, .temporary_ = true});
        (void)co_await db.execute(cr.compile("cr").front().sql());
        (void)co_await db.execute("INSERT INTO schema_live_pg_transitions (id, amount) VALUES (1, 4), (2, NULL)");
        add.add_column(table, pg_schema_column{.name_ = "doubled", .type_ = integer, .nullable_ = true, .generated_type_ = db_generated_type::stored, .as_expression_ = db_expr::column("amount") * db_expr::value(2)});
        add.add_column(table, pg_schema_column{.name_ = "serial", .type_ = integer, .unique_ = true, .identity_ = pg_identity::always});
        add.set_column_default(table, "amount", db_expr::value(8) - db_expr::value(1));
        (void)co_await db.execute(add.compile("add").front().sql());
        (void)co_await db.execute("INSERT INTO schema_live_pg_transitions (id) VALUES (3)");
        rem.drop_column(table, "doubled");
        rem.drop_column(table, "serial");
        rem.drop_column_default(table, "amount");
        const auto drop = rem.compile("rem");
        co_await db.in_transaction([&](db_transaction& tx) -> task<void> {
            (void)co_await tx.execute(drop.front().sql());
            (void)co_await tx.execute("UPDATE schema_live_pg_transitions SET amount = 100 WHERE id = 1");
            co_await tx.rollback();
        });
        const auto meta = co_await db.query(meta_q);
        EXPECT_EQ(meta.size(), 4U);
        const auto gen = co_await db.query("SELECT amount, doubled, serial FROM schema_live_pg_transitions ORDER BY id");
        if (gen.size() == 3U) {
            EXPECT_EQ(gen[0].at("doubled").as<int>(), 8);
            EXPECT_TRUE(gen[1].at("doubled").is_null());
            EXPECT_EQ(gen[2].at("doubled").as<int>(), 14);
            EXPECT_GT(gen[2].at("serial").as<int>(), gen[1].at("serial").as<int>());
        }
        co_await db.in_transaction([&](db_transaction& tx) -> task<void> {
            (void)co_await tx.execute(drop.front().sql());
            (void)co_await tx.execute("INSERT INTO schema_live_pg_transitions (id) VALUES (4)");
            co_await tx.commit();
        });
        EXPECT_EQ((co_await db.query(meta_q)).size(), 2U);
        const auto fin = co_await db.query("SELECT id, amount FROM schema_live_pg_transitions ORDER BY id");
        if (fin.size() == 4U) {
            EXPECT_EQ(fin[2].at("amount").as<int>(), 7);
            EXPECT_TRUE(fin[3].at("amount").is_null());
        }
    });
}
#endif

}  // namespace
