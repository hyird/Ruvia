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

    [[nodiscard]] db_predicate array_contains(argument_list<std::conditional_t<is_array, array_in_value_type, int>> values) const
        requires is_array
    {
        return compare_array(detail::db_binary_op::array_contains, values.span());
    }
    template <std::ranges::contiguous_range range_type>
        requires is_array && std::ranges::sized_range<range_type> &&
        (!std::same_as<std::remove_cv_t<std::ranges::range_value_t<range_type>>, array_in_value_type>) &&
        db_parameter<const std::ranges::range_value_t<range_type>&>
    [[nodiscard]] db_predicate array_contains(range_type&& values) const {
        using element_type = std::remove_cv_t<std::ranges::range_value_t<range_type>>;
        return compare_array(detail::db_binary_op::array_contains, std::span<const element_type>(std::ranges::data(values), std::ranges::size(values)));
    }
    [[nodiscard]] db_predicate array_contained_by(argument_list<std::conditional_t<is_array, array_in_value_type, int>> values) const
        requires is_array
    {
        return compare_array(detail::db_binary_op::array_contained_by, values.span());
    }
    template <std::ranges::contiguous_range range_type>
        requires is_array && std::ranges::sized_range<range_type> &&
        (!std::same_as<std::remove_cv_t<std::ranges::range_value_t<range_type>>, array_in_value_type>) &&
        db_parameter<const std::ranges::range_value_t<range_type>&>
    [[nodiscard]] db_predicate array_contained_by(range_type&& values) const {
        using element_type = std::remove_cv_t<std::ranges::range_value_t<range_type>>;
        return compare_array(detail::db_binary_op::array_contained_by, std::span<const element_type>(std::ranges::data(values), std::ranges::size(values)));
    }
    [[nodiscard]] db_predicate array_overlap(argument_list<std::conditional_t<is_array, array_in_value_type, int>> values) const
        requires is_array
    {
        return compare_array(detail::db_binary_op::array_overlap, values.span());
    }
    template <std::ranges::contiguous_range range_type>
        requires is_array && std::ranges::sized_range<range_type> &&
        (!std::same_as<std::remove_cv_t<std::ranges::range_value_t<range_type>>, array_in_value_type>) &&
        db_parameter<const std::ranges::range_value_t<range_type>&>
    [[nodiscard]] db_predicate array_overlap(range_type&& values) const {
        using element_type = std::remove_cv_t<std::ranges::range_value_t<range_type>>;
        return compare_array(detail::db_binary_op::array_overlap, std::span<const element_type>(std::ranges::data(values), std::ranges::size(values)));
    }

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

    pg_query& from(std::string_view table, std::string_view alias = {}) & RUVIA_LIFETIMEBOUND;
    pg_query&& from(std::string_view table, std::string_view alias = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(from(table, alias));
    }
    template <typename source_type>
    pg_query& from(const db_query_clauses<source_type>& query, std::string_view alias, const pg_source_options& options = {}) & RUVIA_LIFETIMEBOUND {
        return from_query(query.target_query(), alias, options);
    }
    template <typename source_type>
    pg_query&& from(const db_query_clauses<source_type>& query, std::string_view alias, const pg_source_options& options = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(from(query, alias, options));
    }
    template <typename source_type>
    pg_query& from(db_query_clauses<source_type>&& query, std::string_view alias, const pg_source_options& options = {}) & RUVIA_LIFETIMEBOUND {
        return from_query(std::move(query.target_query()), alias, options);
    }
    template <typename source_type>
    pg_query&& from(db_query_clauses<source_type>&& query, std::string_view alias, const pg_source_options& options = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(from(std::move(query), alias, options));
    }
    pg_query& from_function(const db_expr& function, std::string_view alias, const pg_source_options& options = {}) & RUVIA_LIFETIMEBOUND;
    pg_query&& from_function(const db_expr& function, std::string_view alias, const pg_source_options& options = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(from_function(function, alias, options));
    }
    pg_query& join(pg_join_type type, std::string_view table, const db_expr& on = {}) & RUVIA_LIFETIMEBOUND;
    pg_query&& join(pg_join_type type, std::string_view table, const db_expr& on = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(join(type, table, on));
    }
    pg_query& join(pg_join_type type, std::string_view table, std::string_view alias, const db_expr& on = {}) & RUVIA_LIFETIMEBOUND;
    pg_query&& join(pg_join_type type, std::string_view table, std::string_view alias, const db_expr& on = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(join(type, table, alias, on));
    }
    pg_query& join_using(pg_join_type type, std::string_view table, argument_list<std::string_view> using_columns) & RUVIA_LIFETIMEBOUND;
    pg_query&& join_using(pg_join_type type, std::string_view table, argument_list<std::string_view> using_columns) && RUVIA_LIFETIMEBOUND {
        return std::move(join_using(type, table, using_columns.span()));
    }
    pg_query& join_using(pg_join_type type, std::string_view table, std::string_view alias, argument_list<std::string_view> using_columns) & RUVIA_LIFETIMEBOUND;
    pg_query&& join_using(pg_join_type type, std::string_view table, std::string_view alias, argument_list<std::string_view> using_columns) && RUVIA_LIFETIMEBOUND {
        return std::move(join_using(type, table, alias, using_columns.span()));
    }
    template <typename source_type>
    pg_query& join(pg_join_type type, const db_query_clauses<source_type>& query, std::string_view alias, const db_expr& on = {}, const pg_source_options& options = {}) & RUVIA_LIFETIMEBOUND {
        return join_query(type, query.target_query(), alias, on, options);
    }
    template <typename source_type>
    pg_query&& join(pg_join_type type, const db_query_clauses<source_type>& query, std::string_view alias, const db_expr& on = {}, const pg_source_options& options = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(join(type, query, alias, on, options));
    }
    template <typename source_type>
    pg_query& join(pg_join_type type, db_query_clauses<source_type>&& query, std::string_view alias, const db_expr& on = {}, const pg_source_options& options = {}) & RUVIA_LIFETIMEBOUND {
        return join_query(type, std::move(query.target_query()), alias, on, options);
    }
    template <typename source_type>
    pg_query&& join(pg_join_type type, db_query_clauses<source_type>&& query, std::string_view alias, const db_expr& on = {}, const pg_source_options& options = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(join(type, std::move(query), alias, on, options));
    }
    pg_query& join_function(pg_join_type type, const db_expr& function, std::string_view alias, const db_expr& on = {}, const pg_source_options& options = {}) & RUVIA_LIFETIMEBOUND;
    pg_query&& join_function(pg_join_type type, const db_expr& function, std::string_view alias, const db_expr& on = {}, const pg_source_options& options = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(join_function(type, function, alias, on, options));
    }
    pg_query& distinct_on(argument_list<db_expr> expressions) & RUVIA_LIFETIMEBOUND;
    pg_query&& distinct_on(argument_list<db_expr> expressions) && RUVIA_LIFETIMEBOUND {
        return std::move(distinct_on(expressions.span()));
    }
    pg_query& lock(const pg_lock_options& options) & RUVIA_LIFETIMEBOUND;
    pg_query&& lock(const pg_lock_options& options) && RUVIA_LIFETIMEBOUND {
        return std::move(lock(options));
    }
    template <typename source_type>
    pg_query& with(std::string_view name, const db_query_clauses<source_type>& query, const pg_cte_options& options = {}) & RUVIA_LIFETIMEBOUND {
        return with_query(name, query.target_query(), options);
    }
    template <typename source_type>
    pg_query&& with(std::string_view name, const db_query_clauses<source_type>& query, const pg_cte_options& options = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(with(name, query, options));
    }
    template <typename source_type>
    pg_query& with(std::string_view name, db_query_clauses<source_type>&& query, const pg_cte_options& options = {}) & RUVIA_LIFETIMEBOUND {
        return with_query(name, std::move(query.target_query()), options);
    }
    template <typename source_type>
    pg_query&& with(std::string_view name, db_query_clauses<source_type>&& query, const pg_cte_options& options = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(with(name, std::move(query), options));
    }
    template <typename source_type>
    pg_query& combine(pg_set_operation operation, const db_query_clauses<source_type>& query) & RUVIA_LIFETIMEBOUND {
        return combine_query(operation, query.target_query());
    }
    template <typename source_type>
    pg_query&& combine(pg_set_operation operation, const db_query_clauses<source_type>& query) && RUVIA_LIFETIMEBOUND {
        return std::move(combine(operation, query));
    }
    template <typename source_type>
    pg_query& combine(pg_set_operation operation, db_query_clauses<source_type>&& query) & RUVIA_LIFETIMEBOUND {
        return combine_query(operation, std::move(query.target_query()));
    }
    template <typename source_type>
    pg_query&& combine(pg_set_operation operation, db_query_clauses<source_type>&& query) && RUVIA_LIFETIMEBOUND {
        return std::move(combine(operation, std::move(query)));
    }
    pg_query& on_conflict(const pg_conflict_options& conflict) & RUVIA_LIFETIMEBOUND;
    pg_query&& on_conflict(const pg_conflict_options& conflict) && RUVIA_LIFETIMEBOUND {
        return std::move(on_conflict(conflict));
    }
    pg_query& update_from(std::string_view table, std::string_view alias = {}) & RUVIA_LIFETIMEBOUND;
    pg_query&& update_from(std::string_view table, std::string_view alias = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(update_from(table, alias));
    }
    template <typename source_type>
    pg_query& update_from(const db_query_clauses<source_type>& query, std::string_view alias) & RUVIA_LIFETIMEBOUND {
        return update_from_query(query.target_query(), alias);
    }
    template <typename source_type>
    pg_query&& update_from(const db_query_clauses<source_type>& query, std::string_view alias) && RUVIA_LIFETIMEBOUND {
        return std::move(update_from(query, alias));
    }
    pg_query& delete_using(std::string_view table, std::string_view alias = {}) & RUVIA_LIFETIMEBOUND;
    pg_query&& delete_using(std::string_view table, std::string_view alias = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(delete_using(table, alias));
    }
    template <typename source_type>
    pg_query& delete_using(const db_query_clauses<source_type>& query, std::string_view alias) & RUVIA_LIFETIMEBOUND {
        return delete_using_query(query.target_query(), alias);
    }
    template <typename source_type>
    pg_query&& delete_using(const db_query_clauses<source_type>& query, std::string_view alias) && RUVIA_LIFETIMEBOUND {
        return std::move(delete_using(query, alias));
    }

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

// Non-owning PostgreSQL transaction adapter borrowing an active db_transaction.
// Verifies on construction that the transaction runs on PostgreSQL.
class pg_transaction final {
public:
    explicit pg_transaction(db_transaction& transaction RUVIA_LIFETIMEBOUND);
    pg_transaction(db_transaction&&) = delete;
    pg_transaction(const db_transaction&&) = delete;
    explicit pg_transaction(const db_transaction_operations& operations RUVIA_LIFETIMEBOUND);
    pg_transaction(db_transaction_operations&&) = delete;
    pg_transaction(const db_transaction_operations&&) = delete;
    pg_transaction(const pg_transaction& other) noexcept;
    pg_transaction& operator=(const pg_transaction&) = delete;
    pg_transaction(pg_transaction&&) = delete;
    pg_transaction& operator=(pg_transaction&&) = delete;
    ~pg_transaction();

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
    pg_transaction(db_transaction& transaction, operation_options options, db_statement_policy statement_policy) noexcept;

    db_transaction* transaction_;
    operation_options options_;
    db_statement_policy statement_policy_;
};

}  // namespace ruvia

#endif  // RUVIA_ENABLE_POSTGRESQL
