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
        std::array<std::size_t, 8> inline_fields{};
        auto tuple = query.make_node(db_node_kind::tuple);
        if (fields.size() <= inline_fields.size()) {
            for (std::size_t i = 0; i < fields.size(); ++i) {
                inline_fields[i] = query.require_expression(bind(fields[i]));
            }
            tuple.args_ = push_arena_node_list(s, std::span<const std::size_t>(inline_fields.data(), fields.size()));
        } else {
            std::vector<std::size_t> heap_fields;
            heap_fields.reserve(fields.size());
            for (const auto& field : fields) {
                heap_fields.push_back(query.require_expression(bind(field)));
            }
            tuple.args_ = push_arena_node_list(s, heap_fields);
        }
        return query.push_node(std::move(tuple));
    };
    const auto left = operand(columns, [&](std::string_view name) {
        return query.column(name, alias);
    });
    std::vector<std::size_t> items;
    items.reserve(count);
    while (!values.empty()) {
        const auto item = operand(values.first(width), [&](const db_value& value) {
            return query.value(value);
        });
        items.push_back(query.require_expression(item));
        values = values.subspan(width);
    }
    auto list = query.make_node(db_node_kind::list);
    list.args_ = push_arena_node_list(s, items);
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
    std::vector<std::size_t> partition_keys;
    partition_keys.reserve(primary_key.size());
    for (std::size_t i = 0; i < primary_key.size(); ++i) {
        const auto name = alias_name(key_prefix, i);
        const auto key = ranked.column(primary_key[i], root_alias);
        partition_keys.push_back(ranked.require_expression(key));
        ranked.add_select(db_expr(ranked.alias(key, name)));
    }
    if (orders.empty()) {
        orders.reserve(partition_keys.size());
        for (const auto key : partition_keys) {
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
    auto window = ranked.make_node(db_node_kind::window);
    window.set_left_node(ranked.require_expression(ranked.call("row_number")));
    window.args_ = push_arena_node_list(rank_storage, partition_keys);
    window.set_orders_span(push_arena_orders(rank_storage, orders));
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

}  // namespace ruvia::detail
