#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "ruvia/db_executor.h"
#include "ruvia/db_query.h"

namespace ruvia::detail {

[[nodiscard]] inline db_value clone_db_value(const db_value& value) {
    return db_value_access::own(db_value(value));
}

[[nodiscard]] inline std::vector<db_value> clone_db_values(std::span<const db_value> values) {
    std::vector<db_value> output;
    output.reserve(values.size());
    for (const auto& value : values) {
        output.push_back(clone_db_value(value));
    }
    return output;
}

constexpr std::size_t no_db_node = (std::numeric_limits<std::size_t>::max)();
constexpr std::uint32_t no_db_u32 = (std::numeric_limits<std::uint32_t>::max)();

[[nodiscard]] inline std::uint32_t to_db_u32(std::size_t index) {
    if (index == no_db_node) {
        return no_db_u32;
    }
    if (index >= static_cast<std::size_t>(no_db_u32)) {
        throw std::length_error("database query AST exceeds 32-bit index capacity");
    }
    return static_cast<std::uint32_t>(index);
}

[[nodiscard]] constexpr std::size_t from_db_u32(std::uint32_t index) noexcept {
    return index == no_db_u32 ? no_db_node : static_cast<std::size_t>(index);
}

template <class vector_type>
void reserve_db_append(vector_type& values, std::size_t extra) {
    if (values.capacity() - values.size() >= extra) {
        return;
    }
    if (extra > values.max_size() - values.size()) {
        throw std::length_error("database query storage exceeds its maximum size");
    }
    const auto doubled = values.capacity() > values.max_size() / 2 ? values.max_size() : values.capacity() * 2;
    values.reserve((std::max)(values.size() + extra, doubled));
}

struct db_index_span final {
    std::uint32_t offset_{0};
    std::uint32_t size_{0};

    [[nodiscard]] constexpr bool empty() const noexcept {
        return size_ == 0;
    }
};

enum class db_node_kind : std::uint8_t {
    sql,
    column,
    star,
    value,
    default_,
    excluded,
    function,
    coalesce,
    null_if,
    greatest,
    least,
    binary,
    unary,
    between,
    tuple,
    list,
    array,
    any,
    all,
    cast,
    alias,
    case_value,
    exists,
    subquery,
    aggregate,
    filter,
    window,
    within_group,
    extract,
    subscript,
    collate,
    at_time_zone,
};
enum class db_query_kind : std::uint8_t { select,
    values,
    insert,
    update,
    delete_ };
enum class db_source_kind : std::uint8_t { table,
    query,
    function };

struct db_stored_type final {
    db_stored_type() = default;
    db_stored_type(const db_type_definition& source_value) :
        data_type_(source_value.data_type_),
        custom_name_(source_value.custom_name_),
        length_(source_value.length_),
        precision_(source_value.precision_),
        scale_(source_value.scale_),
        array_(source_value.array_) {}
    db_data_type data_type_{db_data_type::inferred};
    std::string custom_name_;
    std::size_t length_{0};
    unsigned precision_{0};
    unsigned scale_{0};
    bool array_{false};
};
struct db_stored_order final {
    std::size_t expression_{no_db_node};
    order_direction direction_{order_direction::asc};
    db_nulls_order nulls_{db_nulls_order::default_};
};
struct db_stored_named_argument final {
    db_stored_named_argument(std::string_view name, std::size_t expression) :
        name_(name),
        expression_(expression) {}
    db_stored_named_argument(std::string name, std::size_t expression) noexcept :
        name_(std::move(name)),
        expression_(expression) {}
    std::string name_;
    std::size_t expression_;
};

// Fixed 32-byte POD AST descriptor referencing side tables on its owning arena.
// `aux_` carries the mutually exclusive secondary scalar slot:
//   - right node: binary, filter, subscript, at_time_zone
//   - qualifier text: column, star
//   - value slot: value
//   - subquery slot: exists, subquery
//   - cast type slot: cast
//   - window frame slot: window
// `aux_span_` carries the mutually exclusive secondary span:
//   - named_args_: sql, function
//   - orders_: aggregate, window, within_group
struct db_query_node final {
    constexpr explicit db_query_node(db_node_kind kind = db_node_kind::default_) noexcept :
        kind_(kind) {}

    db_node_kind kind_{db_node_kind::default_};
    std::uint8_t op_{0};
    bool flag_{false};
    bool explicit_alias_{false};
    std::uint32_t left_{no_db_u32};
    std::uint32_t aux_{no_db_u32};
    std::uint32_t text_{no_db_u32};
    db_index_span args_{};
    db_index_span aux_span_{};

    [[nodiscard]] static constexpr bool kind_has_right_node(db_node_kind kind) noexcept {
        return kind == db_node_kind::binary || kind == db_node_kind::filter || kind == db_node_kind::subscript || kind == db_node_kind::at_time_zone;
    }
    [[nodiscard]] static constexpr bool kind_has_qualifier(db_node_kind kind) noexcept {
        return kind == db_node_kind::column || kind == db_node_kind::star;
    }
    [[nodiscard]] static constexpr bool kind_has_query(db_node_kind kind) noexcept {
        return kind == db_node_kind::exists || kind == db_node_kind::subquery;
    }
    [[nodiscard]] static constexpr bool kind_has_named_args(db_node_kind kind) noexcept {
        return kind == db_node_kind::sql || kind == db_node_kind::function;
    }
    [[nodiscard]] static constexpr bool kind_has_orders(db_node_kind kind) noexcept {
        return kind == db_node_kind::aggregate || kind == db_node_kind::window || kind == db_node_kind::within_group;
    }

    [[nodiscard]] constexpr db_binary_op binary_op() const noexcept {
        return static_cast<db_binary_op>(op_);
    }
    constexpr void set_binary_op(db_binary_op op) noexcept {
        op_ = static_cast<std::uint8_t>(op);
    }
    [[nodiscard]] constexpr db_unary_operator unary_op() const noexcept {
        return static_cast<db_unary_operator>(op_);
    }
    constexpr void set_unary_op(db_unary_operator op) noexcept {
        op_ = static_cast<std::uint8_t>(op);
    }
    [[nodiscard]] constexpr db_extract_part extract_part() const noexcept {
        return static_cast<db_extract_part>(op_);
    }
    constexpr void set_extract_part(db_extract_part part) noexcept {
        op_ = static_cast<std::uint8_t>(part);
    }

    [[nodiscard]] constexpr std::size_t left_node() const noexcept {
        return from_db_u32(left_);
    }
    void set_left_node(std::size_t index) {
        left_ = to_db_u32(index);
    }

    [[nodiscard]] constexpr std::size_t right_node() const noexcept {
        return kind_has_right_node(kind_) ? from_db_u32(aux_) : no_db_node;
    }
    void set_right_node(std::size_t index) {
        aux_ = to_db_u32(index);
    }

    [[nodiscard]] constexpr std::uint32_t qualifier_index() const noexcept {
        return kind_has_qualifier(kind_) ? aux_ : no_db_u32;
    }
    constexpr void set_qualifier_index(std::uint32_t index) noexcept {
        aux_ = index;
    }

    [[nodiscard]] constexpr std::size_t value_index() const noexcept {
        return kind_ == db_node_kind::value ? from_db_u32(aux_) : no_db_node;
    }
    void set_value_index(std::size_t index) {
        aux_ = to_db_u32(index);
    }

    [[nodiscard]] constexpr std::size_t query_index() const noexcept {
        return kind_has_query(kind_) ? from_db_u32(aux_) : no_db_node;
    }
    void set_query_index(std::size_t index) {
        aux_ = to_db_u32(index);
    }

    [[nodiscard]] constexpr std::size_t type_index() const noexcept {
        return kind_ == db_node_kind::cast ? from_db_u32(aux_) : no_db_node;
    }
    void set_type_index(std::size_t index) {
        aux_ = to_db_u32(index);
    }

    [[nodiscard]] constexpr std::size_t frame_index() const noexcept {
        return kind_ == db_node_kind::window ? from_db_u32(aux_) : no_db_node;
    }
    void set_frame_index(std::size_t index) {
        aux_ = to_db_u32(index);
    }

    [[nodiscard]] constexpr db_index_span named_span() const noexcept {
        return kind_has_named_args(kind_) ? aux_span_ : db_index_span{};
    }
    constexpr void set_named_span(db_index_span span) noexcept {
        aux_span_ = span;
    }

    [[nodiscard]] constexpr db_index_span orders_span() const noexcept {
        return kind_has_orders(kind_) ? aux_span_ : db_index_span{};
    }
    constexpr void set_orders_span(db_index_span span) noexcept {
        aux_span_ = span;
    }
};
static_assert(sizeof(db_query_node) == 32);
static_assert(std::is_trivially_copyable_v<db_query_node>);

// AND and OR are associative, so a left-deep chain of one of them (as built
// by and_where/or_where or `p = std::move(p) && q`) is a single nesting level
// for import and compilation. True when `child` continues `parent`'s chain.
[[nodiscard]] inline bool continues_logical_chain(const std::vector<db_query_node>& nodes, const db_query_node& parent, std::size_t child) noexcept {
    if (parent.kind_ != db_node_kind::binary || child == no_db_node || (parent.binary_op() != db_binary_op::and_ && parent.binary_op() != db_binary_op::or_)) {
        return false;
    }
    const auto& node = nodes[child];
    return node.kind_ == db_node_kind::binary && node.binary_op() == parent.binary_op();
}

template <class arena_type>
[[nodiscard]] std::string_view arena_text(const arena_type& arena, std::uint32_t index) noexcept {
    return index == no_db_u32 ? std::string_view{} : std::string_view(arena.texts_[index]);
}

template <class arena_type>
[[nodiscard]] std::uint32_t push_arena_text(arena_type& arena, std::string_view value) {
    if (value.empty()) {
        return no_db_u32;
    }
    const auto count = arena.texts_.size();
    for (std::size_t offset = 0; offset < 8U && offset < count; ++offset) {
        const auto index = count - 1U - offset;
        if (arena.texts_[index] == value) {
            return to_db_u32(index);
        }
    }
    std::string owned(value);
    const auto index = to_db_u32(arena.texts_.size());
    reserve_db_append(arena.texts_, 1);
    arena.texts_.push_back(std::move(owned));
    return index;
}

template <class arena_type>
[[nodiscard]] std::size_t push_arena_value(arena_type& arena, db_value&& value) {
    const auto index = arena.values_.size();
    (void)to_db_u32(index);
    reserve_db_append(arena.values_, 1);
    arena.values_.push_back(std::move(value));
    return index;
}

template <class arena_type>
[[nodiscard]] db_index_span push_arena_node_list(arena_type& arena, std::span<const std::size_t> items) {
    if (items.empty()) {
        return {};
    }
    const auto offset = to_db_u32(arena.node_lists_.size());
    const auto size = to_db_u32(items.size());
    reserve_db_append(arena.node_lists_, items.size());
    arena.node_lists_.insert(arena.node_lists_.end(), items.begin(), items.end());
    return {offset, size};
}

template <class arena_type>
[[nodiscard]] std::span<const std::size_t> arena_node_list(const arena_type& arena, db_index_span span) noexcept {
    return span.empty() ? std::span<const std::size_t>{} : std::span<const std::size_t>(arena.node_lists_.data() + span.offset_, span.size_);
}

template <class arena_type>
[[nodiscard]] db_index_span push_arena_named_args(arena_type& arena, std::span<db_stored_named_argument> items) {
    if (items.empty()) {
        return {};
    }
    const auto offset = to_db_u32(arena.named_args_.size());
    const auto size = to_db_u32(items.size());
    reserve_db_append(arena.named_args_, items.size());
    for (auto& item : items) {
        arena.named_args_.push_back(std::move(item));
    }
    return {offset, size};
}

template <class arena_type>
[[nodiscard]] std::span<const db_stored_named_argument> arena_named_args(const arena_type& arena, db_index_span span) noexcept {
    return span.empty() ? std::span<const db_stored_named_argument>{} : std::span<const db_stored_named_argument>(arena.named_args_.data() + span.offset_, span.size_);
}

template <class arena_type>
[[nodiscard]] db_index_span push_arena_orders(arena_type& arena, std::span<const db_stored_order> items) {
    if (items.empty()) {
        return {};
    }
    const auto offset = to_db_u32(arena.orders_.size());
    const auto size = to_db_u32(items.size());
    reserve_db_append(arena.orders_, items.size());
    arena.orders_.insert(arena.orders_.end(), items.begin(), items.end());
    return {offset, size};
}

template <class arena_type>
[[nodiscard]] std::span<const db_stored_order> arena_orders(const arena_type& arena, db_index_span span) noexcept {
    return span.empty() ? std::span<const db_stored_order>{} : std::span<const db_stored_order>(arena.orders_.data() + span.offset_, span.size_);
}

template <class arena_type>
[[nodiscard]] std::size_t push_arena_type(arena_type& arena, db_stored_type&& type) {
    const auto index = arena.types_.size();
    (void)to_db_u32(index);
    reserve_db_append(arena.types_, 1);
    arena.types_.push_back(std::move(type));
    return index;
}

template <class arena_type>
[[nodiscard]] std::size_t push_arena_window_frame(arena_type& arena, const db_window_frame_spec& frame) {
    const auto index = arena.window_frames_.size();
    (void)to_db_u32(index);
    reserve_db_append(arena.window_frames_, 1);
    arena.window_frames_.push_back(frame);
    return index;
}

enum class db_left_edge_visit : std::uint8_t {
    include_left,
    exclude_left,
};

// Authoritative definition of one AST node's child expression edges and nested
// subquery scope edge, shared by both read-only (`relocate == false`) and
// relocating (`relocate == true`) traversals. Indexes side tables by integer
// offset after callback return so recursive arena growth never invalidates
// references; `exclude_left` lets associative AND/OR left spines iterate flatly.
template <bool relocate, class arena_type, class node_type, class on_node_type, class on_query_type>
bool traverse_db_node_edges(
    arena_type& arena,
    node_type& node,
    db_left_edge_visit left_mode,
    on_node_type&& on_node,
    on_query_type&& on_query) {
    if (left_mode == db_left_edge_visit::include_left && node.left_node() != no_db_node) {
        if constexpr (relocate) {
            node.set_left_node(on_node(node.left_node()));
        } else if (on_node(node.left_node())) {
            return true;
        }
    }
    if (node.right_node() != no_db_node) {
        if constexpr (relocate) {
            node.set_right_node(on_node(node.right_node()));
        } else if (on_node(node.right_node())) {
            return true;
        }
    }
    const auto args = node.args_;
    for (std::uint32_t i = 0; i < args.size_; ++i) {
        const auto current = arena.node_lists_[args.offset_ + i];
        if constexpr (relocate) {
            const auto next = on_node(current);
            arena.node_lists_[args.offset_ + i] = next;
        } else if (on_node(current)) {
            return true;
        }
    }
    const auto named = node.named_span();
    for (std::uint32_t i = 0; i < named.size_; ++i) {
        const auto current = arena.named_args_[named.offset_ + i].expression_;
        if constexpr (relocate) {
            const auto next = on_node(current);
            arena.named_args_[named.offset_ + i].expression_ = next;
        } else if (on_node(current)) {
            return true;
        }
    }
    const auto orders = node.orders_span();
    for (std::uint32_t i = 0; i < orders.size_; ++i) {
        const auto current = arena.orders_[orders.offset_ + i].expression_;
        if constexpr (relocate) {
            const auto next = on_node(current);
            arena.orders_[orders.offset_ + i].expression_ = next;
        } else if (on_node(current)) {
            return true;
        }
    }
    if (node.query_index() != no_db_node) {
        if constexpr (relocate) {
            node.set_query_index(on_query(node.query_index()));
        } else if (on_query(node.query_index())) {
            return true;
        }
    }
    return false;
}

template <class arena_type, class visit_node_type, class visit_query_type>
[[nodiscard]] bool any_db_node_edge(
    const arena_type& arena,
    const db_query_node& node,
    db_left_edge_visit left_mode,
    visit_node_type&& visit_node,
    visit_query_type&& visit_query) {
    return traverse_db_node_edges<false>(arena, node, left_mode, std::forward<visit_node_type>(visit_node), std::forward<visit_query_type>(visit_query));
}

template <class arena_type, class visit_node_type, class visit_query_type>
void for_each_db_node_edge(
    const arena_type& arena,
    const db_query_node& node,
    db_left_edge_visit left_mode,
    visit_node_type&& visit_node,
    visit_query_type&& visit_query) {
    (void)any_db_node_edge(
        arena,
        node,
        left_mode,
        [&](std::size_t child) {
        visit_node(child);
        return false;
    },
        [&](std::size_t query) {
        visit_query(query);
        return false;
    });
}

template <class arena_type, class map_node_type, class map_query_type>
void relocate_db_node_edges_in_place(
    arena_type& arena,
    db_query_node& node,
    db_left_edge_visit left_mode,
    map_node_type&& map_node,
    map_query_type&& map_query) {
    (void)traverse_db_node_edges<true>(arena, node, left_mode, std::forward<map_node_type>(map_node), std::forward<map_query_type>(map_query));
}

// Claims contiguous span slices for `node` in `target_arena` before recursing
// through `relocate_db_node_edges_in_place`, so nested child imports never
// interleave with `node`'s own spans and self-imports (`&source == &target`)
// never read invalidated buffers.
template <class source_arena_type, class target_arena_type, class map_node_type, class map_query_type>
[[nodiscard]] db_query_node relocate_db_node_edges(
    const source_arena_type& source_arena,
    db_query_node node,
    target_arena_type& target_arena,
    std::size_t pre_mapped_left,
    map_node_type&& map_node,
    map_query_type&& map_query) {
    if (!node.args_.empty()) {
        const auto src = node.args_;
        const auto offset = to_db_u32(target_arena.node_lists_.size());
        reserve_db_append(target_arena.node_lists_, src.size_);
        for (std::uint32_t i = 0; i < src.size_; ++i) {
            const auto item = source_arena.node_lists_[src.offset_ + i];
            target_arena.node_lists_.push_back(item);
        }
        node.args_ = {offset, src.size_};
    }
    const auto src_named = node.named_span();
    if (!src_named.empty()) {
        const auto offset = to_db_u32(target_arena.named_args_.size());
        reserve_db_append(target_arena.named_args_, src_named.size_);
        for (std::uint32_t i = 0; i < src_named.size_; ++i) {
            std::string arg_name = source_arena.named_args_[src_named.offset_ + i].name_;
            const auto expr_id = source_arena.named_args_[src_named.offset_ + i].expression_;
            target_arena.named_args_.emplace_back(std::move(arg_name), expr_id);
        }
        node.set_named_span({offset, src_named.size_});
    }
    const auto src_orders = node.orders_span();
    if (!src_orders.empty()) {
        const auto offset = to_db_u32(target_arena.orders_.size());
        reserve_db_append(target_arena.orders_, src_orders.size_);
        for (std::uint32_t i = 0; i < src_orders.size_; ++i) {
            const auto term = source_arena.orders_[src_orders.offset_ + i];
            target_arena.orders_.push_back(term);
        }
        node.set_orders_span({offset, src_orders.size_});
    }
    const auto left_mode = pre_mapped_left == no_db_node ? db_left_edge_visit::include_left : db_left_edge_visit::exclude_left;
    if (pre_mapped_left != no_db_node) {
        node.set_left_node(pre_mapped_left);
    }
    relocate_db_node_edges_in_place(target_arena, node, left_mode, std::forward<map_node_type>(map_node), std::forward<map_query_type>(map_query));
    return node;
}

// Relocates non-edge side-table payloads of `node` from `source_arena` into
// `target_arena`. Each value node receives its own slot in `values_` so bound
// parameter numbering stays 1-to-1 with value nodes even on self-import.
template <class source_arena_type, class target_arena_type>
[[nodiscard]] db_query_node relocate_db_node_payloads(
    const source_arena_type& source_arena,
    db_query_node node,
    target_arena_type& target_arena,
    bool share_immutable_payloads) {
    if (!share_immutable_payloads && node.text_ != no_db_u32) {
        node.text_ = push_arena_text(target_arena, arena_text(source_arena, node.text_));
    }
    if (!share_immutable_payloads && node.qualifier_index() != no_db_u32) {
        node.set_qualifier_index(push_arena_text(target_arena, arena_text(source_arena, node.qualifier_index())));
    }
    if (node.value_index() != no_db_node) {
        auto cloned = clone_db_value(source_arena.values_[node.value_index()]);
        node.set_value_index(push_arena_value(target_arena, std::move(cloned)));
    }
    if (!share_immutable_payloads && node.type_index() != no_db_node) {
        db_stored_type copied_type(source_arena.types_[node.type_index()]);
        node.set_type_index(push_arena_type(target_arena, std::move(copied_type)));
    }
    if (!share_immutable_payloads && node.frame_index() != no_db_node) {
        const auto copied_frame = source_arena.window_frames_[node.frame_index()];
        node.set_frame_index(push_arena_window_frame(target_arena, copied_frame));
    }
    return node;
}

struct db_stored_source_column final {
    explicit db_stored_source_column(std::string_view name) :
        name_(name) {}
    explicit db_stored_source_column(const db_source_column_spec& source_value) :
        name_(source_value.name_),
        type_(source_value.type_) {}
    std::string name_;
    db_stored_type type_;
};
struct db_query_source final {
    db_source_kind kind_{db_source_kind::table};
    std::string name_;
    std::string alias_;
    std::size_t expression_{no_db_node};
    std::size_t query_{no_db_node};
    bool lateral_{false};
    bool ordinality_{false};
    std::vector<db_stored_source_column> columns_;
};
// Whether a FROM item binds `name`: its alias when present, otherwise its
// table name or, for a schema-qualified table, any dot-aligned suffix of it.
[[nodiscard]] inline bool source_binds_name(const db_query_source& source_value, std::string_view name) noexcept {
    if (!source_value.alias_.empty()) {
        return source_value.alias_ == name;
    }
    const std::string_view table = source_value.name_;
    return table == name || (table.size() > name.size() && table.ends_with(name) && table[table.size() - name.size() - 1] == '.');
}
struct db_stored_join final {
    db_stored_join(db_join_kind type, db_query_source source_value, std::size_t on) :
        type_(type),
        source_(std::move(source_value)),
        on_(on) {}
    db_join_kind type_;
    db_query_source source_;
    std::size_t on_{no_db_node};
    std::vector<std::string> using_columns_;
};
struct db_stored_assignment final {
    db_stored_assignment(std::string_view column, std::size_t expression) :
        column_(column),
        expression_(expression) {}
    std::string column_;
    std::size_t expression_;
};
struct db_stored_cte final {
    template <class column_range>
    db_stored_cte(std::string_view name, std::size_t query, bool recursive, db_cte_materialization materialization, const column_range& columns) :
        name_(name),
        query_(query),
        recursive_(recursive),
        materialization_(materialization) {
        columns_.reserve(std::ranges::size(columns));
        for (const auto& column : columns) {
            columns_.emplace_back(std::string_view(column));
        }
    }
    std::string name_;
    std::size_t query_;
    bool recursive_{false};
    db_cte_materialization materialization_{db_cte_materialization::default_};
    std::vector<std::string> columns_;
};
struct db_stored_set_operation final {
    db_set_op operation_;
    std::size_t query_;
};
struct db_stored_conflict final {
    std::vector<std::string> columns_;
    std::string constraint_;
    std::size_t index_predicate_{no_db_node};
    std::vector<db_stored_assignment> assignments_;
    std::size_t update_where_{no_db_node};
    bool do_nothing_{false};
    bool any_unique_key_{false};
};
struct db_stored_lock final {
    explicit db_stored_lock(const db_lock_spec& source_value) :
        mode_(source_value.mode_),
        nowait_(source_value.nowait_),
        skip_locked_(source_value.skip_locked_) {
        tables_.reserve(source_value.tables_.size());
        for (const auto& table : source_value.tables_) {
            tables_.emplace_back(table);
        }
    }
    db_row_lock_mode mode_;
    bool nowait_{false};
    bool skip_locked_{false};
    std::vector<std::string> tables_;
};

// VALUES is rectangular except that positional rows may disagree in width.
// Keep the first mismatch so compilation still fails at that row, after
// checking the preceding expressions. An empty row still counts as a row.
class db_stored_rows final {
public:
    [[nodiscard]] bool empty() const noexcept {
        return count_ == 0;
    }
    [[nodiscard]] std::size_t size() const noexcept {
        return count_;
    }
    [[nodiscard]] std::size_t width() const noexcept {
        return width_;
    }
    [[nodiscard]] bool matches(std::size_t width) const noexcept {
        return empty() || (width_ == width && first_mismatch_ == no_db_node);
    }
    // Node and row views borrow this storage until its next append.
    [[nodiscard]] std::span<const std::size_t> nodes() const noexcept {
        return nodes_;
    }
    [[nodiscard]] std::span<const std::size_t> row(std::size_t index) const;
    void require_append_count(std::size_t count) const;
    void append(std::vector<std::size_t> nodes, std::size_t count);
    void remap_nodes(std::vector<std::size_t> nodes) noexcept {
        nodes_ = std::move(nodes);
    }
    struct extension final {
        std::size_t count_;
        std::size_t width_;
        std::size_t default_node_;
    };
    // Populate the mapped columns without throwing before publishing the layout.
    [[nodiscard]] std::span<std::size_t> append_filled(extension batch);

private:
    std::vector<std::size_t> nodes_;
    std::size_t count_{0};
    std::size_t width_{0};
    std::size_t first_mismatch_{no_db_node};
};

// Clause filter for deriving compacted snapshots without copying and discarding
// heavy projection, CTE, ordering, pagination or lock subtrees.
struct db_query_snapshot_options final {
    bool include_projections_{true};
    bool include_distinct_{true};
    bool include_orders_{true};
    bool include_pagination_{true};
    bool include_lock_{true};
    bool include_ctes_{true};
    bool include_cache_{true};
    // Optional resolved order expressions (in source node space) retained in
    // the snapshot's order_by_ when projections are omitted.
    std::span<const db_stored_order> replacement_orders_{};
};

class db_query_storage final {
public:
    db_query_storage() = default;
    db_query_storage(const db_query_storage& source);
    db_query_storage(const db_query_storage& source, const db_query_snapshot_options& options);

    std::vector<db_query_node> nodes_;
    std::vector<db_value> values_;
    std::vector<std::string> texts_;
    std::vector<std::size_t> node_lists_;
    std::vector<db_stored_named_argument> named_args_;
    std::vector<db_stored_order> orders_;
    std::vector<db_stored_type> types_;
    std::vector<db_window_frame_spec> window_frames_;
    std::vector<db_query> queries_;

    db_query_kind kind_{db_query_kind::select};
    std::string target_;
    std::string target_alias_;
    std::vector<std::string> columns_;
    std::vector<std::size_t> projections_;
    std::vector<std::size_t> groups_;
    std::vector<db_stored_order> order_by_;
    bool distinct_{false};
    std::vector<std::size_t> distinct_on_;
    std::vector<std::size_t> returning_;
    std::optional<db_query_source> source_{};
    std::vector<db_stored_join> joins_;
    db_stored_rows rows_;
    std::vector<db_stored_assignment> assignments_;
    std::size_t insert_query_{no_db_node};
    std::size_t predicate_{no_db_node};
    std::size_t having_{no_db_node};
    std::optional<std::uint64_t> limit_{};
    std::optional<std::uint64_t> offset_{};
    std::optional<db_stored_conflict> conflict_{};
    std::optional<db_stored_lock> lock_{};
    std::vector<db_stored_cte> ctes_;
    std::vector<db_stored_set_operation> set_operations_;

    std::optional<bool> cache_enabled_{};
    std::optional<std::chrono::milliseconds> cache_duration_{};
    std::string cache_id_;
    std::vector<std::string> cache_tags_;
    // The result shape a repository builder derived this query as; with
    // cache_id_ it names the id-keyed entry.
    db_cache_shape cache_shape_{db_cache_shape::rows};

    [[nodiscard]] bool returns_rows() const noexcept {
        return kind_ == db_query_kind::select || kind_ == db_query_kind::values || !returning_.empty();
    }
};

}  // namespace ruvia::detail
