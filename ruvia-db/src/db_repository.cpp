#include "ruvia/db_repository.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "db_query_storage.h"
#include "db_sql_dialect.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/db_executor.h"
#include "ruvia/db_query.h"
#include "ruvia/decimal_text.h"
#include "ruvia/entity_storage.h"

namespace ruvia::detail {

const db_column_info& require_db_column(std::span<const db_column_info> columns, std::string_view name) {
    const auto found = std::ranges::find(columns, name, &db_column_info::name_);
    if (found == columns.end()) {
        throw std::invalid_argument("unknown database entity column");
    }
    return *found;
}

void validate_insert_columns(std::span<const db_column_info> entity_columns, std::span<const std::string_view> columns) {
    if (columns.empty()) {
        throw std::invalid_argument("insert_from requires target columns");
    }
    for (const auto column : columns) {
        if (!require_db_column(entity_columns, column).writable_) {
            throw std::invalid_argument("insert_from cannot write a generated column");
        }
    }
}

void apply_entity_upsert(db_query& query, std::span<const db_column_info> entity_columns, std::span<db_assignment> updates, std::span<const std::string_view> inserted_columns, const db_conflict_options& options, db_driver driver, std::string_view table, std::string_view qualifier, std::string_view update_date, std::string_view version) {
    if ((options.skip_update_if_no_values_changed_ || !options.index_predicate_.empty() || !options.update_where_.empty()) && driver != db_driver::postgresql) {
        throw std::invalid_argument("conditional repository upsert requires PostgreSQL");
    }
    for (const auto& name : options.conflict_target_) {
        require_db_column(entity_columns, name);
    }
    for (const auto& name : options.update_columns_) {
        if (!require_db_column(entity_columns, name).writable_) {
            throw std::invalid_argument("repository upsert cannot update a generated column");
        }
    }
    for (std::size_t i = 0; i < options.update_set_.size(); ++i) {
        const auto& item = options.update_set_[i];
        if (!require_db_column(entity_columns, item.column_).writable_ || item.empty() || options.do_nothing_) {
            throw std::invalid_argument("upsert expression requires a writable column and update action");
        }
        for (std::size_t j = 0; j < i; ++j) {
            if (options.update_set_[j].column_ == item.column_) {
                throw std::invalid_argument("duplicate upsert expression column");
            }
        }
    }
    if (options.do_nothing_ && !options.update_where_.empty()) {
        throw std::invalid_argument("upsert update condition requires an update action");
    }
    const auto conflict_target = options.conflict_target_.view();
    if (driver == db_driver::postgresql) {
        if (conflict_target.empty() && options.constraint_.empty() && !options.do_nothing_) {
            throw std::invalid_argument("PostgreSQL upsert requires an explicit conflict_target or constraint");
        }
        if (options.any_unique_key_) {
            throw std::invalid_argument("any_unique_key is specific to MariaDB");
        }
    } else {
        if (options.do_nothing_ || !options.constraint_.empty()) {
            throw std::invalid_argument("MariaDB upsert does not support ON CONSTRAINT or DO NOTHING");
        }
        if (conflict_target.empty() && !options.any_unique_key_) {
            throw std::invalid_argument("MariaDB upsert requires an explicit conflict_target or any_unique_key_");
        }
    }
    const auto alias = qualifier == table ? std::string_view{} : qualifier;
    std::size_t update_count = 0;
    db_expression update_where;
    bool do_nothing = options.do_nothing_;
    if (!do_nothing) {
        for (const auto& column : entity_columns) {
            const auto name = column.name_;
            const auto custom = std::ranges::find_if(options.update_set_, [name](const auto& item) {
                return item.column_ == name;
            });
            bool selected = custom != options.update_set_.end();
            if (!selected) {
                selected = options.update_columns_.empty() ? column.conflict_updatable_ && std::ranges::find(inserted_columns, name) != inserted_columns.end() && std::ranges::find(conflict_target, borrowed_text(name)) == conflict_target.end() : column.writable_ && std::ranges::find(options.update_columns_, borrowed_text(name)) != options.update_columns_.end();
            }
            if (!selected) {
                continue;
            }
            const auto value = custom == options.update_set_.end() ? query.excluded(name) : custom->expression(query, table, alias);
            updates[update_count++] = {name, db_expr(value, {}, db_qualifier_binding::explicit_alias)};
            if (options.skip_update_if_no_values_changed_) {
                const auto changed = query.binary(query.column(name, qualifier), db_binary_op::is_distinct_from, value);
                update_where = update_where.empty() ? changed : query.binary(update_where, db_binary_op::or_, changed);
            }
        }
        if (update_count != 0) {
            const auto assigned_count = update_count;
            const auto assigned = [&](std::string_view name) {
                return std::ranges::any_of(updates.first(assigned_count), [name](const auto& item) {
                    return item.column_ == name;
                });
            };
            append_lifecycle_assignments(qualifier, update_date, version, assigned, [&](std::string_view name, db_expr value) {
                updates[update_count++] = {name, std::move(value)};
            });
        } else if (driver == db_driver::postgresql) {
            do_nothing = true;
        }
    }
    if (!options.update_where_.empty()) {
        const auto condition = options.update_where_.expression(query, table, alias);
        update_where = update_where.empty() ? condition : query.binary(update_where, db_binary_op::and_, condition);
    }
    if (driver == db_driver::mariadb) {
        if (update_count == 0) {
            throw std::invalid_argument("MariaDB ON DUPLICATE KEY UPDATE requires at least one updatable column");
        }
        query.on_conflict({
            .update_set_ = std::span<const db_assignment>(updates.data(), update_count),
            .any_unique_key_ = true,
        });
        return;
    }
    query.on_conflict({
        .conflict_target_ = conflict_target,
        .constraint_ = options.constraint_,
        .index_predicate_ = options.index_predicate_.expression(query, table, alias),
        .do_nothing_ = do_nothing,
        .update_set_ = std::span<const db_assignment>(updates.data(), update_count),
        .update_where_ = update_where,
        .any_unique_key_ = false,
    });
}

void db_relation_plan::append_preload_filter(db_query& query, std::string_view alias, std::span<const std::string_view> columns, std::span<const db_value> values) {
    // Build the row-major IN list directly in its final query. A composite
    // key contributes one tuple node on each side, a scalar no tuple at all.
    const auto width = columns.size();
    const auto count = values.size() / width;
    const auto tuples = width == 1 ? 0 : count + 1;
    auto& s = query.storage();
    s.nodes_.reserve(s.nodes_.size() + width + values.size() + tuples + 2 + static_cast<std::size_t>(query.has_where()));
    s.values_.reserve(s.values_.size() + values.size());
    s.node_lists_.reserve(s.node_lists_.size() + count + (width == 1 ? 0 : (count + 1) * width));
    const auto operand = [&query, &s](auto fields, auto bind) {
        if (fields.size() == 1) {
            return bind(fields.front());
        }
        auto tuple = query.make_node(db_node_kind::tuple);
        tuple.args_ = claim_db_span(s.node_lists_, fields.size());
        auto pos = tuple.args_.offset_;
        for (const auto& field : fields) {
            const auto child = query.require_expression(bind(field));
            s.node_lists_[pos++] = to_db_u32(child);
        }
        return query.push_node(std::move(tuple));
    };
    const auto left = operand(columns, [&](std::string_view name) {
        return query.column(name, alias);
    });
    auto list = query.make_node(db_node_kind::list);
    list.args_ = claim_db_span(s.node_lists_, count);
    auto pos = list.args_.offset_;
    while (!values.empty()) {
        const auto item = operand(values.first(width), [&](const db_value& value) {
            return query.value(value);
        });
        s.node_lists_[pos++] = to_db_u32(query.require_expression(item));
        values = values.subspan(width);
    }
    query.and_where(query.binary(left, db_binary_op::in, query.push_node(std::move(list))));
}

std::size_t db_relation_plan::find(std::size_t parent_value, std::size_t relation) const noexcept {
    for (std::size_t i = 0; i < nodes_.size(); ++i) {
        if (nodes_[i].parent_ == parent_value && nodes_[i].relation_ == relation) {
            return i;
        }
    }
    return root;
}

std::string db_relation_plan::normalize(std::string_view root_alias, std::string_view path) const {
    if (path.size() > root_alias.size() && path.starts_with(root_alias) && path[root_alias.size()] == '.') {
        path.remove_prefix(root_alias.size() + 1);
    } else if (const auto dot = path.find('.'); dot != std::string_view::npos) {
        for (const auto& node : nodes_) {
            if (path.substr(0, dot) == node.alias_) {
                const auto suffix = path.substr(dot);
                std::string result_value;
                result_value.reserve(node.path_.size() + suffix.size());
                result_value.append(node.path_);
                result_value.append(suffix);
                return result_value;
            }
        }
    }
    return std::string(path);
}

bool db_relation_plan::uses_source_name(const db_query& query, std::string_view name) {
    const auto& s = query.storage();
    return (s.source_ && source_binds_name(*s.source_, name)) || std::ranges::any_of(s.joins_, [&](const auto& join) {
        return source_binds_name(join.source_, name);
    });
}

bool db_relation_plan::uses_projection_name(const db_query& query, std::string_view name) {
    const auto& s = query.storage();
    return std::ranges::any_of(s.projections_, [&](auto index) {
        const auto& node_value = s.nodes_[index];
        return (node_value.kind_ == db_node_kind::column || node_value.kind_ == db_node_kind::alias) && arena_text(s, node_value.text_) == name;
    });
}

std::optional<db_query> db_relation_plan::prepare_entity_read(const db_query& query, std::span<const std::string_view> primary_key, std::string_view root_alias, db_driver driver) {
    const auto& s = query.storage();
    if (s.kind_ != db_query_kind::select || primary_key.empty()) {
        throw std::invalid_argument("relation loading requires an entity SELECT with a primary key");
    }
    const bool paginated = s.limit_.has_value() || s.offset_.has_value();
    const bool scope_lock = driver == db_driver::postgresql && s.lock_ && s.lock_->tables_.empty();
    if (!paginated && !scope_lock) {
        return std::nullopt;
    }
    if (paginated) {
        if (query.has_grouping() || !s.set_operations_.empty() || !s.distinct_on_.empty()) {
            throw std::invalid_argument("paged relation loading requires an ungrouped SELECT without set operations or DISTINCT ON");
        }
        if (s.lock_ && s.lock_->skip_locked_) {
            throw std::invalid_argument("paged relation loading cannot combine SKIP LOCKED with collection expansion");
        }
    }
    if (!paginated) {
        auto result_value = query.clone();
        if (scope_lock) {
            result_value.storage().lock_->tables_.emplace_back(root_alias);
        }
        return result_value;
    }

    // A bare ORDER BY name can refer to an output column. Resolve it against
    // the source projections once before deriving both lean snapshots so
    // `ranked` never clones heavy projection or CTE subtrees just to drop them.
    std::vector<db_stored_order> resolved_orders = s.order_by_;
    for (auto& order : resolved_orders) {
        const auto& node_value = s.nodes_[order.expression_];
        if (node_value.kind_ == db_node_kind::column && node_value.qualifier_index() == no_db_u32) {
            const auto order_name = arena_text(s, node_value.text_);
            for (const auto index : s.projections_) {
                const auto& projection = s.nodes_[index];
                if ((projection.kind_ == db_node_kind::alias || projection.kind_ == db_node_kind::column) && arena_text(s, projection.text_) == order_name) {
                    order.expression_ = projection.kind_ == db_node_kind::alias ? projection.left_node() : index;
                    break;
                }
            }
        }
    }

    auto result_value = query.snapshot(db_query_snapshot_options{
        .include_pagination_ = false,
        .replacement_orders_ = resolved_orders,
    });
    if (scope_lock) {
        result_value.storage().lock_->tables_.emplace_back(root_alias);
    }

    // Select a page of root identities before filtering the expanded result.
    // Ranking makes joined ordering deterministic for each root, and avoids
    // applying LIMIT to child rows or truncating a loaded collection.
    // Refer to the outer WITH bindings rather than duplicating CTE declarations.
    auto ranked = query.snapshot(db_query_snapshot_options{
        .include_projections_ = false,
        .include_distinct_ = false,
        .include_orders_ = false,
        .include_pagination_ = false,
        .include_lock_ = false,
        .include_ctes_ = false,
        .include_cache_ = false,
        .replacement_orders_ = resolved_orders,
    });
    auto& rank_storage = ranked.storage();
    auto orders = std::exchange(rank_storage.order_by_, {});

    constexpr std::string_view key_prefix = "__ruvia_page_key_";
    constexpr std::string_view order_prefix = "__ruvia_page_order_";
    std::array<char, order_prefix.size() + max_decimal_size> alias_buffer;
    const auto alias_name = [&alias_buffer](std::string_view prefix, std::size_t index) noexcept -> std::string_view {
        auto* const digits = std::ranges::copy(prefix, alias_buffer.data()).out;
        const auto suffix = format_decimal(std::span<char, max_decimal_size>(digits, max_decimal_size), index);
        return {alias_buffer.data(), prefix.size() + suffix.size()};
    };
    auto window = ranked.make_node(db_node_kind::window);
    window.args_ = claim_db_span(rank_storage.node_lists_, primary_key.size());
    for (std::size_t i = 0; i < primary_key.size(); ++i) {
        const auto name = alias_name(key_prefix, i);
        const auto key = ranked.column(primary_key[i], root_alias);
        rank_storage.node_lists_[window.args_.offset_ + i] = to_db_u32(ranked.require_expression(key));
        ranked.add_select(db_expr(ranked.alias(key, name)));
    }
    if (orders.empty()) {
        orders.reserve(primary_key.size());
        for (const auto key : arena_node_list(rank_storage, window.args_)) {
            orders.push_back({key, order_direction::asc, db_nulls_order::default_});
        }
    }
    // Give the outer result the same stable tie order as its page.
    for (const auto key : primary_key) {
        result_value.add_order_by(result_value.column(key, root_alias));
    }
    for (std::size_t i = 0; i < orders.size(); ++i) {
        const auto name = alias_name(order_prefix, i);
        ranked.add_select(db_expr(ranked.alias(db_expression(&rank_storage, orders[i].expression_), name)));
    }
    window.set_left_node(ranked.require_expression(ranked.call("row_number")));
    window.set_orders_span(copy_db_span(rank_storage.orders_, orders));
    const auto window_expr = ranked.push_node(std::move(window));
    ranked.add_select(db_expr(ranked.alias(window_expr, "__ruvia_page_rank")));

    // The ranked projections already own the aliases, keys first, then ordering.
    const auto ranked_name = [&rank_storage](std::size_t projection) noexcept -> std::string_view {
        return arena_text(rank_storage, rank_storage.nodes_[rank_storage.projections_[projection]].text_);
    };

    db_query page;
    for (std::size_t i = 0; i < primary_key.size(); ++i) {
        page.add_select(db_expr(page.column(ranked_name(i), "__ruvia_ranked")));
    }
    for (std::size_t i = 0; i < orders.size(); ++i) {
        page.add_order_by(page.column(ranked_name(primary_key.size() + i), "__ruvia_ranked"), orders[i].direction_, orders[i].nulls_);
    }
    page.where(page.binary(page.column("__ruvia_page_rank", "__ruvia_ranked"), db_binary_op::equal, page.value(1)));
    // Break ordering ties using the complete primary key, including composite keys.
    for (std::size_t i = 0; i < primary_key.size(); ++i) {
        page.add_order_by(page.column(ranked_name(i), "__ruvia_ranked"));
    }
    page.limit(s.limit_ ? std::optional<query_row_count>(*s.limit_) : std::nullopt).offset(s.offset_ ? std::optional<query_row_count>(*s.offset_) : std::nullopt);
    db_query included;
    const auto page_alias = root_alias == "__ruvia_page" ? "__ruvia_page_1" : "__ruvia_page";
    included.select(db_expr(included.value(1)));
    for (std::size_t i = 0; i < primary_key.size(); ++i) {
        included.and_where(included.binary(included.column(ranked_name(i), page_alias), db_binary_op::equal, included.column(primary_key[i], root_alias)));
    }
    page.from(std::move(ranked), "__ruvia_ranked");
    included.from(std::move(page), page_alias);
    result_value.and_where(result_value.exists(std::move(included)));
    return result_value;
}

std::string db_relation_plan::unique_alias(const db_query& query, std::string_view reserved) {
    constexpr std::string_view prefix = "__ruvia_relation_";
    std::string alias;
    alias.reserve(32);
    alias.append(prefix);
    for (;;) {
        alias.resize(prefix.size());
        append_db_number(alias, static_cast<std::uint64_t>(next_alias_++));
        if (alias != reserved && !uses_source_name(query, alias)) {
            return alias;
        }
    }
}

std::string db_relation_plan::unique_projection(const db_query& query, std::size_t& next) {
    constexpr std::string_view prefix = "__ruvia_column_";
    std::string name;
    name.reserve(32);
    name.append(prefix);
    for (;;) {
        name.resize(prefix.size());
        append_db_number(name, static_cast<std::uint64_t>(next++));
        if (!uses_projection_name(query, name)) {
            return name;
        }
    }
}

void db_relation_plan::conjunction(db_query& query, db_expression& predicate, db_expression term) {
    predicate = predicate.empty() ? term : query.binary(predicate, db_binary_op::and_, term);
}

db_selected_projection apply_projection(db_query& query, std::span<const db_selection> selection, std::string_view qualifier, bool returning, std::string_view root_table, const db_selected_projection* previous) {
    if (selection.empty()) {
        throw std::invalid_argument("projection requires at least one field");
    }
    db_selected_projection result;
    const auto named_count = static_cast<std::size_t>(std::ranges::count_if(selection, [](const auto& field) {
        return !field.is_wildcard();
    }));
    result.columns_.reserve((previous ? previous->columns_.size() : 0) + named_count);
    if (previous) {
        result.columns_ = previous->columns_;
        result.wildcard_ = previous->wildcard_;
    }
    const auto alias = qualifier == root_table ? std::string_view{} : qualifier;
    const auto import_field = [&](const db_selection& field) -> db_selection {
        if (field.is_wildcard()) {
            if (!field.column_.empty()) {
                throw std::invalid_argument("wildcard projections cannot have a result alias");
            }
            result.wildcard_ = true;
            return db_expr(field.expression(query, root_table, alias));
        }
        if (field.column_.empty() || std::ranges::find(result.columns_, std::string_view(field.column_)) != result.columns_.end()) {
            throw std::invalid_argument("projection requires unique nonempty field names");
        }
        result.columns_.emplace_back(field.column_);
        auto expression = !field.has_expression() ? db_expr(db_owned_expression::make_static_column(field.column_, qualifier, {})) : db_expr(field.expression(query, root_table, alias));
        return db_selection(field.column_, std::move(expression));
    };
    const auto publish = [&](std::span<const db_selection> values) {
        if (returning) {
            query.returning(values);
        } else if (previous) {
            for (const auto& value : values) {
                query.add_select(value);
            }
        } else {
            query.select(values);
        }
    };
    import_db_expressions(selection, import_field, publish);
    return result;
}

std::string format_truncate_table(std::string_view table, db_driver driver) {
    std::string sql;
    sql.reserve(17U + table.size());
    sql.append("TRUNCATE TABLE ");
    append_db_qualified_identifier(sql, table, driver);
    return sql;
}

void select_entity_columns(db_query& query, const db_entity_runtime_meta& meta, std::string_view alias) {
    const auto qualifier = alias.empty() ? meta.table_name_ : alias;
    const auto count = meta.columns_.size();
    std::array<db_selection, 32> inline_columns{};
    std::vector<db_selection> heap_columns;
    std::span<db_selection> columns;
    if (count <= inline_columns.size()) {
        columns = std::span(inline_columns).first(count);
    } else {
        heap_columns.resize(count);
        columns = heap_columns;
    }
    for (std::size_t index = 0; index < count; ++index) {
        columns[index] = db_expr(db_owned_expression::make_static_column(meta.columns_[index].name_, qualifier, {}));
    }
    query.select(std::span<const db_selection>(columns.data(), columns.size()));
    query.from(meta.table_name_, alias);
}

void stamp_lifecycle_columns(db_query& query, const db_entity_runtime_meta& meta, std::string_view qualifier) {
    append_lifecycle_assignments(qualifier, meta.update_date_column_, meta.version_column_, [](std::string_view) noexcept {
        return false;
    }, [&query](std::string_view column, const db_expr& value) {
        query.set(column, value);
    });
}

db_expression import_join_predicate(db_query& query, const db_predicate& on, std::string_view root_table, std::string_view alias, std::string_view joined_table, std::string_view join_alias) {
    if (on.empty()) {
        return {};
    }
    auto imported = on.expression(query, root_table, alias);
    if (!join_alias.empty() && joined_table != root_table) {
        imported = db_expr(imported).expression(query, joined_table, join_alias);
    }
    return imported;
}

bool db_map_exists::operator()(db_rows&& rows) const {
    if (rows.size() != 1) {
        throw conversion_error(conversion_error::code_type::unexpected_row_count, "database exists did not return exactly one row");
    }
    const auto value = rows[0].at("exists").as<bool>();
    if (!value) {
        throw conversion_error(conversion_error::code_type::unexpected_null, "database exists column is NULL");
    }
    return *value;
}

task<db_exec_result> completed_db_exec_result(std::uint64_t affected_rows) {
    co_return db_result_access::make_exec_result(affected_rows);
}

void db_relation_decoder::resolve_columns(const db_row& row, std::span<const db_column_info> root_columns) {
    columns_.resize(plan_.column_count());
    const auto names = row.column_names();
    const auto resolve = [&](std::string_view name) {
        constexpr auto absent = (std::numeric_limits<std::size_t>::max)();
        std::size_t match_index = absent;
        for (std::size_t idx = 0; idx < names.size(); ++idx) {
            if (names[idx] == name) {
                if (match_index != absent) {
                    throw conversion_error(conversion_error::code_type::invalid_format, "duplicate entity projection name in a relation query");
                }
                match_index = idx;
            }
        }
        if (match_index == absent) {
            throw conversion_error(conversion_error::code_type::missing_column, "relation query must select every mapped entity column");
        }
        return match_index;
    };
    for (std::size_t i = 0; i < root_columns.size(); ++i) {
        columns_[i] = resolve(root_columns[i].name_);
    }
    for (const auto& node : plan_.nodes()) {
        for (std::size_t i = 0; i < node.columns_.size(); ++i) {
            columns_[node.offset_ + i] = resolve(node.columns_[i]);
        }
    }
}

std::optional<std::string_view> db_relation_decoder::field_key_text(const db_field& field, std::string& scratch, bool& used_scratch) {
    used_scratch = false;
    if (field.is_null()) {
        return std::nullopt;
    }
    if (const auto text = field.raw_text()) {
        return text;
    }
    if (auto owned = field.as<std::string>()) {
        scratch = std::move(*owned);
        used_scratch = true;
        return std::string_view(scratch);
    }
    return std::nullopt;
}

void db_relation_decoder::store_identity(lookup_key lookup, db_graph_identity identity) {
    if (lookup.ephemeral_) {
        lookup.key_.pk_ = owned_keys_.emplace_front(lookup.key_.pk_);
    }
    identities_.emplace(lookup.key_, identity);
}

namespace {

void join_table_impl(db_query& query, const db_entity_runtime_meta& meta, std::string_view alias, db_join_type type, std::string_view joined_table, std::string_view join_alias, const db_predicate& on) {
    query.join(type, joined_table, join_alias, import_join_predicate(query, on, meta.table_name_, alias, joined_table, join_alias));
}

void join_builder_impl(db_query& query, const db_entity_runtime_meta& meta, std::string_view alias, db_join_type type, const db_query_builder_core& source, std::string_view join_alias, const db_predicate& on, const db_source_options& options) {
    source.require_plain_projection();
    std::optional<db_query> scratch;
    query.join(type, source.target(scratch), join_alias, import_join_predicate(query, on, meta.table_name_, alias, source.meta().table_name_, join_alias), options);
}

void join_query_impl(db_query& query, const db_entity_runtime_meta& meta, std::string_view alias, db_join_type type, const db_query& source, std::string_view join_alias, const db_predicate& on, const db_source_options& options) {
    query.join(type, source, join_alias, on.expression(query, meta.table_name_, alias), options);
}

void join_cte_impl(db_query& query, const db_entity_runtime_meta& meta, std::string_view alias, db_join_type type, std::string_view name, std::string_view join_alias, const db_predicate& on) {
    query.join(type, name, join_alias, on.expression(query, meta.table_name_, alias));
}

}  // namespace

db_query_builder_core::db_query_builder_core(const db_entity_runtime_meta& meta, const db_statement_runner& runner, std::string_view alias) :
    meta_(&meta),
    runner_(runner),
    alias_(alias.empty() ? meta.unqualified_table_name_ : alias) {
    select_entity_columns(query_, *meta_, alias_);
}

void db_query_builder_core::select(std::span<const db_selection> fields) {
    require_no_join_hydration();
    for (const auto& field : fields) {
        if (!field.has_expression() && !field.is_wildcard()) {
            require_db_column(meta_->columns_, field.column_);
        }
    }
    selected_ = apply_projection(query_, fields, alias_, false, meta_->table_name_);
}

void db_query_builder_core::add_select(std::span<const db_selection> fields) {
    require_no_join_hydration();
    if (fields.empty()) {
        throw std::invalid_argument("add_select requires at least one field");
    }
    for (const auto& field : fields) {
        if (!field.has_expression() && !field.is_wildcard()) {
            require_db_column(meta_->columns_, field.column_);
        }
    }
    db_selected_projection implicit;
    const auto* previous = &selected_;
    if (selected_.empty()) {
        implicit.columns_.reserve(meta_->columns_.size());
        for (const auto& column : meta_->columns_) {
            implicit.columns_.emplace_back(column.name_);
        }
        previous = &implicit;
    }
    selected_ = apply_projection(query_, fields, alias_, false, meta_->table_name_, previous);
}

void db_query_builder_core::from_nothing() {
    require_plain_projection();
    query_.clear_source();
}

void db_query_builder_core::join_table(db_join_type type, std::string_view joined_table, std::string_view alias, const db_predicate& on) {
    join_table_impl(query_, *meta_, alias_, type, joined_table, alias, on);
}

void db_query_builder_core::join_using_table(db_join_type type, std::string_view joined_table, std::string_view alias, std::span<const std::string_view> using_columns) {
    query_.join_using(type, joined_table, alias, using_columns);
}

void db_query_builder_core::join_builder(db_join_type type, const db_query_builder_core& source, std::string_view alias, const db_predicate& on, const db_source_options& options) {
    join_builder_impl(query_, *meta_, alias_, type, source, alias, on, options);
}

void db_query_builder_core::join_query(db_join_type type, const db_query& source, std::string_view alias, const db_predicate& on, const db_source_options& options) {
    join_query_impl(query_, *meta_, alias_, type, source, alias, on, options);
}

void db_query_builder_core::join_cte(db_join_type type, std::string_view name, std::string_view alias, const db_predicate& on) {
    join_cte_impl(query_, *meta_, alias_, type, name, alias, on);
}

void db_query_builder_core::join_cte_using(db_join_type type, std::string_view name, std::string_view alias, std::span<const std::string_view> using_columns) {
    query_.join_using(type, name, alias, using_columns);
}

void db_query_builder_core::with_query(std::string_view name, const db_query& source, const db_cte_options& options) {
    if (source.has_writes()) {
        require_plain_projection();
    }
    query_.with(name, source, options);
}

void db_query_builder_core::with_values(std::string_view name, const db_values_builder& values) {
    query_.with_columns(name, values.query(), db_cte_materialization::default_, values.columns());
}

void db_query_builder_core::from_cte(std::string_view name) {
    require_plain_projection();
    query_.from(name, alias_);
}

const db_query& db_query_builder_core::query() const& {
    require_plain_projection();
    return query_;
}

db_expr db_query_builder_core::subquery() const {
    require_plain_projection();
    std::optional<db_query> scratch;
    return db_expr::subquery(target(scratch));
}

db_predicate db_query_builder_core::exists() const {
    require_plain_projection();
    std::optional<db_query> scratch;
    return db_predicate::exists(target(scratch));
}

db_predicate db_query_builder_core::not_exists() const {
    require_plain_projection();
    std::optional<db_query> scratch;
    return db_predicate::not_exists(target(scratch));
}

void db_query_builder_core::combine(db_set_operation operation, const db_query_builder_core& source) {
    require_plain_projection();
    source.require_plain_projection();
    std::optional<db_query> scratch;
    query_.combine(operation, source.target(scratch));
}

void db_query_builder_core::group_by(std::span<const db_expr> expressions) {
    import_db_expressions(expressions, [this](const db_expr& expression) {
        return db_expr(import_entity_expression(expression));
    }, [this](std::span<const db_expr> imported) {
        query_.group_by(imported);
    });
}

void db_query_builder_core::add_group_by(std::span<const db_expr> expressions) {
    for (const auto& expression : expressions) {
        query_.add_group_by(import_entity_expression(expression));
    }
}

void db_query_builder_core::having(const db_predicate& predicate) {
    query_.having(import_predicate(predicate));
}

void db_query_builder_core::and_having(const db_predicate& predicate) {
    query_.and_having(import_predicate(predicate));
}

void db_query_builder_core::or_having(const db_predicate& predicate) {
    query_.or_having(import_predicate(predicate));
}

void db_query_builder_core::order_by(const db_expr& expression, order_direction direction, db_nulls_order nulls) {
    query_.order_by(import_entity_expression(expression), direction, nulls);
}

void db_query_builder_core::add_order_by(const db_expr& expression, order_direction direction, db_nulls_order nulls) {
    query_.add_order_by(import_entity_expression(expression), direction, nulls);
}

void db_query_builder_core::order_by_terms(std::span<const db_order_term> terms) {
    for (const auto& term : terms) {
        if (term.expression_.empty()) {
            throw std::invalid_argument("cannot evaluate an empty database expression");
        }
    }
    query_.clear_order();
    for (const auto& term : terms) {
        add_order_by(term.expression_, term.direction_, term.nulls_);
    }
}

void db_query_builder_core::add_order_by_terms(std::span<const db_order_term> terms) {
    for (const auto& term : terms) {
        add_order_by(term.expression_, term.direction_, term.nulls_);
    }
}

void db_query_builder_core::distinct(db_set_quantifier quantifier) {
    query_.distinct(quantifier);
}

void db_query_builder_core::where(const db_predicate& predicate) {
    query_.where(import_predicate(predicate));
}

void db_query_builder_core::and_where(const db_predicate& predicate) {
    query_.and_where(import_predicate(predicate));
}

void db_query_builder_core::or_where(const db_predicate& predicate) {
    query_.or_where(import_predicate(predicate));
}

void db_query_builder_core::clear_where() {
    query_.clear_where();
}

void db_query_builder_core::clear_order() {
    query_.clear_order();
}

void db_query_builder_core::offset(std::optional<query_row_count> count) {
    query_.offset(count);
}

void db_query_builder_core::limit(std::optional<query_row_count> count) {
    query_.limit(count);
}

void db_query_builder_core::with_deleted(db_soft_delete_filter filter) noexcept {
    with_deleted_ = filter == db_soft_delete_filter::include_deleted;
}

void db_query_builder_core::cache(const db_cache_options& options) {
    query_.cache(options);
}

void db_query_builder_core::lock(const db_lock_options& options) {
    query_.lock(options);
}

void db_query_builder_core::clear_lock() {
    query_.clear_lock();
}

void db_query_builder_core::apply_find_options(const db_find_options& options) {
    with_deleted(options.with_deleted_ ? db_soft_delete_filter::include_deleted : db_soft_delete_filter::active_only);
    if (!options.select_.empty()) {
        select(options.select_.view());
    }
    if (options.cache_) {
        query_.cache(*options.cache_);
    }
    if (!options.where_.empty()) {
        query_.where(options.where_.expression(query_, meta_->table_name_, alias_));
    }
    for (const auto& term : options.order_) {
        query_.add_order_by(term.expression_.expression(query_, meta_->table_name_, alias_), term.direction_, term.nulls_);
    }
    query_.offset(options.offset_).limit(options.limit_);
    if (options.lock_) {
        query_.lock(*options.lock_);
    }
}

task<db_rows> db_query_builder_core::get_raw_many() const {
    std::optional<db_query> active_query;
    const auto& target_query = target(active_query);
    return runner_.query(target_query);
}

task<db_stream_result> db_query_builder_core::stream() const {
    runner_.require_streamable();
    auto statement = compile();
    auto sql = std::move(statement).take_sql();
    auto params = std::move(statement).take_params();
    return runner_.query_stream_prepared(std::move(sql), std::move(params));
}

task<std::uint64_t> db_query_builder_core::get_count() const {
    const auto count = count_query();
    return runner_.template query_mapped<std::uint64_t>(count, db_map_count{});
}

task<bool> db_query_builder_core::get_exists() const {
    auto source_value = unpaged_source();
    db_query query;
    query.select(db_expr(query.alias(query.exists(std::move(source_value)), "exists")));
    query.copy_cache(query_, db_cache_shape::exists);
    return runner_.template query_mapped<bool>(query, db_map_exists{});
}

db_statement db_query_builder_core::compile() const {
    std::optional<db_query> active_query;
    const auto& target_query = target(active_query);
    auto prepared = prepare_relation_query(target_query);
    return (prepared ? *prepared : target_query).compile(runner_.query_driver());
}

void db_query_builder_core::require_plain_projection() const {
    if (hydrates()) {
        throw std::invalid_argument("explicit projections and subqueries require joins without relation hydration");
    }
}

void db_query_builder_core::require_no_join_hydration() const {
    if (hydrates_joins()) {
        throw std::invalid_argument("explicit projections and subqueries require joins without relation hydration");
    }
}

void db_query_builder_core::require_join_hydration_allowed(std::string_view alias) const {
    if (query_.has_writes()) {
        throw std::invalid_argument("write CTEs require flat result mapping");
    }
    if (!selected_.empty()) {
        throw std::invalid_argument("relation hydration requires a full entity projection");
    }
    if (alias.empty()) {
        throw std::invalid_argument("relation joins require an alias");
    }
}

void db_query_builder_core::require_no_writes_for_relations() const {
    if (query_.has_writes()) {
        throw std::invalid_argument("write CTEs require flat result mapping");
    }
}

void db_query_builder_core::require_countable_query() const {
    if (query_.has_writes()) {
        throw std::invalid_argument("get_many_and_count cannot execute a write CTE twice");
    }
}

void db_query_builder_core::require_dto_projection() const {
    require_plain_projection();
    if (selected_.empty()) {
        throw std::invalid_argument("DTO mapping requires an explicit projection");
    }
}

db_expression db_query_builder_core::import_entity_expression(const db_expr& expression) {
    return expression.expression(query_, meta_->table_name_, alias_);
}

db_expression db_query_builder_core::import_predicate(const db_predicate& predicate) {
    return predicate.expression(query_, meta_->table_name_, alias_);
}

const db_query& db_query_builder_core::target(std::optional<db_query>& scratch) const {
    scratch = effective_query();
    return scratch ? *scratch : query_;
}

db_query db_query_builder_core::owned_target() const {
    auto filtered = effective_query();
    return filtered ? std::move(*filtered) : query_.clone();
}

db_query db_query_builder_core::single_row_query() const {
    auto query = owned_target();
    query.limit_to_at_most_one();
    // An id-keyed cache includes the derived result shape.
    query.copy_cache(query_, db_cache_shape::one);
    return query;
}

db_query db_query_builder_core::unpaged_source() const {
    auto query = owned_target();
    query.clear_order().clear_lock().limit(std::nullopt).offset(std::nullopt);
    return query;
}

std::optional<db_query> db_query_builder_core::effective_query() const {
    if (!meta_->delete_date_column_.empty() && !with_deleted_) {
        auto filtered = query_.clone();
        const auto qualifier = alias_.empty() ? meta_->table_name_ : std::string_view(alias_);
        filtered.and_where(filtered.unary(db_unary_operator::is_null, filtered.column(meta_->delete_date_column_, qualifier)));
        return filtered;
    }
    return std::nullopt;
}

std::optional<db_query> db_query_builder_core::prepare_relation_query(const db_query& target_query) const {
    if (hydrates_joins()) {
        return db_relation_plan::prepare_entity_read(target_query, meta_->primary_keys_, alias_, runner_.query_driver());
    }
    return std::nullopt;
}

db_query db_query_builder_core::count_query() const {
    auto source_value = unpaged_source();
    if (hydrates_joins()) {
        db_query roots;
        for (const auto key : meta_->primary_keys_) {
            roots.add_select(db_expr(roots.column(key, "__ruvia_count_roots")));
        }
        roots.from(std::move(source_value), "__ruvia_count_roots").distinct();
        source_value = std::move(roots);
    }
    db_query count;
    const std::array args{count.star()};
    count.select(db_expr(count.alias(count.aggregate("count", args), "count"))).from(std::move(source_value), "count_source");
    count.copy_cache(query_, db_cache_shape::count);
    return count;
}

db_write_builder_core::db_write_builder_core(const db_entity_runtime_meta& meta, const db_statement_runner& runner, db_query query, bool inserting, std::string_view alias, std::span<const std::string_view> inserted_columns) :
    meta_(&meta),
    runner_(runner),
    query_(std::move(query)),
    inserting_(inserting),
    alias_(alias) {
    record_inserted_columns(inserted_columns);
}

db_write_builder_core db_write_builder_core::make_update(const db_entity_runtime_meta& meta, const db_statement_runner& runner, std::string_view alias) {
    db_query query;
    query.update(meta.table_name_, alias);
    stamp_lifecycle_columns(query, meta, alias.empty() ? meta.table_name_ : alias);
    return db_write_builder_core(meta, runner, std::move(query), false, alias);
}

db_write_builder_core db_write_builder_core::make_delete(const db_entity_runtime_meta& meta, const db_statement_runner& runner, std::string_view alias) {
    db_query query;
    query.delete_from(meta.table_name_, alias);
    return db_write_builder_core(meta, runner, std::move(query), false, alias);
}

db_write_builder_core db_write_builder_core::make_insert(const db_entity_runtime_meta& meta, const db_statement_runner& runner, std::string_view alias) {
    db_query query;
    query.insert_into(meta.table_name_, {}, alias);
    return db_write_builder_core(meta, runner, std::move(query), true, alias);
}

void db_write_builder_core::where(const db_predicate& predicate) {
    require_condition(predicate);
    query_.where(predicate.expression(query_, meta_->table_name_, alias_));
}

void db_write_builder_core::and_where(const db_predicate& predicate) {
    require_condition(predicate);
    query_.and_where(predicate.expression(query_, meta_->table_name_, alias_));
}

void db_write_builder_core::or_where(const db_predicate& predicate) {
    require_condition(predicate);
    query_.or_where(predicate.expression(query_, meta_->table_name_, alias_));
}

void db_write_builder_core::set_assignment(const db_assignment& assignment) {
    query_.set(prepare_assignment(assignment));
}

void db_write_builder_core::set_assignments(std::span<const db_assignment> assignments) {
    if (assignments.empty()) {
        throw std::invalid_argument("SET requires at least one writable column");
    }
    std::array<db_assignment, 32> inline_staged{};
    std::vector<db_assignment> heap_staged;
    std::span<db_assignment> staged;
    if (assignments.size() <= inline_staged.size()) {
        staged = std::span(inline_staged).first(assignments.size());
    } else {
        heap_staged.resize(assignments.size());
        staged = heap_staged;
    }
    for (std::size_t index = 0; index < assignments.size(); ++index) {
        staged[index] = prepare_assignment(assignments[index]);
    }
    query_.set(std::span<const db_assignment>(staged.data(), staged.size()));
}

void db_write_builder_core::apply_dirty_assignments(std::span<const db_assignment> staged) {
    if (staged.empty() && meta_->update_date_column_.empty() && meta_->version_column_.empty()) {
        throw std::invalid_argument("SET requires at least one writable column");
    }
    query_.set(staged);
}

void db_write_builder_core::join_table(db_join_type type, std::string_view joined_table, std::string_view alias, const db_predicate& on) {
    join_table_impl(query_, *meta_, alias_, type, joined_table, alias, on);
}

void db_write_builder_core::join_builder(db_join_type type, const db_query_builder_core& source, std::string_view alias, const db_predicate& on, const db_source_options& options) {
    join_builder_impl(query_, *meta_, alias_, type, source, alias, on, options);
}

void db_write_builder_core::join_query(db_join_type type, const db_query& source, std::string_view alias, const db_predicate& on, const db_source_options& options) {
    join_query_impl(query_, *meta_, alias_, type, source, alias, on, options);
}

void db_write_builder_core::join_cte(db_join_type type, std::string_view name, std::string_view alias, const db_predicate& on) {
    join_cte_impl(query_, *meta_, alias_, type, name, alias, on);
}

void db_write_builder_core::insert_from_builder(std::span<const std::string_view> columns, const db_query_builder_core& source) {
    require_inserting("insert_from requires an insert builder");
    source.require_plain_projection();
    source.raw_query().require_select_query();
    validate_insert_columns(meta_->columns_, columns);
    const auto count = source.selected().empty() ? source.meta().columns_.size() : source.selected().columns_.size();
    if (!source.selected().wildcard_ && count != columns.size()) {
        throw std::invalid_argument("insert_from projection and target column counts differ");
    }
    std::optional<db_query> scratch;
    query_.insert_into(meta_->table_name_, columns, alias_).insert_from(source.target(scratch));
    inserted_mask_ = 0;
    inserted_overflow_.clear();
    record_inserted_columns(columns);
}

void db_write_builder_core::insert_from_query(std::span<const std::string_view> columns, const db_query& source) {
    require_inserting("insert_from requires an insert builder");
    source.require_select_query();
    validate_insert_columns(meta_->columns_, columns);
    query_.insert_into(meta_->table_name_, columns, alias_).insert_from(source);
    inserted_mask_ = 0;
    inserted_overflow_.clear();
    record_inserted_columns(columns);
}

void db_write_builder_core::on_conflict(const db_conflict_options& options) {
    require_inserting("on_conflict requires an insert builder");
    std::array<std::string_view, 64> inline_inserted{};
    std::vector<std::string_view> heap_inserted;
    std::span<const std::string_view> inserted;
    const auto mask_limit = (std::min)(meta_->columns_.size(), std::size_t{64});
    if (inserted_overflow_.empty()) {
        std::size_t count = 0;
        for (std::size_t i = 0; i < mask_limit; ++i) {
            if ((inserted_mask_ & (std::uint64_t{1} << i)) != 0) {
                inline_inserted[count++] = meta_->columns_[i].name_;
            }
        }
        inserted = std::span<const std::string_view>(inline_inserted.data(), count);
    } else {
        heap_inserted.reserve(meta_->columns_.size());
        for (std::size_t i = 0; i < mask_limit; ++i) {
            if ((inserted_mask_ & (std::uint64_t{1} << i)) != 0) {
                heap_inserted.push_back(meta_->columns_[i].name_);
            }
        }
        heap_inserted.insert(heap_inserted.end(), inserted_overflow_.begin(), inserted_overflow_.end());
        inserted = heap_inserted;
    }
    std::array<db_assignment, 64> inline_updates{};
    std::vector<db_assignment> heap_updates;
    std::span<db_assignment> updates;
    if (meta_->columns_.size() <= inline_updates.size()) {
        updates = std::span<db_assignment>(inline_updates.data(), meta_->columns_.size());
    } else {
        heap_updates.resize(meta_->columns_.size());
        updates = heap_updates;
    }
    apply_entity_upsert(query_, meta_->columns_, updates, inserted, options, runner_.query_driver(), meta_->table_name_, qualifier(), meta_->update_date_column_, meta_->version_column_);
}

void db_write_builder_core::with_query(std::string_view name, const db_query& source, const db_cte_options& options) {
    query_.with(name, source, options);
}

void db_write_builder_core::with_values(std::string_view name, const db_values_builder& values) {
    query_.with_columns(name, values.query(), db_cte_materialization::default_, values.columns());
}

void db_write_builder_core::returning(std::span<const db_selection> fields) {
    if (fields.empty()) {
        const auto count = meta_->columns_.size();
        std::array<db_selection, 32> inline_expressions{};
        std::vector<db_selection> heap_expressions;
        std::span<db_selection> expressions;
        if (count <= inline_expressions.size()) {
            expressions = std::span(inline_expressions).first(count);
        } else {
            heap_expressions.resize(count);
            expressions = heap_expressions;
        }
        for (std::size_t index = 0; index < count; ++index) {
            expressions[index] = db_expr(query_.column(meta_->columns_[index].name_, qualifier()));
        }
        query_.returning(std::span<const db_selection>(expressions.data(), expressions.size()));
        selected_.columns_.clear();
        selected_.wildcard_ = false;
    } else {
        for (const auto& field : fields) {
            if (!field.has_expression() && !field.is_wildcard()) {
                require_db_column(meta_->columns_, field.column_);
            }
        }
        selected_ = apply_projection(query_, fields, qualifier(), true, meta_->table_name_);
    }
}

task<db_exec_result> db_write_builder_core::execute() const {
    validate();
    return runner_.execute(query_);
}

task<db_rows> db_write_builder_core::get_raw_many() const {
    require_returning("get_raw_many requires RETURNING", false);
    return runner_.query(query_);
}

db_statement db_write_builder_core::compile() const {
    validate();
    return query_.compile(runner_.query_driver());
}

const db_query& db_write_builder_core::query() const& {
    validate();
    return query_;
}

void db_write_builder_core::require_inserting(const char* message) const {
    if (!inserting_) {
        throw std::invalid_argument(message);
    }
}

void db_write_builder_core::record_inserted_columns(std::span<const std::string_view> columns) {
    for (std::size_t i = 0; i < meta_->columns_.size(); ++i) {
        const auto& column = meta_->columns_[i];
        if (!column.writable_ || std::ranges::find(columns, column.name_) == columns.end()) {
            continue;
        }
        if (i < 64) {
            inserted_mask_ |= (std::uint64_t{1} << i);
        } else if (std::ranges::find(inserted_overflow_, column.name_) == inserted_overflow_.end()) {
            inserted_overflow_.push_back(column.name_);
        }
    }
}

void db_write_builder_core::validate() const {
    if (!inserting_ && !query_.has_where()) {
        throw std::invalid_argument("repository update/delete requires a condition");
    }
}

void db_write_builder_core::require_returning(const char* message, bool require_explicit_projection) const {
    validate();
    if (!query_.returns_rows()) {
        throw std::invalid_argument(message);
    }
    if (require_explicit_projection && selected_.empty()) {
        throw std::invalid_argument("DTO returning requires an explicit projection");
    }
}

std::string_view db_write_builder_core::qualifier() const& noexcept {
    return alias_.empty() ? meta_->table_name_ : std::string_view(alias_);
}

db_assignment db_write_builder_core::prepare_assignment(const db_assignment& assignment) {
    if (!require_db_column(meta_->columns_, assignment.column_).writable_ || assignment.empty()) {
        throw std::invalid_argument("SET requires a writable entity column and expression");
    }
    return {assignment.column_, db_expr(assignment.expression(query_, meta_->table_name_, alias_), {}, db_qualifier_binding::explicit_alias)};
}

void db_write_builder_core::require_condition(const db_predicate& condition) const {
    if (inserting_ || condition.empty()) {
        throw std::invalid_argument("write WHERE requires an update/delete builder and a nonempty condition");
    }
}

}  // namespace ruvia::detail
