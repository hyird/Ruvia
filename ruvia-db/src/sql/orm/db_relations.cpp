#include "ruvia/db_relations.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <forward_list>
#include <functional>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ruvia/decimal_text.h"
#include "sql/query/db_query_storage.h"

namespace ruvia::detail {

namespace {

struct db_graph_identity final {
    std::size_t index_{0};
    std::size_t scope_{0};
};

struct db_graph_key final {
    std::size_t owner_{0};
    std::size_t relation_{0};
    std::string_view pk_{};

    bool operator==(const db_graph_key&) const noexcept = default;
};

struct db_graph_key_hash final {
    [[nodiscard]] std::size_t operator()(const db_graph_key& key) const noexcept {
        std::size_t seed = std::hash<std::size_t>{}(key.owner_);
        seed ^= std::hash<std::size_t>{}(key.relation_) + static_cast<std::size_t>(0x9e3779b97f4a7c15ULL) + (seed << 6U) + (seed >> 2U);
        seed ^= std::hash<std::string_view>{}(key.pk_) + static_cast<std::size_t>(0x9e3779b97f4a7c15ULL) + (seed << 6U) + (seed >> 2U);
        return seed;
    }
};

struct preload_key_hash final {
    using is_transparent = void;

    [[nodiscard]] std::size_t operator()(std::string_view key) const noexcept {
        return std::hash<std::string_view>{}(key);
    }
};

// Indices, rather than pointers into result vectors, remain valid when a
// collection grows. The identity table is temporary operation storage; the
// resulting entities own their nested values without retaining this table.
class db_relation_decoder final {
public:
    explicit db_relation_decoder(const db_relation_plan& plan) :
        plan_(plan) {}

    void decode(const db_rows& rows, const db_relation_entity_ops& ops, void* result) {
        if (rows.empty()) {
            return;
        }
        resolve_columns(rows[0], ops.meta_->columns_);
        identities_.reserve(rows.size());
        const auto root_cols = std::span<const std::size_t>(columns_).subspan(0, ops.meta_->columns_.size());
        for (const auto& row : rows) {
            const auto made_key = make_key(*ops.meta_, row, 0, 0, db_relation_plan::root);
            if (!made_key) {
                throw conversion_error(conversion_error::code_type::unexpected_null, "NULL root primary key in a relation query");
            }
            auto position = identities_.find(made_key->key_);
            db_graph_identity identity;
            if (position == identities_.end()) {
                const auto index = ops.append_root_(result, row, root_cols);
                identity = {index, next_scope_++};
                store_identity(*made_key, identity);
            } else {
                identity = position->second;
            }
            decode_relations(ops.root_at_(result, identity.index_), ops, row, db_relation_plan::root, identity.scope_);
        }
    }

private:
    struct lookup_key final {
        db_graph_key key_;
        bool ephemeral_{false};
    };

    void resolve_columns(const db_row& row, std::span<const db_column_info> root_columns) {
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

    [[nodiscard]] static std::optional<std::string_view> field_key_text(const db_field& field, std::string& scratch, bool& used_scratch) {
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

    void store_identity(lookup_key lookup, db_graph_identity identity) {
        if (lookup.ephemeral_) {
            lookup.key_.pk_ = owned_keys_.emplace_front(lookup.key_.pk_);
        }
        identities_.emplace(lookup.key_, identity);
    }

    [[nodiscard]] std::optional<lookup_key> make_key(const db_entity_runtime_meta& meta, const db_row& row, std::size_t offset, std::size_t owner_value, std::size_t relation) {
        if (meta.primary_keys_.size() == 1) {
            std::optional<std::string_view> pk;
            bool used_scratch = false;
            for (std::size_t i = 0; i < meta.columns_.size(); ++i) {
                if (meta.columns_[i].primary_key_) {
                    pk = field_key_text(row[columns_[offset + i]], pk_scratch_, used_scratch);
                }
            }
            if (!pk) {
                return std::nullopt;
            }
            return lookup_key{db_graph_key{owner_value, relation, *pk}, used_scratch};
        }
        key_.clear();
        if (key_.capacity() < 64) {
            key_.reserve(64);
        }
        std::size_t nulls = 0;
        for (std::size_t i = 0; i < meta.columns_.size(); ++i) {
            if (!meta.columns_[i].primary_key_) {
                continue;
            }
            bool used_scratch = false;
            const auto value = field_key_text(row[columns_[offset + i]], pk_scratch_, used_scratch);
            if (!value) {
                ++nulls;
                continue;
            }
            append_db_number(key_, static_cast<std::uint64_t>(value->size()));
            key_.push_back(':');
            key_.append(*value);
        }
        if (nulls != 0 && nulls != meta.primary_keys_.size()) {
            throw conversion_error(conversion_error::code_type::unexpected_null, "partially NULL composite primary key in a relation query");
        }
        if (nulls != 0) {
            return std::nullopt;
        }
        return lookup_key{db_graph_key{owner_value, relation, key_}, true};
    }

    void decode_relations(void* entity, const db_relation_entity_ops& entity_ops, const db_row& row, std::size_t parent_value, std::size_t scope) {
        for (std::size_t i = 0; i < entity_ops.relations_.size(); ++i) {
            const auto node_index = plan_.find(parent_value, i);
            if (node_index == db_relation_plan::root) {
                continue;
            }
            const auto& node_value = plan_.nodes()[node_index];
            const auto& rel_ops = entity_ops.relations_[i];
            const auto& target_ops = rel_ops.target_ops_();
            const auto made_key = make_key(*target_ops.meta_, row, node_value.offset_, scope, node_index);
            const auto col_map = std::span<const std::size_t>(columns_).subspan(node_value.offset_, target_ops.meta_->columns_.size());
            if (rel_ops.is_collection_) {
                void* const collection = rel_ops.ensure_collection_(entity);
                if (!made_key) {
                    continue;
                }
                auto position = identities_.find(made_key->key_);
                db_graph_identity identity;
                if (position == identities_.end()) {
                    identity = {rel_ops.collection_size_(collection), next_scope_++};
                    rel_ops.append_collection_child_(collection, row, col_map);
                    store_identity(*made_key, identity);
                } else {
                    identity = position->second;
                }
                decode_relations(rel_ops.collection_at_(collection, identity.index_), target_ops, row, node_index, identity.scope_);
            } else {
                if (!made_key) {
                    rel_ops.set_to_one_null_(entity);
                    continue;
                }
                auto position = identities_.find(made_key->key_);
                db_graph_identity identity;
                void* child = nullptr;
                if (position == identities_.end()) {
                    identity = {0, next_scope_++};
                    child = rel_ops.emplace_to_one_child_(entity, row, col_map);
                    store_identity(*made_key, identity);
                } else {
                    identity = position->second;
                    child = rel_ops.mutable_to_one_child_(entity);
                }
                decode_relations(child, target_ops, row, node_index, identity.scope_);
            }
        }
    }

    const db_relation_plan& plan_;
    std::vector<std::size_t> columns_;
    std::forward_list<std::string> owned_keys_;
    std::unordered_map<db_graph_key, db_graph_identity, db_graph_key_hash> identities_;
    std::string key_;
    std::string pk_scratch_;
    std::size_t next_scope_{1};
};

[[nodiscard]] task<void> execute_preload_nodes_many(
    const db_statement_runner& runner,
    void* roots,
    std::size_t root_count,
    std::span<const db_preload_ops_getter> relation_ops,
    std::span<const db_preload_node> nodes,
    db_soft_delete_filter filter) {
    for (const auto& node : nodes) {
        const auto& ops = relation_ops[node.relation_]();
        if (node.children_.empty()) {
            co_await execute_preload_relation(runner, roots, root_count, {}, filter, ops, nullptr);
        } else {
            co_await ops.run_nested_(runner, roots, root_count, node.children_, filter);
        }
    }
}

}  // namespace

class db_preload_owner_index final {
public:
    explicit db_preload_owner_index(std::size_t root_count) :
        root_count_(root_count) {
        last_owner_.reserve(root_count);
        unique_owners_.reserve(root_count);
    }

    void insert(std::size_t index, const std::string& key) {
        const auto [position, inserted] = last_owner_.try_emplace(key, index);
        if (inserted) {
            unique_owners_.push_back(index);
        } else {
            if (previous_.empty()) {
                previous_.resize(root_count_, root_count_);
            }
            previous_[index] = std::exchange(position->second, index);
        }
    }

    [[nodiscard]] bool empty() const noexcept {
        return unique_owners_.empty();
    }

    [[nodiscard]] std::span<const std::size_t> unique_owners() const noexcept {
        return unique_owners_;
    }

    [[nodiscard]] std::span<const std::size_t> previous() const noexcept {
        return previous_;
    }

    [[nodiscard]] std::size_t find(std::string_view key) const noexcept {
        const auto match = last_owner_.find(key);
        return match == last_owner_.end() ? root_count_ : match->second;
    }

private:
    std::size_t root_count_;
    std::unordered_map<std::string, std::size_t, preload_key_hash, std::equal_to<>> last_owner_;
    std::vector<std::size_t> previous_;
    std::vector<std::size_t> unique_owners_;
};

class db_preload_junction_index final {
public:
    [[nodiscard]] bool record_edge(std::size_t owner_head, const std::string* pk_key, std::size_t current_target_count) {
        auto index = current_target_count;
        if (pk_key != nullptr) {
            index = by_primary_key_.try_emplace(*pk_key, index).first->second;
        }
        const bool is_new = index == current_target_count;
        if (is_new) {
            references_.push_back(0);
        }
        edges_.push_back({owner_head, index});
        ++references_[index];
        return is_new;
    }

    void clear_pk_index() noexcept {
        by_primary_key_ = {};
    }

    std::vector<db_preload_edge> edges_;
    std::vector<std::size_t> references_;

private:
    std::unordered_map<std::string, std::size_t, preload_key_hash, std::equal_to<>> by_primary_key_;
};

std::size_t db_relation_plan::find(std::size_t parent_value, std::size_t relation) const noexcept {
    for (std::size_t i = 0; i < nodes_.size(); ++i) {
        if (nodes_[i].parent_ == parent_value && nodes_[i].relation_ == relation) {
            return i;
        }
    }
    return root;
}

bool db_relation_plan::has_soft_deletable_targets() const noexcept {
    return std::ranges::any_of(nodes_, [](const node_type& node) {
        return !node.delete_date_column_.empty();
    });
}

void db_relation_plan::apply_soft_delete_filters(db_query& query) const {
    auto& joins = query.storage().joins_;
    for (const auto& node : nodes_) {
        if (node.delete_date_column_.empty()) {
            continue;
        }
        for (auto& join : joins) {
            if (join.source_.alias_ == node.alias_) {
                const auto active = query.unary(db_unary_operator::is_null, query.column(node.delete_date_column_, node.alias_));
                if (join.on_ == no_db_node) {
                    join.on_ = query.require_expression(active);
                } else {
                    join.on_ = query.require_expression(query.binary(db_expression(&query.storage(), join.on_), db_binary_op::and_, active));
                }
                break;
            }
        }
    }
}

std::pair<std::string_view, std::string_view> db_relation_plan::split_relation_path(std::string_view path, std::size_t depth) {
    if (path.empty() || depth >= max_db_query_depth) {
        throw std::invalid_argument("relation path is empty or exceeds query nesting depth");
    }
    const auto dot = path.find('.');
    const auto name = path.substr(0, dot);
    const auto rest = dot == std::string_view::npos ? std::string_view{} : path.substr(dot + 1);
    if (name.empty() || (dot != std::string_view::npos && rest.empty())) {
        throw std::invalid_argument("relation path contains an empty component");
    }
    return {name, rest};
}

void db_relation_plan::validate_add_alias(std::string_view alias) {
    if (alias.find('.') != std::string_view::npos || alias.find('\0') != std::string_view::npos) {
        throw std::invalid_argument("a relation join alias must be one identifier");
    }
}

bool db_relation_plan::has_alias_prefix(std::string_view root_alias, std::string_view head) const noexcept {
    bool alias_reading = head == root_alias;
    for (const auto& node : nodes_) {
        alias_reading |= node.alias_ == head && node.path_ != head;
    }
    return alias_reading;
}

void db_relation_plan::require_available_alias(const db_query& query, std::string_view normalized, std::string_view alias, db_join_type join, bool no_condition) const {
    if (!alias.empty() && uses_source_name(query, alias)) {
        bool same = false;
        for (const auto& node : nodes_) {
            same |= node.path_ == normalized && node.alias_ == alias && node.join_ == join && no_condition;
        }
        if (!same) {
            throw std::invalid_argument("relation join alias is already in use");
        }
    }
}

void db_relation_plan::join_relation_from_directory(
    db_query& query,
    std::string_view root_alias,
    const db_entity_relation_directory& root_directory,
    std::vector<db_joined_relation_alias>& joined_aliases,
    const db_relation_plan* hydrated,
    std::string_view relation_path,
    std::string_view alias,
    db_join_type join,
    db_expression condition) {
    if (alias.empty() || alias.find('.') != std::string_view::npos || alias.find('\0') != std::string_view::npos) {
        throw std::invalid_argument("a relation join alias must be one identifier");
    }
    auto source_alias = root_alias;
    auto relation_name = relation_path;
    if (const auto dot = relation_path.find('.'); dot != std::string_view::npos) {
        source_alias = relation_path.substr(0, dot);
        relation_name = relation_path.substr(dot + 1);
    }
    if (source_alias.empty() || relation_name.empty() || relation_name.find('.') != std::string_view::npos) {
        throw std::invalid_argument("relation join path requires a direct relation or alias.relation");
    }
    const db_entity_relation_directory* source_directory = nullptr;
    if (source_alias == root_alias) {
        source_directory = &root_directory;
    } else {
        for (const auto& entry : joined_aliases) {
            if (entry.alias_ == source_alias) {
                source_directory = entry.directory_;
                break;
            }
        }
        if (source_directory == nullptr && hydrated != nullptr) {
            for (const auto& node : hydrated->nodes_) {
                if (node.alias_ == source_alias) {
                    source_directory = node.directory_;
                    break;
                }
            }
        }
    }
    if (source_directory == nullptr) {
        throw std::invalid_argument("unknown database entity relation");
    }
    if (uses_source_name(query, alias)) {
        throw std::invalid_argument("relation join alias is already in use");
    }
    db_relation_join_spec spec{};
    const db_entity_relation_directory* target_directory = nullptr;
    if (!source_directory->resolve_(relation_name, spec, target_directory)) {
        throw std::invalid_argument("unknown database entity relation");
    }
    join_relation_spec(query, source_alias, alias, join, condition, spec);
    joined_aliases.push_back({std::string(alias), target_directory});
}

void db_relation_plan::join_relation_spec(db_query& query, std::string_view source_alias, std::string_view alias, db_join_type join, db_expression condition, const db_relation_join_spec& spec) {
    if (!spec.junction_table_.empty()) {
        std::string junction;
        junction.reserve(alias.size() + 9U);
        junction.append(alias);
        junction.append("_junction");
        if (uses_source_name(query, junction)) {
            throw std::invalid_argument("relation junction alias is already in use");
        }
        append_relation_joins(query, source_alias, alias, junction, join, condition, spec);
        return;
    }
    append_relation_joins(query, source_alias, alias, {}, join, condition, spec);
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
        if (s.lock_ && s.lock_->wait_ == db_row_lock_wait::skip_locked) {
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

void db_relation_plan::conjunction(db_query& query, db_expression& predicate, db_expression term) {
    predicate = predicate.empty() ? term : query.binary(predicate, db_binary_op::and_, term);
}

db_expression db_relation_plan::join_condition(db_query& query, std::string_view local, std::string_view referenced, std::span<const db_join_column_pair> columns) {
    db_expression predicate;
    for (const auto& column : columns) {
        conjunction(query, predicate, query.binary(query.column(column.local_, local), db_binary_op::equal, query.column(column.referenced_, referenced)));
    }
    return predicate;
}

void db_relation_plan::append_relation_joins(db_query& query, std::string_view source_alias, std::string_view target_alias, std::string_view junction_alias, db_join_type join, db_expression extra_condition, const db_relation_join_spec& spec) {
    db_expression predicate;
    if (!spec.junction_table_.empty()) {
        for (const auto& column : spec.source_columns_) {
            conjunction(query, predicate, query.binary(query.column(column.referenced_, source_alias), db_binary_op::equal, query.column(column.local_, junction_alias)));
        }
        query.join(join, spec.junction_table_, junction_alias, predicate);
        predicate = join_condition(query, junction_alias, target_alias, spec.target_columns_);
    } else {
        predicate = join_condition(query, source_alias, target_alias, spec.source_columns_);
    }
    if (!extra_condition.empty()) {
        conjunction(query, predicate, query.import_expression(extra_condition));
    }
    query.join(join, spec.target_table_, target_alias, predicate);
}

std::size_t db_relation_plan::ensure_node(
    db_query& query,
    std::string_view root_alias,
    std::size_t parent_value,
    std::size_t relation_index,
    std::string_view name,
    bool is_terminal,
    std::string_view requested_alias,
    db_join_type requested_join,
    db_expression condition,
    const db_relation_join_spec& spec,
    const db_entity_runtime_meta& target_meta,
    const db_entity_relation_directory& target_directory) {
    auto index = find(parent_value, relation_index);
    if (index == root) {
        node_type node;
        node.parent_ = parent_value;
        node.relation_ = relation_index;
        node.offset_ = column_count_;
        node.join_ = is_terminal ? requested_join : db_join_type::left;
        node.delete_date_column_ = target_meta.delete_date_column_;
        node.directory_ = &target_directory;
        if (parent_value != root) {
            node.path_.reserve(nodes_[parent_value].path_.size() + 1U + name.size());
            node.path_.append(nodes_[parent_value].path_);
            node.path_.push_back('.');
        }
        node.path_.append(name);
        node.alias_ = is_terminal && !requested_alias.empty() ? std::string(requested_alias) : unique_alias(query, requested_alias);
        const auto source_alias = parent_value == root ? root_alias : std::string_view(nodes_[parent_value].alias_);
        if (!spec.junction_table_.empty()) {
            auto junction = unique_alias(query, node.alias_);
            // A terminal user alias is reserved even while constructing an
            // ancestor's automatic junction alias.
            if (junction == requested_alias) {
                junction = unique_alias(query, requested_alias);
            }
            append_relation_joins(query, source_alias, node.alias_, junction, node.join_, condition, spec);
        } else {
            append_relation_joins(query, source_alias, node.alias_, {}, node.join_, condition, spec);
        }
        node.columns_.reserve(target_meta.columns_.size());
        for (const auto& column : target_meta.columns_) {
            auto proj_name = unique_projection(query, next_projection_);
            query.add_select(db_expr(query.alias(query.column(column.name_, node.alias_), proj_name)));
            node.columns_.push_back(std::move(proj_name));
        }
        column_count_ += node.columns_.size();
        index = nodes_.size();
        nodes_.push_back(std::move(node));
    } else if (is_terminal && ((!requested_alias.empty() && nodes_[index].alias_ != requested_alias) || nodes_[index].join_ != requested_join || !condition.empty())) {
        throw std::invalid_argument("relation path was already loaded with another alias or join kind");
    }
    return index;
}

db_query db_relation_plan::build_preload_query(const db_preload_query_spec& spec, std::span<const db_value> values, db_soft_delete_filter filter) {
    constexpr std::string_view junction = "__ruvia_jt";
    const bool through_join_table = !spec.junction_table_.empty();
    const auto target = through_join_table ? std::string_view("__ruvia_t") : spec.target_meta_->unqualified_table_name_;
    db_query query;
    select_entity_columns(query, *spec.target_meta_, target);
    if (through_join_table) {
        std::size_t next = 0;
        for (const auto column : spec.filter_columns_) {
            const auto name = unique_projection(query, next);
            query.add_select(db_expr(query.alias(query.column(column, junction), name)));
        }
        query.join(db_join_type::inner, spec.junction_table_, junction, join_condition(query, junction, target, spec.target_join_columns_));
    }
    if (!spec.target_meta_->delete_date_column_.empty() && filter == db_soft_delete_filter::active_only) {
        query.and_where(query.unary(db_unary_operator::is_null, query.column(spec.target_meta_->delete_date_column_, target)));
    }
    if (spec.is_collection_) {
        for (const auto key : spec.target_meta_->primary_keys_) {
            query.add_order_by(query.column(key, target));
        }
    }
    append_preload_filter(query, through_join_table ? junction : target, spec.filter_columns_, values);
    return query;
}

void decode_related_entities(const db_relation_plan& plan, const db_rows& rows, const db_relation_entity_ops& ops, void* result) {
    if (rows.empty()) {
        return;
    }
    db_relation_decoder(plan).decode(rows, ops, result);
}

void append_preload_key_bool(std::string& key, bool value) {
    key.push_back('b');
    key.push_back(value ? '1' : '0');
}

void append_preload_key_signed(std::string& key, std::int64_t value) {
    key.push_back('n');
    append_db_number(key, value);
    key.push_back(';');
}

void append_preload_key_unsigned(std::string& key, std::uint64_t value) {
    key.push_back('n');
    append_db_number(key, value);
    key.push_back(';');
}

void append_preload_key_double(std::string& key, double value) {
    key.push_back('f');
    append_db_number(key, value);
    key.push_back(';');
}

void append_preload_key_sized(std::string& key, char tag, std::string_view value) {
    key.push_back(tag);
    append_db_number(key, static_cast<std::uint64_t>(value.size()));
    key.push_back(':');
    key.append(value);
}

void append_preload_key_uuid(std::string& key, std::string_view bytes) {
    key.push_back('u');
    key.append(bytes);
}

void append_preload_key_decimal(std::string& key, const decimal& value) {
    key.push_back('d');
    value.append_to(key);
    key.push_back(';');
}

void append_preload_key_civil_date(std::string& key, civil_date value) {
    key.push_back('c');
    append_civil_date(key, value);
}

void append_preload_key_timestamp(std::string& key, std::int64_t microseconds) {
    key.push_back('t');
    append_db_number(key, microseconds);
    key.push_back(';');
}

std::size_t preload_owner_find(const db_preload_owner_index& index, std::string_view key) noexcept {
    return index.find(key);
}

bool preload_junction_record_edge(db_preload_junction_index& index, std::size_t owner_head, const std::string* pk_key, std::size_t current_target_count) {
    return index.record_edge(owner_head, pk_key, current_target_count);
}

task<void> execute_preload_relation(
    const db_statement_runner& runner,
    void* roots,
    std::size_t root_count,
    std::span<const db_preload_node> children,
    db_soft_delete_filter filter,
    const db_preload_ops& ops,
    void* targets) {
    constexpr std::size_t max_in_chunk = 500;

    // One chain per distinct key, ending at root_count. Keep the first
    // owner's index for binding, not a second copy of every key's values.
    db_preload_owner_index owners(root_count);
    std::string key;
    for (std::size_t i = 0; i < root_count; ++i) {
        if (!ops.prepare_root_key_(roots, i, key)) {
            continue;
        }
        owners.insert(i, key);
    }
    if (owners.empty()) {
        co_return;
    }

    std::span<const std::size_t> pending = owners.unique_owners();
    std::vector<db_value> bind_values;
    const auto next_batch = [&] {
        const auto chunk = pending.first((std::min)(max_in_chunk, pending.size()));
        pending = pending.subspan(chunk.size());
        bind_values.clear();
        bind_values.reserve(chunk.size() * ops.query_spec_.filter_columns_.size());
        ops.append_owner_values_(roots, chunk, bind_values);
        // Compile synchronously so the AST is gone before the I/O suspends.
        return runner.query(db_relation_plan::build_preload_query(ops.query_spec_, bind_values, filter));
    };

    if (ops.query_spec_.junction_table_.empty()) {
        std::size_t target_count = 0;
        while (!pending.empty()) {
            const auto rows = co_await next_batch();
            target_count = ops.process_direct_batch_(rows, roots, root_count, owners, owners.previous(), targets);
        }
        if (target_count != 0) {
            co_await ops.preload_children_(runner, targets, children, filter);
            ops.attach_direct_targets_(roots, root_count, owners, owners.previous(), targets);
        }
    } else {
        std::optional<db_preload_junction_index> junction;
        if (targets != nullptr) {
            junction.emplace();
        }
        while (!pending.empty()) {
            const auto rows = co_await next_batch();
            ops.process_junction_batch_(rows, roots, root_count, owners, owners.previous(), targets, junction ? &*junction : nullptr);
        }
        if (junction && !junction->references_.empty()) {
            junction->clear_pk_index();
            co_await ops.preload_children_(runner, targets, children, filter);
            ops.attach_junction_targets_(roots, root_count, owners.previous(), targets, junction->edges_, junction->references_);
        }
    }
}

task<void> execute_preload_nodes(
    const db_statement_runner& runner,
    void* roots,
    std::size_t root_count,
    std::span<const db_preload_ops_getter> relation_ops,
    std::span<const db_preload_node> nodes,
    db_soft_delete_filter filter) {
    if (nodes.size() == 1) {
        const auto& node = nodes[0];
        const auto& ops = relation_ops[node.relation_]();
        if (node.children_.empty()) {
            return execute_preload_relation(runner, roots, root_count, {}, filter, ops, nullptr);
        }
        return ops.run_nested_(runner, roots, root_count, node.children_, filter);
    }
    return execute_preload_nodes_many(runner, roots, root_count, relation_ops, nodes, filter);
}

}  // namespace ruvia::detail
