#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "ruvia/borrowed_text.h"
#include "ruvia/db_executor.h"
#include "ruvia/db_migration.h"
#include "ruvia/db_query.h"
#include "ruvia/db_schema.h"
#include "ruvia/entity_storage.h"
#include "ruvia/lifetimebound.h"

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

enum class pg_drop_behavior : std::uint8_t { restrict,
    cascade };

enum class pg_identity : std::uint8_t { none,
    by_default,
    always };

enum class pg_index_method : std::uint8_t { btree,
    hash,
    gin,
    gist,
    sp_gist,
    brin };

enum class pg_trigger_timing : std::uint8_t { before,
    after,
    instead_of };

enum class pg_trigger_event : std::uint8_t { insert,
    update,
    delete_,
    truncate };

enum class pg_function_language : std::uint8_t { plpgsql,
    sql };

enum class pg_function_volatility : std::uint8_t { volatile_,
    stable,
    immutable };

using pg_named_argument = db_named_argument;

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

struct db_dialect_access final {
    [[nodiscard]] static db_expr make_expr(db_owned_expression owned) noexcept {
        return db_expr(std::move(owned));
    }
    [[nodiscard]] static const db_owned_expression& owned(const db_expr& value) noexcept {
        return value.owned_;
    }
    [[nodiscard]] static db_expr binary(const db_expr& lhs, db_binary_operator op, const db_expr& rhs) {
        return lhs.binary(op, rhs);
    }
    [[nodiscard]] static db_expr apply_json_path(const db_expr& target, db_binary_operator op, std::span<const std::string_view> path) {
        return target.apply_json_path(op, path);
    }
    [[nodiscard]] static db_predicate compare_expr(const db_expr& lhs, db_binary_operator op, const db_expr& rhs) {
        return lhs.compare_expr(op, rhs);
    }
    template <typename query_type>
    [[nodiscard]] static const db_query& query_of(const db_query_clauses<query_type>& query) noexcept {
        return query.target_query();
    }
    static void from_function(db_query& query, const db_expr& function, std::string_view alias, const db_source_options& options) {
        query.do_from_function(function, alias, options);
    }
    static void join_function(db_query& query, db_join_type type, const db_expr& function, const db_expr& on, std::string_view alias, const db_source_options& options) {
        query.do_join_function(type, function, on, alias, options);
    }
    static void distinct_on(db_query& query, std::span<const db_expr> expressions) {
        query.do_distinct_on(expressions);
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
    [[nodiscard]] static db_expr call(std::string_view function, std::span<const db_expr> args, std::span<const pg_named_argument> named) {
        return detail::db_dialect_access::make_expr(detail::db_owned_expression::make_named_call(function, args, named));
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
    [[nodiscard]] static db_expr ordered_aggregate(std::string_view function, argument_list<db_expr> args, argument_list<db_order_term> order, bool distinct = false) {
        return detail::db_dialect_access::make_expr(detail::db_owned_expression::make_aggregate(function, args.span(), distinct, order.span()));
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
    [[nodiscard]] static db_expr jsonb_set(const db_expr& target, argument_list<std::string_view> path, const db_expr& new_value, bool create_if_missing = true) {
        return detail::db_dialect_access::make_expr(detail::db_owned_expression::make_jsonb_set(detail::db_dialect_access::owned(target), path.span(), detail::db_dialect_access::owned(new_value), create_if_missing));
    }
    [[nodiscard]] static db_expr jsonb_strip_nulls(const db_expr& target) {
        return db_expr::call("jsonb_strip_nulls", std::span<const db_expr>(&target, 1));
    }
    [[nodiscard]] static db_expr jsonb_agg(const db_expr& arg, argument_list<db_order_term> order = {}) {
        return ordered_aggregate("jsonb_agg", std::span<const db_expr>(&arg, 1), order.span());
    }
    [[nodiscard]] static db_expr json_get(const db_expr& target, std::string_view key) {
        return detail::db_dialect_access::binary(target, db_binary_operator::json_get, db_expr::value(key));
    }
    [[nodiscard]] static db_expr json_get(const db_expr& target, std::int64_t index) {
        return detail::db_dialect_access::binary(target, db_binary_operator::json_get, db_expr::value(index));
    }
    [[nodiscard]] static db_expr json_get_text(const db_expr& target, std::string_view key) {
        return detail::db_dialect_access::binary(target, db_binary_operator::json_get_text, db_expr::value(key));
    }
    [[nodiscard]] static db_expr json_get_text(const db_expr& target, std::int64_t index) {
        return detail::db_dialect_access::binary(target, db_binary_operator::json_get_text, db_expr::value(index));
    }
    [[nodiscard]] static db_expr json_path(const db_expr& target, argument_list<std::string_view> path) {
        return detail::db_dialect_access::apply_json_path(target, db_binary_operator::json_path, path.span());
    }
    [[nodiscard]] static db_expr json_path_text(const db_expr& target, argument_list<std::string_view> path) {
        return detail::db_dialect_access::apply_json_path(target, db_binary_operator::json_path_text, path.span());
    }
    [[nodiscard]] static db_expr json_delete(const db_expr& target, std::string_view key) {
        return detail::db_dialect_access::binary(target, db_binary_operator::json_delete, db_expr::value(key));
    }
    [[nodiscard]] static db_expr json_delete(const db_expr& target, std::int64_t index) {
        return detail::db_dialect_access::binary(target, db_binary_operator::json_delete, db_expr::value(index));
    }
    [[nodiscard]] static db_expr json_delete_path(const db_expr& target, argument_list<std::string_view> path) {
        return detail::db_dialect_access::apply_json_path(target, db_binary_operator::json_delete_path, path.span());
    }
    [[nodiscard]] static db_expr json_concat(const db_expr& lhs, const db_expr& rhs) {
        return detail::db_dialect_access::binary(lhs, db_binary_operator::json_concat, rhs);
    }
    [[nodiscard]] static db_predicate ilike(const db_expr& target, std::string_view pattern) {
        return detail::db_dialect_access::compare_expr(target, db_binary_operator::i_like, db_expr::value(pattern));
    }
    [[nodiscard]] static db_predicate not_ilike(const db_expr& target, std::string_view pattern) {
        return detail::db_dialect_access::compare_expr(target, db_binary_operator::not_i_like, db_expr::value(pattern));
    }
    [[nodiscard]] static db_predicate regex(const db_expr& target, std::string_view pattern) {
        return detail::db_dialect_access::compare_expr(target, db_binary_operator::regex, db_expr::value(pattern));
    }
    [[nodiscard]] static db_predicate iregex(const db_expr& target, std::string_view pattern) {
        return detail::db_dialect_access::compare_expr(target, db_binary_operator::regex_insensitive, db_expr::value(pattern));
    }
    [[nodiscard]] static std::string render(const db_expr& expression) {
        return db_query::render_expression(expression, db_driver::postgresql);
    }
};

// PostgreSQL query builder exposing PostgreSQL-exclusive clauses (DISTINCT ON,
// table functions, UPDATE FROM, DELETE USING, targeted ON CONFLICT) and
// compiling unconditionally to PostgreSQL.
class pg_query final : public db_query_clauses<pg_query> {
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
    [[nodiscard]] db_query take_query() && noexcept {
        return std::move(query_);
    }

    pg_query& from_function(const db_expr& function, std::string_view alias, const db_source_options& options = {}) & RUVIA_LIFETIMEBOUND {
        detail::db_dialect_access::from_function(query_, function, alias, options);
        return *this;
    }
    pg_query&& from_function(const db_expr& function, std::string_view alias, const db_source_options& options = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(from_function(function, alias, options));
    }
    pg_query& join_function(db_join_type type, const db_expr& function, const db_expr& on, std::string_view alias, const db_source_options& options = {}) & RUVIA_LIFETIMEBOUND {
        detail::db_dialect_access::join_function(query_, type, function, on, alias, options);
        return *this;
    }
    pg_query&& join_function(db_join_type type, const db_expr& function, const db_expr& on, std::string_view alias, const db_source_options& options = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(join_function(type, function, on, alias, options));
    }
    pg_query& distinct_on(argument_list<db_expr> expressions) & RUVIA_LIFETIMEBOUND {
        detail::db_dialect_access::distinct_on(query_, expressions.span());
        return *this;
    }
    pg_query&& distinct_on(argument_list<db_expr> expressions) && RUVIA_LIFETIMEBOUND {
        return std::move(distinct_on(expressions.span()));
    }
    pg_query& on_conflict(const pg_conflict_options& conflict) & RUVIA_LIFETIMEBOUND;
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
    void select_into(const db_query& query, std::span<const std::string_view> targets, bool strict = false);
    void select_into(const pg_query& query, std::span<const std::string_view> targets, bool strict = false) {
        select_into(query.query(), targets, strict);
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
    void lock_table(std::string_view table, pg_table_lock_mode mode = pg_table_lock_mode::access_exclusive, bool nowait = false);
    void return_value(const db_expr& expression = {});
    void raise_exception(std::string_view message, std::string_view sql_state = "P0001");
    [[nodiscard]] std::string body() const;

private:
    enum class block_type : std::uint8_t { if_,
        else_,
        begin,
        exception,
        loop };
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
    void add_compression_policy(std::string_view table, const db_expr& after, bool if_not_exists = false);
    void remove_compression_policy(std::string_view table, bool if_exists = false);
    void add_retention_policy(std::string_view table, const db_expr& after, bool if_not_exists = false);
    void remove_retention_policy(std::string_view table, bool if_exists = false);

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

    void drop_schema(std::string_view name, pg_drop_behavior behavior = pg_drop_behavior::restrict, bool if_exists = false);
    void create_table(const pg_table_definition& table);
    template <typename entity_type>
    void create_table(const pg_entity_table_options& options = {});
    void drop_table(std::string_view table, pg_drop_behavior behavior = pg_drop_behavior::restrict, bool if_exists = false);
    void add_column(std::string_view table, const pg_schema_column& column, bool if_not_exists = false);
    void drop_column(std::string_view table, std::string_view column, pg_drop_behavior behavior = pg_drop_behavior::restrict, bool if_exists = false);
    void alter_column_type(std::string_view table, std::string_view column, const db_type_definition& type, const db_expr& using_value = {});
    void set_column_nullable(std::string_view table, std::string_view column, bool nullable);
    void add_constraint(std::string_view table, const pg_schema_constraint& constraint);
    void drop_constraint(std::string_view table, std::string_view name, pg_drop_behavior behavior = pg_drop_behavior::restrict, bool if_exists = false);
    void validate_constraint(std::string_view table, std::string_view name);
    void create_index(const pg_index_definition& index);
    void drop_index(std::string_view name, bool concurrently = false, bool if_exists = false);
    void create_enum(std::string_view name, std::span<const std::string_view> values);
    void add_enum_value(std::string_view name, std::string_view value, bool if_not_exists = false);
    void drop_enum(std::string_view name, pg_drop_behavior behavior = pg_drop_behavior::restrict, bool if_exists = false);
    void create_extension(std::string_view name, bool if_not_exists = true);
    void drop_view(std::string_view name, pg_drop_behavior behavior = pg_drop_behavior::restrict, bool if_exists = false);
    void create_materialized_view(std::string_view name, const db_query& query);
    void create_materialized_view(std::string_view name, const pg_query& query) {
        create_materialized_view(name, query.query());
    }
    void drop_materialized_view(std::string_view name, pg_drop_behavior behavior = pg_drop_behavior::restrict, bool if_exists = false);
    void perform(const db_expr& expression);
    void run(const pg_procedure& procedure);
    void create_trigger_function(std::string_view name, const pg_procedure& procedure, bool replace = false);
    void drop_trigger_function(std::string_view name, pg_drop_behavior behavior = pg_drop_behavior::restrict, bool if_exists = false);
    void create_trigger(const pg_trigger_definition& trigger);
    void drop_trigger(std::string_view table, std::string_view name, bool if_exists = false);
    void create_function(const pg_function_definition& function);
    void create_function(const pg_function_definition& function, const pg_procedure& body);
    void create_function(const pg_function_definition& function, const db_query& sql_body);
    void create_function(const pg_function_definition& function, const pg_query& sql_body) {
        create_function(function, sql_body.query());
    }
    void drop_function(std::string_view name, std::span<const db_type_definition> parameter_types = {}, pg_drop_behavior behavior = pg_drop_behavior::restrict, bool if_exists = false);
    void lock_table(std::string_view table, pg_table_lock_mode mode = pg_table_lock_mode::access_exclusive, bool nowait = false);
    void set_table_options(std::string_view table, std::span<const pg_table_option> options);
    void set_database_option(std::string_view database, std::string_view name, std::string_view value);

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
