#include "ruvia/db_expr.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <memory>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "ruvia/db_query.h"
#include "sql/query/db_query_internal.h"

namespace ruvia {
namespace detail {
namespace {

// The caller's table names the FROM item an owned expression is imported
// for; the table stored with the expression stands in only when the caller
// names none. Qualifiers of any other table stay untouched, as for columns.
[[nodiscard]] std::string_view import_source_qualifier(std::string_view stored_table, std::string_view caller_table) noexcept {
    return caller_table.empty() ? stored_table : caller_table;
}

[[nodiscard]] std::size_t push_tree_node(db_expr_tree& tree, db_query_node node) {
    return expression_nodes::push(tree.nodes_, node);
}

[[nodiscard]] std::size_t push_tree_value(db_expr_tree& tree, db_value&& value) {
    return push_tree_node(tree, expression_nodes(tree).value(std::move(value)));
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
            qualified_expression_importer importer{*tree_, target_storage, source_qualifier, target_qualifier};
            return db_expression(&target_storage, importer.import(tree_->root_));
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
            qualified_expression_importer importer{*borrowed_.owner_, target, {}, {}, aliased_};
            return importer.import(borrowed_.node_);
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
            const auto query_offset = target.queries_.size();
            (void)to_db_u32(node_offset + tree_->nodes_.size());

            reserve_db_append(target.queries_, tree_->queries_.size());
            for (const auto& query : tree_->queries_) {
                target.queries_.push_back(query.clone());
            }
            reserve_db_append(target.values_, tree_->values_.size());
            const auto list_offset = copy_db_span(target.node_lists_, tree_->node_lists_).offset_;
            const auto named_offset = copy_db_span(target.named_args_, tree_->named_args_).offset_;
            const auto order_offset = copy_db_span(target.orders_, tree_->orders_).offset_;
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
                copy = relocate_db_node_payloads(*tree_, copy, target);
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
    qualified_expression_importer importer{*expression.owner_, *tree, {}, {}, aliased};
    tree->root_ = importer.import(expression.node_);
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
            tree->root_ = push_tree_node(*tree, expression_nodes(*tree).value(std::move(value)));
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
        const auto span = claim_db_span(tree->named_args_, named.size());
        for (std::size_t i = 0; i < named.size(); ++i) {
            const auto& arg = named[i];
            require_name(arg.name_);
            const auto previous = arena_named_args(*tree, span).first(i);
            if (std::ranges::any_of(previous, [&](const auto& existing) {
                return std::string_view(existing.name_) == arg.name_;
            })) {
                throw std::invalid_argument("duplicate named database function argument");
            }
            const auto child = arg.value_.owned().append_to_tree(*tree);
            auto& slot = tree->named_args_[span.offset_ + i];
            slot.name_ = arg.name_;
            slot.expression_ = child;
        }
        node.set_named_span(span);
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
    tree->root_ = push_tree_node(*tree, expression_nodes::operands(kind, left_idx, right_idx));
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
    tree->root_ = push_tree_node(*tree, expression_nodes::extract(part, op_idx));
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
    tree->root_ = push_tree_node(*tree, expression_nodes::unary(op, op_idx));
    return from_tree(std::move(tree));
}

db_owned_expression db_owned_expression::make_unary(db_unary_operator op, db_owned_expression&& operand) {
    if (operand.kind_ == leaf_kind::tree && operand.tree_ != nullptr) {
        const auto op_idx = operand.tree_->root_;
        operand.tree_->root_ = push_tree_node(*operand.tree_, expression_nodes::unary(op, op_idx));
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
    tree->root_ = push_tree_node(*tree, expression_nodes::operands(kind, op_idx));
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
    const auto sub_idx = push_tree_node(*tree, expression_nodes::subquery(db_node_kind::subquery, query_idx));
    tree->root_ = push_tree_node(*tree, expression_nodes(*tree).binary(left_idx, op, sub_idx));
    return from_tree(std::move(tree));
}

db_owned_expression db_owned_expression::make_query_node(db_node_kind kind, const db_query& subquery) {
    subquery.require_select_query();
    auto tree = allocate_tree();
    const auto query_idx = tree->queries_.size();
    tree->queries_.push_back(subquery.clone());
    tree->root_ = push_tree_node(*tree, expression_nodes::subquery(kind, query_idx));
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

}  // namespace ruvia
