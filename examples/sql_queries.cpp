// Structured SQL, portable bound parameters, PostgreSQL queries, schema
// migrations, procedural blocks, and TimescaleDB policy generation.
// Build with RUVIA_ENABLE_POSTGRESQL=ON or RUVIA_ENABLE_MARIADB=ON.
// Run with no arguments: print SQL without connecting to or changing a database.
// database.cpp executes queries; orm*.cpp shows entity/repository operations.
// Review generated migrations before applying them through db_migrator at startup.

#include <array>
#include <exception>
#include <iostream>

#ifdef RUVIA_ENABLE_POSTGRESQL
#include "ruvia/db_pg_query.h"
#include "ruvia/db_pg_schema.h"
#endif
#include "ruvia/db_query.h"
#include "ruvia/db_repository.h"
#include "ruvia/db_schema.h"
#include "ruvia/http_error.h"
namespace {

using ruvia::db_expr;

void print_query(const ruvia::db_query& query, ruvia::db_driver driver) {
    const auto statement = query.compile(driver);
    std::cout << statement.sql() << "\nparameters=" << statement.params().size() << "\n\n";
}

#ifdef RUVIA_ENABLE_POSTGRESQL
void print_pg_query(const ruvia::pg_query& query) {
    const auto statement = query.compile();
    std::cout << statement.sql() << "\nparameters=" << statement.params().size() << "\n\n";
}
#endif

void portable_queries() {
    ruvia::db_query query;
    const auto amount = db_expr::table_column("o", "amount");
    const auto total = db_expr::sum(amount);
    query.select({db_expr::table_column("u", "name"), total.as("total")}).from("users", "u").join(ruvia::db_join_type::inner, "orders", "o", db_expr::table_column("u", "id") == db_expr::table_column("o", "user_id")).where(amount.between(10, 1000)).group_by({db_expr::table_column("u", "id"), db_expr::table_column("u", "name")}).having(total > 100).order_by(total, ruvia::order_direction::desc).limit(10).offset(0);
    // Values become parameters; identifier quoting and placeholders follow the
    // selected driver. Never concatenate untrusted input into raw_sql() syntax.
    print_query(query, ruvia::db_driver::postgresql);
    print_query(query, ruvia::db_driver::mariadb);

    ruvia::db_query insert;
    insert.insert_into("users", {"id", "name"}).values({db_expr::value(7), db_expr::value("Ada")});
    print_query(insert, ruvia::db_driver::postgresql);
    ruvia::db_query update;
    update.update("users").set("name", db_expr::value("Grace")).where(db_expr::column("id") == 7);
    print_query(update, ruvia::db_driver::mariadb);
    ruvia::db_query remove;
    remove.delete_from("users").where(db_expr::column("id") == 7);
    print_query(remove, ruvia::db_driver::postgresql);
}

#ifdef RUVIA_ENABLE_POSTGRESQL
void postgres_queries() {
    ruvia::pg_query candidates;
    candidates.select(db_expr::column("id")).from("jobs").where(db_expr::column("state") == "ready").order_by(db_expr::column("id")).limit(5).lock({.mode_ = ruvia::pg_row_lock::update, .skip_locked_ = true});
    ruvia::pg_query claim;
    claim.with("candidates", candidates).update("jobs", "j").set("state", db_expr::value("running")).update_from("candidates", "c").where(db_expr::table_column("j", "id") == db_expr::table_column("c", "id")).returning({db_expr::table_column("j", "id")});
    print_pg_query(claim);

    ruvia::db_query ranked;
    const std::array<db_expr, 1> partitions{db_expr::column("state")};
    const std::array<ruvia::db_order_term, 1> window_order{{{db_expr::column("id")}}};
    ranked.select({db_expr::column("id"), db_expr::call("row_number").over({.partition_by_ = partitions, .order_by_ = window_order}).as("rank")}).from("jobs");
    print_query(ranked, ruvia::db_driver::postgresql);
    // Expressions own their values and nested queries, so one db_expr may feed
    // several queries. Bind it with expression(query) to reuse one node there.
}

void migrations() {
    ruvia::pg_schema schema;
    const std::array<std::string_view, 3> quality{"raw", "checked", "invalid"};
    schema.create_enum("sample_quality", quality);
    schema.create_table(ruvia::pg_table_definition{.name_ = "samples", .columns_ = {{.name_ = "device", .type_ = {.data_type_ = ruvia::db_data_type::text}}, {.name_ = "value", .type_ = {.data_type_ = ruvia::db_data_type::double_}}, {.name_ = "quality", .type_ = {.custom_name_ = "sample_quality"}, .default_value_ = db_expr::value("raw")}, {.name_ = "recorded_at", .type_ = {.data_type_ = ruvia::db_data_type::timestamp_tz}}}, .if_not_exists_ = true});
    schema.add_column("samples", ruvia::pg_schema_column{.name_ = "label", .type_ = {.data_type_ = ruvia::db_data_type::text}, .nullable_ = true}, {.if_not_exists_ = true});
    schema.set_column_default("samples", "label", db_expr::value("unknown"));
    schema.create_index(ruvia::pg_index_definition{.name_ = "samples_device_time", .table_ = "samples", .keys_ = {{.column_ = "device"}, {.column_ = "recorded_at", .order_ = ruvia::order_direction::desc}}, .if_not_exists_ = true});
    for (const auto& migration : schema.compile("samples_001")) {
        std::cout << migration.id() << '\n'
                  << migration.sql() << "\n\n";
    }

    // Procedural migration blocks own their emitted SQL. Application values
    // still enter through value(); raw_sql() below contains only trusted literals.
    ruvia::pg_procedure procedure;
    procedure.declare_variable({.name_ = "revision", .type_ = {.data_type_ = ruvia::db_data_type::integer}, .default_value_ = db_expr::value(1)});
    procedure.begin_if(db_expr::column("revision") < 2);
    procedure.assign("revision", db_expr::value(2));
    procedure.otherwise();
    procedure.raise_exception("unexpected revision");
    procedure.end_if();
    std::cout << procedure.body() << '\n';

    // These migrations additionally require the TimescaleDB server extension
    // and privileges to install it. Generation itself has no server dependency.
    ruvia::pg_schema timescale;
    timescale.create_extension("timescaledb");
    auto ts = timescale.timescale();
    ts.create_hypertable({.table_ = "samples", .time_column_ = "recorded_at", .chunk_interval_ = db_expr::raw_sql("INTERVAL '1 day'"), .if_not_exists_ = true});
    ts.set_compression("samples", {.segment_by_ = {"device"}, .order_by_ = {{.column_ = "recorded_at", .direction_ = ruvia::order_direction::desc}}});
    ts.add_compression_policy("samples", db_expr::raw_sql("INTERVAL '7 days'"));
    ts.add_retention_policy("samples", db_expr::raw_sql("INTERVAL '90 days'"));
    for (const auto& migration : timescale.compile("samples_timescale_002")) {
        std::cout << migration.id() << '\n'
                  << migration.sql() << '\n';
    }
}
#endif

}  // namespace

int main() {
    try {
        portable_queries();
#ifdef RUVIA_ENABLE_POSTGRESQL
        postgres_queries();
        migrations();
#endif
    } catch (...) {
        std::cerr << ruvia::exception_text(std::current_exception()) << '\n';
        return 1;
    }
}
