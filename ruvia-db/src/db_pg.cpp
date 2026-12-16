#include "ruvia/db_pg_query.h"
#include "ruvia/db_pg_repository.h"

#ifdef RUVIA_ENABLE_POSTGRESQL

#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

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
        .nowait_ = options.nowait_,
        .skip_locked_ = options.skip_locked_,
        .tables_ = options.tables_,
    };
}

[[nodiscard]] db_conflict_options to_db_conflict_options(const pg_conflict_options& conflict) noexcept {
    return {
        .conflict_target_ = conflict.conflict_target_,
        .constraint_ = conflict.constraint_,
        .index_predicate_ = conflict.index_predicate_,
        .do_nothing_ = conflict.do_nothing_,
        .update_columns_ = conflict.update_columns_,
        .update_set_ = conflict.update_set_,
        .update_where_ = conflict.update_where_,
        .skip_update_if_no_values_changed_ = conflict.skip_update_if_no_values_changed_,
        .any_unique_key_ = false,
    };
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
        query.with_columns(name, source, materialization, columns);
    }
    static void combine(db_query& query, pg_set_operation operation, const db_query& source) {
        query.do_combine(operation, source);
    }
    static void combine(db_query& query, pg_set_operation operation, db_query&& source) {
        query.do_combine(operation, std::move(source));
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
};

db_predicate pg_json_has_string_keys(const db_expr& target, db_binary_op op, std::span<const std::string> keys) {
    std::vector<std::string_view> views;
    views.reserve(keys.size());
    for (const auto& key : keys) {
        views.emplace_back(key);
    }
    return db_dialect_access::make_predicate(db_owned_expression::make_json_path_op(db_dialect_access::owned(target), op, views));
}

void pg_qb_from_function(db_query_builder_core& core, const db_expr& function, std::string_view alias, const pg_source_options& options) {
    core.require_plain_projection();
    db_dialect_access::from_function(core.raw_query(), function, alias.empty() ? core.alias() : alias, options);
}

void pg_qb_join_function(db_query_builder_core& core, pg_join_type type, const db_expr& function, std::string_view alias, const db_predicate& on, const pg_source_options& options) {
    db_dialect_access::join_function(core.raw_query(), type, function, core.import_predicate(on), alias, options);
}

void pg_qb_distinct_on(db_query_builder_core& core, std::span<const db_expr> expressions) {
    import_db_expressions(expressions, [&core](const db_expr& expression) {
        return db_expr(core.import_entity_expression(expression));
    }, [&core](std::span<const db_expr> imported) {
        db_dialect_access::distinct_on(core.raw_query(), imported);
    });
}

void pg_qb_join_table(db_query_builder_core& core, pg_join_type type, std::string_view joined_table, std::string_view alias, const db_predicate& on) {
    db_dialect_access::join_table(core.raw_query(), type, joined_table, import_join_predicate(core.raw_query(), on, core.meta().table_name_, core.alias(), joined_table, alias), alias, {});
}

void pg_qb_join_using_table(db_query_builder_core& core, pg_join_type type, std::string_view joined_table, std::string_view alias, std::span<const std::string_view> using_columns) {
    db_dialect_access::join_table(core.raw_query(), type, joined_table, {}, alias, using_columns);
}

void pg_qb_join_builder(db_query_builder_core& core, pg_join_type type, const db_query_builder_core& source, std::string_view alias, const db_predicate& on, const pg_source_options& options) {
    source.require_plain_projection();
    std::optional<db_query> scratch;
    db_dialect_access::join_query(core.raw_query(), type, source.target(scratch), import_join_predicate(core.raw_query(), on, core.meta().table_name_, core.alias(), source.meta().table_name_, alias), alias, options);
}

void pg_qb_join_query(db_query_builder_core& core, pg_join_type type, const db_query& source, std::string_view alias, const db_predicate& on, const pg_source_options& options) {
    db_dialect_access::join_query(core.raw_query(), type, source, core.import_predicate(on), alias, options);
}

void pg_qb_join_cte(db_query_builder_core& core, pg_join_type type, std::string_view name, std::string_view alias, const db_predicate& on) {
    db_dialect_access::join_table(core.raw_query(), type, name, core.import_predicate(on), alias, {});
}

void pg_qb_join_cte_using(db_query_builder_core& core, pg_join_type type, std::string_view name, std::string_view alias, std::span<const std::string_view> using_columns) {
    db_dialect_access::join_table(core.raw_query(), type, name, {}, alias, using_columns);
}

void pg_qb_lock(db_query_builder_core& core, const pg_lock_options& options) {
    db_dialect_access::lock(core.raw_query(), options);
}

void pg_qb_with_query(db_query_builder_core& core, std::string_view name, const db_query& source, const pg_cte_options& options) {
    if (source.has_writes()) {
        core.require_plain_projection();
    }
    db_dialect_access::with_cte(core.raw_query(), name, source, options);
}

void pg_qb_with_values(db_query_builder_core& core, std::string_view name, const db_values_builder& values, pg_materialization materialization) {
    db_dialect_access::with_columns(core.raw_query(), name, values.query(), materialization, values.columns());
}

void pg_qb_combine(db_query_builder_core& core, pg_set_operation operation, const db_query_builder_core& source) {
    core.require_plain_projection();
    source.require_plain_projection();
    std::optional<db_query> scratch;
    db_dialect_access::combine(core.raw_query(), operation, source.target(scratch));
}

void pg_wb_update_from_table(db_write_builder_core& core, std::string_view table, std::string_view alias) {
    db_dialect_access::update_from(core.raw_query(), table, alias);
}

void pg_wb_update_from_builder(db_write_builder_core& core, const db_query_builder_core& source, std::string_view alias) {
    source.require_plain_projection();
    std::optional<db_query> scratch;
    db_dialect_access::update_from(core.raw_query(), source.target(scratch), alias);
}

void pg_wb_delete_using_table(db_write_builder_core& core, std::string_view table, std::string_view alias) {
    db_dialect_access::delete_using(core.raw_query(), table, alias);
}

void pg_wb_delete_using_builder(db_write_builder_core& core, const db_query_builder_core& source, std::string_view alias) {
    source.require_plain_projection();
    std::optional<db_query> scratch;
    db_dialect_access::delete_using(core.raw_query(), source.target(scratch), alias);
}

void pg_wb_join_table(db_write_builder_core& core, pg_join_type type, std::string_view joined_table, std::string_view alias, const db_predicate& on) {
    db_dialect_access::join_table(core.raw_query(), type, joined_table, import_join_predicate(core.raw_query(), on, core.meta().table_name_, core.alias(), joined_table, alias), alias, {});
}

void pg_wb_join_builder(db_write_builder_core& core, pg_join_type type, const db_query_builder_core& source, std::string_view alias, const db_predicate& on, const pg_source_options& options) {
    source.require_plain_projection();
    std::optional<db_query> scratch;
    db_dialect_access::join_query(core.raw_query(), type, source.target(scratch), import_join_predicate(core.raw_query(), on, core.meta().table_name_, core.alias(), source.meta().table_name_, alias), alias, options);
}

void pg_wb_join_query(db_write_builder_core& core, pg_join_type type, const db_query& source, std::string_view alias, const db_predicate& on, const pg_source_options& options) {
    db_dialect_access::join_query(core.raw_query(), type, source, on.expression(core.raw_query(), core.meta().table_name_, core.alias()), alias, options);
}

void pg_wb_join_cte(db_write_builder_core& core, pg_join_type type, std::string_view name, std::string_view alias, const db_predicate& on) {
    db_dialect_access::join_table(core.raw_query(), type, name, on.expression(core.raw_query(), core.meta().table_name_, core.alias()), alias, {});
}

void pg_wb_join_function(db_write_builder_core& core, pg_join_type type, const db_expr& function, std::string_view alias, const db_predicate& on, const pg_source_options& options) {
    db_dialect_access::join_function(core.raw_query(), type, function, on.expression(core.raw_query(), core.meta().table_name_, core.alias()), alias, options);
}

void pg_wb_on_conflict(db_write_builder_core& core, const pg_conflict_options& options) {
    core.on_conflict(to_db_conflict_options(options));
}

void pg_wb_with_query(db_write_builder_core& core, std::string_view name, const db_query& source, const pg_cte_options& options) {
    db_dialect_access::with_cte(core.raw_query(), name, source, options);
}

void pg_wb_with_values(db_write_builder_core& core, std::string_view name, const db_values_builder& values, pg_materialization materialization) {
    db_dialect_access::with_columns(core.raw_query(), name, values.query(), materialization, values.columns());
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

pg_query& pg_query::from(std::string_view table, std::string_view alias) & {
    base_type::from(table, alias);
    return *this;
}

pg_query& pg_query::from_query(const db_query& source, std::string_view alias, const pg_source_options& options) & {
    detail::db_dialect_access::from_query(query_, source, alias, options);
    return *this;
}

pg_query& pg_query::from_query(db_query&& source, std::string_view alias, const pg_source_options& options) & {
    detail::db_dialect_access::from_query(query_, std::move(source), alias, options);
    return *this;
}

pg_query& pg_query::from_function(const db_expr& function, std::string_view alias, const pg_source_options& options) & {
    detail::db_dialect_access::from_function(query_, function, alias, options);
    return *this;
}

pg_query& pg_query::join(pg_join_type type, std::string_view table, const db_expr& on) & {
    detail::db_dialect_access::join_table(query_, type, table, on, {}, {});
    return *this;
}

pg_query& pg_query::join(pg_join_type type, std::string_view table, std::string_view alias, const db_expr& on) & {
    detail::db_dialect_access::join_table(query_, type, table, on, alias, {});
    return *this;
}

pg_query& pg_query::join_using(pg_join_type type, std::string_view table, argument_list<std::string_view> using_columns) & {
    detail::db_dialect_access::join_table(query_, type, table, {}, {}, using_columns.span());
    return *this;
}

pg_query& pg_query::join_using(pg_join_type type, std::string_view table, std::string_view alias, argument_list<std::string_view> using_columns) & {
    detail::db_dialect_access::join_table(query_, type, table, {}, alias, using_columns.span());
    return *this;
}

pg_query& pg_query::join_query(pg_join_type type, const db_query& source, std::string_view alias, const db_expr& on, const pg_source_options& options) & {
    detail::db_dialect_access::join_query(query_, type, source, on, alias, options);
    return *this;
}

pg_query& pg_query::join_query(pg_join_type type, db_query&& source, std::string_view alias, const db_expr& on, const pg_source_options& options) & {
    detail::db_dialect_access::join_query(query_, type, std::move(source), on, alias, options);
    return *this;
}

pg_query& pg_query::join_function(pg_join_type type, const db_expr& function, std::string_view alias, const db_expr& on, const pg_source_options& options) & {
    detail::db_dialect_access::join_function(query_, type, function, on, alias, options);
    return *this;
}

pg_query& pg_query::distinct_on(argument_list<db_expr> expressions) & {
    detail::db_dialect_access::distinct_on(query_, expressions.span());
    return *this;
}

pg_query& pg_query::lock(const pg_lock_options& options) & {
    detail::db_dialect_access::lock(query_, options);
    return *this;
}

pg_query& pg_query::with_query(std::string_view name, const db_query& source, const pg_cte_options& options) & {
    detail::db_dialect_access::with_cte(query_, name, source, options);
    return *this;
}

pg_query& pg_query::with_query(std::string_view name, db_query&& source, const pg_cte_options& options) & {
    detail::db_dialect_access::with_cte(query_, name, std::move(source), options);
    return *this;
}

pg_query& pg_query::combine_query(pg_set_operation operation, const db_query& source) & {
    detail::db_dialect_access::combine(query_, operation, source);
    return *this;
}

pg_query& pg_query::combine_query(pg_set_operation operation, db_query&& source) & {
    detail::db_dialect_access::combine(query_, operation, std::move(source));
    return *this;
}

pg_query& pg_query::on_conflict(const pg_conflict_options& conflict) & {
    query_.on_conflict(detail::to_db_conflict_options(conflict));
    return *this;
}

pg_query& pg_query::update_from(std::string_view table, std::string_view alias) & {
    detail::db_dialect_access::update_from(query_, table, alias);
    return *this;
}

pg_query& pg_query::update_from_query(const db_query& source, std::string_view alias) & {
    detail::db_dialect_access::update_from(query_, source, alias);
    return *this;
}

pg_query& pg_query::delete_using(std::string_view table, std::string_view alias) & {
    detail::db_dialect_access::delete_using(query_, table, alias);
    return *this;
}

pg_query& pg_query::delete_using_query(const db_query& source, std::string_view alias) & {
    detail::db_dialect_access::delete_using(query_, source, alias);
    return *this;
}

db_statement pg_query::compile(db_parameter_mode mode) const {
    return query_.compile(db_driver::postgresql, mode);
}

}  // namespace ruvia

#endif  // RUVIA_ENABLE_POSTGRESQL
