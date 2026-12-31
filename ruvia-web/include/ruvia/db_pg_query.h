#pragma once

#ifdef RUVIA_ENABLE_POSTGRESQL

#include <concepts>
#include <cstdint>
#include <initializer_list>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

#include "ruvia/borrowed_text.h"
#include "ruvia/db_entity.h"
#include "ruvia/db_executor.h"
#include "ruvia/db_expr.h"
#include "ruvia/db_pg_types.h"
#include "ruvia/db_query.h"
#include "ruvia/entity_storage.h"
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
class pg_field_reference final {
    static_assert(db_entity<e_type>, "PostgreSQL field references require a DB entity");
    static_assert(e_type::template column_index<field_name>() < std::tuple_size_v<typename e_type::columns_type>);
    using column_type = std::tuple_element_t<e_type::template column_index<field_name>(), typename e_type::columns_type>;
    using raw_value_type = typename column_type::value_type;
    static constexpr bool is_array = detail::is_std_vector<raw_value_type>::value;

    template <typename t_type, bool array = is_array>
    struct array_item_traits {
        using scalar_type = void;
        using in_type = void;
    };
    template <typename t_type>
    struct array_item_traits<t_type, true> {
        using item_type = typename detail::is_std_vector<t_type>::value_type;
        using scalar_type = typename detail::db_entity_type_traits<item_type>::value_type;
        using in_type = detail::entity_in_value_type<scalar_type>;
    };

public:
    using entity_type = e_type;
    using array_in_value_type = typename array_item_traits<raw_value_type>::in_type;

    constexpr pg_field_reference() noexcept = default;
    explicit constexpr pg_field_reference(borrowed_text alias) noexcept :
        field_(alias) {}
    explicit constexpr pg_field_reference(db_field_reference<e_type, field_name> field) noexcept :
        field_(field) {}

    [[nodiscard]] constexpr db_field_reference<e_type, field_name> field() const noexcept {
        return field_;
    }
    [[nodiscard]] static constexpr std::string_view name() noexcept {
        return field_name.view();
    }
    [[nodiscard]] static constexpr std::string_view table_name() noexcept {
        return e_type::table_name();
    }
    [[nodiscard]] constexpr std::string_view alias() const noexcept {
        return field_.alias();
    }
    [[nodiscard]] constexpr pg_field_reference with_alias(borrowed_text alias) const noexcept {
        return pg_field_reference(alias);
    }
    [[nodiscard]] db_expr to_expr() const {
        return field_.to_expr();
    }
    [[nodiscard]] operator db_expr() const {
        return field_.to_expr();
    }
    [[nodiscard]] constexpr operator db_field_reference<e_type, field_name>() const noexcept {
        return field_;
    }

    [[nodiscard]] db_predicate ilike(std::string_view pattern) const {
        return pg_expr::ilike(to_expr(), pattern);
    }
    [[nodiscard]] db_predicate not_ilike(std::string_view pattern) const {
        return pg_expr::not_ilike(to_expr(), pattern);
    }
    [[nodiscard]] db_predicate regex(std::string_view pattern) const {
        return pg_expr::regex(to_expr(), pattern);
    }
    [[nodiscard]] db_predicate iregex(std::string_view pattern) const {
        return pg_expr::iregex(to_expr(), pattern);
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
        return pg_expr::json_contains(to_expr(), json_text);
    }
    [[nodiscard]] db_predicate json_contained_by(std::string_view json_text) const {
        return pg_expr::json_contained_by(to_expr(), json_text);
    }
    [[nodiscard]] db_predicate json_has_key(std::string_view key) const {
        return pg_expr::json_has_key(to_expr(), key);
    }
    [[nodiscard]] db_predicate json_has_any_key(argument_list<std::string_view> keys) const {
        return pg_expr::json_has_any_key(to_expr(), keys.span());
    }
    template <std::ranges::contiguous_range range_type>
        requires std::ranges::sized_range<range_type> && std::same_as<std::remove_cv_t<std::ranges::range_value_t<range_type>>, std::string>
    [[nodiscard]] db_predicate json_has_any_key(const range_type& keys) const {
        return detail::pg_json_has_string_keys(to_expr(), detail::db_binary_op::json_has_any_key, std::span<const std::string>(std::ranges::data(keys), std::ranges::size(keys)));
    }
    [[nodiscard]] db_predicate json_has_all_keys(argument_list<std::string_view> keys) const {
        return pg_expr::json_has_all_keys(to_expr(), keys.span());
    }
    template <std::ranges::contiguous_range range_type>
        requires std::ranges::sized_range<range_type> && std::same_as<std::remove_cv_t<std::ranges::range_value_t<range_type>>, std::string>
    [[nodiscard]] db_predicate json_has_all_keys(const range_type& keys) const {
        return detail::pg_json_has_string_keys(to_expr(), detail::db_binary_op::json_has_all_keys, std::span<const std::string>(std::ranges::data(keys), std::ranges::size(keys)));
    }
    [[nodiscard]] db_predicate json_text_equals(std::string_view key, std::string_view value) const {
        return pg_expr::json_text_equals(to_expr(), key, value);
    }
    [[nodiscard]] db_predicate json_path_text_equals(argument_list<std::string_view> path, std::string_view value) const {
        return pg_expr::json_path_text_equals(to_expr(), path.span(), value);
    }

private:
    template <typename t_type>
    [[nodiscard]] db_predicate compare_array(detail::db_binary_op op, std::span<const t_type> values) const {
        static_assert(detail::is_std_vector<raw_value_type>::value, "array predicates require an array column");
        using item_type = typename detail::is_std_vector<raw_value_type>::value_type;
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
        return db_predicate(detail::db_owned_expression::make_array_op(to_expr().owned(), op, values, array_type));
    }

    db_field_reference<e_type, field_name> field_{};
};

namespace detail {
template <typename e_type, fixed_string field_name>
inline constexpr bool is_db_field_reference_v<pg_field_reference<e_type, field_name>> = true;
}  // namespace detail

template <typename e_type, fixed_string field_name>
[[nodiscard]] constexpr pg_field_reference<e_type, field_name> pg_column(db_field_reference<e_type, field_name> column) noexcept {
    return pg_field_reference<e_type, field_name>(column);
}

template <typename e_type, fixed_string field_name>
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
    using base_type::join;
    using base_type::join_using;

#define RUVIA_DETAIL_PG_FLUENT_DECL(name, params, args) \
    pg_query& name params& RUVIA_LIFETIMEBOUND;         \
    pg_query&& name params&& RUVIA_LIFETIMEBOUND {      \
        return std::move(name args);                    \
    }
#define RUVIA_DETAIL_PG_FLUENT_INLINE(name, params, ...) \
    pg_query& name params& RUVIA_LIFETIMEBOUND {         \
        return __VA_ARGS__;                              \
    }                                                    \
    pg_query&& name params&& RUVIA_LIFETIMEBOUND {       \
        return std::move(__VA_ARGS__);                   \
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
    RUVIA_DETAIL_PG_FLUENT_INLINE(from, (std::string_view table, std::string_view alias = {}), base_type::from(table, alias))
    RUVIA_DETAIL_PG_FLUENT_T(from, (const db_query_clauses<source_type>& query, std::string_view alias, const pg_source_options& options = {}), from_query(query.target_query(), alias, options))
    RUVIA_DETAIL_PG_FLUENT_T(from, (db_query_clauses<source_type> && query, std::string_view alias, const pg_source_options& options = {}), from_query(std::move(query.target_query()), alias, options))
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
    RUVIA_DETAIL_PG_FLUENT_T(with, (std::string_view name, const db_query_clauses<source_type>& query, const pg_cte_options& options = {}), with_query(name, query.target_query(), options))
    RUVIA_DETAIL_PG_FLUENT_T(with, (std::string_view name, db_query_clauses<source_type>&& query, const pg_cte_options& options = {}), with_query(name, std::move(query.target_query()), options))
    RUVIA_DETAIL_PG_FLUENT_T(combine, (pg_set_operation operation, const db_query_clauses<source_type>& query), combine_query(operation, query.target_query()))
    RUVIA_DETAIL_PG_FLUENT_T(combine, (pg_set_operation operation, db_query_clauses<source_type>&& query), combine_query(operation, std::move(query.target_query())))
    RUVIA_DETAIL_PG_FLUENT_DECL(on_conflict, (pg_conflict_options conflict), (std::move(conflict)))
    RUVIA_DETAIL_PG_FLUENT_DECL(update_from, (std::string_view table, std::string_view alias = {}), (table, alias))
    RUVIA_DETAIL_PG_FLUENT_T(update_from, (const db_query_clauses<source_type>& query, std::string_view alias), update_from_query(query.target_query(), alias))
    RUVIA_DETAIL_PG_FLUENT_DECL(delete_using, (std::string_view table, std::string_view alias = {}), (table, alias))
    RUVIA_DETAIL_PG_FLUENT_T(delete_using, (const db_query_clauses<source_type>& query, std::string_view alias), delete_using_query(query.target_query(), alias))
#undef RUVIA_DETAIL_PG_FLUENT_T
#undef RUVIA_DETAIL_PG_FLUENT_INLINE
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

// PostgreSQL executor handle owning a db_executor by value. Verifies on
// construction that the target database alias uses PostgreSQL.
class pg_executor final {
public:
    explicit pg_executor(db_executor executor);

    [[nodiscard]] const db_executor& executor() const& noexcept RUVIA_LIFETIMEBOUND {
        return executor_;
    }
    const db_executor& executor() const&& = delete;
    [[nodiscard]] db_executor take_executor() && noexcept {
        return std::move(executor_);
    }

    [[nodiscard]] pg_executor with_options(operation_options options) const {
        return pg_executor(executor_.with_options(std::move(options)));
    }
    [[nodiscard]] pg_executor with_statement_policy(db_statement_policy policy) const {
        return pg_executor(executor_.with_statement_policy(policy));
    }

    [[nodiscard]] task<void> notify(std::string_view channel, std::string_view payload = {}, operation_options options = {}) const;

private:
    db_executor executor_;
};

// The option snapshot follows the transaction state across owner moves.
// Construction verifies the driver; each operation checks state liveness.
class pg_transaction final {
public:
    explicit pg_transaction(db_transaction& transaction);
    pg_transaction(db_transaction&&) = delete;
    pg_transaction(const db_transaction&&) = delete;
    explicit pg_transaction(const db_transaction_operations& operations);

    [[nodiscard]] pg_transaction with_options(operation_options options) const;
    [[nodiscard]] pg_transaction with_statement_policy(db_statement_policy policy) const;

    [[nodiscard]] task<void> notify(std::string_view channel, std::string_view payload = {}, operation_options options = {}) const;
    [[nodiscard]] task<void> advisory_lock(std::int64_t key, operation_options options = {}) const;
    [[nodiscard]] task<void> advisory_lock(std::int32_t class_id, std::int32_t object_id, operation_options options = {}) const;
    [[nodiscard]] task<void> advisory_lock(std::string_view key, std::int64_t seed = 0, operation_options options = {}) const;
    [[nodiscard]] task<bool> try_advisory_lock(std::int64_t key, operation_options options = {}) const;
    [[nodiscard]] task<bool> try_advisory_lock(std::int32_t class_id, std::int32_t object_id, operation_options options = {}) const;
    [[nodiscard]] task<bool> try_advisory_lock(std::string_view key, std::int64_t seed = 0, operation_options options = {}) const;
    [[nodiscard]] task<void> declare_cursor(std::string_view name, std::string_view sql, std::span<const db_value> params = {}, pg_cursor_scroll scroll = pg_cursor_scroll::no_scroll, operation_options options = {}) const;
    void declare_cursor(std::string_view, std::string_view, std::initializer_list<db_value>, pg_cursor_scroll = pg_cursor_scroll::no_scroll, operation_options = {}) const = delete;
    [[nodiscard]] task<void> declare_cursor(std::string_view name, const db_query& query, pg_cursor_scroll scroll = pg_cursor_scroll::no_scroll, operation_options options = {}) const;
    [[nodiscard]] task<void> declare_cursor(std::string_view name, const pg_query& query, pg_cursor_scroll scroll = pg_cursor_scroll::no_scroll, operation_options options = {}) const {
        return declare_cursor(name, query.query(), scroll, std::move(options));
    }
    [[nodiscard]] task<db_rows> fetch_cursor(std::string_view name, pg_cursor_count count = pg_cursor_count{1}, operation_options options = {}) const;
    [[nodiscard]] task<void> close_cursor(std::string_view name, operation_options options = {}) const;

private:
    db_transaction_operations operations_;
};

// PostgreSQL session-level operations on a dedicated non-transactional
// db_session (session-scoped advisory locks and NOTIFY).
class pg_session final {
public:
    explicit pg_session(db_session& session);
    pg_session(db_session&&) = delete;
    pg_session(const db_session&&) = delete;
    explicit pg_session(const db_session_operations& operations);

    [[nodiscard]] pg_session with_options(operation_options options) const;
    [[nodiscard]] pg_session with_statement_policy(db_statement_policy policy) const;

    [[nodiscard]] task<void> notify(std::string_view channel, std::string_view payload = {}, operation_options options = {}) const;
    [[nodiscard]] task<void> advisory_lock(std::int64_t key, operation_options options = {}) const;
    [[nodiscard]] task<void> advisory_lock(std::int32_t class_id, std::int32_t object_id, operation_options options = {}) const;
    [[nodiscard]] task<void> advisory_lock(std::string_view key, std::int64_t seed = 0, operation_options options = {}) const;
    [[nodiscard]] task<bool> try_advisory_lock(std::int64_t key, operation_options options = {}) const;
    [[nodiscard]] task<bool> try_advisory_lock(std::int32_t class_id, std::int32_t object_id, operation_options options = {}) const;
    [[nodiscard]] task<bool> try_advisory_lock(std::string_view key, std::int64_t seed = 0, operation_options options = {}) const;
    [[nodiscard]] task<bool> advisory_unlock(std::int64_t key, operation_options options = {}) const;
    [[nodiscard]] task<bool> advisory_unlock(std::int32_t class_id, std::int32_t object_id, operation_options options = {}) const;
    [[nodiscard]] task<bool> advisory_unlock(std::string_view key, std::int64_t seed = 0, operation_options options = {}) const;
    [[nodiscard]] task<void> advisory_unlock_all(operation_options options = {}) const;

private:
    db_session_operations operations_;
};

struct pg_unnest_conflict_options final {
    // Specify either target_columns_ (ON CONFLICT ("c1", ...)) or
    // constraint_name_ (ON CONFLICT ON CONSTRAINT "name"), or neither when
    // do_nothing_ is true (ON CONFLICT DO NOTHING).
    std::vector<std::string> target_columns_{};
    std::string constraint_name_{};
    bool do_nothing_{false};
    // When !do_nothing_, updates these columns from EXCLUDED.<col>. If empty,
    // updates every batch column not in target_columns_.
    std::vector<std::string> update_columns_{};
};

struct pg_unnest_insert_options final {
    std::optional<pg_unnest_conflict_options> on_conflict_{};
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
    // Renders `INSERT INTO <table> ("col1", ...) SELECT "col1", ... FROM unnest(...) AS t(...) [ON CONFLICT ...] [RETURNING ...]`.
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
