#pragma once

#ifdef RUVIA_ENABLE_DATABASE

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include "ruvia/borrowed_text.h"
#include "ruvia/db_config.h"
#include "ruvia/db_result.h"
#include "ruvia/entity_storage.h"
#include "ruvia/fixed_string.h"
#include "ruvia/lifetimebound.h"

namespace ruvia {

// Escape literal text for binding to LIKE/ILIKE with the default backslash escape.
// Does not add wildcards or SQL quotes.
[[nodiscard]] std::string escape_like_pattern(std::string_view input);

namespace detail {
// Expression and nested-query depth accepted by import, compilation and
// relation paths. Same-operator AND/OR chains do not nest.
inline constexpr std::size_t max_db_query_depth = 256;
class db_query_storage;
struct db_query_node;
enum class db_node_kind : std::uint8_t;
class db_query_compiler;
struct db_compiled_plan;
struct db_query_snapshot_options;
class db_relation_plan;
struct db_query_plan;
struct qualified_expression_importer;
struct db_expr_tree;
class db_owned_expression;
class db_query_cache_state;
struct db_entity_runtime_meta;
}  // namespace detail

enum class db_data_type : unsigned char { inferred,
    boolean,
    small_int,
    integer,
    big_int,
    real,
    double_,
    text,
    char_,
    varchar,
    numeric,
    json,
    jsonb,
    uuid,
    date,
    timestamp,
    timestamp_tz,
    interval,
    inet,
    cidr,
    bytea,
    array };
enum class db_parameter_mode : std::uint8_t { bound,
    literal };
enum class db_qualifier_binding : std::uint8_t { remappable,
    explicit_alias };
enum class db_set_quantifier : std::uint8_t { all,
    distinct };
enum class db_binary_operator : std::uint8_t {
    equal,
    not_equal,
    less,
    less_equal,
    greater,
    greater_equal,
    and_,
    or_,
    add,
    subtract,
    multiply,
    divide,
    modulo,
    concat,
    like,
    not_like,
    in,
    not_in,
    is_distinct_from,
    is_not_distinct_from,
    bit_and,
    bit_or,
    bit_xor,
};
enum class db_unary_operator : std::uint8_t { not_,
    negate,
    bit_not,
    is_null,
    is_not_null,
    is_true,
    is_false,
    is_not_true,
    is_not_false };
enum class db_join_type : std::uint8_t { inner,
    left,
    right,
    cross };
enum class db_nulls_order : std::uint8_t { default_,
    first,
    last };
enum class db_row_lock : std::uint8_t { update,
    share };
enum class db_set_operation : std::uint8_t { union_,
    union_all,
    intersect,
    except };
enum class db_window_frame : std::uint8_t { rows,
    range };
enum class db_frame_boundary : std::uint8_t { unbounded_preceding,
    preceding,
    current_row,
    following,
    unbounded_following };
enum class db_date_part : std::uint8_t { year,
    month,
    day,
    hour,
    minute,
    second,
    week,
    quarter };

namespace detail {

// Single-source superset enums shared by the query AST/compiler and aliased
// directly by PostgreSQL dialect public types (db_pg_types.h).
enum class db_binary_op : std::uint8_t {
    equal,
    not_equal,
    less,
    less_equal,
    greater,
    greater_equal,
    and_,
    or_,
    add,
    subtract,
    multiply,
    divide,
    modulo,
    concat,
    like,
    not_like,
    in,
    not_in,
    is_distinct_from,
    is_not_distinct_from,
    bit_and,
    bit_or,
    bit_xor,
    i_like,
    not_i_like,
    json_get,
    json_get_text,
    json_path,
    json_path_text,
    json_contains,
    json_contained_by,
    json_has_key,
    json_has_any_key,
    json_has_all_keys,
    json_concat,
    json_delete,
    json_delete_path,
    array_contains,
    array_contained_by,
    array_overlap,
    regex,
    regex_insensitive,
    inet_contains,
    inet_contains_or_equal,
    inet_contained_by,
    inet_contained_by_or_equal,
    inet_overlap,
};

enum class db_join_kind : std::uint8_t {
    inner,
    left,
    right,
    cross,
    full,
};

enum class db_row_lock_mode : std::uint8_t {
    update,
    share,
    no_key_update,
    key_share,
};

enum class db_cte_materialization : std::uint8_t {
    default_,
    materialized,
    not_materialized,
};

enum class db_set_op : std::uint8_t {
    union_,
    union_all,
    intersect,
    except,
    intersect_all,
    except_all,
};

enum class db_window_frame_kind : std::uint8_t {
    rows,
    range,
    groups,
};

enum class db_extract_part : std::uint8_t {
    year,
    month,
    day,
    hour,
    minute,
    second,
    week,
    quarter,
    epoch,
    dow,
    doy,
};

[[nodiscard]] constexpr db_binary_op to_binary_op(db_binary_operator op) noexcept {
    return static_cast<db_binary_op>(static_cast<std::uint8_t>(op));
}
[[nodiscard]] constexpr db_join_kind to_join_kind(db_join_type type) noexcept {
    return static_cast<db_join_kind>(static_cast<std::uint8_t>(type));
}
[[nodiscard]] constexpr db_row_lock_mode to_row_lock_mode(db_row_lock mode) noexcept {
    return static_cast<db_row_lock_mode>(static_cast<std::uint8_t>(mode));
}
[[nodiscard]] constexpr db_set_op to_set_op(db_set_operation op) noexcept {
    return static_cast<db_set_op>(static_cast<std::uint8_t>(op));
}
[[nodiscard]] constexpr db_window_frame_kind to_window_frame_kind(db_window_frame kind) noexcept {
    return static_cast<db_window_frame_kind>(static_cast<std::uint8_t>(kind));
}
[[nodiscard]] constexpr db_extract_part to_extract_part(db_date_part part) noexcept {
    return static_cast<db_extract_part>(static_cast<std::uint8_t>(part));
}

}  // namespace detail

struct db_type_definition final {
    db_data_type data_type_{db_data_type::inferred};
    borrowed_text custom_name_{};
    std::size_t length_{0};
    unsigned precision_{0};
    unsigned scale_{0};
    bool array_{false};
};

// A node handle inside one query's address-stable AST, produced by
// db_expr::expression(query). Every entry point accepting db_expr accepts a
// handle of the same query without copying, so one node (and its bound
// value's $n) can be referenced from several clauses; a handle of another
// query is copied. No operation retains this view after returning its cold
// asynchronous operation.
class db_expression final {
public:
    db_expression() noexcept = default;
    [[nodiscard]] bool empty() const noexcept {
        return owner_ == nullptr;
    }

private:
    friend class db_query;
    friend class detail::db_owned_expression;
    friend class detail::db_query_compiler;
    friend class detail::db_relation_plan;
    db_expression(const detail::db_query_storage* owner_value, std::size_t node_value) noexcept :
        owner_(owner_value),
        node_(node_value) {}
    const detail::db_query_storage* owner_{nullptr};
    std::size_t node_{0};
};

struct db_window_boundary final {
    db_frame_boundary kind_{db_frame_boundary::current_row};
    query_row_count offset_{};
};
struct db_window_frame_options final {
    db_window_frame kind_{db_window_frame::rows};
    db_window_boundary start_{db_frame_boundary::unbounded_preceding};
    db_window_boundary end_{db_frame_boundary::current_row};
};

namespace detail {

struct db_window_frame_spec final {
    db_window_frame_kind kind_{db_window_frame_kind::rows};
    db_window_boundary start_{db_frame_boundary::unbounded_preceding};
    db_window_boundary end_{db_frame_boundary::current_row};
};

template <typename t_type>
inline constexpr bool is_db_field_reference_v = false;

}  // namespace detail

class db_query;
class db_predicate;
class db_expr;
class db_tuple;
class pg_expr;
template <typename, fixed_string>
class db_field_reference;
template <typename, fixed_string>
class pg_field_reference;
struct db_order_term;
struct db_window_options;
struct db_case_branch;
struct db_selection;
struct db_assignment;

template <typename param_type>
concept db_scalar_operand = db_parameter<param_type> &&
    !std::same_as<std::remove_cvref_t<param_type>, db_expr> &&
    !std::same_as<std::remove_cvref_t<param_type>, db_predicate> &&
    !std::same_as<std::remove_cvref_t<param_type>, db_expression> &&
    !std::same_as<std::remove_cvref_t<param_type>, db_tuple> &&
    !detail::is_db_field_reference_v<std::remove_cvref_t<param_type>>;

template <typename expr_type>
concept db_expr_operand = std::same_as<std::remove_cvref_t<expr_type>, db_expr> ||
    std::same_as<std::remove_cvref_t<expr_type>, db_predicate> ||
    std::same_as<std::remove_cvref_t<expr_type>, db_expression> ||
    detail::is_db_field_reference_v<std::remove_cvref_t<expr_type>>;

namespace detail {

struct db_named_arg;
struct db_window_spec;

struct db_dialect_access;
struct db_selected_projection;
void append_db_expression(std::string& output, const db_expr& expression, db_driver driver);
db_selected_projection apply_projection(db_query& query, std::span<const db_selection> selection, std::string_view qualifier, bool returning, std::string_view root_table, const db_selected_projection* previous);
template <typename assigned_type, typename sink_type>
void append_lifecycle_assignments(std::string_view qualifier, std::string_view update_date, std::string_view version, assigned_type&& assigned, sink_type&& sink);
void select_entity_columns(db_query& query, const db_entity_runtime_meta& meta, std::string_view alias);

class db_owned_expression final {
public:
    enum class leaf_kind : std::uint8_t {
        empty,
        borrowed,
        null_value,
        default_,
        star,
        column,
        excluded,
        string_value,
        bytes_value,
        signed_value,
        unsigned_value,
        double_,
        bool_,
        tree,
    };

    db_owned_expression() noexcept;
    db_owned_expression(const db_owned_expression& other);
    db_owned_expression& operator=(const db_owned_expression& other);
    db_owned_expression(db_owned_expression&& other) noexcept;
    db_owned_expression& operator=(db_owned_expression&& other) noexcept;
    ~db_owned_expression();

    [[nodiscard]] bool empty() const noexcept {
        return kind_ == leaf_kind::empty;
    }
    [[nodiscard]] db_expression import_into(db_query& target, std::string_view table = {}, std::string_view alias = {}) const;

    [[nodiscard]] static db_owned_expression from_borrowed(db_expression expression, borrowed_text table = {}, bool aliased = false) noexcept;
    [[nodiscard]] static db_owned_expression clone_expression(db_expression expression, std::string_view table = {}, bool aliased = false);
    [[nodiscard]] static db_owned_expression make_null() noexcept;
    [[nodiscard]] static db_owned_expression make_default() noexcept;
    [[nodiscard]] static db_owned_expression make_star(std::string_view table = {});
    [[nodiscard]] static db_owned_expression make_column(std::string_view name, std::string_view table = {}, bool explicit_alias = false);
    [[nodiscard]] static db_owned_expression make_static_column(std::string_view name, std::string_view table, std::string_view alias);
    [[nodiscard]] static db_owned_expression make_excluded(std::string_view name);
    [[nodiscard]] static db_owned_expression make_static_excluded(std::string_view name) noexcept;
    [[nodiscard]] static db_owned_expression make_value(const db_value& value);
    [[nodiscard]] static db_owned_expression make_value(db_value&& value);
    [[nodiscard]] static db_owned_expression make_raw_sql(std::span<const std::string_view> parts, std::span<const db_expr> args);
    [[nodiscard]] static db_owned_expression make_call(std::string_view function, std::span<const db_expr> args);
    [[nodiscard]] static db_owned_expression make_named_call(std::string_view function, std::span<const db_expr> args, std::span<const db_named_arg> named);
    [[nodiscard]] static db_owned_expression make_coalesce(std::span<const db_expr> args);
    [[nodiscard]] static db_owned_expression make_null_if(const db_owned_expression& lhs, const db_owned_expression& rhs);
    [[nodiscard]] static db_owned_expression make_greatest(std::span<const db_expr> args);
    [[nodiscard]] static db_owned_expression make_least(std::span<const db_expr> args);
    [[nodiscard]] static db_owned_expression make_case_when(std::span<const db_case_branch> branches, const db_owned_expression& otherwise);
    [[nodiscard]] static db_owned_expression make_jsonb_set(const db_owned_expression& target, std::span<const std::string_view> path, const db_owned_expression& new_value, bool create_if_missing);
    [[nodiscard]] static db_owned_expression make_json_path_op(const db_owned_expression& target, db_binary_op op, std::span<const std::string_view> path);
    [[nodiscard]] static db_owned_expression make_aggregate(std::string_view function, std::span<const db_expr> args, bool distinct, std::span<const db_order_term> order);
    [[nodiscard]] static db_owned_expression make_count_star();
    [[nodiscard]] static db_owned_expression make_filter(const db_owned_expression& aggregate, const db_owned_expression& predicate);
    [[nodiscard]] static db_owned_expression make_over(const db_owned_expression& function, const db_window_spec& window);
    [[nodiscard]] static db_owned_expression make_within_group(const db_owned_expression& function, std::span<const db_order_term> order);
    [[nodiscard]] static db_owned_expression make_cast(const db_owned_expression& operand, const db_type_definition& type);
    [[nodiscard]] static db_owned_expression make_at_time_zone(const db_owned_expression& operand, const db_owned_expression& zone);
    [[nodiscard]] static db_owned_expression make_extract(db_extract_part part, const db_owned_expression& operand);
    [[nodiscard]] static db_owned_expression make_subscript(const db_owned_expression& array, const db_owned_expression& index);
    [[nodiscard]] static db_owned_expression make_collate(const db_owned_expression& operand, std::string_view collation);
    [[nodiscard]] static db_owned_expression make_binary(const db_owned_expression& lhs, db_binary_op op, const db_owned_expression& rhs);
    [[nodiscard]] static db_owned_expression make_binary(db_owned_expression&& lhs, db_binary_op op, const db_owned_expression& rhs);
    [[nodiscard]] static db_owned_expression make_unary(db_unary_operator op, const db_owned_expression& operand);
    [[nodiscard]] static db_owned_expression make_unary(db_unary_operator op, db_owned_expression&& operand);
    [[nodiscard]] static db_owned_expression make_between(const db_owned_expression& operand, const db_owned_expression& lower, const db_owned_expression& upper, bool negate);
    [[nodiscard]] static db_owned_expression make_tuple(std::span<const db_expr> elements);
    [[nodiscard]] static db_owned_expression make_list(std::span<const db_expr> elements);
    [[nodiscard]] static db_owned_expression make_array(std::span<const db_expr> elements);
    [[nodiscard]] static db_owned_expression make_any(const db_owned_expression& array);
    [[nodiscard]] static db_owned_expression make_all(const db_owned_expression& array);
    [[nodiscard]] static db_owned_expression make_subquery(const db_query& subquery);
    [[nodiscard]] static db_owned_expression make_in_list(const db_owned_expression& lhs, db_binary_op op, std::size_t count, const void* context, db_value (*element_at)(const void* context, std::size_t index));
    template <typename t_type>
    [[nodiscard]] static db_owned_expression make_in_list(const db_owned_expression& lhs, db_binary_op op, std::span<const t_type> values) {
        return make_in_list(lhs, op, values.size(), values.data(), [](const void* context, std::size_t index) -> db_value {
            return make_immediate_db_parameter(static_cast<const t_type*>(context)[index]);
        });
    }
    [[nodiscard]] static db_owned_expression make_in_expr_list(const db_owned_expression& lhs, db_binary_op op, std::span<const db_tuple> values);
    [[nodiscard]] static db_owned_expression make_in_subquery(const db_owned_expression& lhs, db_binary_op op, const db_query& subquery);
    [[nodiscard]] static db_owned_expression make_exists(const db_query& subquery);
    [[nodiscard]] static db_owned_expression make_array_op(const db_owned_expression& lhs, db_binary_op op, std::size_t count, const void* context, db_value (*element_at)(const void* context, std::size_t index), const db_type_definition& array_type);
    template <typename t_type>
    [[nodiscard]] static db_owned_expression make_array_op(const db_owned_expression& lhs, db_binary_op op, std::span<const t_type> values, const db_type_definition& array_type) {
        return make_array_op(lhs, op, values.size(), values.data(), [](const void* context, std::size_t index) -> db_value {
            return make_immediate_db_parameter(static_cast<const t_type*>(context)[index]);
        }, array_type);
    }

private:
    using tree_owner_type = std::unique_ptr<db_expr_tree>;

    [[nodiscard]] static tree_owner_type allocate_tree();
    [[nodiscard]] static db_owned_expression from_tree(tree_owner_type tree) noexcept;
    [[nodiscard]] static db_owned_expression make_variadic(db_node_kind kind, std::span<const db_expr> args, std::string_view function);
    [[nodiscard]] static db_owned_expression make_two_operand_node(db_node_kind kind, const db_owned_expression& lhs, const db_owned_expression& rhs);
    [[nodiscard]] static db_owned_expression make_elements(db_node_kind kind, std::span<const db_expr> elements);
    [[nodiscard]] static db_owned_expression make_operand(db_node_kind kind, const db_owned_expression& operand);
    [[nodiscard]] static db_owned_expression make_query_node(db_node_kind kind, const db_query& subquery);
    [[nodiscard]] std::size_t append_to_tree(db_expr_tree& target) const;
    leaf_kind kind_{leaf_kind::empty};
    bool aliased_{false};
    db_expression borrowed_{};
    std::string_view text_{};
    std::string_view table_{};
    union scalar_union {
        constexpr scalar_union() noexcept :
            signed_value_(0) {}
        std::int64_t signed_value_;
        std::uint64_t unsigned_value_;
        double double_value_;
        bool bool_value_;
    } scalar_{};
    std::string string_value_;
    tree_owner_type tree_;
};

}  // namespace detail

// An owning condition. Literal arguments are copied during construction, so a
// condition may outlive the strings used to build it. Moving leaves the source empty.
class db_predicate final {
public:
    db_predicate() noexcept = default;
    db_predicate(db_expression expression) noexcept :
        owned_(detail::db_owned_expression::from_borrowed(expression, {}, true)) {}
    db_predicate(const db_predicate&) = default;
    db_predicate& operator=(const db_predicate&) = default;
    db_predicate(db_predicate&&) noexcept = default;
    db_predicate& operator=(db_predicate&&) noexcept = default;

    [[nodiscard]] static db_predicate clone_expression(db_expression expression) {
        return db_predicate(detail::db_owned_expression::clone_expression(expression));
    }
    [[nodiscard]] static db_predicate exists(const db_query& subquery) {
        return db_predicate(detail::db_owned_expression::make_exists(subquery));
    }
    [[nodiscard]] static db_predicate not_exists(const db_query& subquery) {
        return !exists(subquery);
    }
    [[nodiscard]] bool empty() const noexcept {
        return owned_.empty();
    }
    [[nodiscard]] db_expression expression(db_query& query, std::string_view table = {}, std::string_view alias = {}) const {
        return owned_.empty() ? db_expression{} : owned_.import_into(query, table, alias);
    }
    db_predicate& and_where(const db_predicate& other) & RUVIA_LIFETIMEBOUND {
        if (other.empty()) {
            throw std::invalid_argument("cannot combine empty database conditions");
        }
        if (empty()) {
            owned_ = other.owned_;
        } else {
            owned_ = detail::db_owned_expression::make_binary(std::move(owned_), detail::db_binary_op::and_, other.owned_);
        }
        return *this;
    }
    db_predicate&& and_where(const db_predicate& other) && RUVIA_LIFETIMEBOUND {
        return std::move(and_where(other));
    }
    db_predicate& or_where(const db_predicate& other) & RUVIA_LIFETIMEBOUND {
        if (other.empty()) {
            throw std::invalid_argument("cannot combine empty database conditions");
        }
        if (empty()) {
            owned_ = other.owned_;
        } else {
            owned_ = detail::db_owned_expression::make_binary(std::move(owned_), detail::db_binary_op::or_, other.owned_);
        }
        return *this;
    }
    db_predicate&& or_where(const db_predicate& other) && RUVIA_LIFETIMEBOUND {
        return std::move(or_where(other));
    }
    friend db_predicate operator&&(db_predicate left, const db_predicate& right) {
        return combine(std::move(left), detail::db_binary_op::and_, right);
    }
    friend db_predicate operator||(db_predicate left, const db_predicate& right) {
        return combine(std::move(left), detail::db_binary_op::or_, right);
    }
    friend db_predicate operator!(db_predicate value) {
        if (value.empty()) {
            throw std::invalid_argument("cannot negate an empty database condition");
        }
        return db_predicate(detail::db_owned_expression::make_unary(db_unary_operator::not_, std::move(value.owned_)));
    }

private:
    friend class db_expr;
    friend class pg_expr;
    friend class db_tuple;
    friend struct detail::db_dialect_access;
    template <typename, fixed_string>
    friend class db_field_reference;
    template <typename, fixed_string>
    friend class pg_field_reference;
    friend db_predicate operator==(const db_expr& lhs, const db_expr& rhs);
    friend db_predicate operator!=(const db_expr& lhs, const db_expr& rhs);
    friend db_predicate operator<(const db_expr& lhs, const db_expr& rhs);
    friend db_predicate operator<=(const db_expr& lhs, const db_expr& rhs);
    friend db_predicate operator>(const db_expr& lhs, const db_expr& rhs);
    friend db_predicate operator>=(const db_expr& lhs, const db_expr& rhs);

    db_predicate(detail::db_owned_expression owned) noexcept :
        owned_(std::move(owned)) {}

    static db_predicate combine(db_predicate left, detail::db_binary_op op, const db_predicate& right) {
        if (left.empty() || right.empty()) {
            throw std::invalid_argument("cannot combine empty database conditions");
        }
        return db_predicate(detail::db_owned_expression::make_binary(std::move(left.owned_), op, right.owned_));
    }
    detail::db_owned_expression owned_{};
};

// The one expression factory family, for direct queries, ORM builders and
// schema operations alike. Literal arguments and nested queries are copied
// during construction, so an expression may outlive the values used to build
// it. Entry points import it into their query; bind one with expression(query)
// to reuse its node there.
class db_expr final {
public:
    db_expr() noexcept = default;
    db_expr(db_expression expression, borrowed_text table = {}, db_qualifier_binding binding = db_qualifier_binding::remappable) noexcept :
        owned_(detail::db_owned_expression::from_borrowed(expression, table, binding == db_qualifier_binding::explicit_alias)) {}
    db_expr(const db_predicate& predicate) :
        owned_(predicate.owned_) {}
    db_expr(db_predicate&& predicate) noexcept :
        owned_(std::move(predicate.owned_)) {}

    [[nodiscard]] static db_expr clone_expression(db_expression expression, std::string_view table = {}, db_qualifier_binding binding = db_qualifier_binding::remappable) {
        return db_expr(detail::db_owned_expression::clone_expression(expression, table, binding == db_qualifier_binding::explicit_alias));
    }
    // Compiled for PostgreSQL, a bound value is untyped wherever the SQL
    // around it gives it a type: the other operand, the target column, the
    // selected function or operator overload, a Boolean context (AND/OR/NOT,
    // IS TRUE...), an explicit cast(). Where PostgreSQL cannot type it
    // ("any"/polymorphic arguments such as json_build_object, concat or
    // array_agg; arithmetic with two bound operands; unary minus or ~;
    // IS [NOT] NULL; GREATEST and friends over bound values only) it carries
    // its C++ category: signed integers $n::int8, unsigned integers
    // $n::numeric (the full uint64 range), doubles ::float8, booleans ::bool,
    // text ::text. Integers in int4-only built-in arguments (left(),
    // round(x, n), jsonb -> n) render as $n::int4.
    template <db_parameter v_type>
    [[nodiscard]] static db_expr value(v_type&& val) {
        return db_expr(detail::db_owned_expression::make_value(detail::make_immediate_db_parameter(std::forward<v_type>(val))));
    }
    [[nodiscard]] static db_expr null() noexcept {
        return db_expr(detail::db_owned_expression::make_null());
    }
    [[nodiscard]] static db_expr default_value() noexcept {
        return db_expr(detail::db_owned_expression::make_default());
    }
    [[nodiscard]] static db_expr star(std::string_view table = {}) {
        return db_expr(detail::db_owned_expression::make_star(table));
    }
    [[nodiscard]] static db_expr column(std::string_view name) {
        return db_expr(detail::db_owned_expression::make_column(name));
    }
    [[nodiscard]] static db_expr table_column(std::string_view table, std::string_view name) {
        return db_expr(detail::db_owned_expression::make_column(name, table));
    }
    [[nodiscard]] static db_expr excluded(std::string_view name) {
        return db_expr(detail::db_owned_expression::make_excluded(name));
    }
    // Trusted SQL syntax interleaved with expression arguments. Values belong in
    // value() arguments, never in the syntax strings. parts.size() == args.size()+1.
    [[nodiscard]] static db_expr raw_sql(std::string_view expression) {
        return raw_sql(std::span<const std::string_view>(&expression, 1), {});
    }
    [[nodiscard]] static db_expr raw_sql(argument_list<std::string_view> parts, argument_list<db_expr> args) {
        return db_expr(detail::db_owned_expression::make_raw_sql(parts.span(), args.span()));
    }
    [[nodiscard]] static db_expr now() {
        return call("now");
    }
    // PostgreSQL quotes function identifiers and rejects unqualified COALESCE, NULLIF, GREATEST and LEAST
    // (case-insensitively) during SQL rendering. Use coalesce(), null_if(), greatest() and least() instead.
    [[nodiscard]] static inline db_expr call(std::string_view function, argument_list<db_expr> args = {});
    [[nodiscard]] static db_expr binary(const db_expr& lhs, db_binary_operator op, const db_expr& rhs) {
        return db_expr(detail::db_owned_expression::make_binary(lhs.owned_, detail::to_binary_op(op), rhs.owned_));
    }
    [[nodiscard]] static db_expr unary(db_unary_operator op, const db_expr& operand) {
        return db_expr(detail::db_owned_expression::make_unary(op, operand.owned_));
    }
    // A parenthesized expression list, the right operand of IN / NOT IN.
    [[nodiscard]] static db_expr list(argument_list<db_expr> elements) {
        return db_expr(detail::db_owned_expression::make_list(elements.span()));
    }
    // A scalar or IN subquery; the query is copied. EXISTS is db_predicate::exists.
    [[nodiscard]] static db_expr subquery(const db_query& query) {
        return db_expr(detail::db_owned_expression::make_subquery(query));
    }
    [[nodiscard]] static db_expr coalesce(argument_list<db_expr> args) {
        return db_expr(detail::db_owned_expression::make_coalesce(args.span()));
    }
    [[nodiscard]] static db_expr null_if(const db_expr& lhs, const db_expr& rhs) {
        return db_expr(detail::db_owned_expression::make_null_if(lhs.owned_, rhs.owned_));
    }
    [[nodiscard]] static db_expr greatest(argument_list<db_expr> args) {
        return db_expr(detail::db_owned_expression::make_greatest(args.span()));
    }
    [[nodiscard]] static db_expr least(argument_list<db_expr> args) {
        return db_expr(detail::db_owned_expression::make_least(args.span()));
    }
    [[nodiscard]] static inline db_expr case_when(argument_list<db_case_branch> branches, const db_expr& otherwise = {});

    [[nodiscard]] static inline db_expr aggregate(std::string_view function, argument_list<db_expr> args, db_set_quantifier quantifier = db_set_quantifier::all);
    [[nodiscard]] static db_expr count() {
        return db_expr(detail::db_owned_expression::make_count_star());
    }
    [[nodiscard]] static inline db_expr count(const db_expr& arg, db_set_quantifier quantifier = db_set_quantifier::all);
    [[nodiscard]] static inline db_expr sum(const db_expr& arg, db_set_quantifier quantifier = db_set_quantifier::all);
    [[nodiscard]] static inline db_expr(min)(const db_expr& arg);
    [[nodiscard]] static inline db_expr(max)(const db_expr& arg);
    [[nodiscard]] static inline db_expr avg(const db_expr& arg, db_set_quantifier quantifier = db_set_quantifier::all);

    [[nodiscard]] bool empty() const noexcept {
        return owned_.empty();
    }
    [[nodiscard]] db_expression expression(db_query& target, std::string_view table = {}, std::string_view alias = {}) const {
        if (owned_.empty()) {
            throw std::invalid_argument("cannot evaluate an empty database expression");
        }
        return owned_.import_into(target, table, alias);
    }
    [[nodiscard]] inline db_selection as(borrowed_text alias_name) const;

    [[nodiscard]] db_expr cast(const db_type_definition& type) const {
        return db_expr(detail::db_owned_expression::make_cast(owned_, type));
    }
    [[nodiscard]] db_expr cast(db_data_type type) const {
        return cast(db_type_definition{.data_type_ = type});
    }
    [[nodiscard]] db_expr extract(db_date_part part) const {
        return db_expr(detail::db_owned_expression::make_extract(detail::to_extract_part(part), owned_));
    }
    [[nodiscard]] db_expr collate(std::string_view collation) const {
        return db_expr(detail::db_owned_expression::make_collate(owned_, collation));
    }
    [[nodiscard]] db_expr concat(const db_expr& rhs) const {
        return binary_op(detail::db_binary_op::concat, rhs);
    }
    [[nodiscard]] db_expr concat(std::string_view rhs) const {
        return binary_op(detail::db_binary_op::concat, value(rhs));
    }
    [[nodiscard]] inline db_expr over(const db_window_options& window) const;
    [[nodiscard]] inline db_order_term asc(db_nulls_order nulls = db_nulls_order::default_) const;
    [[nodiscard]] inline db_order_term desc(db_nulls_order nulls = db_nulls_order::default_) const;

    [[nodiscard]] db_expr operator-() const {
        return unary_expr(db_unary_operator::negate);
    }
    [[nodiscard]] db_expr operator~() const {
        return unary_expr(db_unary_operator::bit_not);
    }
    [[nodiscard]] db_predicate is_distinct_from(const db_expr& rhs) const {
        return compare_expr(detail::db_binary_op::is_distinct_from, rhs);
    }
    [[nodiscard]] db_predicate is_not_distinct_from(const db_expr& rhs) const {
        return compare_expr(detail::db_binary_op::is_not_distinct_from, rhs);
    }
    template <db_parameter v_type>
    [[nodiscard]] db_predicate is_distinct_from(v_type&& rhs) const {
        return compare_expr(detail::db_binary_op::is_distinct_from, value(std::forward<v_type>(rhs)));
    }
    template <db_parameter v_type>
    [[nodiscard]] db_predicate is_not_distinct_from(v_type&& rhs) const {
        return compare_expr(detail::db_binary_op::is_not_distinct_from, value(std::forward<v_type>(rhs)));
    }
    [[nodiscard]] db_predicate is_null() const {
        return unary_predicate(db_unary_operator::is_null);
    }
    [[nodiscard]] db_predicate is_not_null() const {
        return unary_predicate(db_unary_operator::is_not_null);
    }
    [[nodiscard]] db_predicate is_true() const {
        return unary_predicate(db_unary_operator::is_true);
    }
    [[nodiscard]] db_predicate is_false() const {
        return unary_predicate(db_unary_operator::is_false);
    }
    [[nodiscard]] db_predicate is_not_true() const {
        return unary_predicate(db_unary_operator::is_not_true);
    }
    [[nodiscard]] db_predicate is_not_false() const {
        return unary_predicate(db_unary_operator::is_not_false);
    }
    [[nodiscard]] db_predicate like(std::string_view pattern) const {
        return compare_expr(detail::db_binary_op::like, value(pattern));
    }
    [[nodiscard]] db_predicate not_like(std::string_view pattern) const {
        return compare_expr(detail::db_binary_op::not_like, value(pattern));
    }
    template <db_parameter lower_type, db_parameter upper_type>
    [[nodiscard]] db_predicate between(lower_type&& lower, upper_type&& upper) const {
        return between(value(std::forward<lower_type>(lower)), value(std::forward<upper_type>(upper)));
    }
    template <db_parameter lower_type, db_parameter upper_type>
    [[nodiscard]] db_predicate not_between(lower_type&& lower, upper_type&& upper) const {
        return not_between(value(std::forward<lower_type>(lower)), value(std::forward<upper_type>(upper)));
    }
    [[nodiscard]] db_predicate between(const db_expr& lower, const db_expr& upper) const {
        return db_predicate(detail::db_owned_expression::make_between(owned_, lower.owned_, upper.owned_, false));
    }
    [[nodiscard]] db_predicate not_between(const db_expr& lower, const db_expr& upper) const {
        return db_predicate(detail::db_owned_expression::make_between(owned_, lower.owned_, upper.owned_, true));
    }

private:
    friend class detail::db_owned_expression;
    friend struct detail::db_dialect_access;
    friend class db_query;
    friend class pg_expr;
    friend class db_tuple;
    template <typename, fixed_string>
    friend class db_field_reference;
    template <typename, fixed_string>
    friend class pg_field_reference;
    friend void detail::append_db_expression(std::string& output, const db_expr& expression, db_driver driver);
    friend detail::db_selected_projection detail::apply_projection(db_query& query, std::span<const db_selection> selection, std::string_view qualifier, bool returning, std::string_view root_table, const detail::db_selected_projection* previous);
    template <typename assigned_type, typename sink_type>
    friend void detail::append_lifecycle_assignments(std::string_view qualifier, std::string_view update_date, std::string_view version, assigned_type&& assigned, sink_type&& sink);
    friend void detail::select_entity_columns(db_query& query, const detail::db_entity_runtime_meta& meta, std::string_view alias);
    friend db_expr operator+(const db_expr& lhs, const db_expr& rhs);
    friend db_expr operator-(const db_expr& lhs, const db_expr& rhs);
    friend db_expr operator*(const db_expr& lhs, const db_expr& rhs);
    friend db_expr operator/(const db_expr& lhs, const db_expr& rhs);
    friend db_expr operator%(const db_expr& lhs, const db_expr& rhs);
    friend db_expr operator&(const db_expr& lhs, const db_expr& rhs);
    friend db_expr operator|(const db_expr& lhs, const db_expr& rhs);
    friend db_expr operator^(const db_expr& lhs, const db_expr& rhs);
    friend db_predicate operator==(const db_expr& lhs, const db_expr& rhs);
    friend db_predicate operator!=(const db_expr& lhs, const db_expr& rhs);
    friend db_predicate operator<(const db_expr& lhs, const db_expr& rhs);
    friend db_predicate operator<=(const db_expr& lhs, const db_expr& rhs);
    friend db_predicate operator>(const db_expr& lhs, const db_expr& rhs);
    friend db_predicate operator>=(const db_expr& lhs, const db_expr& rhs);

    db_expr(detail::db_owned_expression owned) noexcept :
        owned_(std::move(owned)) {}

    [[nodiscard]] const detail::db_owned_expression& owned() const& noexcept RUVIA_LIFETIMEBOUND {
        return owned_;
    }
    const detail::db_owned_expression& owned() const&& = delete;
    [[nodiscard]] detail::db_owned_expression&& owned() && noexcept {
        return std::move(owned_);
    }

    [[nodiscard]] db_expr binary_op(detail::db_binary_op op, const db_expr& rhs) const {
        return db_expr(detail::db_owned_expression::make_binary(owned_, op, rhs.owned_));
    }
    [[nodiscard]] db_expr unary_expr(db_unary_operator op) const {
        return db_expr(detail::db_owned_expression::make_unary(op, owned_));
    }
    [[nodiscard]] db_expr apply_json_path(detail::db_binary_op op, std::span<const std::string_view> path) const {
        return db_expr(detail::db_owned_expression::make_json_path_op(owned_, op, path));
    }
    [[nodiscard]] db_predicate compare_expr(detail::db_binary_op op, const db_expr& rhs) const {
        return db_predicate(detail::db_owned_expression::make_binary(owned_, op, rhs.owned_));
    }
    [[nodiscard]] db_predicate unary_predicate(db_unary_operator op) const {
        return db_predicate(detail::db_owned_expression::make_unary(op, owned_));
    }

    detail::db_owned_expression owned_;
};

namespace detail {

[[nodiscard]] inline const db_expr& as_db_expr(const db_expr& value) noexcept {
    return value;
}

template <typename expr_type>
    requires(!std::same_as<std::remove_cvref_t<expr_type>, db_expr> && ::ruvia::db_expr_operand<expr_type>)
[[nodiscard]] db_expr as_db_expr(const expr_type& value) {
    if constexpr (is_db_field_reference_v<std::remove_cvref_t<expr_type>>) {
        return value.to_expr();
    } else {
        return db_expr(value);
    }
}

}  // namespace detail

[[nodiscard]] inline db_expr operator+(const db_expr& lhs, const db_expr& rhs) {
    return db_expr(detail::db_owned_expression::make_binary(lhs.owned(), detail::db_binary_op::add, rhs.owned()));
}
[[nodiscard]] inline db_expr operator-(const db_expr& lhs, const db_expr& rhs) {
    return db_expr(detail::db_owned_expression::make_binary(lhs.owned(), detail::db_binary_op::subtract, rhs.owned()));
}
[[nodiscard]] inline db_expr operator*(const db_expr& lhs, const db_expr& rhs) {
    return db_expr(detail::db_owned_expression::make_binary(lhs.owned(), detail::db_binary_op::multiply, rhs.owned()));
}
[[nodiscard]] inline db_expr operator/(const db_expr& lhs, const db_expr& rhs) {
    return db_expr(detail::db_owned_expression::make_binary(lhs.owned(), detail::db_binary_op::divide, rhs.owned()));
}
[[nodiscard]] inline db_expr operator%(const db_expr& lhs, const db_expr& rhs) {
    return db_expr(detail::db_owned_expression::make_binary(lhs.owned(), detail::db_binary_op::modulo, rhs.owned()));
}
[[nodiscard]] inline db_expr operator&(const db_expr& lhs, const db_expr& rhs) {
    return db_expr(detail::db_owned_expression::make_binary(lhs.owned(), detail::db_binary_op::bit_and, rhs.owned()));
}
[[nodiscard]] inline db_expr operator|(const db_expr& lhs, const db_expr& rhs) {
    return db_expr(detail::db_owned_expression::make_binary(lhs.owned(), detail::db_binary_op::bit_or, rhs.owned()));
}
[[nodiscard]] inline db_expr operator^(const db_expr& lhs, const db_expr& rhs) {
    return db_expr(detail::db_owned_expression::make_binary(lhs.owned(), detail::db_binary_op::bit_xor, rhs.owned()));
}
template <db_expr_operand expr_type, db_scalar_operand v_type>
[[nodiscard]] db_expr operator+(const expr_type& lhs, v_type&& rhs) {
    return detail::as_db_expr(lhs) + db_expr::value(std::forward<v_type>(rhs));
}
template <db_scalar_operand v_type, db_expr_operand expr_type>
[[nodiscard]] db_expr operator+(v_type&& lhs, const expr_type& rhs) {
    return db_expr::value(std::forward<v_type>(lhs)) + detail::as_db_expr(rhs);
}
template <db_expr_operand expr_type, db_scalar_operand v_type>
[[nodiscard]] db_expr operator-(const expr_type& lhs, v_type&& rhs) {
    return detail::as_db_expr(lhs) - db_expr::value(std::forward<v_type>(rhs));
}
template <db_scalar_operand v_type, db_expr_operand expr_type>
[[nodiscard]] db_expr operator-(v_type&& lhs, const expr_type& rhs) {
    return db_expr::value(std::forward<v_type>(lhs)) - detail::as_db_expr(rhs);
}
template <db_expr_operand expr_type, db_scalar_operand v_type>
[[nodiscard]] db_expr operator*(const expr_type& lhs, v_type&& rhs) {
    return detail::as_db_expr(lhs) * db_expr::value(std::forward<v_type>(rhs));
}
template <db_scalar_operand v_type, db_expr_operand expr_type>
[[nodiscard]] db_expr operator*(v_type&& lhs, const expr_type& rhs) {
    return db_expr::value(std::forward<v_type>(lhs)) * detail::as_db_expr(rhs);
}
template <db_expr_operand expr_type, db_scalar_operand v_type>
[[nodiscard]] db_expr operator/(const expr_type& lhs, v_type&& rhs) {
    return detail::as_db_expr(lhs) / db_expr::value(std::forward<v_type>(rhs));
}
template <db_scalar_operand v_type, db_expr_operand expr_type>
[[nodiscard]] db_expr operator/(v_type&& lhs, const expr_type& rhs) {
    return db_expr::value(std::forward<v_type>(lhs)) / detail::as_db_expr(rhs);
}
template <db_expr_operand expr_type, db_scalar_operand v_type>
[[nodiscard]] db_expr operator%(const expr_type& lhs, v_type&& rhs) {
    return detail::as_db_expr(lhs) % db_expr::value(std::forward<v_type>(rhs));
}
template <db_scalar_operand v_type, db_expr_operand expr_type>
[[nodiscard]] db_expr operator%(v_type&& lhs, const expr_type& rhs) {
    return db_expr::value(std::forward<v_type>(lhs)) % detail::as_db_expr(rhs);
}
template <db_expr_operand expr_type, db_scalar_operand v_type>
[[nodiscard]] db_expr operator&(const expr_type& lhs, v_type&& rhs) {
    return detail::as_db_expr(lhs) & db_expr::value(std::forward<v_type>(rhs));
}
template <db_scalar_operand v_type, db_expr_operand expr_type>
[[nodiscard]] db_expr operator&(v_type&& lhs, const expr_type& rhs) {
    return db_expr::value(std::forward<v_type>(lhs)) & detail::as_db_expr(rhs);
}
template <db_expr_operand expr_type, db_scalar_operand v_type>
[[nodiscard]] db_expr operator|(const expr_type& lhs, v_type&& rhs) {
    return detail::as_db_expr(lhs) | db_expr::value(std::forward<v_type>(rhs));
}
template <db_scalar_operand v_type, db_expr_operand expr_type>
[[nodiscard]] db_expr operator|(v_type&& lhs, const expr_type& rhs) {
    return db_expr::value(std::forward<v_type>(lhs)) | detail::as_db_expr(rhs);
}
template <db_expr_operand expr_type, db_scalar_operand v_type>
[[nodiscard]] db_expr operator^(const expr_type& lhs, v_type&& rhs) {
    return detail::as_db_expr(lhs) ^ db_expr::value(std::forward<v_type>(rhs));
}
template <db_scalar_operand v_type, db_expr_operand expr_type>
[[nodiscard]] db_expr operator^(v_type&& lhs, const expr_type& rhs) {
    return db_expr::value(std::forward<v_type>(lhs)) ^ detail::as_db_expr(rhs);
}
[[nodiscard]] inline db_predicate operator==(const db_expr& lhs, const db_expr& rhs) {
    return db_predicate(detail::db_owned_expression::make_binary(lhs.owned(), detail::db_binary_op::equal, rhs.owned()));
}
[[nodiscard]] inline db_predicate operator!=(const db_expr& lhs, const db_expr& rhs) {
    return db_predicate(detail::db_owned_expression::make_binary(lhs.owned(), detail::db_binary_op::not_equal, rhs.owned()));
}
[[nodiscard]] inline db_predicate operator<(const db_expr& lhs, const db_expr& rhs) {
    return db_predicate(detail::db_owned_expression::make_binary(lhs.owned(), detail::db_binary_op::less, rhs.owned()));
}
[[nodiscard]] inline db_predicate operator<=(const db_expr& lhs, const db_expr& rhs) {
    return db_predicate(detail::db_owned_expression::make_binary(lhs.owned(), detail::db_binary_op::less_equal, rhs.owned()));
}
[[nodiscard]] inline db_predicate operator>(const db_expr& lhs, const db_expr& rhs) {
    return db_predicate(detail::db_owned_expression::make_binary(lhs.owned(), detail::db_binary_op::greater, rhs.owned()));
}
[[nodiscard]] inline db_predicate operator>=(const db_expr& lhs, const db_expr& rhs) {
    return db_predicate(detail::db_owned_expression::make_binary(lhs.owned(), detail::db_binary_op::greater_equal, rhs.owned()));
}
template <db_expr_operand expr_type, db_scalar_operand v_type>
[[nodiscard]] db_predicate operator==(const expr_type& lhs, v_type&& rhs) {
    return detail::as_db_expr(lhs) == db_expr::value(std::forward<v_type>(rhs));
}
template <db_scalar_operand v_type, db_expr_operand expr_type>
[[nodiscard]] db_predicate operator==(v_type&& lhs, const expr_type& rhs) {
    return db_expr::value(std::forward<v_type>(lhs)) == detail::as_db_expr(rhs);
}
template <db_expr_operand expr_type, db_scalar_operand v_type>
[[nodiscard]] db_predicate operator!=(const expr_type& lhs, v_type&& rhs) {
    return detail::as_db_expr(lhs) != db_expr::value(std::forward<v_type>(rhs));
}
template <db_scalar_operand v_type, db_expr_operand expr_type>
[[nodiscard]] db_predicate operator!=(v_type&& lhs, const expr_type& rhs) {
    return db_expr::value(std::forward<v_type>(lhs)) != detail::as_db_expr(rhs);
}
template <db_expr_operand expr_type, db_scalar_operand v_type>
[[nodiscard]] db_predicate operator<(const expr_type& lhs, v_type&& rhs) {
    return detail::as_db_expr(lhs) < db_expr::value(std::forward<v_type>(rhs));
}
template <db_scalar_operand v_type, db_expr_operand expr_type>
[[nodiscard]] db_predicate operator<(v_type&& lhs, const expr_type& rhs) {
    return db_expr::value(std::forward<v_type>(lhs)) < detail::as_db_expr(rhs);
}
template <db_expr_operand expr_type, db_scalar_operand v_type>
[[nodiscard]] db_predicate operator<=(const expr_type& lhs, v_type&& rhs) {
    return detail::as_db_expr(lhs) <= db_expr::value(std::forward<v_type>(rhs));
}
template <db_scalar_operand v_type, db_expr_operand expr_type>
[[nodiscard]] db_predicate operator<=(v_type&& lhs, const expr_type& rhs) {
    return db_expr::value(std::forward<v_type>(lhs)) <= detail::as_db_expr(rhs);
}
template <db_expr_operand expr_type, db_scalar_operand v_type>
[[nodiscard]] db_predicate operator>(const expr_type& lhs, v_type&& rhs) {
    return detail::as_db_expr(lhs) > db_expr::value(std::forward<v_type>(rhs));
}
template <db_scalar_operand v_type, db_expr_operand expr_type>
[[nodiscard]] db_predicate operator>(v_type&& lhs, const expr_type& rhs) {
    return db_expr::value(std::forward<v_type>(lhs)) > detail::as_db_expr(rhs);
}
template <db_expr_operand expr_type, db_scalar_operand v_type>
[[nodiscard]] db_predicate operator>=(const expr_type& lhs, v_type&& rhs) {
    return detail::as_db_expr(lhs) >= db_expr::value(std::forward<v_type>(rhs));
}
template <db_scalar_operand v_type, db_expr_operand expr_type>
[[nodiscard]] db_predicate operator>=(v_type&& lhs, const expr_type& rhs) {
    return db_expr::value(std::forward<v_type>(lhs)) >= detail::as_db_expr(rhs);
}

struct db_order_term final {
    db_expr expression_{};
    order_direction direction_{order_direction::asc};
    db_nulls_order nulls_{db_nulls_order::default_};
};
// span 及元素中的文本均为借用；over 调用入口同步复制或导入。
// 独立保存 options 时，数组及文本 owner 必须存活到入口消费完成。
struct db_window_options final {
    borrowed_span<db_expr> partition_by_{};
    borrowed_span<db_order_term> order_by_{};
    std::optional<db_window_frame_options> frame_{};
};
struct db_case_branch final {
    db_expr when_{};
    db_expr then_{};
};

// One projection item of SELECT / RETURNING, shared by db_query and the ORM.
// A bare name selects that column; an expression with a name renders
// `expression AS name`. db_query also accepts an unnamed expression; ORM
// projections require a name to map the result field.
struct db_selection final {
    borrowed_text column_{};
    db_expr expression_{};

    db_selection() noexcept = default;
    db_selection(const char* column) noexcept :
        column_(column) {}
    db_selection(std::string_view column) noexcept :
        column_(column) {}
    template <typename traits_type, typename allocator_type>
    db_selection(std::basic_string<char, traits_type, allocator_type>&&) = delete;
    template <typename traits_type, typename allocator_type>
    db_selection(const std::basic_string<char, traits_type, allocator_type>&&) = delete;
    db_selection(borrowed_text column, db_expr expression) noexcept :
        column_(column),
        expression_(std::move(expression)) {}
    db_selection(db_expr expression) noexcept :
        expression_(std::move(expression)) {}
    // A real SQL wildcard, not a named field. Its qualifier is owned.
    [[nodiscard]] static db_selection star(std::string_view table = {}) {
        db_selection result;
        result.expression_ = db_expr::star(table);
        result.wildcard_ = true;
        return result;
    }
    [[nodiscard]] bool is_wildcard() const noexcept {
        return wildcard_;
    }
    [[nodiscard]] bool has_expression() const noexcept {
        return !expression_.empty();
    }
    [[nodiscard]] db_expression expression(db_query& target, std::string_view table = {}, std::string_view alias = {}) const {
        return expression_.empty() ? db_expression{} : expression_.expression(target, table, alias);
    }

private:
    bool wildcard_{false};
};

struct db_assignment final {
    borrowed_text column_{};
    db_expr value_{};

    [[nodiscard]] bool empty() const noexcept {
        return value_.empty();
    }
    [[nodiscard]] db_expression expression(db_query& target, std::string_view table = {}, std::string_view alias = {}) const {
        return value_.empty() ? db_expression{} : value_.expression(target, table, alias);
    }
};

namespace detail {

struct db_named_arg final {
    borrowed_text name_{};
    db_expr value_{};
};

struct db_window_spec final {
    borrowed_span<db_expr> partition_by_{};
    borrowed_span<db_order_term> order_by_{};
    std::optional<db_window_frame_spec> frame_{};
};

}  // namespace detail

inline db_expr db_expr::call(std::string_view function, argument_list<db_expr> args) {
    return db_expr(detail::db_owned_expression::make_call(function, args.span()));
}

inline db_expr db_expr::case_when(argument_list<db_case_branch> branches, const db_expr& otherwise) {
    return db_expr(detail::db_owned_expression::make_case_when(branches.span(), otherwise.owned_));
}
inline db_expr db_expr::aggregate(std::string_view function, argument_list<db_expr> args, db_set_quantifier quantifier) {
    return db_expr(detail::db_owned_expression::make_aggregate(function, args.span(), quantifier == db_set_quantifier::distinct, {}));
}
inline db_expr db_expr::count(const db_expr& arg, db_set_quantifier quantifier) {
    return aggregate("count", std::span<const db_expr>(&arg, 1), quantifier);
}
inline db_expr db_expr::sum(const db_expr& arg, db_set_quantifier quantifier) {
    return aggregate("sum", std::span<const db_expr>(&arg, 1), quantifier);
}
inline db_expr(db_expr::min)(const db_expr& arg) {
    return aggregate("min", std::span<const db_expr>(&arg, 1));
}
inline db_expr(db_expr::max)(const db_expr& arg) {
    return aggregate("max", std::span<const db_expr>(&arg, 1));
}
inline db_expr db_expr::avg(const db_expr& arg, db_set_quantifier quantifier) {
    return aggregate("avg", std::span<const db_expr>(&arg, 1), quantifier);
}
inline db_selection db_expr::as(borrowed_text alias_name) const {
    return db_selection(alias_name, *this);
}
inline db_expr db_expr::over(const db_window_options& window) const {
    std::optional<detail::db_window_frame_spec> frame;
    if (window.frame_) {
        frame.emplace(detail::db_window_frame_spec{detail::to_window_frame_kind(window.frame_->kind_), window.frame_->start_, window.frame_->end_});
    }
    return db_expr(detail::db_owned_expression::make_over(owned_, detail::db_window_spec{window.partition_by_, window.order_by_, frame}));
}
inline db_order_term db_expr::asc(db_nulls_order nulls) const {
    return db_order_term{*this, order_direction::asc, nulls};
}
inline db_order_term db_expr::desc(db_nulls_order nulls) const {
    return db_order_term{*this, order_direction::desc, nulls};
}

class db_tuple final {
public:
    db_tuple(std::span<const db_expr> elements) :
        owned_(detail::db_owned_expression::make_tuple(elements)) {}
    db_tuple(std::initializer_list<db_expr> elements) :
        db_tuple(std::span<const db_expr>(elements.begin(), elements.size())) {}

    [[nodiscard]] operator db_expr() const {
        return db_expr(owned_);
    }

    [[nodiscard]] db_predicate operator==(const db_tuple& rhs) const {
        return compare(detail::db_binary_op::equal, rhs);
    }
    [[nodiscard]] db_predicate operator!=(const db_tuple& rhs) const {
        return compare(detail::db_binary_op::not_equal, rhs);
    }
    [[nodiscard]] db_predicate operator<(const db_tuple& rhs) const {
        return compare(detail::db_binary_op::less, rhs);
    }
    [[nodiscard]] db_predicate operator<=(const db_tuple& rhs) const {
        return compare(detail::db_binary_op::less_equal, rhs);
    }
    [[nodiscard]] db_predicate operator>(const db_tuple& rhs) const {
        return compare(detail::db_binary_op::greater, rhs);
    }
    [[nodiscard]] db_predicate operator>=(const db_tuple& rhs) const {
        return compare(detail::db_binary_op::greater_equal, rhs);
    }
    [[nodiscard]] db_predicate is_distinct_from(const db_tuple& rhs) const {
        return compare(detail::db_binary_op::is_distinct_from, rhs);
    }
    [[nodiscard]] db_predicate is_not_distinct_from(const db_tuple& rhs) const {
        return compare(detail::db_binary_op::is_not_distinct_from, rhs);
    }
    [[nodiscard]] db_predicate in(argument_list<db_tuple> rows) const {
        return compare_list(detail::db_binary_op::in, rows.span());
    }
    [[nodiscard]] db_predicate not_in(argument_list<db_tuple> rows) const {
        return compare_list(detail::db_binary_op::not_in, rows.span());
    }

private:
    friend class detail::db_owned_expression;

    [[nodiscard]] db_predicate compare(detail::db_binary_op op, const db_tuple& rhs) const {
        return db_predicate(detail::db_owned_expression::make_binary(owned_, op, rhs.owned_));
    }
    [[nodiscard]] db_predicate compare_list(detail::db_binary_op op, std::span<const db_tuple> rows) const {
        return db_predicate(detail::db_owned_expression::make_in_expr_list(owned_, op, rows));
    }
    detail::db_owned_expression owned_{};
};

}  // namespace ruvia

#endif  // RUVIA_ENABLE_DATABASE
