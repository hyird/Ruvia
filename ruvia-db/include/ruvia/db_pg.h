#pragma once

#ifdef RUVIA_ENABLE_POSTGRESQL

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "ruvia/borrowed_text.h"
#include "ruvia/checked_integer.h"
#include "ruvia/db_entity.h"
#include "ruvia/db_executor.h"
#include "ruvia/db_migration.h"
#include "ruvia/db_query.h"
#include "ruvia/db_repository.h"
#include "ruvia/db_schema.h"
#include "ruvia/entity_storage.h"
#include "ruvia/fixed_string.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/task.h"

namespace ruvia {

class pg_schema;
class pg_query;

enum class pg_table_lock_mode : std::uint8_t {
    access_share,
    row_share,
    row_exclusive,
    share_update_exclusive,
    share,
    share_row_exclusive,
    exclusive,
    access_exclusive,
};

enum class pg_lock_wait : std::uint8_t {
    wait,
    nowait,
};

enum class pg_drop_behavior : std::uint8_t {
    restrict,
    cascade,
};

enum class pg_column_nullability : std::uint8_t {
    not_null,
    nullable,
};

enum class pg_select_into_mode : std::uint8_t {
    lax,
    strict,
};

enum class pg_jsonb_set_mode : std::uint8_t {
    update_existing_only,
    create_if_missing,
};

enum class pg_cursor_scroll : std::uint8_t {
    no_scroll,
    scroll,
};

struct pg_cursor_count_policy final {
    static constexpr std::uint32_t default_value = 1;
    static constexpr bool implicit_conversion = true;
    static constexpr const char* invalid_value_message = "PostgreSQL cursor fetch count must be in 0..2147483647";

    template <std::integral integer_type>
    [[nodiscard]] static constexpr bool is_valid_value(integer_type value) noexcept {
        return std::cmp_greater_equal(+value, 0) && std::in_range<std::int32_t>(+value);
    }
};

class pg_cursor_count final : public checked_integer<pg_cursor_count, std::uint32_t, pg_cursor_count_policy> {
public:
    using checked_integer::checked_integer;
};

static_assert(std::is_trivially_copyable_v<pg_cursor_count>);
static_assert(sizeof(pg_cursor_count) == sizeof(std::uint32_t));

enum class pg_identity : std::uint8_t {
    none,
    by_default,
    always,
};

enum class pg_index_method : std::uint8_t {
    btree,
    hash,
    gin,
    gist,
    sp_gist,
    brin,
};

enum class pg_trigger_timing : std::uint8_t {
    before,
    after,
    instead_of,
};

enum class pg_trigger_event : std::uint8_t {
    insert,
    update,
    delete_,
    truncate,
};

enum class pg_function_language : std::uint8_t {
    plpgsql,
    sql,
};

enum class pg_function_volatility : std::uint8_t {
    volatile_,
    stable,
    immutable,
};

enum class pg_binary_operator : std::uint8_t {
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

enum class pg_join_type : std::uint8_t {
    inner,
    left,
    right,
    cross,
    full,
};

enum class pg_row_lock : std::uint8_t {
    update,
    share,
    no_key_update,
    key_share,
};

enum class pg_materialization : std::uint8_t {
    default_,
    materialized,
    not_materialized,
};

enum class pg_set_operation : std::uint8_t {
    union_,
    union_all,
    intersect,
    except,
    intersect_all,
    except_all,
};

enum class pg_window_frame : std::uint8_t {
    rows,
    range,
    groups,
};

enum class pg_date_part : std::uint8_t {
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

static_assert(static_cast<std::uint8_t>(pg_binary_operator::bit_xor) == static_cast<std::uint8_t>(detail::db_binary_op::bit_xor));
static_assert(static_cast<std::uint8_t>(pg_binary_operator::i_like) == static_cast<std::uint8_t>(detail::db_binary_op::i_like));
static_assert(static_cast<std::uint8_t>(pg_binary_operator::inet_overlap) == static_cast<std::uint8_t>(detail::db_binary_op::inet_overlap));
static_assert(static_cast<std::uint8_t>(pg_join_type::full) == static_cast<std::uint8_t>(detail::db_join_kind::full));
static_assert(static_cast<std::uint8_t>(pg_row_lock::key_share) == static_cast<std::uint8_t>(detail::db_row_lock_mode::key_share));
static_assert(static_cast<std::uint8_t>(pg_materialization::not_materialized) == static_cast<std::uint8_t>(detail::db_cte_materialization::not_materialized));
static_assert(static_cast<std::uint8_t>(pg_set_operation::except_all) == static_cast<std::uint8_t>(detail::db_set_op::except_all));
static_assert(static_cast<std::uint8_t>(pg_window_frame::groups) == static_cast<std::uint8_t>(detail::db_window_frame_kind::groups));
static_assert(static_cast<std::uint8_t>(pg_date_part::doy) == static_cast<std::uint8_t>(detail::db_extract_part::doy));

struct pg_named_argument final {
    borrowed_text name_{};
    db_expr value_{};
};

struct pg_window_frame_options final {
    pg_window_frame kind_{pg_window_frame::rows};
    db_window_boundary start_{db_frame_boundary::unbounded_preceding};
    db_window_boundary end_{db_frame_boundary::current_row};
};

struct pg_window_options final {
    borrowed_span<db_expr> partition_by_{};
    borrowed_span<db_order_term> order_by_{};
    std::optional<pg_window_frame_options> frame_{};
};

struct pg_source_column final {
    borrowed_text name_{};
    db_type_definition type_{};
};

struct pg_source_options final {
    bool lateral_{false};
    bool with_ordinality_{false};
    borrowed_span<pg_source_column> columns_{};
};

struct pg_cte_options final {
    bool recursive_{false};
    pg_materialization materialization_{pg_materialization::default_};
    borrowed_span<borrowed_text> columns_{};
};

struct pg_lock_options final {
    pg_row_lock mode_{pg_row_lock::update};
    bool nowait_{false};
    bool skip_locked_{false};
    borrowed_span<borrowed_text> tables_{};
};

// PostgreSQL INSERT ... ON CONFLICT options. MariaDB's any_unique_key_ mode is
// excluded at compile time; portable upserts use db_conflict_options.
struct pg_conflict_options final {
    borrowed_span<borrowed_text> conflict_target_{};
    borrowed_text constraint_{};
    db_predicate index_predicate_{};
    bool do_nothing_{false};
    borrowed_span<borrowed_text> update_columns_{};
    borrowed_span<db_assignment> update_set_{};
    db_predicate update_where_{};
    bool skip_update_if_no_values_changed_{false};
};

struct pg_drop_options final {
    bool if_exists_{false};
    pg_drop_behavior behavior_{pg_drop_behavior::restrict};
};

struct pg_drop_index_options final {
    bool concurrently_{false};
    bool if_exists_{false};
    pg_drop_behavior behavior_{pg_drop_behavior::restrict};
};

struct pg_database_option final {
    borrowed_text name_{};
    borrowed_text value_{};
};

struct pg_variable_definition final {
    borrowed_text name_{};
    db_type_definition type_{};
    db_expr default_value_{};
};

struct pg_function_parameter final {
    borrowed_text name_{};
    db_type_definition type_{};
    db_expr default_value_{};
};

struct pg_function_definition final {
    borrowed_text name_{};
    std::vector<pg_function_parameter> parameters_{};
    db_type_definition return_type_{};
    bool returns_set_{false};
    pg_function_language language_{pg_function_language::plpgsql};
    pg_function_volatility volatility_{pg_function_volatility::volatile_};
    bool strict_{false};
    bool replace_{false};
    borrowed_text body_{};
};

struct pg_trigger_definition final {
    borrowed_text name_{};
    borrowed_text table_{};
    borrowed_text function_{};
    pg_trigger_timing timing_{pg_trigger_timing::before};
    std::vector<pg_trigger_event> events_{};
    bool for_each_row_{true};
    std::vector<borrowed_text> update_columns_{};
    borrowed_text old_table_{};
    borrowed_text new_table_{};
    db_expr when_{};
    std::vector<borrowed_text> arguments_{};
};

struct pg_schema_column final {
    borrowed_text name_{};
    db_type_definition type_{};
    bool nullable_{false};
    bool primary_key_{false};
    bool unique_{false};
    pg_identity identity_{pg_identity::none};
    db_expr default_value_{};
    db_generated_type generated_type_{db_generated_type::none};
    db_expr as_expression_{};
};

struct pg_schema_constraint final {
    borrowed_text name_{};
    db_constraint_kind kind_{db_constraint_kind::check};
    std::vector<borrowed_text> columns_{};
    borrowed_text referenced_table_{};
    std::vector<borrowed_text> referenced_columns_{};
    db_referential_action on_delete_{db_referential_action::no_action};
    db_referential_action on_update_{db_referential_action::no_action};
    bool deferrable_{false};
    bool initially_deferred_{false};
    bool not_valid_{false};
    db_expr check_{};
};

struct pg_table_definition final {
    borrowed_text name_{};
    std::vector<pg_schema_column> columns_{};
    std::vector<pg_schema_constraint> constraints_{};
    bool if_not_exists_{false};
    bool temporary_{false};
    bool unlogged_{false};
};

struct pg_entity_table_options final {
    std::vector<db_column_default> defaults_{};
    std::vector<db_column_generated> generated_columns_{};
    std::vector<pg_schema_constraint> constraints_{};
    bool if_not_exists_{false};
    bool temporary_{false};
    bool unlogged_{false};
};

struct pg_index_key final {
    borrowed_text column_{};
    db_expr expression_{};
    order_direction order_{order_direction::asc};
    db_nulls_order nulls_{db_nulls_order::default_};
    borrowed_text operator_class_{};
};

struct pg_index_definition final {
    borrowed_text name_{};
    borrowed_text table_{};
    std::vector<pg_index_key> keys_{};
    bool unique_{false};
    bool if_not_exists_{false};
    bool concurrently_{false};
    pg_index_method method_{pg_index_method::btree};
    std::vector<borrowed_text> include_{};
    db_expr where_{};
};

struct pg_table_option final {
    borrowed_text name_{};
    std::variant<bool, std::int64_t, borrowed_text> value_{false};
};

struct pg_hypertable_options final {
    borrowed_text table_{};
    borrowed_text time_column_{};
    db_expr chunk_interval_{};
    bool create_default_indexes_{true};
    bool if_not_exists_{false};
    bool migrate_data_{false};
};

struct pg_compression_order final {
    borrowed_text column_{};
    order_direction direction_{order_direction::asc};
    db_nulls_order nulls_{db_nulls_order::default_};
};

struct pg_compression_options final {
    bool enabled_{true};
    std::vector<borrowed_text> segment_by_{};
    std::vector<pg_compression_order> order_by_{};
};

namespace detail {

[[nodiscard]] constexpr db_binary_op to_pg_binary_op(pg_binary_operator op) noexcept {
    return static_cast<db_binary_op>(static_cast<std::uint8_t>(op));
}
[[nodiscard]] constexpr db_join_kind to_pg_join_kind(pg_join_type type) noexcept {
    return static_cast<db_join_kind>(static_cast<std::uint8_t>(type));
}
[[nodiscard]] constexpr db_row_lock_mode to_pg_row_lock_mode(pg_row_lock mode) noexcept {
    return static_cast<db_row_lock_mode>(static_cast<std::uint8_t>(mode));
}
[[nodiscard]] constexpr db_cte_materialization to_pg_materialization(pg_materialization materialization) noexcept {
    return static_cast<db_cte_materialization>(static_cast<std::uint8_t>(materialization));
}
[[nodiscard]] constexpr db_set_op to_pg_set_op(pg_set_operation op) noexcept {
    return static_cast<db_set_op>(static_cast<std::uint8_t>(op));
}
[[nodiscard]] constexpr db_window_frame_kind to_pg_window_frame_kind(pg_window_frame kind) noexcept {
    return static_cast<db_window_frame_kind>(static_cast<std::uint8_t>(kind));
}
[[nodiscard]] constexpr db_extract_part to_pg_extract_part(pg_date_part part) noexcept {
    return static_cast<db_extract_part>(static_cast<std::uint8_t>(part));
}

template <typename callback_type>
decltype(auto) with_pg_source_spec(const pg_source_options& options, callback_type&& callback) {
    if (options.columns_.empty()) {
        return std::forward<callback_type>(callback)(db_source_spec{
            .lateral_ = options.lateral_,
            .with_ordinality_ = options.with_ordinality_,
        });
    }
    std::vector<db_source_column_spec> typed_columns;
    typed_columns.reserve(options.columns_.size());
    for (const auto& column : options.columns_) {
        typed_columns.push_back({.name_ = column.name_, .type_ = column.type_});
    }
    return std::forward<callback_type>(callback)(db_source_spec{
        .lateral_ = options.lateral_,
        .with_ordinality_ = options.with_ordinality_,
        .typed_columns_ = typed_columns,
    });
}

[[nodiscard]] inline db_cte_spec to_pg_cte_spec(const pg_cte_options& options) noexcept {
    return {
        .recursive_ = options.recursive_,
        .materialization_ = to_pg_materialization(options.materialization_),
        .columns_ = options.columns_,
    };
}

[[nodiscard]] inline db_lock_spec to_pg_lock_spec(const pg_lock_options& options) noexcept {
    return {
        .mode_ = to_pg_row_lock_mode(options.mode_),
        .nowait_ = options.nowait_,
        .skip_locked_ = options.skip_locked_,
        .tables_ = options.tables_,
    };
}

struct db_dialect_access final {
    [[nodiscard]] static db_expr make_expr(db_owned_expression owned) noexcept {
        return db_expr(std::move(owned));
    }
    [[nodiscard]] static const db_owned_expression& owned(const db_expr& value) noexcept {
        return value.owned_;
    }
    [[nodiscard]] static db_expr binary(const db_expr& lhs, db_binary_op op, const db_expr& rhs) {
        return lhs.binary_op(op, rhs);
    }
    [[nodiscard]] static db_expr apply_json_path(const db_expr& target, db_binary_op op, std::span<const std::string_view> path) {
        return target.apply_json_path(op, path);
    }
    [[nodiscard]] static db_predicate compare_expr(const db_expr& lhs, db_binary_op op, const db_expr& rhs) {
        return lhs.compare_expr(op, rhs);
    }
    template <typename query_type>
    [[nodiscard]] static const db_query& query_of(const db_query_clauses<query_type>& query) noexcept {
        return query.target_query();
    }
    template <typename query_type>
    [[nodiscard]] static db_query& query_of(db_query_clauses<query_type>& query) noexcept {
        return query.target_query();
    }
    static void from_query(db_query& query, const db_query& source, std::string_view alias, const pg_source_options& options) {
        with_pg_source_spec(options, [&](const db_source_spec& spec) {
            query.do_from(source, alias, spec);
        });
    }
    static void from_query(db_query& query, db_query&& source, std::string_view alias, const pg_source_options& options) {
        with_pg_source_spec(options, [&](const db_source_spec& spec) {
            query.do_from(std::move(source), alias, spec);
        });
    }
    static void from_function(db_query& query, const db_expr& function, std::string_view alias, const pg_source_options& options) {
        with_pg_source_spec(options, [&](const db_source_spec& spec) {
            query.do_from_function(function, alias, spec);
        });
    }
    static void join_table(db_query& query, db_join_kind type, std::string_view table, const db_expr& on, std::string_view alias, std::span<const std::string_view> using_columns) {
        query.do_join(type, table, on, alias, using_columns);
    }
    static void join_query(db_query& query, db_join_kind type, const db_query& source, const db_expr& on, std::string_view alias, const pg_source_options& options) {
        with_pg_source_spec(options, [&](const db_source_spec& spec) {
            query.do_join(type, source, on, alias, spec);
        });
    }
    static void join_query(db_query& query, db_join_kind type, db_query&& source, const db_expr& on, std::string_view alias, const pg_source_options& options) {
        with_pg_source_spec(options, [&](const db_source_spec& spec) {
            query.do_join(type, std::move(source), on, alias, spec);
        });
    }
    static void join_function(db_query& query, db_join_kind type, const db_expr& function, const db_expr& on, std::string_view alias, const pg_source_options& options) {
        with_pg_source_spec(options, [&](const db_source_spec& spec) {
            query.do_join_function(type, function, on, alias, spec);
        });
    }
    static void distinct_on(db_query& query, std::span<const db_expr> expressions) {
        query.do_distinct_on(expressions);
    }
    static void lock(db_query& query, const pg_lock_options& options) {
        query.do_lock(to_pg_lock_spec(options));
    }
    static void with_cte(db_query& query, std::string_view name, const db_query& source, const pg_cte_options& options) {
        query.do_with(name, source, to_pg_cte_spec(options));
    }
    static void with_cte(db_query& query, std::string_view name, db_query&& source, const pg_cte_options& options) {
        query.do_with(name, std::move(source), to_pg_cte_spec(options));
    }
    static void with_columns(db_query& query, std::string_view name, const db_query& source, pg_materialization materialization, std::span<const std::string> columns) {
        query.with_columns(name, source, to_pg_materialization(materialization), columns);
    }
    static void combine(db_query& query, pg_set_operation operation, const db_query& source) {
        query.do_combine(to_pg_set_op(operation), source);
    }
    static void combine(db_query& query, pg_set_operation operation, db_query&& source) {
        query.do_combine(to_pg_set_op(operation), std::move(source));
    }
    static void update_from(db_query& query, std::string_view table, std::string_view alias) {
        query.do_update_from(table, alias);
    }
    static void update_from(db_query& query, const db_query& source, std::string_view alias) {
        query.do_update_from(source, alias);
    }
    static void delete_using(db_query& query, std::string_view table, std::string_view alias) {
        query.do_delete_using(table, alias);
    }
    static void delete_using(db_query& query, const db_query& source, std::string_view alias) {
        query.do_delete_using(source, alias);
    }
    static void require_select_query(const db_query& query) {
        query.require_select_query();
    }
    static void append_schema_statement(db_schema& schema, std::string sql, db_migration_atomicity atomicity = db_migration_atomicity::transactional, bool procedural = false) {
        schema.append(std::move(sql), atomicity, procedural);
    }
    [[nodiscard]] static const auto& schema_statements(const db_schema& schema) noexcept {
        return schema.statements_;
    }
};

}  // namespace detail

// PostgreSQL-exclusive expression primitives. Returned db_expr and db_predicate
// values compose freely with portable operators and pg_query clauses.
class pg_expr final {
public:
    pg_expr() = delete;

    [[nodiscard]] static db_expr clock_timestamp() {
        return db_expr::call("clock_timestamp");
    }
    [[nodiscard]] static db_expr interval(std::string_view spec) {
        return db_expr::value(spec).cast(db_data_type::interval);
    }
    [[nodiscard]] static db_expr call(std::string_view function, argument_list<db_expr> args, argument_list<pg_named_argument> named) {
        const auto named_span = named.span();
        std::vector<detail::db_named_arg> converted;
        converted.reserve(named_span.size());
        for (const auto& item : named_span) {
            converted.push_back({.name_ = item.name_, .value_ = item.value_});
        }
        return detail::db_dialect_access::make_expr(detail::db_owned_expression::make_named_call(function, args.span(), converted));
    }
    [[nodiscard]] static db_expr binary(const db_expr& lhs, pg_binary_operator op, const db_expr& rhs) {
        return detail::db_dialect_access::binary(lhs, detail::to_pg_binary_op(op), rhs);
    }
    [[nodiscard]] static db_expr extract(pg_date_part part, const db_expr& operand) {
        return detail::db_dialect_access::make_expr(detail::db_owned_expression::make_extract(detail::to_pg_extract_part(part), detail::db_dialect_access::owned(operand)));
    }
    [[nodiscard]] static db_expr over(const db_expr& function, const pg_window_options& window) {
        std::optional<detail::db_window_frame_spec> frame;
        if (window.frame_) {
            frame.emplace(detail::db_window_frame_spec{detail::to_pg_window_frame_kind(window.frame_->kind_), window.frame_->start_, window.frame_->end_});
        }
        return detail::db_dialect_access::make_expr(detail::db_owned_expression::make_over(detail::db_dialect_access::owned(function), detail::db_window_spec{window.partition_by_, window.order_by_, frame}));
    }
    [[nodiscard]] static db_expr array(argument_list<db_expr> elements) {
        return detail::db_dialect_access::make_expr(detail::db_owned_expression::make_array(elements.span()));
    }
    [[nodiscard]] static db_expr any(const db_expr& array_value) {
        return detail::db_dialect_access::make_expr(detail::db_owned_expression::make_any(detail::db_dialect_access::owned(array_value)));
    }
    [[nodiscard]] static db_expr all(const db_expr& array_value) {
        return detail::db_dialect_access::make_expr(detail::db_owned_expression::make_all(detail::db_dialect_access::owned(array_value)));
    }
    [[nodiscard]] static db_expr subscript(const db_expr& array_value, const db_expr& index) {
        return detail::db_dialect_access::make_expr(detail::db_owned_expression::make_subscript(detail::db_dialect_access::owned(array_value), detail::db_dialect_access::owned(index)));
    }
    [[nodiscard]] static db_expr subscript(const db_expr& array_value, std::int64_t index) {
        return subscript(array_value, db_expr::value(index));
    }
    [[nodiscard]] static db_expr at_time_zone(const db_expr& operand, const db_expr& zone) {
        return detail::db_dialect_access::make_expr(detail::db_owned_expression::make_at_time_zone(detail::db_dialect_access::owned(operand), detail::db_dialect_access::owned(zone)));
    }
    [[nodiscard]] static db_expr at_time_zone(const db_expr& operand, std::string_view zone) {
        return at_time_zone(operand, db_expr::value(zone));
    }
    [[nodiscard]] static db_expr ordered_aggregate(std::string_view function, argument_list<db_expr> args, argument_list<db_order_term> order, db_set_quantifier quantifier = db_set_quantifier::all) {
        return detail::db_dialect_access::make_expr(detail::db_owned_expression::make_aggregate(function, args.span(), quantifier == db_set_quantifier::distinct, order.span()));
    }
    [[nodiscard]] static db_expr filter(const db_expr& aggregate, const db_predicate& predicate) {
        if (predicate.empty()) {
            throw std::invalid_argument("aggregate FILTER requires a nonempty condition");
        }
        return detail::db_dialect_access::make_expr(detail::db_owned_expression::make_filter(detail::db_dialect_access::owned(aggregate), detail::db_dialect_access::owned(predicate)));
    }
    [[nodiscard]] static db_expr within_group(const db_expr& function, argument_list<db_order_term> order) {
        return detail::db_dialect_access::make_expr(detail::db_owned_expression::make_within_group(detail::db_dialect_access::owned(function), order.span()));
    }
    [[nodiscard]] static db_expr bool_and(const db_expr& arg) {
        return db_expr::aggregate("bool_and", std::span<const db_expr>(&arg, 1));
    }
    [[nodiscard]] static db_expr bool_or(const db_expr& arg) {
        return db_expr::aggregate("bool_or", std::span<const db_expr>(&arg, 1));
    }
    [[nodiscard]] static db_expr jsonb_build_object(argument_list<db_expr> args) {
        return db_expr::call("jsonb_build_object", args.span());
    }
    [[nodiscard]] static db_expr jsonb_build_array(argument_list<db_expr> args) {
        return db_expr::call("jsonb_build_array", args.span());
    }
    [[nodiscard]] static db_expr jsonb_set(const db_expr& target, argument_list<std::string_view> path, const db_expr& new_value, pg_jsonb_set_mode mode = pg_jsonb_set_mode::create_if_missing) {
        return detail::db_dialect_access::make_expr(detail::db_owned_expression::make_jsonb_set(detail::db_dialect_access::owned(target), path.span(), detail::db_dialect_access::owned(new_value), mode == pg_jsonb_set_mode::create_if_missing));
    }
    [[nodiscard]] static db_expr jsonb_strip_nulls(const db_expr& target) {
        return db_expr::call("jsonb_strip_nulls", std::span<const db_expr>(&target, 1));
    }
    [[nodiscard]] static db_expr jsonb_agg(const db_expr& arg, argument_list<db_order_term> order = {}) {
        return ordered_aggregate("jsonb_agg", std::span<const db_expr>(&arg, 1), order.span());
    }
    [[nodiscard]] static db_expr json_get(const db_expr& target, std::string_view key) {
        return detail::db_dialect_access::binary(target, detail::db_binary_op::json_get, db_expr::value(key));
    }
    [[nodiscard]] static db_expr json_get(const db_expr& target, std::int64_t index) {
        return detail::db_dialect_access::binary(target, detail::db_binary_op::json_get, db_expr::value(index));
    }
    [[nodiscard]] static db_expr json_get_text(const db_expr& target, std::string_view key) {
        return detail::db_dialect_access::binary(target, detail::db_binary_op::json_get_text, db_expr::value(key));
    }
    [[nodiscard]] static db_expr json_get_text(const db_expr& target, std::int64_t index) {
        return detail::db_dialect_access::binary(target, detail::db_binary_op::json_get_text, db_expr::value(index));
    }
    [[nodiscard]] static db_expr json_path(const db_expr& target, argument_list<std::string_view> path) {
        return detail::db_dialect_access::apply_json_path(target, detail::db_binary_op::json_path, path.span());
    }
    [[nodiscard]] static db_expr json_path_text(const db_expr& target, argument_list<std::string_view> path) {
        return detail::db_dialect_access::apply_json_path(target, detail::db_binary_op::json_path_text, path.span());
    }
    [[nodiscard]] static db_expr json_delete(const db_expr& target, std::string_view key) {
        return detail::db_dialect_access::binary(target, detail::db_binary_op::json_delete, db_expr::value(key));
    }
    [[nodiscard]] static db_expr json_delete(const db_expr& target, std::int64_t index) {
        return detail::db_dialect_access::binary(target, detail::db_binary_op::json_delete, db_expr::value(index));
    }
    [[nodiscard]] static db_expr json_delete_path(const db_expr& target, argument_list<std::string_view> path) {
        return detail::db_dialect_access::apply_json_path(target, detail::db_binary_op::json_delete_path, path.span());
    }
    [[nodiscard]] static db_expr json_concat(const db_expr& lhs, const db_expr& rhs) {
        return detail::db_dialect_access::binary(lhs, detail::db_binary_op::json_concat, rhs);
    }
    [[nodiscard]] static db_predicate json_contains(const db_expr& target, std::string_view json_text) {
        return detail::db_dialect_access::compare_expr(target, detail::db_binary_op::json_contains, db_expr::value(json_text).cast(db_data_type::jsonb));
    }
    [[nodiscard]] static db_predicate json_contains(const db_expr& lhs, const db_expr& rhs) {
        return detail::db_dialect_access::compare_expr(lhs, detail::db_binary_op::json_contains, rhs);
    }
    [[nodiscard]] static db_predicate json_contained_by(const db_expr& target, std::string_view json_text) {
        return detail::db_dialect_access::compare_expr(target, detail::db_binary_op::json_contained_by, db_expr::value(json_text).cast(db_data_type::jsonb));
    }
    [[nodiscard]] static db_predicate json_contained_by(const db_expr& lhs, const db_expr& rhs) {
        return detail::db_dialect_access::compare_expr(lhs, detail::db_binary_op::json_contained_by, rhs);
    }
    [[nodiscard]] static db_predicate json_has_key(const db_expr& target, std::string_view key) {
        return detail::db_dialect_access::compare_expr(target, detail::db_binary_op::json_has_key, db_expr::value(key));
    }
    [[nodiscard]] static db_predicate json_has_any_key(const db_expr& target, argument_list<std::string_view> keys) {
        return db_predicate(detail::db_owned_expression::make_json_path_op(detail::db_dialect_access::owned(target), detail::db_binary_op::json_has_any_key, keys.span()));
    }
    [[nodiscard]] static db_predicate json_has_all_keys(const db_expr& target, argument_list<std::string_view> keys) {
        return db_predicate(detail::db_owned_expression::make_json_path_op(detail::db_dialect_access::owned(target), detail::db_binary_op::json_has_all_keys, keys.span()));
    }
    [[nodiscard]] static db_predicate json_text_equals(const db_expr& target, std::string_view key, std::string_view value) {
        return json_get_text(target, key) == value;
    }
    [[nodiscard]] static db_predicate json_path_text_equals(const db_expr& target, argument_list<std::string_view> path, std::string_view value) {
        return json_path_text(target, path.span()) == value;
    }
    [[nodiscard]] static db_predicate array_contains(const db_expr& lhs, const db_expr& rhs) {
        return detail::db_dialect_access::compare_expr(lhs, detail::db_binary_op::array_contains, rhs);
    }
    [[nodiscard]] static db_predicate array_contained_by(const db_expr& lhs, const db_expr& rhs) {
        return detail::db_dialect_access::compare_expr(lhs, detail::db_binary_op::array_contained_by, rhs);
    }
    [[nodiscard]] static db_predicate array_overlap(const db_expr& lhs, const db_expr& rhs) {
        return detail::db_dialect_access::compare_expr(lhs, detail::db_binary_op::array_overlap, rhs);
    }
    [[nodiscard]] static db_predicate ilike(const db_expr& target, std::string_view pattern) {
        return detail::db_dialect_access::compare_expr(target, detail::db_binary_op::i_like, db_expr::value(pattern));
    }
    [[nodiscard]] static db_predicate not_ilike(const db_expr& target, std::string_view pattern) {
        return detail::db_dialect_access::compare_expr(target, detail::db_binary_op::not_i_like, db_expr::value(pattern));
    }
    [[nodiscard]] static db_predicate regex(const db_expr& target, std::string_view pattern) {
        return detail::db_dialect_access::compare_expr(target, detail::db_binary_op::regex, db_expr::value(pattern));
    }
    [[nodiscard]] static db_predicate iregex(const db_expr& target, std::string_view pattern) {
        return detail::db_dialect_access::compare_expr(target, detail::db_binary_op::regex_insensitive, db_expr::value(pattern));
    }
    [[nodiscard]] static std::string render(const db_expr& expression) {
        return db_query::render_expression(expression, db_driver::postgresql);
    }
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
        using in_type = std::conditional_t<
            std::same_as<scalar_type, std::string> || std::same_as<scalar_type, model_string>,
            std::string_view,
            std::conditional_t<std::same_as<scalar_type, model_bytes>, byte_view, scalar_type>>;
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
        return to_expr().ilike(pattern);
    }
    [[nodiscard]] db_predicate not_ilike(std::string_view pattern) const {
        return to_expr().not_ilike(pattern);
    }
    [[nodiscard]] db_predicate regex(std::string_view pattern) const {
        return to_expr().regex(pattern);
    }
    [[nodiscard]] db_predicate iregex(std::string_view pattern) const {
        return to_expr().iregex(pattern);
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
        return compare_json_string_keys(detail::db_binary_op::json_has_any_key, std::span<const std::string>(std::ranges::data(keys), std::ranges::size(keys)));
    }
    [[nodiscard]] db_predicate json_has_all_keys(argument_list<std::string_view> keys) const {
        return pg_expr::json_has_all_keys(to_expr(), keys.span());
    }
    template <std::ranges::contiguous_range range_type>
        requires std::ranges::sized_range<range_type> && std::same_as<std::remove_cv_t<std::ranges::range_value_t<range_type>>, std::string>
    [[nodiscard]] db_predicate json_has_all_keys(const range_type& keys) const {
        return compare_json_string_keys(detail::db_binary_op::json_has_all_keys, std::span<const std::string>(std::ranges::data(keys), std::ranges::size(keys)));
    }
    [[nodiscard]] db_predicate json_text_equals(std::string_view key, std::string_view value) const {
        return to_expr().json_get_text(key) == value;
    }
    [[nodiscard]] db_predicate json_path_text_equals(argument_list<std::string_view> path, std::string_view value) const {
        return to_expr().json_path_text(path.span()) == value;
    }

private:
    template <typename t_type>
    [[nodiscard]] db_predicate compare_array(detail::db_binary_op op, std::span<const t_type> values) const {
        static_assert(detail::is_std_vector<raw_value_type>::value, "array predicates require an array column");
        using item_type = typename detail::is_std_vector<raw_value_type>::value_type;
        constexpr auto type = column_type::options.data_type_ == db_data_type::inferred || column_type::options.data_type_ == db_data_type::array
            ? detail::db_entity_type_traits<item_type>::data_type
            : column_type::options.data_type_;
        const db_type_definition array_type{
            .data_type_ = type,
            .length_ = column_type::options.length_,
            .precision_ = column_type::options.precision_,
            .scale_ = column_type::options.scale_,
            .array_ = true,
        };
        return db_predicate(detail::db_owned_expression::make_array_op(to_expr().owned(), op, values, array_type));
    }
    [[nodiscard]] db_predicate compare_json_string_keys(detail::db_binary_op op, std::span<const std::string> keys) const {
        std::vector<std::string_view> views;
        views.reserve(keys.size());
        for (const auto& key : keys) {
            views.emplace_back(key);
        }
        return db_predicate(detail::db_owned_expression::make_json_path_op(to_expr().owned(), op, views));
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

    [[nodiscard]] pg_query clone() const {
        return pg_query(query_.clone());
    }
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

    pg_query& from(std::string_view table, std::string_view alias = {}) & RUVIA_LIFETIMEBOUND {
        base_type::from(table, alias);
        return *this;
    }
    pg_query&& from(std::string_view table, std::string_view alias = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(from(table, alias));
    }
    template <typename source_type>
    pg_query& from(const db_query_clauses<source_type>& query, std::string_view alias, const pg_source_options& options = {}) & RUVIA_LIFETIMEBOUND {
        detail::db_dialect_access::from_query(query_, detail::db_dialect_access::query_of(query), alias, options);
        return *this;
    }
    template <typename source_type>
    pg_query&& from(const db_query_clauses<source_type>& query, std::string_view alias, const pg_source_options& options = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(from(query, alias, options));
    }
    template <typename source_type>
    pg_query& from(db_query_clauses<source_type>&& query, std::string_view alias, const pg_source_options& options = {}) & RUVIA_LIFETIMEBOUND {
        detail::db_dialect_access::from_query(query_, std::move(detail::db_dialect_access::query_of(query)), alias, options);
        return *this;
    }
    template <typename source_type>
    pg_query&& from(db_query_clauses<source_type>&& query, std::string_view alias, const pg_source_options& options = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(from(std::move(query), alias, options));
    }
    pg_query& from_function(const db_expr& function, std::string_view alias, const pg_source_options& options = {}) & RUVIA_LIFETIMEBOUND {
        detail::db_dialect_access::from_function(query_, function, alias, options);
        return *this;
    }
    pg_query&& from_function(const db_expr& function, std::string_view alias, const pg_source_options& options = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(from_function(function, alias, options));
    }
    pg_query& join(pg_join_type type, std::string_view table, const db_expr& on = {}) & RUVIA_LIFETIMEBOUND {
        detail::db_dialect_access::join_table(query_, detail::to_pg_join_kind(type), table, on, {}, {});
        return *this;
    }
    pg_query&& join(pg_join_type type, std::string_view table, const db_expr& on = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(join(type, table, on));
    }
    pg_query& join(pg_join_type type, std::string_view table, std::string_view alias, const db_expr& on = {}) & RUVIA_LIFETIMEBOUND {
        detail::db_dialect_access::join_table(query_, detail::to_pg_join_kind(type), table, on, alias, {});
        return *this;
    }
    pg_query&& join(pg_join_type type, std::string_view table, std::string_view alias, const db_expr& on = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(join(type, table, alias, on));
    }
    pg_query& join_using(pg_join_type type, std::string_view table, argument_list<std::string_view> using_columns) & RUVIA_LIFETIMEBOUND {
        detail::db_dialect_access::join_table(query_, detail::to_pg_join_kind(type), table, {}, {}, using_columns.span());
        return *this;
    }
    pg_query&& join_using(pg_join_type type, std::string_view table, argument_list<std::string_view> using_columns) && RUVIA_LIFETIMEBOUND {
        return std::move(join_using(type, table, using_columns.span()));
    }
    pg_query& join_using(pg_join_type type, std::string_view table, std::string_view alias, argument_list<std::string_view> using_columns) & RUVIA_LIFETIMEBOUND {
        detail::db_dialect_access::join_table(query_, detail::to_pg_join_kind(type), table, {}, alias, using_columns.span());
        return *this;
    }
    pg_query&& join_using(pg_join_type type, std::string_view table, std::string_view alias, argument_list<std::string_view> using_columns) && RUVIA_LIFETIMEBOUND {
        return std::move(join_using(type, table, alias, using_columns.span()));
    }
    template <typename source_type>
    pg_query& join(pg_join_type type, const db_query_clauses<source_type>& query, std::string_view alias, const db_expr& on = {}, const pg_source_options& options = {}) & RUVIA_LIFETIMEBOUND {
        detail::db_dialect_access::join_query(query_, detail::to_pg_join_kind(type), detail::db_dialect_access::query_of(query), on, alias, options);
        return *this;
    }
    template <typename source_type>
    pg_query&& join(pg_join_type type, const db_query_clauses<source_type>& query, std::string_view alias, const db_expr& on = {}, const pg_source_options& options = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(join(type, query, alias, on, options));
    }
    template <typename source_type>
    pg_query& join(pg_join_type type, db_query_clauses<source_type>&& query, std::string_view alias, const db_expr& on = {}, const pg_source_options& options = {}) & RUVIA_LIFETIMEBOUND {
        detail::db_dialect_access::join_query(query_, detail::to_pg_join_kind(type), std::move(detail::db_dialect_access::query_of(query)), on, alias, options);
        return *this;
    }
    template <typename source_type>
    pg_query&& join(pg_join_type type, db_query_clauses<source_type>&& query, std::string_view alias, const db_expr& on = {}, const pg_source_options& options = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(join(type, std::move(query), alias, on, options));
    }
    pg_query& join_function(pg_join_type type, const db_expr& function, std::string_view alias, const db_expr& on = {}, const pg_source_options& options = {}) & RUVIA_LIFETIMEBOUND {
        detail::db_dialect_access::join_function(query_, detail::to_pg_join_kind(type), function, on, alias, options);
        return *this;
    }
    pg_query&& join_function(pg_join_type type, const db_expr& function, std::string_view alias, const db_expr& on = {}, const pg_source_options& options = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(join_function(type, function, alias, on, options));
    }
    pg_query& distinct_on(argument_list<db_expr> expressions) & RUVIA_LIFETIMEBOUND {
        detail::db_dialect_access::distinct_on(query_, expressions.span());
        return *this;
    }
    pg_query&& distinct_on(argument_list<db_expr> expressions) && RUVIA_LIFETIMEBOUND {
        return std::move(distinct_on(expressions.span()));
    }
    pg_query& lock(const pg_lock_options& options) & RUVIA_LIFETIMEBOUND {
        detail::db_dialect_access::lock(query_, options);
        return *this;
    }
    pg_query&& lock(const pg_lock_options& options) && RUVIA_LIFETIMEBOUND {
        return std::move(lock(options));
    }
    template <typename source_type>
    pg_query& with(std::string_view name, const db_query_clauses<source_type>& query, const pg_cte_options& options = {}) & RUVIA_LIFETIMEBOUND {
        detail::db_dialect_access::with_cte(query_, name, detail::db_dialect_access::query_of(query), options);
        return *this;
    }
    template <typename source_type>
    pg_query&& with(std::string_view name, const db_query_clauses<source_type>& query, const pg_cte_options& options = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(with(name, query, options));
    }
    template <typename source_type>
    pg_query& with(std::string_view name, db_query_clauses<source_type>&& query, const pg_cte_options& options = {}) & RUVIA_LIFETIMEBOUND {
        detail::db_dialect_access::with_cte(query_, name, std::move(detail::db_dialect_access::query_of(query)), options);
        return *this;
    }
    template <typename source_type>
    pg_query&& with(std::string_view name, db_query_clauses<source_type>&& query, const pg_cte_options& options = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(with(name, std::move(query), options));
    }
    template <typename source_type>
    pg_query& combine(pg_set_operation operation, const db_query_clauses<source_type>& query) & RUVIA_LIFETIMEBOUND {
        detail::db_dialect_access::combine(query_, operation, detail::db_dialect_access::query_of(query));
        return *this;
    }
    template <typename source_type>
    pg_query&& combine(pg_set_operation operation, const db_query_clauses<source_type>& query) && RUVIA_LIFETIMEBOUND {
        return std::move(combine(operation, query));
    }
    template <typename source_type>
    pg_query& combine(pg_set_operation operation, db_query_clauses<source_type>&& query) & RUVIA_LIFETIMEBOUND {
        detail::db_dialect_access::combine(query_, operation, std::move(detail::db_dialect_access::query_of(query)));
        return *this;
    }
    template <typename source_type>
    pg_query&& combine(pg_set_operation operation, db_query_clauses<source_type>&& query) && RUVIA_LIFETIMEBOUND {
        return std::move(combine(operation, std::move(query)));
    }
    pg_query& on_conflict(const pg_conflict_options& conflict) & RUVIA_LIFETIMEBOUND {
        query_.on_conflict({
            .conflict_target_ = conflict.conflict_target_,
            .constraint_ = conflict.constraint_,
            .index_predicate_ = conflict.index_predicate_,
            .do_nothing_ = conflict.do_nothing_,
            .update_columns_ = conflict.update_columns_,
            .update_set_ = conflict.update_set_,
            .update_where_ = conflict.update_where_,
            .skip_update_if_no_values_changed_ = conflict.skip_update_if_no_values_changed_,
            .any_unique_key_ = false,
        });
        return *this;
    }
    pg_query&& on_conflict(const pg_conflict_options& conflict) && RUVIA_LIFETIMEBOUND {
        return std::move(on_conflict(conflict));
    }
    pg_query& update_from(std::string_view table, std::string_view alias = {}) & RUVIA_LIFETIMEBOUND {
        detail::db_dialect_access::update_from(query_, table, alias);
        return *this;
    }
    pg_query&& update_from(std::string_view table, std::string_view alias = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(update_from(table, alias));
    }
    template <typename source_type>
    pg_query& update_from(const db_query_clauses<source_type>& query, std::string_view alias) & RUVIA_LIFETIMEBOUND {
        detail::db_dialect_access::update_from(query_, detail::db_dialect_access::query_of(query), alias);
        return *this;
    }
    template <typename source_type>
    pg_query&& update_from(const db_query_clauses<source_type>& query, std::string_view alias) && RUVIA_LIFETIMEBOUND {
        return std::move(update_from(query, alias));
    }
    pg_query& delete_using(std::string_view table, std::string_view alias = {}) & RUVIA_LIFETIMEBOUND {
        detail::db_dialect_access::delete_using(query_, table, alias);
        return *this;
    }
    pg_query&& delete_using(std::string_view table, std::string_view alias = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(delete_using(table, alias));
    }
    template <typename source_type>
    pg_query& delete_using(const db_query_clauses<source_type>& query, std::string_view alias) & RUVIA_LIFETIMEBOUND {
        detail::db_dialect_access::delete_using(query_, detail::db_dialect_access::query_of(query), alias);
        return *this;
    }
    template <typename source_type>
    pg_query&& delete_using(const db_query_clauses<source_type>& query, std::string_view alias) && RUVIA_LIFETIMEBOUND {
        return std::move(delete_using(query, alias));
    }

    [[nodiscard]] db_statement compile(db_parameter_mode mode = db_parameter_mode::bound) const {
        return query_.compile(db_driver::postgresql, mode);
    }

private:
    template <typename>
    friend class db_query_clauses;

    [[nodiscard]] db_query& target_query() noexcept {
        return query_;
    }
    [[nodiscard]] const db_query& target_query() const noexcept {
        return query_;
    }

    db_query query_;
};

// Lightweight non-owning PostgreSQL adapter over an ORM read query builder.
template <typename entity_type>
class pg_query_builder final {
public:
    explicit pg_query_builder(db_query_builder<entity_type>& builder RUVIA_LIFETIMEBOUND) noexcept :
        builder_(&builder) {}
    pg_query_builder(db_query_builder<entity_type>&&) = delete;
    pg_query_builder(const db_query_builder<entity_type>&&) = delete;

    [[nodiscard]] db_query_builder<entity_type>& builder() const noexcept {
        return *builder_;
    }

    pg_query_builder from_function(const db_expr& function, std::string_view alias = {}, const pg_source_options& options = {}) const {
        builder_->require_plain_projection();
        detail::db_dialect_access::from_function(builder_->query_, function, alias.empty() ? std::string_view(builder_->alias_) : alias, options);
        return *this;
    }
    pg_query_builder join_function(pg_join_type type, const db_expr& function, std::string_view alias, const db_predicate& on = {}, const pg_source_options& options = {}) const {
        detail::db_dialect_access::join_function(builder_->query_, detail::to_pg_join_kind(type), function, on.expression(builder_->query_, entity_type::table_name(), builder_->alias_), alias, options);
        return *this;
    }
    pg_query_builder distinct_on(argument_list<db_expr> expressions) const {
        detail::import_db_expressions(expressions.span(), [this](const db_expr& expression) {
            return db_expr(builder_->import_entity_expression(expression));
        }, [this](std::span<const db_expr> imported) {
            detail::db_dialect_access::distinct_on(builder_->query_, imported);
        });
        return *this;
    }
    template <typename joined_type>
    pg_query_builder join(pg_join_type type, std::string_view alias, const db_predicate& on = {}) const {
        static_assert(db_entity<joined_type>, "SQL joins require a DB entity");
        detail::db_dialect_access::join_table(builder_->query_, detail::to_pg_join_kind(type), joined_type::table_name(), detail::import_join_predicate<joined_type, entity_type>(builder_->query_, on, builder_->alias_, alias), alias, {});
        return *this;
    }
    template <typename joined_type>
    pg_query_builder join_using(pg_join_type type, std::string_view alias, argument_list<std::string_view> using_columns) const {
        static_assert(db_entity<joined_type>, "SQL joins require a DB entity");
        detail::db_dialect_access::join_table(builder_->query_, detail::to_pg_join_kind(type), joined_type::table_name(), {}, alias, using_columns.span());
        return *this;
    }
    template <typename source>
    pg_query_builder join(pg_join_type type, const db_query_builder<source>& source_value, std::string_view alias, const db_predicate& on = {}, const pg_source_options& options = {}) const {
        source_value.require_plain_projection();
        std::optional<db_query> scratch;
        detail::db_dialect_access::join_query(builder_->query_, detail::to_pg_join_kind(type), source_value.target(scratch), detail::import_join_predicate<source, entity_type>(builder_->query_, on, builder_->alias_, alias), alias, options);
        return *this;
    }
    pg_query_builder join(pg_join_type type, const db_query& source_value, std::string_view alias, const db_predicate& on = {}, const pg_source_options& options = {}) const {
        detail::db_dialect_access::join_query(builder_->query_, detail::to_pg_join_kind(type), source_value, on.expression(builder_->query_, entity_type::table_name(), builder_->alias_), alias, options);
        return *this;
    }
    pg_query_builder join(pg_join_type type, const pg_query& source_value, std::string_view alias, const db_predicate& on = {}, const pg_source_options& options = {}) const {
        return join(type, source_value.query(), alias, on, options);
    }
    pg_query_builder join_cte(pg_join_type type, std::string_view name, std::string_view alias, const db_predicate& on = {}) const {
        detail::db_dialect_access::join_table(builder_->query_, detail::to_pg_join_kind(type), name, on.expression(builder_->query_, entity_type::table_name(), builder_->alias_), alias, {});
        return *this;
    }
    pg_query_builder join_cte_using(pg_join_type type, std::string_view name, std::string_view alias, argument_list<std::string_view> using_columns) const {
        detail::db_dialect_access::join_table(builder_->query_, detail::to_pg_join_kind(type), name, {}, alias, using_columns.span());
        return *this;
    }
    pg_query_builder lock(const pg_lock_options& options) const {
        detail::db_dialect_access::lock(builder_->query_, options);
        return *this;
    }
    template <typename source_type>
        requires requires(const source_type& source) {
            { source.query() } -> std::same_as<const db_query&>;
        }
    pg_query_builder with(std::string_view name, const source_type& source, const pg_cte_options& options = {}) const {
        return with(name, source.query(), options);
    }
    pg_query_builder with(std::string_view name, const db_query& source_value, const pg_cte_options& options = {}) const {
        if (source_value.has_writes()) {
            builder_->require_plain_projection();
        }
        detail::db_dialect_access::with_cte(builder_->query_, name, source_value, options);
        return *this;
    }
    pg_query_builder with(std::string_view name, const db_values_builder& values, pg_materialization materialization = pg_materialization::default_) const {
        detail::db_dialect_access::with_columns(builder_->query_, name, values.query(), materialization, values.columns());
        return *this;
    }
    template <typename source>
    pg_query_builder combine(pg_set_operation operation, const db_query_builder<source>& source_value) const {
        builder_->require_plain_projection();
        source_value.require_plain_projection();
        std::optional<db_query> scratch;
        detail::db_dialect_access::combine(builder_->query_, operation, source_value.target(scratch));
        return *this;
    }

private:
    db_query_builder<entity_type>* builder_;
};

// Lightweight non-owning PostgreSQL adapter over an ORM write query builder.
template <typename entity_type>
class pg_write_query_builder final {
public:
    explicit pg_write_query_builder(db_write_query_builder<entity_type>& builder RUVIA_LIFETIMEBOUND) noexcept :
        builder_(&builder) {}
    pg_write_query_builder(db_write_query_builder<entity_type>&&) = delete;
    pg_write_query_builder(const db_write_query_builder<entity_type>&&) = delete;

    [[nodiscard]] db_write_query_builder<entity_type>& builder() const noexcept {
        return *builder_;
    }

    template <typename source>
    pg_write_query_builder update_from(std::string_view alias = {}) const {
        static_assert(db_entity<source>, "SQL update sources require a DB entity");
        detail::db_dialect_access::update_from(builder_->query_, source::table_name(), alias);
        return *this;
    }
    template <typename source>
    pg_write_query_builder update_from(const db_query_builder<source>& source_value, std::string_view alias) const {
        source_value.require_plain_projection();
        std::optional<db_query> scratch;
        detail::db_dialect_access::update_from(builder_->query_, source_value.target(scratch), alias);
        return *this;
    }
    pg_write_query_builder update_from_cte(std::string_view name, std::string_view alias = {}) const {
        detail::db_dialect_access::update_from(builder_->query_, name, alias);
        return *this;
    }
    template <typename source>
    pg_write_query_builder delete_using(std::string_view alias = {}) const {
        static_assert(db_entity<source>, "SQL delete sources require a DB entity");
        detail::db_dialect_access::delete_using(builder_->query_, source::table_name(), alias);
        return *this;
    }
    template <typename source>
    pg_write_query_builder delete_using(const db_query_builder<source>& source_value, std::string_view alias) const {
        source_value.require_plain_projection();
        std::optional<db_query> scratch;
        detail::db_dialect_access::delete_using(builder_->query_, source_value.target(scratch), alias);
        return *this;
    }
    pg_write_query_builder delete_using_cte(std::string_view name, std::string_view alias = {}) const {
        detail::db_dialect_access::delete_using(builder_->query_, name, alias);
        return *this;
    }
    template <typename joined_type>
    pg_write_query_builder join(pg_join_type type, std::string_view alias, const db_predicate& on = {}) const {
        static_assert(db_entity<joined_type>, "SQL joins require a DB entity");
        detail::db_dialect_access::join_table(builder_->query_, detail::to_pg_join_kind(type), joined_type::table_name(), detail::import_join_predicate<joined_type, entity_type>(builder_->query_, on, builder_->alias_, alias), alias, {});
        return *this;
    }
    template <typename source>
    pg_write_query_builder join(pg_join_type type, const db_query_builder<source>& source_value, std::string_view alias, const db_predicate& on = {}, const pg_source_options& options = {}) const {
        source_value.require_plain_projection();
        std::optional<db_query> scratch;
        detail::db_dialect_access::join_query(builder_->query_, detail::to_pg_join_kind(type), source_value.target(scratch), detail::import_join_predicate<source, entity_type>(builder_->query_, on, builder_->alias_, alias), alias, options);
        return *this;
    }
    pg_write_query_builder join(pg_join_type type, const db_query& source_value, std::string_view alias, const db_predicate& on = {}, const pg_source_options& options = {}) const {
        detail::db_dialect_access::join_query(builder_->query_, detail::to_pg_join_kind(type), source_value, on.expression(builder_->query_, entity_type::table_name(), builder_->alias_), alias, options);
        return *this;
    }
    pg_write_query_builder join(pg_join_type type, const pg_query& source_value, std::string_view alias, const db_predicate& on = {}, const pg_source_options& options = {}) const {
        return join(type, source_value.query(), alias, on, options);
    }
    pg_write_query_builder join_cte(pg_join_type type, std::string_view name, std::string_view alias, const db_predicate& on = {}) const {
        detail::db_dialect_access::join_table(builder_->query_, detail::to_pg_join_kind(type), name, on.expression(builder_->query_, entity_type::table_name(), builder_->alias_), alias, {});
        return *this;
    }
    pg_write_query_builder join_function(pg_join_type type, const db_expr& function, std::string_view alias, const db_predicate& on = {}, const pg_source_options& options = {}) const {
        detail::db_dialect_access::join_function(builder_->query_, detail::to_pg_join_kind(type), function, on.expression(builder_->query_, entity_type::table_name(), builder_->alias_), alias, options);
        return *this;
    }
    pg_write_query_builder on_conflict(const pg_conflict_options& options) const {
        builder_->on_conflict({
            .conflict_target_ = options.conflict_target_,
            .constraint_ = options.constraint_,
            .index_predicate_ = options.index_predicate_,
            .do_nothing_ = options.do_nothing_,
            .update_columns_ = options.update_columns_,
            .update_set_ = options.update_set_,
            .update_where_ = options.update_where_,
            .skip_update_if_no_values_changed_ = options.skip_update_if_no_values_changed_,
            .any_unique_key_ = false,
        });
        return *this;
    }
    template <typename source_type>
        requires requires(const source_type& source) {
            { source.query() } -> std::same_as<const db_query&>;
        }
    pg_write_query_builder with(std::string_view name, const source_type& source, const pg_cte_options& options = {}) const {
        return with(name, source.query(), options);
    }
    pg_write_query_builder with(std::string_view name, const db_query& source_value, const pg_cte_options& options = {}) const {
        detail::db_dialect_access::with_cte(builder_->query_, name, source_value, options);
        return *this;
    }
    pg_write_query_builder with(std::string_view name, const db_values_builder& values, pg_materialization materialization = pg_materialization::default_) const {
        detail::db_dialect_access::with_columns(builder_->query_, name, values.query(), materialization, values.columns());
        return *this;
    }

private:
    db_write_query_builder<entity_type>* builder_;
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
    [[nodiscard]] task<void> declare_cursor(std::string_view name, const db_query& query, pg_cursor_scroll scroll = pg_cursor_scroll::no_scroll, operation_options options = {}) const {
        const auto compiled = query.compile(db_driver::postgresql);
        if (!compiled.returns_rows()) {
            throw std::invalid_argument("PostgreSQL cursor requires a row-returning query");
        }
        return declare_cursor(name, compiled.sql(), compiled.params(), scroll, std::move(options));
    }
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

// Structured PL/pgSQL for PostgreSQL migration blocks and trigger functions.
// Failed begin_block() and apply() leave the prior body and control stack
// unchanged, so allocation failures may be caught and the operation retried.
class pg_procedure final {
public:
    pg_procedure() noexcept;
    pg_procedure(const pg_procedure&) = delete;
    pg_procedure& operator=(const pg_procedure&) = delete;
    pg_procedure(pg_procedure&&) noexcept = default;
    pg_procedure& operator=(pg_procedure&&) = delete;

    void declare_variable(const pg_variable_definition& variable);
    void declare_row(std::string_view name, std::string_view table);
    void declare_record(std::string_view name);
    void assign(std::string_view target, const db_expr& value);
    void select_into(const db_query& query, argument_list<std::string_view> targets, pg_select_into_mode mode = pg_select_into_mode::lax);
    void select_into(const pg_query& query, argument_list<std::string_view> targets, pg_select_into_mode mode = pg_select_into_mode::lax) {
        select_into(query.query(), targets.span(), mode);
    }
    void execute(const db_query& query);
    void execute(const pg_query& query) {
        execute(query.query());
    }
    void perform(const db_expr& expression);
    void apply(const pg_schema& schema);
    void begin_if(const db_expr& condition);
    void else_if(const db_expr& condition);
    void otherwise();
    void end_if();
    void begin_block();
    void catch_sql_state(std::string_view state);
    void end_block();
    void begin_for_query(std::string_view target, const db_query& query);
    void begin_for_query(std::string_view target, const pg_query& query) {
        begin_for_query(target, query.query());
    }
    void begin_foreach(std::string_view target, const db_expr& array, unsigned slice = 0);
    void end_loop();
    void execute_dynamic(const db_expr& command, argument_list<db_expr> using_args = {});
    void lock_table(std::string_view table, pg_table_lock_mode mode = pg_table_lock_mode::access_exclusive, pg_lock_wait wait = pg_lock_wait::wait);
    void return_value(const db_expr& expression = {});
    void raise_exception(std::string_view message, std::string_view sql_state = "P0001");
    [[nodiscard]] std::string body() const;

private:
    enum class block_type : std::uint8_t {
        if_,
        else_,
        begin,
        exception,
        loop,
    };
    void require_unique_variable(std::string_view name) const;
    void append_expression(std::string& output, const db_expr& value) const;
    std::string declarations_;
    std::string statements_;
    std::vector<std::string> variables_;
    std::vector<block_type> blocks_;
};

// TimescaleDB schema operations composed over a host pg_schema.
class pg_timescale final {
public:
    explicit pg_timescale(pg_schema& schema RUVIA_LIFETIMEBOUND) noexcept :
        schema_(&schema) {}
    pg_timescale(pg_schema&&) = delete;
    pg_timescale(const pg_schema&&) = delete;

    void create_hypertable(const pg_hypertable_options& options);
    void set_chunk_time_interval(std::string_view table, const db_expr& interval);
    void set_compression(std::string_view table, const pg_compression_options& options);
    void add_compression_policy(std::string_view table, const db_expr& after, const db_create_options& options = {});
    void remove_compression_policy(std::string_view table, const db_drop_options& options = {});
    void add_retention_policy(std::string_view table, const db_expr& after, const db_create_options& options = {});
    void remove_retention_policy(std::string_view table, const db_drop_options& options = {});

private:
    pg_schema* schema_;
};

// PostgreSQL schema builder. Exposes portable DDL operations alongside
// PostgreSQL-exclusive DDL (enums, extensions, materialized views, PL/pgSQL
// functions/triggers, CONCURRENTLY indexes, DEFERRABLE/NOT VALID constraints,
// CASCADE drops, table/database options, and explicit table locks).
class pg_schema final : public db_schema_clauses<pg_schema> {
    using base_type = db_schema_clauses<pg_schema>;

public:
    pg_schema();
    pg_schema(const pg_schema&) = delete;
    pg_schema& operator=(const pg_schema&) = delete;
    pg_schema(pg_schema&&) noexcept = default;
    pg_schema& operator=(pg_schema&&) = delete;

    [[nodiscard]] const db_schema& schema() const& noexcept RUVIA_LIFETIMEBOUND {
        return schema_;
    }
    const db_schema& schema() const&& = delete;

    [[nodiscard]] pg_timescale timescale() & noexcept RUVIA_LIFETIMEBOUND {
        return pg_timescale(*this);
    }
    pg_timescale timescale() && = delete;

    using base_type::add_column;
    using base_type::add_constraint;
    using base_type::create_index;
    using base_type::create_table;

    void drop_schema(std::string_view name, const pg_drop_options& options = {});
    void create_table(const pg_table_definition& table);
    template <typename entity_type>
    void create_table(const pg_entity_table_options& options = {});
    void drop_table(std::string_view table, const pg_drop_options& options = {});
    void add_column(std::string_view table, const pg_schema_column& column, const db_create_options& options = {});
    void drop_column(std::string_view table, std::string_view column, const pg_drop_options& options = {});
    void alter_column_type(std::string_view table, std::string_view column, const db_type_definition& type, const db_expr& using_value = {});
    void set_column_nullable(std::string_view table, std::string_view column, pg_column_nullability nullability);
    void add_constraint(std::string_view table, const pg_schema_constraint& constraint);
    void drop_constraint(std::string_view table, std::string_view name, const pg_drop_options& options = {});
    void validate_constraint(std::string_view table, std::string_view name);
    void create_index(const pg_index_definition& index);
    void drop_index(std::string_view name, const pg_drop_index_options& options = {});
    void create_enum(std::string_view name, argument_list<std::string_view> values);
    void add_enum_value(std::string_view name, std::string_view value, const db_create_options& options = {});
    void drop_enum(std::string_view name, const pg_drop_options& options = {});
    void create_extension(std::string_view name, const db_create_options& options = {});
    void drop_view(std::string_view name, const pg_drop_options& options = {});
    void create_materialized_view(std::string_view name, const db_query& query);
    void create_materialized_view(std::string_view name, const pg_query& query) {
        create_materialized_view(name, query.query());
    }
    void drop_materialized_view(std::string_view name, const pg_drop_options& options = {});
    void perform(const db_expr& expression);
    void run(const pg_procedure& procedure);
    void create_trigger_function(std::string_view name, const pg_procedure& procedure, const db_replace_options& options = {});
    void drop_trigger_function(std::string_view name, const pg_drop_options& options = {});
    void create_trigger(const pg_trigger_definition& trigger);
    void drop_trigger(std::string_view table, std::string_view name, const pg_drop_options& options = {});
    void create_function(const pg_function_definition& function);
    void create_function(const pg_function_definition& function, const pg_procedure& body);
    void create_function(const pg_function_definition& function, const db_query& sql_body);
    void create_function(const pg_function_definition& function, const pg_query& sql_body) {
        create_function(function, sql_body.query());
    }
    void drop_function(std::string_view name, argument_list<db_type_definition> parameter_types = {}, const pg_drop_options& options = {});
    void lock_table(std::string_view table, pg_table_lock_mode mode = pg_table_lock_mode::access_exclusive, pg_lock_wait wait = pg_lock_wait::wait);
    void set_table_options(std::string_view table, argument_list<pg_table_option> options);
    void set_database_option(std::string_view database, const pg_database_option& option);

private:
    template <typename>
    friend class db_schema_clauses;
    friend class pg_procedure;
    friend class pg_timescale;

    [[nodiscard]] db_schema& target_schema() noexcept {
        return schema_;
    }
    [[nodiscard]] const db_schema& target_schema() const noexcept {
        return schema_;
    }

    void append_pg_column(std::string& sql, const pg_schema_column& column) const;
    void append_pg_constraint(std::string& sql, const pg_schema_constraint& constraint) const;
    void append_drop_behavior(std::string& sql, pg_drop_behavior behavior) const;

    db_schema schema_;
};

template <typename entity_type>
void pg_schema::create_table(const pg_entity_table_options& options) {
    pg_table_definition table_value{.name_ = entity_type::table_name(), .if_not_exists_ = options.if_not_exists_, .temporary_ = options.temporary_, .unlogged_ = options.unlogged_};
    std::vector<std::string> generated_names;
    detail::populate_entity_table<entity_type>(table_value, options, db_driver::postgresql, generated_names);
    create_table(table_value);
}

}  // namespace ruvia

#endif  // RUVIA_ENABLE_POSTGRESQL
