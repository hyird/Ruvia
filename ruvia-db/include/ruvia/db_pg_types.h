#pragma once

#ifdef RUVIA_ENABLE_POSTGRESQL

#include <concepts>
#include <cstdint>
#include <optional>
#include <type_traits>
#include <utility>

#include "ruvia/borrowed_text.h"
#include "ruvia/checked_integer.h"
#include "ruvia/db_expr.h"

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

// Single-source dialect enums shared directly with the SQL AST and compiler.
using pg_binary_operator = detail::db_binary_op;
using pg_join_type = detail::db_join_kind;
using pg_row_lock = detail::db_row_lock_mode;
using pg_materialization = detail::db_cte_materialization;
using pg_set_operation = detail::db_set_op;
using pg_window_frame = detail::db_window_frame_kind;
using pg_date_part = detail::db_extract_part;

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

}  // namespace ruvia

#endif  // RUVIA_ENABLE_POSTGRESQL
