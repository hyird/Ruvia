#pragma once

#ifdef RUVIA_ENABLE_DATABASE

#include <algorithm>
#include <array>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <forward_list>
#include <functional>
#include <initializer_list>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ruvia/borrowed_text.h"
#include "ruvia/db_entity.h"
#include "ruvia/db_entity_codec.h"
#include "ruvia/db_executor.h"
#include "ruvia/db_query.h"
#include "ruvia/entity_storage.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/model_value.h"
#include "ruvia/task.h"

namespace ruvia {

template <typename entity_type>
class db_write_query_builder;
template <typename entity_type>
class pg_query_builder;
template <typename entity_type>
class pg_write_query_builder;

enum class db_soft_delete_filter : std::uint8_t {
    active_only,
    include_deleted,
};

// span 及元素中的文本均为借用；repository 调用入口同步复制或导入。
// 独立保存 options 时，数组及文本 owner 必须存活到入口消费完成。
struct db_find_options final {
    borrowed_span<db_selection> select_{};
    db_predicate where_{};
    borrowed_span<borrowed_text> relations_{};
    borrowed_span<db_order_term> order_{};
    std::optional<query_row_count> offset_{};
    std::optional<query_row_count> limit_{};
    std::optional<db_lock_options> lock_{};
    std::optional<db_cache_options> cache_{};
    bool with_deleted_{false};
};

namespace detail {

// This plan belongs to a builder or a single cold operation. It owns every
// selected path and result-column name; it never retains an AST or row view.
class db_relation_plan final {
public:
    static constexpr std::size_t root = (std::numeric_limits<std::size_t>::max)();
    struct node_type final {
        node_type() = default;
        std::size_t parent_{root};
        std::size_t relation_{0};
        std::size_t offset_{0};
        db_join_type join_{db_join_type::left};
        std::string path_;
        std::string alias_;
        std::vector<std::string> columns_;
    };

    db_relation_plan() = default;
    db_relation_plan(const db_relation_plan&) = default;
    db_relation_plan& operator=(const db_relation_plan&) = delete;
    db_relation_plan(db_relation_plan&&) noexcept = default;
    db_relation_plan& operator=(db_relation_plan&&) = delete;

    [[nodiscard]] db_relation_plan clone() const {
        return *this;
    }
    [[nodiscard]] bool empty() const noexcept {
        return nodes_.empty();
    }
    [[nodiscard]] std::size_t column_count() const noexcept {
        return column_count_;
    }
    [[nodiscard]] std::span<const node_type> nodes() const& noexcept RUVIA_LIFETIMEBOUND {
        return nodes_;
    }
    std::span<const node_type> nodes() const&& = delete;
    [[nodiscard]] std::size_t find(std::size_t parent_value, std::size_t relation) const noexcept;

    template <typename entity_type>
    void add(db_query& query, std::string_view root_alias, std::string_view path, std::string_view alias = {}, db_join_type join = db_join_type::left, db_expression condition = {}) {
        if constexpr (db_primary_key_count<entity_type>() == 0) {
            throw std::invalid_argument("relation loading requires a primary key on the root entity");
        } else {
            if (alias.find('.') != std::string_view::npos || alias.find('\0') != std::string_view::npos) {
                throw std::invalid_argument("a relation join alias must be one identifier");
            }
            // normalize() reads a leading component as the root alias or a
            // loaded relation's alias; reject paths where it also names a
            // root relation, so the requested relation is never replaced.
            if (const auto dot = path.find('.'); dot != std::string_view::npos) {
                const auto head = path.substr(0, dot);
                bool alias_reading = head == root_alias;
                for (const auto& node : nodes_) {
                    alias_reading |= node.alias_ == head && node.path_ != head;
                }
                if (alias_reading && names_relation<entity_type>(head)) {
                    throw std::invalid_argument("relation path is ambiguous between an alias and a relation name");
                }
            }
            auto normalized = normalize(root_alias, path);
            validate_path<entity_type>(normalized, 0);
            if (!alias.empty() && uses_source_name(query, alias)) {
                bool same = false;
                for (const auto& node : nodes_) {
                    same |= node.path_ == normalized && node.alias_ == alias && node.join_ == join && condition.empty();
                }
                if (!same) {
                    throw std::invalid_argument("relation join alias is already in use");
                }
            }
            if (nodes_.empty()) {
                column_count_ = std::tuple_size_v<typename entity_type::columns_type>;
            }
            add_path<entity_type>(query, root_alias, normalized, root, alias, join, condition);
        }
    }

    template <typename entity_type>
    static void join_relation(db_query& query, std::string_view root_alias, std::string_view relation_path, std::string_view alias, db_join_type join, db_expression condition = {}) {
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
        if (source_alias != root_alias) {
            throw std::invalid_argument("unknown database entity relation");
        }
        if (uses_source_name(query, alias)) {
            throw std::invalid_argument("relation join alias is already in use");
        }
        bool found = false;
        for_each_descriptor<typename entity_type::relations_type>([&]<typename relation_type, std::size_t> {
            if (relation_name != relation_type::name.view()) {
                return;
            }
            found = true;
            validate_db_relation<entity_type, relation_type>();
            using mapping_type = db_relation_mapping<entity_type, relation_type>;
            if constexpr (mapping_type::through_join_table) {
                std::string junction;
                junction.reserve(alias.size() + 9U);
                junction.append(alias);
                junction.append("_junction");
                if (uses_source_name(query, junction)) {
                    throw std::invalid_argument("relation junction alias is already in use");
                }
                append_relation_joins<entity_type, relation_type>(query, source_alias, alias, junction, join, condition);
            } else {
                append_relation_joins<entity_type, relation_type>(query, source_alias, alias, {}, join, condition);
            }
        });
        if (!found) {
            throw std::invalid_argument("unknown database entity relation");
        }
    }

    template <typename entity_type>
    [[nodiscard]] std::optional<db_query> prepare(const db_query& query, std::string_view root_alias, db_driver driver) const {
        constexpr auto keys = db_primary_key_columns<entity_type>();
        return prepare_entity_read(query, keys, root_alias, driver);
    }

    static void append_and_where(db_query& query, const db_predicate& predicate, std::string_view table_name, std::string_view alias) {
        query.and_where(predicate.expression(query, table_name, alias));
    }

private:
    [[nodiscard]] std::string normalize(std::string_view root_alias, std::string_view path) const;
    [[nodiscard]] static bool uses_source_name(const db_query& query, std::string_view name);
    [[nodiscard]] static bool uses_projection_name(const db_query& query, std::string_view name);
    // Returns the rewritten query, or nullopt when the original query can
    // load relations unchanged.
    [[nodiscard]] static std::optional<db_query> prepare_entity_read(const db_query& query, std::span<const std::string_view> primary_key, std::string_view root_alias, db_driver driver);

    template <typename entity_type>
    [[nodiscard]] static bool names_relation(std::string_view name) {
        bool found = false;
        for_each_descriptor<typename entity_type::relations_type>([&]<typename relation_type, std::size_t> {
            found = found || name == relation_type::name.view();
        });
        return found;
    }

    template <typename entity_type>
    static void validate_path(std::string_view path, std::size_t depth) {
        if (path.empty() || depth >= max_db_query_depth) {
            throw std::invalid_argument("relation path is empty or exceeds query nesting depth");
        }
        const auto dot = path.find('.');
        const auto name = path.substr(0, dot);
        const auto rest = dot == std::string_view::npos ? std::string_view{} : path.substr(dot + 1);
        if (name.empty() || (dot != std::string_view::npos && rest.empty())) {
            throw std::invalid_argument("relation path contains an empty component");
        }
        bool found = false;
        for_each_descriptor<typename entity_type::relations_type>([&]<typename relation_type, std::size_t> {
            if (name != relation_type::name.view()) {
                return;
            }
            found = true;
            validate_db_relation<entity_type, relation_type>();
            using target_type = typename relation_type::target_entity_type;
            if constexpr (db_primary_key_count<target_type>() == 0) {
                throw std::invalid_argument("relation loading requires a primary key on every selected target");
            } else if (!rest.empty()) {
                validate_path<target_type>(rest, depth + 1);
            }
        });
        if (!found) {
            throw std::invalid_argument("unknown database entity relation");
        }
    }

    [[nodiscard]] std::string unique_alias(const db_query& query, std::string_view reserved);
    [[nodiscard]] std::string unique_projection(const db_query& query);
    static void conjunction(db_query& query, db_expression& predicate, db_expression term);

    template <typename entity_type, typename relation_type>
    static void append_relation_joins(db_query& query, std::string_view source_alias, std::string_view target_alias, std::string_view junction_alias, db_join_type join, db_expression extra_condition) {
        using mapping_type = db_relation_mapping<entity_type, relation_type>;
        using target_type = typename relation_type::target_entity_type;
        db_expression predicate;
        if constexpr (mapping_type::through_join_table) {
            for_each_descriptor<typename mapping_type::source_columns_type>([&]<typename column_type, std::size_t> {
                conjunction(query, predicate, query.binary(query.column(column_type::referenced.view(), source_alias), db_binary_op::equal, query.column(column_type::local.view(), junction_alias)));
            });
            query.join(join, mapping_type::table_name(), junction_alias, predicate);
            predicate = {};
            for_each_descriptor<typename mapping_type::target_columns_type>([&]<typename column_type, std::size_t> {
                conjunction(query, predicate, query.binary(query.column(column_type::local.view(), junction_alias), db_binary_op::equal, query.column(column_type::referenced.view(), target_alias)));
            });
        } else {
            (void)junction_alias;
            for_each_descriptor<typename mapping_type::join_columns_type>([&]<typename column_type, std::size_t> {
                conjunction(query, predicate, query.binary(query.column(column_type::local.view(), source_alias), db_binary_op::equal, query.column(column_type::referenced.view(), target_alias)));
            });
        }
        if (!extra_condition.empty()) {
            conjunction(query, predicate, query.import_expression(extra_condition));
        }
        query.join(join, target_type::table_name(), target_alias, predicate);
    }

    template <typename entity_type, typename relation_type>
    void append_join(db_query& query, std::string_view source_alias, node_type& node_value, std::string_view reserved_alias, db_expression extra_condition) {
        using mapping_type = db_relation_mapping<entity_type, relation_type>;
        using target_type = typename relation_type::target_entity_type;
        if constexpr (mapping_type::through_join_table) {
            auto junction = unique_alias(query, node_value.alias_);
            // A terminal user alias is reserved even while constructing an
            // ancestor's automatic junction alias.
            if (junction == reserved_alias) {
                junction = unique_alias(query, reserved_alias);
            }
            append_relation_joins<entity_type, relation_type>(query, source_alias, node_value.alias_, junction, node_value.join_, extra_condition);
        } else {
            (void)reserved_alias;
            append_relation_joins<entity_type, relation_type>(query, source_alias, node_value.alias_, {}, node_value.join_, extra_condition);
        }
        node_value.columns_.reserve(std::tuple_size_v<typename target_type::columns_type>);
        for_each_descriptor<typename target_type::columns_type>([&]<typename column_type, std::size_t> {
            auto name = unique_projection(query);
            query.add_select(db_expr(query.alias(query.column(column_type::name.view(), node_value.alias_), name)));
            node_value.columns_.push_back(std::move(name));
        });
    }

    template <typename entity_type>
    void add_path(db_query& query, std::string_view root_alias, std::string_view path, std::size_t parent_value, std::string_view requested_alias, db_join_type requested_join, db_expression condition) {
        const auto dot = path.find('.');
        const auto name = path.substr(0, dot);
        const auto rest = dot == std::string_view::npos ? std::string_view{} : path.substr(dot + 1);
        for_each_descriptor<typename entity_type::relations_type>([&]<typename relation_type, std::size_t i> {
            if (name != relation_type::name.view()) {
                return;
            }
            auto index = find(parent_value, i);
            if (index == root) {
                node_type node;
                node.parent_ = parent_value;
                node.relation_ = i;
                node.offset_ = column_count_;
                node.join_ = rest.empty() ? requested_join : db_join_type::left;
                if (parent_value != root) {
                    node.path_.reserve(nodes_[parent_value].path_.size() + 1U + name.size());
                    node.path_.append(nodes_[parent_value].path_);
                    node.path_.push_back('.');
                }
                node.path_.append(name);
                node.alias_ = rest.empty() && !requested_alias.empty() ? std::string(requested_alias) : unique_alias(query, requested_alias);
                const auto source_alias = parent_value == root ? root_alias : std::string_view(nodes_[parent_value].alias_);
                append_join<entity_type, relation_type>(query, source_alias, node, requested_alias, rest.empty() ? condition : db_expression{});
                column_count_ += node.columns_.size();
                index = nodes_.size();
                nodes_.push_back(std::move(node));
            } else if (rest.empty() && ((!requested_alias.empty() && nodes_[index].alias_ != requested_alias) || nodes_[index].join_ != requested_join || !condition.empty())) {
                throw std::invalid_argument("relation path was already loaded with another alias or join kind");
            }
            if (!rest.empty()) {
                add_path<typename relation_type::target_entity_type>(query, root_alias, rest, index, requested_alias, requested_join, condition);
            }
        });
    }

    std::vector<node_type> nodes_;
    std::size_t column_count_{0};
    std::size_t next_alias_{0};
    std::size_t next_projection_{0};
};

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

// Indices, rather than pointers into result vectors, remain valid when a
// collection grows. The identity table is temporary operation storage; the
// resulting entities own their nested values without retaining this table.
class db_relation_decoder final {
public:
    explicit db_relation_decoder(const db_relation_plan& plan) :
        plan_(plan) {}

    template <typename entity_type>
    entity_rows<entity_type> decode(const db_rows& rows) {
        entity_rows<entity_type> result;
        if (rows.empty()) {
            return result;
        }
        resolve_columns<entity_type>(rows[0]);
        identities_.reserve(rows.size());
        for (const auto& row : rows) {
            const auto made_key = make_key<entity_type>(row, 0, 0, db_relation_plan::root);
            if (!made_key) {
                throw conversion_error(conversion_error::code_type::unexpected_null, "NULL root primary key in a relation query");
            }
            auto position = identities_.find(made_key->key_);
            db_graph_identity identity;
            if (position == identities_.end()) {
                identity = {result.size(), next_scope_++};
                entity_type entity;
                decode_columns(entity, row, 0);
                result.push_back(std::move(entity));
                store_identity(*made_key, identity);
            } else {
                identity = position->second;
            }
            decode_relations(result[identity.index_], row, db_relation_plan::root, identity.scope_);
        }
        return result;
    }

private:
    template <typename entity_type>
    void resolve_columns(const db_row& row) {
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
        for_each_descriptor<typename entity_type::columns_type>([&]<typename column_type, std::size_t i> {
            columns_[i] = resolve(column_type::name.view());
        });
        for (const auto& node : plan_.nodes()) {
            for (std::size_t i = 0; i < node.columns_.size(); ++i) {
                columns_[node.offset_ + i] = resolve(node.columns_[i]);
            }
        }
    }

    template <typename entity_type>
    void decode_columns(entity_type& entity, const db_row& row, std::size_t offset) const {
        for_each_descriptor<typename entity_type::columns_type>([&]<typename column_type, std::size_t i> {
            decode_entity_field<entity_type, column_type>(entity, row[columns_[offset + i]]);
        });
        entity.clear_dirty();
    }

    struct lookup_key final {
        db_graph_key key_;
        bool ephemeral_{false};
    };

    [[nodiscard]] static std::optional<std::string_view> field_key_text(const db_field& field, std::string& scratch, bool& used_scratch) {
        used_scratch = false;
        if (field.is_null()) {
            return std::nullopt;
        }
        if (const auto text = field.raw_text()) {
            return text;
        }
        if (auto owned = field.template as<std::string>()) {
            scratch = std::move(*owned);
            used_scratch = true;
            return std::string_view(scratch);
        }
        return std::nullopt;
    }

    template <typename entity_type>
    std::optional<lookup_key> make_key(const db_row& row, std::size_t offset, std::size_t owner_value, std::size_t relation) {
        if constexpr (db_primary_key_count<entity_type>() == 1) {
            std::optional<std::string_view> pk;
            bool used_scratch = false;
            for_each_descriptor<typename entity_type::columns_type>([&]<typename column_type, std::size_t i> {
                if constexpr (column_type::options.primary_key_) {
                    pk = field_key_text(row[columns_[offset + i]], pk_scratch_, used_scratch);
                }
            });
            if (!pk) {
                return std::nullopt;
            }
            return lookup_key{db_graph_key{owner_value, relation, *pk}, used_scratch};
        } else {
            key_.clear();
            if (key_.capacity() < 64) {
                key_.reserve(64);
            }
            std::size_t nulls = 0;
            for_each_descriptor<typename entity_type::columns_type>([&]<typename column_type, std::size_t i> {
                if constexpr (column_type::options.primary_key_) {
                    bool used_scratch = false;
                    const auto value = field_key_text(row[columns_[offset + i]], pk_scratch_, used_scratch);
                    if (!value) {
                        ++nulls;
                        return;
                    }
                    append_db_number(key_, static_cast<std::uint64_t>(value->size()));
                    key_.push_back(':');
                    key_.append(*value);
                }
            });
            if (nulls != 0 && nulls != db_primary_key_count<entity_type>()) {
                throw conversion_error(conversion_error::code_type::unexpected_null, "partially NULL composite primary key in a relation query");
            }
            if (nulls != 0) {
                return std::nullopt;
            }
            return lookup_key{db_graph_key{owner_value, relation, key_}, true};
        }
    }

    void store_identity(lookup_key lookup, db_graph_identity identity) {
        if (lookup.ephemeral_) {
            lookup.key_.pk_ = owned_keys_.emplace_front(lookup.key_.pk_);
        }
        identities_.emplace(lookup.key_, identity);
    }

    template <typename entity_type>
    void decode_relations(entity_type& entity, const db_row& row, std::size_t parent_value, std::size_t scope) {
        for_each_descriptor<typename entity_type::relations_type>([&]<typename relation_type, std::size_t i> {
            const auto node_index = plan_.find(parent_value, i);
            if (node_index == db_relation_plan::root) {
                return;
            }
            const auto& node_value = plan_.nodes()[node_index];
            using target_type = typename relation_type::target_entity_type;
            const auto made_key = make_key<target_type>(row, node_value.offset_, scope, node_index);
            if constexpr (relation_type::is_collection) {
                auto& collection_value = entity.template ensure_relation_collection<relation_type::name>();
                if (!made_key) {
                    return;
                }
                auto position = identities_.find(made_key->key_);
                db_graph_identity identity;
                if (position == identities_.end()) {
                    identity = {collection_value.size(), next_scope_++};
                    target_type child_value;
                    decode_columns(child_value, row, node_value.offset_);
                    collection_value.push_back(std::move(child_value));
                    store_identity(*made_key, identity);
                } else {
                    identity = position->second;
                }
                decode_relations(collection_value[identity.index_], row, node_index, identity.scope_);
            } else {
                if (!made_key) {
                    if (entity.template is_set<relation_type::name>() && !entity.template is_null<relation_type::name>()) {
                        throw conversion_error(conversion_error::code_type::unexpected_row_count, "inconsistent to-one rows in a relation query");
                    }
                    entity.template set_relation_null<relation_type::name>();
                    return;
                }
                auto position = identities_.find(made_key->key_);
                db_graph_identity identity;
                if (position == identities_.end()) {
                    if (entity.template is_set<relation_type::name>()) {
                        throw conversion_error(conversion_error::code_type::unexpected_row_count, "to-one relation returned more than one target");
                    }
                    identity = {0, next_scope_++};
                    auto& child_value = entity.template emplace_relation<relation_type::name>();
                    decode_columns(child_value, row, node_value.offset_);
                    store_identity(*made_key, identity);
                } else {
                    identity = position->second;
                }
                decode_relations(entity.template mutable_relation<relation_type::name>(), row, node_index, identity.scope_);
            }
        });
    }

    const db_relation_plan& plan_;
    std::vector<std::size_t> columns_;
    std::forward_list<std::string> owned_keys_;
    std::unordered_map<db_graph_key, db_graph_identity, db_graph_key_hash> identities_;
    std::string key_;
    std::string pk_scratch_;
    std::size_t next_scope_{1};
};
template <typename entity_type>
struct db_map_related_entities final {
    db_relation_plan plan_;
    entity_rows<entity_type> operator()(const db_rows& rows) const {
        return db_relation_decoder(plan_).template decode<entity_type>(rows);
    }
};

template <typename entity_type>
struct db_map_first_related_entity final {
    db_relation_plan plan_;
    std::optional<entity_type> operator()(db_rows&& rows) {
        auto entities = db_relation_decoder(plan_).template decode<entity_type>(rows);
        if (entities.empty()) {
            return std::nullopt;
        }
        if (entities.size() != 1) {
            throw conversion_error(conversion_error::code_type::unexpected_row_count, "single-entity relation query returned multiple roots");
        }
        return std::optional<entity_type>(std::in_place, std::move(entities[0]));
    }
};

struct db_preload_node final {
    std::string relation_name_;
    std::vector<db_preload_node> children_{};
};

[[nodiscard]] db_preload_node& ensure_preload_child(std::vector<db_preload_node>& children, std::string_view name);

template <typename entity_type>
void add_preload_path_into(std::vector<db_preload_node>& children, std::string_view path, std::size_t depth) {
    if (path.empty() || depth >= max_db_query_depth) {
        throw std::invalid_argument("relation path is empty or exceeds query nesting depth");
    }
    const auto dot = path.find('.');
    const auto name = path.substr(0, dot);
    const auto rest = dot == std::string_view::npos ? std::string_view{} : path.substr(dot + 1);
    if (name.empty() || (dot != std::string_view::npos && rest.empty())) {
        throw std::invalid_argument("relation path contains an empty component");
    }
    bool found = false;
    for_each_descriptor<typename entity_type::relations_type>([&]<typename relation_type, std::size_t> {
        if (name != relation_type::name.view()) {
            return;
        }
        found = true;
        validate_db_relation<entity_type, relation_type>();
        auto& node = ensure_preload_child(children, name);
        if (!rest.empty()) {
            add_preload_path_into<typename relation_type::target_entity_type>(node.children_, rest, depth + 1);
        }
    });
    if (!found) {
        throw std::invalid_argument("unknown database entity relation");
    }
}

class db_preload_plan final {
public:
    db_preload_plan() = default;
    db_preload_plan(const db_preload_plan&) = default;
    db_preload_plan& operator=(const db_preload_plan&) = default;
    db_preload_plan(db_preload_plan&&) noexcept = default;
    db_preload_plan& operator=(db_preload_plan&&) noexcept = default;

    [[nodiscard]] bool empty() const noexcept {
        return nodes_.empty();
    }
    [[nodiscard]] const std::vector<db_preload_node>& nodes() const& noexcept RUVIA_LIFETIMEBOUND {
        return nodes_;
    }
    std::vector<db_preload_node> nodes() const&& = delete;

    template <typename entity_type>
    void add(std::string_view path) {
        add_preload_path_into<entity_type>(nodes_, path, 0);
    }

private:
    std::vector<db_preload_node> nodes_{};
};

template <typename val_type>
void append_select_in_key_part(std::string& key, const val_type& value) {
    using type = std::remove_cvref_t<val_type>;
    if constexpr (std::is_same_v<type, bool>) {
        key.push_back('b');
        key.push_back(value ? '1' : '0');
    } else if constexpr (is_model_integer<type>) {
        key.push_back('n');
        if constexpr (std::is_signed_v<type>) {
            if (value < 0) {
                append_db_number(key, static_cast<std::int64_t>(value));
            } else {
                append_db_number(key, static_cast<std::uint64_t>(value));
            }
        } else {
            append_db_number(key, static_cast<std::uint64_t>(value));
        }
        key.push_back(';');
    } else if constexpr (std::is_floating_point_v<type>) {
        key.push_back('f');
        append_db_number(key, static_cast<double>(value));
        key.push_back(';');
    } else if constexpr (std::is_same_v<type, std::string> || std::is_same_v<type, string>) {
        const std::string_view sv(value);
        key.push_back('s');
        append_db_number(key, static_cast<std::uint64_t>(sv.size()));
        key.push_back(':');
        key.append(sv);
    } else if constexpr (std::is_same_v<type, bytes>) {
        const auto bv = value.view();
        key.push_back('x');
        append_db_number(key, static_cast<std::uint64_t>(bv.size()));
        key.push_back(':');
        key.append(as_chars(bv));
    } else if constexpr (std::is_same_v<type, uuid>) {
        key.push_back('u');
        key.append(value.to_string());
    } else if constexpr (std::is_same_v<type, decimal>) {
        key.push_back('d');
        value.append_to(key);
        key.push_back(';');
    } else if constexpr (is_civil_date<type>) {
        key.push_back('c');
        append_civil_date(key, value);
    } else if constexpr (is_chrono_timestamp<type>) {
        key.push_back('t');
        append_db_number(key, std::chrono::duration_cast<std::chrono::microseconds>(value.time_since_epoch()).count());
        key.push_back(';');
    } else if constexpr (is_ruvia_enum<type>) {
        const auto name = require_enum_name(value);
        key.push_back('e');
        append_db_number(key, static_cast<std::uint64_t>(name.size()));
        key.push_back(':');
        key.append(name);
    } else {
        static_assert(std::is_same_v<type, void>, "unsupported select_in relation key type");
    }
}

template <typename entity_type>
consteval std::string_view delete_date_column() noexcept {
    std::string_view result{};
    for_each_descriptor<typename entity_type::columns_type>([&]<typename c_type, std::size_t> {
        if constexpr (c_type::options.delete_date_) {
            result = c_type::name.view();
        }
    });
    return result;
}
template <typename entity_type>
consteval std::string_view update_date_column() noexcept {
    std::string_view result{};
    for_each_descriptor<typename entity_type::columns_type>([&]<typename c_type, std::size_t> {
        if constexpr (c_type::options.update_date_) {
            result = c_type::name.view();
        }
    });
    return result;
}
template <typename entity_type>
consteval std::string_view version_column() noexcept {
    std::string_view result{};
    for_each_descriptor<typename entity_type::columns_type>([&]<typename c_type, std::size_t> {
        if constexpr (c_type::options.version_) {
            result = c_type::name.view();
        }
    });
    return result;
}
// Runtime column names resolve against one descriptor table per entity.
struct db_column_info final {
    std::string_view name_;
    bool writable_{false};
    bool nullable_{false};
    bool numeric_{false};
    bool primary_key_{false};
    bool conflict_updatable_{false};
};
template <typename e_type>
inline constexpr auto db_entity_columns = []<typename... columns_type>(std::tuple<columns_type...>*) {
    return std::array<db_column_info, sizeof...(columns_type)>{db_column_info{columns_type::name.view(), is_writable_db_column<columns_type>(), columns_type::options.nullable_, is_numeric_db_column<columns_type>(), columns_type::options.primary_key_, is_conflict_updatable_db_column<columns_type>()}...};
}(static_cast<typename e_type::columns_type*>(nullptr));
const db_column_info& require_db_column(std::span<const db_column_info> columns, std::string_view name);
void validate_insert_columns(std::span<const db_column_info> entity_columns, std::span<const std::string_view> columns);
// The one lifecycle policy for ORM-generated UPDATE and conflict-update
// assignments: update_date_ takes now() and version_ increments by one, unless
// the statement assigns that column itself (`assigned`).
template <typename assigned_type, typename sink_type>
void append_lifecycle_assignments(std::string_view qualifier, std::string_view update_date, std::string_view version, assigned_type&& assigned, sink_type&& sink) {
    if (!update_date.empty()) {
        if (!assigned(update_date)) {
            sink(update_date, db_expr::now());
        }
    }
    if (!version.empty()) {
        if (!assigned(version)) {
            sink(version, db_expr(detail::db_owned_expression::make_static_column(version, qualifier, {})) + 1);
        }
    }
}
// Stamps an UPDATE before any explicit assignment; a later SET of the same
// column replaces the stamp, so explicit values win.
template <typename e_type>
void stamp_lifecycle_columns(db_query& query, std::string_view qualifier) {
    append_lifecycle_assignments(qualifier, update_date_column<e_type>(), version_column<e_type>(), [](std::string_view) noexcept {
        return false;
    }, [&query](std::string_view column, const db_expr& value) {
        query.set(column, value);
    });
}
// Multi-row conflict updates read EXCLUDED, which holds the column default for
// rows that left a column unset; every auto-updated column must be set in all
// rows or in none.
template <typename e_type>
void require_uniform_set_columns(std::span<const e_type> entities, std::span<const db_assignment> overridden) {
    for_each_descriptor<typename e_type::columns_type>([&]<typename c_type, std::size_t> {
        if constexpr (is_conflict_updatable_db_column<c_type>()) {
            if (std::ranges::any_of(overridden, [](const db_assignment& item) {
                return item.column_ == c_type::name.view();
            })) {
                return;
            }
            const auto set_count = static_cast<std::size_t>(std::ranges::count_if(entities, [](const e_type& entity) {
                return entity.template is_set<c_type::name>();
            }));
            if (set_count != 0 && set_count != entities.size()) {
                throw std::invalid_argument("bulk upsert requires identical set columns or explicit update_columns");
            }
        }
    });
}
template <typename joined_type, typename e_type>
[[nodiscard]] db_expression import_join_predicate(db_query& query, const db_predicate& on, std::string_view alias, std::string_view join_alias) {
    if (on.empty()) {
        return {};
    }
    auto imported = on.expression(query, e_type::table_name(), alias);
    if (!join_alias.empty() && joined_type::table_name() != e_type::table_name()) {
        imported = db_expr(imported).expression(query, joined_type::table_name(), join_alias);
    }
    return imported;
}
template <typename e_type>
void select_entity(db_query& query, std::string_view alias) {
    const auto qualifier = alias.empty() ? e_type::table_name() : alias;
    std::array<db_selection, std::tuple_size_v<typename e_type::columns_type>> columns{};
    for_each_descriptor<typename e_type::columns_type>([&]<typename c_type, std::size_t index> {
        columns[index] = db_expr(detail::db_owned_expression::make_static_column(c_type::name.view(), qualifier, {}));
    });
    query.select(columns);
    query.from(e_type::table_name(), alias);
}
template <typename e_type>
void apply_find_options(db_query& query, const db_find_options& options, std::string_view alias = {}) {
    if (options.cache_) {
        query.cache(*options.cache_);
    }
    if (!options.where_.empty()) {
        query.where(options.where_.expression(query, e_type::table_name(), alias));
    }
    for (const auto& term : options.order_) {
        query.add_order_by(term.expression_.expression(query, e_type::table_name(), alias), term.direction_, term.nulls_);
    }
    query.offset(options.offset_).limit(options.limit_);
    if (options.lock_) {
        query.lock(*options.lock_);
    }
}
struct db_map_count final {
    std::uint64_t operator()(db_rows&& rows) const {
        return db_count_value(rows);
    }
};
struct db_map_exists final {
    bool operator()(db_rows&& rows) const {
        if (rows.size() != 1) {
            throw conversion_error(conversion_error::code_type::unexpected_row_count, "database exists did not return exactly one row");
        }
        const auto value = rows[0].at("exists").template as<bool>();
        if (!value) {
            throw conversion_error(conversion_error::code_type::unexpected_null, "database exists column is NULL");
        }
        return *value;
    }
};
template <typename e_type, typename c_type>
db_expression entity_column_value(db_query& query, const e_type& entity) {
    if (!entity.template is_set<c_type::name>()) {
        return query.default_value();
    }
    if (entity.template is_null<c_type::name>()) {
        return query.null_value();
    }
    return query.value(entity_db_value(entity.template get<c_type::name>()));
}

template <typename e_type>
void append_entity_insert_rows(db_query& query, std::span<const e_type> entities, std::array<std::string_view, std::tuple_size_v<typename e_type::columns_type>>& columns, std::size_t& column_count) {
    if (entities.empty()) {
        throw std::invalid_argument("repository insert requires an entity");
    }
    std::array<bool, std::tuple_size_v<typename e_type::columns_type>> selected{};
    column_count = 0;
    for_each_descriptor<typename e_type::columns_type>([&]<typename c_type, std::size_t index> {
        if constexpr (is_writable_db_column<c_type>()) {
            if (std::ranges::any_of(entities, [](const e_type& entity) {
                return entity.template is_set<c_type::name>();
            })) {
                selected[index] = true;
                columns[column_count++] = c_type::name.view();
            }
        }
    });
    std::vector<db_expr> values;
    if (column_count != 0 && entities.size() > values.max_size() / column_count) {
        throw std::length_error("repository insert batch is too large");
    }
    values.reserve(column_count * entities.size());
    for (const auto& entity : entities) {
        for_each_descriptor<typename e_type::columns_type>([&]<typename c_type, std::size_t index> {
            if constexpr (is_writable_db_column<c_type>()) {
                if (selected[index]) {
                    values.push_back(db_expr(entity_column_value<e_type, c_type>(query, entity)));
                }
            }
        });
    }
    query.insert_rows(std::span<const std::string_view>(columns.data(), column_count), values, entities.size());
}

template <typename e_type>
struct db_map_projection final {
    static_assert(::ruvia::db_entity<e_type> || ::ruvia::db_projection<e_type>, "SQL results require a DB entity or a db_projection");
    explicit db_map_projection(std::span<const std::string> selected, bool allow_extra_columns = false, bool wildcard = false) :
        wildcard_(wildcard) {
        if (!wildcard && selected.empty()) {
            selected_columns_.fill(true);
            return;
        }
        if (!allow_extra_columns) {
            for (const auto& name : selected) {
                require_db_column(db_entity_columns<e_type>, name);
            }
        }
        for_each_descriptor<typename e_type::columns_type>([&]<typename c_type, std::size_t index> {
            selected_columns_[index] = std::ranges::find(selected, c_type::name.view()) != selected.end();
        });
    }
    entity_rows<e_type> operator()(const db_rows& rows) const {
        auto result_value = db_result_access::make_entity_rows<e_type>(rows.size());
        db_entity_row_decoder<e_type> decoder(selected_columns_, wildcard_);
        for (const auto& row : rows) {
            result_value.push_back(decoder.decode(row));
        }
        return result_value;
    }
    entity_rows<e_type> operator()(db_rows&& rows) const {
        return (*this)(std::as_const(rows));
    }

    std::array<bool, std::tuple_size_v<typename e_type::columns_type>> selected_columns_{};
    bool wildcard_{false};
};
template <typename e_type>
struct db_map_first_projection final {
    db_map_projection<e_type> mapper_;
    std::optional<e_type> operator()(db_rows&& rows) const {
        if (rows.empty()) {
            return std::nullopt;
        }
        db_entity_row_decoder<e_type> decoder(mapper_.selected_columns_, mapper_.wildcard_);
        return decoder.decode(rows[0]);
    }
};

template <typename entity_type, typename join_columns_type, bool use_local>
[[nodiscard]] bool extract_join_key(const entity_type& entity, std::string& key_out, std::vector<db_value>* values_out) {
    key_out.clear();
    if (values_out != nullptr) {
        values_out->clear();
        values_out->reserve(std::tuple_size_v<join_columns_type>);
    }
    bool missing_or_null = false;
    for_each_descriptor<join_columns_type>([&]<typename join_col, std::size_t> {
        const auto visit_col = [&]<fixed_string col_name>() {
            if (!entity.template is_set<col_name>()) {
                throw std::logic_error("select_in relation preload requires join key column to be loaded");
            }
            if (entity.template is_null<col_name>()) {
                missing_or_null = true;
                return;
            }
            if (!missing_or_null) {
                const auto& val = entity.template get<col_name>();
                append_select_in_key_part(key_out, val);
                if (values_out != nullptr) {
                    values_out->push_back(entity_db_value(val));
                }
            }
        };
        if constexpr (use_local) {
            visit_col.template operator()<join_col::local>();
        } else {
            visit_col.template operator()<join_col::referenced>();
        }
    });
    if (missing_or_null && values_out != nullptr) {
        values_out->clear();
    }
    return !missing_or_null;
}

template <typename entity_type>
[[nodiscard]] task<void> preload_entity_rows(db_statement_runner runner, entity_rows<entity_type>& roots, const std::vector<db_preload_node>& nodes, bool with_deleted);

template <typename source_type, typename relation_type>
[[nodiscard]] task<void> preload_single_relation(db_statement_runner runner, entity_rows<source_type>& roots, const std::vector<db_preload_node>& children, bool with_deleted) {
    using target_type = typename relation_type::target_entity_type;
    using mapping_type = db_relation_mapping<source_type, relation_type>;
    constexpr std::size_t max_in_chunk = 500U;

    for (auto& owner : roots) {
        if constexpr (relation_type::is_collection) {
            (void)owner.template ensure_relation_collection<relation_type::name>();
        } else {
            owner.template set_relation_null<relation_type::name>();
        }
    }

    const auto append_in_filter = [](db_query& query, std::string_view table_name, std::string_view alias, std::span<const std::string_view> columns, std::span<const std::vector<db_value>> chunk_values) {
        if (columns.size() == 1U) {
            std::vector<db_expr> value_exprs;
            value_exprs.reserve(chunk_values.size());
            for (const auto& tuple_vals : chunk_values) {
                value_exprs.push_back(db_expr::value(tuple_vals[0]));
            }
            query.and_where(db_expr::binary(db_expr::table_column(alias, columns[0]), db_binary_operator::in, db_expr::list(value_exprs)));
        } else {
            std::vector<db_expr> lhs_cols;
            lhs_cols.reserve(columns.size());
            for (const auto col : columns) {
                lhs_cols.push_back(db_expr::table_column(alias, col));
            }
            std::vector<std::vector<db_expr>> row_exprs;
            row_exprs.reserve(chunk_values.size());
            std::vector<db_tuple> tuple_rows;
            tuple_rows.reserve(chunk_values.size());
            for (const auto& tuple_vals : chunk_values) {
                auto& row_elems = row_exprs.emplace_back();
                row_elems.reserve(tuple_vals.size());
                for (const auto& val : tuple_vals) {
                    row_elems.push_back(db_expr::value(val));
                }
                tuple_rows.emplace_back(std::span<const db_expr>(row_elems));
            }
            const auto pred = db_tuple(std::span<const db_expr>(lhs_cols)).in(std::span<const db_tuple>(tuple_rows));
            db_relation_plan::append_and_where(query, pred, table_name, alias);
        }
    };

    if constexpr (!mapping_type::through_join_table) {
        using join_columns_type = typename mapping_type::join_columns_type;
        constexpr auto join_col_count = std::tuple_size_v<join_columns_type>;
        std::array<std::string_view, join_col_count> target_columns{};
        for_each_descriptor<join_columns_type>([&]<typename join_col, std::size_t idx> {
            target_columns[idx] = join_col::referenced.view();
        });

        std::unordered_map<std::string, std::vector<std::size_t>> key_to_owners;
        std::vector<std::vector<db_value>> unique_key_values;
        key_to_owners.reserve(roots.size());
        unique_key_values.reserve(roots.size());
        std::string key_scratch;
        std::vector<db_value> val_scratch;
        for (std::size_t owner_idx = 0; owner_idx < roots.size(); ++owner_idx) {
            if (!extract_join_key<source_type, join_columns_type, true>(roots[owner_idx], key_scratch, &val_scratch)) {
                continue;
            }
            auto [it, inserted] = key_to_owners.try_emplace(key_scratch);
            if (inserted) {
                unique_key_values.push_back(std::move(val_scratch));
            }
            it->second.push_back(owner_idx);
        }
        if (unique_key_values.empty()) {
            co_return;
        }

        const auto target_alias = unqualified_db_name(target_type::table_name());
        entity_rows<target_type> loaded_targets;
        for (std::size_t offset = 0; offset < unique_key_values.size(); offset += max_in_chunk) {
            const auto count = (std::min)(max_in_chunk, unique_key_values.size() - offset);
            const auto chunk = std::span<const std::vector<db_value>>(unique_key_values.data() + offset, count);
            db_query q;
            select_entity<target_type>(q, target_alias);
            append_in_filter(q, target_type::table_name(), target_alias, target_columns, chunk);
            constexpr auto del_col = delete_date_column<target_type>();
            if constexpr (!del_col.empty()) {
                if (!with_deleted) {
                    db_relation_plan::append_and_where(q, db_expr::table_column(target_alias, del_col).is_null(), target_type::table_name(), target_alias);
                }
            }
            if constexpr (relation_type::is_collection) {
                for_each_descriptor<typename target_type::columns_type>([&]<typename col_type, std::size_t> {
                    if constexpr (col_type::options.primary_key_) {
                        q.add_order_by(db_expr::table_column(target_alias, col_type::name.view()), order_direction::asc);
                    }
                });
            }
            auto chunk_rows = co_await runner.template query_mapped<entity_rows<target_type>>(q, db_map_projection<target_type>({}));
            loaded_targets.reserve(loaded_targets.size() + chunk_rows.size());
            for (auto& item : chunk_rows) {
                loaded_targets.push_back(std::move(item));
            }
        }
        if (loaded_targets.empty()) {
            co_return;
        }
        if (!children.empty()) {
            co_await preload_entity_rows<target_type>(runner, loaded_targets, children, with_deleted);
        }
        for (auto& target : loaded_targets) {
            if (!extract_join_key<target_type, join_columns_type, false>(target, key_scratch, nullptr)) {
                continue;
            }
            const auto it = key_to_owners.find(key_scratch);
            if (it == key_to_owners.end()) {
                continue;
            }
            const auto& owner_indices = it->second;
            for (std::size_t pos = 0; pos < owner_indices.size(); ++pos) {
                auto& owner = roots[owner_indices[pos]];
                const bool last_owner = (pos + 1U == owner_indices.size());
                if constexpr (relation_type::is_collection) {
                    auto& collection_value = owner.template ensure_relation_collection<relation_type::name>();
                    collection_value.push_back(last_owner ? std::move(target) : target.clone());
                } else {
                    if (owner.template has_value<relation_type::name>()) {
                        throw conversion_error(conversion_error::code_type::unexpected_row_count, "to-one relation returned more than one target");
                    }
                    owner.template emplace_relation<relation_type::name>() = last_owner ? std::move(target) : target.clone();
                }
            }
        }
        co_return;
    } else {
        using source_cols = typename mapping_type::source_columns_type;
        using target_cols = typename mapping_type::target_columns_type;
        constexpr auto source_col_count = std::tuple_size_v<source_cols>;
        std::array<std::string_view, source_col_count> jt_source_columns{};
        for_each_descriptor<source_cols>([&]<typename join_col, std::size_t idx> {
            jt_source_columns[idx] = join_col::local.view();
        });

        std::unordered_map<std::string, std::vector<std::size_t>> key_to_owners;
        std::vector<std::vector<db_value>> unique_key_values;
        key_to_owners.reserve(roots.size());
        unique_key_values.reserve(roots.size());
        std::string key_scratch;
        std::vector<db_value> val_scratch;
        for (std::size_t owner_idx = 0; owner_idx < roots.size(); ++owner_idx) {
            if (!extract_join_key<source_type, source_cols, false>(roots[owner_idx], key_scratch, &val_scratch)) {
                continue;
            }
            auto [it, inserted] = key_to_owners.try_emplace(key_scratch);
            if (inserted) {
                unique_key_values.push_back(std::move(val_scratch));
            }
            it->second.push_back(owner_idx);
        }
        if (unique_key_values.empty()) {
            co_return;
        }

        std::array<std::string, source_col_count> m2m_aliases{};
        for (std::size_t idx = 0; idx < source_col_count; ++idx) {
            m2m_aliases[idx] = "__ruvia_m2m_";
            append_db_number(m2m_aliases[idx], static_cast<std::uint64_t>(idx));
        }

        struct m2m_edge final {
            std::size_t owner_idx_{0};
            std::size_t target_idx_{0};
        };
        entity_rows<target_type> unique_targets;
        std::unordered_map<std::string, std::size_t> target_pk_map;
        std::vector<std::size_t> target_ref_counts;
        std::vector<m2m_edge> edges;

        std::array<bool, std::tuple_size_v<typename target_type::columns_type>> target_selected{};
        target_selected.fill(true);
        db_entity_row_decoder<target_type> decoder(target_selected);

        for (std::size_t offset = 0; offset < unique_key_values.size(); offset += max_in_chunk) {
            const auto count = (std::min)(max_in_chunk, unique_key_values.size() - offset);
            const auto chunk = std::span<const std::vector<db_value>>(unique_key_values.data() + offset, count);

            db_query q;
            std::vector<db_selection> projections;
            projections.reserve(source_col_count + std::tuple_size_v<typename target_type::columns_type>);
            for_each_descriptor<source_cols>([&]<typename join_col, std::size_t idx> {
                projections.push_back(db_expr::table_column("__ruvia_jt", join_col::local.view()).as(m2m_aliases[idx]));
            });
            for_each_descriptor<typename target_type::columns_type>([&]<typename col_type, std::size_t> {
                projections.push_back(db_expr::table_column("__ruvia_t", col_type::name.view()));
            });
            q.select(projections).from(target_type::table_name(), "__ruvia_t");

            std::optional<db_expr> join_on;
            for_each_descriptor<target_cols>([&]<typename join_col, std::size_t> {
                auto term = db_expr::binary(
                    db_expr::table_column("__ruvia_t", join_col::referenced.view()),
                    db_binary_operator::equal,
                    db_expr::table_column("__ruvia_jt", join_col::local.view()));
                join_on = join_on ? db_expr::binary(*join_on, db_binary_operator::and_, term) : std::move(term);
            });
            q.join(db_join_type::inner, mapping_type::table_name(), "__ruvia_jt", *join_on);
            append_in_filter(q, mapping_type::table_name(), "__ruvia_jt", jt_source_columns, chunk);
            constexpr auto del_col = delete_date_column<target_type>();
            if constexpr (!del_col.empty()) {
                if (!with_deleted) {
                    db_relation_plan::append_and_where(q, db_expr::table_column("__ruvia_t", del_col).is_null(), target_type::table_name(), "__ruvia_t");
                }
            }
            for_each_descriptor<typename target_type::columns_type>([&]<typename col_type, std::size_t> {
                if constexpr (col_type::options.primary_key_) {
                    q.add_order_by(db_expr::table_column("__ruvia_t", col_type::name.view()), order_direction::asc);
                }
            });

            const auto rows = co_await runner.query(q);
            for (const auto& row : rows) {
                key_scratch.clear();
                for_each_descriptor<source_cols>([&]<typename join_col, std::size_t idx> {
                    constexpr auto ref_idx = source_type::template column_index<join_col::referenced>();
                    using source_key_type = typename std::tuple_element_t<ref_idx, typename source_type::columns_type>::value_type;
                    auto owner_part = entity_value_slot<source_key_type>::make_value();
                    decode_db_field(row[idx], owner_part);
                    append_select_in_key_part(key_scratch, owner_part);
                });
                const auto owner_it = key_to_owners.find(key_scratch);
                if (owner_it == key_to_owners.end()) {
                    continue;
                }
                auto target_entity = decoder.decode(row);
                std::size_t target_idx = 0;
                if constexpr (db_primary_key_count<target_type>() > 0) {
                    std::string target_pk;
                    for_each_descriptor<typename target_type::columns_type>([&]<typename col_type, std::size_t> {
                        if constexpr (col_type::options.primary_key_) {
                            append_select_in_key_part(target_pk, target_entity.template get<col_type::name>());
                        }
                    });
                    auto [pk_it, inserted] = target_pk_map.try_emplace(std::move(target_pk), unique_targets.size());
                    if (inserted) {
                        unique_targets.push_back(std::move(target_entity));
                        target_ref_counts.push_back(0);
                    }
                    target_idx = pk_it->second;
                } else {
                    target_idx = unique_targets.size();
                    unique_targets.push_back(std::move(target_entity));
                    target_ref_counts.push_back(0);
                }
                for (const auto owner_idx : owner_it->second) {
                    edges.push_back({owner_idx, target_idx});
                    ++target_ref_counts[target_idx];
                }
            }
        }
        if (unique_targets.empty()) {
            co_return;
        }
        if (!children.empty()) {
            co_await preload_entity_rows<target_type>(runner, unique_targets, children, with_deleted);
        }
        for (const auto& edge : edges) {
            auto& remaining = target_ref_counts[edge.target_idx_];
            auto& collection_value = roots[edge.owner_idx_].template ensure_relation_collection<relation_type::name>();
            if (--remaining == 0) {
                collection_value.push_back(std::move(unique_targets[edge.target_idx_]));
            } else {
                collection_value.push_back(unique_targets[edge.target_idx_].clone());
            }
        }
        co_return;
    }
}

template <typename entity_type>
task<void> preload_entity_rows(db_statement_runner runner, entity_rows<entity_type>& roots, const std::vector<db_preload_node>& nodes, bool with_deleted) {
    if (roots.empty() || nodes.empty()) {
        co_return;
    }
    for (const auto& node : nodes) {
        std::optional<task<void>> step;
        for_each_descriptor<typename entity_type::relations_type>([&]<typename relation_type, std::size_t> {
            if (node.relation_name_ == relation_type::name.view()) {
                step.emplace(preload_single_relation<entity_type, relation_type>(runner, roots, node.children_, with_deleted));
            }
        });
        if (!step) {
            throw std::invalid_argument("unknown database entity relation");
        }
        co_await std::move(*step);
    }
}

[[nodiscard]] inline task<db_exec_result> completed_db_exec_result(std::uint64_t affected_rows) {
    co_return db_result_access::make_exec_result(affected_rows);
}

// Imports each source into `query` and passes the staged items to `consume`
// in one call; small lists stay on the stack.
template <typename source_type, typename import_type, typename consume_type>
void import_db_expressions(std::span<const source_type> sources, import_type&& import_one, consume_type&& consume) {
    using staged_type = std::remove_cvref_t<std::invoke_result_t<import_type&, const source_type&>>;
    static constexpr std::size_t inline_capacity = 16;
    if (sources.size() <= inline_capacity) {
        std::array<staged_type, inline_capacity> imported{};
        for (std::size_t i = 0; i < sources.size(); ++i) {
            imported[i] = import_one(sources[i]);
        }
        consume(std::span<const staged_type>(imported.data(), sources.size()));
        return;
    }
    std::vector<staged_type> imported;
    imported.reserve(sources.size());
    for (const auto& source : sources) {
        imported.push_back(import_one(source));
    }
    consume(std::span<const staged_type>(imported));
}

}  // namespace detail

class db_values_builder final {
public:
    explicit db_values_builder(argument_list<std::string_view> column_list) {
        const auto columns = column_list.span();
        if (columns.empty()) {
            throw std::invalid_argument("db_values_builder requires at least one column");
        }
        columns_.reserve(columns.size());
        for (const auto column : columns) {
            columns_.emplace_back(column);
        }
    }

    db_values_builder& row(argument_list<db_expr> values) & RUVIA_LIFETIMEBOUND {
        if (values.span().size() != columns_.size()) {
            throw std::invalid_argument("db_values_builder row width differs from column count");
        }
        query_.values(values.span());
        return *this;
    }
    db_values_builder&& row(argument_list<db_expr> values) && RUVIA_LIFETIMEBOUND {
        return std::move(row(values.span()));
    }

    [[nodiscard]] const db_query& query() const& noexcept RUVIA_LIFETIMEBOUND {
        return query_;
    }
    const db_query& query() const&& = delete;
    [[nodiscard]] db_query take_query() && noexcept {
        return std::move(query_);
    }
    db_query take_query() & = delete;
    [[nodiscard]] std::span<const std::string> columns() const& noexcept RUVIA_LIFETIMEBOUND {
        return columns_;
    }
    std::span<const std::string> columns() const&& = delete;
    [[nodiscard]] std::vector<std::string> take_columns() && noexcept {
        return std::exchange(columns_, {});
    }
    std::vector<std::string> take_columns() & = delete;

private:
    db_query query_;
    std::vector<std::string> columns_;
};

namespace detail {

template <db_mapped_value scalar_type>
struct db_map_scalar final {
    std::optional<scalar_type> operator()(db_rows&& rows) const {
        if (rows.empty()) {
            return std::nullopt;
        }
        if (rows[0].size() == 0) {
            throw conversion_error(conversion_error::code_type::missing_column, "database scalar result has no column");
        }
        const auto field = rows[0][std::size_t{0}];
        if (field.is_null()) {
            return std::nullopt;
        }
        auto out = entity_value_slot<scalar_type>::make_value();
        detail::decode_db_field(field, out);
        return out;
    }
};
template <db_mapped_value scalar_type>
struct db_map_scalars final {
    std::vector<scalar_type> operator()(db_rows&& rows) const {
        std::vector<scalar_type> result;
        result.reserve(rows.size());
        for (std::size_t row_index = 0; row_index < rows.size(); ++row_index) {
            if (rows[row_index].size() == 0) {
                throw conversion_error(conversion_error::code_type::missing_column, "database scalar result has no column");
            }
            const auto field = rows[row_index][std::size_t{0}];
            if (field.is_null()) {
                throw conversion_error(conversion_error::code_type::unexpected_null, "database scalar column is NULL");
            }
            auto out = entity_value_slot<scalar_type>::make_value();
            detail::decode_db_field(field, out);
            result.push_back(std::move(out));
        }
        return result;
    }
};
template <typename e_type, typename mapper_type>
struct db_map_raw_and_entities final {
    mapper_type mapper_;
    std::pair<entity_rows<e_type>, db_rows> operator()(db_rows&& rows) const {
        auto entities = mapper_(rows);
        return {std::move(entities), std::move(rows)};
    }
};
struct db_selected_projection final {
    db_selected_projection() = default;
    [[nodiscard]] bool empty() const noexcept {
        return columns_.empty() && !wildcard_;
    }
    std::vector<std::string> columns_;
    bool wildcard_{false};
};
// Wildcards stay in the AST; only explicit result names are tracked for mapping.
db_selected_projection apply_projection(db_query& query, std::span<const db_selection> selection, std::string_view qualifier, bool returning = false, std::string_view root_table = {}, const db_selected_projection* previous = nullptr);
[[nodiscard]] std::string format_truncate_table(std::string_view table, db_driver driver);

void apply_entity_upsert(db_query& query, std::span<const db_column_info> entity_columns, std::span<db_assignment> updates, std::span<const std::string_view> inserted_columns, const db_conflict_options& options, db_driver driver, std::string_view table, std::string_view qualifier, std::string_view update_date, std::string_view version);

template <typename entity_type>
void apply_entity_upsert(db_query& query, std::span<const std::string_view> inserted_columns, const db_conflict_options& options, db_driver driver, std::string_view qualifier) {
    std::array<db_assignment, std::tuple_size_v<typename entity_type::columns_type>> updates{};
    apply_entity_upsert(query, db_entity_columns<entity_type>, updates, inserted_columns, options, driver, entity_type::table_name(), qualifier, update_date_column<entity_type>(), version_column<entity_type>());
}

}  // namespace detail

template <typename entity_type>
class db_query_builder final {
public:
    db_query_builder(const db_query_builder&) = delete;
    db_query_builder& operator=(const db_query_builder&) = delete;
    db_query_builder(db_query_builder&&) noexcept = default;
    db_query_builder& operator=(db_query_builder&&) = delete;

    db_query_builder& select(argument_list<db_selection> field_list) & RUVIA_LIFETIMEBOUND {
        const auto fields_value = field_list.span();
        require_no_join_hydration();
        for (const auto& field : fields_value) {
            if (!field.has_expression() && !field.is_wildcard()) {
                detail::require_db_column(detail::db_entity_columns<entity_type>, field.column_);
            }
        }
        selected_ = detail::apply_projection(query_, fields_value, alias_, false, entity_type::table_name());
        return *this;
    }
    db_query_builder&& select(argument_list<db_selection> field_list) && RUVIA_LIFETIMEBOUND {
        return std::move(select(field_list.span()));
    }
    db_query_builder& select(const db_expr& expression, borrowed_text alias_name) & RUVIA_LIFETIMEBOUND {
        return select({expression.as(alias_name)});
    }
    db_query_builder&& select(const db_expr& expression, borrowed_text alias_name) && RUVIA_LIFETIMEBOUND {
        return std::move(select(expression, alias_name));
    }
    db_query_builder& add_select(argument_list<db_selection> field_list) & RUVIA_LIFETIMEBOUND {
        const auto fields_value = field_list.span();
        require_no_join_hydration();
        if (fields_value.empty()) {
            throw std::invalid_argument("add_select requires at least one field");
        }
        for (const auto& field : fields_value) {
            if (!field.has_expression() && !field.is_wildcard()) {
                detail::require_db_column(detail::db_entity_columns<entity_type>, field.column_);
            }
        }
        detail::db_selected_projection implicit;
        const auto* previous = &selected_;
        if (selected_.empty()) {
            implicit.columns_.reserve(column_capacity);
            detail::for_each_descriptor<typename entity_type::columns_type>([&]<typename c_type, std::size_t> {
                implicit.columns_.emplace_back(c_type::name.view());
            });
            previous = &implicit;
        }
        selected_ = detail::apply_projection(query_, fields_value, alias_, false, entity_type::table_name(), previous);
        return *this;
    }
    db_query_builder&& add_select(argument_list<db_selection> field_list) && RUVIA_LIFETIMEBOUND {
        return std::move(add_select(field_list.span()));
    }
    db_query_builder& add_select(const db_expr& expression, borrowed_text alias_name) & RUVIA_LIFETIMEBOUND {
        return add_select({expression.as(alias_name)});
    }
    db_query_builder&& add_select(const db_expr& expression, borrowed_text alias_name) && RUVIA_LIFETIMEBOUND {
        return std::move(add_select(expression, alias_name));
    }
    db_query_builder& from_nothing() & RUVIA_LIFETIMEBOUND {
        require_plain_projection();
        query_.clear_source();
        return *this;
    }
    db_query_builder&& from_nothing() && RUVIA_LIFETIMEBOUND {
        return std::move(from_nothing());
    }
    template <typename joined_type>
    db_query_builder& join(db_join_type type, std::string_view alias, const db_predicate& on = {}) & RUVIA_LIFETIMEBOUND {
        static_assert(db_entity<joined_type>, "SQL joins require a DB entity");
        query_.join(type, joined_type::table_name(), alias, detail::import_join_predicate<joined_type, entity_type>(query_, on, alias_, alias));
        return *this;
    }
    template <typename joined_type>
    db_query_builder&& join(db_join_type type, std::string_view alias, const db_predicate& on = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(join<joined_type>(type, alias, on));
    }
    template <typename joined_type>
    db_query_builder& join_using(db_join_type type, std::string_view alias, argument_list<std::string_view> using_columns) & RUVIA_LIFETIMEBOUND {
        static_assert(db_entity<joined_type>, "SQL joins require a DB entity");
        query_.join_using(type, joined_type::table_name(), alias, using_columns.span());
        return *this;
    }
    template <typename joined_type>
    db_query_builder&& join_using(db_join_type type, std::string_view alias, argument_list<std::string_view> using_columns) && RUVIA_LIFETIMEBOUND {
        return std::move(join_using<joined_type>(type, alias, using_columns.span()));
    }
    template <typename source>
    db_query_builder& join(db_join_type type, const db_query_builder<source>& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {}) & RUVIA_LIFETIMEBOUND {
        source_value.require_plain_projection();
        std::optional<db_query> scratch;
        query_.join(type, source_value.target(scratch), alias, detail::import_join_predicate<source, entity_type>(query_, on, alias_, alias), options);
        return *this;
    }
    template <typename source>
    db_query_builder&& join(db_join_type type, const db_query_builder<source>& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(join(type, source_value, alias, on, options));
    }
    db_query_builder& join(db_join_type type, const db_query& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {}) & RUVIA_LIFETIMEBOUND {
        query_.join(type, source_value, alias, on.expression(query_, entity_type::table_name(), alias_), options);
        return *this;
    }
    db_query_builder&& join(db_join_type type, const db_query& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(join(type, source_value, alias, on, options));
    }
    db_query_builder& join_cte(db_join_type type, std::string_view name, std::string_view alias, const db_predicate& on = {}) & RUVIA_LIFETIMEBOUND {
        query_.join(type, name, alias, on.expression(query_, entity_type::table_name(), alias_));
        return *this;
    }
    db_query_builder&& join_cte(db_join_type type, std::string_view name, std::string_view alias, const db_predicate& on = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(join_cte(type, name, alias, on));
    }
    db_query_builder& join_cte_using(db_join_type type, std::string_view name, std::string_view alias, argument_list<std::string_view> using_columns) & RUVIA_LIFETIMEBOUND {
        query_.join_using(type, name, alias, using_columns.span());
        return *this;
    }
    db_query_builder&& join_cte_using(db_join_type type, std::string_view name, std::string_view alias, argument_list<std::string_view> using_columns) && RUVIA_LIFETIMEBOUND {
        return std::move(join_cte_using(type, name, alias, using_columns.span()));
    }
    db_query_builder& left_join(std::string_view relation, std::string_view alias, const db_predicate& condition = {}) & RUVIA_LIFETIMEBOUND {
        detail::db_relation_plan::template join_relation<entity_type>(query_, alias_, relation, alias, db_join_type::left, condition.expression(query_, entity_type::table_name(), alias_));
        return *this;
    }
    db_query_builder&& left_join(std::string_view relation, std::string_view alias, const db_predicate& condition = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(left_join(relation, alias, condition));
    }
    db_query_builder& inner_join(std::string_view relation, std::string_view alias, const db_predicate& condition = {}) & RUVIA_LIFETIMEBOUND {
        detail::db_relation_plan::template join_relation<entity_type>(query_, alias_, relation, alias, db_join_type::inner, condition.expression(query_, entity_type::table_name(), alias_));
        return *this;
    }
    db_query_builder&& inner_join(std::string_view relation, std::string_view alias, const db_predicate& condition = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(inner_join(relation, alias, condition));
    }
    template <typename joined_type>
    db_query_builder& left_join(std::string_view alias, const db_predicate& on = {}) & RUVIA_LIFETIMEBOUND {
        return join<joined_type>(db_join_type::left, alias, on);
    }
    template <typename joined_type>
    db_query_builder&& left_join(std::string_view alias, const db_predicate& on = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(left_join<joined_type>(alias, on));
    }
    template <typename joined_type>
    db_query_builder& inner_join(std::string_view alias, const db_predicate& on = {}) & RUVIA_LIFETIMEBOUND {
        return join<joined_type>(db_join_type::inner, alias, on);
    }
    template <typename joined_type>
    db_query_builder&& inner_join(std::string_view alias, const db_predicate& on = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(inner_join<joined_type>(alias, on));
    }
    template <typename source>
    db_query_builder& left_join(const db_query_builder<source>& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {}) & RUVIA_LIFETIMEBOUND {
        return join(db_join_type::left, source_value, alias, on, options);
    }
    template <typename source>
    db_query_builder&& left_join(const db_query_builder<source>& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(left_join(source_value, alias, on, options));
    }
    template <typename source>
    db_query_builder& inner_join(const db_query_builder<source>& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {}) & RUVIA_LIFETIMEBOUND {
        return join(db_join_type::inner, source_value, alias, on, options);
    }
    template <typename source>
    db_query_builder&& inner_join(const db_query_builder<source>& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(inner_join(source_value, alias, on, options));
    }
    db_query_builder& left_join(const db_query& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {}) & RUVIA_LIFETIMEBOUND {
        return join(db_join_type::left, source_value, alias, on, options);
    }
    db_query_builder&& left_join(const db_query& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(left_join(source_value, alias, on, options));
    }
    db_query_builder& inner_join(const db_query& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {}) & RUVIA_LIFETIMEBOUND {
        return join(db_join_type::inner, source_value, alias, on, options);
    }
    db_query_builder&& inner_join(const db_query& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(inner_join(source_value, alias, on, options));
    }
    template <fixed_string... paths>
        requires(sizeof...(paths) > 0)
    db_query_builder& with() & RUVIA_LIFETIMEBOUND {
        static_assert((detail::db_has_relation_path<entity_type, paths>() && ...), "unknown database entity relation");
        if (query_.has_writes()) {
            throw std::invalid_argument("write CTEs require flat result mapping");
        }
        (preloads_.template add<entity_type>(paths.view()), ...);
        return *this;
    }
    template <fixed_string... paths>
        requires(sizeof...(paths) > 0)
    db_query_builder&& with() && RUVIA_LIFETIMEBOUND {
        return std::move(with<paths...>());
    }
    template <fixed_string... paths>
        requires(sizeof...(paths) > 0)
    db_query_builder& with(db_relation_reference<entity_type, paths>...) & RUVIA_LIFETIMEBOUND {
        return with<paths...>();
    }
    template <fixed_string... paths>
        requires(sizeof...(paths) > 0)
    db_query_builder&& with(db_relation_reference<entity_type, paths>... refs) && RUVIA_LIFETIMEBOUND {
        return std::move(with(refs...));
    }
    db_query_builder& with_relations(argument_list<std::string_view> paths) & RUVIA_LIFETIMEBOUND {
        if (query_.has_writes()) {
            throw std::invalid_argument("write CTEs require flat result mapping");
        }
        for (const auto path : paths.span()) {
            preloads_.template add<entity_type>(path);
        }
        return *this;
    }
    db_query_builder&& with_relations(argument_list<std::string_view> paths) && RUVIA_LIFETIMEBOUND {
        return std::move(with_relations(paths.span()));
    }
    template <typename source_type>
        requires requires(const source_type& source) {
            { source.query() } -> std::same_as<const db_query&>;
        }
    db_query_builder& with(std::string_view name, const source_type& source, const db_cte_options& options = {}) & RUVIA_LIFETIMEBOUND {
        return with(name, source.query(), options);
    }
    template <typename source_type>
        requires requires(const source_type& source) {
            { source.query() } -> std::same_as<const db_query&>;
        }
    db_query_builder&& with(std::string_view name, const source_type& source, const db_cte_options& options = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(with(name, source, options));
    }
    db_query_builder& with(std::string_view name, const db_query& source_value, const db_cte_options& options = {}) & RUVIA_LIFETIMEBOUND {
        if (source_value.has_writes()) {
            require_plain_projection();
        }
        query_.with(name, source_value, options);
        return *this;
    }
    db_query_builder&& with(std::string_view name, const db_query& source_value, const db_cte_options& options = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(with(name, source_value, options));
    }
    db_query_builder& with(std::string_view name, const db_values_builder& values) & RUVIA_LIFETIMEBOUND {
        query_.with_columns(name, values.query(), detail::db_cte_materialization::default_, values.columns());
        return *this;
    }
    db_query_builder&& with(std::string_view name, const db_values_builder& values) && RUVIA_LIFETIMEBOUND {
        return std::move(with(name, values));
    }
    db_query_builder& from_cte(std::string_view name) & RUVIA_LIFETIMEBOUND {
        require_plain_projection();
        query_.from(name, alias_);
        return *this;
    }
    db_query_builder&& from_cte(std::string_view name) && RUVIA_LIFETIMEBOUND {
        return std::move(from_cte(name));
    }
    // Borrows the flat AST, without applying execution-time soft-delete filtering.
    // Copies the source values AST before returning, so the view's lifetime ends at this call.
    // Composition entry points below (subquery, exists, join, combine, and the
    // write builder's update_from / delete_using / insert_from) embed the
    // filtered query, so soft-deleted rows never leak through a nested source.
    [[nodiscard]] const db_query& query() const& RUVIA_LIFETIMEBOUND {
        require_plain_projection();
        return query_;
    }
    const db_query& query() const&& = delete;
    [[nodiscard]] db_expr subquery() const {
        require_plain_projection();
        std::optional<db_query> scratch;
        return db_expr::subquery(target(scratch));
    }
    [[nodiscard]] db_predicate exists() const {
        require_plain_projection();
        std::optional<db_query> scratch;
        return db_predicate::exists(target(scratch));
    }
    [[nodiscard]] db_predicate not_exists() const {
        require_plain_projection();
        std::optional<db_query> scratch;
        return db_predicate::not_exists(target(scratch));
    }
    template <typename source>
    db_query_builder& combine(db_set_operation operation, const db_query_builder<source>& source_value) & RUVIA_LIFETIMEBOUND {
        require_plain_projection();
        source_value.require_plain_projection();
        std::optional<db_query> scratch;
        query_.combine(operation, source_value.target(scratch));
        return *this;
    }
    template <typename source>
    db_query_builder&& combine(db_set_operation operation, const db_query_builder<source>& source_value) && RUVIA_LIFETIMEBOUND {
        return std::move(combine(operation, source_value));
    }
    db_query_builder& group_by(argument_list<db_expr> expressions) & RUVIA_LIFETIMEBOUND {
        detail::import_db_expressions(expressions.span(), [this](const db_expr& expression) {
            return db_expr(import_entity_expression(expression));
        }, [this](std::span<const db_expr> imported) {
            query_.group_by(imported);
        });
        return *this;
    }
    db_query_builder&& group_by(argument_list<db_expr> expressions) && RUVIA_LIFETIMEBOUND {
        return std::move(group_by(expressions.span()));
    }
    db_query_builder& add_group_by(argument_list<db_expr> expressions) & RUVIA_LIFETIMEBOUND {
        for (const auto& expression : expressions.span()) {
            query_.add_group_by(import_entity_expression(expression));
        }
        return *this;
    }
    db_query_builder&& add_group_by(argument_list<db_expr> expressions) && RUVIA_LIFETIMEBOUND {
        return std::move(add_group_by(expressions.span()));
    }
    db_query_builder& having(const db_predicate& predicate) & RUVIA_LIFETIMEBOUND {
        query_.having(predicate.expression(query_, entity_type::table_name(), alias_));
        return *this;
    }
    db_query_builder&& having(const db_predicate& predicate) && RUVIA_LIFETIMEBOUND {
        return std::move(having(predicate));
    }
    db_query_builder& and_having(const db_predicate& predicate) & RUVIA_LIFETIMEBOUND {
        query_.and_having(predicate.expression(query_, entity_type::table_name(), alias_));
        return *this;
    }
    db_query_builder&& and_having(const db_predicate& predicate) && RUVIA_LIFETIMEBOUND {
        return std::move(and_having(predicate));
    }
    db_query_builder& or_having(const db_predicate& predicate) & RUVIA_LIFETIMEBOUND {
        query_.or_having(predicate.expression(query_, entity_type::table_name(), alias_));
        return *this;
    }
    db_query_builder&& or_having(const db_predicate& predicate) && RUVIA_LIFETIMEBOUND {
        return std::move(or_having(predicate));
    }
    db_query_builder& order_by(const db_expr& expression, order_direction direction = order_direction::asc, db_nulls_order nulls = db_nulls_order::default_) & RUVIA_LIFETIMEBOUND {
        query_.order_by(expression.expression(query_, entity_type::table_name(), alias_), direction, nulls);
        return *this;
    }
    db_query_builder&& order_by(const db_expr& expression, order_direction direction = order_direction::asc, db_nulls_order nulls = db_nulls_order::default_) && RUVIA_LIFETIMEBOUND {
        return std::move(order_by(expression, direction, nulls));
    }
    db_query_builder& add_order_by(const db_expr& expression, order_direction direction = order_direction::asc, db_nulls_order nulls = db_nulls_order::default_) & RUVIA_LIFETIMEBOUND {
        query_.add_order_by(expression.expression(query_, entity_type::table_name(), alias_), direction, nulls);
        return *this;
    }
    db_query_builder&& add_order_by(const db_expr& expression, order_direction direction = order_direction::asc, db_nulls_order nulls = db_nulls_order::default_) && RUVIA_LIFETIMEBOUND {
        return std::move(add_order_by(expression, direction, nulls));
    }
    template <typename term_type>
        requires std::same_as<std::remove_cvref_t<term_type>, db_order_term>
    db_query_builder& order_by(term_type&& term) & RUVIA_LIFETIMEBOUND {
        return order_by(term.expression_, term.direction_, term.nulls_);
    }
    template <typename term_type>
        requires std::same_as<std::remove_cvref_t<term_type>, db_order_term>
    db_query_builder&& order_by(term_type&& term) && RUVIA_LIFETIMEBOUND {
        return std::move(order_by(term));
    }
    db_query_builder& order_by(argument_list<db_order_term> term_list) & RUVIA_LIFETIMEBOUND {
        const auto terms = term_list.span();
        for (const auto& term : terms) {
            if (term.expression_.empty()) {
                throw std::invalid_argument("cannot evaluate an empty database expression");
            }
        }
        query_.clear_order();
        for (const auto& term : terms) {
            add_order_by(term);
        }
        return *this;
    }
    db_query_builder&& order_by(argument_list<db_order_term> term_list) && RUVIA_LIFETIMEBOUND {
        return std::move(order_by(term_list.span()));
    }
    template <typename term_type>
        requires std::same_as<std::remove_cvref_t<term_type>, db_order_term>
    db_query_builder& add_order_by(term_type&& term) & RUVIA_LIFETIMEBOUND {
        return add_order_by(term.expression_, term.direction_, term.nulls_);
    }
    template <typename term_type>
        requires std::same_as<std::remove_cvref_t<term_type>, db_order_term>
    db_query_builder&& add_order_by(term_type&& term) && RUVIA_LIFETIMEBOUND {
        return std::move(add_order_by(term));
    }
    db_query_builder& add_order_by(argument_list<db_order_term> term_list) & RUVIA_LIFETIMEBOUND {
        for (const auto& term : term_list.span()) {
            add_order_by(term);
        }
        return *this;
    }
    db_query_builder&& add_order_by(argument_list<db_order_term> term_list) && RUVIA_LIFETIMEBOUND {
        return std::move(add_order_by(term_list.span()));
    }
    db_query_builder& distinct(db_set_quantifier quantifier = db_set_quantifier::distinct) & RUVIA_LIFETIMEBOUND {
        query_.distinct(quantifier);
        return *this;
    }
    db_query_builder&& distinct(db_set_quantifier quantifier = db_set_quantifier::distinct) && RUVIA_LIFETIMEBOUND {
        return std::move(distinct(quantifier));
    }
    db_query_builder& where(const db_predicate& predicate) & RUVIA_LIFETIMEBOUND {
        query_.where(predicate.expression(query_, entity_type::table_name(), alias_));
        return *this;
    }
    db_query_builder&& where(const db_predicate& predicate) && RUVIA_LIFETIMEBOUND {
        return std::move(where(predicate));
    }
    db_query_builder& and_where(const db_predicate& predicate) & RUVIA_LIFETIMEBOUND {
        query_.and_where(predicate.expression(query_, entity_type::table_name(), alias_));
        return *this;
    }
    db_query_builder&& and_where(const db_predicate& predicate) && RUVIA_LIFETIMEBOUND {
        return std::move(and_where(predicate));
    }
    db_query_builder& or_where(const db_predicate& predicate) & RUVIA_LIFETIMEBOUND {
        query_.or_where(predicate.expression(query_, entity_type::table_name(), alias_));
        return *this;
    }
    db_query_builder&& or_where(const db_predicate& predicate) && RUVIA_LIFETIMEBOUND {
        return std::move(or_where(predicate));
    }
    db_query_builder& clear_where() & RUVIA_LIFETIMEBOUND {
        query_.clear_where();
        return *this;
    }
    db_query_builder&& clear_where() && RUVIA_LIFETIMEBOUND {
        return std::move(clear_where());
    }
    db_query_builder& clear_order() & RUVIA_LIFETIMEBOUND {
        query_.clear_order();
        return *this;
    }
    db_query_builder&& clear_order() && RUVIA_LIFETIMEBOUND {
        return std::move(clear_order());
    }
    db_query_builder& offset(std::optional<query_row_count> count) & RUVIA_LIFETIMEBOUND {
        query_.offset(count);
        return *this;
    }
    db_query_builder&& offset(std::optional<query_row_count> count) && RUVIA_LIFETIMEBOUND {
        return std::move(offset(count));
    }
    db_query_builder& limit(std::optional<query_row_count> count) & RUVIA_LIFETIMEBOUND {
        query_.limit(count);
        return *this;
    }
    db_query_builder&& limit(std::optional<query_row_count> count) && RUVIA_LIFETIMEBOUND {
        return std::move(limit(count));
    }
    db_query_builder& with_deleted(db_soft_delete_filter filter = db_soft_delete_filter::include_deleted) & noexcept RUVIA_LIFETIMEBOUND {
        with_deleted_ = filter == db_soft_delete_filter::include_deleted;
        return *this;
    }
    db_query_builder&& with_deleted(db_soft_delete_filter filter = db_soft_delete_filter::include_deleted) && noexcept RUVIA_LIFETIMEBOUND {
        return std::move(with_deleted(filter));
    }
    db_query_builder& left_join_and_select(std::string_view relation, std::string_view alias, const db_predicate& condition = {}) & RUVIA_LIFETIMEBOUND {
        return join_and_select(relation, alias, db_join_type::left, condition.expression(query_, entity_type::table_name(), alias_));
    }
    db_query_builder&& left_join_and_select(std::string_view relation, std::string_view alias, const db_predicate& condition = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(left_join_and_select(relation, alias, condition));
    }
    db_query_builder& inner_join_and_select(std::string_view relation, std::string_view alias, const db_predicate& condition = {}) & RUVIA_LIFETIMEBOUND {
        return join_and_select(relation, alias, db_join_type::inner, condition.expression(query_, entity_type::table_name(), alias_));
    }
    db_query_builder&& inner_join_and_select(std::string_view relation, std::string_view alias, const db_predicate& condition = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(inner_join_and_select(relation, alias, condition));
    }
    db_query_builder& cache(const db_cache_options& options = {}) & RUVIA_LIFETIMEBOUND {
        query_.cache(options);
        return *this;
    }
    db_query_builder&& cache(const db_cache_options& options = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(cache(options));
    }
    db_query_builder& lock(const db_lock_options& options) & RUVIA_LIFETIMEBOUND {
        query_.lock(options);
        return *this;
    }
    db_query_builder&& lock(const db_lock_options& options) && RUVIA_LIFETIMEBOUND {
        return std::move(lock(options));
    }
    db_query_builder& clear_lock() & RUVIA_LIFETIMEBOUND {
        query_.clear_lock();
        return *this;
    }
    db_query_builder&& clear_lock() && RUVIA_LIFETIMEBOUND {
        return std::move(clear_lock());
    }

    template <typename output_type = entity_type>
    [[nodiscard]] task<entity_rows<output_type>> get_many() const {
        auto mapper = projection_mapper<output_type>();
        std::optional<db_query> active_query;
        const auto& target_query = target(active_query);
        if constexpr (std::same_as<output_type, entity_type>) {
            if (hydrates_joins() || hydrates_preloads()) {
                auto prepared = prepare_relation_query(target_query);
                const auto& effective = prepared ? *prepared : target_query;
                if (hydrates_preloads()) {
                    return run_many_with_preload(runner_, effective.clone(), hydrates_joins() ? std::optional(relations_->clone()) : std::nullopt, std::move(mapper), preloads_, with_deleted_);
                }
                return runner_.template query_mapped<entity_rows<entity_type>>(effective, detail::db_map_related_entities<entity_type>{relations_->clone()});
            }
        }
        return runner_.template query_mapped<entity_rows<output_type>>(target_query, std::move(mapper));
    }
    template <typename output_type = entity_type>
    [[nodiscard]] task<std::optional<output_type>> get_first() const {
        auto mapper = projection_mapper<output_type>();
        auto query = single_row_query();
        if constexpr (std::same_as<output_type, entity_type>) {
            if (hydrates_joins() || hydrates_preloads()) {
                auto prepared = prepare_relation_query(query);
                const auto& effective = prepared ? *prepared : query;
                if (hydrates_preloads()) {
                    return run_first_with_preload(runner_, effective.clone(), hydrates_joins() ? std::optional(relations_->clone()) : std::nullopt, std::move(mapper), preloads_, with_deleted_);
                }
                return runner_.template query_mapped<std::optional<entity_type>>(effective, detail::db_map_first_related_entity<entity_type>{relations_->clone()});
            }
        }
        return runner_.template query_mapped<std::optional<output_type>>(query, detail::db_map_first_projection<output_type>{std::move(mapper)});
    }
    [[nodiscard]] task<db_rows> get_raw_many() const {
        std::optional<db_query> active_query;
        const auto& target_query = target(active_query);
        return runner_.query(target_query);
    }
    template <typename output_type = entity_type>
    [[nodiscard]] task<std::pair<entity_rows<output_type>, db_rows>> get_raw_and_entities() const {
        std::optional<db_query> active_query;
        const auto& target_query = target(active_query);
        using result_type = std::pair<entity_rows<output_type>, db_rows>;
        if constexpr (std::same_as<output_type, entity_type>) {
            if (hydrates_joins() || hydrates_preloads()) {
                auto prepared = prepare_relation_query(target_query);
                const auto& effective = prepared ? *prepared : target_query;
                if (hydrates_preloads()) {
                    auto mapper = projection_mapper<entity_type>(true);
                    return run_raw_with_preload(runner_, effective.clone(), hydrates_joins() ? std::optional(relations_->clone()) : std::nullopt, std::move(mapper), preloads_, with_deleted_);
                }
                using mapper_type = detail::db_map_related_entities<entity_type>;
                return runner_.template query_mapped<result_type>(effective, detail::db_map_raw_and_entities<output_type, mapper_type>{{relations_->clone()}});
            }
        }
        auto mapper = projection_mapper<output_type>(true);
        return runner_.template query_mapped<result_type>(target_query, detail::db_map_raw_and_entities<output_type, decltype(mapper)>{std::move(mapper)});
    }
    // Scalars own all decoded data; get_scalar returns nullopt for no row or
    // SQL NULL, while get_scalars rejects NULL rows. Arrays remain one-dimensional.
    template <db_mapped_value scalar_type>
    [[nodiscard]] task<std::optional<scalar_type>> get_scalar() const {
        auto query = single_row_query();
        return runner_.template query_mapped<std::optional<scalar_type>>(query, detail::db_map_scalar<scalar_type>{});
    }
    template <db_mapped_value scalar_type>
    [[nodiscard]] task<std::vector<scalar_type>> get_scalars() const {
        std::optional<db_query> active_query;
        const auto& target_query = target(active_query);
        return runner_.template query_mapped<std::vector<scalar_type>>(target_query, detail::db_map_scalars<scalar_type>{});
    }
    [[nodiscard]] task<db_stream_result> stream() const {
        runner_.require_streamable();
        auto statement = compile();
        auto sql = std::move(statement).take_sql();
        auto params = std::move(statement).take_params();
        return runner_.query_stream_prepared(std::move(sql), std::move(params));
    }
    [[nodiscard]] task<std::uint64_t> get_count() const {
        const auto count = count_query();
        return runner_.template query_mapped<std::uint64_t>(count, detail::db_map_count{});
    }
    [[nodiscard]] task<bool> get_exists() const {
        auto source_value = unpaged_source();
        db_query query;
        query.select(db_expr(query.alias(query.exists(std::move(source_value)), "exists")));
        query.copy_cache(query_, detail::db_cache_shape::exists);
        return runner_.template query_mapped<bool>(query, detail::db_map_exists{});
    }
    template <typename output_type = entity_type>
    [[nodiscard]] task<std::pair<entity_rows<output_type>, std::uint64_t>> get_many_and_count() const {
        if (query_.has_writes()) {
            throw std::invalid_argument("get_many_and_count cannot execute a write CTE twice");
        }
        auto mapper = projection_mapper<output_type>();
        std::optional<db_query> active_query;
        const auto& target_query = target(active_query);
        auto count = count_query();
        if constexpr (std::same_as<output_type, entity_type>) {
            if (hydrates_joins() || hydrates_preloads()) {
                auto prepared = prepare_relation_query(target_query);
                const auto& effective = prepared ? *prepared : target_query;
                if (hydrates_preloads()) {
                    return run_many_and_count_with_preload(runner_, effective.clone(), std::move(count), hydrates_joins() ? std::optional(relations_->clone()) : std::nullopt, std::move(mapper), preloads_, with_deleted_);
                }
                return runner_.template query_mapped_and_count<entity_rows<entity_type>>(effective, count, detail::db_map_related_entities<entity_type>{relations_->clone()});
            }
        }
        return runner_.template query_mapped_and_count<entity_rows<output_type>>(target_query, count, std::move(mapper));
    }
    [[nodiscard]] db_statement compile() const {
        std::optional<db_query> active_query;
        const auto& target_query = target(active_query);
        auto prepared = prepare_relation_query(target_query);
        return (prepared ? *prepared : target_query).compile(runner_.query_driver());
    }

private:
    static constexpr std::size_t column_capacity = std::tuple_size_v<typename entity_type::columns_type>;
    friend class db_repository<entity_type>;
    template <typename>
    friend class db_query_builder;
    template <typename>
    friend class db_write_query_builder;
    template <typename>
    friend class pg_query_builder;
    template <typename>
    friend class pg_write_query_builder;
    void require_plain_projection() const {
        if (hydrates()) {
            throw std::invalid_argument("explicit projections and subqueries require joins without relation hydration");
        }
    }
    void require_no_join_hydration() const {
        if (hydrates_joins()) {
            throw std::invalid_argument("explicit projections and subqueries require joins without relation hydration");
        }
    }
    [[nodiscard]] static task<entity_rows<entity_type>> run_many_with_preload(db_statement_runner runner, db_query target_query, std::optional<detail::db_relation_plan> join_plan, detail::db_map_projection<entity_type> mapper, detail::db_preload_plan preloads, bool with_deleted) {
        auto roots = join_plan
            ? co_await runner.template query_mapped<entity_rows<entity_type>>(target_query, detail::db_map_related_entities<entity_type>{std::move(*join_plan)})
            : co_await runner.template query_mapped<entity_rows<entity_type>>(target_query, std::move(mapper));
        co_await detail::preload_entity_rows<entity_type>(runner, roots, preloads.nodes(), with_deleted);
        co_return roots;
    }
    [[nodiscard]] static task<std::optional<entity_type>> run_first_with_preload(db_statement_runner runner, db_query query, std::optional<detail::db_relation_plan> join_plan, detail::db_map_projection<entity_type> mapper, detail::db_preload_plan preloads, bool with_deleted) {
        auto one = join_plan
            ? co_await runner.template query_mapped<std::optional<entity_type>>(query, detail::db_map_first_related_entity<entity_type>{std::move(*join_plan)})
            : co_await runner.template query_mapped<std::optional<entity_type>>(query, detail::db_map_first_projection<entity_type>{std::move(mapper)});
        if (one.has_value()) {
            auto single = detail::db_result_access::make_entity_rows<entity_type>(1);
            single.push_back(std::move(*one));
            co_await detail::preload_entity_rows<entity_type>(runner, single, preloads.nodes(), with_deleted);
            one.emplace(std::move(single[0]));
        }
        co_return one;
    }
    [[nodiscard]] static task<std::pair<entity_rows<entity_type>, db_rows>> run_raw_with_preload(db_statement_runner runner, db_query target_query, std::optional<detail::db_relation_plan> join_plan, detail::db_map_projection<entity_type> mapper, detail::db_preload_plan preloads, bool with_deleted) {
        auto result_pair = join_plan
            ? co_await runner.template query_mapped<std::pair<entity_rows<entity_type>, db_rows>>(target_query, detail::db_map_raw_and_entities<entity_type, detail::db_map_related_entities<entity_type>>{{std::move(*join_plan)}})
            : co_await runner.template query_mapped<std::pair<entity_rows<entity_type>, db_rows>>(target_query, detail::db_map_raw_and_entities<entity_type, detail::db_map_projection<entity_type>>{std::move(mapper)});
        co_await detail::preload_entity_rows<entity_type>(runner, result_pair.first, preloads.nodes(), with_deleted);
        co_return result_pair;
    }
    [[nodiscard]] static task<std::pair<entity_rows<entity_type>, std::uint64_t>> run_many_and_count_with_preload(db_statement_runner runner, db_query target_query, db_query count_query_value, std::optional<detail::db_relation_plan> join_plan, detail::db_map_projection<entity_type> mapper, detail::db_preload_plan preloads, bool with_deleted) {
        auto result_pair = join_plan
            ? co_await runner.template query_mapped_and_count<entity_rows<entity_type>>(target_query, count_query_value, detail::db_map_related_entities<entity_type>{std::move(*join_plan)})
            : co_await runner.template query_mapped_and_count<entity_rows<entity_type>>(target_query, count_query_value, std::move(mapper));
        co_await detail::preload_entity_rows<entity_type>(runner, result_pair.first, preloads.nodes(), with_deleted);
        co_return result_pair;
    }
    [[nodiscard]] db_expression import_entity_expression(const db_expr& expression) {
        return expression.expression(query_, entity_type::table_name(), alias_);
    }
    template <typename output_type>
    detail::db_map_projection<output_type> projection_mapper(bool allow_extra_columns = false) const {
        if constexpr (!std::same_as<output_type, entity_type>) {
            require_plain_projection();
            if (selected_.empty()) {
                throw std::invalid_argument("DTO mapping requires an explicit projection");
            }
        }
        return detail::db_map_projection<output_type>(selected_.columns_, allow_extra_columns, selected_.wildcard_);
    }
    db_query_builder(const db_statement_runner& runner, std::string_view alias) :
        runner_(runner),
        alias_(alias.empty() ? detail::unqualified_db_name(entity_type::table_name()) : alias) {
        detail::select_entity<entity_type>(query_, alias_);
    }
    [[nodiscard]] bool hydrates_joins() const noexcept {
        return relations_ && !relations_->empty();
    }
    [[nodiscard]] bool hydrates_preloads() const noexcept {
        return !preloads_.empty();
    }
    [[nodiscard]] bool hydrates() const noexcept {
        return hydrates_joins() || hydrates_preloads();
    }
    [[nodiscard]] const db_query& target(std::optional<db_query>& scratch) const {
        scratch = effective_query();
        return scratch ? *scratch : query_;
    }
    [[nodiscard]] db_query single_row_query() const {
        std::optional<db_query> scratch;
        auto query = target(scratch).clone();
        query.limit_to_at_most_one();
        // An id-keyed cache includes the derived result shape.
        query.copy_cache(query_, detail::db_cache_shape::one);
        return query;
    }
    [[nodiscard]] db_query unpaged_source() const {
        std::optional<db_query> scratch;
        auto query = target(scratch).clone();
        query.clear_order().clear_lock().limit(std::nullopt).offset(std::nullopt);
        return query;
    }
    [[nodiscard]] std::optional<db_query> effective_query() const {
        constexpr auto del_col = detail::delete_date_column<entity_type>();
        if constexpr (!del_col.empty()) {
            if (!with_deleted_) {
                auto filtered = query_.clone();
                const auto qualifier = alias_.empty() ? entity_type::table_name() : std::string_view(alias_);
                filtered.and_where(filtered.unary(db_unary_operator::is_null, filtered.column(del_col, qualifier)));
                return filtered;
            }
        }
        return std::nullopt;
    }
    [[nodiscard]] std::optional<db_query> prepare_relation_query(const db_query& target_query) const {
        if (hydrates_joins()) {
            return relations_->template prepare<entity_type>(target_query, alias_, runner_.query_driver());
        }
        return std::nullopt;
    }
    [[nodiscard]] db_query count_query() const {
        auto source_value = unpaged_source();
        if (hydrates_joins()) {
            db_query roots;
            constexpr auto keys = detail::db_primary_key_columns<entity_type>();
            for (const auto key : keys) {
                roots.add_select(db_expr(roots.column(key, "__ruvia_count_roots")));
            }
            roots.from(std::move(source_value), "__ruvia_count_roots").distinct();
            source_value = std::move(roots);
        }
        db_query count;
        const std::array args{count.star()};
        count.select(db_expr(count.alias(count.aggregate("count", args), "count"))).from(std::move(source_value), "count_source");
        count.copy_cache(query_, detail::db_cache_shape::count);
        return count;
    }
    db_query_builder& join_and_select(std::string_view relation, std::string_view alias, db_join_type join, db_expression condition = {}) {
        if (query_.has_writes()) {
            throw std::invalid_argument("write CTEs require flat result mapping");
        }
        if (!selected_.empty()) {
            throw std::invalid_argument("relation hydration requires a full entity projection");
        }
        if (alias.empty()) {
            throw std::invalid_argument("relation joins require an alias");
        }
        if (!relations_) {
            relations_.emplace();
        }
        relations_->template add<entity_type>(query_, alias_, relation, alias, join, condition);
        return *this;
    }
    db_statement_runner runner_;
    db_query query_;
    std::string alias_;
    detail::db_selected_projection selected_;
    std::optional<detail::db_relation_plan> relations_{};
    detail::db_preload_plan preloads_{};
    bool with_deleted_{false};
};

template <typename entity_type>
class db_write_query_builder final {
public:
    db_write_query_builder(const db_write_query_builder&) = delete;
    db_write_query_builder& operator=(const db_write_query_builder&) = delete;
    db_write_query_builder(db_write_query_builder&&) noexcept = default;
    db_write_query_builder& operator=(db_write_query_builder&&) = delete;

    db_write_query_builder& where(const db_predicate& predicate) & RUVIA_LIFETIMEBOUND {
        require_condition(predicate);
        query_.where(predicate.expression(query_, entity_type::table_name(), alias_));
        return *this;
    }
    db_write_query_builder&& where(const db_predicate& predicate) && RUVIA_LIFETIMEBOUND {
        return std::move(where(predicate));
    }
    db_write_query_builder& and_where(const db_predicate& predicate) & RUVIA_LIFETIMEBOUND {
        require_condition(predicate);
        query_.and_where(predicate.expression(query_, entity_type::table_name(), alias_));
        return *this;
    }
    db_write_query_builder&& and_where(const db_predicate& predicate) && RUVIA_LIFETIMEBOUND {
        return std::move(and_where(predicate));
    }
    db_write_query_builder& or_where(const db_predicate& predicate) & RUVIA_LIFETIMEBOUND {
        require_condition(predicate);
        query_.or_where(predicate.expression(query_, entity_type::table_name(), alias_));
        return *this;
    }
    db_write_query_builder&& or_where(const db_predicate& predicate) && RUVIA_LIFETIMEBOUND {
        return std::move(or_where(predicate));
    }
    template <typename assignment_type>
        requires std::same_as<std::remove_cvref_t<assignment_type>, db_assignment>
    db_write_query_builder& set(assignment_type&& assignment) & RUVIA_LIFETIMEBOUND {
        query_.set(prepare_assignment(assignment));
        return *this;
    }
    template <typename assignment_type>
        requires std::same_as<std::remove_cvref_t<assignment_type>, db_assignment>
    db_write_query_builder&& set(assignment_type&& assignment) && RUVIA_LIFETIMEBOUND {
        return std::move(set(assignment));
    }
    db_write_query_builder& set(argument_list<db_assignment> assignment_list) & RUVIA_LIFETIMEBOUND {
        const auto assignments = assignment_list.span();
        if (assignments.empty()) {
            throw std::invalid_argument("SET requires at least one writable column");
        }
        std::array<db_assignment, column_capacity> inline_staged{};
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
        return *this;
    }
    db_write_query_builder&& set(argument_list<db_assignment> assignment_list) && RUVIA_LIFETIMEBOUND {
        return std::move(set(assignment_list.span()));
    }
    db_write_query_builder& set(const entity_type& changes) & RUVIA_LIFETIMEBOUND {
        std::array<db_assignment, column_capacity> staged{};
        std::size_t count = 0;
        detail::for_each_descriptor<typename entity_type::columns_type>([&]<typename c_type, std::size_t> {
            if constexpr (detail::is_writable_db_column<c_type>()) {
                if (changes.template is_dirty<c_type::name>()) {
                    staged[count++] = {c_type::name.view(), db_expr(detail::entity_column_value<entity_type, c_type>(query_, changes), {}, db_qualifier_binding::explicit_alias)};
                }
            }
        });
        if (count == 0 && detail::update_date_column<entity_type>().empty() && detail::version_column<entity_type>().empty()) {
            throw std::invalid_argument("SET requires at least one writable column");
        }
        query_.set(std::span<const db_assignment>(staged.data(), count));
        return *this;
    }
    db_write_query_builder&& set(const entity_type& changes) && RUVIA_LIFETIMEBOUND {
        return std::move(set(changes));
    }
    template <typename joined_type>
    db_write_query_builder& join(db_join_type type, std::string_view alias, const db_predicate& on = {}) & RUVIA_LIFETIMEBOUND {
        static_assert(db_entity<joined_type>, "SQL joins require a DB entity");
        query_.join(type, joined_type::table_name(), alias, detail::import_join_predicate<joined_type, entity_type>(query_, on, alias_, alias));
        return *this;
    }
    template <typename joined_type>
    db_write_query_builder&& join(db_join_type type, std::string_view alias, const db_predicate& on = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(join<joined_type>(type, alias, on));
    }
    template <typename source>
    db_write_query_builder& join(db_join_type type, const db_query_builder<source>& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {}) & RUVIA_LIFETIMEBOUND {
        source_value.require_plain_projection();
        std::optional<db_query> scratch;
        query_.join(type, source_value.target(scratch), alias, detail::import_join_predicate<source, entity_type>(query_, on, alias_, alias), options);
        return *this;
    }
    template <typename source>
    db_write_query_builder&& join(db_join_type type, const db_query_builder<source>& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(join(type, source_value, alias, on, options));
    }
    db_write_query_builder& join(db_join_type type, const db_query& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {}) & RUVIA_LIFETIMEBOUND {
        query_.join(type, source_value, alias, on.expression(query_, entity_type::table_name(), alias_), options);
        return *this;
    }
    db_write_query_builder&& join(db_join_type type, const db_query& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(join(type, source_value, alias, on, options));
    }
    db_write_query_builder& join_cte(db_join_type type, std::string_view name, std::string_view alias, const db_predicate& on = {}) & RUVIA_LIFETIMEBOUND {
        query_.join(type, name, alias, on.expression(query_, entity_type::table_name(), alias_));
        return *this;
    }
    db_write_query_builder&& join_cte(db_join_type type, std::string_view name, std::string_view alias, const db_predicate& on = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(join_cte(type, name, alias, on));
    }
    db_write_query_builder& values(const entity_type& entity) & RUVIA_LIFETIMEBOUND {
        return values(std::span<const entity_type>(&entity, 1));
    }
    db_write_query_builder&& values(const entity_type& entity) && RUVIA_LIFETIMEBOUND {
        return std::move(values(entity));
    }
    db_write_query_builder& values(std::initializer_list<entity_type> entities) & RUVIA_LIFETIMEBOUND {
        return values(std::span<const entity_type>(entities.begin(), entities.size()));
    }
    db_write_query_builder&& values(std::initializer_list<entity_type> entities) && RUVIA_LIFETIMEBOUND {
        return std::move(values(entities));
    }
    db_write_query_builder& values(std::span<const entity_type> entities) & RUVIA_LIFETIMEBOUND {
        if (!inserting_) {
            throw std::invalid_argument("values requires an insert builder");
        }
        std::array<std::string_view, column_capacity> columns{};
        std::size_t column_count = 0;
        detail::append_entity_insert_rows(query_, entities, columns, column_count);
        record_inserted_columns(std::span<const std::string_view>(columns.data(), column_count));
        return *this;
    }
    db_write_query_builder&& values(std::span<const entity_type> entities) && RUVIA_LIFETIMEBOUND {
        return std::move(values(entities));
    }
    template <typename source>
    db_write_query_builder& insert_from(argument_list<std::string_view> column_list, const db_query_builder<source>& source_value) & RUVIA_LIFETIMEBOUND {
        const auto columns = column_list.span();
        if (!inserting_) {
            throw std::invalid_argument("insert_from requires an insert builder");
        }
        source_value.require_plain_projection();
        source_value.query_.require_select_query();
        detail::validate_insert_columns(detail::db_entity_columns<entity_type>, columns);
        const auto count = source_value.selected_.empty() ? std::tuple_size_v<typename source::columns_type> : source_value.selected_.columns_.size();
        if (!source_value.selected_.wildcard_ && count != columns.size()) {
            throw std::invalid_argument("insert_from projection and target column counts differ");
        }
        std::optional<db_query> scratch;
        query_.insert_into(entity_type::table_name(), columns, alias_).insert_from(source_value.target(scratch));
        inserted_column_count_ = 0;
        record_inserted_columns(columns);
        return *this;
    }
    template <typename source>
    db_write_query_builder&& insert_from(argument_list<std::string_view> column_list, const db_query_builder<source>& source_value) && RUVIA_LIFETIMEBOUND {
        return std::move(insert_from(column_list.span(), source_value));
    }
    db_write_query_builder& insert_from(argument_list<std::string_view> column_list, const db_query& source_value) & RUVIA_LIFETIMEBOUND {
        const auto columns = column_list.span();
        if (!inserting_) {
            throw std::invalid_argument("insert_from requires an insert builder");
        }
        source_value.require_select_query();
        detail::validate_insert_columns(detail::db_entity_columns<entity_type>, columns);
        query_.insert_into(entity_type::table_name(), columns, alias_).insert_from(source_value);
        inserted_column_count_ = 0;
        record_inserted_columns(columns);
        return *this;
    }
    db_write_query_builder&& insert_from(argument_list<std::string_view> column_list, const db_query& source_value) && RUVIA_LIFETIMEBOUND {
        return std::move(insert_from(column_list.span(), source_value));
    }
    db_write_query_builder& on_conflict(const db_conflict_options& options) & RUVIA_LIFETIMEBOUND {
        if (!inserting_) {
            throw std::invalid_argument("on_conflict requires an insert builder");
        }
        detail::apply_entity_upsert<entity_type>(query_, std::span<const std::string_view>(inserted_columns_.data(), inserted_column_count_), options, runner_.query_driver(), qualifier());
        return *this;
    }
    db_write_query_builder&& on_conflict(const db_conflict_options& options) && RUVIA_LIFETIMEBOUND {
        return std::move(on_conflict(options));
    }
    template <typename source_type>
        requires requires(const source_type& source) {
            { source.query() } -> std::same_as<const db_query&>;
        }
    db_write_query_builder& with(std::string_view name, const source_type& source, const db_cte_options& options = {}) & RUVIA_LIFETIMEBOUND {
        return with(name, source.query(), options);
    }
    template <typename source_type>
        requires requires(const source_type& source) {
            { source.query() } -> std::same_as<const db_query&>;
        }
    db_write_query_builder&& with(std::string_view name, const source_type& source, const db_cte_options& options = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(with(name, source, options));
    }
    db_write_query_builder& with(std::string_view name, const db_query& source_value, const db_cte_options& options = {}) & RUVIA_LIFETIMEBOUND {
        query_.with(name, source_value, options);
        return *this;
    }
    db_write_query_builder&& with(std::string_view name, const db_query& source_value, const db_cte_options& options = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(with(name, source_value, options));
    }
    db_write_query_builder& with(std::string_view name, const db_values_builder& values) & RUVIA_LIFETIMEBOUND {
        query_.with_columns(name, values.query(), detail::db_cte_materialization::default_, values.columns());
        return *this;
    }
    db_write_query_builder&& with(std::string_view name, const db_values_builder& values) && RUVIA_LIFETIMEBOUND {
        return std::move(with(name, values));
    }
    db_write_query_builder& returning(argument_list<db_selection> field_list = {}) & RUVIA_LIFETIMEBOUND {
        const auto fields = field_list.span();
        if (fields.empty()) {
            std::array<db_selection, column_capacity> expressions{};
            detail::for_each_descriptor<typename entity_type::columns_type>([&]<typename c_type, std::size_t index> {
                expressions[index] = db_expr(query_.column(c_type::name.view(), qualifier()));
            });
            query_.returning(expressions);
            selected_.columns_.clear();
            selected_.wildcard_ = false;
        } else {
            for (const auto& field : fields) {
                if (!field.has_expression() && !field.is_wildcard()) {
                    detail::require_db_column(detail::db_entity_columns<entity_type>, field.column_);
                }
            }
            selected_ = detail::apply_projection(query_, fields, qualifier(), true, entity_type::table_name());
        }
        return *this;
    }
    db_write_query_builder&& returning(argument_list<db_selection> field_list = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(returning(field_list.span()));
    }
    [[nodiscard]] task<db_exec_result> execute() const {
        validate();
        return runner_.execute(query_);
    }
    template <typename output_type = entity_type>
    [[nodiscard]] task<entity_rows<output_type>> get_many() const {
        require_returning<output_type>("get_many requires RETURNING");
        return runner_.template query_mapped<entity_rows<output_type>>(query_, detail::db_map_projection<output_type>(selected_.columns_, false, selected_.wildcard_));
    }
    template <typename output_type = entity_type>
    [[nodiscard]] task<std::optional<output_type>> get_first() const {
        require_returning<output_type>("get_first requires RETURNING");
        return runner_.template query_mapped<std::optional<output_type>>(query_, detail::db_map_first_projection<output_type>{detail::db_map_projection<output_type>(selected_.columns_, false, selected_.wildcard_)});
    }
    [[nodiscard]] task<db_rows> get_raw_many() const {
        require_returning("get_raw_many requires RETURNING");
        return runner_.query(query_);
    }
    // RETURNING uses the same owning value and NULL contract as read scalars.
    template <db_mapped_value scalar_type>
    [[nodiscard]] task<std::optional<scalar_type>> get_scalar() const {
        require_returning("get_scalar requires RETURNING");
        return runner_.template query_mapped<std::optional<scalar_type>>(query_, detail::db_map_scalar<scalar_type>{});
    }
    template <db_mapped_value scalar_type>
    [[nodiscard]] task<std::vector<scalar_type>> get_scalars() const {
        require_returning("get_scalars requires RETURNING");
        return runner_.template query_mapped<std::vector<scalar_type>>(query_, detail::db_map_scalars<scalar_type>{});
    }
    [[nodiscard]] db_statement compile() const {
        validate();
        return query_.compile(runner_.query_driver());
    }
    // Borrows the complete validated DML AST, including RETURNING and parameters.
    // The builder must outlive the view; with() clones on import.
    [[nodiscard]] const db_query& query() const& RUVIA_LIFETIMEBOUND {
        validate();
        return query_;
    }
    const db_query& query() const&& = delete;

private:
    static constexpr std::size_t column_capacity = std::tuple_size_v<typename entity_type::columns_type>;
    friend class db_repository<entity_type>;
    template <typename>
    friend class db_query_builder;
    template <typename>
    friend class db_write_query_builder;
    template <typename>
    friend class pg_write_query_builder;
    db_write_query_builder(const db_statement_runner& runner, db_query query, bool inserting, std::string_view alias = {}, std::span<const std::string_view> inserted_columns = {}) :
        runner_(runner),
        query_(std::move(query)),
        inserting_(inserting),
        alias_(alias) {
        record_inserted_columns(inserted_columns);
    }
    std::string_view qualifier() const& noexcept RUVIA_LIFETIMEBOUND {
        return alias_.empty() ? entity_type::table_name() : std::string_view(alias_);
    }
    std::string_view qualifier() const&& = delete;
    db_assignment prepare_assignment(const db_assignment& assignment) {
        if (!detail::require_db_column(detail::db_entity_columns<entity_type>, assignment.column_).writable_ || assignment.empty()) {
            throw std::invalid_argument("SET requires a writable entity column and expression");
        }
        return {assignment.column_, db_expr(assignment.expression(query_, entity_type::table_name(), alias_), {}, db_qualifier_binding::explicit_alias)};
    }
    void record_inserted_columns(std::span<const std::string_view> columns) noexcept {
        for (const auto& column : detail::db_entity_columns<entity_type>) {
            if (column.writable_) {
                const auto end = inserted_columns_.begin() + inserted_column_count_;
                if (std::ranges::find(columns, column.name_) != columns.end() && std::find(inserted_columns_.begin(), end, column.name_) == end) {
                    inserted_columns_[inserted_column_count_++] = column.name_;
                }
            }
        }
    }
    void require_condition(const db_predicate& condition) const {
        if (inserting_ || condition.empty()) {
            throw std::invalid_argument("write WHERE requires an update/delete builder and a nonempty condition");
        }
    }
    void validate() const {
        if (!inserting_ && !query_.has_where()) {
            throw std::invalid_argument("repository update/delete requires a condition");
        }
    }
    template <typename output_type = entity_type>
    void require_returning(const char* message) const {
        validate();
        if (!query_.returns_rows()) {
            throw std::invalid_argument(message);
        }
        if constexpr (!std::same_as<output_type, entity_type>) {
            if (selected_.empty()) {
                throw std::invalid_argument("DTO returning requires an explicit projection");
            }
        }
    }
    db_statement_runner runner_;
    db_query query_;
    bool inserting_;
    std::string alias_;
    detail::db_selected_projection selected_;
    std::array<std::string_view, column_capacity> inserted_columns_{};
    std::size_t inserted_column_count_{0};
};

template <typename entity_type>
concept db_soft_deletable_entity = db_entity<entity_type> && !detail::delete_date_column<entity_type>().empty();

template <typename entity_type>
class db_repository final {
    static_assert(db_entity<entity_type>, "SQL repositories require a db_entity_base (RUVIA_DB_ENTITY) declaration");

public:
    explicit db_repository(db_statement_runner runner) noexcept :
        runner_(std::move(runner)) {}

    [[nodiscard]] db_query_builder<entity_type> query_builder(std::string_view alias = {}) const {
        return db_query_builder<entity_type>(runner_, alias);
    }
    // Update builders start with the lifecycle stamps; set() on update_date_
    // or version_ replaces the stamp.
    [[nodiscard]] db_write_query_builder<entity_type> update_builder(std::string_view alias = {}) const {
        db_query query;
        query.update(entity_type::table_name(), alias);
        detail::stamp_lifecycle_columns<entity_type>(query, alias.empty() ? entity_type::table_name() : alias);
        return db_write_query_builder<entity_type>(runner_, std::move(query), false, alias);
    }
    [[nodiscard]] db_write_query_builder<entity_type> delete_builder(std::string_view alias = {}) const {
        db_query query;
        query.delete_from(entity_type::table_name(), alias);
        return db_write_query_builder<entity_type>(runner_, std::move(query), false, alias);
    }
    [[nodiscard]] db_write_query_builder<entity_type> insert_builder(std::string_view alias = {}) const {
        db_query query;
        query.insert_into(entity_type::table_name(), {}, alias);
        return db_write_query_builder<entity_type>(runner_, std::move(query), true, alias);
    }
    [[nodiscard]] db_write_query_builder<entity_type> insert_builder(const entity_type& entity, std::string_view alias = {}) const {
        return insert_builder(std::span<const entity_type>(&entity, 1), alias);
    }
    [[nodiscard]] db_write_query_builder<entity_type> insert_builder(std::span<const entity_type> entities, std::string_view alias = {}) const {
        auto inserted = insert_query(entities, alias);
        return db_write_query_builder<entity_type>(runner_, std::move(inserted.query_), true, alias, inserted.columns());
    }
    [[nodiscard]] task<entity_rows<entity_type>> find(const db_find_options& options = {}) const {
        return find_builder(options).get_many();
    }
    template <fixed_string... relations>
        requires(sizeof...(relations) > 0)
    [[nodiscard]] task<entity_rows<entity_type>> find(const db_find_options& options = {}) const {
        static_assert((detail::db_has_relation_path<entity_type, relations>() && ...), "unknown database entity relation");
        return find_builder(options).template with<relations...>().get_many();
    }
    [[nodiscard]] task<std::optional<entity_type>> find_first(const db_find_options& options = {}) const {
        return find_builder(options).get_first();
    }
    template <fixed_string... relations>
        requires(sizeof...(relations) > 0)
    [[nodiscard]] task<std::optional<entity_type>> find_first(const db_find_options& options = {}) const {
        static_assert((detail::db_has_relation_path<entity_type, relations>() && ...), "unknown database entity relation");
        return find_builder(options).template with<relations...>().get_first();
    }
    [[nodiscard]] task<std::pair<entity_rows<entity_type>, std::uint64_t>> find_and_count(const db_find_options& options = {}) const {
        return find_builder(options).get_many_and_count();
    }
    template <fixed_string... relations>
        requires(sizeof...(relations) > 0)
    [[nodiscard]] task<std::pair<entity_rows<entity_type>, std::uint64_t>> find_and_count(const db_find_options& options = {}) const {
        static_assert((detail::db_has_relation_path<entity_type, relations>() && ...), "unknown database entity relation");
        return find_builder(options).template with<relations...>().get_many_and_count();
    }
    [[nodiscard]] task<std::uint64_t> count(const db_find_options& options = {}) const {
        return find_builder(options).get_count();
    }
    [[nodiscard]] task<bool> exists(const db_find_options& options = {}) const {
        return find_builder(options).get_exists();
    }
    [[nodiscard]] task<db_exec_result> soft_delete(const db_predicate& predicate) const
        requires db_soft_deletable_entity<entity_type>
    {
        if (predicate.empty()) {
            throw std::invalid_argument("repository soft_delete requires a condition");
        }
        auto builder = update_builder();
        builder.set(db_assignment{detail::delete_date_column<entity_type>(), db_expr::now()});
        builder.where(predicate);
        return builder.execute();
    }
    [[nodiscard]] task<db_exec_result> restore(const db_predicate& predicate) const
        requires db_soft_deletable_entity<entity_type>
    {
        if (predicate.empty()) {
            throw std::invalid_argument("repository restore requires a condition");
        }
        auto builder = update_builder();
        builder.set(db_assignment{detail::delete_date_column<entity_type>(), db_expr::null()});
        builder.where(predicate);
        return builder.execute();
    }
    [[nodiscard]] task<db_exec_result> truncate() const {
        auto sql = detail::format_truncate_table(entity_type::table_name(), runner_.query_driver());
        return runner_.execute_prepared(std::move(sql));
    }
    [[nodiscard]] task<db_exec_result> insert(const entity_type& entity) const {
        return insert(std::span<const entity_type>(&entity, 1));
    }
    [[nodiscard]] task<db_exec_result> insert(std::span<const entity_type> entities) const {
        return insert_builder(entities).execute();
    }
    // Incremental dirty-field UPDATE keyed by primary key; short-circuits
    // without touching the database when no writable non-key column is dirty.
    [[nodiscard]] task<db_exec_result> update(const entity_type& entity) const {
        if constexpr (detail::db_primary_key_count<entity_type>() == 0) {
            throw std::invalid_argument("repository update requires an entity primary key");
        }
        db_query query;
        query.update(entity_type::table_name(), {});
        detail::for_each_descriptor<typename entity_type::columns_type>([&]<typename c_type, std::size_t> {
            if constexpr (c_type::options.primary_key_) {
                if (!entity.template is_set<c_type::name>() || entity.template is_null<c_type::name>()) {
                    throw std::invalid_argument("repository update requires all primary key values");
                }
                query.and_where(query.binary(query.column(c_type::name.view()), detail::db_binary_op::equal, detail::entity_column_value<entity_type, c_type>(query, entity)));
            }
        });
        std::array<db_assignment, column_capacity> dirty_assignments{};
        std::size_t dirty_count = 0;
        detail::for_each_descriptor<typename entity_type::columns_type>([&]<typename c_type, std::size_t> {
            if constexpr (!c_type::options.primary_key_ && detail::is_writable_db_column<c_type>()) {
                if (entity.template is_dirty<c_type::name>()) {
                    dirty_assignments[dirty_count++] = {c_type::name.view(), db_expr(detail::entity_column_value<entity_type, c_type>(query, entity), {}, db_qualifier_binding::explicit_alias)};
                }
            }
        });
        if (dirty_count == 0) {
            runner_.require_active();
            return detail::completed_db_exec_result(0);
        }
        detail::stamp_lifecycle_columns<entity_type>(query, entity_type::table_name());
        query.set(std::span<const db_assignment>(dirty_assignments.data(), dirty_count));
        return runner_.execute(query);
    }
    [[nodiscard]] task<db_exec_result> update(const db_predicate& predicate, const entity_type& changes) const {
        return update_builder().set(changes).where(predicate).execute();
    }
    [[nodiscard]] task<db_exec_result> delete_by(const db_predicate& predicate) const {
        return delete_builder().where(predicate).execute();
    }
    [[nodiscard]] task<db_exec_result> remove(const entity_type& entity) const {
        db_query query;
        query.delete_from(entity_type::table_name());
        detail::for_each_descriptor<typename entity_type::columns_type>([&]<typename c_type, std::size_t> {
            if constexpr (c_type::options.primary_key_) {
                if (!entity.template is_set<c_type::name>() || entity.template is_null<c_type::name>()) {
                    throw std::invalid_argument("remove requires all primary key values");
                }
                query.and_where(query.binary(query.column(c_type::name.view()), detail::db_binary_op::equal, detail::entity_column_value<entity_type, c_type>(query, entity)));
            }
        });
        if (!query.has_where()) {
            throw std::invalid_argument("remove requires an entity primary key");
        }
        return runner_.execute(query);
    }
    [[nodiscard]] task<db_exec_result> upsert(const entity_type& entity, borrowed_text conflict_target, const db_conflict_options& options = {}) const {
        return upsert(std::span<const entity_type>(&entity, 1), conflict_target, options);
    }
    [[nodiscard]] task<db_exec_result> upsert(std::span<const entity_type> entities, borrowed_text conflict_target, const db_conflict_options& options = {}) const {
        if (conflict_target.view().empty()) {
            throw std::invalid_argument("upsert requires a nonempty conflict_target column");
        }
        if (!options.conflict_target_.empty() || !options.constraint_.empty()) {
            throw std::invalid_argument("upsert conflict_target cannot also be specified in options");
        }
        const std::array<borrowed_text, 1> target{conflict_target};
        db_conflict_options resolved = options;
        resolved.conflict_target_ = target;
        auto query = upsert_query(entities, resolved);
        return runner_.execute(query);
    }
    [[nodiscard]] task<db_exec_result> upsert(const entity_type& entity, argument_list<std::string_view> conflict_target, const db_conflict_options& options = {}) const {
        return upsert(std::span<const entity_type>(&entity, 1), conflict_target.span(), options);
    }
    [[nodiscard]] task<db_exec_result> upsert(std::span<const entity_type> entities, argument_list<std::string_view> conflict_target, const db_conflict_options& options = {}) const {
        const auto cols = conflict_target.span();
        if (cols.empty()) {
            throw std::invalid_argument("upsert requires at least one conflict_target column");
        }
        if (!options.conflict_target_.empty() || !options.constraint_.empty()) {
            throw std::invalid_argument("upsert conflict_target cannot also be specified in options");
        }
        std::vector<borrowed_text> target;
        target.reserve(cols.size());
        for (const auto col : cols) {
            target.emplace_back(col);
        }
        db_conflict_options resolved = options;
        resolved.conflict_target_ = target;
        auto query = upsert_query(entities, resolved);
        return runner_.execute(query);
    }
    [[nodiscard]] task<db_exec_result> upsert(const entity_type& entity, const db_conflict_options& options) const {
        return upsert(std::span<const entity_type>(&entity, 1), options);
    }
    [[nodiscard]] task<db_exec_result> upsert(std::span<const entity_type> entities, const db_conflict_options& options) const {
        auto query = upsert_query(entities, options);
        return runner_.execute(query);
    }

    [[nodiscard]] task<db_exec_result> update(const db_predicate& predicate, argument_list<db_assignment> changes) const {
        return update_builder().set(changes.span()).where(predicate).execute();
    }

private:
    static constexpr std::size_t column_capacity = std::tuple_size_v<typename entity_type::columns_type>;
    [[nodiscard]] db_query_builder<entity_type> find_builder(const db_find_options& options) const {
        auto builder = query_builder();
        builder.with_deleted(options.with_deleted_ ? db_soft_delete_filter::include_deleted : db_soft_delete_filter::active_only);
        if (!options.select_.empty()) {
            builder.select(options.select_.view());
        }
        detail::apply_find_options<entity_type>(builder.query_, options, builder.alias_);
        if (!options.relations_.empty()) {
            for (const auto& path : options.relations_) {
                builder.preloads_.template add<entity_type>(path);
            }
        }
        return builder;
    }
    db_query upsert_query(std::span<const entity_type> entities, const db_conflict_options& options) const {
        auto inserted = insert_query(entities);
        if (!options.do_nothing_ && options.update_columns_.empty()) {
            detail::require_uniform_set_columns<entity_type>(entities, options.update_set_.view());
        }
        detail::apply_entity_upsert<entity_type>(inserted.query_, inserted.columns(), options, runner_.query_driver(), entity_type::table_name());
        return std::move(inserted.query_);
    }
    struct insert_query_result final {
        db_query query_;
        std::array<std::string_view, column_capacity> columns_{};
        std::size_t count_{0};
        [[nodiscard]] std::span<const std::string_view> columns() const noexcept {
            return std::span<const std::string_view>(columns_.data(), count_);
        }
    };
    insert_query_result insert_query(std::span<const entity_type> entities, std::string_view alias = {}) const {
        insert_query_result result{db_query{}};
        result.query_.insert_into(entity_type::table_name(), {}, alias);
        detail::append_entity_insert_rows(result.query_, entities, result.columns_, result.count_);
        return result;
    }
    db_statement_runner runner_;
};

template <typename entity_type>
db_repository<entity_type> db_executor::repository() const {
    registration_.require_active();
    return db_repository<entity_type>(db_statement_runner(*this));
}
template <typename entity_type>
db_repository<entity_type> db_transaction::repository() & {
    return db_repository<entity_type>(db_statement_runner(*this));
}
template <typename entity_type>
db_repository<entity_type> db_transaction_operations::repository() const {
    registration_.require_active();
    return db_repository<entity_type>(db_statement_runner(*this));
}

}  // namespace ruvia

#endif  // RUVIA_ENABLE_DATABASE
