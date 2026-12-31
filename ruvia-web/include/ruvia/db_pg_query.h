#pragma once

#ifdef RUVIA_ENABLE_POSTGRESQL

#include <concepts>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "ruvia/borrowed_text.h"
#include "ruvia/data_common.h"
#include "ruvia/db_connection.h"
#include "ruvia/db_entity.h"
#include "ruvia/db_executor.h"
#include "ruvia/db_expr.h"
#include "ruvia/db_pg_types.h"
#include "ruvia/db_query.h"
#include "ruvia/db_transaction.h"
#include "ruvia/fixed_string.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/task.h"

namespace ruvia {

namespace detail {
[[nodiscard]] db_predicate pg_json_has_string_keys(const db_expr& target, db_binary_op op, std::span<const std::string> keys);
}  // namespace detail

// PostgreSQL-exclusive expression primitives. Returned db_expr and db_predicate
// values compose freely with portable operators and pg_query clauses.
class pg_expr final {
public:
    pg_expr() = delete;

    [[nodiscard]] static db_expr clock_timestamp();
    [[nodiscard]] static db_expr interval(std::string_view spec);
    [[nodiscard]] static db_expr call(std::string_view function, argument_list<db_expr> args, argument_list<pg_named_argument> named);
    [[nodiscard]] static db_expr binary(const db_expr& lhs, pg_binary_operator op, const db_expr& rhs);
    [[nodiscard]] static db_expr extract(pg_date_part part, const db_expr& operand);
    [[nodiscard]] static db_expr over(const db_expr& function, const pg_window_options& window);
    [[nodiscard]] static db_expr array(argument_list<db_expr> elements);
    [[nodiscard]] static db_expr any(const db_expr& array_value);
    [[nodiscard]] static db_expr all(const db_expr& array_value);
    [[nodiscard]] static db_expr subscript(const db_expr& array_value, const db_expr& index);
    [[nodiscard]] static db_expr subscript(const db_expr& array_value, std::int64_t index);
    [[nodiscard]] static db_expr at_time_zone(const db_expr& operand, const db_expr& zone);
    [[nodiscard]] static db_expr at_time_zone(const db_expr& operand, std::string_view zone);
    [[nodiscard]] static db_expr ordered_aggregate(std::string_view function, argument_list<db_expr> args, argument_list<db_order_term> order, db_set_quantifier quantifier = db_set_quantifier::all);
    [[nodiscard]] static db_expr filter(const db_expr& aggregate, const db_predicate& predicate);
    [[nodiscard]] static db_expr within_group(const db_expr& function, argument_list<db_order_term> order);
    [[nodiscard]] static db_expr bool_and(const db_expr& arg);
    [[nodiscard]] static db_expr bool_or(const db_expr& arg);
    [[nodiscard]] static db_expr jsonb_build_object(argument_list<db_expr> args);
    [[nodiscard]] static db_expr jsonb_build_array(argument_list<db_expr> args);
    [[nodiscard]] static db_expr jsonb_set(const db_expr& target, argument_list<std::string_view> path, const db_expr& new_value, pg_jsonb_set_mode mode = pg_jsonb_set_mode::create_if_missing);
    [[nodiscard]] static db_expr jsonb_strip_nulls(const db_expr& target);
    [[nodiscard]] static db_expr jsonb_agg(const db_expr& arg, argument_list<db_order_term> order = {});
    [[nodiscard]] static db_expr json_get(const db_expr& target, std::string_view key);
    [[nodiscard]] static db_expr json_get(const db_expr& target, std::int64_t index);
    [[nodiscard]] static db_expr json_get_text(const db_expr& target, std::string_view key);
    [[nodiscard]] static db_expr json_get_text(const db_expr& target, std::int64_t index);
    [[nodiscard]] static db_expr json_path(const db_expr& target, argument_list<std::string_view> path);
    [[nodiscard]] static db_expr json_path_text(const db_expr& target, argument_list<std::string_view> path);
    [[nodiscard]] static db_expr json_delete(const db_expr& target, std::string_view key);
    [[nodiscard]] static db_expr json_delete(const db_expr& target, std::int64_t index);
    [[nodiscard]] static db_expr json_delete_path(const db_expr& target, argument_list<std::string_view> path);
    [[nodiscard]] static db_expr json_concat(const db_expr& lhs, const db_expr& rhs);
    [[nodiscard]] static db_predicate json_contains(const db_expr& target, std::string_view json_text);
    [[nodiscard]] static db_predicate json_contains(const db_expr& lhs, const db_expr& rhs);
    [[nodiscard]] static db_predicate json_contained_by(const db_expr& target, std::string_view json_text);
    [[nodiscard]] static db_predicate json_contained_by(const db_expr& lhs, const db_expr& rhs);
    [[nodiscard]] static db_predicate json_has_key(const db_expr& target, std::string_view key);
    [[nodiscard]] static db_predicate json_has_any_key(const db_expr& target, argument_list<std::string_view> keys);
    [[nodiscard]] static db_predicate json_has_all_keys(const db_expr& target, argument_list<std::string_view> keys);
    [[nodiscard]] static db_predicate json_text_equals(const db_expr& target, std::string_view key, std::string_view value);
    [[nodiscard]] static db_predicate json_path_text_equals(const db_expr& target, argument_list<std::string_view> path, std::string_view value);
    [[nodiscard]] static db_predicate array_contains(const db_expr& lhs, const db_expr& rhs);
    [[nodiscard]] static db_predicate array_contained_by(const db_expr& lhs, const db_expr& rhs);
    [[nodiscard]] static db_predicate array_overlap(const db_expr& lhs, const db_expr& rhs);
    [[nodiscard]] static db_predicate ilike(const db_expr& target, std::string_view pattern);
    [[nodiscard]] static db_predicate not_ilike(const db_expr& target, std::string_view pattern);
    [[nodiscard]] static db_predicate regex(const db_expr& target, std::string_view pattern);
    [[nodiscard]] static db_predicate iregex(const db_expr& target, std::string_view pattern);
    [[nodiscard]] static std::string render(const db_expr& expression);
};

template <typename e_type, fixed_string field_name>
class pg_field_reference final : public db_field_reference<e_type, field_name> {
    using base_type = db_field_reference<e_type, field_name>;
    static constexpr auto col_idx = detail::db_column_index<e_type, field_name>();
    using column_type = std::tuple_element_t<col_idx, detail::db_model_columns_t<e_type>>;
    using raw_value_type = typename column_type::value_type;
    static constexpr bool is_array = detail::is_db_array_v<raw_value_type>;

    template <typename t_type, bool array = is_array>
    struct array_item_traits {
        using scalar_type = void;
        using in_type = void;
    };
    template <typename t_type>
    struct array_item_traits<t_type, true> {
        using item_type = typename detail::is_db_array<t_type>::value_type;
        using scalar_type = typename detail::db_entity_type_traits<item_type>::value_type;
        using in_type = detail::entity_in_value_type<scalar_type>;
    };

public:
    using entity_type = e_type;
    using array_in_value_type = typename array_item_traits<raw_value_type>::in_type;

    constexpr pg_field_reference() noexcept = default;
    explicit constexpr pg_field_reference(borrowed_text alias) noexcept :
        base_type(alias) {}
    explicit constexpr pg_field_reference(base_type field) noexcept :
        base_type(field) {}

    [[nodiscard]] constexpr pg_field_reference with_alias(borrowed_text alias) const noexcept {
        return pg_field_reference(alias);
    }

    [[nodiscard]] db_predicate ilike(std::string_view pattern) const {
        return pg_expr::ilike(this->to_expr(), pattern);
    }
    [[nodiscard]] db_predicate not_ilike(std::string_view pattern) const {
        return pg_expr::not_ilike(this->to_expr(), pattern);
    }
    [[nodiscard]] db_predicate regex(std::string_view pattern) const {
        return pg_expr::regex(this->to_expr(), pattern);
    }
    [[nodiscard]] db_predicate iregex(std::string_view pattern) const {
        return pg_expr::iregex(this->to_expr(), pattern);
    }

#define RUVIA_DETAIL_PG_ARRAY_OP(name, op)                                                                                                   \
    [[nodiscard]] db_predicate name(argument_list<std::conditional_t<is_array, array_in_value_type, int>> values) const                      \
        requires is_array                                                                                                                    \
    {                                                                                                                                        \
        return compare_array(detail::db_binary_op::op, values.span());                                                                       \
    }                                                                                                                                        \
    template <std::ranges::contiguous_range range_type>                                                                                      \
        requires is_array && std::ranges::sized_range<range_type> &&                                                                         \
        (!std::same_as<std::remove_cv_t<std::ranges::range_value_t<range_type>>, array_in_value_type>) &&                                    \
        db_parameter<const std::ranges::range_value_t<range_type>&>                                                                          \
    [[nodiscard]] db_predicate name(range_type&& values) const {                                                                             \
        using element_type = std::remove_cv_t<std::ranges::range_value_t<range_type>>;                                                       \
        return compare_array(detail::db_binary_op::op, std::span<const element_type>(std::ranges::data(values), std::ranges::size(values))); \
    }
    RUVIA_DETAIL_PG_ARRAY_OP(array_contains, array_contains)
    RUVIA_DETAIL_PG_ARRAY_OP(array_contained_by, array_contained_by)
    RUVIA_DETAIL_PG_ARRAY_OP(array_overlap, array_overlap)
#undef RUVIA_DETAIL_PG_ARRAY_OP

    [[nodiscard]] db_predicate json_contains(std::string_view json_text) const {
        return pg_expr::json_contains(this->to_expr(), json_text);
    }
    [[nodiscard]] db_predicate json_contained_by(std::string_view json_text) const {
        return pg_expr::json_contained_by(this->to_expr(), json_text);
    }
    [[nodiscard]] db_predicate json_has_key(std::string_view key) const {
        return pg_expr::json_has_key(this->to_expr(), key);
    }
    [[nodiscard]] db_predicate json_has_any_key(argument_list<std::string_view> keys) const {
        return pg_expr::json_has_any_key(this->to_expr(), keys.span());
    }
    template <std::ranges::contiguous_range range_type>
        requires std::ranges::sized_range<range_type> && std::same_as<std::remove_cv_t<std::ranges::range_value_t<range_type>>, std::string>
    [[nodiscard]] db_predicate json_has_any_key(const range_type& keys) const {
        return detail::pg_json_has_string_keys(this->to_expr(), detail::db_binary_op::json_has_any_key, std::span<const std::string>(std::ranges::data(keys), std::ranges::size(keys)));
    }
    [[nodiscard]] db_predicate json_has_all_keys(argument_list<std::string_view> keys) const {
        return pg_expr::json_has_all_keys(this->to_expr(), keys.span());
    }
    template <std::ranges::contiguous_range range_type>
        requires std::ranges::sized_range<range_type> && std::same_as<std::remove_cv_t<std::ranges::range_value_t<range_type>>, std::string>
    [[nodiscard]] db_predicate json_has_all_keys(const range_type& keys) const {
        return detail::pg_json_has_string_keys(this->to_expr(), detail::db_binary_op::json_has_all_keys, std::span<const std::string>(std::ranges::data(keys), std::ranges::size(keys)));
    }
    [[nodiscard]] db_predicate json_text_equals(std::string_view key, std::string_view value) const {
        return pg_expr::json_text_equals(this->to_expr(), key, value);
    }
    [[nodiscard]] db_predicate json_path_text_equals(argument_list<std::string_view> path, std::string_view value) const {
        return pg_expr::json_path_text_equals(this->to_expr(), path.span(), value);
    }

private:
    template <typename t_type>
    [[nodiscard]] db_predicate compare_array(detail::db_binary_op op, std::span<const t_type> values) const {
        static_assert(detail::is_db_array_v<raw_value_type>, "array predicates require an array column");
        using item_type = typename detail::is_db_array<raw_value_type>::value_type;
        constexpr bool has_enum_name = !column_type::options.enum_name_.view().empty();
        constexpr auto type = has_enum_name
            ? db_data_type::inferred
            : (column_type::options.data_type_ == db_data_type::inferred || column_type::options.data_type_ == db_data_type::array
                      ? detail::db_entity_type_traits<item_type>::data_type
                      : column_type::options.data_type_);
        const db_type_definition array_type{
            .data_type_ = type,
            .custom_name_ = column_type::options.enum_name_.view(),
            .length_ = column_type::options.length_,
            .precision_ = column_type::options.precision_,
            .scale_ = column_type::options.scale_,
            .array_ = true,
        };
        return db_predicate(detail::db_owned_expression::make_array_op(this->to_expr().owned(), op, values, array_type));
    }
};

namespace detail {
template <typename e_type, fixed_string field_name>
inline constexpr bool is_db_field_reference_v<pg_field_reference<e_type, field_name>> = true;
}  // namespace detail

template <db_entity e_type, fixed_string field_name>
[[nodiscard]] constexpr pg_field_reference<e_type, field_name> pg_column(db_field_reference<e_type, field_name> column) noexcept {
    return pg_field_reference<e_type, field_name>(column);
}

template <db_entity e_type, fixed_string field_name>
[[nodiscard]] constexpr pg_field_reference<e_type, field_name> pg_column(borrowed_text alias = {}) noexcept {
    return pg_field_reference<e_type, field_name>(alias);
}

// PostgreSQL query builder exposing PostgreSQL-exclusive clauses (DISTINCT ON,
// table functions, FULL JOIN, row lock OF/NO KEY UPDATE/KEY SHARE, MATERIALIZED
// CTEs, INTERSECT/EXCEPT ALL, UPDATE FROM, DELETE USING, targeted ON CONFLICT)
// and compiling unconditionally to PostgreSQL.
class pg_query final : public db_query_clauses<pg_query> {
    using base_type = db_query_clauses<pg_query>;

public:
    pg_query() = default;
    explicit pg_query(db_query base) noexcept :
        query_(std::move(base)) {}
    pg_query(const pg_query&) = delete;
    pg_query& operator=(const pg_query&) = delete;
    pg_query(pg_query&&) noexcept = default;
    pg_query& operator=(pg_query&&) noexcept = default;

    [[nodiscard]] pg_query clone() const;
    [[nodiscard]] const db_query& query() const& noexcept RUVIA_LIFETIMEBOUND {
        return query_;
    }
    const db_query& query() const&& = delete;
    [[nodiscard]] operator const db_query&() const& noexcept RUVIA_LIFETIMEBOUND {
        return query_;
    }
    operator const db_query&() const&& = delete;
    [[nodiscard]] db_query take_query() && noexcept {
        return std::move(query_);
    }

    using base_type::combine;
    using base_type::from;
    using base_type::join;
    using base_type::join_using;
    using base_type::lock;
    using base_type::with;

#define RUVIA_DETAIL_PG_FLUENT_DECL(name, params, args) \
    pg_query& name params& RUVIA_LIFETIMEBOUND;         \
    pg_query&& name params&& RUVIA_LIFETIMEBOUND {      \
        return std::move(name args);                    \
    }
#define RUVIA_DETAIL_PG_FLUENT_T(name, params, ...) \
    template <typename source_type>                 \
    pg_query& name params& RUVIA_LIFETIMEBOUND {    \
        return __VA_ARGS__;                         \
    }                                               \
    template <typename source_type>                 \
    pg_query&& name params&& RUVIA_LIFETIMEBOUND {  \
        return std::move(__VA_ARGS__);              \
    }
    RUVIA_DETAIL_PG_FLUENT_T(from, (const db_query_clauses<source_type>& query, std::string_view alias, const pg_source_options& options), from_query(query.target_query(), alias, options))
    RUVIA_DETAIL_PG_FLUENT_T(from, (db_query_clauses<source_type> && query, std::string_view alias, const pg_source_options& options), from_query(std::move(query.target_query()), alias, options))
    RUVIA_DETAIL_PG_FLUENT_DECL(from_function, (const db_expr& function, std::string_view alias, const pg_source_options& options = {}), (function, alias, options))
    RUVIA_DETAIL_PG_FLUENT_DECL(join, (pg_join_type type, std::string_view table, const db_expr& on = {}), (type, table, on))
    RUVIA_DETAIL_PG_FLUENT_DECL(join, (pg_join_type type, std::string_view table, std::string_view alias, const db_expr& on = {}), (type, table, alias, on))
    RUVIA_DETAIL_PG_FLUENT_DECL(join_using, (pg_join_type type, std::string_view table, argument_list<std::string_view> using_columns), (type, table, using_columns.span()))
    RUVIA_DETAIL_PG_FLUENT_DECL(join_using, (pg_join_type type, std::string_view table, std::string_view alias, argument_list<std::string_view> using_columns), (type, table, alias, using_columns.span()))
    RUVIA_DETAIL_PG_FLUENT_T(join, (pg_join_type type, const db_query_clauses<source_type>& query, std::string_view alias, const db_expr& on = {}, const pg_source_options& options = {}), join_query(type, query.target_query(), alias, on, options))
    RUVIA_DETAIL_PG_FLUENT_T(join, (pg_join_type type, db_query_clauses<source_type>&& query, std::string_view alias, const db_expr& on = {}, const pg_source_options& options = {}), join_query(type, std::move(query.target_query()), alias, on, options))
    RUVIA_DETAIL_PG_FLUENT_DECL(join_function, (pg_join_type type, const db_expr& function, std::string_view alias, const db_expr& on = {}, const pg_source_options& options = {}), (type, function, alias, on, options))
    RUVIA_DETAIL_PG_FLUENT_DECL(distinct_on, (argument_list<db_expr> expressions), (expressions.span()))
    RUVIA_DETAIL_PG_FLUENT_DECL(lock, (const pg_lock_options& options), (options))
    RUVIA_DETAIL_PG_FLUENT_T(with, (std::string_view name, const db_query_clauses<source_type>& query, const pg_cte_options& options), with_query(name, query.target_query(), options))
    RUVIA_DETAIL_PG_FLUENT_T(with, (std::string_view name, db_query_clauses<source_type>&& query, const pg_cte_options& options), with_query(name, std::move(query.target_query()), options))
    RUVIA_DETAIL_PG_FLUENT_T(combine, (pg_set_operation operation, const db_query_clauses<source_type>& query), combine_query(operation, query.target_query()))
    RUVIA_DETAIL_PG_FLUENT_T(combine, (pg_set_operation operation, db_query_clauses<source_type>&& query), combine_query(operation, std::move(query.target_query())))
    RUVIA_DETAIL_PG_FLUENT_DECL(on_conflict, (pg_conflict_options conflict), (std::move(conflict)))
    RUVIA_DETAIL_PG_FLUENT_DECL(update_from, (std::string_view table, std::string_view alias = {}), (table, alias))
    RUVIA_DETAIL_PG_FLUENT_T(update_from, (const db_query_clauses<source_type>& query, std::string_view alias), update_from_query(query.target_query(), alias))
    RUVIA_DETAIL_PG_FLUENT_DECL(delete_using, (std::string_view table, std::string_view alias = {}), (table, alias))
    RUVIA_DETAIL_PG_FLUENT_T(delete_using, (const db_query_clauses<source_type>& query, std::string_view alias), delete_using_query(query.target_query(), alias))
#undef RUVIA_DETAIL_PG_FLUENT_T
#undef RUVIA_DETAIL_PG_FLUENT_DECL

    [[nodiscard]] db_statement compile(db_parameter_mode mode = db_parameter_mode::bound) const;

private:
    template <typename>
    friend class db_query_clauses;

    pg_query& from_query(const db_query& source, std::string_view alias, const pg_source_options& options) &;
    pg_query& from_query(db_query&& source, std::string_view alias, const pg_source_options& options) &;
    pg_query& join_query(pg_join_type type, const db_query& source, std::string_view alias, const db_expr& on, const pg_source_options& options) &;
    pg_query& join_query(pg_join_type type, db_query&& source, std::string_view alias, const db_expr& on, const pg_source_options& options) &;
    pg_query& with_query(std::string_view name, const db_query& source, const pg_cte_options& options) &;
    pg_query& with_query(std::string_view name, db_query&& source, const pg_cte_options& options) &;
    pg_query& combine_query(pg_set_operation operation, const db_query& source) &;
    pg_query& combine_query(pg_set_operation operation, db_query&& source) &;
    pg_query& update_from_query(const db_query& source, std::string_view alias) &;
    pg_query& delete_using_query(const db_query& source, std::string_view alias) &;

    [[nodiscard]] db_query& target_query() noexcept {
        return query_;
    }
    [[nodiscard]] const db_query& target_query() const noexcept {
        return query_;
    }

    db_query query_;
};

// PostgreSQL NOTIFY, advisory locks, and server-side cursors operating
// directly on db_executor, db_transaction, and db_connection handles.
// Per-operation deadlines, cancellation tokens, and statement policies are
// inherited from handle.with_options(...) / handle.with_statement_policy(...).
[[nodiscard]] task<void> pg_notify(const db_executor& db, std::string_view channel, std::string_view payload = {});
[[nodiscard]] task<void> pg_notify(const db_transaction& tx, std::string_view channel, std::string_view payload = {});
[[nodiscard]] task<void> pg_notify(const db_connection& conn, std::string_view channel, std::string_view payload = {});

[[nodiscard]] task<void> pg_advisory_xact_lock(const db_transaction& tx, std::int64_t key);
[[nodiscard]] task<void> pg_advisory_xact_lock(const db_transaction& tx, std::int32_t class_id, std::int32_t object_id);
[[nodiscard]] task<void> pg_advisory_xact_lock(const db_transaction& tx, std::string_view key, std::int64_t seed = 0);
[[nodiscard]] task<bool> pg_try_advisory_xact_lock(const db_transaction& tx, std::int64_t key);
[[nodiscard]] task<bool> pg_try_advisory_xact_lock(const db_transaction& tx, std::int32_t class_id, std::int32_t object_id);
[[nodiscard]] task<bool> pg_try_advisory_xact_lock(const db_transaction& tx, std::string_view key, std::int64_t seed = 0);

[[nodiscard]] task<void> pg_advisory_lock(const db_connection& conn, std::int64_t key);
[[nodiscard]] task<void> pg_advisory_lock(const db_connection& conn, std::int32_t class_id, std::int32_t object_id);
[[nodiscard]] task<void> pg_advisory_lock(const db_connection& conn, std::string_view key, std::int64_t seed = 0);
[[nodiscard]] task<bool> pg_try_advisory_lock(const db_connection& conn, std::int64_t key);
[[nodiscard]] task<bool> pg_try_advisory_lock(const db_connection& conn, std::int32_t class_id, std::int32_t object_id);
[[nodiscard]] task<bool> pg_try_advisory_lock(const db_connection& conn, std::string_view key, std::int64_t seed = 0);
[[nodiscard]] task<bool> pg_advisory_unlock(const db_connection& conn, std::int64_t key);
[[nodiscard]] task<bool> pg_advisory_unlock(const db_connection& conn, std::int32_t class_id, std::int32_t object_id);
[[nodiscard]] task<bool> pg_advisory_unlock(const db_connection& conn, std::string_view key, std::int64_t seed = 0);
[[nodiscard]] task<void> pg_advisory_unlock_all(const db_connection& conn);

[[nodiscard]] task<void> pg_declare_cursor(const db_transaction& tx, std::string_view name, std::string_view sql, std::span<const db_value> params = {}, pg_cursor_scroll scroll = pg_cursor_scroll::no_scroll);
void pg_declare_cursor(const db_transaction&, std::string_view, std::string_view, std::initializer_list<db_value>, pg_cursor_scroll = pg_cursor_scroll::no_scroll) = delete;
[[nodiscard]] task<void> pg_declare_cursor(const db_transaction& tx, std::string_view name, const db_query& query, pg_cursor_scroll scroll = pg_cursor_scroll::no_scroll);
[[nodiscard]] inline task<void> pg_declare_cursor(const db_transaction& tx, std::string_view name, const pg_query& query, pg_cursor_scroll scroll = pg_cursor_scroll::no_scroll) {
    return pg_declare_cursor(tx, name, query.query(), scroll);
}
[[nodiscard]] task<db_rows> pg_fetch_cursor(const db_transaction& tx, std::string_view name, pg_cursor_count count = pg_cursor_count{1});
[[nodiscard]] task<void> pg_close_cursor(const db_transaction& tx, std::string_view name);

struct pg_unnest_insert_options final {
    std::optional<pg_conflict_options> on_conflict_{};
    bool returning_all_{false};
    std::vector<std::string> returning_columns_{};
};

// Typed multi-column PostgreSQL UNNEST batch builder for high-throughput bulk
// inserts / upserts: encodes each column as one PostgreSQL array parameter
// (`$1::bigint[], $2::text[], ...`) to avoid N*M parameter explosion.
class pg_unnest_batch final {
public:
    pg_unnest_batch() = default;

    // Appends one column of length N. Every column added to a batch must have
    // the same non-zero row count. `pg_type` is the PostgreSQL scalar element
    // type name (e.g. "bigint", "text", "timestamptz", "uuid", "double precision").
    pg_unnest_batch& add_column(std::string_view column_name, std::string_view pg_type, std::span<const db_value> values) & RUVIA_LIFETIMEBOUND;

    template <typename t_type>
        requires(!std::same_as<std::remove_cvref_t<t_type>, db_value> && db_parameter<const t_type&>)
    pg_unnest_batch& add_column(std::string_view column_name, std::string_view pg_type, std::span<const t_type> values) & RUVIA_LIFETIMEBOUND {
        std::vector<db_value> encoded;
        encoded.reserve(values.size());
        for (const auto& item : values) {
            encoded.push_back(detail::make_immediate_db_parameter(item));
        }
        return add_column(column_name, pg_type, std::span<const db_value>(encoded));
    }

    [[nodiscard]] std::size_t row_count() const noexcept {
        return row_count_;
    }
    [[nodiscard]] std::size_t column_count() const noexcept {
        return columns_.size();
    }
    [[nodiscard]] bool empty() const noexcept {
        return columns_.empty();
    }

    // Renders `unnest($<first>::<type>[], ...) AS t("col1", "col2", ...)`.
    [[nodiscard]] std::string unnest_sql(std::size_t first_param = 1) const;
    // Compiles `INSERT INTO <table> ("col1", ...) SELECT "col1", ... FROM unnest(...) AS t(...) [ON CONFLICT ...] [RETURNING ...]`
    // together with its bound array parameters into a ready-to-execute db_statement.
    [[nodiscard]] db_statement compile_insert(std::string_view table, const pg_unnest_insert_options& options = {}) const;
    // Convenience SQL-only view of compile_insert().
    [[nodiscard]] std::string insert_into_sql(std::string_view table, const pg_unnest_insert_options& options = {}) const;

    // One db_value parameter (PostgreSQL text array literal) per column, in order.
    [[nodiscard]] std::span<const db_value> params() const& noexcept RUVIA_LIFETIMEBOUND {
        return params_;
    }
    std::span<const db_value> params() const&& = delete;

private:
    struct column_meta final {
        std::string name_;
        std::string pg_type_;
    };

    std::size_t row_count_{0};
    std::vector<column_meta> columns_;
    std::vector<db_value> params_;
};

}  // namespace ruvia

#endif  // RUVIA_ENABLE_POSTGRESQL
