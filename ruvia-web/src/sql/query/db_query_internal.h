#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "sql/query/db_query_storage.h"

namespace ruvia::detail {

inline void require_name(std::string_view name, bool qualified = false) {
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
inline void require_unqualified_name(std::string_view name) {
    require_name(name);
    if (name.find('.') != std::string_view::npos) {
        throw std::invalid_argument("database alias, CTE or lock name must be one unqualified identifier");
    }
}

inline void validate_db_sql_parts(std::span<const std::string_view> parts, std::size_t argument_count) {
    if (parts.size() != argument_count + 1 || (argument_count == 0 && parts.front().empty())) {
        throw std::invalid_argument("SQL expression requires one more syntax part than arguments");
    }
    for (const auto part : parts) {
        if (part.find('\0') != std::string_view::npos) {
            throw std::invalid_argument("SQL expression cannot contain NUL");
        }
    }
}

inline void require_variadic_arguments(std::size_t count, std::string_view function) {
    if (count == 0) {
        throw std::invalid_argument(std::string(function) + " requires an argument");
    }
}

struct node_index_map final {
    static constexpr std::size_t inline_capacity = 16;
    std::array<std::size_t, inline_capacity> inline_;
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
// side-table payloads. Parents follow their children, so a reverse scan
// propagates reachability without a work list, even for shared subtrees.
class reachable_query_graph final {
public:
    explicit reachable_query_graph(const db_query_storage& s, const db_query_snapshot_options& options = {});

    // The copy's index for a source index, or no_db_node if unreachable.
    [[nodiscard]] std::size_t node(std::size_t index) const noexcept {
        return index == no_db_node ? no_db_node : nodes_[index];
    }
    [[nodiscard]] std::size_t query(std::size_t index) const noexcept {
        return index == no_db_node ? no_db_node : queries_[index];
    }
    void reserve(db_ast_storage& target) const;

private:
    static constexpr std::size_t reached = 0;

    void mark_node(std::size_t index) noexcept {
        if (index != no_db_node) {
            nodes_[index] = reached;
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
    [[nodiscard]] static std::size_t number(node_index_map& map, std::size_t count) noexcept;

    node_index_map nodes_;
    node_index_map queries_;
    std::size_t node_count_{0};
    std::size_t value_count_{0};
    std::size_t argument_count_{0};
    std::size_t query_count_{0};
};

struct db_expr_tree final : db_ast_storage {
    std::string table_;
    std::size_t root_{no_db_node};
};

struct qualified_expression_importer final {
    struct qualifier_scope final {
        bool source_bound_{false};
        bool target_bound_{false};
    };

    const db_ast_storage& source_;
    db_ast_storage& target_;
    std::string_view source_qualifier_{};
    std::string_view target_qualifier_{};
    bool mark_aliased_{false};

    [[nodiscard]] std::size_t import(std::size_t root);

private:
    static void require_depth(std::size_t depth);
    static void collect_logical_spine(const std::vector<db_query_node>& nodes, std::size_t id, node_index_map& mapped, std::vector<std::size_t>& spine);
    void rewrite_subquery_node(db_query_storage& query_storage, node_visit_set& visited, qualifier_scope scope, std::size_t node, std::size_t node_depth);
    void rewrite_subquery_source(db_query_storage& query_storage, node_visit_set& visited, qualifier_scope outer_scope, qualifier_scope body_scope, const db_query_source& src, std::size_t subquery_depth);
    void rewrite_subquery(db_query_storage& query_storage, qualifier_scope outer_scope, std::size_t subquery_depth);
    [[nodiscard]] std::size_t import_node(node_index_map& mapped, std::size_t id, std::size_t depth);
    [[nodiscard]] std::size_t import_one(node_index_map& mapped, std::size_t id, std::size_t imported_left, std::size_t depth);
};

struct expression_nodes final {
    db_ast_storage& arena_;

    [[nodiscard]] static std::size_t push(std::vector<db_query_node>& nodes, db_query_node node) {
        const auto index = nodes.size();
        (void)to_db_u32(index);
        reserve_db_append(nodes, 1);
        nodes.push_back(node);
        return index;
    }

    [[nodiscard]] db_query_node value(db_value&& val) {
        db_query_node node(db_node_kind::value);
        node.set_value_index(push_arena_value(arena_, db_value_access::own(std::move(val))));
        return node;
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
        db_query_node node(kind);
        node.args_ = claim_db_span(arena_.node_lists_, std::ranges::size(args));
        auto pos = node.args_.offset_;
        for (const auto& arg : args) {
            const auto child = import_argument(arg);
            arena_.node_lists_[pos++] = to_db_u32(child);
        }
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
        db_query_node node(db_node_kind::sql);
        const auto span = claim_db_span(arena_.named_args_, args.size());
        for (std::size_t i = 0; i < args.size(); ++i) {
            const auto child = import_argument(args[i]);
            auto& slot = arena_.named_args_[span.offset_ + i];
            slot.name_ = parts[i];
            slot.expression_ = child;
        }
        node.set_named_span(span);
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
        const auto span = claim_db_span(arena_.orders_, order.size());
        for (std::size_t i = 0; i < order.size(); ++i) {
            const auto child = import_argument(order[i].expression_);
            arena_.orders_[span.offset_ + i] = {child, order[i].direction_, order[i].nulls_};
        }
        node.set_orders_span(span);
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
        node.args_ = claim_db_span(arena_.node_lists_, branches.size() * 2U);
        auto pos = node.args_.offset_;
        for (const auto& branch : branches) {
            const auto condition = import_argument(branch.when_);
            const auto result = import_argument(branch.then_);
            arena_.node_lists_[pos++] = to_db_u32(condition);
            arena_.node_lists_[pos++] = to_db_u32(result);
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

}  // namespace ruvia::detail
