#include "ruvia/db_pg.h"

#ifdef RUVIA_ENABLE_POSTGRESQL

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "db_schema_internal.h"
#include "db_sql_dialect.h"
#include "ruvia/db_migration.h"
#include "ruvia/db_query.h"
#include "ruvia/db_schema.h"
#include "ruvia/decimal_text.h"

namespace ruvia {
namespace {

using detail::append_db_identifier;
using detail::append_db_qualified_identifier;
using detail::append_db_string_literal;
using detail::append_schema_column_core;
using detail::append_schema_column_type;
using detail::append_schema_constraint_core;
using detail::append_schema_required_expression;
using detail::begin_schema_alter_column;
using detail::begin_schema_alter_table;
using detail::make_schema_drop_object_sql;
using detail::postgresql_dialect_policy;
using detail::schema_column_identity;
using detail::schema_column_render_input;
using detail::schema_constraint_render_input;
using detail::schema_drop_object_kind;
using detail::validate_schema_table_structure;

constexpr auto pg_driver = db_driver::postgresql;

[[nodiscard]] schema_column_identity to_schema_column_identity(pg_identity identity) noexcept {
    switch (identity) {
        case pg_identity::none:
            return schema_column_identity::none;
        case pg_identity::by_default:
            return schema_column_identity::by_default;
        case pg_identity::always:
            return schema_column_identity::always;
    }
    return schema_column_identity::none;
}

std::string_view pg_index_method_name(pg_index_method method) {
    switch (method) {
        case pg_index_method::btree:
            return "btree";
        case pg_index_method::hash:
            return "hash";
        case pg_index_method::gin:
            return "gin";
        case pg_index_method::gist:
            return "gist";
        case pg_index_method::sp_gist:
            return "spgist";
        case pg_index_method::brin:
            return "brin";
    }
    throw std::invalid_argument("unknown index method");
}

std::string_view pg_table_lock_mode_name(pg_table_lock_mode mode) {
    switch (mode) {
        case pg_table_lock_mode::access_share:
            return "ACCESS SHARE";
        case pg_table_lock_mode::row_share:
            return "ROW SHARE";
        case pg_table_lock_mode::row_exclusive:
            return "ROW EXCLUSIVE";
        case pg_table_lock_mode::share_update_exclusive:
            return "SHARE UPDATE EXCLUSIVE";
        case pg_table_lock_mode::share:
            return "SHARE";
        case pg_table_lock_mode::share_row_exclusive:
            return "SHARE ROW EXCLUSIVE";
        case pg_table_lock_mode::exclusive:
            return "EXCLUSIVE";
        case pg_table_lock_mode::access_exclusive:
            return "ACCESS EXCLUSIVE";
    }
    throw std::invalid_argument("unknown table lock mode");
}

std::string_view pg_function_language_name(pg_function_language language) {
    switch (language) {
        case pg_function_language::plpgsql:
            return "plpgsql";
        case pg_function_language::sql:
            return "sql";
    }
    throw std::invalid_argument("unknown function language");
}

std::string_view pg_function_volatility_clause(pg_function_volatility volatility) {
    switch (volatility) {
        case pg_function_volatility::volatile_:
            return {};
        case pg_function_volatility::stable:
            return " STABLE";
        case pg_function_volatility::immutable:
            return " IMMUTABLE";
    }
    throw std::invalid_argument("unknown function volatility");
}

std::string_view pg_trigger_timing_clause(pg_trigger_timing timing) {
    switch (timing) {
        case pg_trigger_timing::before:
            return " BEFORE ";
        case pg_trigger_timing::after:
            return " AFTER ";
        case pg_trigger_timing::instead_of:
            return " INSTEAD OF ";
    }
    throw std::invalid_argument("unknown trigger timing");
}

std::string_view pg_trigger_event_name(pg_trigger_event event) {
    switch (event) {
        case pg_trigger_event::insert:
            return "INSERT";
        case pg_trigger_event::update:
            return "UPDATE";
        case pg_trigger_event::delete_:
            return "DELETE";
        case pg_trigger_event::truncate:
            return "TRUNCATE";
    }
    throw std::invalid_argument("unknown trigger event");
}

void append_pg_dollar_body(std::string& output, std::string_view body) {
    std::array<char, 32> delimiter_buf;
    const auto delimiter = detail::select_pg_dollar_delimiter(delimiter_buf, [body](std::string_view candidate) noexcept {
        return body.find(candidate) != std::string_view::npos;
    });
    output.reserve(output.size() + delimiter.size() * 2U + body.size());
    output.append(delimiter);
    output.append(body);
    output.append(delimiter);
}

void append_pg_lock_table_statement(std::string& output, std::string_view table, pg_table_lock_mode mode, pg_lock_wait wait) {
    if (wait != pg_lock_wait::wait && wait != pg_lock_wait::nowait) {
        throw std::invalid_argument("unknown table lock wait mode");
    }
    const auto mode_name = pg_table_lock_mode_name(mode);
    output.append("LOCK TABLE ");
    append_db_qualified_identifier(output, table, pg_driver);
    output.append(" IN ");
    output.append(mode_name);
    output.append(" MODE");
    if (wait == pg_lock_wait::nowait) {
        output.append(" NOWAIT");
    }
}

void append_pg_perform_statement(std::string& output, const db_expr& expression) {
    output.append("PERFORM ");
    detail::append_db_expression(output, expression, pg_driver);
}

std::string begin_timescale_perform(std::string_view function, std::string_view table_value, std::size_t extra_reserve) {
    std::string name;
    name.reserve(table_value.size() + 4U);
    append_db_qualified_identifier(name, table_value, pg_driver);
    std::string sql;
    sql.reserve(extra_reserve + name.size());
    sql += "PERFORM \"";
    sql += function;
    sql += "\"(";
    append_db_string_literal(sql, name, postgresql_dialect_policy);
    return sql;
}

std::string make_add_timescale_policy_sql(std::string_view function, std::string_view table_value, std::string_view param_name, const db_expr& after, bool if_not_exists) {
    if (after.empty()) {
        throw std::invalid_argument("schema expression is required");
    }
    auto sql = begin_timescale_perform(function, table_value, 96U);
    sql += ", \"";
    sql += param_name;
    sql += "\" => ";
    detail::append_db_expression(sql, after, pg_driver);
    sql += ", \"if_not_exists\" => ";
    sql += if_not_exists ? "TRUE" : "FALSE";
    sql += ')';
    return sql;
}

std::string make_remove_timescale_policy_sql(std::string_view function, std::string_view table_value, bool if_exists) {
    auto sql = begin_timescale_perform(function, table_value, 72U);
    sql += ", \"if_exists\" => ";
    sql += if_exists ? "TRUE" : "FALSE";
    sql += ')';
    return sql;
}

std::string make_create_function_sql(const pg_function_definition& function, pg_function_language language, std::string_view body) {
    if (function.name_.empty() || body.empty() || body.find('\0') != std::string_view::npos) {
        throw std::invalid_argument("function name and non-NUL body are required");
    }
    std::string sql;
    sql.reserve((function.replace_ ? 27U : 16U) + function.name_.size() + function.parameters_.size() * 24U + 48U + body.size() + 16U);
    sql += function.replace_ ? "CREATE OR REPLACE FUNCTION " : "CREATE FUNCTION ";
    append_db_qualified_identifier(sql, function.name_, pg_driver);
    sql += '(';
    for (std::size_t i = 0; i < function.parameters_.size(); ++i) {
        if (i != 0) {
            sql += ", ";
        }
        const auto& param = function.parameters_[i];
        if (!param.name_.empty()) {
            append_db_identifier(sql, param.name_, pg_driver);
            sql += ' ';
        }
        append_schema_column_type(sql, param.type_, postgresql_dialect_policy);
        if (!param.default_value_.empty()) {
            sql += " DEFAULT ";
            detail::append_db_expression(sql, param.default_value_, pg_driver);
        }
    }
    sql += ") RETURNS ";
    if (function.returns_set_) {
        sql += "SETOF ";
    }
    append_schema_column_type(sql, function.return_type_, postgresql_dialect_policy);
    sql += " LANGUAGE ";
    sql += pg_function_language_name(language);
    sql += pg_function_volatility_clause(function.volatility_);
    if (function.strict_) {
        sql += " STRICT";
    }
    sql += " AS ";
    append_pg_dollar_body(sql, body);
    return sql;
}

void require_sql_state(std::string_view state_value) {
    if (state_value.size() != 5 || state_value == "00000" || !std::ranges::all_of(state_value, [](char ch) {
        return (ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z');
    })) {
        throw std::invalid_argument("SQLSTATE must have five uppercase alphanumeric characters and indicate failure");
    }
}

class procedure_append_guard final {
public:
    explicit procedure_append_guard(std::string& target, std::size_t extra_reserve = 48U) :
        target_(target),
        initial_size_(target.size()) {
        if (target_.capacity() - initial_size_ < extra_reserve) {
            target_.reserve(initial_size_ + (std::max)(extra_reserve, std::size_t{64}));
        }
    }

    procedure_append_guard(const procedure_append_guard&) = delete;
    procedure_append_guard& operator=(const procedure_append_guard&) = delete;

    void commit() noexcept {
        committed_ = true;
    }

    ~procedure_append_guard() {
        if (!committed_) {
            target_.resize(initial_size_);
        }
    }

private:
    std::string& target_;
    std::size_t initial_size_;
    bool committed_{false};
};

}  // namespace

// PostgreSQL pg_schema implementation.

pg_schema::pg_schema() :
    schema_(db_schema_options{.driver_ = pg_driver}) {}

void pg_schema::append_drop_behavior(std::string& sql, pg_drop_behavior behavior) const {
    switch (behavior) {
        case pg_drop_behavior::restrict:
            return;
        case pg_drop_behavior::cascade:
            sql += " CASCADE";
            return;
    }
    throw std::invalid_argument("unknown drop behavior");
}

void pg_schema::append_pg_column(std::string& sql, const pg_schema_column& column) const {
    const schema_column_render_input input{
        .name_ = column.name_,
        .type_ = column.type_,
        .nullable_ = column.nullable_,
        .primary_key_ = column.primary_key_,
        .unique_ = column.unique_,
        .identity_ = to_schema_column_identity(column.identity_),
        .default_value_ = column.default_value_,
        .generated_type_ = column.generated_type_,
        .as_expression_ = column.as_expression_,
    };
    append_schema_column_core(sql, input, postgresql_dialect_policy);
}

void pg_schema::append_pg_constraint(std::string& sql, const pg_schema_constraint& constraint) const {
    if (constraint.initially_deferred_ && !constraint.deferrable_) {
        throw std::invalid_argument("INITIALLY DEFERRED requires DEFERRABLE");
    }
    if (constraint.kind_ == db_constraint_kind::check && constraint.deferrable_) {
        throw std::invalid_argument("CHECK constraints cannot be deferred");
    }
    if (constraint.not_valid_ && constraint.kind_ != db_constraint_kind::check && constraint.kind_ != db_constraint_kind::foreign_key) {
        throw std::invalid_argument("NOT VALID requires a CHECK or foreign key constraint");
    }
    const schema_constraint_render_input input{
        .name_ = constraint.name_,
        .kind_ = constraint.kind_,
        .columns_ = constraint.columns_,
        .referenced_table_ = constraint.referenced_table_,
        .referenced_columns_ = constraint.referenced_columns_,
        .on_delete_ = constraint.on_delete_,
        .on_update_ = constraint.on_update_,
        .check_ = constraint.check_,
    };
    append_schema_constraint_core(sql, input, pg_driver);
    if (constraint.deferrable_) {
        sql += " DEFERRABLE";
    }
    if (constraint.initially_deferred_) {
        sql += " INITIALLY DEFERRED";
    }
    if (constraint.not_valid_) {
        sql += " NOT VALID";
    }
}

void pg_schema::drop_schema(std::string_view name, const pg_drop_options& options) {
    auto sql = make_schema_drop_object_sql(pg_driver, schema_drop_object_kind::schema, name, options.if_exists_);
    append_drop_behavior(sql, options.behavior_);
    detail::db_dialect_access::append_schema_statement(schema_, std::move(sql));
}

void pg_schema::create_table(const pg_table_definition& table) {
    if (table.temporary_ && table.unlogged_) {
        throw std::invalid_argument("table cannot be both temporary and unlogged");
    }
    validate_schema_table_structure(table.name_, table.columns_, table.constraints_, postgresql_dialect_policy);
    std::string sql;
    sql.reserve(32U + table.name_.size() + table.columns_.size() * 32U + table.constraints_.size() * 48U);
    sql += "CREATE ";
    if (table.temporary_) {
        sql += "TEMPORARY ";
    }
    if (table.unlogged_) {
        sql += "UNLOGGED ";
    }
    sql += "TABLE ";
    if (table.if_not_exists_) {
        sql += "IF NOT EXISTS ";
    }
    append_db_qualified_identifier(sql, table.name_, pg_driver);
    sql += " (";
    for (std::size_t i = 0; i < table.columns_.size(); ++i) {
        if (i != 0) {
            sql += ", ";
        }
        append_pg_column(sql, table.columns_[i]);
    }
    for (const auto& constraint : table.constraints_) {
        sql += ", CONSTRAINT ";
        append_pg_constraint(sql, constraint);
    }
    sql += ')';
    detail::db_dialect_access::append_schema_statement(schema_, std::move(sql));
}

void pg_schema::drop_table(std::string_view table, const pg_drop_options& options) {
    auto sql = make_schema_drop_object_sql(pg_driver, schema_drop_object_kind::table, table, options.if_exists_);
    append_drop_behavior(sql, options.behavior_);
    detail::db_dialect_access::append_schema_statement(schema_, std::move(sql));
}

void pg_schema::add_column(std::string_view table, const pg_schema_column& column, const db_create_options& options) {
    auto sql = begin_schema_alter_table(pg_driver, table, 64U + column.name_.size());
    sql += " ADD COLUMN ";
    if (options.if_not_exists_) {
        sql += "IF NOT EXISTS ";
    }
    append_pg_column(sql, column);
    detail::db_dialect_access::append_schema_statement(schema_, std::move(sql));
}

void pg_schema::drop_column(std::string_view table, std::string_view column, const pg_drop_options& options) {
    auto sql = begin_schema_alter_table(pg_driver, table, 48U + column.size());
    sql += " DROP COLUMN ";
    if (options.if_exists_) {
        sql += "IF EXISTS ";
    }
    append_db_identifier(sql, column, pg_driver);
    append_drop_behavior(sql, options.behavior_);
    detail::db_dialect_access::append_schema_statement(schema_, std::move(sql));
}

void pg_schema::alter_column_type(std::string_view table, std::string_view column, const db_type_definition& type, const db_expr& using_value) {
    auto sql = begin_schema_alter_column(pg_driver, table, column, " ALTER COLUMN ", 64U);
    sql += " TYPE ";
    append_schema_column_type(sql, type, postgresql_dialect_policy);
    if (!using_value.empty()) {
        sql += " USING ";
        append_schema_required_expression(sql, using_value, pg_driver);
    }
    detail::db_dialect_access::append_schema_statement(schema_, std::move(sql));
}

void pg_schema::set_column_nullable(std::string_view table, std::string_view column, pg_column_nullability nullability) {
    if (nullability != pg_column_nullability::not_null && nullability != pg_column_nullability::nullable) {
        throw std::invalid_argument("unknown column nullability");
    }
    auto sql = begin_schema_alter_column(pg_driver, table, column, " ALTER COLUMN ", 48U);
    sql += nullability == pg_column_nullability::nullable ? " DROP NOT NULL" : " SET NOT NULL";
    detail::db_dialect_access::append_schema_statement(schema_, std::move(sql));
}

void pg_schema::add_constraint(std::string_view table, const pg_schema_constraint& constraint) {
    auto sql = begin_schema_alter_table(pg_driver, table, 64U + constraint.name_.size());
    sql += " ADD CONSTRAINT ";
    append_pg_constraint(sql, constraint);
    detail::db_dialect_access::append_schema_statement(schema_, std::move(sql));
}

void pg_schema::drop_constraint(std::string_view table, std::string_view name, const pg_drop_options& options) {
    auto sql = begin_schema_alter_table(pg_driver, table, 56U + name.size());
    sql += " DROP CONSTRAINT ";
    if (options.if_exists_) {
        sql += "IF EXISTS ";
    }
    append_db_identifier(sql, name, pg_driver);
    append_drop_behavior(sql, options.behavior_);
    detail::db_dialect_access::append_schema_statement(schema_, std::move(sql));
}

void pg_schema::validate_constraint(std::string_view table, std::string_view name) {
    detail::db_dialect_access::append_schema_statement(schema_, begin_schema_alter_column(pg_driver, table, name, " VALIDATE CONSTRAINT ", 48U));
}

void pg_schema::create_index(const pg_index_definition& index) {
    if (index.name_.empty() || index.table_.empty() || index.keys_.empty()) {
        throw std::invalid_argument("index name, table and keys are required");
    }
    std::string sql;
    sql.reserve(64U + index.name_.size() + index.table_.size() + index.keys_.size() * 24U + index.include_.size() * 16U);
    sql += "CREATE ";
    if (index.unique_) {
        sql += "UNIQUE ";
    }
    sql += "INDEX ";
    if (index.concurrently_) {
        sql += "CONCURRENTLY ";
    }
    if (index.if_not_exists_) {
        sql += "IF NOT EXISTS ";
    }
    append_db_identifier(sql, index.name_, pg_driver);
    sql += " ON ";
    append_db_qualified_identifier(sql, index.table_, pg_driver);
    sql += " USING ";
    sql += pg_index_method_name(index.method_);
    sql += " (";
    for (std::size_t n = 0; n < index.keys_.size(); ++n) {
        if (n != 0) {
            sql += ", ";
        }
        const auto& key = index.keys_[n];
        if (key.column_.empty() == key.expression_.empty()) {
            throw std::invalid_argument("an index key requires exactly one column or expression");
        }
        if (!key.column_.empty()) {
            append_db_identifier(sql, key.column_, pg_driver);
        } else {
            sql += '(';
            append_schema_required_expression(sql, key.expression_, pg_driver);
            sql += ')';
        }
        if (!key.operator_class_.empty()) {
            sql += ' ';
            append_db_qualified_identifier(sql, key.operator_class_, pg_driver);
        }
        if (key.order_ == order_direction::desc) {
            sql += " DESC";
        }
        if (key.nulls_ == db_nulls_order::first) {
            sql += " NULLS FIRST";
        }
        if (key.nulls_ == db_nulls_order::last) {
            sql += " NULLS LAST";
        }
    }
    sql += ')';
    if (!index.include_.empty()) {
        sql += " INCLUDE (";
        for (std::size_t n = 0; n < index.include_.size(); ++n) {
            if (n != 0) {
                sql += ',';
            }
            append_db_identifier(sql, index.include_[n], pg_driver);
        }
        sql += ')';
    }
    if (!index.where_.empty()) {
        sql += " WHERE ";
        append_schema_required_expression(sql, index.where_, pg_driver);
    }
    detail::db_dialect_access::append_schema_statement(schema_, std::move(sql), index.concurrently_ ? db_migration_atomicity::unwrapped : db_migration_atomicity::transactional);
}

void pg_schema::drop_index(std::string_view name, const pg_drop_index_options& options) {
    if (options.concurrently_ && options.behavior_ == pg_drop_behavior::cascade) {
        throw std::invalid_argument("DROP INDEX CONCURRENTLY does not support CASCADE");
    }
    std::string sql;
    sql.reserve(48U + name.size());
    sql += "DROP INDEX ";
    if (options.concurrently_) {
        sql += "CONCURRENTLY ";
    }
    if (options.if_exists_) {
        sql += "IF EXISTS ";
    }
    append_db_qualified_identifier(sql, name, pg_driver);
    append_drop_behavior(sql, options.behavior_);
    detail::db_dialect_access::append_schema_statement(schema_, std::move(sql), options.concurrently_ ? db_migration_atomicity::unwrapped : db_migration_atomicity::transactional);
}

void pg_schema::create_enum(std::string_view name, argument_list<std::string_view> value_list) {
    const auto values = value_list.span();
    if (values.empty()) {
        throw std::invalid_argument("enum values are required");
    }
    std::string sql;
    sql.reserve(32U + name.size() + values.size() * 12U);
    sql += "CREATE TYPE ";
    append_db_qualified_identifier(sql, name, pg_driver);
    sql += " AS ENUM (";
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (i != 0) {
            sql += ',';
        }
        append_db_string_literal(sql, values[i], postgresql_dialect_policy);
    }
    sql += ')';
    detail::db_dialect_access::append_schema_statement(schema_, std::move(sql));
}

void pg_schema::add_enum_value(std::string_view name, std::string_view value, const db_create_options& options) {
    std::string sql;
    sql.reserve(48U + name.size() + value.size());
    sql += "ALTER TYPE ";
    append_db_qualified_identifier(sql, name, pg_driver);
    sql += " ADD VALUE ";
    if (options.if_not_exists_) {
        sql += "IF NOT EXISTS ";
    }
    append_db_string_literal(sql, value, postgresql_dialect_policy);
    detail::db_dialect_access::append_schema_statement(schema_, std::move(sql), db_migration_atomicity::unwrapped);
}

void pg_schema::drop_enum(std::string_view name, const pg_drop_options& options) {
    auto sql = make_schema_drop_object_sql(pg_driver, schema_drop_object_kind::type, name, options.if_exists_);
    append_drop_behavior(sql, options.behavior_);
    detail::db_dialect_access::append_schema_statement(schema_, std::move(sql));
}

void pg_schema::create_extension(std::string_view name, const db_create_options& options) {
    std::string sql;
    sql.reserve(36U + name.size());
    sql += "CREATE EXTENSION ";
    if (options.if_not_exists_) {
        sql += "IF NOT EXISTS ";
    }
    append_db_identifier(sql, name, pg_driver);
    detail::db_dialect_access::append_schema_statement(schema_, std::move(sql));
}

void pg_schema::drop_view(std::string_view name, const pg_drop_options& options) {
    auto sql = make_schema_drop_object_sql(pg_driver, schema_drop_object_kind::view, name, options.if_exists_);
    append_drop_behavior(sql, options.behavior_);
    detail::db_dialect_access::append_schema_statement(schema_, std::move(sql));
}

void pg_schema::create_materialized_view(std::string_view name, const db_query& query) {
    detail::db_dialect_access::require_select_query(query);
    std::string sql;
    sql.reserve(32U + name.size());
    sql += "CREATE MATERIALIZED VIEW ";
    append_db_qualified_identifier(sql, name, pg_driver);
    sql += " AS ";
    detail::append_db_literal_query(sql, query, pg_driver);
    detail::db_dialect_access::append_schema_statement(schema_, std::move(sql));
}

void pg_schema::drop_materialized_view(std::string_view name, const pg_drop_options& options) {
    auto sql = make_schema_drop_object_sql(pg_driver, schema_drop_object_kind::materialized_view, name, options.if_exists_);
    append_drop_behavior(sql, options.behavior_);
    detail::db_dialect_access::append_schema_statement(schema_, std::move(sql));
}

void pg_schema::perform(const db_expr& expression) {
    std::string sql;
    sql.reserve(64U);
    append_pg_perform_statement(sql, expression);
    detail::db_dialect_access::append_schema_statement(schema_, std::move(sql), db_migration_atomicity::transactional, true);
}

void pg_schema::run(const pg_procedure& procedure) {
    auto body = procedure.body();
    std::string sql;
    sql.reserve(3U + body.size() + 18U);
    sql += "DO ";
    append_pg_dollar_body(sql, body);
    detail::db_dialect_access::append_schema_statement(schema_, std::move(sql));
}

void pg_schema::create_trigger_function(std::string_view name, const pg_procedure& procedure, const db_replace_options& options) {
    auto body = procedure.body();
    std::string sql;
    sql.reserve((options.replace_ ? 27U : 16U) + name.size() + 44U + body.size() + 16U);
    sql += options.replace_ ? "CREATE OR REPLACE FUNCTION " : "CREATE FUNCTION ";
    append_db_qualified_identifier(sql, name, pg_driver);
    sql += "() RETURNS trigger LANGUAGE plpgsql AS ";
    append_pg_dollar_body(sql, body);
    detail::db_dialect_access::append_schema_statement(schema_, std::move(sql));
}

void pg_schema::drop_trigger_function(std::string_view name, const pg_drop_options& options) {
    std::string sql;
    sql.reserve(40U + name.size());
    sql += "DROP FUNCTION ";
    if (options.if_exists_) {
        sql += "IF EXISTS ";
    }
    append_db_qualified_identifier(sql, name, pg_driver);
    sql += "()";
    append_drop_behavior(sql, options.behavior_);
    detail::db_dialect_access::append_schema_statement(schema_, std::move(sql));
}

void pg_schema::create_function(const pg_function_definition& function) {
    detail::db_dialect_access::append_schema_statement(schema_, make_create_function_sql(function, function.language_, function.body_));
}

void pg_schema::create_function(const pg_function_definition& function, const pg_procedure& body) {
    const auto proc_body = body.body();
    detail::db_dialect_access::append_schema_statement(schema_, make_create_function_sql(function, pg_function_language::plpgsql, proc_body));
}

void pg_schema::create_function(const pg_function_definition& function, const db_query& sql_body) {
    const auto compiled = sql_body.compile(pg_driver, db_parameter_mode::literal);
    detail::db_dialect_access::append_schema_statement(schema_, make_create_function_sql(function, pg_function_language::sql, compiled.sql()));
}

void pg_schema::drop_function(std::string_view name, argument_list<db_type_definition> parameter_type_list, const pg_drop_options& options) {
    const auto parameter_types = parameter_type_list.span();
    std::string sql;
    sql.reserve(28U + name.size() + parameter_types.size() * 12U + (options.behavior_ == pg_drop_behavior::cascade ? 8U : 0U));
    sql += "DROP FUNCTION ";
    if (options.if_exists_) {
        sql += "IF EXISTS ";
    }
    append_db_qualified_identifier(sql, name, pg_driver);
    sql += '(';
    for (std::size_t i = 0; i < parameter_types.size(); ++i) {
        if (i != 0) {
            sql += ", ";
        }
        append_schema_column_type(sql, parameter_types[i], postgresql_dialect_policy);
    }
    sql += ')';
    append_drop_behavior(sql, options.behavior_);
    detail::db_dialect_access::append_schema_statement(schema_, std::move(sql));
}

void pg_schema::lock_table(std::string_view table_value, pg_table_lock_mode mode, pg_lock_wait wait) {
    std::string sql;
    sql.reserve(48U + table_value.size());
    append_pg_lock_table_statement(sql, table_value, mode, wait);
    detail::db_dialect_access::append_schema_statement(schema_, std::move(sql));
}

void pg_schema::create_trigger(const pg_trigger_definition& trigger) {
    if (trigger.events_.empty()) {
        throw std::invalid_argument("trigger requires an event");
    }
    bool update = false;
    bool truncate = false;
    for (std::size_t i = 0; i < trigger.events_.size(); ++i) {
        update |= trigger.events_[i] == pg_trigger_event::update;
        truncate |= trigger.events_[i] == pg_trigger_event::truncate;
        for (std::size_t j = 0; j < i; ++j) {
            if (trigger.events_[i] == trigger.events_[j]) {
                throw std::invalid_argument("duplicate trigger event");
            }
        }
    }
    if (!update && !trigger.update_columns_.empty()) {
        throw std::invalid_argument("trigger UPDATE OF requires an update event");
    }
    if (truncate && trigger.for_each_row_) {
        throw std::invalid_argument("TRUNCATE triggers run for each statement");
    }
    if (trigger.timing_ == pg_trigger_timing::instead_of && (!trigger.for_each_row_ || !trigger.when_.empty() || !trigger.update_columns_.empty())) {
        throw std::invalid_argument("INSTEAD OF requires a row trigger without WHEN or UPDATE OF");
    }
    if (!trigger.old_table_.empty() || !trigger.new_table_.empty()) {
        if (trigger.timing_ != pg_trigger_timing::after || trigger.events_.size() != 1 || !trigger.update_columns_.empty()) {
            throw std::invalid_argument("trigger transition tables require an AFTER trigger for one event without UPDATE OF");
        }
        const auto event = trigger.events_.front();
        if (!trigger.old_table_.empty() && event != pg_trigger_event::update && event != pg_trigger_event::delete_) {
            throw std::invalid_argument("trigger OLD TABLE requires an UPDATE or DELETE event");
        }
        if (!trigger.new_table_.empty() && event != pg_trigger_event::insert && event != pg_trigger_event::update) {
            throw std::invalid_argument("trigger NEW TABLE requires an INSERT or UPDATE event");
        }
        if (!trigger.old_table_.empty() && trigger.old_table_ == trigger.new_table_) {
            throw std::invalid_argument("trigger OLD TABLE and NEW TABLE must have distinct names");
        }
    }
    std::string sql;
    sql.reserve(96U + trigger.name_.size() + trigger.table_.size() + trigger.function_.size() + trigger.update_columns_.size() * 16U + trigger.arguments_.size() * 16U);
    sql += "CREATE TRIGGER ";
    append_db_identifier(sql, trigger.name_, pg_driver);
    sql += pg_trigger_timing_clause(trigger.timing_);
    bool first = true;
    for (const auto event : trigger.events_) {
        if (!first) {
            sql += " OR ";
        }
        first = false;
        sql += pg_trigger_event_name(event);
        if (event == pg_trigger_event::update && !trigger.update_columns_.empty()) {
            sql += " OF ";
            for (std::size_t i = 0; i < trigger.update_columns_.size(); ++i) {
                if (i != 0) {
                    sql += ", ";
                }
                append_db_identifier(sql, trigger.update_columns_[i], pg_driver);
            }
        }
    }
    sql += " ON ";
    append_db_qualified_identifier(sql, trigger.table_, pg_driver);
    if (!trigger.old_table_.empty() || !trigger.new_table_.empty()) {
        sql += " REFERENCING";
        if (!trigger.old_table_.empty()) {
            sql += " OLD TABLE AS ";
            append_db_identifier(sql, trigger.old_table_, pg_driver);
        }
        if (!trigger.new_table_.empty()) {
            sql += " NEW TABLE AS ";
            append_db_identifier(sql, trigger.new_table_, pg_driver);
        }
    }
    sql += trigger.for_each_row_ ? " FOR EACH ROW" : " FOR EACH STATEMENT";
    if (!trigger.when_.empty()) {
        sql += " WHEN (";
        append_schema_required_expression(sql, trigger.when_, pg_driver);
        sql += ')';
    }
    sql += " EXECUTE FUNCTION ";
    append_db_qualified_identifier(sql, trigger.function_, pg_driver);
    sql += '(';
    for (std::size_t i = 0; i < trigger.arguments_.size(); ++i) {
        if (i != 0) {
            sql += ", ";
        }
        append_db_string_literal(sql, trigger.arguments_[i], postgresql_dialect_policy);
    }
    sql += ')';
    detail::db_dialect_access::append_schema_statement(schema_, std::move(sql));
}

void pg_schema::drop_trigger(std::string_view table_value, std::string_view name, const pg_drop_options& options) {
    std::string sql;
    sql.reserve(48U + name.size() + table_value.size());
    sql += "DROP TRIGGER ";
    if (options.if_exists_) {
        sql += "IF EXISTS ";
    }
    append_db_identifier(sql, name, pg_driver);
    sql += " ON ";
    append_db_qualified_identifier(sql, table_value, pg_driver);
    append_drop_behavior(sql, options.behavior_);
    detail::db_dialect_access::append_schema_statement(schema_, std::move(sql));
}

void pg_schema::set_table_options(std::string_view table_value, argument_list<pg_table_option> option_list) {
    const auto options = option_list.span();
    if (options.empty()) {
        throw std::invalid_argument("table options cannot be empty");
    }
    for (std::size_t i = 0; i < options.size(); ++i) {
        for (std::size_t j = 0; j < i; ++j) {
            if (options[i].name_ == options[j].name_) {
                throw std::invalid_argument("duplicate table option");
            }
        }
    }
    auto sql = begin_schema_alter_table(pg_driver, table_value, 32U + options.size() * 48U);
    sql += " SET (";
    for (std::size_t i = 0; i < options.size(); ++i) {
        if (i != 0) {
            sql += ", ";
        }
        append_db_qualified_identifier(sql, options[i].name_, pg_driver);
        sql += " = ";
        std::visit([&](const auto& value) {
            using t_type = std::remove_cvref_t<decltype(value)>;
            if constexpr (std::is_same_v<t_type, bool>) {
                sql += value ? "true" : "false";
            } else if constexpr (std::is_same_v<t_type, std::int64_t>) {
                detail::append_db_number(sql, value);
            } else {
                append_db_string_literal(sql, value, postgresql_dialect_policy);
            }
        }, options[i].value_);
    }
    sql += ')';
    detail::db_dialect_access::append_schema_statement(schema_, std::move(sql));
}

void pg_schema::set_database_option(std::string_view database_value, const pg_database_option& option) {
    std::string sql;
    sql.reserve(32U + database_value.size() + option.name_.size() + option.value_.size());
    sql += "ALTER DATABASE ";
    append_db_identifier(sql, database_value, pg_driver);
    sql += " SET ";
    append_db_qualified_identifier(sql, option.name_, pg_driver);
    sql += " TO ";
    append_db_string_literal(sql, option.value_, postgresql_dialect_policy);
    detail::db_dialect_access::append_schema_statement(schema_, std::move(sql));
}

// TimescaleDB pg_timescale implementation.

void pg_timescale::create_hypertable(const pg_hypertable_options& options) {
    auto sql = begin_timescale_perform("create_hypertable", options.table_, 160U + options.time_column_.size());
    detail::validate_db_identifier(options.time_column_, postgresql_dialect_policy);
    sql += ", \"by_range\"(";
    append_db_string_literal(sql, options.time_column_, postgresql_dialect_policy);
    if (!options.chunk_interval_.empty()) {
        sql += ", ";
        append_schema_required_expression(sql, options.chunk_interval_, pg_driver);
    }
    sql += "), \"create_default_indexes\" => ";
    sql += options.create_default_indexes_ ? "TRUE" : "FALSE";
    sql += ", \"if_not_exists\" => ";
    sql += options.if_not_exists_ ? "TRUE" : "FALSE";
    sql += ", \"migrate_data\" => ";
    sql += options.migrate_data_ ? "TRUE" : "FALSE";
    sql += ')';
    detail::db_dialect_access::append_schema_statement(schema_->schema_, std::move(sql), db_migration_atomicity::transactional, true);
}

void pg_timescale::set_chunk_time_interval(std::string_view table_value, const db_expr& interval) {
    auto sql = begin_timescale_perform("set_chunk_time_interval", table_value, 64U);
    sql += ", ";
    append_schema_required_expression(sql, interval, pg_driver);
    sql += ')';
    detail::db_dialect_access::append_schema_statement(schema_->schema_, std::move(sql), db_migration_atomicity::transactional, true);
}

void pg_timescale::set_compression(std::string_view table_value, const pg_compression_options& options) {
    if (!options.enabled_ && (!options.segment_by_.empty() || !options.order_by_.empty())) {
        throw std::invalid_argument("disabled compression cannot specify segment or order columns");
    }
    std::array<pg_table_option, 3> values{pg_table_option{"timescaledb.compress", options.enabled_}, {}, {}};
    std::size_t value_count = 1U;
    std::string segments;
    if (!options.segment_by_.empty()) {
        segments.reserve(options.segment_by_.size() * 16U);
        for (const auto& column : options.segment_by_) {
            if (!segments.empty()) {
                segments += ", ";
            }
            append_db_identifier(segments, column, pg_driver);
        }
        values[value_count++] = {"timescaledb.compress_segmentby", segments};
    }
    std::string order;
    if (!options.order_by_.empty()) {
        order.reserve(options.order_by_.size() * 24U);
        for (const auto& column : options.order_by_) {
            if (!order.empty()) {
                order += ", ";
            }
            append_db_identifier(order, column.column_, pg_driver);
            order += column.direction_ == order_direction::asc ? " ASC" : " DESC";
            if (column.nulls_ == db_nulls_order::first) {
                order += " NULLS FIRST";
            }
            if (column.nulls_ == db_nulls_order::last) {
                order += " NULLS LAST";
            }
        }
        values[value_count++] = {"timescaledb.compress_orderby", order};
    }
    schema_->set_table_options(table_value, std::span<const pg_table_option>(values.data(), value_count));
}

void pg_timescale::add_compression_policy(std::string_view table_value, const db_expr& after, const db_create_options& options) {
    detail::db_dialect_access::append_schema_statement(schema_->schema_, make_add_timescale_policy_sql("add_compression_policy", table_value, "compress_after", after, options.if_not_exists_), db_migration_atomicity::transactional, true);
}

void pg_timescale::remove_compression_policy(std::string_view table_value, const db_drop_options& options) {
    detail::db_dialect_access::append_schema_statement(schema_->schema_, make_remove_timescale_policy_sql("remove_compression_policy", table_value, options.if_exists_), db_migration_atomicity::transactional, true);
}

void pg_timescale::add_retention_policy(std::string_view table_value, const db_expr& after, const db_create_options& options) {
    detail::db_dialect_access::append_schema_statement(schema_->schema_, make_add_timescale_policy_sql("add_retention_policy", table_value, "drop_after", after, options.if_not_exists_), db_migration_atomicity::transactional, true);
}

void pg_timescale::remove_retention_policy(std::string_view table_value, const db_drop_options& options) {
    detail::db_dialect_access::append_schema_statement(schema_->schema_, make_remove_timescale_policy_sql("remove_retention_policy", table_value, options.if_exists_), db_migration_atomicity::transactional, true);
}

// PL/pgSQL pg_procedure implementation.

pg_procedure::pg_procedure() noexcept = default;

void pg_procedure::append_expression(std::string& output, const db_expr& value) const {
    detail::append_db_expression(output, value, pg_driver);
}

void pg_procedure::require_unique_variable(std::string_view name) const {
    if (std::ranges::any_of(variables_, [&](const auto& existing) {
        return existing == name;
    })) {
        throw std::invalid_argument("duplicate procedure variable");
    }
}

void pg_procedure::declare_variable(const pg_variable_definition& variable) {
    require_unique_variable(variable.name_);
    procedure_append_guard guard(declarations_, 32U + variable.name_.size());
    append_db_identifier(declarations_, variable.name_, pg_driver);
    declarations_ += ' ';
    append_schema_column_type(declarations_, variable.type_, postgresql_dialect_policy);
    if (!variable.default_value_.empty()) {
        declarations_ += " := ";
        append_expression(declarations_, variable.default_value_);
    }
    declarations_ += ";\n";
    variables_.emplace_back(variable.name_);
    guard.commit();
}

void pg_procedure::declare_row(std::string_view name, std::string_view table_value) {
    require_unique_variable(name);
    procedure_append_guard guard(declarations_, 16U + name.size() + table_value.size());
    append_db_identifier(declarations_, name, pg_driver);
    declarations_ += ' ';
    append_db_qualified_identifier(declarations_, table_value, pg_driver);
    declarations_ += "%ROWTYPE;\n";
    variables_.emplace_back(name);
    guard.commit();
}

void pg_procedure::declare_record(std::string_view name) {
    require_unique_variable(name);
    procedure_append_guard guard(declarations_, name.size() + 11U);
    append_db_identifier(declarations_, name, pg_driver);
    declarations_ += " RECORD;\n";
    variables_.emplace_back(name);
    guard.commit();
}

void pg_procedure::assign(std::string_view target, const db_expr& value) {
    procedure_append_guard guard(statements_, 32U + target.size());
    append_db_qualified_identifier(statements_, target, pg_driver);
    statements_ += " := ";
    append_expression(statements_, value);
    statements_ += ";\n";
    guard.commit();
}

void pg_procedure::select_into(const db_query& query, argument_list<std::string_view> target_list, pg_select_into_mode mode) {
    if (mode != pg_select_into_mode::lax && mode != pg_select_into_mode::strict) {
        throw std::invalid_argument("unknown SELECT INTO mode");
    }
    const auto targets = target_list.span();
    if (targets.empty() || !query.returns_rows()) {
        throw std::invalid_argument("SELECT INTO requires returned rows and target variables");
    }
    procedure_append_guard guard(statements_, 0);
    detail::append_db_literal_query(statements_, query, pg_driver);
    statements_ += mode == pg_select_into_mode::strict ? " INTO STRICT " : " INTO ";
    bool first = true;
    for (const auto target : targets) {
        if (!first) {
            statements_ += ", ";
        }
        first = false;
        append_db_qualified_identifier(statements_, target, pg_driver);
    }
    statements_ += ";\n";
    guard.commit();
}

void pg_procedure::execute(const db_query& query) {
    if (query.returns_rows()) {
        throw std::invalid_argument("procedure execute requires a command; consume returned rows with select_into");
    }
    procedure_append_guard guard(statements_, 0);
    detail::append_db_literal_query(statements_, query, pg_driver);
    statements_ += ";\n";
    guard.commit();
}

void pg_procedure::perform(const db_expr& expression) {
    procedure_append_guard guard(statements_, 48U);
    append_pg_perform_statement(statements_, expression);
    statements_ += ";\n";
    guard.commit();
}

void pg_procedure::apply(const pg_schema& schema) {
    const auto& statements = detail::db_dialect_access::schema_statements(schema.schema_);
    for (const auto& statement : statements) {
        if (statement.atomicity_ != db_migration_atomicity::transactional) {
            throw std::invalid_argument("nontransactional schema operations cannot run in a procedure");
        }
    }
    procedure_append_guard guard(statements_, 0);
    for (const auto& statement : statements) {
        statements_ += statement.sql_;
        statements_ += ";\n";
    }
    guard.commit();
}

void pg_procedure::begin_if(const db_expr& condition) {
    procedure_append_guard guard(statements_, 48U);
    statements_ += "IF ";
    append_expression(statements_, condition);
    statements_ += " THEN\n";
    blocks_.push_back(block_type::if_);
    guard.commit();
}

void pg_procedure::else_if(const db_expr& condition) {
    if (blocks_.empty() || blocks_.back() != block_type::if_) {
        throw std::invalid_argument("ELSEIF requires an open IF without ELSE");
    }
    procedure_append_guard guard(statements_, 48U);
    statements_ += "ELSIF ";
    append_expression(statements_, condition);
    statements_ += " THEN\n";
    guard.commit();
}

void pg_procedure::otherwise() {
    if (blocks_.empty() || blocks_.back() != block_type::if_) {
        throw std::invalid_argument("ELSE requires an open IF without ELSE");
    }
    statements_ += "ELSE\n";
    blocks_.back() = block_type::else_;
}

void pg_procedure::end_if() {
    if (blocks_.empty() || (blocks_.back() != block_type::if_ && blocks_.back() != block_type::else_)) {
        throw std::invalid_argument("END IF requires an open IF");
    }
    statements_ += "END IF;\n";
    blocks_.pop_back();
}

void pg_procedure::begin_block() {
    procedure_append_guard guard(statements_, 6U);
    statements_ += "BEGIN\n";
    blocks_.push_back(block_type::begin);
    guard.commit();
}

void pg_procedure::catch_sql_state(std::string_view state_value) {
    if (blocks_.empty() || (blocks_.back() != block_type::begin && blocks_.back() != block_type::exception)) {
        throw std::invalid_argument("exception handler requires an open block");
    }
    require_sql_state(state_value);
    const std::string_view prefix = blocks_.back() == block_type::begin ? "EXCEPTION\nWHEN SQLSTATE " : "WHEN SQLSTATE ";
    procedure_append_guard guard(statements_, prefix.size() + 20U);
    statements_.append(prefix);
    append_db_string_literal(statements_, state_value, postgresql_dialect_policy);
    statements_ += " THEN\nNULL;\n";
    blocks_.back() = block_type::exception;
    guard.commit();
}

void pg_procedure::end_block() {
    if (blocks_.empty() || (blocks_.back() != block_type::begin && blocks_.back() != block_type::exception)) {
        throw std::invalid_argument("END requires an open block");
    }
    statements_ += "END;\n";
    blocks_.pop_back();
}

void pg_procedure::begin_for_query(std::string_view target, const db_query& query) {
    if (!query.returns_rows()) {
        throw std::invalid_argument("FOR IN query loop requires a row-returning query");
    }
    procedure_append_guard guard(statements_, 0);
    statements_.append("FOR ");
    append_db_identifier(statements_, target, pg_driver);
    statements_.append(" IN ");
    detail::append_db_literal_query(statements_, query, pg_driver);
    statements_.append(" LOOP\n");
    blocks_.push_back(block_type::loop);
    guard.commit();
}

void pg_procedure::begin_foreach(std::string_view target, const db_expr& array, unsigned slice) {
    procedure_append_guard guard(statements_, 48U + target.size());
    statements_ += "FOREACH ";
    append_db_identifier(statements_, target, pg_driver);
    if (slice > 0) {
        statements_ += " SLICE ";
        detail::append_db_number(statements_, static_cast<std::uint64_t>(slice));
    }
    statements_ += " IN ARRAY ";
    append_expression(statements_, array);
    statements_ += " LOOP\n";
    blocks_.push_back(block_type::loop);
    guard.commit();
}

void pg_procedure::end_loop() {
    if (blocks_.empty() || blocks_.back() != block_type::loop) {
        throw std::invalid_argument("END LOOP requires an open FOR or FOREACH loop");
    }
    statements_ += "END LOOP;\n";
    blocks_.pop_back();
}

void pg_procedure::execute_dynamic(const db_expr& command, argument_list<db_expr> using_arg_list) {
    const auto using_args = using_arg_list.span();
    procedure_append_guard guard(statements_, 48U + using_args.size() * 24U);
    statements_ += "EXECUTE ";
    append_expression(statements_, command);
    if (!using_args.empty()) {
        statements_ += " USING ";
        for (std::size_t i = 0; i < using_args.size(); ++i) {
            if (i != 0) {
                statements_ += ", ";
            }
            append_expression(statements_, using_args[i]);
        }
    }
    statements_ += ";\n";
    guard.commit();
}

void pg_procedure::lock_table(std::string_view table, pg_table_lock_mode mode, pg_lock_wait wait) {
    procedure_append_guard guard(statements_, 48U + table.size());
    append_pg_lock_table_statement(statements_, table, mode, wait);
    statements_.append(";\n");
    guard.commit();
}

void pg_procedure::return_value(const db_expr& expression) {
    procedure_append_guard guard(statements_, 32U);
    statements_ += "RETURN";
    if (!expression.empty()) {
        statements_ += ' ';
        append_expression(statements_, expression);
    }
    statements_ += ";\n";
    guard.commit();
}

void pg_procedure::raise_exception(std::string_view message, std::string_view sql_state) {
    require_sql_state(sql_state);
    procedure_append_guard guard(statements_, 56U + message.size() + sql_state.size());
    statements_ += "RAISE EXCEPTION USING MESSAGE = ";
    append_db_string_literal(statements_, message, postgresql_dialect_policy);
    statements_ += ", ERRCODE = ";
    append_db_string_literal(statements_, sql_state, postgresql_dialect_policy);
    statements_ += ";\n";
    guard.commit();
}

std::string pg_procedure::body() const {
    if (!blocks_.empty()) {
        throw std::invalid_argument("procedure has unclosed control-flow blocks");
    }
    const std::string_view statements = statements_.empty() ? std::string_view("NULL;\n") : std::string_view(statements_);
    std::string result;
    result.reserve((!declarations_.empty() ? 8U + declarations_.size() : 0U) + 6U + statements.size() + 3U);
    if (!declarations_.empty()) {
        result.append("DECLARE\n");
        result.append(declarations_);
    }
    result.append("BEGIN\n");
    result.append(statements);
    result.append("END");
    return result;
}

}  // namespace ruvia

#endif  // RUVIA_ENABLE_POSTGRESQL
