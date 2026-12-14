#include "ruvia/db_query.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "db_query_storage.h"
#include "ruvia/timeout_duration.h"

namespace ruvia::detail {

namespace {
void require_name(std::string_view name, bool qualified = false) {
    if (name.empty() || name.find('\0') != std::string_view::npos) {
        throw std::invalid_argument("database identifier must be nonempty and contain no NUL");
    }
    if (qualified && (name.front() == '.' || name.back() == '.' || name.find("..") != std::string_view::npos)) {
        throw std::invalid_argument("database qualified identifier has an empty component");
    }
}
// FROM/JOIN/target aliases, CTE names and lock targets are emitted as one
// identifier but referenced through dot-splitting qualifiers, so a dotted
// name could never be referenced.
void require_unqualified_name(std::string_view name) {
    require_name(name);
    if (name.find('.') != std::string_view::npos) {
        throw std::invalid_argument("database alias, CTE or lock name must be one unqualified identifier");
    }
}
// Switching a query to INSERT, UPDATE or DELETE keeps only its WHERE and WITH
// clauses: a retained FROM would turn into UPDATE FROM / DELETE USING and
// silently widen the target, and the other clauses mean nothing there.
void require_statement_kind_change(const db_query_storage& s, db_query_kind next) {
    if (s.kind_ == next) {
        return;
    }
    if (s.source_ || !s.joins_.empty() || !s.projections_.empty() || !s.rows_.empty() || !s.assignments_.empty() || s.insert_query_ != no_db_node || s.conflict_ || !s.groups_.empty() || s.having_ != no_db_node || !s.order_by_.empty() || s.limit_ || s.offset_ || s.lock_ || !s.set_operations_.empty() || s.distinct_ || !s.distinct_on_.empty()) {
        throw std::invalid_argument("statement kind change requires a query without FROM/JOIN/SELECT/VALUES clauses");
    }
}
void set_source_options(db_query_source& source_value, const db_source_spec& options) {
    source_value.lateral_ = options.lateral_;
    source_value.ordinality_ = options.with_ordinality_;
    if (!options.typed_columns_.empty()) {
        source_value.columns_.reserve(options.typed_columns_.size());
        for (const auto& column : options.typed_columns_) {
            require_name(column.name_);
            source_value.columns_.emplace_back(column);
        }
    } else {
        source_value.columns_.reserve(options.column_names_.size());
        for (const auto& column : options.column_names_) {
            require_name(column);
            source_value.columns_.emplace_back(column.view());
        }
    }
}
void validate_db_sql_parts(std::span<const std::string_view> parts, std::size_t argument_count) {
    if (parts.size() != argument_count + 1 || (argument_count == 0 && parts.front().empty())) {
        throw std::invalid_argument("SQL expression requires one more syntax part than arguments");
    }
    for (const auto part : parts) {
        if (part.find('\0') != std::string_view::npos) {
            throw std::invalid_argument("SQL expression cannot contain NUL");
        }
    }
}
void require_variadic_arguments(std::size_t count, std::string_view function) {
    if (count == 0) {
        throw std::invalid_argument(std::string(function) + " requires an argument");
    }
}
template <class column_type, class acquire_query>
void append_cte(db_query_storage& s, std::string_view name, bool recursive, db_cte_materialization materialization, std::span<const column_type> columns, acquire_query&& acquire) {
    require_unqualified_name(name);
    if (std::ranges::any_of(s.ctes_, [&](const auto& existing) {
        return existing.name_ == name;
    })) {
        throw std::invalid_argument("duplicate CTE name");
    }
    for (const auto& column : columns) {
        require_name(std::string_view(column));
    }
    db_stored_cte cte(name, s.queries_.size(), recursive, materialization, columns);
    reserve_db_append(s.queries_, 1);
    reserve_db_append(s.ctes_, 1);

    // A self-reference must be cloned before either append becomes visible.
    auto query = std::forward<acquire_query>(acquire)();
    // Both slots are reserved and both moves are nonthrowing.
    s.queries_.push_back(std::move(query));
    s.ctes_.push_back(std::move(cte));
}

struct node_index_map final {
    static constexpr std::size_t inline_capacity = 16;
    std::array<std::size_t, inline_capacity> inline_{};
    std::vector<std::size_t> heap_;

    explicit node_index_map(std::size_t count) {
        if (count <= inline_capacity) {
            std::fill_n(inline_.data(), count, no_db_node);
        } else {
            heap_.assign(count, no_db_node);
        }
    }

    [[nodiscard]] std::size_t& operator[](std::size_t index) noexcept {
        return heap_.empty() ? inline_[index] : heap_[index];
    }
    [[nodiscard]] std::size_t operator[](std::size_t index) const noexcept {
        return heap_.empty() ? inline_[index] : heap_[index];
    }
};

struct node_visit_set final {
    static constexpr std::size_t inline_capacity = 64;
    std::uint64_t inline_{0};
    std::vector<bool> heap_;

    explicit node_visit_set(std::size_t count) {
        if (count > inline_capacity) {
            heap_.assign(count, false);
        }
    }

    [[nodiscard]] bool mark(std::size_t index) noexcept {
        if (heap_.empty()) {
            const std::uint64_t bit = std::uint64_t{1} << index;
            if ((inline_ & bit) != 0) {
                return false;
            }
            inline_ |= bit;
            return true;
        }
        if (heap_[index]) {
            return false;
        }
        heap_[index] = true;
        return true;
    }
};

// Numbers the nodes and nested queries the selected statement clauses reach,
// in storage order. A builder retains replaced clauses, retired sources and
// abandoned nodes; a copy/snapshot carries only this graph and its referenced
// side-table payloads. The walk is iterative, so it accepts any depth the
// builder accepted.
class reachable_query_graph final {
public:
    explicit reachable_query_graph(const db_query_storage& s, const db_query_snapshot_options& options = {}) :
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
        while (!pending_.empty()) {
            const auto current = s.nodes_[pending_.back()];
            pending_.pop_back();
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

    // The copy's index for a source index, or no_db_node if unreachable.
    [[nodiscard]] std::size_t node(std::size_t index) const noexcept {
        return index == no_db_node ? no_db_node : nodes_[index];
    }
    [[nodiscard]] std::size_t query(std::size_t index) const noexcept {
        return index == no_db_node ? no_db_node : queries_[index];
    }
    [[nodiscard]] std::size_t node_count() const noexcept {
        return node_count_;
    }
    [[nodiscard]] std::size_t query_count() const noexcept {
        return query_count_;
    }

private:
    static constexpr std::size_t reached = 0;

    void mark_node(std::size_t index) {
        if (index != no_db_node && nodes_[index] == no_db_node) {
            nodes_[index] = reached;
            pending_.push_back(index);
        }
    }
    template <class range_type>
    void mark_nodes(const range_type& indices) {
        for (const auto index : indices) {
            mark_node(index);
        }
    }
    void mark_query(std::size_t index) noexcept {
        if (index != no_db_node) {
            queries_[index] = reached;
        }
    }
    void mark_source(const db_query_source& source_value) {
        mark_node(source_value.expression_);
        mark_query(source_value.query_);
    }
    [[nodiscard]] static std::size_t number(node_index_map& map, std::size_t count) noexcept {
        std::size_t next = 0;
        for (std::size_t index = 0; index < count; ++index) {
            if (map[index] != no_db_node) {
                map[index] = next++;
            }
        }
        return next;
    }

    node_index_map nodes_;
    node_index_map queries_;
    std::vector<std::size_t> pending_;
    std::size_t node_count_{0};
    std::size_t query_count_{0};
};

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

struct db_ast_const_view final {
    const std::vector<db_query_node>& nodes_;
    const std::vector<db_value>& values_;
    const std::vector<std::string>& texts_;
    const std::vector<std::size_t>& node_lists_;
    const std::vector<db_stored_named_argument>& named_args_;
    const std::vector<db_stored_order>& orders_;
    const std::vector<db_stored_type>& types_;
    const std::vector<db_window_frame_spec>& window_frames_;
    const std::vector<db_query>& queries_;

    template <class arena_type>
    explicit db_ast_const_view(const arena_type& arena) noexcept :
        nodes_(arena.nodes_),
        values_(arena.values_),
        texts_(arena.texts_),
        node_lists_(arena.node_lists_),
        named_args_(arena.named_args_),
        orders_(arena.orders_),
        types_(arena.types_),
        window_frames_(arena.window_frames_),
        queries_(arena.queries_) {}
};

struct db_ast_mutable_view final {
    std::vector<db_query_node>& nodes_;
    std::vector<db_value>& values_;
    std::vector<std::string>& texts_;
    std::vector<std::size_t>& node_lists_;
    std::vector<db_stored_named_argument>& named_args_;
    std::vector<db_stored_order>& orders_;
    std::vector<db_stored_type>& types_;
    std::vector<db_window_frame_spec>& window_frames_;
    std::vector<db_query>& queries_;

    template <class arena_type>
    explicit db_ast_mutable_view(arena_type& arena) noexcept :
        nodes_(arena.nodes_),
        values_(arena.values_),
        texts_(arena.texts_),
        node_lists_(arena.node_lists_),
        named_args_(arena.named_args_),
        orders_(arena.orders_),
        types_(arena.types_),
        window_frames_(arena.window_frames_),
        queries_(arena.queries_) {}
};

}  // namespace

struct db_expr_tree final {
    db_expr_tree() = default;

    db_expr_tree(const db_expr_tree& other) :
        nodes_(other.nodes_),
        values_(clone_db_values(other.values_)),
        texts_(other.texts_),
        node_lists_(other.node_lists_),
        named_args_(other.named_args_),
        orders_(other.orders_),
        types_(other.types_),
        window_frames_(other.window_frames_),
        table_(other.table_),
        root_(other.root_) {
        queries_.reserve(other.queries_.size());
        for (const auto& query : other.queries_) {
            queries_.push_back(query.clone());
        }
    }

    std::vector<db_query_node> nodes_;
    std::vector<db_value> values_;
    std::vector<std::string> texts_;
    std::vector<std::size_t> node_lists_;
    std::vector<db_stored_named_argument> named_args_;
    std::vector<db_stored_order> orders_;
    std::vector<db_stored_type> types_;
    std::vector<db_window_frame_spec> window_frames_;
    std::vector<db_query> queries_;
    std::string table_;
    std::size_t root_{no_db_node};
};

struct qualified_expression_importer final {
    struct qualifier_scope final {
        bool source_bound_{false};
        bool target_bound_{false};
    };

    db_ast_const_view source_;
    db_ast_mutable_view target_;
    std::string_view source_qualifier_{};
    std::string_view target_qualifier_{};
    bool mark_aliased_{false};
    bool same_arena_{false};
    node_index_map mapped_;

    template <class source_arena_type, class target_arena_type>
    qualified_expression_importer(const source_arena_type& source_arena, target_arena_type& target_arena, std::string_view source_qualifier, std::string_view target_qualifier, bool mark_aliased = false) :
        source_(source_arena),
        target_(target_arena),
        source_qualifier_(source_qualifier),
        target_qualifier_(target_qualifier),
        mark_aliased_(mark_aliased),
        same_arena_(&source_.nodes_ == &target_.nodes_),
        mapped_(source_.nodes_.size()) {}

    static void require_depth(std::size_t depth) {
        if (depth > max_db_query_depth) {
            throw std::length_error("database expression nesting exceeds 256 levels");
        }
    }

    // Collects the not yet imported left spine of an AND/OR chain, root first.
    static void collect_logical_spine(const std::vector<db_query_node>& nodes, std::size_t id, node_index_map& mapped, std::vector<std::size_t>& spine) {
        spine.push_back(id);
        for (auto left = nodes[id].left_node(); continues_logical_chain(nodes, nodes[spine.back()], left) && mapped[left] == no_db_node; left = nodes[left].left_node()) {
            spine.push_back(left);
        }
    }

    void rewrite_subquery_node(db_query_storage& query_storage, node_visit_set& visited, qualifier_scope scope, std::size_t node, std::size_t node_depth) {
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

    void rewrite_subquery_source(db_query_storage& query_storage, node_visit_set& visited, qualifier_scope outer_scope, qualifier_scope body_scope, const db_query_source& src, std::size_t subquery_depth) {
        rewrite_subquery_node(query_storage, visited, body_scope, src.expression_, subquery_depth + 1);
        if (src.query_ != no_db_node) {
            rewrite_subquery(query_storage.queries_[src.query_].storage(), src.lateral_ ? body_scope : outer_scope, subquery_depth + 1);
        }
    }

    void rewrite_subquery(db_query_storage& query_storage, qualifier_scope outer_scope, std::size_t subquery_depth) {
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

    [[nodiscard]] std::size_t import_node(std::size_t id, std::size_t depth) {
        require_depth(depth);
        if (mapped_[id] != no_db_node) {
            return mapped_[id];
        }
        if (!continues_logical_chain(source_.nodes_, source_.nodes_[id], source_.nodes_[id].left_node())) {
            return import_one(id, no_db_node, depth);
        }
        std::vector<std::size_t> spine;
        collect_logical_spine(source_.nodes_, id, mapped_, spine);
        auto imported = import_node(source_.nodes_[spine.back()].left_node(), depth + 1);
        for (auto link = spine.rbegin(); link != spine.rend(); ++link) {
            imported = import_one(*link, imported, depth);
        }
        return imported;
    }

private:
    // Copies one node through the shared node-edge and payload relocators;
    // `imported_left` supplies its already imported flat logical-chain operand.
    [[nodiscard]] std::size_t import_one(std::size_t id, std::size_t imported_left, std::size_t depth) {
        auto node_value = relocate_db_node_edges(
            source_,
            source_.nodes_[id],
            target_,
            imported_left,
            [&](std::size_t child) {
            return import_node(child, depth + 1);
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
        node_value = relocate_db_node_payloads(source_, node_value, target_, same_arena_);
        if (rewrite_qualifier) {
            node_value.set_qualifier_index(push_arena_text(target_, target_qualifier_));
        }
        const auto index = target_.nodes_.size();
        (void)to_db_u32(index);
        reserve_db_append(target_.nodes_, 1);
        target_.nodes_.push_back(node_value);
        mapped_[id] = index;
        return index;
    }
};

}  // namespace ruvia::detail

namespace ruvia {

using detail::db_node_kind;
using detail::db_query_kind;
using detail::db_source_kind;
using detail::no_db_node;

namespace detail {

namespace {

// The caller's table names the FROM item an owned expression is imported
// for; the table stored with the expression stands in only when the caller
// names none. Qualifiers of any other table stay untouched, as for columns.
[[nodiscard]] std::string_view import_source_qualifier(std::string_view stored_table, std::string_view caller_table) noexcept {
    return caller_table.empty() ? stored_table : caller_table;
}

// Borrows either an owned expression's compact tree or a query's node arena.
// Child expressions are evaluated into local buffers before allocating parent
// spans so nested arguments never interleave in contiguous side tables.
template <class arena_type>
struct expression_nodes final {
    arena_type& arena_;

    explicit expression_nodes(arena_type& arena) noexcept :
        arena_(arena) {}

    [[nodiscard]] static std::size_t push(std::vector<db_query_node>& nodes, db_query_node node) {
        const auto index = nodes.size();
        (void)to_db_u32(index);
        reserve_db_append(nodes, 1);
        nodes.push_back(node);
        return index;
    }

    [[nodiscard]] db_query_node owned_value(db_value&& val) {
        db_query_node node(db_node_kind::value);
        node.set_value_index(push_arena_value(arena_, db_value_access::own(std::move(val))));
        return node;
    }

    [[nodiscard]] db_query_node value(const db_value& val) {
        return owned_value(clone_db_value(val));
    }

    [[nodiscard]] db_query_node named(db_node_kind kind, std::string_view text = {}, std::string_view qualifier = {}, bool explicit_alias = false) {
        if (kind != db_node_kind::star) {
            require_name(text, kind == db_node_kind::collate);
        }
        if (!qualifier.empty()) {
            require_name(qualifier, true);
        }
        db_query_node node(kind);
        node.text_ = push_arena_text(arena_, text);
        if (db_query_node::kind_has_qualifier(kind)) {
            node.set_qualifier_index(push_arena_text(arena_, qualifier));
        }
        node.explicit_alias_ = explicit_alias;
        return node;
    }

    template <class range_type, class import_type>
    [[nodiscard]] db_query_node arguments(db_node_kind kind, const range_type& args, import_type import_argument) {
        const auto count = std::ranges::size(args);
        db_query_node node(kind);
        if (count == 0) {
            return node;
        }
        std::array<std::size_t, 16> inline_args{};
        if (count <= inline_args.size()) {
            std::size_t pos = 0;
            for (const auto& arg : args) {
                inline_args[pos++] = import_argument(arg);
            }
            node.args_ = push_arena_node_list(arena_, std::span<const std::size_t>(inline_args.data(), count));
            return node;
        }
        std::vector<std::size_t> heap_args;
        heap_args.reserve(count);
        for (const auto& arg : args) {
            heap_args.push_back(import_argument(arg));
        }
        node.args_ = push_arena_node_list(arena_, heap_args);
        return node;
    }

    template <class range_type, class import_type>
    [[nodiscard]] db_query_node variadic(db_node_kind kind, const range_type& args, std::string_view function, import_type import_argument) {
        require_variadic_arguments(std::ranges::size(args), function);
        return arguments(kind, args, import_argument);
    }

    template <class range_type, class import_type>
    [[nodiscard]] db_query_node sql(std::span<const std::string_view> parts, const range_type& args, import_type import_argument) {
        validate_db_sql_parts(parts, args.size());
        std::vector<db_stored_named_argument> staged;
        staged.reserve(args.size());
        for (std::size_t i = 0; i < args.size(); ++i) {
            staged.emplace_back(parts[i], import_argument(args[i]));
        }
        db_query_node node(db_node_kind::sql);
        node.set_named_span(push_arena_named_args(arena_, staged));
        node.text_ = push_arena_text(arena_, parts.back());
        return node;
    }

    template <class range_type, class import_type>
    [[nodiscard]] db_query_node call(db_node_kind kind, std::string_view function, const range_type& args, import_type import_argument) {
        require_name(function, true);
        auto node = arguments(kind, args, import_argument);
        node.text_ = push_arena_text(arena_, function);
        return node;
    }

    template <class import_type>
    void orders(db_query_node& node, std::span<const db_order_term> order, import_type import_argument) {
        if (order.empty()) {
            return;
        }
        std::array<db_stored_order, 8> inline_orders{};
        if (order.size() <= inline_orders.size()) {
            for (std::size_t i = 0; i < order.size(); ++i) {
                inline_orders[i] = {import_argument(order[i].expression_), order[i].direction_, order[i].nulls_};
            }
            node.set_orders_span(push_arena_orders(arena_, std::span<const db_stored_order>(inline_orders.data(), order.size())));
            return;
        }
        std::vector<db_stored_order> heap_orders;
        heap_orders.reserve(order.size());
        for (const auto& term : order) {
            heap_orders.push_back({import_argument(term.expression_), term.direction_, term.nulls_});
        }
        node.set_orders_span(push_arena_orders(arena_, heap_orders));
    }

    template <class range_type, class import_type>
    [[nodiscard]] db_query_node aggregate(std::string_view function, const range_type& args, bool distinct, std::span<const db_order_term> order, import_type import_argument) {
        auto node = call(db_node_kind::aggregate, function, args, import_argument);
        node.flag_ = distinct;
        orders(node, order, import_argument);
        return node;
    }

    [[nodiscard]] static db_query_node operands(db_node_kind kind, std::size_t left, std::size_t right = no_db_node) {
        db_query_node node(kind);
        node.set_left_node(left);
        if (right != no_db_node) {
            node.set_right_node(right);
        }
        return node;
    }

    [[nodiscard]] static db_query_node unary(db_unary_operator op, std::size_t operand) {
        auto node = operands(db_node_kind::unary, operand);
        node.set_unary_op(op);
        return node;
    }

    [[nodiscard]] db_query_node binary(std::size_t left, db_binary_op op, std::size_t right) const {
        if (op == db_binary_op::equal || op == db_binary_op::not_equal) {
            const auto is_null = [&](std::size_t index) {
                const auto& node = arena_.nodes_[index];
                return node.kind_ == db_node_kind::value && arena_.values_[node.value_index()].type() == db_value_type::null;
            };
            const bool null_left = is_null(left);
            if (null_left || is_null(right)) {
                return unary(op == db_binary_op::equal ? db_unary_operator::is_null : db_unary_operator::is_not_null, null_left ? right : left);
            }
        }
        auto node = operands(db_node_kind::binary, left, right);
        node.set_binary_op(op);
        return node;
    }

    [[nodiscard]] db_query_node cast(std::size_t operand, const db_type_definition& type) {
        auto node = operands(db_node_kind::cast, operand);
        node.set_type_index(push_arena_type(arena_, db_stored_type(type)));
        return node;
    }

    [[nodiscard]] static db_query_node extract(db_extract_part part, std::size_t operand) {
        auto node = operands(db_node_kind::extract, operand);
        node.set_extract_part(part);
        return node;
    }

    [[nodiscard]] db_query_node collate(std::size_t operand, std::string_view collation) {
        auto node = named(db_node_kind::collate, collation);
        node.set_left_node(operand);
        return node;
    }

    [[nodiscard]] db_query_node between(std::size_t operand, std::size_t lower, std::size_t upper, bool negate) {
        const std::array args{operand, lower, upper};
        auto node = arguments(db_node_kind::between, args, [](auto index) {
            return index;
        });
        node.flag_ = negate;
        return node;
    }

    template <class import_type, class otherwise_type>
    [[nodiscard]] db_query_node case_when(std::span<const db_case_branch> branches, import_type import_argument, otherwise_type otherwise) {
        if (branches.empty()) {
            throw std::invalid_argument("CASE requires a branch");
        }
        for (const auto& branch : branches) {
            if (branch.when_.empty()) {
                throw std::invalid_argument("CASE WHEN requires a nonempty condition");
            }
        }
        db_query_node node(db_node_kind::case_value);
        const auto pair_count = branches.size() * 2U;
        std::array<std::size_t, 16> inline_args{};
        if (pair_count <= inline_args.size()) {
            std::size_t pos = 0;
            for (const auto& branch : branches) {
                inline_args[pos++] = import_argument(branch.when_);
                inline_args[pos++] = import_argument(branch.then_);
            }
            node.args_ = push_arena_node_list(arena_, std::span<const std::size_t>(inline_args.data(), pair_count));
        } else {
            std::vector<std::size_t> heap_args;
            heap_args.reserve(pair_count);
            for (const auto& branch : branches) {
                heap_args.push_back(import_argument(branch.when_));
                heap_args.push_back(import_argument(branch.then_));
            }
            node.args_ = push_arena_node_list(arena_, heap_args);
        }
        node.set_left_node(otherwise());
        return node;
    }

    template <class import_type>
    [[nodiscard]] db_query_node over(std::size_t function, const db_window_spec& window, import_type import_argument) {
        auto node = arguments(db_node_kind::window, window.partition_by_, import_argument);
        node.set_left_node(function);
        orders(node, window.order_by_, import_argument);
        if (window.frame_) {
            node.set_frame_index(push_arena_window_frame(arena_, *window.frame_));
        }
        return node;
    }

    template <class import_type>
    [[nodiscard]] db_query_node within_group(std::size_t function, std::span<const db_order_term> order, import_type import_argument) {
        if (order.empty()) {
            throw std::invalid_argument("WITHIN GROUP requires ordering");
        }
        auto node = operands(db_node_kind::within_group, function);
        orders(node, order, import_argument);
        return node;
    }

    [[nodiscard]] static db_query_node subquery(db_node_kind kind, std::size_t query) {
        db_query_node node(kind);
        node.set_query_index(query);
        return node;
    }
};

[[nodiscard]] std::size_t push_tree_node(db_expr_tree& tree, db_query_node node) {
    return expression_nodes<db_expr_tree>::push(tree.nodes_, node);
}

[[nodiscard]] std::size_t push_tree_value(db_expr_tree& tree, const db_value& value) {
    return push_tree_node(tree, expression_nodes(tree).value(value));
}

[[nodiscard]] std::size_t push_tree_text_array(db_expr_tree& tree, std::span<const std::string_view> strings) {
    const auto array_idx = push_tree_node(tree, expression_nodes(tree).arguments(db_node_kind::array, strings, [&](std::string_view item) {
        return push_tree_value(tree, db_value(item));
    }));
    return push_tree_node(tree, expression_nodes(tree).cast(array_idx, db_type_definition{.data_type_ = db_data_type::text, .array_ = true}));
}

}  // namespace

db_owned_expression::db_owned_expression() noexcept = default;

db_owned_expression::db_owned_expression(const db_owned_expression& other) :
    kind_(other.kind_),
    aliased_(other.aliased_),
    borrowed_(other.borrowed_),
    text_(other.text_),
    table_(other.table_),
    scalar_(other.scalar_),
    string_value_(other.string_value_) {
    if (other.tree_) {
        tree_ = std::make_unique<db_expr_tree>(*other.tree_);
    }
}

db_owned_expression& db_owned_expression::operator=(const db_owned_expression& other) {
    if (this != &other) {
        *this = db_owned_expression(other);
    }
    return *this;
}

db_owned_expression::db_owned_expression(db_owned_expression&& other) noexcept :
    kind_(std::exchange(other.kind_, leaf_kind::empty)),
    aliased_(std::exchange(other.aliased_, false)),
    borrowed_(std::exchange(other.borrowed_, db_expression{})),
    text_(std::exchange(other.text_, std::string_view{})),
    table_(std::exchange(other.table_, std::string_view{})),
    scalar_(other.scalar_),
    string_value_(std::exchange(other.string_value_, std::string{})),
    tree_(std::move(other.tree_)) {}

db_owned_expression& db_owned_expression::operator=(db_owned_expression&& other) noexcept {
    if (this != &other) {
        kind_ = std::exchange(other.kind_, leaf_kind::empty);
        aliased_ = std::exchange(other.aliased_, false);
        borrowed_ = std::exchange(other.borrowed_, db_expression{});
        text_ = std::exchange(other.text_, std::string_view{});
        table_ = std::exchange(other.table_, std::string_view{});
        scalar_ = other.scalar_;
        string_value_ = std::exchange(other.string_value_, std::string{});
        tree_ = std::move(other.tree_);
    }
    return *this;
}

db_owned_expression::~db_owned_expression() = default;

db_expression db_owned_expression::import_into(db_query& target, std::string_view table, std::string_view alias) const {
    switch (kind_) {
        case leaf_kind::empty:
            return {};
        case leaf_kind::borrowed: {
            const auto source_table = import_source_qualifier(table_, table);
            if (!aliased_ && !source_table.empty() && !alias.empty()) {
                return target.import_expression(borrowed_, source_table, alias);
            }
            return target.import_expression(borrowed_);
        }
        case leaf_kind::null_value:
            return target.null_value();
        case leaf_kind::default_:
            return target.default_value();
        case leaf_kind::star:
            return target.star();
        case leaf_kind::column: {
            const auto qualifier = (!aliased_ && !table_.empty() && table_ == table && !alias.empty()) ? alias : table_;
            return target.push_node(expression_nodes(target.storage()).named(db_node_kind::column, text_, qualifier, aliased_));
        }
        case leaf_kind::excluded:
            return target.excluded(text_);
        case leaf_kind::string_value:
            return target.value(db_value(std::string_view(string_value_)));
        case leaf_kind::bytes_value:
            return target.value(db_value(as_bytes(string_value_)));
        case leaf_kind::signed_value:
            return target.value(db_value(scalar_.signed_value_));
        case leaf_kind::unsigned_value:
            return target.value(db_value(scalar_.unsigned_value_));
        case leaf_kind::double_:
            return target.value(db_value(scalar_.double_value_));
        case leaf_kind::bool_:
            return target.value(db_value(scalar_.bool_value_));
        case leaf_kind::tree: {
            auto& target_storage = target.storage();
            const auto source_table = import_source_qualifier(tree_->table_, table);
            const bool rewrite = !aliased_ && !source_table.empty() && !alias.empty();
            const auto source_qualifier = rewrite ? source_table : std::string_view{};
            const auto target_qualifier = rewrite ? alias : std::string_view{};
            if (!source_qualifier.empty()) {
                require_name(source_qualifier, true);
                require_name(target_qualifier, true);
            }
            reserve_db_append(target_storage.nodes_, tree_->nodes_.size());
            reserve_db_append(target_storage.values_, tree_->values_.size());
            reserve_db_append(target_storage.node_lists_, tree_->node_lists_.size());
            reserve_db_append(target_storage.queries_, tree_->queries_.size());
            qualified_expression_importer importer(*tree_, target_storage, source_qualifier, target_qualifier);
            return db_expression(&target_storage, importer.import_node(tree_->root_, 0));
        }
    }
    return {};
}

db_owned_expression db_owned_expression::from_borrowed(db_expression expression, borrowed_text table, bool aliased) noexcept {
    db_owned_expression result;
    if (!expression.empty()) {
        result.kind_ = leaf_kind::borrowed;
        result.borrowed_ = expression;
        result.table_ = table.view();
        result.aliased_ = aliased;
    }
    return result;
}

db_owned_expression::tree_owner_type db_owned_expression::allocate_tree() {
    return std::make_unique<db_expr_tree>();
}

db_owned_expression db_owned_expression::from_tree(tree_owner_type tree) noexcept {
    db_owned_expression result;
    result.kind_ = leaf_kind::tree;
    result.tree_ = std::move(tree);
    return result;
}

std::size_t db_owned_expression::append_to_tree(db_expr_tree& target) const {
    switch (kind_) {
        case leaf_kind::empty:
            throw std::invalid_argument("cannot evaluate an empty database expression");
        case leaf_kind::borrowed: {
            if (borrowed_.empty() || borrowed_.node_ >= borrowed_.owner_->nodes_.size()) {
                throw std::invalid_argument("cannot import an empty database expression");
            }
            if (!aliased_ && !table_.empty() && target.table_.empty()) {
                target.table_ = table_;
            }
            qualified_expression_importer importer(*borrowed_.owner_, target, {}, {}, aliased_);
            return importer.import_node(borrowed_.node_, 0);
        }
        case leaf_kind::null_value:
            return push_tree_value(target, db_value(nullptr));
        case leaf_kind::default_:
            return push_tree_node(target, db_query_node(db_node_kind::default_));
        case leaf_kind::star:
            return push_tree_node(target, db_query_node(db_node_kind::star));
        case leaf_kind::column:
            return push_tree_node(target, expression_nodes(target).named(db_node_kind::column, text_, table_, aliased_));
        case leaf_kind::excluded:
            return push_tree_node(target, expression_nodes(target).named(db_node_kind::excluded, text_));
        case leaf_kind::string_value:
            return push_tree_value(target, db_value(std::string_view(string_value_)));
        case leaf_kind::bytes_value:
            return push_tree_value(target, db_value(as_bytes(string_value_)));
        case leaf_kind::signed_value:
            return push_tree_value(target, db_value(scalar_.signed_value_));
        case leaf_kind::unsigned_value:
            return push_tree_value(target, db_value(scalar_.unsigned_value_));
        case leaf_kind::double_:
            return push_tree_value(target, db_value(scalar_.double_value_));
        case leaf_kind::bool_:
            return push_tree_value(target, db_value(scalar_.bool_value_));
        case leaf_kind::tree: {
            if (!aliased_ && !tree_->table_.empty() && target.table_.empty()) {
                target.table_ = tree_->table_;
            }
            const auto node_offset = target.nodes_.size();
            const auto list_offset = to_db_u32(target.node_lists_.size());
            const auto named_offset = to_db_u32(target.named_args_.size());
            const auto order_offset = to_db_u32(target.orders_.size());
            const auto query_offset = target.queries_.size();
            (void)to_db_u32(node_offset + tree_->nodes_.size());

            reserve_db_append(target.queries_, tree_->queries_.size());
            for (const auto& query : tree_->queries_) {
                target.queries_.push_back(query.clone());
            }
            reserve_db_append(target.values_, tree_->values_.size());
            reserve_db_append(target.node_lists_, tree_->node_lists_.size());
            target.node_lists_.insert(target.node_lists_.end(), tree_->node_lists_.begin(), tree_->node_lists_.end());
            reserve_db_append(target.named_args_, tree_->named_args_.size());
            target.named_args_.insert(target.named_args_.end(), tree_->named_args_.begin(), tree_->named_args_.end());
            reserve_db_append(target.orders_, tree_->orders_.size());
            target.orders_.insert(target.orders_.end(), tree_->orders_.begin(), tree_->orders_.end());
            reserve_db_append(target.types_, tree_->types_.size());
            reserve_db_append(target.window_frames_, tree_->window_frames_.size());
            reserve_db_append(target.nodes_, tree_->nodes_.size());
            for (const auto& node : tree_->nodes_) {
                auto copy = node;
                if (!copy.args_.empty()) {
                    copy.args_.offset_ += list_offset;
                }
                if (!copy.named_span().empty()) {
                    copy.aux_span_.offset_ += named_offset;
                }
                if (!copy.orders_span().empty()) {
                    copy.aux_span_.offset_ += order_offset;
                }
                relocate_db_node_edges_in_place(
                    target,
                    copy,
                    db_left_edge_visit::include_left,
                    [node_offset](std::size_t child) noexcept {
                    return child + node_offset;
                },
                    [query_offset](std::size_t query_idx) noexcept {
                    return query_idx + query_offset;
                });
                copy = relocate_db_node_payloads(*tree_, copy, target, false);
                target.nodes_.push_back(copy);
            }
            return tree_->root_ + node_offset;
        }
    }
    return no_db_node;
}

db_owned_expression db_owned_expression::clone_expression(db_expression expression, std::string_view table, bool aliased) {
    if (expression.empty() || expression.node_ >= expression.owner_->nodes_.size()) {
        throw std::invalid_argument("cannot construct an owned expression from an empty expression");
    }
    if (!table.empty()) {
        require_name(table, true);
    }
    auto tree = allocate_tree();
    if (!aliased) {
        tree->table_ = table;
    }
    qualified_expression_importer importer(*expression.owner_, *tree, {}, {}, aliased);
    tree->root_ = importer.import_node(expression.node_, 0);
    auto result = from_tree(std::move(tree));
    result.aliased_ = aliased;
    return result;
}

db_owned_expression db_owned_expression::make_null() noexcept {
    db_owned_expression result;
    result.kind_ = leaf_kind::null_value;
    return result;
}

db_owned_expression db_owned_expression::make_default() noexcept {
    db_owned_expression result;
    result.kind_ = leaf_kind::default_;
    return result;
}

db_owned_expression db_owned_expression::make_star(std::string_view table) {
    if (table.empty()) {
        db_owned_expression result;
        result.kind_ = leaf_kind::star;
        return result;
    }
    auto tree = allocate_tree();
    tree->root_ = push_tree_node(*tree, expression_nodes(*tree).named(db_node_kind::star, {}, table));
    return from_tree(std::move(tree));
}

db_owned_expression db_owned_expression::make_column(std::string_view name, std::string_view table, bool explicit_alias) {
    auto tree = allocate_tree();
    tree->root_ = push_tree_node(*tree, expression_nodes(*tree).named(db_node_kind::column, name, table, explicit_alias));
    return from_tree(std::move(tree));
}

db_owned_expression db_owned_expression::make_static_column(std::string_view name, std::string_view table, std::string_view alias) {
    if (alias.empty()) {
        db_owned_expression result;
        result.kind_ = leaf_kind::column;
        result.text_ = name;
        result.table_ = table;
        result.aliased_ = false;
        return result;
    }
    return make_column(name, alias, true);
}

db_owned_expression db_owned_expression::make_excluded(std::string_view name) {
    auto tree = allocate_tree();
    tree->root_ = push_tree_node(*tree, expression_nodes(*tree).named(db_node_kind::excluded, name));
    return from_tree(std::move(tree));
}

db_owned_expression db_owned_expression::make_static_excluded(std::string_view name) noexcept {
    db_owned_expression result;
    result.kind_ = leaf_kind::excluded;
    result.text_ = name;
    return result;
}

db_owned_expression db_owned_expression::make_value(const db_value& value) {
    if (value.type() == db_value_type::string) {
        db_owned_expression result;
        result.kind_ = leaf_kind::string_value;
        result.string_value_.assign(value.text());
        return result;
    }
    if (value.type() == db_value_type::bytes) {
        db_owned_expression result;
        result.kind_ = leaf_kind::bytes_value;
        result.string_value_.assign(as_chars(value.bytes()));
        return result;
    }
    return make_value(db_value(value));
}

db_owned_expression db_owned_expression::make_value(db_value&& value) {
    db_owned_expression result;
    switch (value.type()) {
        case db_value_type::null:
            result.kind_ = leaf_kind::null_value;
            return result;
        case db_value_type::signed_value:
            result.kind_ = leaf_kind::signed_value;
            result.scalar_.signed_value_ = value.signed_value();
            return result;
        case db_value_type::unsigned_value:
            result.kind_ = leaf_kind::unsigned_value;
            result.scalar_.unsigned_value_ = value.unsigned_value();
            return result;
        case db_value_type::double_:
            result.kind_ = leaf_kind::double_;
            result.scalar_.double_value_ = value.double_value();
            return result;
        case db_value_type::bool_:
            result.kind_ = leaf_kind::bool_;
            result.scalar_.bool_value_ = value.bool_value();
            return result;
        case db_value_type::string:
            result.kind_ = leaf_kind::string_value;
            result.string_value_ = db_value_access::take_text(std::move(value));
            return result;
        case db_value_type::bytes:
            result.kind_ = leaf_kind::bytes_value;
            result.string_value_.assign(as_chars(value.bytes()));
            return result;
        case db_value_type::civil_date:
        case db_value_type::utc_microseconds:
        case db_value_type::uuid:
        case db_value_type::decimal: {
            auto tree = allocate_tree();
            tree->root_ = push_tree_node(*tree, expression_nodes(*tree).owned_value(std::move(value)));
            return from_tree(std::move(tree));
        }
    }
    return result;
}

db_owned_expression db_owned_expression::make_raw_sql(std::span<const std::string_view> parts, std::span<const db_expr> args) {
    auto tree = allocate_tree();
    tree->nodes_.reserve(args.size() + 1U);
    tree->root_ = push_tree_node(*tree, expression_nodes(*tree).sql(parts, args, [&](const auto& arg) {
        return arg.owned().append_to_tree(*tree);
    }));
    return from_tree(std::move(tree));
}

db_owned_expression db_owned_expression::make_call(std::string_view function, std::span<const db_expr> args) {
    return make_named_call(function, args, {});
}

db_owned_expression db_owned_expression::make_named_call(std::string_view function, std::span<const db_expr> args, std::span<const db_named_arg> named) {
    auto tree = allocate_tree();
    tree->nodes_.reserve(args.size() + named.size() + 1U);
    auto node = expression_nodes(*tree).call(db_node_kind::function, function, args, [&](const auto& arg) {
        return arg.owned().append_to_tree(*tree);
    });
    if (!named.empty()) {
        std::vector<db_stored_named_argument> staged;
        staged.reserve(named.size());
        for (const auto& arg : named) {
            require_name(arg.name_);
            if (std::ranges::any_of(staged, [&](const auto& existing) {
                return std::string_view(existing.name_) == arg.name_;
            })) {
                throw std::invalid_argument("duplicate named database function argument");
            }
            staged.emplace_back(arg.name_, arg.value_.owned().append_to_tree(*tree));
        }
        node.set_named_span(push_arena_named_args(*tree, staged));
    }
    tree->root_ = push_tree_node(*tree, node);
    return from_tree(std::move(tree));
}

db_owned_expression db_owned_expression::make_variadic(db_node_kind kind, std::span<const db_expr> args, std::string_view function) {
    auto tree = allocate_tree();
    tree->nodes_.reserve(args.size() + 1U);
    tree->root_ = push_tree_node(*tree, expression_nodes(*tree).variadic(kind, args, function, [&](const auto& arg) {
        return arg.owned().append_to_tree(*tree);
    }));
    return from_tree(std::move(tree));
}

db_owned_expression db_owned_expression::make_two_operand_node(db_node_kind kind, const db_owned_expression& lhs, const db_owned_expression& rhs) {
    auto tree = allocate_tree();
    tree->nodes_.reserve(3U);
    const auto left_idx = lhs.append_to_tree(*tree);
    const auto right_idx = rhs.append_to_tree(*tree);
    tree->root_ = push_tree_node(*tree, expression_nodes<db_expr_tree>::operands(kind, left_idx, right_idx));
    return from_tree(std::move(tree));
}

db_owned_expression db_owned_expression::make_coalesce(std::span<const db_expr> args) {
    return make_variadic(db_node_kind::coalesce, args, "COALESCE");
}

db_owned_expression db_owned_expression::make_null_if(const db_owned_expression& lhs, const db_owned_expression& rhs) {
    auto tree = allocate_tree();
    tree->nodes_.reserve(3U);
    const auto left_idx = lhs.append_to_tree(*tree);
    const auto right_idx = rhs.append_to_tree(*tree);
    const std::array args{left_idx, right_idx};
    tree->root_ = push_tree_node(*tree, expression_nodes(*tree).arguments(db_node_kind::null_if, args, [](auto index) {
        return index;
    }));
    return from_tree(std::move(tree));
}

db_owned_expression db_owned_expression::make_greatest(std::span<const db_expr> args) {
    return make_variadic(db_node_kind::greatest, args, "GREATEST");
}

db_owned_expression db_owned_expression::make_least(std::span<const db_expr> args) {
    return make_variadic(db_node_kind::least, args, "LEAST");
}

db_owned_expression db_owned_expression::make_case_when(std::span<const db_case_branch> branches, const db_owned_expression& otherwise) {
    auto tree = allocate_tree();
    tree->nodes_.reserve(branches.size() * 2U + 2U);
    tree->root_ = push_tree_node(*tree, expression_nodes(*tree).case_when(branches, [&](const auto& arg) {
        return arg.owned().append_to_tree(*tree);
    }, [&] {
        return otherwise.empty() ? no_db_node : otherwise.append_to_tree(*tree);
    }));
    return from_tree(std::move(tree));
}

db_owned_expression db_owned_expression::make_jsonb_set(const db_owned_expression& target, std::span<const std::string_view> path, const db_owned_expression& new_value, bool create_if_missing) {
    auto tree = allocate_tree();
    tree->nodes_.reserve(path.size() + 6U);
    const auto target_idx = target.append_to_tree(*tree);
    const auto path_idx = push_tree_text_array(*tree, path);
    const auto val_idx = new_value.append_to_tree(*tree);
    const auto flag_idx = push_tree_value(*tree, db_value(create_if_missing));
    const std::array args{target_idx, path_idx, val_idx, flag_idx};
    tree->root_ = push_tree_node(*tree, expression_nodes(*tree).call(db_node_kind::function, "jsonb_set", args, [](auto index) {
        return index;
    }));
    return from_tree(std::move(tree));
}

db_owned_expression db_owned_expression::make_json_path_op(const db_owned_expression& target, db_binary_op op, std::span<const std::string_view> path) {
    auto tree = allocate_tree();
    tree->nodes_.reserve(path.size() + 4U);
    const auto target_idx = target.append_to_tree(*tree);
    const auto path_idx = push_tree_text_array(*tree, path);
    tree->root_ = push_tree_node(*tree, expression_nodes(*tree).binary(target_idx, op, path_idx));
    return from_tree(std::move(tree));
}

db_owned_expression db_owned_expression::make_aggregate(std::string_view function, std::span<const db_expr> args, bool distinct, std::span<const db_order_term> order) {
    auto tree = allocate_tree();
    tree->nodes_.reserve(args.size() + order.size() + 1U);
    tree->root_ = push_tree_node(*tree, expression_nodes(*tree).aggregate(function, args, distinct, order, [&](const auto& arg) {
        return arg.owned().append_to_tree(*tree);
    }));
    return from_tree(std::move(tree));
}

db_owned_expression db_owned_expression::make_count_star() {
    auto tree = allocate_tree();
    tree->nodes_.reserve(2U);
    const auto star_idx = push_tree_node(*tree, db_query_node(db_node_kind::star));
    const std::array args{star_idx};
    tree->root_ = push_tree_node(*tree, expression_nodes(*tree).call(db_node_kind::aggregate, "count", args, [](auto index) {
        return index;
    }));
    return from_tree(std::move(tree));
}

db_owned_expression db_owned_expression::make_filter(const db_owned_expression& aggregate, const db_owned_expression& predicate) {
    return make_two_operand_node(db_node_kind::filter, aggregate, predicate);
}

db_owned_expression db_owned_expression::make_over(const db_owned_expression& function, const db_window_spec& window) {
    auto tree = allocate_tree();
    tree->nodes_.reserve(window.partition_by_.size() + window.order_by_.size() + 2U);
    const auto fn_idx = function.append_to_tree(*tree);
    tree->root_ = push_tree_node(*tree, expression_nodes(*tree).over(fn_idx, window, [&](const auto& arg) {
        return arg.owned().append_to_tree(*tree);
    }));
    return from_tree(std::move(tree));
}

db_owned_expression db_owned_expression::make_within_group(const db_owned_expression& function, std::span<const db_order_term> order) {
    auto tree = allocate_tree();
    tree->nodes_.reserve(order.size() + 2U);
    const auto fn_idx = function.append_to_tree(*tree);
    tree->root_ = push_tree_node(*tree, expression_nodes(*tree).within_group(fn_idx, order, [&](const auto& arg) {
        return arg.owned().append_to_tree(*tree);
    }));
    return from_tree(std::move(tree));
}

db_owned_expression db_owned_expression::make_cast(const db_owned_expression& operand, const db_type_definition& type) {
    auto tree = allocate_tree();
    tree->nodes_.reserve(2U);
    const auto op_idx = operand.append_to_tree(*tree);
    tree->root_ = push_tree_node(*tree, expression_nodes(*tree).cast(op_idx, type));
    return from_tree(std::move(tree));
}

db_owned_expression db_owned_expression::make_at_time_zone(const db_owned_expression& operand, const db_owned_expression& zone) {
    return make_two_operand_node(db_node_kind::at_time_zone, operand, zone);
}

db_owned_expression db_owned_expression::make_extract(db_extract_part part, const db_owned_expression& operand) {
    auto tree = allocate_tree();
    tree->nodes_.reserve(2U);
    const auto op_idx = operand.append_to_tree(*tree);
    tree->root_ = push_tree_node(*tree, expression_nodes<db_expr_tree>::extract(part, op_idx));
    return from_tree(std::move(tree));
}

db_owned_expression db_owned_expression::make_subscript(const db_owned_expression& array, const db_owned_expression& index) {
    return make_two_operand_node(db_node_kind::subscript, array, index);
}

db_owned_expression db_owned_expression::make_collate(const db_owned_expression& operand, std::string_view collation) {
    auto tree = allocate_tree();
    tree->nodes_.reserve(2U);
    const auto op_idx = operand.append_to_tree(*tree);
    tree->root_ = push_tree_node(*tree, expression_nodes(*tree).collate(op_idx, collation));
    return from_tree(std::move(tree));
}

db_owned_expression db_owned_expression::make_binary(const db_owned_expression& lhs, db_binary_op op, const db_owned_expression& rhs) {
    const auto lhs_nodes = (lhs.kind_ == leaf_kind::tree && lhs.tree_ != nullptr) ? lhs.tree_->nodes_.size() : 1U;
    const auto rhs_nodes = (rhs.kind_ == leaf_kind::tree && rhs.tree_ != nullptr) ? rhs.tree_->nodes_.size() : 1U;
    auto tree = allocate_tree();
    tree->nodes_.reserve(lhs_nodes + rhs_nodes + 1U);
    const auto left_idx = lhs.append_to_tree(*tree);
    const auto right_idx = rhs.append_to_tree(*tree);
    tree->root_ = push_tree_node(*tree, expression_nodes(*tree).binary(left_idx, op, right_idx));
    return from_tree(std::move(tree));
}

db_owned_expression db_owned_expression::make_binary(db_owned_expression&& lhs, db_binary_op op, const db_owned_expression& rhs) {
    if (&lhs != &rhs && lhs.kind_ == leaf_kind::tree && lhs.tree_ != nullptr) {
        const auto rhs_nodes = (rhs.kind_ == leaf_kind::tree && rhs.tree_ != nullptr) ? rhs.tree_->nodes_.size() : 1U;
        reserve_db_append(lhs.tree_->nodes_, rhs_nodes + 1U);
        const auto left_idx = lhs.tree_->root_;
        const auto right_idx = rhs.append_to_tree(*lhs.tree_);
        lhs.tree_->root_ = push_tree_node(*lhs.tree_, expression_nodes(*lhs.tree_).binary(left_idx, op, right_idx));
        lhs.aliased_ = false;
        return std::move(lhs);
    }
    return make_binary(std::as_const(lhs), op, rhs);
}

db_owned_expression db_owned_expression::make_unary(db_unary_operator op, const db_owned_expression& operand) {
    const auto operand_nodes = (operand.kind_ == leaf_kind::tree && operand.tree_ != nullptr) ? operand.tree_->nodes_.size() : 1U;
    auto tree = allocate_tree();
    tree->nodes_.reserve(operand_nodes + 1U);
    const auto op_idx = operand.append_to_tree(*tree);
    tree->root_ = push_tree_node(*tree, expression_nodes<db_expr_tree>::unary(op, op_idx));
    return from_tree(std::move(tree));
}

db_owned_expression db_owned_expression::make_unary(db_unary_operator op, db_owned_expression&& operand) {
    if (operand.kind_ == leaf_kind::tree && operand.tree_ != nullptr) {
        const auto op_idx = operand.tree_->root_;
        operand.tree_->root_ = push_tree_node(*operand.tree_, expression_nodes<db_expr_tree>::unary(op, op_idx));
        operand.aliased_ = false;
        return std::move(operand);
    }
    return make_unary(op, std::as_const(operand));
}

db_owned_expression db_owned_expression::make_between(const db_owned_expression& operand, const db_owned_expression& lower, const db_owned_expression& upper, bool negate) {
    auto tree = allocate_tree();
    tree->nodes_.reserve(4U);
    const auto val_idx = operand.append_to_tree(*tree);
    const auto low_idx = lower.append_to_tree(*tree);
    const auto high_idx = upper.append_to_tree(*tree);
    tree->root_ = push_tree_node(*tree, expression_nodes(*tree).between(val_idx, low_idx, high_idx, negate));
    return from_tree(std::move(tree));
}

db_owned_expression db_owned_expression::make_elements(db_node_kind kind, std::span<const db_expr> elements) {
    auto tree = allocate_tree();
    tree->nodes_.reserve(elements.size() + 1U);
    tree->root_ = push_tree_node(*tree, expression_nodes(*tree).arguments(kind, elements, [&](const auto& arg) {
        return arg.owned().append_to_tree(*tree);
    }));
    return from_tree(std::move(tree));
}

db_owned_expression db_owned_expression::make_operand(db_node_kind kind, const db_owned_expression& operand) {
    auto tree = allocate_tree();
    tree->nodes_.reserve(2U);
    const auto op_idx = operand.append_to_tree(*tree);
    tree->root_ = push_tree_node(*tree, expression_nodes<db_expr_tree>::operands(kind, op_idx));
    return from_tree(std::move(tree));
}

db_owned_expression db_owned_expression::make_tuple(std::span<const db_expr> elements) {
    if (elements.empty()) {
        throw std::invalid_argument("database tuple requires at least one element");
    }
    return make_elements(db_node_kind::tuple, elements);
}

db_owned_expression db_owned_expression::make_list(std::span<const db_expr> elements) {
    return make_elements(db_node_kind::list, elements);
}

db_owned_expression db_owned_expression::make_array(std::span<const db_expr> elements) {
    return make_elements(db_node_kind::array, elements);
}

db_owned_expression db_owned_expression::make_any(const db_owned_expression& array) {
    return make_operand(db_node_kind::any, array);
}

db_owned_expression db_owned_expression::make_all(const db_owned_expression& array) {
    return make_operand(db_node_kind::all, array);
}

db_owned_expression db_owned_expression::make_in_list(const db_owned_expression& lhs, db_binary_op op, std::size_t count, const void* context, db_value (*element_at)(const void* context, std::size_t index)) {
    auto tree = allocate_tree();
    tree->nodes_.reserve(count + 3U);
    tree->values_.reserve(count);
    const auto left_idx = lhs.append_to_tree(*tree);
    const auto list_idx = push_tree_node(*tree, expression_nodes(*tree).arguments(db_node_kind::list, std::views::iota(std::size_t{0}, count), [&](std::size_t index) {
        return push_tree_value(*tree, element_at(context, index));
    }));
    tree->root_ = push_tree_node(*tree, expression_nodes(*tree).binary(left_idx, op, list_idx));
    return from_tree(std::move(tree));
}

db_owned_expression db_owned_expression::make_in_expr_list(const db_owned_expression& lhs, db_binary_op op, std::span<const db_tuple> values) {
    auto tree = allocate_tree();
    tree->nodes_.reserve(values.size() + 3U);
    const auto left_idx = lhs.append_to_tree(*tree);
    const auto list_idx = push_tree_node(*tree, expression_nodes(*tree).arguments(db_node_kind::list, values, [&](const auto& value) {
        return value.owned_.append_to_tree(*tree);
    }));
    tree->root_ = push_tree_node(*tree, expression_nodes(*tree).binary(left_idx, op, list_idx));
    return from_tree(std::move(tree));
}

db_owned_expression db_owned_expression::make_in_subquery(const db_owned_expression& lhs, db_binary_op op, const db_query& subquery) {
    subquery.require_select_query();
    auto tree = allocate_tree();
    tree->nodes_.reserve(3U);
    const auto left_idx = lhs.append_to_tree(*tree);
    const auto query_idx = tree->queries_.size();
    tree->queries_.push_back(subquery.clone());
    const auto sub_idx = push_tree_node(*tree, expression_nodes<db_expr_tree>::subquery(db_node_kind::subquery, query_idx));
    tree->root_ = push_tree_node(*tree, expression_nodes(*tree).binary(left_idx, op, sub_idx));
    return from_tree(std::move(tree));
}

db_owned_expression db_owned_expression::make_query_node(db_node_kind kind, const db_query& subquery) {
    subquery.require_select_query();
    auto tree = allocate_tree();
    const auto query_idx = tree->queries_.size();
    tree->queries_.push_back(subquery.clone());
    tree->root_ = push_tree_node(*tree, expression_nodes<db_expr_tree>::subquery(kind, query_idx));
    return from_tree(std::move(tree));
}

db_owned_expression db_owned_expression::make_exists(const db_query& subquery) {
    return make_query_node(db_node_kind::exists, subquery);
}

db_owned_expression db_owned_expression::make_subquery(const db_query& subquery) {
    return make_query_node(db_node_kind::subquery, subquery);
}

db_owned_expression db_owned_expression::make_array_op(const db_owned_expression& lhs, db_binary_op op, std::size_t count, const void* context, db_value (*element_at)(const void* context, std::size_t index), const db_type_definition& array_type) {
    auto tree = allocate_tree();
    tree->nodes_.reserve(count + 4U);
    tree->values_.reserve(count);
    const auto left_idx = lhs.append_to_tree(*tree);
    const auto array_idx = push_tree_node(*tree, expression_nodes(*tree).arguments(db_node_kind::array, std::views::iota(std::size_t{0}, count), [&](std::size_t index) {
        return push_tree_value(*tree, element_at(context, index));
    }));
    const auto cast_idx = push_tree_node(*tree, expression_nodes(*tree).cast(array_idx, array_type));
    tree->root_ = push_tree_node(*tree, expression_nodes(*tree).binary(left_idx, op, cast_idx));
    return from_tree(std::move(tree));
}

}  // namespace detail

std::string escape_like_pattern(std::string_view input) {
    std::string pattern;
    pattern.reserve(input.size());
    for (const char ch : input) {
        if (ch == '\\' || ch == '%' || ch == '_') {
            pattern.push_back('\\');
        }
        pattern.push_back(ch);
    }
    return pattern;
}

db_query::db_query() :
    storage_(std::make_unique<detail::db_query_storage>()) {}
db_query::db_query(storage_owner_type storage) noexcept :
    storage_(std::move(storage)) {}
db_query::db_query(db_query&&) noexcept = default;
db_query& db_query::operator=(db_query&&) noexcept = default;
db_query::~db_query() = default;

detail::db_query_storage& db_query::storage() {
    if (!storage_) {
        throw std::logic_error("database query was moved from");
    }
    return *storage_;
}
const detail::db_query_storage& db_query::storage() const {
    if (!storage_) {
        throw std::logic_error("database query was moved from");
    }
    return *storage_;
}
bool db_query::do_returns_rows() const {
    return storage().returns_rows();
}
void db_query::require_select_query() const {
    if (has_writes()) {
        throw std::invalid_argument("subqueries require SELECT or VALUES; use a CTE for DML RETURNING");
    }
}
bool db_query::do_has_writes() const {
    const auto& s = storage();
    // Every source/expression subquery passes require_select_query(). Only
    // active CTEs and set operands can carry writes; queries_ also owns retired
    // sources and incomplete appends, which must not classify the current SQL.
    return (s.kind_ != db_query_kind::select && s.kind_ != db_query_kind::values) ||
        std::ranges::any_of(s.ctes_,
            [&](const auto& cte) {
        return s.queries_.at(cte.query_).has_writes();
    }) ||
        std::ranges::any_of(s.set_operations_, [&](const auto& operand) {
        return s.queries_.at(operand.query_).has_writes();
    });
}
bool db_query::do_has_where() const {
    return storage().predicate_ != no_db_node;
}
bool db_query::do_has_grouping() const {
    return !storage().groups_.empty() || storage().having_ != no_db_node;
}
std::size_t db_query::require_expression(db_expression expression) const {
    if (expression.owner_ != storage_.get() || expression.node_ >= storage().nodes_.size()) {
        throw std::invalid_argument("database expression belongs to another query; import it first");
    }
    return expression.node_;
}

detail::db_query_storage::db_query_storage(const db_query_storage& source) :
    db_query_storage(source, db_query_snapshot_options{}) {}

detail::db_query_storage::db_query_storage(const db_query_storage& source, const db_query_snapshot_options& options) :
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

    queries_.reserve(graph.query_count());
    for (std::size_t q = 0; q < source.queries_.size(); ++q) {
        if (graph.query(q) != no_db_node) {
            queries_.push_back(source.queries_[q].clone());
        }
    }

    nodes_.reserve(graph.node_count());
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
        copy = relocate_db_node_payloads(source, copy, *this, false);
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
    if (!rows_.nodes().empty()) {
        rows_.remap_nodes(remap_node_vector(rows_.nodes(), graph));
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

db_query::storage_owner_type db_query::copy_storage(const detail::db_query_storage& source) {
    return std::make_unique<detail::db_query_storage>(source);
}
db_query db_query::clone() const {
    return db_query(copy_storage(storage()));
}
db_query db_query::snapshot(const detail::db_query_snapshot_options& options) const {
    return db_query(std::make_unique<detail::db_query_storage>(storage(), options));
}

bool db_query::cacheable() const {
    const auto& s = storage();
    if ((s.kind_ != db_query_kind::select && s.kind_ != db_query_kind::values) || s.lock_) {
        return false;
    }
    const detail::reachable_query_graph graph(s);
    for (std::size_t index = 0; index < s.queries_.size(); ++index) {
        if (graph.query(index) != no_db_node && !s.queries_[index].cacheable()) {
            return false;
        }
    }
    return true;
}
std::optional<bool> db_query::cache_enabled() const {
    return storage().cache_enabled_;
}
std::optional<std::chrono::milliseconds> db_query::cache_duration() const {
    return storage().cache_duration_;
}
std::string_view db_query::cache_id() const& {
    return storage().cache_id_;
}
const std::vector<std::string>& db_query::cache_tags() const& {
    return storage().cache_tags_;
}
detail::db_cache_shape db_query::cache_shape() const {
    return storage().cache_shape_;
}
void db_query::copy_cache(const db_query& source_value, detail::db_cache_shape shape) {
    auto& s = storage();
    s.cache_enabled_ = source_value.cache_enabled();
    s.cache_duration_ = source_value.cache_duration();
    s.cache_id_ = source_value.cache_id();
    s.cache_tags_ = source_value.cache_tags();
    s.cache_shape_ = shape;
}
void db_query::do_cache(const db_cache_options& options) {
    auto& s = storage();
    std::optional<std::chrono::milliseconds> next_duration;
    if (options.duration_) {
        if (options.duration_->value() <= timeout_duration::duration_type::zero()) {
            throw std::invalid_argument("database query cache duration must be greater than zero");
        }
        next_duration.emplace(ceil_milliseconds(options.duration_->value()));
    }
    if (options.enabled_) {
        std::string next_id(std::string_view(options.id_));
        std::vector<std::string> next_tags;
        next_tags.reserve(options.tags_.size());
        for (const auto& tag : options.tags_) {
            next_tags.emplace_back(tag);
        }
        s.cache_enabled_ = true;
        s.cache_id_ = std::move(next_id);
        s.cache_duration_ = next_duration;
        s.cache_tags_ = std::move(next_tags);
    } else {
        s.cache_enabled_ = false;
        s.cache_id_.clear();
        s.cache_duration_.reset();
        s.cache_tags_.clear();
    }
}

detail::db_query_node db_query::make_node(db_node_kind kind, std::span<const db_expression> args) {
    return detail::expression_nodes(storage()).arguments(kind, args, [&](db_expression arg) {
        return require_expression(arg);
    });
}
db_expression db_query::push_node(detail::db_query_node&& node_value) {
    auto& s = storage();
    return db_expression(&s, detail::expression_nodes<detail::db_query_storage>::push(s.nodes_, node_value));
}

db_expression db_query::column(std::string_view name, std::string_view table_value) {
    return push_node(detail::expression_nodes(storage()).named(db_node_kind::column, name, table_value));
}
db_expression db_query::star(std::string_view table_value) {
    return push_node(detail::expression_nodes(storage()).named(db_node_kind::star, {}, table_value));
}
db_expression db_query::value(const db_value& value) {
    return push_node(detail::expression_nodes(storage()).value(value));
}
db_expression db_query::null_value() {
    return value(db_value(nullptr));
}
db_expression db_query::excluded(std::string_view column) {
    return push_node(detail::expression_nodes(storage()).named(db_node_kind::excluded, column));
}
db_expression db_query::default_value() {
    return push_node(make_node(db_node_kind::default_));
}
db_expression db_query::call(std::string_view function, std::span<const db_expression> args) {
    return push_node(detail::expression_nodes(storage()).call(db_node_kind::function, function, args, [&](db_expression arg) {
        return require_expression(arg);
    }));
}
db_expression db_query::binary(db_expression lhs, detail::db_binary_op op, db_expression rhs) {
    const auto left = require_expression(lhs);
    const auto right = require_expression(rhs);
    return push_node(detail::expression_nodes(storage()).binary(left, op, right));
}
db_expression db_query::unary(db_unary_operator op, db_expression value) {
    return push_node(detail::expression_nodes<detail::db_query_storage>::unary(op, require_expression(value)));
}
db_expression db_query::alias(db_expression value, std::string_view name) {
    detail::require_name(name);
    const auto target_node = require_expression(value);
    auto& s = storage();
    auto node_value = make_node(db_node_kind::alias);
    node_value.set_left_node(target_node);
    node_value.text_ = detail::push_arena_text(s, name);
    return push_node(std::move(node_value));
}
db_query db_query::adopt(db_query&& query) const {
    if (&query == this) {
        return query.clone();
    }
    return std::move(query);
}
db_expression db_query::add_subquery(db_node_kind kind, db_query&& query) {
    query.require_select_query();
    auto& s = storage();
    auto node_value = detail::expression_nodes<detail::db_query_storage>::subquery(kind, s.queries_.size());
    (void)detail::to_db_u32(s.nodes_.size());
    detail::reserve_db_append(s.nodes_, 1);
    detail::reserve_db_append(s.queries_, 1);
    s.queries_.push_back(adopt(std::move(query)));
    return push_node(std::move(node_value));
}
db_expression db_query::subquery(const db_query& query) {
    return subquery(query.clone());
}
db_expression db_query::subquery(db_query&& query) {
    return add_subquery(db_node_kind::subquery, std::move(query));
}
db_expression db_query::exists(const db_query& query) {
    return exists(query.clone());
}
db_expression db_query::exists(db_query&& query) {
    return add_subquery(db_node_kind::exists, std::move(query));
}
db_expression db_query::aggregate(std::string_view function, std::span<const db_expression> args, bool distinct, std::span<const db_order_term> order) {
    return push_node(detail::expression_nodes(storage()).aggregate(function, args, distinct, order, [&](const auto& arg) {
        if constexpr (std::same_as<std::remove_cvref_t<decltype(arg)>, db_expression>) {
            return require_expression(arg);
        } else {
            return require_expression(arg.expression(*this));
        }
    }));
}
db_expression db_query::import_expression(db_expression expression, std::string_view source_qualifier, std::string_view target_qualifier) {
    if (expression.empty() || expression.node_ >= expression.owner_->nodes_.size()) {
        throw std::invalid_argument("cannot import an empty database expression");
    }
    auto& target = storage();
    if (source_qualifier.empty() != target_qualifier.empty()) {
        throw std::invalid_argument("expression qualifier mapping requires both source and target");
    }
    if (!source_qualifier.empty()) {
        detail::require_name(source_qualifier, true);
        detail::require_name(target_qualifier, true);
    }
    if (expression.owner_ == &target && source_qualifier.empty()) {
        return expression;
    }
    detail::qualified_expression_importer importer(*expression.owner_, target, source_qualifier, target_qualifier);
    return db_expression(&target, importer.import_node(expression.node_, 0));
}

std::size_t db_query::bind(const db_expr& expression) {
    if (expression.empty()) {
        throw std::invalid_argument("empty database expression");
    }
    return require_expression(expression.owned().import_into(*this));
}
std::size_t db_query::bind_projection(const db_selection& projection) {
    if (!projection.has_expression()) {
        return column(projection.column_).node_;
    }
    const auto expression = bind(projection.expression_);
    if (projection.column_.empty()) {
        return expression;
    }
    return alias(db_expression(storage_.get(), expression), projection.column_).node_;
}
std::vector<std::size_t> db_query::bind_projections(std::span<const db_selection> projections) {
    std::vector<std::size_t> nodes;
    nodes.reserve(projections.size());
    for (const auto& projection : projections) {
        nodes.push_back(bind_projection(projection));
    }
    return nodes;
}
std::vector<std::size_t> db_query::bind_all(std::span<const db_expr> expressions) {
    // Only an empty tree rules out expressions reusing this query's nodes.
    // Each input then contributes at least one node, even for a single bulk INSERT.
    if (auto& tree = storage().nodes_; tree.empty()) {
        tree.reserve(expressions.size());
    }
    std::vector<std::size_t> nodes;
    nodes.reserve(expressions.size());
    for (const auto& expression : expressions) {
        nodes.push_back(bind(expression));
    }
    return nodes;
}
db_query& db_query::combine_clause_predicate(std::size_t& clause, detail::db_binary_op op, const db_expr& predicate) {
    const auto term = bind(predicate);
    clause = clause == no_db_node ? term : binary(db_expression(storage_.get(), clause), op, db_expression(storage_.get(), term)).node_;
    return *this;
}
void db_query::do_select(std::span<const db_selection> projections) {
    auto nodes = bind_projections(projections);
    storage().projections_ = std::move(nodes);
}
void db_query::do_add_select(const db_selection& projection) {
    const auto index = bind_projection(projection);
    storage().projections_.push_back(index);
}
void db_query::do_from(std::string_view table_value, std::string_view alias) {
    detail::require_name(table_value, true);
    if (!alias.empty()) {
        detail::require_unqualified_name(alias);
    }
    auto& s = storage();
    detail::db_query_source source_value;
    source_value.name_ = table_value;
    source_value.alias_ = alias;
    s.source_ = std::move(source_value);
}
void db_query::do_from(const db_query& query, std::string_view alias, const detail::db_source_spec& options) {
    do_from(query.clone(), alias, options);
}
void db_query::do_from(db_query&& query, std::string_view alias, const detail::db_source_spec& options) {
    detail::require_unqualified_name(alias);
    query.require_select_query();
    auto& s = storage();
    detail::db_query_source source_value;
    source_value.kind_ = db_source_kind::query;
    source_value.alias_ = alias;
    source_value.query_ = s.queries_.size();
    detail::set_source_options(source_value, options);
    detail::reserve_db_append(s.queries_, 1);
    s.queries_.push_back(adopt(std::move(query)));
    s.source_.emplace(std::move(source_value));
}
void db_query::do_from_function(const db_expr& function, std::string_view alias, const detail::db_source_spec& options) {
    detail::require_unqualified_name(alias);
    const auto index = bind(function);
    auto& s = storage();
    detail::db_query_source source_value;
    source_value.kind_ = db_source_kind::function;
    source_value.expression_ = index;
    source_value.alias_ = alias;
    detail::set_source_options(source_value, options);
    s.source_ = std::move(source_value);
}
void db_query::do_clear_source() {
    storage().source_.reset();
}
void db_query::do_join(detail::db_join_kind type, std::string_view table_value, const db_expr& on, std::string_view alias, std::span<const std::string_view> using_columns) {
    detail::require_name(table_value, true);
    if (!alias.empty()) {
        detail::require_unqualified_name(alias);
    }
    const auto predicate = on.empty() ? no_db_node : bind(on);
    auto& s = storage();
    detail::db_query_source source_value;
    source_value.name_ = table_value;
    source_value.alias_ = alias;
    detail::db_stored_join join(type, std::move(source_value), predicate);
    join.using_columns_.reserve(using_columns.size());
    for (const auto name : using_columns) {
        detail::require_name(name);
        join.using_columns_.emplace_back(name);
    }
    s.joins_.push_back(std::move(join));
}
void db_query::do_join(detail::db_join_kind type, const db_query& query, const db_expr& on, std::string_view alias, const detail::db_source_spec& options) {
    do_join(type, query.clone(), on, alias, options);
}
void db_query::do_join(detail::db_join_kind type, db_query&& query, const db_expr& on, std::string_view alias, const detail::db_source_spec& options) {
    detail::require_unqualified_name(alias);
    const auto predicate = on.empty() ? no_db_node : bind(on);
    query.require_select_query();
    auto& s = storage();
    detail::db_query_source source_value;
    source_value.kind_ = db_source_kind::query;
    source_value.query_ = s.queries_.size();
    source_value.alias_ = alias;
    detail::set_source_options(source_value, options);
    detail::db_stored_join join_value(type, std::move(source_value), predicate);
    detail::reserve_db_append(s.queries_, 1);
    detail::reserve_db_append(s.joins_, 1);
    s.queries_.push_back(adopt(std::move(query)));
    s.joins_.push_back(std::move(join_value));
}
void db_query::do_join_function(detail::db_join_kind type, const db_expr& function, const db_expr& on, std::string_view alias, const detail::db_source_spec& options) {
    detail::require_unqualified_name(alias);
    const auto function_id = bind(function);
    const auto predicate = on.empty() ? no_db_node : bind(on);
    auto& s = storage();
    detail::db_query_source source_value;
    source_value.kind_ = db_source_kind::function;
    source_value.expression_ = function_id;
    source_value.alias_ = alias;
    detail::set_source_options(source_value, options);
    s.joins_.emplace_back(type, std::move(source_value), predicate);
}
void db_query::do_where(const db_expr& predicate) {
    const auto index = bind(predicate);
    storage().predicate_ = index;
}
void db_query::do_and_where(const db_expr& predicate) {
    (void)combine_clause_predicate(storage().predicate_, detail::db_binary_op::and_, predicate);
}
void db_query::do_or_where(const db_expr& predicate) {
    (void)combine_clause_predicate(storage().predicate_, detail::db_binary_op::or_, predicate);
}
void db_query::do_clear_where() {
    storage().predicate_ = no_db_node;
}
void db_query::do_group_by(std::span<const db_expr> expressions) {
    auto nodes = bind_all(expressions);
    storage().groups_ = std::move(nodes);
}
void db_query::do_add_group_by(const db_expr& expression) {
    const auto index = bind(expression);
    storage().groups_.push_back(index);
}
void db_query::do_having(const db_expr& predicate) {
    const auto index = bind(predicate);
    storage().having_ = index;
}
void db_query::do_and_having(const db_expr& predicate) {
    (void)combine_clause_predicate(storage().having_, detail::db_binary_op::and_, predicate);
}
void db_query::do_or_having(const db_expr& predicate) {
    (void)combine_clause_predicate(storage().having_, detail::db_binary_op::or_, predicate);
}
void db_query::do_clear_having() {
    storage().having_ = no_db_node;
}
void db_query::do_order_by(const db_expr& expression, order_direction direction, db_nulls_order nulls) {
    const auto index = bind(expression);
    auto& s = storage();
    s.order_by_.reserve(1);
    s.order_by_.clear();
    s.order_by_.push_back({index, direction, nulls});
}
void db_query::do_add_order_by(const db_expr& expression, order_direction direction, db_nulls_order nulls) {
    const auto index = bind(expression);
    storage().order_by_.push_back({index, direction, nulls});
}
void db_query::do_clear_order() {
    storage().order_by_.clear();
}
void db_query::do_limit(std::optional<query_row_count> count) {
    storage().limit_ = count ? std::optional<std::uint64_t>(count->value()) : std::nullopt;
}
void db_query::limit_to_at_most_one() {
    auto& limit = storage().limit_;
    if (!limit || *limit > 1) {
        limit = 1;
    }
}
void db_query::do_offset(std::optional<query_row_count> count) {
    storage().offset_ = count ? std::optional<std::uint64_t>(count->value()) : std::nullopt;
}
void db_query::do_distinct(bool enabled) {
    auto& s = storage();
    s.distinct_ = enabled;
    s.distinct_on_.clear();
}
void db_query::do_distinct_on(std::span<const db_expr> expressions) {
    if (expressions.empty()) {
        throw std::invalid_argument("DISTINCT ON requires an expression");
    }
    auto nodes = bind_all(expressions);
    auto& s = storage();
    s.distinct_on_ = std::move(nodes);
    s.distinct_ = false;
}
void db_query::do_returning(std::span<const db_selection> expressions) {
    auto nodes = bind_projections(expressions);
    storage().returning_ = std::move(nodes);
}
void db_query::do_insert_into(std::string_view table_value, std::span<const std::string_view> columns, std::string_view alias) {
    detail::require_name(table_value, true);
    if (!alias.empty()) {
        detail::require_unqualified_name(alias);
    }
    for (std::size_t i = 0; i < columns.size(); ++i) {
        detail::require_name(columns[i]);
        for (std::size_t j = 0; j < i; ++j) {
            if (columns[j] == columns[i]) {
                throw std::invalid_argument("duplicate INSERT column");
            }
        }
    }
    auto& s = storage();
    detail::require_statement_kind_change(s, db_query_kind::insert);
    if (s.kind_ == db_query_kind::insert && !s.rows_.empty() && !std::ranges::equal(s.columns_, columns)) {
        throw std::invalid_argument("INSERT rows already use a different column list");
    }
    std::string target(table_value);
    std::string target_alias(alias);
    std::vector<std::string> staged_columns;
    staged_columns.reserve(columns.size());
    for (const auto column : columns) {
        staged_columns.emplace_back(column);
    }
    s.target_.swap(target);
    s.target_alias_.swap(target_alias);
    s.columns_.swap(staged_columns);
    s.kind_ = db_query_kind::insert;
}
std::span<const std::size_t> detail::db_stored_rows::row(std::size_t index) const {
    if (index >= first_mismatch_) {
        throw std::invalid_argument("VALUES rows have different widths");
    }
    return nodes().subspan(index * width_, width_);
}
void detail::db_stored_rows::require_append_count(std::size_t count) const {
    if (count > nodes_.max_size() - count_) {
        throw std::length_error("INSERT has too many rows");
    }
}
void detail::db_stored_rows::append(std::vector<std::size_t> nodes, std::size_t count) {
    const auto width = nodes.size() / count;
    if (empty()) {
        nodes_ = std::move(nodes);
        width_ = width;
    } else {
        nodes_.insert(nodes_.end(), nodes.begin(), nodes.end());
        if (width != width_ && first_mismatch_ == no_db_node) {
            first_mismatch_ = count_;
        }
    }
    count_ += count;
}
std::span<std::size_t> detail::db_stored_rows::append_filled(extension batch) {
    const auto& [count, width, fill] = batch;
    if (width > nodes_.max_size() / (count_ + count)) {
        throw std::length_error("INSERT has too many values");
    }
    // Grow once, then widen old rows from the back so the source of each
    // move remains intact. Only node indices move, never the expressions.
    nodes_.resize((count_ + count) * width, fill);
    std::span<std::size_t> cells(nodes_);
    if (width > width_) {
        for (auto end = count_; end != 0; --end) {
            auto row = cells.subspan((end - 1) * width, width);
            if (end > 1 && width_ != 0) {
                std::ranges::copy_backward(cells.subspan((end - 1) * width_, width_), row.first(width_).end());
            }
            std::ranges::fill(row.subspan(width_), fill);
        }
        width_ = width;
    }
    count_ += count;
    return cells.last(count * width);
}
void db_query::do_values(std::span<const db_expr> row) {
    auto& s = storage();
    if (s.kind_ != db_query_kind::select && s.kind_ != db_query_kind::values && s.kind_ != db_query_kind::insert) {
        throw std::invalid_argument("VALUES requires an INSERT or a values query");
    }
    s.rows_.require_append_count(1);
    s.rows_.append(bind_all(row), 1);
    if (s.kind_ != db_query_kind::insert) {
        s.kind_ = db_query_kind::values;
    }
}
void db_query::do_insert_rows(std::span<const std::string_view> columns, std::span<const db_expr> values, std::size_t row_count) {
    auto& s = storage();
    if (s.kind_ != db_query_kind::insert || s.insert_query_ != no_db_node) {
        throw std::invalid_argument("named INSERT rows require an INSERT without SELECT");
    }
    if (row_count == 0 || (columns.empty() ? !values.empty() : values.size() / columns.size() != row_count || values.size() % columns.size() != 0)) {
        throw std::invalid_argument("INSERT batch dimensions differ");
    }
    s.rows_.require_append_count(row_count);
    if (!s.rows_.matches(s.columns_.size())) {
        throw std::invalid_argument("existing INSERT rows do not match their named columns");
    }
    auto nodes = bind_all(values);
    detail::node_index_map positions(columns.size());
    std::vector<std::string> new_columns;
    bool ordered = true;
    for (std::size_t index = 0; index < columns.size(); ++index) {
        detail::require_name(columns[index]);
        for (std::size_t earlier = 0; earlier < index; ++earlier) {
            if (columns[earlier] == columns[index]) {
                throw std::invalid_argument("duplicate INSERT column");
            }
        }
        const auto existing = std::ranges::find(s.columns_, columns[index]);
        if (existing != s.columns_.end()) {
            positions[index] = static_cast<std::size_t>(existing - s.columns_.begin());
        } else {
            if (new_columns.empty()) {
                new_columns = s.columns_;
            }
            positions[index] = new_columns.size();
            new_columns.emplace_back(columns[index]);
        }
        ordered = ordered && positions[index] == index;
    }
    const auto width = new_columns.empty() ? s.columns_.size() : new_columns.size();
    if (width == 0 && (row_count != 1 || !s.rows_.empty())) {
        throw std::invalid_argument("bulk default-only inserts require at least one explicit column");
    }
    const bool needs_default = width > columns.size() || (!s.rows_.empty() && width > s.columns_.size());
    if (ordered && !needs_default) {
        s.rows_.append(std::move(nodes), row_count);
    } else {
        const auto default_node = needs_default ? default_value().node_ : no_db_node;
        auto rows = s.rows_.append_filled({.count_ = row_count, .width_ = width, .default_node_ = default_node});
        for (std::size_t row = 0; row < row_count; ++row) {
            for (std::size_t column = 0; column < columns.size(); ++column) {
                rows[row * width + positions[column]] = nodes[row * columns.size() + column];
            }
        }
    }
    if (!new_columns.empty()) {
        s.columns_.swap(new_columns);
    }
}
void db_query::do_insert_from(const db_query& query) {
    do_insert_from(query.clone());
}
void db_query::do_insert_from(db_query&& query) {
    if (storage().kind_ != db_query_kind::insert || !storage().rows_.empty()) {
        throw std::invalid_argument("INSERT SELECT requires an INSERT target without VALUES");
    }
    query.require_select_query();
    auto& s = storage();
    const auto index = s.queries_.size();
    detail::reserve_db_append(s.queries_, 1);
    s.queries_.push_back(adopt(std::move(query)));
    s.insert_query_ = index;
}
db_query& db_query::on_conflict(const db_conflict_options& conflict) & {
    auto& s = storage();
    if (s.kind_ != db_query_kind::insert) {
        throw std::invalid_argument("ON CONFLICT requires an INSERT");
    }
    detail::db_stored_conflict owned;
    owned.columns_.reserve(conflict.conflict_target_.size());
    for (const auto& name : conflict.conflict_target_) {
        detail::require_name(name);
        owned.columns_.emplace_back(name);
    }
    if (!conflict.constraint_.empty()) {
        detail::require_name(conflict.constraint_);
        owned.constraint_ = conflict.constraint_;
    }
    owned.do_nothing_ = conflict.do_nothing_;
    owned.any_unique_key_ = conflict.any_unique_key_;
    if (!conflict.index_predicate_.empty()) {
        owned.index_predicate_ = require_expression(conflict.index_predicate_.expression(*this));
    }
    const auto add_assignment = [&owned](std::string_view column, std::size_t expression) {
        detail::require_name(column);
        if (std::ranges::any_of(owned.assignments_, [&](const auto& existing) {
            return std::string_view(existing.column_) == column;
        })) {
            throw std::invalid_argument("duplicate conflict update column");
        }
        owned.assignments_.emplace_back(column, expression);
    };
    owned.assignments_.reserve(conflict.update_columns_.size() + conflict.update_set_.size());
    for (const auto& column : conflict.update_columns_) {
        add_assignment(column, excluded(column).node_);
    }
    for (const auto& assignment : conflict.update_set_) {
        add_assignment(assignment.column_, bind(assignment.value_));
    }
    std::size_t update_where = no_db_node;
    if (conflict.skip_update_if_no_values_changed_) {
        if (owned.assignments_.empty()) {
            throw std::invalid_argument("skipping unchanged conflict rows requires update assignments");
        }
        const std::string_view qualifier = s.target_alias_.empty() ? s.target_ : s.target_alias_;
        for (const auto& assignment : owned.assignments_) {
            const auto changed = binary(column(assignment.column_, qualifier), detail::db_binary_op::is_distinct_from, db_expression(&s, assignment.expression_));
            update_where = update_where == no_db_node ? changed.node_ : binary(db_expression(&s, update_where), detail::db_binary_op::or_, changed).node_;
        }
    }
    if (!conflict.update_where_.empty()) {
        const auto condition = require_expression(conflict.update_where_.expression(*this));
        update_where = update_where == no_db_node ? condition : binary(db_expression(&s, update_where), detail::db_binary_op::and_, db_expression(&s, condition)).node_;
    }
    owned.update_where_ = update_where;
    s.conflict_ = std::move(owned);
    return *this;
}
void db_query::do_update(std::string_view table_value, std::string_view alias) {
    detail::require_name(table_value, true);
    if (!alias.empty()) {
        detail::require_unqualified_name(alias);
    }
    auto& s = storage();
    detail::require_statement_kind_change(s, db_query_kind::update);
    s.kind_ = db_query_kind::update;
    s.target_ = table_value;
    s.target_alias_ = alias;
}
void db_query::do_set(std::string_view column, const db_expr& value) {
    detail::require_name(column);
    const auto expression = bind(value);
    auto& s = storage();
    if (s.kind_ != db_query_kind::update) {
        throw std::invalid_argument("SET requires an UPDATE");
    }
    for (auto& existing : s.assignments_) {
        if (existing.column_ == column) {
            existing.expression_ = expression;
            return;
        }
    }
    s.assignments_.emplace_back(column, expression);
}
void db_query::do_set(const db_assignment& assignment) {
    do_set(assignment.column_, assignment.value_);
}
void db_query::do_set(std::span<const db_assignment> assignments) {
    if (assignments.size() == 1) {
        do_set(assignments.front());
        return;
    }
    auto& s = storage();
    if (s.kind_ != db_query_kind::update) {
        throw std::invalid_argument("SET requires an UPDATE");
    }
    std::vector<detail::db_stored_assignment> prepared;
    prepared.reserve(assignments.size());
    detail::node_index_map positions(assignments.size());
    const auto previous_count = s.assignments_.size();
    std::size_t added = 0;
    for (const auto& assignment : assignments) {
        const auto column = assignment.column_.view();
        detail::require_name(column);
        const auto expression = bind(assignment.value_);
        const auto previous = std::ranges::find(prepared, column, &detail::db_stored_assignment::column_);
        if (previous != prepared.end()) {
            previous->expression_ = expression;
            continue;
        }
        const auto existing = std::ranges::find(s.assignments_, column, &detail::db_stored_assignment::column_);
        if (existing != s.assignments_.end()) {
            positions[prepared.size()] = static_cast<std::size_t>(existing - s.assignments_.begin());
        } else {
            if (added == s.assignments_.max_size() - previous_count) {
                throw std::length_error("UPDATE has too many assignments");
            }
            positions[prepared.size()] = previous_count + added++;
        }
        prepared.emplace_back(column, expression);
    }
    s.assignments_.reserve(previous_count + added);
    for (std::size_t index = 0; index < prepared.size(); ++index) {
        if (positions[index] < previous_count) {
            s.assignments_[positions[index]].expression_ = prepared[index].expression_;
        } else {
            s.assignments_.push_back(std::move(prepared[index]));
        }
    }
}
void db_query::do_update_from(std::string_view table_value, std::string_view alias) {
    if (storage().kind_ != db_query_kind::update) {
        throw std::invalid_argument("UPDATE FROM requires an UPDATE");
    }
    do_from(table_value, alias);
}
void db_query::do_update_from(const db_query& query, std::string_view alias) {
    if (storage().kind_ != db_query_kind::update) {
        throw std::invalid_argument("UPDATE FROM requires an UPDATE");
    }
    do_from(query, alias, {});
}
void db_query::do_delete_from(std::string_view table_value, std::string_view alias) {
    detail::require_name(table_value, true);
    if (!alias.empty()) {
        detail::require_unqualified_name(alias);
    }
    auto& s = storage();
    detail::require_statement_kind_change(s, db_query_kind::delete_);
    s.kind_ = db_query_kind::delete_;
    s.target_ = table_value;
    s.target_alias_ = alias;
}
void db_query::do_delete_using(std::string_view table_value, std::string_view alias) {
    if (storage().kind_ != db_query_kind::delete_) {
        throw std::invalid_argument("DELETE USING requires a DELETE");
    }
    do_from(table_value, alias);
}
void db_query::do_delete_using(const db_query& query, std::string_view alias) {
    if (storage().kind_ != db_query_kind::delete_) {
        throw std::invalid_argument("DELETE USING requires a DELETE");
    }
    do_from(query, alias, {});
}
void db_query::do_lock(const detail::db_lock_spec& options) {
    if (options.nowait_ && options.skip_locked_) {
        throw std::invalid_argument("NOWAIT and SKIP LOCKED are mutually exclusive");
    }
    for (const auto& table : options.tables_) {
        detail::require_unqualified_name(table);
    }
    detail::db_stored_lock lock_value(options);
    storage().lock_.emplace(std::move(lock_value));
}
void db_query::do_clear_lock() {
    storage().lock_.reset();
}
void db_query::do_with(std::string_view name, const db_query& query, const detail::db_cte_spec& options) {
    detail::append_cte(storage(), name, options.recursive_, options.materialization_, options.columns_.view(), [&query] {
        return query.clone();
    });
}
void db_query::do_with(std::string_view name, db_query&& query, const detail::db_cte_spec& options) {
    detail::append_cte(storage(), name, options.recursive_, options.materialization_, options.columns_.view(), [this, &query] {
        return adopt(std::move(query));
    });
}
void db_query::with_columns(std::string_view name, const db_query& query, detail::db_cte_materialization materialization, std::span<const std::string> columns) {
    detail::append_cte(storage(), name, false, materialization, columns, [&query] {
        return query.clone();
    });
}
void db_query::do_combine(detail::db_set_op operation, const db_query& query) {
    do_combine(operation, query.clone());
}
void db_query::do_combine(detail::db_set_op operation, db_query&& query) {
    auto& s = storage();
    if ((s.kind_ != db_query_kind::select && s.kind_ != db_query_kind::values) || (query.storage().kind_ != db_query_kind::select && query.storage().kind_ != db_query_kind::values)) {
        throw std::invalid_argument("set operations require SELECT or VALUES queries");
    }
    const auto index = s.queries_.size();
    detail::reserve_db_append(s.queries_, 1);
    detail::reserve_db_append(s.set_operations_, 1);
    s.queries_.push_back(adopt(std::move(query)));
    s.set_operations_.push_back({operation, index});
}
db_statement& db_statement::operator=(db_statement&& other) noexcept {
    if (this != &other) {
        sql_ = std::move(other.sql_);
        params_ = std::move(other.params_);
        returns_rows_ = std::exchange(other.returns_rows_, false);
        other.sql_.clear();
        other.params_.clear();
    }
    return *this;
}

}  // namespace ruvia
