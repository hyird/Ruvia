#include "ruvia/db_pg_query.h"
#include "ruvia/db_pg_repository.h"

#ifdef RUVIA_ENABLE_POSTGRESQL

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "postgresql/postgresql_codec.h"
#include "ruvia/binary_text_encoding.h"
#include "ruvia/decimal_text.h"
#include "sql/query/db_sql_dialect.h"

namespace ruvia::detail {

namespace {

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

[[nodiscard]] db_cte_spec to_pg_cte_spec(const pg_cte_options& options) noexcept {
    return {
        .recursive_ = options.recursive_,
        .materialization_ = options.materialization_,
        .columns_ = options.columns_,
    };
}

[[nodiscard]] db_lock_spec to_pg_lock_spec(const pg_lock_options& options) noexcept {
    return {
        .mode_ = options.mode_,
        .wait_ = options.wait_,
        .tables_ = options.tables_,
    };
}

[[nodiscard]] db_conflict_options to_db_conflict_options(pg_conflict_options&& conflict) {
    return std::visit([](auto&& action) -> db_conflict_options {
        return std::move(action);
    }, std::move(conflict));
}

}  // namespace

struct db_dialect_access final {
    [[nodiscard]] static db_expr make_expr(db_owned_expression owned) noexcept {
        return db_expr(std::move(owned));
    }
    [[nodiscard]] static db_predicate make_predicate(db_owned_expression owned) noexcept {
        return db_predicate(std::move(owned));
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
    template <typename source_type>
    static void from_query(db_query& query, source_type&& source, std::string_view alias, const pg_source_options& options) {
        with_pg_source_spec(options, [&](const db_source_spec& spec) {
            query.do_from(std::forward<source_type>(source), alias, spec);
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
    template <typename source_type>
    static void join_query(db_query& query, db_join_kind type, source_type&& source, const db_expr& on, std::string_view alias, const pg_source_options& options) {
        with_pg_source_spec(options, [&](const db_source_spec& spec) {
            query.do_join(type, std::forward<source_type>(source), on, alias, spec);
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
    template <typename source_type>
    static void with_cte(db_query& query, std::string_view name, source_type&& source, const pg_cte_options& options) {
        query.do_with(name, std::forward<source_type>(source), to_pg_cte_spec(options));
    }
    static void with_columns(db_query& query, std::string_view name, const db_query& source, pg_materialization materialization, std::span<const std::string> columns) {
        query.with_columns(name, source, materialization, columns);
    }
    template <typename source_type>
    static void combine(db_query& query, pg_set_operation operation, source_type&& source) {
        query.do_combine(operation, std::forward<source_type>(source));
    }
    template <typename source_type>
    static void write_source(db_query& query, bool is_delete, const source_type& source, std::string_view alias) {
        if (is_delete) {
            query.do_delete_using(source, alias);
        } else {
            query.do_update_from(source, alias);
        }
    }
};

db_predicate pg_json_has_string_keys(const db_expr& target, db_binary_op op, std::span<const std::string> keys) {
    std::vector<std::string_view> views;
    views.reserve(keys.size());
    for (const auto& key : keys) {
        views.emplace_back(key);
    }
    return db_dialect_access::make_predicate(db_owned_expression::make_json_path_op(db_dialect_access::owned(target), op, views));
}

void pg_join_table(pg_builder_target target, pg_join_type type, std::string_view joined_table, std::string_view alias, const db_predicate& on) {
    db_dialect_access::join_table(target.query_, type, joined_table, import_join_predicate(target.query_, on, target.root_table_, target.root_alias_, joined_table, alias), alias, {});
}

void pg_join_using(db_query& query, pg_join_type type, std::string_view target, std::string_view alias, std::span<const std::string_view> using_columns) {
    db_dialect_access::join_table(query, type, target, {}, alias, using_columns);
}

void pg_join_builder(pg_builder_target target, pg_join_type type, const db_query_builder_core& source, std::string_view alias, const db_predicate& on, const pg_source_options& options) {
    source.require_plain_projection();
    std::optional<db_query> scratch;
    db_dialect_access::join_query(target.query_, type, source.target(scratch), import_join_predicate(target.query_, on, target.root_table_, target.root_alias_, source.meta().table_name_, alias), alias, options);
}

void pg_join_query(pg_builder_target target, pg_join_type type, const db_query& source, std::string_view alias, const db_predicate& on, const pg_source_options& options) {
    db_dialect_access::join_query(target.query_, type, source, on.expression(target.query_, target.root_table_, target.root_alias_), alias, options);
}

void pg_join_cte(pg_builder_target target, pg_join_type type, std::string_view name, std::string_view alias, const db_predicate& on) {
    db_dialect_access::join_table(target.query_, type, name, on.expression(target.query_, target.root_table_, target.root_alias_), alias, {});
}

void pg_join_function(pg_builder_target target, pg_join_type type, const db_expr& function, std::string_view alias, const db_predicate& on, const pg_source_options& options) {
    db_dialect_access::join_function(target.query_, type, function, on.expression(target.query_, target.root_table_, target.root_alias_), alias, options);
}

void pg_with_query(db_query& query, std::string_view name, const db_query& source, const pg_cte_options& options) {
    db_dialect_access::with_cte(query, name, source, options);
}

void pg_with_values(db_query& query, std::string_view name, const db_values_builder& values, pg_materialization materialization) {
    db_dialect_access::with_columns(query, name, values.query(), materialization, values.columns());
}

void pg_qb_from_function(db_query_builder_core& core, const db_expr& function, std::string_view alias, const pg_source_options& options) {
    core.require_plain_projection();
    db_dialect_access::from_function(core.raw_query(), function, alias.empty() ? core.alias() : alias, options);
}

void pg_qb_distinct_on(db_query_builder_core& core, std::span<const db_expr> expressions) {
    import_db_expressions(expressions, [&core](const db_expr& expression) {
        return db_expr(core.import_entity_expression(expression));
    }, [&core](std::span<const db_expr> imported) {
        db_dialect_access::distinct_on(core.raw_query(), imported);
    });
}

void pg_qb_lock(db_query_builder_core& core, const pg_lock_options& options) {
    db_dialect_access::lock(core.raw_query(), options);
}

void pg_qb_with_builder(db_query_builder_core& core, std::string_view name, const db_query_builder_core& source, const pg_cte_options& options) {
    source.require_plain_projection();
    std::optional<db_query> scratch;
    pg_qb_with_query(core, name, source.target(scratch), options);
}

void pg_qb_with_query(db_query_builder_core& core, std::string_view name, const db_query& source, const pg_cte_options& options) {
    if (source.has_writes()) {
        core.require_plain_projection();
    }
    pg_with_query(core.raw_query(), name, source, options);
}

void pg_qb_combine(db_query_builder_core& core, pg_set_operation operation, const db_query_builder_core& source) {
    core.require_plain_projection();
    source.require_plain_projection();
    std::optional<db_query> scratch;
    db_dialect_access::combine(core.raw_query(), operation, source.target(scratch));
}

void pg_wb_source_table(db_write_builder_core& core, bool is_delete, std::string_view table, std::string_view alias) {
    db_dialect_access::write_source(core.raw_query(), is_delete, table, alias);
}

void pg_wb_source_builder(db_write_builder_core& core, bool is_delete, const db_query_builder_core& source, std::string_view alias) {
    source.require_plain_projection();
    std::optional<db_query> scratch;
    db_dialect_access::write_source(core.raw_query(), is_delete, source.target(scratch), alias);
}

void pg_wb_with_builder(db_write_builder_core& core, std::string_view name, const db_query_builder_core& source, const pg_cte_options& options) {
    source.require_plain_projection();
    std::optional<db_query> scratch;
    pg_with_query(core.raw_query(), name, source.target(scratch), options);
}

void pg_wb_on_conflict(db_write_builder_core& core, pg_conflict_options&& options) {
    core.on_conflict(to_db_conflict_options(std::move(options)));
}

}  // namespace ruvia::detail

namespace ruvia {

db_expr pg_expr::clock_timestamp() {
    return db_expr::call("clock_timestamp");
}

db_expr pg_expr::interval(std::string_view spec) {
    return db_expr::value(spec).cast(db_data_type::interval);
}

db_expr pg_expr::call(std::string_view function, argument_list<db_expr> args, argument_list<pg_named_argument> named) {
    const auto named_span = named.span();
    std::vector<detail::db_named_arg> converted;
    converted.reserve(named_span.size());
    for (const auto& item : named_span) {
        converted.push_back({.name_ = item.name_, .value_ = item.value_});
    }
    return detail::db_dialect_access::make_expr(detail::db_owned_expression::make_named_call(function, args.span(), converted));
}

db_expr pg_expr::binary(const db_expr& lhs, pg_binary_operator op, const db_expr& rhs) {
    return detail::db_dialect_access::binary(lhs, op, rhs);
}

db_expr pg_expr::extract(pg_date_part part, const db_expr& operand) {
    return detail::db_dialect_access::make_expr(detail::db_owned_expression::make_extract(part, detail::db_dialect_access::owned(operand)));
}

db_expr pg_expr::over(const db_expr& function, const pg_window_options& window) {
    std::optional<detail::db_window_frame_spec> frame;
    if (window.frame_) {
        frame.emplace(detail::db_window_frame_spec{window.frame_->kind_, window.frame_->start_, window.frame_->end_});
    }
    return detail::db_dialect_access::make_expr(detail::db_owned_expression::make_over(detail::db_dialect_access::owned(function), detail::db_window_spec{window.partition_by_, window.order_by_, frame}));
}

db_expr pg_expr::array(argument_list<db_expr> elements) {
    return detail::db_dialect_access::make_expr(detail::db_owned_expression::make_array(elements.span()));
}

db_expr pg_expr::any(const db_expr& array_value) {
    return detail::db_dialect_access::make_expr(detail::db_owned_expression::make_any(detail::db_dialect_access::owned(array_value)));
}

db_expr pg_expr::all(const db_expr& array_value) {
    return detail::db_dialect_access::make_expr(detail::db_owned_expression::make_all(detail::db_dialect_access::owned(array_value)));
}

db_expr pg_expr::subscript(const db_expr& array_value, const db_expr& index) {
    return detail::db_dialect_access::make_expr(detail::db_owned_expression::make_subscript(detail::db_dialect_access::owned(array_value), detail::db_dialect_access::owned(index)));
}

db_expr pg_expr::subscript(const db_expr& array_value, std::int64_t index) {
    return subscript(array_value, db_expr::value(index));
}

db_expr pg_expr::at_time_zone(const db_expr& operand, const db_expr& zone) {
    return detail::db_dialect_access::make_expr(detail::db_owned_expression::make_at_time_zone(detail::db_dialect_access::owned(operand), detail::db_dialect_access::owned(zone)));
}

db_expr pg_expr::at_time_zone(const db_expr& operand, std::string_view zone) {
    return at_time_zone(operand, db_expr::value(zone));
}

db_expr pg_expr::ordered_aggregate(std::string_view function, argument_list<db_expr> args, argument_list<db_order_term> order, db_set_quantifier quantifier) {
    return detail::db_dialect_access::make_expr(detail::db_owned_expression::make_aggregate(function, args.span(), quantifier == db_set_quantifier::distinct, order.span()));
}

db_expr pg_expr::filter(const db_expr& aggregate, const db_predicate& predicate) {
    if (predicate.empty()) {
        throw std::invalid_argument("aggregate FILTER requires a nonempty condition");
    }
    return detail::db_dialect_access::make_expr(detail::db_owned_expression::make_filter(detail::db_dialect_access::owned(aggregate), detail::db_dialect_access::owned(predicate)));
}

db_expr pg_expr::within_group(const db_expr& function, argument_list<db_order_term> order) {
    return detail::db_dialect_access::make_expr(detail::db_owned_expression::make_within_group(detail::db_dialect_access::owned(function), order.span()));
}

db_expr pg_expr::bool_and(const db_expr& arg) {
    return db_expr::aggregate("bool_and", std::span<const db_expr>(&arg, 1));
}

db_expr pg_expr::bool_or(const db_expr& arg) {
    return db_expr::aggregate("bool_or", std::span<const db_expr>(&arg, 1));
}

db_expr pg_expr::jsonb_build_object(argument_list<db_expr> args) {
    return db_expr::call("jsonb_build_object", args.span());
}

db_expr pg_expr::jsonb_build_array(argument_list<db_expr> args) {
    return db_expr::call("jsonb_build_array", args.span());
}

db_expr pg_expr::jsonb_set(const db_expr& target, argument_list<std::string_view> path, const db_expr& new_value, pg_jsonb_set_mode mode) {
    return detail::db_dialect_access::make_expr(detail::db_owned_expression::make_jsonb_set(detail::db_dialect_access::owned(target), path.span(), detail::db_dialect_access::owned(new_value), mode == pg_jsonb_set_mode::create_if_missing));
}

db_expr pg_expr::jsonb_strip_nulls(const db_expr& target) {
    return db_expr::call("jsonb_strip_nulls", std::span<const db_expr>(&target, 1));
}

db_expr pg_expr::jsonb_agg(const db_expr& arg, argument_list<db_order_term> order) {
    return ordered_aggregate("jsonb_agg", std::span<const db_expr>(&arg, 1), order.span());
}

db_expr pg_expr::json_get(const db_expr& target, std::string_view key) {
    return detail::db_dialect_access::binary(target, detail::db_binary_op::json_get, db_expr::value(key));
}

db_expr pg_expr::json_get(const db_expr& target, std::int64_t index) {
    return detail::db_dialect_access::binary(target, detail::db_binary_op::json_get, db_expr::value(index));
}

db_expr pg_expr::json_get_text(const db_expr& target, std::string_view key) {
    return detail::db_dialect_access::binary(target, detail::db_binary_op::json_get_text, db_expr::value(key));
}

db_expr pg_expr::json_get_text(const db_expr& target, std::int64_t index) {
    return detail::db_dialect_access::binary(target, detail::db_binary_op::json_get_text, db_expr::value(index));
}

db_expr pg_expr::json_path(const db_expr& target, argument_list<std::string_view> path) {
    return detail::db_dialect_access::apply_json_path(target, detail::db_binary_op::json_path, path.span());
}

db_expr pg_expr::json_path_text(const db_expr& target, argument_list<std::string_view> path) {
    return detail::db_dialect_access::apply_json_path(target, detail::db_binary_op::json_path_text, path.span());
}

db_expr pg_expr::json_delete(const db_expr& target, std::string_view key) {
    return detail::db_dialect_access::binary(target, detail::db_binary_op::json_delete, db_expr::value(key));
}

db_expr pg_expr::json_delete(const db_expr& target, std::int64_t index) {
    return detail::db_dialect_access::binary(target, detail::db_binary_op::json_delete, db_expr::value(index));
}

db_expr pg_expr::json_delete_path(const db_expr& target, argument_list<std::string_view> path) {
    return detail::db_dialect_access::apply_json_path(target, detail::db_binary_op::json_delete_path, path.span());
}

db_expr pg_expr::json_concat(const db_expr& lhs, const db_expr& rhs) {
    return detail::db_dialect_access::binary(lhs, detail::db_binary_op::json_concat, rhs);
}

db_predicate pg_expr::json_contains(const db_expr& target, std::string_view json_text) {
    return detail::db_dialect_access::compare_expr(target, detail::db_binary_op::json_contains, db_expr::value(json_text).cast(db_data_type::jsonb));
}

db_predicate pg_expr::json_contains(const db_expr& lhs, const db_expr& rhs) {
    return detail::db_dialect_access::compare_expr(lhs, detail::db_binary_op::json_contains, rhs);
}

db_predicate pg_expr::json_contained_by(const db_expr& target, std::string_view json_text) {
    return detail::db_dialect_access::compare_expr(target, detail::db_binary_op::json_contained_by, db_expr::value(json_text).cast(db_data_type::jsonb));
}

db_predicate pg_expr::json_contained_by(const db_expr& lhs, const db_expr& rhs) {
    return detail::db_dialect_access::compare_expr(lhs, detail::db_binary_op::json_contained_by, rhs);
}

db_predicate pg_expr::json_has_key(const db_expr& target, std::string_view key) {
    return detail::db_dialect_access::compare_expr(target, detail::db_binary_op::json_has_key, db_expr::value(key));
}

db_predicate pg_expr::json_has_any_key(const db_expr& target, argument_list<std::string_view> keys) {
    return db_predicate(detail::db_owned_expression::make_json_path_op(detail::db_dialect_access::owned(target), detail::db_binary_op::json_has_any_key, keys.span()));
}

db_predicate pg_expr::json_has_all_keys(const db_expr& target, argument_list<std::string_view> keys) {
    return db_predicate(detail::db_owned_expression::make_json_path_op(detail::db_dialect_access::owned(target), detail::db_binary_op::json_has_all_keys, keys.span()));
}

db_predicate pg_expr::json_text_equals(const db_expr& target, std::string_view key, std::string_view value) {
    return json_get_text(target, key) == value;
}

db_predicate pg_expr::json_path_text_equals(const db_expr& target, argument_list<std::string_view> path, std::string_view value) {
    return json_path_text(target, path.span()) == value;
}

db_predicate pg_expr::array_contains(const db_expr& lhs, const db_expr& rhs) {
    return detail::db_dialect_access::compare_expr(lhs, detail::db_binary_op::array_contains, rhs);
}

db_predicate pg_expr::array_contained_by(const db_expr& lhs, const db_expr& rhs) {
    return detail::db_dialect_access::compare_expr(lhs, detail::db_binary_op::array_contained_by, rhs);
}

db_predicate pg_expr::array_overlap(const db_expr& lhs, const db_expr& rhs) {
    return detail::db_dialect_access::compare_expr(lhs, detail::db_binary_op::array_overlap, rhs);
}

db_predicate pg_expr::ilike(const db_expr& target, std::string_view pattern) {
    return detail::db_dialect_access::compare_expr(target, detail::db_binary_op::i_like, db_expr::value(pattern));
}

db_predicate pg_expr::not_ilike(const db_expr& target, std::string_view pattern) {
    return detail::db_dialect_access::compare_expr(target, detail::db_binary_op::not_i_like, db_expr::value(pattern));
}

db_predicate pg_expr::regex(const db_expr& target, std::string_view pattern) {
    return detail::db_dialect_access::compare_expr(target, detail::db_binary_op::regex, db_expr::value(pattern));
}

db_predicate pg_expr::iregex(const db_expr& target, std::string_view pattern) {
    return detail::db_dialect_access::compare_expr(target, detail::db_binary_op::regex_insensitive, db_expr::value(pattern));
}

std::string pg_expr::render(const db_expr& expression) {
    return db_query::render_expression(expression, db_driver::postgresql);
}

pg_query pg_query::clone() const {
    return pg_query(query_.clone());
}

#define RUVIA_DETAIL_PG_QUERY_METHOD(name, params, ...) \
    pg_query& pg_query::name params& {                  \
        __VA_ARGS__;                                    \
        return *this;                                   \
    }
RUVIA_DETAIL_PG_QUERY_METHOD(from_query, (const db_query& source, std::string_view alias, const pg_source_options& options), detail::db_dialect_access::from_query(query_, source, alias, options))
RUVIA_DETAIL_PG_QUERY_METHOD(from_query, (db_query && source, std::string_view alias, const pg_source_options& options), detail::db_dialect_access::from_query(query_, std::move(source), alias, options))
RUVIA_DETAIL_PG_QUERY_METHOD(from_function, (const db_expr& function, std::string_view alias, const pg_source_options& options), detail::db_dialect_access::from_function(query_, function, alias, options))
RUVIA_DETAIL_PG_QUERY_METHOD(join, (pg_join_type type, std::string_view table, const db_expr& on), query_.do_join(type, table, on, {}, {}))
RUVIA_DETAIL_PG_QUERY_METHOD(join, (pg_join_type type, std::string_view table, std::string_view alias, const db_expr& on), query_.do_join(type, table, on, alias, {}))
RUVIA_DETAIL_PG_QUERY_METHOD(join_using, (pg_join_type type, std::string_view table, argument_list<std::string_view> using_columns), query_.do_join(type, table, {}, {}, using_columns.span()))
RUVIA_DETAIL_PG_QUERY_METHOD(join_using, (pg_join_type type, std::string_view table, std::string_view alias, argument_list<std::string_view> using_columns), query_.do_join(type, table, {}, alias, using_columns.span()))
RUVIA_DETAIL_PG_QUERY_METHOD(join_query, (pg_join_type type, const db_query& source, std::string_view alias, const db_expr& on, const pg_source_options& options), detail::db_dialect_access::join_query(query_, type, source, on, alias, options))
RUVIA_DETAIL_PG_QUERY_METHOD(join_query, (pg_join_type type, db_query&& source, std::string_view alias, const db_expr& on, const pg_source_options& options), detail::db_dialect_access::join_query(query_, type, std::move(source), on, alias, options))
RUVIA_DETAIL_PG_QUERY_METHOD(join_function, (pg_join_type type, const db_expr& function, std::string_view alias, const db_expr& on, const pg_source_options& options), detail::db_dialect_access::join_function(query_, type, function, on, alias, options))
RUVIA_DETAIL_PG_QUERY_METHOD(distinct_on, (argument_list<db_expr> expressions), query_.do_distinct_on(expressions.span()))
RUVIA_DETAIL_PG_QUERY_METHOD(lock, (const pg_lock_options& options), detail::db_dialect_access::lock(query_, options))
RUVIA_DETAIL_PG_QUERY_METHOD(with_query, (std::string_view name, const db_query& source, const pg_cte_options& options), detail::db_dialect_access::with_cte(query_, name, source, options))
RUVIA_DETAIL_PG_QUERY_METHOD(with_query, (std::string_view name, db_query&& source, const pg_cte_options& options), detail::db_dialect_access::with_cte(query_, name, std::move(source), options))
RUVIA_DETAIL_PG_QUERY_METHOD(combine_query, (pg_set_operation operation, const db_query& source), query_.do_combine(operation, source))
RUVIA_DETAIL_PG_QUERY_METHOD(combine_query, (pg_set_operation operation, db_query&& source), query_.do_combine(operation, std::move(source)))
RUVIA_DETAIL_PG_QUERY_METHOD(on_conflict, (pg_conflict_options conflict), query_.on_conflict(detail::to_db_conflict_options(std::move(conflict))))
RUVIA_DETAIL_PG_QUERY_METHOD(update_from, (std::string_view table, std::string_view alias), query_.do_update_from(table, alias))
RUVIA_DETAIL_PG_QUERY_METHOD(update_from_query, (const db_query& source, std::string_view alias), query_.do_update_from(source, alias))
RUVIA_DETAIL_PG_QUERY_METHOD(delete_using, (std::string_view table, std::string_view alias), query_.do_delete_using(table, alias))
RUVIA_DETAIL_PG_QUERY_METHOD(delete_using_query, (const db_query& source, std::string_view alias), query_.do_delete_using(source, alias))
#undef RUVIA_DETAIL_PG_QUERY_METHOD

db_statement pg_query::compile(db_parameter_mode mode) const {
    return query_.compile(db_driver::postgresql, mode);
}

namespace {

[[nodiscard]] bool is_valid_pg_type_name(std::string_view type_name) noexcept {
    if (type_name.empty()) {
        return false;
    }
    for (const char ch : type_name) {
        const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == ' ' || ch == '.';
        if (!ok) {
            return false;
        }
    }
    return true;
}

void append_pg_array_quoted_text(std::string& output, std::string_view text) {
    if (text.find('\0') != std::string_view::npos) {
        throw std::invalid_argument("PostgreSQL array text element must not contain NUL");
    }
    output.push_back('"');
    for (const char ch : text) {
        if (ch == '"' || ch == '\\') {
            output.push_back('\\');
        }
        output.push_back(ch);
    }
    output.push_back('"');
}

[[nodiscard]] std::string encode_pg_array_literal(std::span<const db_value> values) {
    std::string out;
    out.reserve(values.size() * 8U + 2U);
    out.push_back('{');
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (i != 0) {
            out.push_back(',');
        }
        const auto& val = values[i];
        switch (const auto type = val.type(); type) {
            case db_value_type::null:
                out.append("NULL");
                break;
            case db_value_type::string:
                append_pg_array_quoted_text(out, val.text());
                break;
            case db_value_type::signed_value:
                append_decimal(out, val.signed_value());
                break;
            case db_value_type::unsigned_value:
                append_decimal(out, val.unsigned_value());
                break;
            case db_value_type::double_:
                detail::append_db_number(out, val.double_value());
                break;
            case db_value_type::bool_:
                out.push_back(val.bool_value() ? 't' : 'f');
                break;
            case db_value_type::bytes: {
                const auto raw = val.bytes();
                out.append("\"\\\\x");
                append_lower_hex(out, raw);
                out.push_back('"');
                break;
            }
            case db_value_type::civil_date:
            case db_value_type::utc_microseconds: {
                std::array<char, detail::postgresql_params::value_slot_size> buf;
                const auto text = type == db_value_type::civil_date
                    ? detail::encode_pg_date(buf, val.civil_date_value())
                    : detail::encode_pg_timestamp(buf, val.utc_microseconds_value());
                out.push_back('"');
                out.append(text);
                out.push_back('"');
                break;
            }
            case db_value_type::uuid: {
                std::array<char, uuid::text_size> buf{};
                out.append(val.uuid_value().format_to(buf));
                break;
            }
            case db_value_type::decimal: {
                std::array<char, decimal::max_text_size> buf{};
                out.append(val.decimal_value().format_to(buf));
                break;
            }
        }
    }
    out.push_back('}');
    return out;
}

}  // namespace

pg_unnest_batch& pg_unnest_batch::add_column(std::string_view column_name, std::string_view pg_type, std::span<const db_value> values) & {
    if (values.empty()) {
        throw std::invalid_argument("pg_unnest_batch requires at least one row");
    }
    detail::validate_db_identifier(column_name, detail::sql_dialect_policy(db_driver::postgresql));
    if (!is_valid_pg_type_name(pg_type)) {
        throw std::invalid_argument("pg_unnest_batch received invalid PostgreSQL type name");
    }
    if (!columns_.empty() && values.size() != row_count_) {
        throw std::invalid_argument("pg_unnest_batch column row counts must match");
    }
    auto literal = encode_pg_array_literal(values);
    columns_.push_back(column_meta{.name_ = std::string(column_name), .pg_type_ = std::string(pg_type)});
    try {
        params_.push_back(db_value::owned(std::move(literal)));
    } catch (...) {
        columns_.pop_back();
        throw;
    }
    row_count_ = values.size();
    return *this;
}

std::string pg_unnest_batch::unnest_sql(std::size_t first_param) const {
    if (columns_.empty()) {
        throw std::logic_error("pg_unnest_batch has no columns");
    }
    if (first_param == 0) {
        throw std::invalid_argument("pg_unnest_batch parameter index must be >= 1");
    }
    std::string sql("unnest(");
    for (std::size_t i = 0; i < columns_.size(); ++i) {
        if (i != 0) {
            sql.append(", ");
        }
        sql.push_back('$');
        append_decimal(sql, static_cast<std::uint64_t>(first_param + i));
        sql.append("::");
        sql.append(columns_[i].pg_type_);
        sql.append("[]");
    }
    sql.append(") AS t(");
    for (std::size_t i = 0; i < columns_.size(); ++i) {
        if (i != 0) {
            sql.append(", ");
        }
        detail::append_db_identifier(sql, columns_[i].name_, db_driver::postgresql);
    }
    sql.push_back(')');
    return sql;
}

std::string pg_unnest_batch::insert_into_sql(std::string_view table, const pg_unnest_insert_options& options) const {
    if (columns_.empty()) {
        throw std::logic_error("pg_unnest_batch has no columns");
    }
    if (options.returning_all_ && !options.returning_columns_.empty()) {
        throw std::invalid_argument("pg_unnest_insert_options cannot combine returning_all_ with returning_columns_");
    }
    std::string sql("INSERT INTO ");
    detail::append_db_qualified_identifier(sql, table, db_driver::postgresql);
    sql.append(" (");
    for (std::size_t i = 0; i < columns_.size(); ++i) {
        if (i != 0) {
            sql.append(", ");
        }
        detail::append_db_identifier(sql, columns_[i].name_, db_driver::postgresql);
    }
    sql.append(") SELECT ");
    for (std::size_t i = 0; i < columns_.size(); ++i) {
        if (i != 0) {
            sql.append(", ");
        }
        detail::append_db_identifier(sql, columns_[i].name_, db_driver::postgresql);
    }
    sql.append(" FROM ");
    sql.append(unnest_sql(1));
    if (options.on_conflict_) {
        const auto& conflict = *options.on_conflict_;
        const bool has_cols = !conflict.target_columns_.empty();
        const bool has_constraint = !conflict.constraint_name_.empty();
        if (has_cols && has_constraint) {
            throw std::invalid_argument("pg_unnest_conflict_options cannot specify both target_columns_ and constraint_name_");
        }
        if (!conflict.do_nothing_ && !has_cols && !has_constraint) {
            throw std::invalid_argument("pg_unnest_conflict_options DO UPDATE requires target_columns_ or constraint_name_");
        }
        if (conflict.do_nothing_ && !conflict.update_columns_.empty()) {
            throw std::invalid_argument("pg_unnest_conflict_options cannot combine do_nothing_ with update_columns_");
        }
        sql.append(" ON CONFLICT");
        if (has_cols) {
            sql.append(" (");
            for (std::size_t i = 0; i < conflict.target_columns_.size(); ++i) {
                if (i != 0) {
                    sql.append(", ");
                }
                detail::append_db_identifier(sql, conflict.target_columns_[i], db_driver::postgresql);
            }
            sql.push_back(')');
        } else if (has_constraint) {
            sql.append(" ON CONSTRAINT ");
            detail::append_db_identifier(sql, conflict.constraint_name_, db_driver::postgresql);
        }
        if (conflict.do_nothing_) {
            sql.append(" DO NOTHING");
        } else {
            std::vector<std::string_view> updates;
            if (!conflict.update_columns_.empty()) {
                updates.reserve(conflict.update_columns_.size());
                for (const auto& col : conflict.update_columns_) {
                    updates.push_back(col);
                }
            } else {
                for (const auto& col : columns_) {
                    const bool is_target = std::ranges::any_of(conflict.target_columns_, [&](const std::string& target) {
                        return target == col.name_;
                    });
                    if (!is_target) {
                        updates.push_back(col.name_);
                    }
                }
            }
            if (updates.empty()) {
                throw std::invalid_argument("pg_unnest_conflict_options DO UPDATE has no columns to update");
            }
            sql.append(" DO UPDATE SET ");
            for (std::size_t i = 0; i < updates.size(); ++i) {
                if (i != 0) {
                    sql.append(", ");
                }
                detail::append_db_identifier(sql, updates[i], db_driver::postgresql);
                sql.append(" = EXCLUDED.");
                detail::append_db_identifier(sql, updates[i], db_driver::postgresql);
            }
        }
    }
    if (options.returning_all_) {
        sql.append(" RETURNING *");
    } else if (!options.returning_columns_.empty()) {
        sql.append(" RETURNING ");
        for (std::size_t i = 0; i < options.returning_columns_.size(); ++i) {
            if (i != 0) {
                sql.append(", ");
            }
            detail::append_db_identifier(sql, options.returning_columns_[i], db_driver::postgresql);
        }
    }
    return sql;
}

}  // namespace ruvia

#endif  // RUVIA_ENABLE_POSTGRESQL
