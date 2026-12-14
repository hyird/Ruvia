#pragma once

#ifdef RUVIA_ENABLE_DATABASE

#include <chrono>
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
#include <vector>

#include "ruvia/borrowed_text.h"
#include "ruvia/db_executor.h"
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
// span 及元素中的文本均为借用；调用入口同步复制或导入。
// 独立保存 options 时，数组及文本 owner 必须存活到入口消费完成。
struct db_source_options final {
    borrowed_span<borrowed_text> columns_{};
};
// span 及元素中的文本均为借用；with 入口同步复制或导入。
// 独立保存 options 时，数组及文本 owner 必须存活到入口消费完成。
struct db_cte_options final {
    bool recursive_{false};
    borrowed_span<borrowed_text> columns_{};
};
struct db_lock_options final {
    db_row_lock mode_{db_row_lock::update};
    bool nowait_{false};
    bool skip_locked_{false};
};

namespace detail {

struct db_window_frame_spec final {
    db_window_frame_kind kind_{db_window_frame_kind::rows};
    db_window_boundary start_{db_frame_boundary::unbounded_preceding};
    db_window_boundary end_{db_frame_boundary::current_row};
};

struct db_source_column_spec final {
    borrowed_text name_{};
    db_type_definition type_{};
};

struct db_source_spec final {
    bool lateral_{false};
    bool with_ordinality_{false};
    borrowed_span<borrowed_text> column_names_{};
    borrowed_span<db_source_column_spec> typed_columns_{};
};

struct db_cte_spec final {
    bool recursive_{false};
    db_cte_materialization materialization_{db_cte_materialization::default_};
    borrowed_span<borrowed_text> columns_{};
};

struct db_lock_spec final {
    db_row_lock_mode mode_{db_row_lock_mode::update};
    bool nowait_{false};
    bool skip_locked_{false};
    borrowed_span<borrowed_text> tables_{};
};

template <typename t_type>
inline constexpr bool is_db_field_reference_v = false;

}  // namespace detail

class db_query;
template <typename derived_type>
class db_query_clauses;
class db_predicate;
class db_expr;
class db_tuple;
struct db_order_term;
struct db_window_options;
struct db_case_branch;
struct db_selection;
struct db_assignment;

template <typename param_type>
concept db_scalar_operand = db_parameter<param_type> &&
    !std::same_as<std::remove_cvref_t<param_type>, db_expr> &&
    !std::same_as<std::remove_cvref_t<param_type>, db_predicate> &&
    !std::same_as<std::remove_cvref_t<param_type>, db_tuple> &&
    !detail::is_db_field_reference_v<std::remove_cvref_t<param_type>>;

namespace detail {

struct db_named_arg;
struct db_window_spec;

struct db_dialect_access;
struct db_selected_projection;
void append_db_expression(std::string& output, const db_expr& expression, db_driver driver);
db_selected_projection apply_projection(db_query& query, std::span<const db_selection> selection, std::string_view qualifier, bool returning, std::string_view root_table, const db_selected_projection* previous);
template <typename assigned_type, typename sink_type>
void append_lifecycle_assignments(std::string_view qualifier, std::string_view update_date, std::string_view version, assigned_type&& assigned, sink_type&& sink);
template <typename e_type>
void select_entity(db_query& query, std::string_view alias);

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
    template <typename e_type>
    friend void detail::select_entity(db_query& query, std::string_view alias);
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

    // PostgreSQL-only expression helpers exposed publicly through db_pg.h.
    [[nodiscard]] db_expr json_get_text(std::string_view key) const {
        return binary_op(detail::db_binary_op::json_get_text, value(key));
    }
    [[nodiscard]] db_expr json_path_text(argument_list<std::string_view> path) const {
        return apply_json_path(detail::db_binary_op::json_path_text, path.span());
    }
    [[nodiscard]] db_predicate ilike(std::string_view pattern) const {
        return compare_expr(detail::db_binary_op::i_like, value(pattern));
    }
    [[nodiscard]] db_predicate not_ilike(std::string_view pattern) const {
        return compare_expr(detail::db_binary_op::not_i_like, value(pattern));
    }
    [[nodiscard]] db_predicate regex(std::string_view pattern) const {
        return compare_expr(detail::db_binary_op::regex, value(pattern));
    }
    [[nodiscard]] db_predicate iregex(std::string_view pattern) const {
        return compare_expr(detail::db_binary_op::regex_insensitive, value(pattern));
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
template <db_scalar_operand v_type>
[[nodiscard]] db_expr operator+(const db_expr& lhs, v_type&& rhs) {
    return lhs + db_expr::value(std::forward<v_type>(rhs));
}
template <db_scalar_operand v_type>
[[nodiscard]] db_expr operator+(v_type&& lhs, const db_expr& rhs) {
    return db_expr::value(std::forward<v_type>(lhs)) + rhs;
}
template <db_scalar_operand v_type>
[[nodiscard]] db_expr operator-(const db_expr& lhs, v_type&& rhs) {
    return lhs - db_expr::value(std::forward<v_type>(rhs));
}
template <db_scalar_operand v_type>
[[nodiscard]] db_expr operator-(v_type&& lhs, const db_expr& rhs) {
    return db_expr::value(std::forward<v_type>(lhs)) - rhs;
}
template <db_scalar_operand v_type>
[[nodiscard]] db_expr operator*(const db_expr& lhs, v_type&& rhs) {
    return lhs * db_expr::value(std::forward<v_type>(rhs));
}
template <db_scalar_operand v_type>
[[nodiscard]] db_expr operator*(v_type&& lhs, const db_expr& rhs) {
    return db_expr::value(std::forward<v_type>(lhs)) * rhs;
}
template <db_scalar_operand v_type>
[[nodiscard]] db_expr operator/(const db_expr& lhs, v_type&& rhs) {
    return lhs / db_expr::value(std::forward<v_type>(rhs));
}
template <db_scalar_operand v_type>
[[nodiscard]] db_expr operator/(v_type&& lhs, const db_expr& rhs) {
    return db_expr::value(std::forward<v_type>(lhs)) / rhs;
}
template <db_scalar_operand v_type>
[[nodiscard]] db_expr operator%(const db_expr& lhs, v_type&& rhs) {
    return lhs % db_expr::value(std::forward<v_type>(rhs));
}
template <db_scalar_operand v_type>
[[nodiscard]] db_expr operator%(v_type&& lhs, const db_expr& rhs) {
    return db_expr::value(std::forward<v_type>(lhs)) % rhs;
}
template <db_scalar_operand v_type>
[[nodiscard]] db_expr operator&(const db_expr& lhs, v_type&& rhs) {
    return lhs & db_expr::value(std::forward<v_type>(rhs));
}
template <db_scalar_operand v_type>
[[nodiscard]] db_expr operator&(v_type&& lhs, const db_expr& rhs) {
    return db_expr::value(std::forward<v_type>(lhs)) & rhs;
}
template <db_scalar_operand v_type>
[[nodiscard]] db_expr operator|(const db_expr& lhs, v_type&& rhs) {
    return lhs | db_expr::value(std::forward<v_type>(rhs));
}
template <db_scalar_operand v_type>
[[nodiscard]] db_expr operator|(v_type&& lhs, const db_expr& rhs) {
    return db_expr::value(std::forward<v_type>(lhs)) | rhs;
}
template <db_scalar_operand v_type>
[[nodiscard]] db_expr operator^(const db_expr& lhs, v_type&& rhs) {
    return lhs ^ db_expr::value(std::forward<v_type>(rhs));
}
template <db_scalar_operand v_type>
[[nodiscard]] db_expr operator^(v_type&& lhs, const db_expr& rhs) {
    return db_expr::value(std::forward<v_type>(lhs)) ^ rhs;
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
template <db_scalar_operand v_type>
[[nodiscard]] db_predicate operator==(const db_expr& lhs, v_type&& rhs) {
    return lhs == db_expr::value(std::forward<v_type>(rhs));
}
template <db_scalar_operand v_type>
[[nodiscard]] db_predicate operator==(v_type&& lhs, const db_expr& rhs) {
    return db_expr::value(std::forward<v_type>(lhs)) == rhs;
}
template <db_scalar_operand v_type>
[[nodiscard]] db_predicate operator!=(const db_expr& lhs, v_type&& rhs) {
    return lhs != db_expr::value(std::forward<v_type>(rhs));
}
template <db_scalar_operand v_type>
[[nodiscard]] db_predicate operator!=(v_type&& lhs, const db_expr& rhs) {
    return db_expr::value(std::forward<v_type>(lhs)) != rhs;
}
template <db_scalar_operand v_type>
[[nodiscard]] db_predicate operator<(const db_expr& lhs, v_type&& rhs) {
    return lhs < db_expr::value(std::forward<v_type>(rhs));
}
template <db_scalar_operand v_type>
[[nodiscard]] db_predicate operator<(v_type&& lhs, const db_expr& rhs) {
    return db_expr::value(std::forward<v_type>(lhs)) < rhs;
}
template <db_scalar_operand v_type>
[[nodiscard]] db_predicate operator<=(const db_expr& lhs, v_type&& rhs) {
    return lhs <= db_expr::value(std::forward<v_type>(rhs));
}
template <db_scalar_operand v_type>
[[nodiscard]] db_predicate operator<=(v_type&& lhs, const db_expr& rhs) {
    return db_expr::value(std::forward<v_type>(lhs)) <= rhs;
}
template <db_scalar_operand v_type>
[[nodiscard]] db_predicate operator>(const db_expr& lhs, v_type&& rhs) {
    return lhs > db_expr::value(std::forward<v_type>(rhs));
}
template <db_scalar_operand v_type>
[[nodiscard]] db_predicate operator>(v_type&& lhs, const db_expr& rhs) {
    return db_expr::value(std::forward<v_type>(lhs)) > rhs;
}
template <db_scalar_operand v_type>
[[nodiscard]] db_predicate operator>=(const db_expr& lhs, v_type&& rhs) {
    return lhs >= db_expr::value(std::forward<v_type>(rhs));
}
template <db_scalar_operand v_type>
[[nodiscard]] db_predicate operator>=(v_type&& lhs, const db_expr& rhs) {
    return db_expr::value(std::forward<v_type>(lhs)) >= rhs;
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

// INSERT ... ON CONFLICT, fields named after PostgreSQL's grammar
// (https://www.postgresql.org/docs/current/sql-insert.html):
//   ON CONFLICT [ ( conflict_target_ ) [ WHERE index_predicate_ ] | ON CONSTRAINT constraint_ ]
//     DO NOTHING | DO UPDATE SET update_columns_, update_set_ [ WHERE update_where_ ]
// db_query::on_conflict and repository upsert/on_conflict consume the same
// struct; conflict_target_ names the target columns explicitly when DO UPDATE
// is used, while an empty target is valid only for DO NOTHING or MariaDB.
// span 及元素中的文本均为借用；调用入口同步复制或导入。
// 独立保存 options 时，数组及文本 owner 必须存活到入口消费完成。
struct db_conflict_options final {
    borrowed_span<borrowed_text> conflict_target_{};
    borrowed_text constraint_{};
    db_predicate index_predicate_{};
    bool do_nothing_{false};
    // Each column is assigned EXCLUDED.column.
    borrowed_span<borrowed_text> update_columns_{};
    borrowed_span<db_assignment> update_set_{};
    db_predicate update_where_{};
    // ANDs `target.column IS DISTINCT FROM value OR ...` over the SET columns
    // into the update condition, so an unchanged row is not rewritten.
    bool skip_update_if_no_values_changed_{false};
    // MariaDB matches any unique key. This explicit mode does not pretend to
    // implement PostgreSQL's conflict target semantics.
    bool any_unique_key_{false};
};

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

class db_statement final {
public:
    db_statement(const db_statement&) = delete;
    db_statement& operator=(const db_statement&) = delete;
    db_statement(db_statement&&) noexcept = default;
    db_statement& operator=(db_statement&& other) noexcept;
    [[nodiscard]] std::string_view sql() const& noexcept RUVIA_LIFETIMEBOUND {
        return sql_;
    }
    std::string_view sql() const&& = delete;
    [[nodiscard]] std::string take_sql() && noexcept {
        return std::exchange(sql_, {});
    }
    [[nodiscard]] std::span<const db_value> params() const& noexcept RUVIA_LIFETIMEBOUND {
        return params_;
    }
    std::span<const db_value> params() const&& = delete;
    [[nodiscard]] std::vector<db_value> take_params() && noexcept {
        return std::exchange(params_, {});
    }
    [[nodiscard]] bool returns_rows() const noexcept {
        return returns_rows_;
    }

private:
    friend class db_query;
    friend class detail::db_query_compiler;
    template <typename>
    friend class db_command_set;
    friend struct detail::db_query_plan;
    template <typename>
    friend class db_query_builder;
    db_statement(std::string sql, std::vector<db_value> params, bool rows) :
        sql_(std::move(sql)),
        params_(std::move(params)),
        returns_rows_(rows) {}
    std::string sql_;
    std::vector<db_value> params_;
    bool returns_rows_{false};
};

namespace detail {
struct db_column_info;
// ORM statement assembly that shares query-bound nodes: an entity value or a
// conflict update reused by its skip-unchanged condition keeps one $n.
template <typename e_type, typename c_type>
db_expression entity_column_value(db_query& query, const e_type& entity);
void apply_entity_upsert(db_query& query, std::span<const db_column_info> entity_columns, std::span<db_assignment> updates, std::span<const std::string_view> inserted_columns, const db_conflict_options& options, db_driver driver, std::string_view table, std::string_view qualifier, std::string_view update_date, std::string_view version);
}  // namespace detail

// Shared portable SQL query clauses mixed into db_query and dialect-specific
// builders via zero-overhead CRTP.
template <typename derived_type>
class db_query_clauses {
public:
    [[nodiscard]] bool returns_rows() const;
    [[nodiscard]] bool has_where() const;
    // Classifies the current statement and its active CTE/set-operation graph,
    // never snapshots retained after a source replacement or failed append.
    [[nodiscard]] bool has_writes() const;
    [[nodiscard]] bool has_grouping() const;
    derived_type& cache(const db_cache_options& options = {}) & RUVIA_LIFETIMEBOUND;
    derived_type&& cache(const db_cache_options& options = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(cache(options));
    }

    // Replacing SELECT, GROUP BY, DISTINCT ON or RETURNING lists preserves
    // the previous clause on validation or allocation failure.
    derived_type& select(argument_list<db_selection> projections) & RUVIA_LIFETIMEBOUND;
    derived_type&& select(argument_list<db_selection> projections) && RUVIA_LIFETIMEBOUND {
        return std::move(select(projections.span()));
    }
    template <typename selection_type>
        requires(std::convertible_to<selection_type&&, db_selection> && !std::constructible_from<argument_list<db_selection>, selection_type&&>)
    derived_type& select(selection_type&& projection) & RUVIA_LIFETIMEBOUND {
        const db_selection single(std::forward<selection_type>(projection));
        return select(std::span<const db_selection>(&single, 1));
    }
    template <typename selection_type>
        requires(std::convertible_to<selection_type&&, db_selection> && !std::constructible_from<argument_list<db_selection>, selection_type&&>)
    derived_type&& select(selection_type&& projection) && RUVIA_LIFETIMEBOUND {
        return std::move(select(std::forward<selection_type>(projection)));
    }
    derived_type& add_select(const db_selection& projection) & RUVIA_LIFETIMEBOUND;
    derived_type&& add_select(const db_selection& projection) && RUVIA_LIFETIMEBOUND {
        return std::move(add_select(projection));
    }
    // FROM, JOIN, UPDATE/DELETE/INSERT target aliases and CTE names are single
    // unqualified identifiers: a dotted name could never be referenced.
    derived_type& from(std::string_view table, std::string_view alias = {}) & RUVIA_LIFETIMEBOUND;
    derived_type&& from(std::string_view table, std::string_view alias = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(from(table, alias));
    }
    template <typename source_type>
    derived_type& from(const db_query_clauses<source_type>& query, std::string_view alias, const db_source_options& options = {}) & RUVIA_LIFETIMEBOUND;
    template <typename source_type>
    derived_type&& from(const db_query_clauses<source_type>& query, std::string_view alias, const db_source_options& options = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(from(query, alias, options));
    }
    template <typename source_type>
    derived_type& from(db_query_clauses<source_type>&& query, std::string_view alias, const db_source_options& options = {}) & RUVIA_LIFETIMEBOUND;
    template <typename source_type>
    derived_type&& from(db_query_clauses<source_type>&& query, std::string_view alias, const db_source_options& options = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(from(std::move(query), alias, options));
    }
    derived_type& clear_source() & RUVIA_LIFETIMEBOUND;
    derived_type&& clear_source() && RUVIA_LIFETIMEBOUND {
        return std::move(clear_source());
    }
    derived_type& join(db_join_type type, std::string_view table, const db_expr& on = {}) & RUVIA_LIFETIMEBOUND;
    derived_type&& join(db_join_type type, std::string_view table, const db_expr& on = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(join(type, table, on));
    }
    derived_type& join(db_join_type type, std::string_view table, std::string_view alias, const db_expr& on = {}) & RUVIA_LIFETIMEBOUND;
    derived_type&& join(db_join_type type, std::string_view table, std::string_view alias, const db_expr& on = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(join(type, table, alias, on));
    }
    derived_type& join_using(db_join_type type, std::string_view table, argument_list<std::string_view> using_columns) & RUVIA_LIFETIMEBOUND;
    derived_type&& join_using(db_join_type type, std::string_view table, argument_list<std::string_view> using_columns) && RUVIA_LIFETIMEBOUND {
        return std::move(join_using(type, table, using_columns.span()));
    }
    derived_type& join_using(db_join_type type, std::string_view table, std::string_view alias, argument_list<std::string_view> using_columns) & RUVIA_LIFETIMEBOUND;
    derived_type&& join_using(db_join_type type, std::string_view table, std::string_view alias, argument_list<std::string_view> using_columns) && RUVIA_LIFETIMEBOUND {
        return std::move(join_using(type, table, alias, using_columns.span()));
    }
    template <typename source_type>
    derived_type& join(db_join_type type, const db_query_clauses<source_type>& query, std::string_view alias, const db_expr& on = {}, const db_source_options& options = {}) & RUVIA_LIFETIMEBOUND;
    template <typename source_type>
    derived_type&& join(db_join_type type, const db_query_clauses<source_type>& query, std::string_view alias, const db_expr& on = {}, const db_source_options& options = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(join(type, query, alias, on, options));
    }
    template <typename source_type>
    derived_type& join(db_join_type type, db_query_clauses<source_type>&& query, std::string_view alias, const db_expr& on = {}, const db_source_options& options = {}) & RUVIA_LIFETIMEBOUND;
    template <typename source_type>
    derived_type&& join(db_join_type type, db_query_clauses<source_type>&& query, std::string_view alias, const db_expr& on = {}, const db_source_options& options = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(join(type, std::move(query), alias, on, options));
    }
    derived_type& where(const db_expr& predicate) & RUVIA_LIFETIMEBOUND;
    derived_type&& where(const db_expr& predicate) && RUVIA_LIFETIMEBOUND {
        return std::move(where(predicate));
    }
    derived_type& and_where(const db_expr& predicate) & RUVIA_LIFETIMEBOUND;
    derived_type&& and_where(const db_expr& predicate) && RUVIA_LIFETIMEBOUND {
        return std::move(and_where(predicate));
    }
    derived_type& or_where(const db_expr& predicate) & RUVIA_LIFETIMEBOUND;
    derived_type&& or_where(const db_expr& predicate) && RUVIA_LIFETIMEBOUND {
        return std::move(or_where(predicate));
    }
    derived_type& clear_where() & RUVIA_LIFETIMEBOUND;
    derived_type&& clear_where() && RUVIA_LIFETIMEBOUND {
        return std::move(clear_where());
    }
    derived_type& group_by(argument_list<db_expr> expressions) & RUVIA_LIFETIMEBOUND;
    derived_type&& group_by(argument_list<db_expr> expressions) && RUVIA_LIFETIMEBOUND {
        return std::move(group_by(expressions.span()));
    }
    derived_type& add_group_by(const db_expr& expression) & RUVIA_LIFETIMEBOUND;
    derived_type&& add_group_by(const db_expr& expression) && RUVIA_LIFETIMEBOUND {
        return std::move(add_group_by(expression));
    }
    derived_type& having(const db_expr& predicate) & RUVIA_LIFETIMEBOUND;
    derived_type&& having(const db_expr& predicate) && RUVIA_LIFETIMEBOUND {
        return std::move(having(predicate));
    }
    derived_type& and_having(const db_expr& predicate) & RUVIA_LIFETIMEBOUND;
    derived_type&& and_having(const db_expr& predicate) && RUVIA_LIFETIMEBOUND {
        return std::move(and_having(predicate));
    }
    derived_type& or_having(const db_expr& predicate) & RUVIA_LIFETIMEBOUND;
    derived_type&& or_having(const db_expr& predicate) && RUVIA_LIFETIMEBOUND {
        return std::move(or_having(predicate));
    }
    derived_type& clear_having() & RUVIA_LIFETIMEBOUND;
    derived_type&& clear_having() && RUVIA_LIFETIMEBOUND {
        return std::move(clear_having());
    }
    derived_type& order_by(const db_expr& expression, order_direction direction = order_direction::asc, db_nulls_order nulls = db_nulls_order::default_) & RUVIA_LIFETIMEBOUND;
    derived_type&& order_by(const db_expr& expression, order_direction direction = order_direction::asc, db_nulls_order nulls = db_nulls_order::default_) && RUVIA_LIFETIMEBOUND {
        return std::move(order_by(expression, direction, nulls));
    }
    derived_type& add_order_by(const db_expr& expression, order_direction direction = order_direction::asc, db_nulls_order nulls = db_nulls_order::default_) & RUVIA_LIFETIMEBOUND;
    derived_type&& add_order_by(const db_expr& expression, order_direction direction = order_direction::asc, db_nulls_order nulls = db_nulls_order::default_) && RUVIA_LIFETIMEBOUND {
        return std::move(add_order_by(expression, direction, nulls));
    }
    derived_type& clear_order() & RUVIA_LIFETIMEBOUND;
    derived_type&& clear_order() && RUVIA_LIFETIMEBOUND {
        return std::move(clear_order());
    }
    derived_type& limit(std::optional<query_row_count> count) & RUVIA_LIFETIMEBOUND;
    derived_type&& limit(std::optional<query_row_count> count) && RUVIA_LIFETIMEBOUND {
        return std::move(limit(count));
    }
    derived_type& offset(std::optional<query_row_count> count) & RUVIA_LIFETIMEBOUND;
    derived_type&& offset(std::optional<query_row_count> count) && RUVIA_LIFETIMEBOUND {
        return std::move(offset(count));
    }
    derived_type& distinct(db_set_quantifier quantifier = db_set_quantifier::distinct) & RUVIA_LIFETIMEBOUND;
    derived_type&& distinct(db_set_quantifier quantifier = db_set_quantifier::distinct) && RUVIA_LIFETIMEBOUND {
        return std::move(distinct(quantifier));
    }
    derived_type& returning(argument_list<db_selection> expressions) & RUVIA_LIFETIMEBOUND;
    derived_type&& returning(argument_list<db_selection> expressions) && RUVIA_LIFETIMEBOUND {
        return std::move(returning(expressions.span()));
    }
    // Existing positional rows cannot be reinterpreted with a different column
    // list. Use insert_rows() to append named rows and grow the column union.
    // insert_into(), update() and delete_from() switch the statement kind only
    // while the query holds no clause beyond WHERE and WITH: a retained FROM
    // would otherwise widen the target (use update_from / delete_using).
    derived_type& insert_into(std::string_view table, argument_list<std::string_view> columns = {}, std::string_view alias = {}) & RUVIA_LIFETIMEBOUND;
    derived_type&& insert_into(std::string_view table, argument_list<std::string_view> columns = {}, std::string_view alias = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(insert_into(table, columns.span(), alias));
    }
    derived_type& values(argument_list<db_expr> row) & RUVIA_LIFETIMEBOUND;
    derived_type&& values(argument_list<db_expr> row) && RUVIA_LIFETIMEBOUND {
        return std::move(values(row.span()));
    }
    // Appends a row-major batch to an INSERT, matching fields by column name.
    // Missing fields in old/new rows become DEFAULT. values.size() must equal
    // columns.size() * row_count. One explicit default-only row is supported;
    // multiple all-default rows require at least one named column. A rejected
    // batch preserves SQL semantics.
    derived_type& insert_rows(std::span<const std::string_view> columns, std::span<const db_expr> values, std::size_t row_count) & RUVIA_LIFETIMEBOUND;
    derived_type&& insert_rows(std::span<const std::string_view> columns, std::span<const db_expr> values, std::size_t row_count) && RUVIA_LIFETIMEBOUND {
        return std::move(insert_rows(columns, values, row_count));
    }
    template <typename source_type>
    derived_type& insert_from(const db_query_clauses<source_type>& query) & RUVIA_LIFETIMEBOUND;
    template <typename source_type>
    derived_type&& insert_from(const db_query_clauses<source_type>& query) && RUVIA_LIFETIMEBOUND {
        return std::move(insert_from(query));
    }
    template <typename source_type>
    derived_type& insert_from(db_query_clauses<source_type>&& query) & RUVIA_LIFETIMEBOUND;
    template <typename source_type>
    derived_type&& insert_from(db_query_clauses<source_type>&& query) && RUVIA_LIFETIMEBOUND {
        return std::move(insert_from(std::move(query)));
    }
    derived_type& update(std::string_view table, std::string_view alias = {}) & RUVIA_LIFETIMEBOUND;
    derived_type&& update(std::string_view table, std::string_view alias = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(update(table, alias));
    }
    derived_type& set(std::string_view column, const db_expr& value) & RUVIA_LIFETIMEBOUND;
    derived_type&& set(std::string_view column, const db_expr& value) && RUVIA_LIFETIMEBOUND {
        return std::move(set(column, value));
    }
    template <typename assignment_type>
        requires std::same_as<std::remove_cvref_t<assignment_type>, db_assignment>
    derived_type& set(assignment_type&& assignment) & RUVIA_LIFETIMEBOUND {
        target_query().do_set(assignment);
        return derived();
    }
    template <typename assignment_type>
        requires std::same_as<std::remove_cvref_t<assignment_type>, db_assignment>
    derived_type&& set(assignment_type&& assignment) && RUVIA_LIFETIMEBOUND {
        return std::move(set(assignment));
    }
    // A batch is published only after every assignment is prepared. Failure
    // preserves the previous assignments; duplicate columns use the last value.
    derived_type& set(argument_list<db_assignment> assignments) & RUVIA_LIFETIMEBOUND;
    derived_type&& set(argument_list<db_assignment> assignments) && RUVIA_LIFETIMEBOUND {
        return std::move(set(assignments.span()));
    }
    derived_type& delete_from(std::string_view table, std::string_view alias = {}) & RUVIA_LIFETIMEBOUND;
    derived_type&& delete_from(std::string_view table, std::string_view alias = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(delete_from(table, alias));
    }
    // Lock target names are the unqualified FROM names or aliases they lock.
    derived_type& lock(const db_lock_options& options) & RUVIA_LIFETIMEBOUND;
    derived_type&& lock(const db_lock_options& options) && RUVIA_LIFETIMEBOUND {
        return std::move(lock(options));
    }
    derived_type& clear_lock() & RUVIA_LIFETIMEBOUND;
    derived_type&& clear_lock() && RUVIA_LIFETIMEBOUND {
        return std::move(clear_lock());
    }
    template <typename source_type>
    derived_type& with(std::string_view name, const db_query_clauses<source_type>& query, const db_cte_options& options = {}) & RUVIA_LIFETIMEBOUND;
    template <typename source_type>
    derived_type&& with(std::string_view name, const db_query_clauses<source_type>& query, const db_cte_options& options = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(with(name, query, options));
    }
    template <typename source_type>
    derived_type& with(std::string_view name, db_query_clauses<source_type>&& query, const db_cte_options& options = {}) & RUVIA_LIFETIMEBOUND;
    template <typename source_type>
    derived_type&& with(std::string_view name, db_query_clauses<source_type>&& query, const db_cte_options& options = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(with(name, std::move(query), options));
    }
    template <typename source_type>
    derived_type& combine(db_set_operation operation, const db_query_clauses<source_type>& query) & RUVIA_LIFETIMEBOUND;
    template <typename source_type>
    derived_type&& combine(db_set_operation operation, const db_query_clauses<source_type>& query) && RUVIA_LIFETIMEBOUND {
        return std::move(combine(operation, query));
    }
    template <typename source_type>
    derived_type& combine(db_set_operation operation, db_query_clauses<source_type>&& query) & RUVIA_LIFETIMEBOUND;
    template <typename source_type>
    derived_type&& combine(db_set_operation operation, db_query_clauses<source_type>&& query) && RUVIA_LIFETIMEBOUND {
        return std::move(combine(operation, std::move(query)));
    }

protected:
    db_query_clauses() noexcept = default;
    db_query_clauses(const db_query_clauses&) = default;
    db_query_clauses& operator=(const db_query_clauses&) = default;
    db_query_clauses(db_query_clauses&&) noexcept = default;
    db_query_clauses& operator=(db_query_clauses&&) noexcept = default;
    ~db_query_clauses() = default;

private:
    template <typename>
    friend class db_query_clauses;
    template <typename>
    friend class db_schema_clauses;
    friend struct detail::db_dialect_access;

    [[nodiscard]] derived_type& derived() noexcept {
        return static_cast<derived_type&>(*this);
    }
    [[nodiscard]] const derived_type& derived() const noexcept {
        return static_cast<const derived_type&>(*this);
    }
    [[nodiscard]] db_query& target_query() noexcept {
        return derived().target_query();
    }
    [[nodiscard]] const db_query& target_query() const noexcept {
        return derived().target_query();
    }
};

// A synchronous relational query AST. Every entry point imports its db_expr
// arguments and copies values, identifiers and nested queries before
// returning, so their sources may then be destroyed. A db_expression bound to
// this query (db_expr::expression) is used in place; one bound to another
// query is copied. Compilation is the sole place that emits SQL and assigns
// parameter positions.
class db_query final : public db_query_clauses<db_query> {
public:
    db_query();
    db_query(const db_query&) = delete;
    db_query& operator=(const db_query&) = delete;
    db_query(db_query&&) noexcept;
    db_query& operator=(db_query&&) noexcept;
    ~db_query();

    [[nodiscard]] db_query clone() const;

    // Renders one expression with inline literals, never bound parameters.
    [[nodiscard]] static std::string render_expression(const db_expr& expression, db_driver driver);

    db_query& on_conflict(const db_conflict_options& conflict) & RUVIA_LIFETIMEBOUND;
    db_query&& on_conflict(const db_conflict_options& conflict) && RUVIA_LIFETIMEBOUND {
        return std::move(on_conflict(conflict));
    }

    // PostgreSQL bound mode numbers each parameter node once and rejects a
    // statement needing more than 65535 parameters (the protocol's Int16
    // count) with std::length_error. In bound mode, raw SQL text must not
    // contain PostgreSQL positional parameters ($1); pass value() arguments.
    [[nodiscard]] db_statement compile(db_driver driver, db_parameter_mode mode = db_parameter_mode::bound) const;

private:
    template <typename>
    friend class db_query_clauses;
    friend class detail::db_owned_expression;
    friend class detail::db_query_compiler;
    friend class detail::db_relation_plan;
    friend struct detail::qualified_expression_importer;
    friend struct detail::db_dialect_access;
    friend class db_schema;
    friend class db_transaction;
    friend class db_pipeline;
    // The result cache reads each statement's cache options.
    friend class detail::db_query_cache_state;
    friend struct detail::db_query_plan;
    template <typename>
    friend class db_query_builder;
    template <typename>
    friend class db_write_query_builder;
    template <typename>
    friend class pg_query_builder;
    template <typename>
    friend class pg_write_query_builder;
    template <typename>
    friend class db_repository;
    template <typename e_type, typename c_type>
    friend db_expression detail::entity_column_value(db_query& query, const e_type& entity);
    friend void detail::apply_entity_upsert(db_query& query, std::span<const detail::db_column_info> entity_columns, std::span<db_assignment> updates, std::span<const std::string_view> inserted_columns, const db_conflict_options& options, db_driver driver, std::string_view table, std::string_view qualifier, std::string_view update_date, std::string_view version);

    [[nodiscard]] db_query& target_query() noexcept {
        return *this;
    }
    [[nodiscard]] const db_query& target_query() const noexcept {
        return *this;
    }

    [[nodiscard]] bool do_returns_rows() const;
    [[nodiscard]] bool do_has_where() const;
    [[nodiscard]] bool do_has_writes() const;
    [[nodiscard]] bool do_has_grouping() const;
    void do_cache(const db_cache_options& options);
    void do_select(std::span<const db_selection> projections);
    void do_add_select(const db_selection& projection);
    void do_from(std::string_view table, std::string_view alias);
    void do_from(const db_query& query, std::string_view alias, const detail::db_source_spec& options);
    void do_from(db_query&& query, std::string_view alias, const detail::db_source_spec& options);
    void do_clear_source();
    void do_join(detail::db_join_kind type, std::string_view table, const db_expr& on, std::string_view alias, std::span<const std::string_view> using_columns);
    void do_join(detail::db_join_kind type, const db_query& query, const db_expr& on, std::string_view alias, const detail::db_source_spec& options);
    void do_join(detail::db_join_kind type, db_query&& query, const db_expr& on, std::string_view alias, const detail::db_source_spec& options);
    void do_where(const db_expr& predicate);
    void do_and_where(const db_expr& predicate);
    void do_or_where(const db_expr& predicate);
    void do_clear_where();
    void do_group_by(std::span<const db_expr> expressions);
    void do_add_group_by(const db_expr& expression);
    void do_having(const db_expr& predicate);
    void do_and_having(const db_expr& predicate);
    void do_or_having(const db_expr& predicate);
    void do_clear_having();
    void do_order_by(const db_expr& expression, order_direction direction, db_nulls_order nulls);
    void do_add_order_by(const db_expr& expression, order_direction direction, db_nulls_order nulls);
    void do_clear_order();
    void do_limit(std::optional<query_row_count> count);
    void do_offset(std::optional<query_row_count> count);
    void do_distinct(bool enabled);
    void do_returning(std::span<const db_selection> expressions);
    void do_insert_into(std::string_view table, std::span<const std::string_view> columns, std::string_view alias);
    void do_values(std::span<const db_expr> row);
    void do_insert_rows(std::span<const std::string_view> columns, std::span<const db_expr> values, std::size_t row_count);
    void do_insert_from(const db_query& query);
    void do_insert_from(db_query&& query);
    void do_update(std::string_view table, std::string_view alias);
    void do_set(std::string_view column, const db_expr& value);
    void do_set(const db_assignment& assignment);
    void do_set(std::span<const db_assignment> assignments);
    void do_delete_from(std::string_view table, std::string_view alias);
    void do_lock(const detail::db_lock_spec& options);
    void do_clear_lock();
    void do_with(std::string_view name, const db_query& query, const detail::db_cte_spec& options);
    void do_with(std::string_view name, db_query&& query, const detail::db_cte_spec& options);
    void do_combine(detail::db_set_op operation, const db_query& query);
    void do_combine(detail::db_set_op operation, db_query&& query);

    // Dialect-specific clauses exposed publicly via dialect builders and
    // accessible to ORM query builders.
    void do_from_function(const db_expr& function, std::string_view alias, const detail::db_source_spec& options);
    void do_join_function(detail::db_join_kind type, const db_expr& function, const db_expr& on, std::string_view alias, const detail::db_source_spec& options);
    void do_distinct_on(std::span<const db_expr> expressions);
    void do_update_from(std::string_view table, std::string_view alias);
    void do_update_from(const db_query& query, std::string_view alias);
    void do_delete_using(std::string_view table, std::string_view alias);
    void do_delete_using(const db_query& query, std::string_view alias);

    // Query-bound node builders for the ORM, relation plans and expression
    // import. Each appends exactly its own node; arguments must belong here.
    db_expression column(std::string_view name, std::string_view table = {});
    db_expression star(std::string_view table = {});
    db_expression value(const db_value& value);
    template <db_parameter value_type>
        requires(!std::same_as<std::remove_cvref_t<value_type>, db_value>)
    db_expression value(value_type&& value) {
        return this->value(detail::make_immediate_db_parameter(std::forward<value_type>(value)));
    }
    db_expression excluded(std::string_view column);
    db_expression null_value();
    db_expression default_value();
    db_expression call(std::string_view function, std::span<const db_expression> args = {});
    db_expression binary(db_expression lhs, detail::db_binary_op op, db_expression rhs);
    db_expression unary(db_unary_operator op, db_expression value);
    db_expression alias(db_expression value, std::string_view name);
    // The rvalue overloads take over an argument with owned storage and copy any
    // other; either way the argument is left moved-from unless it is this query itself.
    db_expression exists(const db_query& query);
    db_expression exists(db_query&& query);
    db_expression subquery(const db_query& query);
    db_expression subquery(db_query&& query);
    db_expression aggregate(std::string_view function, std::span<const db_expression> args, bool distinct = false, std::span<const db_order_term> order = {});
    // Copies the expression and its referenced subqueries into this query;
    // the source must remain alive during import, but is unchanged and need not outlive the result.
    // Both qualifiers must be empty or valid nonempty names. A mapping rewrites exact
    // column/star qualifiers, including correlated references in nested queries, but not
    // references bound by a local alias or unaliased table name (qualified or unqualified).
    // Raw SQL text is not rewritten. Throws std::invalid_argument for an empty expression,
    // invalid mapping, or a mapped correlated reference captured by a local target binding.
    // Throws std::length_error if expression/query nesting exceeds 256 levels;
    // a chain of one AND or OR operator counts as a single level.
    db_expression import_expression(db_expression expression, std::string_view source_qualifier = {}, std::string_view target_qualifier = {});
    // Imports a public entry point argument; a handle of this query is used in place.
    [[nodiscard]] std::size_t bind(const db_expr& expression);
    [[nodiscard]] std::size_t bind_projection(const db_selection& projection);
    [[nodiscard]] std::vector<std::size_t> bind_projections(std::span<const db_selection> projections);
    [[nodiscard]] std::vector<std::size_t> bind_all(std::span<const db_expr> expressions);

    [[nodiscard]] bool cacheable() const;
    [[nodiscard]] std::optional<bool> cache_enabled() const;
    [[nodiscard]] std::optional<std::chrono::milliseconds> cache_duration() const;
    [[nodiscard]] std::string_view cache_id() const& RUVIA_LIFETIMEBOUND;
    std::string_view cache_id() const&& = delete;
    [[nodiscard]] const std::vector<std::string>& cache_tags() const& RUVIA_LIFETIMEBOUND;
    const std::vector<std::string>& cache_tags() const&& = delete;
    [[nodiscard]] detail::db_cache_shape cache_shape() const;
    void copy_cache(const db_query& source, detail::db_cache_shape shape);
    void with_columns(std::string_view name, const db_query& query, detail::db_cte_materialization materialization, std::span<const std::string> columns);

    using storage_owner_type = std::unique_ptr<detail::db_query_storage>;
    explicit db_query(storage_owner_type storage) noexcept;
    [[nodiscard]] static storage_owner_type copy_storage(const detail::db_query_storage& source);
    [[nodiscard]] db_query snapshot(const detail::db_query_snapshot_options& options) const;
    [[nodiscard]] detail::db_query_storage& storage();
    [[nodiscard]] const detail::db_query_storage& storage() const;
    [[nodiscard]] std::size_t require_expression(db_expression expression) const;
    void require_select_query() const;
    db_query& combine_clause_predicate(std::size_t& clause, detail::db_binary_op op, const db_expr& predicate);
    // Every expression builder constructs exactly its own node kind and
    // appends it here; the returned handle addresses the appended node.
    [[nodiscard]] detail::db_query_node make_node(detail::db_node_kind kind, std::span<const db_expression> args = {});
    db_expression push_node(detail::db_query_node&& node);
    // Callers prepare clause metadata and reserve every publication slot first.
    [[nodiscard]] db_query adopt(db_query&& query) const;
    [[nodiscard]] db_expression add_subquery(detail::db_node_kind kind, db_query&& query);
    void limit_to_at_most_one();
    storage_owner_type storage_;
};

template <typename derived_type>
bool db_query_clauses<derived_type>::returns_rows() const {
    return target_query().do_returns_rows();
}
template <typename derived_type>
bool db_query_clauses<derived_type>::has_where() const {
    return target_query().do_has_where();
}
template <typename derived_type>
bool db_query_clauses<derived_type>::has_writes() const {
    return target_query().do_has_writes();
}
template <typename derived_type>
bool db_query_clauses<derived_type>::has_grouping() const {
    return target_query().do_has_grouping();
}
template <typename derived_type>
derived_type& db_query_clauses<derived_type>::cache(const db_cache_options& options) & {
    target_query().do_cache(options);
    return derived();
}
template <typename derived_type>
derived_type& db_query_clauses<derived_type>::select(argument_list<db_selection> projections) & {
    target_query().do_select(projections.span());
    return derived();
}
template <typename derived_type>
derived_type& db_query_clauses<derived_type>::add_select(const db_selection& projection) & {
    target_query().do_add_select(projection);
    return derived();
}
template <typename derived_type>
derived_type& db_query_clauses<derived_type>::from(std::string_view table, std::string_view alias) & {
    target_query().do_from(table, alias);
    return derived();
}
template <typename derived_type>
template <typename source_type>
derived_type& db_query_clauses<derived_type>::from(const db_query_clauses<source_type>& query, std::string_view alias, const db_source_options& options) & {
    target_query().do_from(query.target_query(), alias, detail::db_source_spec{.column_names_ = options.columns_});
    return derived();
}
template <typename derived_type>
template <typename source_type>
derived_type& db_query_clauses<derived_type>::from(db_query_clauses<source_type>&& query, std::string_view alias, const db_source_options& options) & {
    target_query().do_from(std::move(query.target_query()), alias, detail::db_source_spec{.column_names_ = options.columns_});
    return derived();
}
template <typename derived_type>
derived_type& db_query_clauses<derived_type>::clear_source() & {
    target_query().do_clear_source();
    return derived();
}
template <typename derived_type>
derived_type& db_query_clauses<derived_type>::join(db_join_type type, std::string_view table, const db_expr& on) & {
    target_query().do_join(detail::to_join_kind(type), table, on, {}, {});
    return derived();
}
template <typename derived_type>
derived_type& db_query_clauses<derived_type>::join(db_join_type type, std::string_view table, std::string_view alias, const db_expr& on) & {
    target_query().do_join(detail::to_join_kind(type), table, on, alias, {});
    return derived();
}
template <typename derived_type>
derived_type& db_query_clauses<derived_type>::join_using(db_join_type type, std::string_view table, argument_list<std::string_view> using_columns) & {
    target_query().do_join(detail::to_join_kind(type), table, {}, {}, using_columns.span());
    return derived();
}
template <typename derived_type>
derived_type& db_query_clauses<derived_type>::join_using(db_join_type type, std::string_view table, std::string_view alias, argument_list<std::string_view> using_columns) & {
    target_query().do_join(detail::to_join_kind(type), table, {}, alias, using_columns.span());
    return derived();
}
template <typename derived_type>
template <typename source_type>
derived_type& db_query_clauses<derived_type>::join(db_join_type type, const db_query_clauses<source_type>& query, std::string_view alias, const db_expr& on, const db_source_options& options) & {
    target_query().do_join(detail::to_join_kind(type), query.target_query(), on, alias, detail::db_source_spec{.column_names_ = options.columns_});
    return derived();
}
template <typename derived_type>
template <typename source_type>
derived_type& db_query_clauses<derived_type>::join(db_join_type type, db_query_clauses<source_type>&& query, std::string_view alias, const db_expr& on, const db_source_options& options) & {
    target_query().do_join(detail::to_join_kind(type), std::move(query.target_query()), on, alias, detail::db_source_spec{.column_names_ = options.columns_});
    return derived();
}
template <typename derived_type>
derived_type& db_query_clauses<derived_type>::where(const db_expr& predicate) & {
    target_query().do_where(predicate);
    return derived();
}
template <typename derived_type>
derived_type& db_query_clauses<derived_type>::and_where(const db_expr& predicate) & {
    target_query().do_and_where(predicate);
    return derived();
}
template <typename derived_type>
derived_type& db_query_clauses<derived_type>::or_where(const db_expr& predicate) & {
    target_query().do_or_where(predicate);
    return derived();
}
template <typename derived_type>
derived_type& db_query_clauses<derived_type>::clear_where() & {
    target_query().do_clear_where();
    return derived();
}
template <typename derived_type>
derived_type& db_query_clauses<derived_type>::group_by(argument_list<db_expr> expressions) & {
    target_query().do_group_by(expressions.span());
    return derived();
}
template <typename derived_type>
derived_type& db_query_clauses<derived_type>::add_group_by(const db_expr& expression) & {
    target_query().do_add_group_by(expression);
    return derived();
}
template <typename derived_type>
derived_type& db_query_clauses<derived_type>::having(const db_expr& predicate) & {
    target_query().do_having(predicate);
    return derived();
}
template <typename derived_type>
derived_type& db_query_clauses<derived_type>::and_having(const db_expr& predicate) & {
    target_query().do_and_having(predicate);
    return derived();
}
template <typename derived_type>
derived_type& db_query_clauses<derived_type>::or_having(const db_expr& predicate) & {
    target_query().do_or_having(predicate);
    return derived();
}
template <typename derived_type>
derived_type& db_query_clauses<derived_type>::clear_having() & {
    target_query().do_clear_having();
    return derived();
}
template <typename derived_type>
derived_type& db_query_clauses<derived_type>::order_by(const db_expr& expression, order_direction direction, db_nulls_order nulls) & {
    target_query().do_order_by(expression, direction, nulls);
    return derived();
}
template <typename derived_type>
derived_type& db_query_clauses<derived_type>::add_order_by(const db_expr& expression, order_direction direction, db_nulls_order nulls) & {
    target_query().do_add_order_by(expression, direction, nulls);
    return derived();
}
template <typename derived_type>
derived_type& db_query_clauses<derived_type>::clear_order() & {
    target_query().do_clear_order();
    return derived();
}
template <typename derived_type>
derived_type& db_query_clauses<derived_type>::limit(std::optional<query_row_count> count) & {
    target_query().do_limit(count);
    return derived();
}
template <typename derived_type>
derived_type& db_query_clauses<derived_type>::offset(std::optional<query_row_count> count) & {
    target_query().do_offset(count);
    return derived();
}
template <typename derived_type>
derived_type& db_query_clauses<derived_type>::distinct(db_set_quantifier quantifier) & {
    target_query().do_distinct(quantifier == db_set_quantifier::distinct);
    return derived();
}
template <typename derived_type>
derived_type& db_query_clauses<derived_type>::returning(argument_list<db_selection> expressions) & {
    target_query().do_returning(expressions.span());
    return derived();
}
template <typename derived_type>
derived_type& db_query_clauses<derived_type>::insert_into(std::string_view table, argument_list<std::string_view> columns, std::string_view alias) & {
    target_query().do_insert_into(table, columns.span(), alias);
    return derived();
}
template <typename derived_type>
derived_type& db_query_clauses<derived_type>::values(argument_list<db_expr> row) & {
    target_query().do_values(row.span());
    return derived();
}
template <typename derived_type>
derived_type& db_query_clauses<derived_type>::insert_rows(std::span<const std::string_view> columns, std::span<const db_expr> values, std::size_t row_count) & {
    target_query().do_insert_rows(columns, values, row_count);
    return derived();
}
template <typename derived_type>
template <typename source_type>
derived_type& db_query_clauses<derived_type>::insert_from(const db_query_clauses<source_type>& query) & {
    target_query().do_insert_from(query.target_query());
    return derived();
}
template <typename derived_type>
template <typename source_type>
derived_type& db_query_clauses<derived_type>::insert_from(db_query_clauses<source_type>&& query) & {
    target_query().do_insert_from(std::move(query.target_query()));
    return derived();
}
template <typename derived_type>
derived_type& db_query_clauses<derived_type>::update(std::string_view table, std::string_view alias) & {
    target_query().do_update(table, alias);
    return derived();
}
template <typename derived_type>
derived_type& db_query_clauses<derived_type>::set(std::string_view column, const db_expr& value) & {
    target_query().do_set(column, value);
    return derived();
}
template <typename derived_type>
derived_type& db_query_clauses<derived_type>::set(argument_list<db_assignment> assignments) & {
    target_query().do_set(assignments.span());
    return derived();
}
template <typename derived_type>
derived_type& db_query_clauses<derived_type>::delete_from(std::string_view table, std::string_view alias) & {
    target_query().do_delete_from(table, alias);
    return derived();
}
template <typename derived_type>
derived_type& db_query_clauses<derived_type>::lock(const db_lock_options& options) & {
    target_query().do_lock(detail::db_lock_spec{.mode_ = detail::to_row_lock_mode(options.mode_), .nowait_ = options.nowait_, .skip_locked_ = options.skip_locked_});
    return derived();
}
template <typename derived_type>
derived_type& db_query_clauses<derived_type>::clear_lock() & {
    target_query().do_clear_lock();
    return derived();
}
template <typename derived_type>
template <typename source_type>
derived_type& db_query_clauses<derived_type>::with(std::string_view name, const db_query_clauses<source_type>& query, const db_cte_options& options) & {
    target_query().do_with(name, query.target_query(), detail::db_cte_spec{.recursive_ = options.recursive_, .columns_ = options.columns_});
    return derived();
}
template <typename derived_type>
template <typename source_type>
derived_type& db_query_clauses<derived_type>::with(std::string_view name, db_query_clauses<source_type>&& query, const db_cte_options& options) & {
    target_query().do_with(name, std::move(query.target_query()), detail::db_cte_spec{.recursive_ = options.recursive_, .columns_ = options.columns_});
    return derived();
}
template <typename derived_type>
template <typename source_type>
derived_type& db_query_clauses<derived_type>::combine(db_set_operation operation, const db_query_clauses<source_type>& query) & {
    target_query().do_combine(detail::to_set_op(operation), query.target_query());
    return derived();
}
template <typename derived_type>
template <typename source_type>
derived_type& db_query_clauses<derived_type>::combine(db_set_operation operation, db_query_clauses<source_type>&& query) & {
    target_query().do_combine(detail::to_set_op(operation), std::move(query.target_query()));
    return derived();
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
