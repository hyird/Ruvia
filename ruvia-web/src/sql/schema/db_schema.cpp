#include "ruvia/db_schema.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ruvia/db_entity.h"
#include "ruvia/db_migration.h"
#include "ruvia/db_query.h"
#include "ruvia/decimal_text.h"
#include "ruvia/detail/fnv1a.h"
#include "sql/query/db_sql_dialect.h"
#include "sql/schema/db_schema_internal.h"

namespace ruvia {
namespace {

using detail::append_db_identifier;
using detail::append_db_qualified_identifier;
using detail::append_schema_column_core;
using detail::append_schema_column_type;
using detail::append_schema_constraint_core;
using detail::append_schema_required_expression;
using detail::begin_schema_alter_column;
using detail::begin_schema_alter_table;
using detail::make_schema_drop_object_sql;
using detail::schema_column_identity;
using detail::schema_column_render_input;
using detail::schema_constraint_render_input;
using detail::schema_drop_object_kind;
using detail::sql_dialect_policy;
using detail::validate_schema_table_structure;

std::string_view referential_action_name(db_referential_action action) {
    switch (action) {
        case db_referential_action::no_action:
            return "NO ACTION";
        case db_referential_action::restrict:
            return "RESTRICT";
        case db_referential_action::cascade:
            return "CASCADE";
        case db_referential_action::set_null:
            return "SET NULL";
        case db_referential_action::set_default:
            return "SET DEFAULT";
    }
    throw std::invalid_argument("unknown referential action");
}

void append_constraint_columns(std::string& sql, std::span<const borrowed_text> columns, db_driver driver) {
    for (std::size_t i = 0; i < columns.size(); ++i) {
        if (i != 0) {
            sql += ',';
        }
        append_db_identifier(sql, columns[i], driver);
    }
}

struct drop_object_syntax final {
    std::string_view keyword_;
    bool qualified_;
};

[[nodiscard]] drop_object_syntax drop_syntax(schema_drop_object_kind kind) {
    switch (kind) {
        case schema_drop_object_kind::schema:
            return {.keyword_ = "SCHEMA", .qualified_ = false};
        case schema_drop_object_kind::table:
            return {.keyword_ = "TABLE", .qualified_ = true};
        case schema_drop_object_kind::type:
            return {.keyword_ = "TYPE", .qualified_ = true};
        case schema_drop_object_kind::view:
            return {.keyword_ = "VIEW", .qualified_ = true};
        case schema_drop_object_kind::materialized_view:
            return {.keyword_ = "MATERIALIZED VIEW", .qualified_ = true};
    }
    throw std::invalid_argument("unknown drop object kind");
}

}  // namespace

namespace detail {

// Entity constraints follow PostgreSQL's default <table>_<name>_<suffix> naming
// on the unqualified table name.
std::string db_constraint_name(std::string_view table, std::string_view relation, std::string_view suffix, db_driver driver) {
    const auto local = unqualified_db_name(table);
    std::string name;
    name.reserve(local.size() + relation.size() + suffix.size() + 2U);
    name.append(local);
    if (!relation.empty()) {
        name.push_back('_');
        name.append(relation);
    }
    name.push_back('_');
    name.append(suffix);
    if (!fits_db_identifier_limit(name, driver)) {
        // Preserve the suffix and distinguish long names with the same prefix.
        // Include the table length to distinguish underscores in different components.
        const auto hash = fnv1a_accumulate(fnv1a_accumulate_integer(fnv1a_offset_basis, local.size()), name);
        std::array<char, 16> digits;
        const auto end = std::to_chars(digits.data(), digits.data() + digits.size(), hash, 16).ptr;
        const auto prefix_budget = db_identifier_length_limit(driver) - digits.size() - suffix.size() - 2U;
        name.resize(db_identifier_prefix_bytes(name, driver, prefix_budget));
        name.push_back('_');
        name.append(digits.data(), end);
        name.push_back('_');
        name.append(suffix);
    }
    return name;
}

void append_schema_required_expression(std::string& sql, const db_expr& expression, db_driver driver) {
    if (expression.empty()) {
        throw std::invalid_argument("schema expression is required");
    }
    append_db_expression(sql, expression, driver);
}

void append_schema_column_type(std::string& sql, const db_type_definition& type, const db_dialect_policy& policy) {
    append_db_type_name(sql, type.data_type_, type.custom_name_, type.length_, type.precision_, type.scale_, type.array_, policy, db_sql_type_usage::schema_column);
}

void append_schema_column_core(std::string& sql, const schema_column_render_input& column, const db_dialect_policy& policy) {
    const auto generated_type = column.generated_type_;
    if (generated_type != db_generated_type::none && generated_type != db_generated_type::stored && generated_type != db_generated_type::virtual_) {
        throw std::invalid_argument("unsupported generated column storage mode");
    }
    if (column.name_.empty()) {
        throw std::invalid_argument("column name is required");
    }
    if (generated_type == db_generated_type::none && !column.as_expression_.empty()) {
        throw std::invalid_argument("generated column expression requires generated metadata");
    }
    if (generated_type != db_generated_type::none && (column.identity_ != schema_column_identity::none || !column.default_value_.empty())) {
        throw std::invalid_argument("generated column conflicts with identity or default");
    }
    append_db_identifier(sql, column.name_, policy);
    sql += ' ';
    const auto& type = column.type_;
    append_schema_column_type(sql, type, policy);
    if (generated_type != db_generated_type::none) {
        if (column.as_expression_.empty()) {
            throw std::invalid_argument("generated column expression is required");
        }
        if (generated_type == db_generated_type::virtual_ && !policy.supports_virtual_generated_columns_) {
            throw std::invalid_argument("PostgreSQL schema compilation supports stored generated columns only");
        }
        if (!policy.generated_column_not_null_allowed_ && (!column.nullable_ || column.primary_key_)) {
            throw std::invalid_argument("MariaDB generated columns cannot declare NOT NULL or PRIMARY KEY");
        }
        sql += " GENERATED ALWAYS AS (";
        append_schema_required_expression(sql, column.as_expression_, policy.driver_);
        sql += ')';
        sql += (generated_type == db_generated_type::stored || !policy.supports_virtual_generated_columns_) ? " STORED" : " VIRTUAL";
    }
    if (column.identity_ != schema_column_identity::none) {
        if (!column.default_value_.empty() || column.nullable_ || type.array_ || (type.data_type_ != db_data_type::small_int && type.data_type_ != db_data_type::integer && type.data_type_ != db_data_type::big_int)) {
            throw std::invalid_argument("identity requires a non-null integer column without a default");
        }
        if (column.identity_ == schema_column_identity::always) {
            sql += " GENERATED ALWAYS AS IDENTITY";
        } else {
            sql += policy.default_identity_clause_;
        }
    }
    if (!column.nullable_) {
        sql += " NOT NULL";
    }
    if (column.unique_) {
        sql += " UNIQUE";
    }
    if (column.primary_key_) {
        sql += " PRIMARY KEY";
    }
    if (!column.default_value_.empty()) {
        sql += " DEFAULT ";
        append_schema_required_expression(sql, column.default_value_, policy.driver_);
    }
}

void append_schema_constraint_core(std::string& sql, const schema_constraint_render_input& constraint, db_driver driver) {
    const auto kind = constraint.kind_;
    if (kind != db_constraint_kind::check && constraint.columns_.empty()) {
        throw std::invalid_argument("constraint requires columns");
    }
    if (kind == db_constraint_kind::foreign_key && constraint.columns_.size() != constraint.referenced_columns_.size()) {
        throw std::invalid_argument("foreign key column counts differ");
    }
    if (kind == db_constraint_kind::foreign_key && driver == db_driver::mariadb &&
        (constraint.on_delete_ == db_referential_action::set_default || constraint.on_update_ == db_referential_action::set_default)) {
        // InnoDB accepts this syntax but silently drops the requested action.
        throw std::invalid_argument("MariaDB foreign keys do not support SET DEFAULT");
    }
    if (constraint.name_.empty()) {
        throw std::invalid_argument("constraint name is required");
    }
    append_db_identifier(sql, constraint.name_, driver);
    sql += ' ';
    if (kind == db_constraint_kind::check) {
        sql += "CHECK (";
        append_schema_required_expression(sql, constraint.check_, driver);
        sql += ')';
    } else if (kind == db_constraint_kind::primary_key || kind == db_constraint_kind::unique) {
        sql += (kind == db_constraint_kind::primary_key ? "PRIMARY KEY (" : "UNIQUE (");
        append_constraint_columns(sql, constraint.columns_, driver);
        sql += ')';
    } else {
        if (constraint.columns_.empty() || constraint.referenced_table_.empty() || constraint.referenced_columns_.empty()) {
            throw std::invalid_argument("foreign key fields are required");
        }
        sql += "FOREIGN KEY (";
        append_constraint_columns(sql, constraint.columns_, driver);
        sql += ") REFERENCES ";
        append_db_qualified_identifier(sql, constraint.referenced_table_, driver);
        sql += " (";
        append_constraint_columns(sql, constraint.referenced_columns_, driver);
        sql += ") ON DELETE ";
        sql += referential_action_name(constraint.on_delete_);
        sql += " ON UPDATE ";
        sql += referential_action_name(constraint.on_update_);
    }
}

std::string begin_schema_alter_table(db_driver driver, std::string_view table_value, std::size_t extra_reserve) {
    std::string sql;
    sql.reserve(extra_reserve + table_value.size());
    sql += "ALTER TABLE ";
    append_db_qualified_identifier(sql, table_value, driver);
    return sql;
}

std::string begin_schema_alter_column(db_driver driver, std::string_view table_value, std::string_view column_value, std::string_view clause, std::size_t extra_reserve) {
    auto sql = begin_schema_alter_table(driver, table_value, extra_reserve + column_value.size());
    sql += clause;
    append_db_identifier(sql, column_value, driver);
    return sql;
}

std::string make_schema_drop_object_sql(db_driver driver, schema_drop_object_kind kind, std::string_view name, bool if_exists) {
    const auto syntax = drop_syntax(kind);
    std::string sql;
    sql.reserve(48U + name.size());
    sql += "DROP ";
    sql += syntax.keyword_;
    sql += ' ';
    if (if_exists) {
        sql += "IF EXISTS ";
    }
    if (syntax.qualified_) {
        append_db_qualified_identifier(sql, name, driver);
    } else {
        append_db_identifier(sql, name, driver);
    }
    return sql;
}

}  // namespace detail

// Portable db_schema implementation.

db_schema::db_schema(db_schema_options options) :
    driver_(options.driver_) {
    detail::require_db_dialect(driver_);
}

void db_schema::append(std::string sql, db_migration_atomicity atomicity, bool procedural) {
    statements_.push_back(statement_type{std::move(sql), atomicity, procedural});
}

void db_schema::append_expression(std::string& sql, const db_expr& expression) const {
    append_schema_required_expression(sql, expression, driver_);
}

void db_schema::append_type(std::string& sql, const db_type_definition& type) const {
    append_schema_column_type(sql, type, sql_dialect_policy(driver_));
}

void db_schema::append_column(std::string& sql, const db_schema_column& column) const {
    const schema_column_render_input input{
        .name_ = column.name_,
        .type_ = column.type_,
        .nullable_ = column.nullable_,
        .primary_key_ = column.primary_key_,
        .unique_ = column.unique_,
        .identity_ = column.identity_ ? schema_column_identity::by_default : schema_column_identity::none,
        .default_value_ = column.default_value_,
        .generated_type_ = column.generated_type_,
        .as_expression_ = column.as_expression_,
    };
    append_schema_column_core(sql, input, sql_dialect_policy(driver_));
}

void db_schema::append_constraint(std::string& sql, const db_schema_constraint& constraint) const {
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
    append_schema_constraint_core(sql, input, driver_);
}

void db_schema::do_create_schema(std::string_view name, bool if_not_exists) {
    std::string sql;
    sql.reserve(32U + name.size());
    sql += "CREATE SCHEMA ";
    if (if_not_exists) {
        sql += "IF NOT EXISTS ";
    }
    append_db_identifier(sql, name, driver_);
    append(std::move(sql));
}

void db_schema::drop_schema(std::string_view name, const db_drop_options& options) {
    append(make_schema_drop_object_sql(driver_, schema_drop_object_kind::schema, name, options.if_exists_));
}

void db_schema::do_create_table(const db_table_definition& table) {
    validate_schema_table_structure(table.name_, table.columns_, table.constraints_, sql_dialect_policy(driver_));
    const auto* pg_opts = std::get_if<db_pg_table_options>(&table.dialect_options_);
    const auto* maria_opts = std::get_if<db_mariadb_table_options>(&table.dialect_options_);
    if (pg_opts != nullptr && driver_ != db_driver::postgresql) {
        throw std::invalid_argument("db_pg_table_options requires PostgreSQL");
    }
    if (maria_opts != nullptr && driver_ != db_driver::mariadb) {
        throw std::invalid_argument("db_mariadb_table_options requires MariaDB");
    }
    if (pg_opts != nullptr && pg_opts->unlogged_ && table.temporary_) {
        throw std::invalid_argument("PostgreSQL table cannot be both TEMPORARY and UNLOGGED");
    }
    std::string sql;
    sql.reserve(32U + table.name_.size() + table.columns_.size() * 32U + table.constraints_.size() * 48U);
    sql += "CREATE ";
    if (table.temporary_) {
        sql += "TEMPORARY ";
    } else if (pg_opts != nullptr && pg_opts->unlogged_) {
        sql += "UNLOGGED ";
    }
    sql += "TABLE ";
    if (table.if_not_exists_) {
        sql += "IF NOT EXISTS ";
    }
    append_db_qualified_identifier(sql, table.name_, driver_);
    sql += " (";
    for (std::size_t i = 0; i < table.columns_.size(); ++i) {
        if (i != 0) {
            sql += ", ";
        }
        append_column(sql, table.columns_[i]);
    }
    for (const auto& constraint : table.constraints_) {
        sql += ", CONSTRAINT ";
        append_constraint(sql, constraint);
    }
    sql += ')';
    if (maria_opts != nullptr) {
        const auto valid_token = [](std::string_view token) noexcept {
            if (token.empty()) {
                return false;
            }
            for (const char ch : token) {
                const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_';
                if (!ok) {
                    return false;
                }
            }
            return true;
        };
        const auto& maria = *maria_opts;
        if (!maria.engine_.view().empty()) {
            if (!valid_token(maria.engine_.view())) {
                throw std::invalid_argument("invalid MariaDB ENGINE name");
            }
            sql += " ENGINE=";
            sql += maria.engine_.view();
        }
        if (!maria.charset_.view().empty()) {
            if (!valid_token(maria.charset_.view())) {
                throw std::invalid_argument("invalid MariaDB CHARSET name");
            }
            sql += " DEFAULT CHARSET=";
            sql += maria.charset_.view();
        }
        if (!maria.collate_.view().empty()) {
            if (!valid_token(maria.collate_.view())) {
                throw std::invalid_argument("invalid MariaDB COLLATE name");
            }
            sql += " COLLATE=";
            sql += maria.collate_.view();
        }
    }
    append(std::move(sql));
}

void db_schema::drop_table(std::string_view table, const db_drop_options& options) {
    append(make_schema_drop_object_sql(driver_, schema_drop_object_kind::table, table, options.if_exists_));
}

void db_schema::do_rename_table(std::string_view table, std::string_view name) {
    const auto& policy = sql_dialect_policy(driver_);
    auto sql = begin_schema_alter_table(driver_, table, 32U + table.size() + name.size());
    sql += " RENAME TO ";
    if (policy.rename_table_preserves_schema_prefix_) {
        if (const auto dot = table.rfind('.'); dot != std::string_view::npos) {
            append_db_qualified_identifier(sql, table.substr(0, dot), driver_);
            sql += '.';
        }
    }
    append_db_identifier(sql, name, driver_);
    append(std::move(sql));
}

void db_schema::do_add_column(std::string_view table, const db_schema_column& column, bool if_not_exists) {
    auto sql = begin_schema_alter_table(driver_, table, 64U + column.name_.size());
    sql += " ADD COLUMN ";
    if (if_not_exists) {
        sql += "IF NOT EXISTS ";
    }
    append_column(sql, column);
    append(std::move(sql));
}

void db_schema::drop_column(std::string_view table, std::string_view column, const db_drop_options& options) {
    auto sql = begin_schema_alter_table(driver_, table, 48U + column.size());
    sql += " DROP COLUMN ";
    if (options.if_exists_) {
        sql += "IF EXISTS ";
    }
    append_db_identifier(sql, column, driver_);
    append(std::move(sql));
}

void db_schema::do_rename_column(std::string_view table, std::string_view column, std::string_view name) {
    auto sql = begin_schema_alter_column(driver_, table, column, " RENAME COLUMN ", 40U + name.size());
    sql += " TO ";
    append_db_identifier(sql, name, driver_);
    append(std::move(sql));
}

void db_schema::do_set_column_default(std::string_view table, std::string_view column, const db_expr& expression) {
    auto sql = begin_schema_alter_column(driver_, table, column, " ALTER COLUMN ", 64U);
    sql += " SET DEFAULT ";
    append_expression(sql, expression);
    append(std::move(sql));
}

void db_schema::do_drop_column_default(std::string_view table, std::string_view column) {
    auto sql = begin_schema_alter_column(driver_, table, column, " ALTER COLUMN ", 48U);
    sql += " DROP DEFAULT";
    append(std::move(sql));
}

void db_schema::do_add_constraint(std::string_view table, const db_schema_constraint& constraint) {
    auto sql = begin_schema_alter_table(driver_, table, 64U + constraint.name_.size());
    sql += " ADD CONSTRAINT ";
    append_constraint(sql, constraint);
    append(std::move(sql));
}

void db_schema::drop_constraint(std::string_view table, std::string_view name, const db_drop_options& options) {
    auto sql = begin_schema_alter_table(driver_, table, 56U + name.size());
    sql += " DROP CONSTRAINT ";
    if (options.if_exists_) {
        sql += "IF EXISTS ";
    }
    append_db_identifier(sql, name, driver_);
    append(std::move(sql));
}

void db_schema::do_create_index(const db_index_definition& index) {
    if (index.name_.empty() || index.table_.empty() || index.keys_.empty()) {
        throw std::invalid_argument("index name, table and keys are required");
    }
    const auto& policy = sql_dialect_policy(driver_);
    std::string sql;
    sql.reserve(64U + index.name_.size() + index.table_.size() + index.keys_.size() * 24U);
    sql += "CREATE ";
    if (index.unique_) {
        sql += "UNIQUE ";
    }
    sql += "INDEX ";
    if (index.if_not_exists_) {
        sql += "IF NOT EXISTS ";
    }
    append_db_identifier(sql, index.name_, driver_);
    if (policy.index_using_before_on_) {
        sql += " USING btree";
    }
    sql += " ON ";
    append_db_qualified_identifier(sql, index.table_, driver_);
    if (!policy.index_using_before_on_) {
        sql += " USING btree";
    }
    sql += " (";
    for (std::size_t n = 0; n < index.keys_.size(); ++n) {
        if (n != 0) {
            sql += ", ";
        }
        const auto& key = index.keys_[n];
        if (key.column_.empty()) {
            throw std::invalid_argument("an index key requires a column");
        }
        append_db_identifier(sql, key.column_, driver_);
        if (key.order_ == order_direction::desc) {
            sql += " DESC";
        }
    }
    sql += ')';
    append(std::move(sql));
}

void db_schema::do_create_view(std::string_view name, const db_query& query, bool replace) {
    query.require_select_query();
    std::string sql;
    sql.reserve(32U + name.size());
    sql += "CREATE ";
    if (replace) {
        sql += "OR REPLACE ";
    }
    sql += "VIEW ";
    append_db_qualified_identifier(sql, name, driver_);
    sql += " AS ";
    detail::append_db_literal_query(sql, query, driver_);
    append(std::move(sql));
}

void db_schema::drop_index(std::string_view table, std::string_view name, const db_drop_options& options) {
    const auto& policy = sql_dialect_policy(driver_);
    std::string table_sql;
    append_db_qualified_identifier(table_sql, table, policy);
    std::string sql;
    sql.reserve(40U + name.size() + table_sql.size());
    sql += "DROP INDEX ";
    if (options.if_exists_) {
        sql += "IF EXISTS ";
    }
    if (policy.supports_pg_extensions_) {
        if (const auto dot = table.rfind('.'); dot != std::string_view::npos) {
            append_db_qualified_identifier(sql, table.substr(0, dot), policy);
            sql += '.';
        }
        append_db_identifier(sql, name, policy);
    } else {
        append_db_identifier(sql, name, policy);
        sql += " ON ";
        sql += table_sql;
    }
    append(std::move(sql));
}

void db_schema::drop_view(std::string_view name, const db_drop_options& options) {
    append(make_schema_drop_object_sql(driver_, schema_drop_object_kind::view, name, options.if_exists_));
}

void db_schema::do_execute(const db_query& query) {
    if (query.returns_rows()) {
        throw std::invalid_argument("schema execute requires a command without returned rows");
    }
    append(query.compile(driver_, db_parameter_mode::literal).take_sql());
}

std::vector<db_migration> db_schema::do_compile(std::string_view id) const {
    std::vector<db_migration> out;
    if (id.empty()) {
        throw std::invalid_argument("migration id is required");
    }
    if (sql_dialect_policy(driver_).supports_pg_extensions_) {
        bool unwrapped = false;
        for (const auto& statement : statements_) {
            if (statement.atomicity_ == db_migration_atomicity::unwrapped) {
                unwrapped = true;
            }
        }
        if (unwrapped && statements_.size() != 1) {
            throw std::invalid_argument("unwrapped schema operation must be alone");
        }
        if (statements_.size() == 1 && !statements_[0].procedural_) {
            out.reserve(1);
            out.emplace_back(db_migration_options{.id_ = std::string(id), .sql_ = std::string(statements_[0].sql_), .atomicity_ = statements_[0].atomicity_});
        } else if (!statements_.empty()) {
            out.reserve(1);
            std::size_t body_size = 12U;
            for (const auto& statement : statements_) {
                body_size += statement.sql_.size() + 1U;
            }
            std::array<char, 32> delimiter_buf;
            const auto delimiter = detail::select_pg_dollar_delimiter(delimiter_buf, [&](std::string_view candidate) noexcept {
                return std::ranges::any_of(statements_, [&](const auto& statement) {
                    return statement.sql_.find(candidate) != std::string_view::npos;
                });
            });
            std::string sql;
            sql.reserve(3U + delimiter.size() * 2U + body_size);
            sql += "DO ";
            sql.append(delimiter);
            sql.append(" BEGIN ");
            for (const auto& statement : statements_) {
                sql.append(statement.sql_);
                sql.push_back(';');
            }
            sql.append(" END ");
            sql.append(delimiter);
            out.emplace_back(db_migration_options{.id_ = std::string(id), .sql_ = std::move(sql), .atomicity_ = db_migration_atomicity::transactional});
        }
    } else if (!statements_.empty()) {
        out.reserve(1);
        std::vector<std::string> stmts;
        stmts.reserve(statements_.size());
        auto atomicity = db_migration_atomicity::transactional;
        for (const auto& statement : statements_) {
            if (statement.atomicity_ == db_migration_atomicity::unwrapped) {
                atomicity = db_migration_atomicity::unwrapped;
            }
            stmts.push_back(statement.sql_);
        }
        out.emplace_back(db_migration_options{
            .id_ = std::string(id),
            .atomicity_ = atomicity,
            .statements_ = std::move(stmts),
        });
    }
    return out;
}

}  // namespace ruvia
