#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "ruvia/db_schema.h"
#include "ruvia/decimal_text.h"
#include "sql/query/db_sql_dialect.h"

namespace ruvia::detail {

template <typename contains_fn_type>
[[nodiscard]] std::string_view select_pg_dollar_delimiter(std::array<char, 32>& delimiter_buf, contains_fn_type&& contains_delimiter) noexcept {
    std::string_view delimiter = "$ruvia$";
    for (std::uint64_t suffix = 1; contains_delimiter(delimiter); ++suffix) {
        std::string_view("$ruvia").copy(delimiter_buf.data(), 6);
        std::array<char, max_decimal_size> digits;
        const auto formatted = format_decimal(digits, suffix);
        std::size_t length = 6;
        formatted.copy(delimiter_buf.data() + length, formatted.size());
        length += formatted.size();
        delimiter_buf[length++] = '$';
        delimiter = std::string_view(delimiter_buf.data(), length);
    }
    return delimiter;
}

enum class schema_column_identity : std::uint8_t {
    none,
    by_default,
    always,
};

struct schema_column_render_input final {
    std::string_view name_;
    const db_type_definition& type_;
    bool nullable_;
    bool primary_key_;
    bool unique_;
    schema_column_identity identity_;
    const db_expr& default_value_;
    db_generated_type generated_type_;
    const db_expr& as_expression_;
};

struct schema_constraint_render_input final {
    std::string_view name_;
    db_constraint_kind kind_;
    std::span<const borrowed_text> columns_;
    std::string_view referenced_table_;
    std::span<const borrowed_text> referenced_columns_;
    db_referential_action on_delete_;
    db_referential_action on_update_;
    const db_expr& check_;
};

enum class schema_drop_object_kind : std::uint8_t {
    schema,
    table,
    type,
    view,
    materialized_view,
};

void append_schema_required_expression(std::string& sql, const db_expr& expression, db_driver driver);
void append_schema_column_type(std::string& sql, const db_type_definition& type, const db_dialect_policy& policy);
void append_schema_column_core(std::string& sql, const schema_column_render_input& column, const db_dialect_policy& policy);
void append_schema_constraint_core(std::string& sql, const schema_constraint_render_input& constraint, db_driver driver);
[[nodiscard]] std::string begin_schema_alter_table(db_driver driver, std::string_view table_value, std::size_t extra_reserve);
[[nodiscard]] std::string begin_schema_alter_column(db_driver driver, std::string_view table_value, std::string_view column_value, std::string_view clause, std::size_t extra_reserve);
[[nodiscard]] std::string make_schema_drop_object_sql(db_driver driver, schema_drop_object_kind kind, std::string_view name, bool if_exists);

template <typename column_type, typename constraint_type>
void validate_schema_table_structure(std::string_view table_name, const std::vector<column_type>& columns, const std::vector<constraint_type>& constraints, const db_dialect_policy& policy) {
    if (table_name.empty() || columns.empty()) {
        throw std::invalid_argument("table and columns are required");
    }
    std::size_t primary_columns = 0;
    for (std::size_t i = 0; i < columns.size(); ++i) {
        primary_columns += columns[i].primary_key_ ? 1 : 0;
        for (std::size_t j = 0; j < i; ++j) {
            if (columns[i].name_ == columns[j].name_) {
                throw std::invalid_argument("duplicate table column");
            }
        }
    }
    if (primary_columns > 1) {
        throw std::invalid_argument("composite primary keys require a table constraint");
    }
    for (const auto& constraint : constraints) {
        if constexpr (requires { constraint.not_valid_; }) {
            if (constraint.not_valid_) {
                throw std::invalid_argument("NOT VALID is only supported when adding a constraint");
            }
        }
        if (constraint.kind_ == db_constraint_kind::primary_key && primary_columns++ != 0) {
            throw std::invalid_argument("duplicate table primary key");
        }
        if (!policy.generated_column_not_null_allowed_ && constraint.kind_ == db_constraint_kind::primary_key) {
            for (const auto& column : columns) {
                if (column.generated_type_ != db_generated_type::none && std::ranges::find(constraint.columns_, column.name_) != constraint.columns_.end()) {
                    throw std::invalid_argument("MariaDB generated columns cannot be primary keys");
                }
            }
        }
    }
}

}  // namespace ruvia::detail
