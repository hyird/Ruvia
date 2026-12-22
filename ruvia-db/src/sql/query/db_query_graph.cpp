#include <cstddef>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "sql/query/db_query_internal.h"

namespace ruvia::detail {
namespace {

[[nodiscard]] std::vector<std::size_t> remap_node_vector(std::span<const std::size_t> source, const reachable_query_graph& graph) {
    std::vector<std::size_t> result;
    result.reserve(source.size());
    for (const auto index : source) {
        result.push_back(graph.node(index));
    }
    return result;
}

[[nodiscard]] std::vector<db_stored_order> remap_order_vector(std::span<const db_stored_order> source, const reachable_query_graph& graph) {
    std::vector<db_stored_order> result;
    result.reserve(source.size());
    for (const auto& order : source) {
        result.push_back({graph.node(order.expression_), order.direction_, order.nulls_});
    }
    return result;
}

[[nodiscard]] db_query_source remap_query_source(const db_query_source& source, const reachable_query_graph& graph) {
    db_query_source copy(source);
    copy.expression_ = graph.node(copy.expression_);
    copy.query_ = graph.query(copy.query_);
    return copy;
}

}  // namespace

reachable_query_graph::reachable_query_graph(const db_query_storage& s, const db_query_snapshot_options& options) :
    nodes_(s.nodes_.size()),
    queries_(s.queries_.size()) {
    if (options.include_projections_) {
        mark_nodes(s.projections_);
    }
    if (options.include_distinct_) {
        mark_nodes(s.distinct_on_);
    }
    mark_nodes(s.groups_);
    mark_nodes(s.returning_);
    if (!options.replacement_orders_.empty()) {
        for (const auto& order : options.replacement_orders_) {
            mark_node(order.expression_);
        }
    } else if (options.include_orders_) {
        for (const auto& order : s.order_by_) {
            mark_node(order.expression_);
        }
    }
    mark_nodes(s.rows_.nodes());
    for (const auto& assignment : s.assignments_) {
        mark_node(assignment.expression_);
    }
    mark_node(s.predicate_);
    mark_node(s.having_);
    mark_query(s.insert_query_);
    if (s.source_) {
        mark_source(*s.source_);
    }
    for (const auto& join : s.joins_) {
        mark_source(join.source_);
        mark_node(join.on_);
    }
    if (options.include_ctes_) {
        for (const auto& cte : s.ctes_) {
            mark_query(cte.query_);
        }
    }
    for (const auto& operation : s.set_operations_) {
        mark_query(operation.query_);
    }
    if (s.conflict_) {
        mark_node(s.conflict_->index_predicate_);
        mark_node(s.conflict_->update_where_);
        for (const auto& assignment : s.conflict_->assignments_) {
            mark_node(assignment.expression_);
        }
    }
    for (auto end = s.nodes_.size(); end != 0;) {
        const auto index = --end;
        if (nodes_[index] == no_db_node) {
            continue;
        }
        const auto& current = s.nodes_[index];
        value_count_ += static_cast<std::size_t>(current.kind_ == db_node_kind::value);
        argument_count_ += current.args_.size_;
        for_each_db_node_edge(
            s,
            current,
            db_left_edge_visit::include_left,
            [this](std::size_t child) {
            mark_node(child);
        },
            [this](std::size_t query_idx) noexcept {
            mark_query(query_idx);
        });
    }
    node_count_ = number(nodes_, s.nodes_.size());
    query_count_ = number(queries_, s.queries_.size());
}

void reachable_query_graph::reserve(db_ast_storage& target) const {
    target.nodes_.reserve(node_count_);
    target.values_.reserve(value_count_);
    target.node_lists_.reserve(argument_count_);
    target.queries_.reserve(query_count_);
}

std::size_t reachable_query_graph::number(node_index_map& map, std::size_t count) noexcept {
    std::size_t next = 0;
    for (std::size_t index = 0; index < count; ++index) {
        if (map[index] != no_db_node) {
            map[index] = next++;
        }
    }
    return next;
}

db_ast_storage::db_ast_storage(const db_ast_storage& source) :
    nodes_(source.nodes_),
    values_(source.values_),
    texts_(source.texts_),
    node_lists_(source.node_lists_),
    named_args_(source.named_args_),
    orders_(source.orders_),
    types_(source.types_),
    window_frames_(source.window_frames_) {
    queries_.reserve(source.queries_.size());
    for (const auto& query : source.queries_) {
        queries_.push_back(query.clone());
    }
}

std::size_t qualified_expression_importer::import(std::size_t root) {
    // Nodes appended after the selected root cannot be its dependencies.
    node_index_map mapped(root + 1);
    return import_node(mapped, root, 0);
}

void qualified_expression_importer::require_depth(std::size_t depth) {
    if (depth > max_db_query_depth) {
        throw std::length_error("database expression nesting exceeds 256 levels");
    }
}

// Collects the not yet imported left spine of an AND/OR chain, root first.
void qualified_expression_importer::collect_logical_spine(const std::vector<db_query_node>& nodes, std::size_t id, node_index_map& mapped, std::vector<std::size_t>& spine) {
    spine.push_back(id);
    for (auto left = nodes[id].left_node(); continues_logical_chain(nodes, nodes[spine.back()], left) && mapped[left] == no_db_node; left = nodes[left].left_node()) {
        spine.push_back(left);
    }
}

void qualified_expression_importer::rewrite_subquery_node(db_query_storage& query_storage, node_visit_set& visited, qualifier_scope scope, std::size_t node, std::size_t node_depth) {
    // The left operand is visited last, iteratively: continuing an AND/OR
    // chain does not add a level.
    while (node != no_db_node) {
        require_depth(node_depth);
        if (!visited.mark(node)) {
            return;
        }
        const auto current = query_storage.nodes_[node];
        if (!scope.source_bound_ && !current.explicit_alias_ && (current.kind_ == db_node_kind::column || current.kind_ == db_node_kind::star) && arena_text(query_storage, current.qualifier_index()) == source_qualifier_) {
            if (scope.target_bound_) {
                throw std::invalid_argument("expression qualifier mapping would capture a correlated reference");
            }
            const auto replaced = push_arena_text(query_storage, target_qualifier_);
            query_storage.nodes_[node].set_qualifier_index(replaced);
        }
        for_each_db_node_edge(
            query_storage,
            current,
            db_left_edge_visit::exclude_left,
            [&](std::size_t child) {
            rewrite_subquery_node(query_storage, visited, scope, child, node_depth + 1);
        },
            [&](std::size_t query_idx) {
            rewrite_subquery(query_storage.queries_[query_idx].storage(), scope, node_depth + 1);
        });
        if (!continues_logical_chain(query_storage.nodes_, current, current.left_node())) {
            ++node_depth;
        }
        node = current.left_node();
    }
}

void qualified_expression_importer::rewrite_subquery_source(db_query_storage& query_storage, node_visit_set& visited, qualifier_scope outer_scope, qualifier_scope body_scope, const db_query_source& src, std::size_t subquery_depth) {
    rewrite_subquery_node(query_storage, visited, body_scope, src.expression_, subquery_depth + 1);
    if (src.query_ != no_db_node) {
        rewrite_subquery(query_storage.queries_[src.query_].storage(), src.lateral_ ? body_scope : outer_scope, subquery_depth + 1);
    }
}

void qualified_expression_importer::rewrite_subquery(db_query_storage& query_storage, qualifier_scope outer_scope, std::size_t subquery_depth) {
    require_depth(subquery_depth);
    auto body_scope = outer_scope;
    if (query_storage.source_) {
        body_scope.source_bound_ = body_scope.source_bound_ || source_binds_name(*query_storage.source_, source_qualifier_);
        body_scope.target_bound_ = body_scope.target_bound_ || source_binds_name(*query_storage.source_, target_qualifier_);
    }
    for (const auto& join : query_storage.joins_) {
        body_scope.source_bound_ = body_scope.source_bound_ || source_binds_name(join.source_, source_qualifier_);
        body_scope.target_bound_ = body_scope.target_bound_ || source_binds_name(join.source_, target_qualifier_);
    }
    // Only reachable expressions participate: abandoned builder nodes cannot
    // introduce a capture or an otherwise invisible nested query.
    node_visit_set visited(query_storage.nodes_.size());
    for (const auto node : query_storage.projections_) {
        rewrite_subquery_node(query_storage, visited, body_scope, node, subquery_depth + 1);
    }
    for (const auto node : query_storage.distinct_on_) {
        rewrite_subquery_node(query_storage, visited, body_scope, node, subquery_depth + 1);
    }
    for (const auto node : query_storage.groups_) {
        rewrite_subquery_node(query_storage, visited, body_scope, node, subquery_depth + 1);
    }
    for (const auto& order : query_storage.order_by_) {
        rewrite_subquery_node(query_storage, visited, body_scope, order.expression_, subquery_depth + 1);
    }
    rewrite_subquery_node(query_storage, visited, body_scope, query_storage.predicate_, subquery_depth + 1);
    rewrite_subquery_node(query_storage, visited, body_scope, query_storage.having_, subquery_depth + 1);
    for (const auto node : query_storage.rows_.nodes()) {
        rewrite_subquery_node(query_storage, visited, body_scope, node, subquery_depth + 1);
    }
    if (query_storage.source_) {
        rewrite_subquery_source(query_storage, visited, outer_scope, body_scope, *query_storage.source_, subquery_depth);
    }
    for (const auto& join : query_storage.joins_) {
        rewrite_subquery_source(query_storage, visited, outer_scope, body_scope, join.source_, subquery_depth);
        rewrite_subquery_node(query_storage, visited, body_scope, join.on_, subquery_depth + 1);
    }
    // CTE bodies and set operands are siblings of this query's body:
    // its FROM bindings do not shadow their correlated references.
    for (const auto& cte : query_storage.ctes_) {
        rewrite_subquery(query_storage.queries_[cte.query_].storage(), outer_scope, subquery_depth + 1);
    }
    for (const auto& operation : query_storage.set_operations_) {
        rewrite_subquery(query_storage.queries_[operation.query_].storage(), outer_scope, subquery_depth + 1);
    }
}

std::size_t qualified_expression_importer::import_node(node_index_map& mapped, std::size_t id, std::size_t depth) {
    require_depth(depth);
    if (mapped[id] != no_db_node) {
        return mapped[id];
    }
    if (!continues_logical_chain(source_.nodes_, source_.nodes_[id], source_.nodes_[id].left_node())) {
        return import_one(mapped, id, no_db_node, depth);
    }
    std::vector<std::size_t> spine;
    collect_logical_spine(source_.nodes_, id, mapped, spine);
    auto imported = import_node(mapped, source_.nodes_[spine.back()].left_node(), depth + 1);
    for (auto link = spine.rbegin(); link != spine.rend(); ++link) {
        imported = import_one(mapped, *link, imported, depth);
    }
    return imported;
}

// Copies one node through the shared node-edge and payload relocators;
// `imported_left` supplies its already imported flat logical-chain operand.
std::size_t qualified_expression_importer::import_one(node_index_map& mapped, std::size_t id, std::size_t imported_left, std::size_t depth) {
    auto node_value = relocate_db_node_edges(
        source_,
        source_.nodes_[id],
        target_,
        imported_left,
        [&](std::size_t child) {
        return import_node(mapped, child, depth + 1);
    },
        [&](std::size_t query_idx) {
        auto snapshot = source_.queries_[query_idx].clone();
        if (!source_qualifier_.empty()) {
            rewrite_subquery(snapshot.storage(), qualifier_scope{}, depth + 1);
        }
        const auto next_query = target_.queries_.size();
        reserve_db_append(target_.queries_, 1);
        target_.queries_.push_back(std::move(snapshot));
        return next_query;
    });
    if (mark_aliased_ && db_query_node::kind_has_qualifier(node_value.kind_)) {
        node_value.explicit_alias_ = true;
    }
    const bool rewrite_qualifier = !source_qualifier_.empty() &&
        db_query_node::kind_has_qualifier(node_value.kind_) &&
        !node_value.explicit_alias_ &&
        arena_text(source_, node_value.qualifier_index()) == source_qualifier_;
    node_value = relocate_db_node_payloads(source_, node_value, target_);
    if (rewrite_qualifier) {
        node_value.set_qualifier_index(push_arena_text(target_, target_qualifier_));
    }
    const auto index = target_.nodes_.size();
    (void)to_db_u32(index);
    reserve_db_append(target_.nodes_, 1);
    target_.nodes_.push_back(node_value);
    mapped[id] = index;
    return index;
}

db_query_storage::db_query_storage(const db_query_storage& source) :
    db_query_storage(source, db_query_snapshot_options{}) {}

db_query_storage::db_query_storage(const db_query_storage& source, const db_query_snapshot_options& options) :
    kind_(source.kind_),
    target_(source.target_),
    target_alias_(source.target_alias_),
    columns_(source.columns_),
    distinct_(options.include_distinct_ && source.distinct_),
    rows_(source.rows_),
    limit_(options.include_pagination_ ? source.limit_ : std::nullopt),
    offset_(options.include_pagination_ ? source.offset_ : std::nullopt),
    lock_(options.include_lock_ ? source.lock_ : std::nullopt),
    cache_enabled_(options.include_cache_ ? source.cache_enabled_ : std::nullopt),
    cache_duration_(options.include_cache_ ? source.cache_duration_ : std::nullopt),
    cache_id_(options.include_cache_ ? source.cache_id_ : std::string{}),
    cache_tags_(options.include_cache_ ? source.cache_tags_ : std::vector<std::string>{}),
    cache_shape_(options.include_cache_ ? source.cache_shape_ : db_cache_shape::rows) {
    const reachable_query_graph graph(source, options);

    graph.reserve(*this);
    for (std::size_t q = 0; q < source.queries_.size(); ++q) {
        if (graph.query(q) != no_db_node) {
            queries_.push_back(source.queries_[q].clone());
        }
    }

    for (std::size_t index = 0; index < source.nodes_.size(); ++index) {
        if (graph.node(index) == no_db_node) {
            continue;
        }
        auto copy = relocate_db_node_edges(
            source,
            source.nodes_[index],
            *this,
            no_db_node,
            [&](std::size_t child) noexcept {
            return graph.node(child);
        },
            [&](std::size_t query_idx) noexcept {
            return graph.query(query_idx);
        });
        copy = relocate_db_node_payloads(source, copy, *this);
        nodes_.push_back(copy);
    }

    if (options.include_projections_) {
        projections_ = remap_node_vector(source.projections_, graph);
    }
    if (options.include_distinct_) {
        distinct_on_ = remap_node_vector(source.distinct_on_, graph);
    }
    groups_ = remap_node_vector(source.groups_, graph);
    returning_ = remap_node_vector(source.returning_, graph);
    if (!options.replacement_orders_.empty()) {
        order_by_ = remap_order_vector(options.replacement_orders_, graph);
    } else if (options.include_orders_) {
        order_by_ = remap_order_vector(source.order_by_, graph);
    }
    for (auto& index : rows_.nodes()) {
        index = graph.node(index);
    }
    assignments_.reserve(source.assignments_.size());
    for (const auto& assignment : source.assignments_) {
        assignments_.emplace_back(assignment.column_, graph.node(assignment.expression_));
    }
    insert_query_ = graph.query(source.insert_query_);
    predicate_ = graph.node(source.predicate_);
    having_ = graph.node(source.having_);
    if (source.source_) {
        source_.emplace(remap_query_source(*source.source_, graph));
    }
    joins_.reserve(source.joins_.size());
    for (const auto& join : source.joins_) {
        db_stored_join copy_join(join.type_, remap_query_source(join.source_, graph), graph.node(join.on_));
        copy_join.using_columns_ = join.using_columns_;
        joins_.push_back(std::move(copy_join));
    }
    if (source.conflict_) {
        db_stored_conflict copy_conflict;
        copy_conflict.columns_ = source.conflict_->columns_;
        copy_conflict.constraint_ = source.conflict_->constraint_;
        copy_conflict.index_predicate_ = graph.node(source.conflict_->index_predicate_);
        copy_conflict.assignments_.reserve(source.conflict_->assignments_.size());
        for (const auto& assignment : source.conflict_->assignments_) {
            copy_conflict.assignments_.emplace_back(assignment.column_, graph.node(assignment.expression_));
        }
        copy_conflict.update_where_ = graph.node(source.conflict_->update_where_);
        copy_conflict.do_nothing_ = source.conflict_->do_nothing_;
        copy_conflict.any_unique_key_ = source.conflict_->any_unique_key_;
        conflict_.emplace(std::move(copy_conflict));
    }
    if (options.include_ctes_) {
        ctes_.reserve(source.ctes_.size());
        for (const auto& cte : source.ctes_) {
            auto copy_cte = cte;
            copy_cte.query_ = graph.query(cte.query_);
            ctes_.push_back(std::move(copy_cte));
        }
    }
    set_operations_.reserve(source.set_operations_.size());
    for (const auto& operation : source.set_operations_) {
        set_operations_.push_back({operation.operation_, graph.query(operation.query_)});
    }
}

}  // namespace ruvia::detail
