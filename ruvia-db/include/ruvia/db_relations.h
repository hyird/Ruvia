#pragma once

#ifdef RUVIA_ENABLE_DATABASE

#include <algorithm>
#include <array>
#include <chrono>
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
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ruvia/db_entity.h"
#include "ruvia/db_entity_codec.h"
#include "ruvia/db_executor.h"
#include "ruvia/db_expr.h"
#include "ruvia/db_query.h"
#include "ruvia/db_result.h"
#include "ruvia/entity_storage.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/model_scalars.h"
#include "ruvia/task.h"

namespace ruvia {

enum class db_soft_delete_filter : std::uint8_t {
    active_only,
    include_deleted,
};

namespace detail {

class db_query_builder_core;

void select_entity_columns(db_query& query, const db_entity_runtime_meta& meta, std::string_view alias);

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
        return prepare_entity_read(query, db_entity_meta<entity_type>.primary_keys_, root_alias, driver);
    }

    template <typename source_type, typename relation_type, typename key_columns>
    [[nodiscard]] static db_query preload_query(std::span<source_type> roots, std::span<const std::size_t> owners, db_soft_delete_filter filter);

private:
    friend class db_query_builder_core;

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
    [[nodiscard]] static std::string unique_projection(const db_query& query, std::size_t& next);
    static void append_preload_filter(db_query& query, std::string_view alias, std::span<const std::string_view> columns, std::span<const db_value> values);
    static void conjunction(db_query& query, db_expression& predicate, db_expression term);

    template <typename columns_type>
    [[nodiscard]] static db_expression join_condition(db_query& query, std::string_view local, std::string_view referenced) {
        db_expression predicate;
        for_each_descriptor<columns_type>([&]<typename column_type, std::size_t> {
            conjunction(query, predicate, query.binary(query.column(column_type::local.view(), local), db_binary_op::equal, query.column(column_type::referenced.view(), referenced)));
        });
        return predicate;
    }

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
            predicate = join_condition<typename mapping_type::target_columns_type>(query, junction_alias, target_alias);
        } else {
            predicate = join_condition<typename mapping_type::join_columns_type>(query, source_alias, target_alias);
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
            auto name = unique_projection(query, next_projection_);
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
        resolve_columns(rows[0], db_entity_meta<entity_type>.columns_);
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
    struct lookup_key final {
        db_graph_key key_;
        bool ephemeral_{false};
    };

    void resolve_columns(const db_row& row, std::span<const db_column_info> root_columns);
    [[nodiscard]] static std::optional<std::string_view> field_key_text(const db_field& field, std::string& scratch, bool& used_scratch);
    void store_identity(lookup_key lookup, db_graph_identity identity);

    template <typename entity_type>
    void decode_columns(entity_type& entity, const db_row& row, std::size_t offset) const {
        for_each_descriptor<typename entity_type::columns_type>([&]<typename column_type, std::size_t i> {
            decode_entity_field<entity_type, column_type>(entity, row[columns_[offset + i]]);
        });
        entity.clear_dirty();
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
    std::size_t relation_;
    std::vector<db_preload_node> children_{};
};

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
    for_each_descriptor<typename entity_type::relations_type>([&]<typename relation_type, std::size_t index> {
        if (name != relation_type::name.view()) {
            return;
        }
        found = true;
        validate_db_relation<entity_type, relation_type>();
        const auto existing = std::ranges::find(children, index, &db_preload_node::relation_);
        // Publish a new prefix only after its entire suffix is valid.
        db_preload_node fresh{.relation_ = index};
        if (!rest.empty()) {
            auto& node = existing == children.end() ? fresh : *existing;
            add_preload_path_into<typename relation_type::target_entity_type>(node.children_, rest, depth + 1);
        }
        if (existing == children.end()) {
            children.push_back(std::move(fresh));
        }
    });
    if (!found) {
        throw std::invalid_argument("unknown database entity relation");
    }
}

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
    } else if constexpr (std::is_same_v<type, std::string> || std::is_same_v<type, model_string>) {
        const std::string_view sv(value);
        key.push_back('s');
        append_db_number(key, static_cast<std::uint64_t>(sv.size()));
        key.push_back(':');
        key.append(sv);
    } else if constexpr (std::is_same_v<type, model_bytes>) {
        const auto bv = value.view();
        key.push_back('x');
        append_db_number(key, static_cast<std::uint64_t>(bv.size()));
        key.push_back(':');
        key.append(as_chars(bv));
    } else if constexpr (std::is_same_v<type, uuid>) {
        key.push_back('u');
        key.append(as_chars(value.bytes()));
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

// Each key maps a root's local columns to either the target or the junction.
// Only the current batch borrows parameter values; the query owns its nodes.
template <typename source_type, typename relation_type, typename key_columns>
db_query db_relation_plan::preload_query(std::span<source_type> roots, std::span<const std::size_t> owners, db_soft_delete_filter filter) {
    using target_type = typename relation_type::target_entity_type;
    using mapping_type = db_relation_mapping<source_type, relation_type>;
    constexpr std::string_view junction = "__ruvia_jt";
    constexpr std::string_view target = mapping_type::through_join_table ? "__ruvia_t" : unqualified_db_name(target_type::table_name());
    db_query query;
    select_entity_columns(query, db_entity_meta<target_type>, target);
    if constexpr (mapping_type::through_join_table) {
        std::size_t next = 0;
        for_each_descriptor<key_columns>([&]<typename column_type, std::size_t> {
            const auto name = unique_projection(query, next);
            query.add_select(db_expr(query.alias(query.column(column_type::referenced.view(), junction), name)));
        });
        query.join(db_join_type::inner, mapping_type::table_name(), junction, join_condition<typename mapping_type::target_columns_type>(query, junction, target));
    }
    constexpr auto deleted = delete_date_column<target_type>();
    if constexpr (!deleted.empty()) {
        if (filter == db_soft_delete_filter::active_only) {
            query.and_where(query.unary(db_unary_operator::is_null, query.column(deleted, target)));
        }
    }
    if constexpr (relation_type::is_collection) {
        for (const auto key : db_entity_meta<target_type>.primary_keys_) {
            query.add_order_by(query.column(key, target));
        }
    }

    constexpr auto columns = [] {
        std::array<std::string_view, std::tuple_size_v<key_columns>> names{};
        for_each_descriptor<key_columns>([&]<typename column_type, std::size_t i> {
            names[i] = column_type::referenced.view();
        });
        return names;
    }();
    std::vector<db_value> values;
    values.reserve(owners.size() * columns.size());
    for (const auto owner : owners) {
        for_each_descriptor<key_columns>([&]<typename column_type, std::size_t> {
            values.push_back(entity_db_value(roots[owner].template get<column_type::local>()));
        });
    }
    append_preload_filter(query, mapping_type::through_join_table ? junction : target, columns, values);
    return query;
}

template <typename key_columns, typename entity_type>
[[nodiscard]] bool extract_join_key(const entity_type& entity, std::string& key) {
    key.clear();
    bool complete = true;
    for_each_descriptor<key_columns>([&]<typename column_type, std::size_t> {
        if (!entity.template is_set<column_type::local>()) {
            throw std::logic_error("select_in relation preload requires join key column to be loaded");
        }
        if (entity.template is_null<column_type::local>()) {
            complete = false;
        } else if (complete) {
            append_select_in_key_part(key, entity.template get<column_type::local>());
        }
    });
    return complete;
}

template <typename entity_type>
[[nodiscard]] task<void> preload_entity_rows(const db_statement_runner& runner, std::span<entity_type> roots, std::span<const db_preload_node> nodes, db_soft_delete_filter filter);

template <typename source_type, typename relation_type, typename key_columns>
[[nodiscard]] task<void> preload_single_relation(const db_statement_runner& runner, std::span<source_type> roots, std::span<const db_preload_node> children, db_soft_delete_filter filter) {
    using target_type = typename relation_type::target_entity_type;
    using mapping_type = db_relation_mapping<source_type, relation_type>;
    constexpr std::size_t max_in_chunk = 500;

    // One chain per distinct key, ending at roots.size(). Keep the first
    // owner's index for binding, not a second copy of every key's values.
    std::unordered_map<std::string, std::size_t> last_owner;
    std::vector<std::size_t> previous;
    std::vector<std::size_t> unique_owners;
    last_owner.reserve(roots.size());
    unique_owners.reserve(roots.size());
    std::string key;
    for (std::size_t i = 0; i < roots.size(); ++i) {
        auto& owner = roots[i];
        if constexpr (relation_type::is_collection) {
            (void)owner.template ensure_relation_collection<relation_type::name>();
        } else {
            owner.template set_relation_null<relation_type::name>();
        }
        if (!extract_join_key<key_columns>(owner, key)) {
            continue;
        }
        const auto [position, inserted] = last_owner.try_emplace(key, i);
        if (inserted) {
            unique_owners.push_back(i);
        } else {
            if (previous.empty()) {
                previous.resize(roots.size(), roots.size());
            }
            previous[i] = std::exchange(position->second, i);
        }
    }
    if (unique_owners.empty()) {
        co_return;
    }

    std::span<const std::size_t> pending = unique_owners;
    const auto next_batch = [&] {
        const auto chunk = pending.first((std::min)(max_in_chunk, pending.size()));
        pending = pending.subspan(chunk.size());
        // Compile synchronously so the AST is gone before the I/O suspends.
        return runner.query(db_relation_plan::preload_query<source_type, relation_type, key_columns>(roots, chunk, filter));
    };
    // Owners have independent graphs. Move only into the final owner of
    // the last junction edge; the common one-owner case needs no chain.
    const auto attach = [&](std::size_t i, target_type& target, std::size_t remaining_edges = 0) {
        while (i != roots.size()) {
            auto& owner = roots[i];
            i = previous.empty() ? roots.size() : previous[i];
            const bool last = remaining_edges == 0 && i == roots.size();
            if constexpr (relation_type::is_collection) {
                auto& collection = owner.template mutable_relation<relation_type::name>();
                if (last) {
                    collection.push_back(std::move(target));
                } else {
                    collection.push_back(target.clone());
                }
            } else {
                if (owner.template has_value<relation_type::name>()) {
                    throw conversion_error(conversion_error::code_type::unexpected_row_count, "to-one relation returned more than one target");
                }
                owner.template emplace_relation<relation_type::name>() = last ? std::move(target) : target.clone();
            }
        }
    };
    std::array<bool, std::tuple_size_v<typename target_type::columns_type>> selected{};
    selected.fill(true);
    entity_rows<target_type> targets;
    if constexpr (!mapping_type::through_join_table) {
        const auto attach_by_key = [&](target_type& target) {
            using reverse_columns = typename reverse_db_join_columns<key_columns>::type;
            if (extract_join_key<reverse_columns>(target, key)) {
                if (const auto match = last_owner.find(key); match != last_owner.end()) {
                    attach(match->second, target);
                }
            }
        };
        while (!pending.empty()) {
            const auto rows = co_await next_batch();
            db_entity_row_decoder<target_type> decoder(selected);
            if (!children.empty() && targets.empty()) {
                targets.reserve(rows.size());
            }
            for (const auto& row : rows) {
                auto target = decoder.decode(row);
                if (children.empty()) {
                    attach_by_key(target);
                } else {
                    targets.push_back(std::move(target));
                }
            }
        }
        if (!targets.empty()) {
            co_await preload_entity_rows<target_type>(runner, targets, children, filter);
            for (auto& target : targets) {
                attach_by_key(target);
            }
        }
    } else {
        struct edge final {
            std::size_t owner_;
            std::size_t target_;
        };
        std::vector<edge> edges;
        std::vector<std::size_t> references;
        {
            std::unordered_map<std::string, std::size_t> by_primary_key;
            while (!pending.empty()) {
                const auto rows = co_await next_batch();
                db_entity_row_decoder<target_type> decoder(selected);
                for (const auto& row : rows) {
                    key.clear();
                    for_each_descriptor<key_columns>([&]<typename column_type, std::size_t i> {
                        using value_type = typename source_type::template field_value_type<column_type::local>;
                        append_select_in_key_part(key, decode_db_field<value_type>(row[selected.size() + i]));
                    });
                    const auto match = last_owner.find(key);
                    if (match == last_owner.end()) {
                        continue;
                    }
                    auto target = decoder.decode(row);
                    if (children.empty()) {
                        attach(match->second, target);
                        continue;
                    }
                    auto index = targets.size();
                    if constexpr (db_primary_key_count<target_type>() > 0) {
                        key.clear();
                        for_each_descriptor<typename target_type::columns_type>([&]<typename column_type, std::size_t> {
                            if constexpr (column_type::options.primary_key_) {
                                append_select_in_key_part(key, target.template get<column_type::name>());
                            }
                        });
                        index = by_primary_key.try_emplace(key, index).first->second;
                    }
                    if (index == targets.size()) {
                        targets.push_back(std::move(target));
                        references.push_back(0);
                    }
                    edges.push_back({match->second, index});
                    ++references[index];
                }
            }
        }
        if (!targets.empty()) {
            co_await preload_entity_rows<target_type>(runner, targets, children, filter);
            for (const auto& link : edges) {
                attach(link.owner_, targets[link.target_], --references[link.target_]);
            }
        }
    }
}

template <typename entity_type>
task<void> preload_entity_rows(const db_statement_runner& runner, std::span<entity_type> roots, std::span<const db_preload_node> nodes, db_soft_delete_filter filter) {
    // Path resolution already selected the descriptor. Normalize the junction
    // direction here so that every loader reads the local key from its owner.
    static constexpr auto loaders = [] {
        using relations = typename entity_type::relations_type;
        using loader = task<void> (*)(const db_statement_runner&, std::span<entity_type>, std::span<const db_preload_node>, db_soft_delete_filter);
        std::array<loader, std::tuple_size_v<relations>> result{};
        for_each_descriptor<relations>([&]<typename relation_type, std::size_t index> {
            using mapping = db_relation_mapping<entity_type, relation_type>;
            if constexpr (mapping::through_join_table) {
                using columns = typename reverse_db_join_columns<typename mapping::source_columns_type>::type;
                result[index] = &preload_single_relation<entity_type, relation_type, columns>;
            } else {
                result[index] = &preload_single_relation<entity_type, relation_type, typename mapping::join_columns_type>;
            }
        });
        return result;
    }();
    for (const auto& node : nodes) {
        co_await loaders[node.relation_](runner, roots, node.children_, filter);
    }
}

}  // namespace detail

}  // namespace ruvia

#endif  // RUVIA_ENABLE_DATABASE
