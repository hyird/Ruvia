#pragma once

#ifdef RUVIA_ENABLE_DATABASE

#include <chrono>
#include <concepts>
#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "ruvia/borrowed_text.h"
#include "ruvia/db_config.h"
#include "ruvia/db_expr.h"
#include "ruvia/db_result.h"
#include "ruvia/entity_storage.h"
#include "ruvia/lifetimebound.h"

namespace ruvia {

class pg_query;
class pg_schema;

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

namespace detail {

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

class db_query_builder_core;
class db_write_builder_core;
struct db_column_info;
// ORM statement assembly that shares query-bound nodes: an entity value or a
// conflict update reused by its skip-unchanged condition keeps one $n.
template <typename e_type, typename c_type>
db_expression entity_column_value(db_query& query, const e_type& entity);
void apply_entity_upsert(db_query& query, std::span<const db_column_info> entity_columns, std::span<db_assignment> updates, std::span<const std::string_view> inserted_columns, const db_conflict_options& options, db_driver driver, std::string_view table, std::string_view qualifier, std::string_view update_date, std::string_view version);

}  // namespace detail

template <typename derived_type>
class db_query_clauses;
template <typename>
class db_command_set;
class db_transaction;
class db_pipeline;
class db_schema;
template <typename>
class db_schema_clauses;
template <typename>
class db_query_builder;
template <typename>
class db_write_query_builder;
template <typename>
class pg_query_builder;
template <typename>
class pg_write_query_builder;
template <typename>
class db_repository;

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
    friend class detail::db_query_builder_core;
    db_statement(std::string sql, std::vector<db_value> params, bool rows) :
        sql_(std::move(sql)),
        params_(std::move(params)),
        returns_rows_(rows) {}
    std::string sql_;
    std::vector<db_value> params_;
    bool returns_rows_{false};
};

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
    friend class pg_query;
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
    friend class pg_query;
    friend class pg_schema;
    friend class db_schema;
    friend class db_transaction;
    friend class db_pipeline;
    // The result cache reads each statement's cache options.
    friend class detail::db_query_cache_state;
    friend struct detail::db_query_plan;
    friend class detail::db_query_builder_core;
    friend class detail::db_write_builder_core;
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

class db_values_builder final {
public:
    explicit db_values_builder(argument_list<std::string_view> column_list);

    db_values_builder& row(argument_list<db_expr> values) & RUVIA_LIFETIMEBOUND;
    db_values_builder&& row(argument_list<db_expr> values) && RUVIA_LIFETIMEBOUND {
        return std::move(row(values.span()));
    }

    [[nodiscard]] const db_query& query() const& noexcept RUVIA_LIFETIMEBOUND {
        return query_;
    }
    const db_query& query() const&& = delete;
    [[nodiscard]] db_query take_query() && noexcept {
        return std::move(query_);
    }
    db_query take_query() & = delete;
    [[nodiscard]] std::span<const std::string> columns() const& noexcept RUVIA_LIFETIMEBOUND {
        return columns_;
    }
    std::span<const std::string> columns() const&& = delete;
    [[nodiscard]] std::vector<std::string> take_columns() && noexcept {
        return std::exchange(columns_, {});
    }
    std::vector<std::string> take_columns() & = delete;

private:
    db_query query_;
    std::vector<std::string> columns_;
};

}  // namespace ruvia

#endif  // RUVIA_ENABLE_DATABASE
