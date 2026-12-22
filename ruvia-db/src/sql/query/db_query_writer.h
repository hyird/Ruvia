#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "ruvia/db_query.h"
#include "ruvia/db_result.h"
#include "sql/query/db_query_storage.h"
#include "sql/query/db_sql_dialect.h"

namespace ruvia::detail {

struct date_part_sql_spec final {
    std::string_view token_;
    std::string_view pg_feature_{};
};

// How a bound PostgreSQL parameter is typed in compiled SQL. By default it is
// sent untyped and PostgreSQL infers its type from the surrounding SQL: the
// other operand, the target column, the parameter type of the selected
// function or operator overload, a Boolean context, an explicit cast. A value
// carries its C++ value category only where PostgreSQL provably cannot type an
// unknown parameter: "any" and polymorphic-only function arguments, numeric
// and boolean operands of arithmetic operators whose operands are all bound
// values, the null predicates, and CASE, COALESCE, NULLIF, GREATEST and LEAST
// over bound values only, which PostgreSQL would otherwise resolve as text.
enum class pg_parameter_cast : std::uint8_t {
    // The surrounding SQL types the value.
    context,
    // Nothing types the value: signed integers render ::int8, unsigned
    // integers ::numeric, doubles ::float8, booleans ::bool and text ::text.
    value_category,
    // Exact integer arithmetic or a numeric-only parameter.
    numeric,
    // Bare integer bitwise operands use bigint's signed range.
    bitwise_integer,
    // The PostgreSQL signature at this position accepts only int4; other
    // values stay untyped.
    int4,
};

struct pg_function_parameter_casts final {
    std::string_view name_;
    // Bit i selects argument i; bit 31 also selects the rest of a variadic tail.
    std::uint32_t value_category_positions_{0};
    std::uint32_t int4_positions_{0};
    pg_parameter_cast numeric_first_{pg_parameter_cast::context};
    bool type_ordered_value_{false};
    pg_parameter_cast integer_prefix_cast_{pg_parameter_cast::context};
    std::uint8_t binary_numeric_positions_{0};
    // Zero selects all positional operands.
    std::uint8_t integer_prefix_size_{2};
};

[[nodiscard]] constexpr bool is_integer_db_value_type(db_value_type type) noexcept {
    return type == db_value_type::signed_value || type == db_value_type::unsigned_value;
}

[[nodiscard]] const date_part_sql_spec& date_part_sql_spec_for(db_extract_part part);
void reject_pg_syntax_function(std::string_view name);
[[nodiscard]] bool is_numeric_or_null_value(const db_query_storage& s, const db_query_node& node) noexcept;
[[nodiscard]] const pg_function_parameter_casts* find_pg_function_parameter_casts(std::string_view function) noexcept;
[[nodiscard]] pg_parameter_cast pg_binary_operand_cast(db_binary_op value) noexcept;
[[nodiscard]] bool is_comparison_operator(db_binary_op op) noexcept;
[[nodiscard]] bool is_untyped_value(const db_query_storage& s, const db_query_node& node) noexcept;
[[nodiscard]] pg_parameter_cast pg_operator_operand_cast(const db_query_storage& s, const db_query_node& node, pg_parameter_cast cast) noexcept;
[[nodiscard]] bool contains_pg_positional_parameter(std::string_view text) noexcept;

class query_sql_writer final {
public:
    query_sql_writer(db_driver driver, db_parameter_mode mode) :
        policy_(&sql_dialect_policy(driver)),
        mode_(mode) {}

    std::string sql_;
    std::vector<db_value> params_;

    [[nodiscard]] const db_dialect_policy& policy() const noexcept {
        return *policy_;
    }

    [[nodiscard]] db_driver driver() const noexcept {
        return policy_->driver_;
    }

    [[nodiscard]] bool pg() const noexcept {
        return policy_->supports_pg_extensions_;
    }

    [[noreturn]] static void unsupported(std::string_view feature);
    void require_pg(std::string_view feature) const;
    void identifier(std::string_view name);
    void qualified(std::string_view name);
    void function_name(std::string_view name);
    void excluded_column(std::string_view column);

    void default_values() {
        sql_ += policy_->default_values_clause_;
    }

    void unbounded_limit_for_offset() {
        if (!pg()) {
            sql_ += " LIMIT 18446744073709551615";
        }
    }

    void row_lock_clause(const db_stored_lock& lock);
    [[nodiscard]] std::string_view binary_operator_token(db_binary_op op) const;

    // `cast` refines PostgreSQL parameter typing for the position the value
    // fills. Bare bitwise integers share the same range and SQL type in bound
    // and literal output; other casts leave literals to PostgreSQL's parser.
    void bound(const db_value& value, pg_parameter_cast cast = pg_parameter_cast::context) {
        append_parameter(value, cast);
    }

    // Binds value node `index` of `s`. PostgreSQL numbers each node once,
    // however often grouped or repeated SQL emits it.
    void bound_node(const db_query_storage& s, std::size_t index, pg_parameter_cast cast) {
        const auto val_index = s.nodes_[index].value_index();
        append_parameter(s.values_[val_index], cast, &s, val_index);
    }

    void number(std::uint64_t value);
    void type(const db_stored_type& value);

private:
    void append_parameter(const db_value& value, pg_parameter_cast cast, const db_query_storage* value_owner = nullptr, std::size_t value_index = 0);
    [[nodiscard]] std::uint32_t* parameter_position(const db_query_storage& s, std::size_t value_index);
    void pg_parameter(std::size_t position, const db_value& value, pg_parameter_cast cast);

    const db_dialect_policy* policy_;
    db_parameter_mode mode_;
    // One dense table per compiled storage, indexed by value slot and holding
    // its 1-based parameter number (0: not yet bound); positions_ caches the
    // table of positions_owner_.
    struct storage_parameter_positions final {
        const db_query_storage* owner_{nullptr};
        std::vector<std::uint32_t> positions_;
    };
    std::array<std::uint32_t, 32> inline_positions_{};
    const db_query_storage* inline_positions_owner_{nullptr};
    std::vector<storage_parameter_positions> parameter_positions_;
    const db_query_storage* positions_owner_{nullptr};
    std::uint32_t* positions_{nullptr};
};

}  // namespace ruvia::detail
