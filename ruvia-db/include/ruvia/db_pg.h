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

struct pg_named_argument final {
    borrowed_text name_{};
    db_expr value_{};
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
        return db_expr(detail::db_owned_expression::make_pg_call(function, args, named));
    }
    [[nodiscard]] static db_expr array(argument_list<db_expr> elements) {
        return db_expr(detail::db_owned_expression::make_array(elements.span()));
    }
    [[nodiscard]] static db_expr any(const db_expr& array_value) {
        return db_expr(detail::db_owned_expression::make_any(array_value.owned_));
    }
    [[nodiscard]] static db_expr all(const db_expr& array_value) {
        return db_expr(detail::db_owned_expression::make_all(array_value.owned_));
    }
    [[nodiscard]] static db_expr subscript(const db_expr& array_value, const db_expr& index) {
        return db_expr(detail::db_owned_expression::make_subscript(array_value.owned_, index.owned_));
    }
    [[nodiscard]] static db_expr subscript(const db_expr& array_value, std::int64_t index) {
        return subscript(array_value, db_expr::value(index));
    }
    [[nodiscard]] static db_expr at_time_zone(const db_expr& operand, const db_expr& zone) {
        return db_expr(detail::db_owned_expression::make_at_time_zone(operand.owned_, zone.owned_));
    }
    [[nodiscard]] static db_expr at_time_zone(const db_expr& operand, std::string_view zone) {
        return at_time_zone(operand, db_expr::value(zone));
    }
    [[nodiscard]] static db_expr ordered_aggregate(std::string_view function, argument_list<db_expr> args, argument_list<db_order_term> order, bool distinct = false) {
        return db_expr(detail::db_owned_expression::make_aggregate(function, args.span(), distinct, order.span()));
    }
    [[nodiscard]] static db_expr filter(const db_expr& aggregate, const db_predicate& predicate) {
        if (predicate.empty()) {
            throw std::invalid_argument("aggregate FILTER requires a nonempty condition");
        }
        return db_expr(detail::db_owned_expression::make_filter(aggregate.owned_, predicate.owned_));
    }
    [[nodiscard]] static db_expr within_group(const db_expr& function, argument_list<db_order_term> order) {
        return db_expr(detail::db_owned_expression::make_within_group(function.owned_, order.span()));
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
        return db_expr(detail::db_owned_expression::make_jsonb_set(target.owned_, path.span(), new_value.owned_, create_if_missing));
    }
    [[nodiscard]] static db_expr jsonb_strip_nulls(const db_expr& target) {
        return db_expr::call("jsonb_strip_nulls", std::span<const db_expr>(&target, 1));
    }
    [[nodiscard]] static db_expr jsonb_agg(const db_expr& arg, argument_list<db_order_term> order = {}) {
        return ordered_aggregate("jsonb_agg", std::span<const db_expr>(&arg, 1), order.span());
    }
    [[nodiscard]] static db_expr json_get(const db_expr& target, std::string_view key) {
        return target.binary(db_binary_operator::json_get, db_expr::value(key));
    }
    [[nodiscard]] static db_expr json_get(const db_expr& target, std::int64_t index) {
        return target.binary(db_binary_operator::json_get, db_expr::value(index));
    }
    [[nodiscard]] static db_expr json_get_text(const db_expr& target, std::string_view key) {
        return target.binary(db_binary_operator::json_get_text, db_expr::value(key));
    }
    [[nodiscard]] static db_expr json_get_text(const db_expr& target, std::int64_t index) {
        return target.binary(db_binary_operator::json_get_text, db_expr::value(index));
    }
    [[nodiscard]] static db_expr json_path(const db_expr& target, argument_list<std::string_view> path) {
        return target.apply_json_path(db_binary_operator::json_path, path.span());
    }
    [[nodiscard]] static db_expr json_path_text(const db_expr& target, argument_list<std::string_view> path) {
        return target.apply_json_path(db_binary_operator::json_path_text, path.span());
    }
    [[nodiscard]] static db_expr json_delete(const db_expr& target, std::string_view key) {
        return target.binary(db_binary_operator::json_delete, db_expr::value(key));
    }
    [[nodiscard]] static db_expr json_delete(const db_expr& target, std::int64_t index) {
        return target.binary(db_binary_operator::json_delete, db_expr::value(index));
    }
    [[nodiscard]] static db_expr json_delete_path(const db_expr& target, argument_list<std::string_view> path) {
        return target.apply_json_path(db_binary_operator::json_delete_path, path.span());
    }
    [[nodiscard]] static db_expr json_concat(const db_expr& lhs, const db_expr& rhs) {
        return lhs.binary(db_binary_operator::json_concat, rhs);
    }
    [[nodiscard]] static db_predicate ilike(const db_expr& target, std::string_view pattern) {
        return target.compare_expr(db_binary_operator::i_like, db_expr::value(pattern));
    }
    [[nodiscard]] static db_predicate not_ilike(const db_expr& target, std::string_view pattern) {
        return target.compare_expr(db_binary_operator::not_i_like, db_expr::value(pattern));
    }
    [[nodiscard]] static db_predicate regex(const db_expr& target, std::string_view pattern) {
        return target.compare_expr(db_binary_operator::regex, db_expr::value(pattern));
    }
    [[nodiscard]] static db_predicate iregex(const db_expr& target, std::string_view pattern) {
        return target.compare_expr(db_binary_operator::regex_insensitive, db_expr::value(pattern));
    }
    [[nodiscard]] static std::string render(const db_expr& expression) {
        return db_query::render_expression(expression, db_driver::postgresql);
    }
};

// PostgreSQL query builder exposing PostgreSQL-exclusive clauses (DISTINCT ON,
// table functions, UPDATE FROM, DELETE USING, targeted ON CONFLICT) and
// compiling unconditionally to PostgreSQL.
class pg_query final {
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

    [[nodiscard]] bool returns_rows() const {
        return query_.returns_rows();
    }
    [[nodiscard]] bool has_where() const {
        return query_.has_where();
    }
    [[nodiscard]] bool has_writes() const {
        return query_.has_writes();
    }
    [[nodiscard]] bool has_grouping() const {
        return query_.has_grouping();
    }
    pg_query& cache(const db_cache_options& options = {}) {
        query_.cache(options);
        return *this;
    }

    pg_query& select(std::span<const db_selection> projections) {
        query_.select(projections);
        return *this;
    }
    pg_query& select(std::initializer_list<db_selection> projections) {
        query_.select(projections);
        return *this;
    }
    pg_query& select(const db_selection& projection) {
        query_.select(projection);
        return *this;
    }
    pg_query& add_select(const db_selection& projection) {
        query_.add_select(projection);
        return *this;
    }
    pg_query& from(std::string_view table, std::string_view alias = {}) {
        query_.from(table, alias);
        return *this;
    }
    pg_query& from(const db_query& query, std::string_view alias, const db_source_options& options = {}) {
        query_.from(query, alias, options);
        return *this;
    }
    pg_query& from(db_query&& query, std::string_view alias, const db_source_options& options = {}) {
        query_.from(std::move(query), alias, options);
        return *this;
    }
    pg_query& from(const pg_query& query, std::string_view alias, const db_source_options& options = {}) {
        query_.from(query.query_, alias, options);
        return *this;
    }
    pg_query& from(pg_query&& query, std::string_view alias, const db_source_options& options = {}) {
        query_.from(std::move(query.query_), alias, options);
        return *this;
    }
    pg_query& from_function(const db_expr& function, std::string_view alias, const db_source_options& options = {}) {
        query_.from_function(function, alias, options);
        return *this;
    }
    pg_query& clear_source() {
        query_.clear_source();
        return *this;
    }
    pg_query& join(db_join_type type, std::string_view table, const db_expr& on = {}, std::string_view alias = {}, argument_list<std::string_view> using_columns = {}) {
        query_.join(type, table, on, alias, using_columns.span());
        return *this;
    }
    pg_query& join(db_join_type type, const db_query& query, const db_expr& on, std::string_view alias, const db_source_options& options = {}) {
        query_.join(type, query, on, alias, options);
        return *this;
    }
    pg_query& join(db_join_type type, db_query&& query, const db_expr& on, std::string_view alias, const db_source_options& options = {}) {
        query_.join(type, std::move(query), on, alias, options);
        return *this;
    }
    pg_query& join(db_join_type type, const pg_query& query, const db_expr& on, std::string_view alias, const db_source_options& options = {}) {
        query_.join(type, query.query_, on, alias, options);
        return *this;
    }
    pg_query& join(db_join_type type, pg_query&& query, const db_expr& on, std::string_view alias, const db_source_options& options = {}) {
        query_.join(type, std::move(query.query_), on, alias, options);
        return *this;
    }
    pg_query& join_function(db_join_type type, const db_expr& function, const db_expr& on, std::string_view alias, const db_source_options& options = {}) {
        query_.join_function(type, function, on, alias, options);
        return *this;
    }
    pg_query& where(const db_expr& predicate) {
        query_.where(predicate);
        return *this;
    }
    pg_query& and_where(const db_expr& predicate) {
        query_.and_where(predicate);
        return *this;
    }
    pg_query& or_where(const db_expr& predicate) {
        query_.or_where(predicate);
        return *this;
    }
    pg_query& clear_where() {
        query_.clear_where();
        return *this;
    }
    pg_query& group_by(argument_list<db_expr> expressions) {
        query_.group_by(expressions.span());
        return *this;
    }
    pg_query& add_group_by(const db_expr& expression) {
        query_.add_group_by(expression);
        return *this;
    }
    pg_query& having(const db_expr& predicate) {
        query_.having(predicate);
        return *this;
    }
    pg_query& and_having(const db_expr& predicate) {
        query_.and_having(predicate);
        return *this;
    }
    pg_query& or_having(const db_expr& predicate) {
        query_.or_having(predicate);
        return *this;
    }
    pg_query& clear_having() {
        query_.clear_having();
        return *this;
    }
    pg_query& order_by(const db_expr& expression, order_direction direction = order_direction::asc, db_nulls_order nulls = db_nulls_order::default_) {
        query_.order_by(expression, direction, nulls);
        return *this;
    }
    pg_query& add_order_by(const db_expr& expression, order_direction direction = order_direction::asc, db_nulls_order nulls = db_nulls_order::default_) {
        query_.add_order_by(expression, direction, nulls);
        return *this;
    }
    pg_query& clear_order() {
        query_.clear_order();
        return *this;
    }
    pg_query& limit(std::optional<query_row_count> count) {
        query_.limit(count);
        return *this;
    }
    template <std::integral integer_type>
        requires(!std::same_as<integer_type, bool>)
    pg_query& limit(integer_type count) {
        query_.limit(count);
        return *this;
    }
    pg_query& offset(std::optional<query_row_count> count) {
        query_.offset(count);
        return *this;
    }
    template <std::integral integer_type>
        requires(!std::same_as<integer_type, bool>)
    pg_query& offset(integer_type count) {
        query_.offset(count);
        return *this;
    }
    pg_query& distinct(bool enabled = true) {
        query_.distinct(enabled);
        return *this;
    }
    pg_query& distinct_on(argument_list<db_expr> expressions) {
        query_.distinct_on(expressions.span());
        return *this;
    }
    pg_query& returning(argument_list<db_selection> expressions) {
        query_.returning(expressions.span());
        return *this;
    }
    pg_query& insert_into(std::string_view table, argument_list<std::string_view> columns = {}, std::string_view alias = {}) {
        query_.insert_into(table, columns.span(), alias);
        return *this;
    }
    pg_query& values(argument_list<db_expr> row) {
        query_.values(row.span());
        return *this;
    }
    pg_query& insert_rows(std::span<const std::string_view> columns, std::span<const db_expr> values, std::size_t row_count) {
        query_.insert_rows(columns, values, row_count);
        return *this;
    }
    pg_query& insert_from(const db_query& query) {
        query_.insert_from(query);
        return *this;
    }
    pg_query& insert_from(db_query&& query) {
        query_.insert_from(std::move(query));
        return *this;
    }
    pg_query& insert_from(const pg_query& query) {
        query_.insert_from(query.query_);
        return *this;
    }
    pg_query& insert_from(pg_query&& query) {
        query_.insert_from(std::move(query.query_));
        return *this;
    }
    pg_query& on_conflict(const pg_conflict_options& conflict);
    pg_query& update(std::string_view table, std::string_view alias = {}) {
        query_.update(table, alias);
        return *this;
    }
    pg_query& set(std::string_view column, const db_expr& value) {
        query_.set(column, value);
        return *this;
    }
    pg_query& set(const db_assignment& assignment) {
        query_.set(assignment);
        return *this;
    }
    pg_query& set(std::span<const db_assignment> assignments) {
        query_.set(assignments);
        return *this;
    }
    pg_query& set(std::initializer_list<db_assignment> assignments) {
        query_.set(assignments);
        return *this;
    }
    pg_query& update_from(std::string_view table, std::string_view alias = {}) {
        query_.update_from(table, alias);
        return *this;
    }
    pg_query& update_from(const db_query& query, std::string_view alias) {
        query_.update_from(query, alias);
        return *this;
    }
    pg_query& update_from(const pg_query& query, std::string_view alias) {
        query_.update_from(query.query_, alias);
        return *this;
    }
    pg_query& delete_from(std::string_view table, std::string_view alias = {}) {
        query_.delete_from(table, alias);
        return *this;
    }
    pg_query& delete_using(std::string_view table, std::string_view alias = {}) {
        query_.delete_using(table, alias);
        return *this;
    }
    pg_query& delete_using(const db_query& query, std::string_view alias) {
        query_.delete_using(query, alias);
        return *this;
    }
    pg_query& delete_using(const pg_query& query, std::string_view alias) {
        query_.delete_using(query.query_, alias);
        return *this;
    }
    pg_query& lock(const db_lock_options& options) {
        query_.lock(options);
        return *this;
    }
    pg_query& clear_lock() {
        query_.clear_lock();
        return *this;
    }
    pg_query& with(std::string_view name, const db_query& query, const db_cte_options& options = {}) {
        query_.with(name, query, options);
        return *this;
    }
    pg_query& with(std::string_view name, db_query&& query, const db_cte_options& options = {}) {
        query_.with(name, std::move(query), options);
        return *this;
    }
    pg_query& with(std::string_view name, const pg_query& query, const db_cte_options& options = {}) {
        query_.with(name, query.query_, options);
        return *this;
    }
    pg_query& with(std::string_view name, pg_query&& query, const db_cte_options& options = {}) {
        query_.with(name, std::move(query.query_), options);
        return *this;
    }
    pg_query& combine(db_set_operation operation, const db_query& query) {
        query_.combine(operation, query);
        return *this;
    }
    pg_query& combine(db_set_operation operation, db_query&& query) {
        query_.combine(operation, std::move(query));
        return *this;
    }
    pg_query& combine(db_set_operation operation, const pg_query& query) {
        query_.combine(operation, query.query_);
        return *this;
    }
    pg_query& combine(db_set_operation operation, pg_query&& query) {
        query_.combine(operation, std::move(query.query_));
        return *this;
    }

    [[nodiscard]] db_statement compile(db_parameter_mode mode = db_parameter_mode::bound) const {
        return query_.compile(db_driver::postgresql, mode);
    }

private:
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
    explicit pg_timescale(pg_schema& schema) noexcept :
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
class pg_schema final {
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

    void create_schema(std::string_view name, bool if_not_exists = false) {
        schema_.create_schema(name, if_not_exists);
    }
    void drop_schema(std::string_view name, pg_drop_behavior behavior = pg_drop_behavior::restrict, bool if_exists = false);
    void create_table(const pg_table_definition& table);
    void create_table(const db_table_definition& table) {
        schema_.create_table(table);
    }
    template <typename entity_type>
    void create_table(const pg_entity_table_options& options = {});
    template <typename entity_type>
    void create_relation_tables() {
        schema_.create_relation_tables<entity_type>();
    }
    void drop_table(std::string_view table, pg_drop_behavior behavior = pg_drop_behavior::restrict, bool if_exists = false);
    void rename_table(std::string_view table, std::string_view name) {
        schema_.rename_table(table, name);
    }
    void add_column(std::string_view table, const pg_schema_column& column, bool if_not_exists = false);
    void add_column(std::string_view table, const db_schema_column& column, bool if_not_exists = false) {
        schema_.add_column(table, column, if_not_exists);
    }
    void drop_column(std::string_view table, std::string_view column, pg_drop_behavior behavior = pg_drop_behavior::restrict, bool if_exists = false);
    void rename_column(std::string_view table, std::string_view column, std::string_view name) {
        schema_.rename_column(table, column, name);
    }
    void alter_column_type(std::string_view table, std::string_view column, const db_type_definition& type, const db_expr& using_value = {});
    void set_column_nullable(std::string_view table, std::string_view column, bool nullable);
    void set_column_default(std::string_view table, std::string_view column, const db_expr& expression) {
        schema_.set_column_default(table, column, expression);
    }
    void drop_column_default(std::string_view table, std::string_view column) {
        schema_.drop_column_default(table, column);
    }
    void add_constraint(std::string_view table, const pg_schema_constraint& constraint);
    void add_constraint(std::string_view table, const db_schema_constraint& constraint) {
        schema_.add_constraint(table, constraint);
    }
    void drop_constraint(std::string_view table, std::string_view name, pg_drop_behavior behavior = pg_drop_behavior::restrict, bool if_exists = false);
    void validate_constraint(std::string_view table, std::string_view name);
    void create_index(const pg_index_definition& index);
    void create_index(const db_index_definition& index) {
        schema_.create_index(index);
    }
    void drop_index(std::string_view name, bool concurrently = false, bool if_exists = false);
    void create_enum(std::string_view name, std::span<const std::string_view> values);
    void add_enum_value(std::string_view name, std::string_view value, bool if_not_exists = false);
    void drop_enum(std::string_view name, pg_drop_behavior behavior = pg_drop_behavior::restrict, bool if_exists = false);
    void create_extension(std::string_view name, bool if_not_exists = true);
    void create_view(std::string_view name, const db_query& query, bool replace = false) {
        schema_.create_view(name, query, replace);
    }
    void create_view(std::string_view name, const pg_query& query, bool replace = false) {
        schema_.create_view(name, query.query(), replace);
    }
    void drop_view(std::string_view name, pg_drop_behavior behavior = pg_drop_behavior::restrict, bool if_exists = false);
    void create_materialized_view(std::string_view name, const db_query& query);
    void create_materialized_view(std::string_view name, const pg_query& query) {
        create_materialized_view(name, query.query());
    }
    void drop_materialized_view(std::string_view name, pg_drop_behavior behavior = pg_drop_behavior::restrict, bool if_exists = false);
    void execute(const db_query& query) {
        schema_.execute(query);
    }
    void execute(const pg_query& query) {
        schema_.execute(query.query());
    }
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

    [[nodiscard]] std::vector<db_migration> compile(std::string_view id) const {
        return schema_.compile(id);
    }

private:
    friend class pg_procedure;
    friend class pg_timescale;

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
