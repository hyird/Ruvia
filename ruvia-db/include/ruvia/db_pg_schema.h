#pragma once

#ifdef RUVIA_ENABLE_POSTGRESQL

#include <cstdint>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "ruvia/borrowed_text.h"
#include "ruvia/db_config.h"
#include "ruvia/db_entity.h"
#include "ruvia/db_expr.h"
#include "ruvia/db_pg_types.h"
#include "ruvia/db_query.h"
#include "ruvia/db_schema.h"
#include "ruvia/entity_storage.h"
#include "ruvia/lifetimebound.h"

namespace ruvia {

class pg_query;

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
    void select_into(const pg_query& query, argument_list<std::string_view> targets, pg_select_into_mode mode = pg_select_into_mode::lax);
    void execute(const db_query& query);
    void execute(const pg_query& query);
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
    void begin_for_query(std::string_view target, const pg_query& query);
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
    void create_materialized_view(std::string_view name, const pg_query& query);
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
    void create_function(const pg_function_definition& function, const pg_query& sql_body);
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
