#pragma once

#ifdef RUVIA_ENABLE_DATABASE

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "ruvia/data_common.h"
#include "ruvia/db_entity.h"
#include "ruvia/db_entity_codec.h"
#include "ruvia/db_expr.h"
#include "ruvia/db_query.h"
#include "ruvia/db_result.h"
#include "ruvia/detail/db_statement_runner.h"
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

struct db_join_column_pair final {
    std::string_view local_;
    std::string_view referenced_;
};

template <typename source_entity, typename target_entity, typename columns_type>
inline constexpr auto db_join_column_pairs = []<typename... column_types>(std::tuple<column_types...>*) {
    return std::array<db_join_column_pair, sizeof...(column_types)>{
        db_join_column_pair{
            db_column_sql_name<source_entity, column_types::local>(),
            db_column_sql_name<target_entity, column_types::referenced>(),
        }...
    };
}(static_cast<columns_type*>(nullptr));

template <typename target_entity, typename columns_type>
inline constexpr auto db_junction_join_column_pairs = []<typename... column_types>(std::tuple<column_types...>*) {
    return std::array<db_join_column_pair, sizeof...(column_types)>{
        db_join_column_pair{
            column_types::local.view(),
            db_column_sql_name<target_entity, column_types::referenced>(),
        }...
    };
}(static_cast<columns_type*>(nullptr));

template <typename target_entity, typename columns_type>
inline constexpr auto db_referenced_column_names = []<typename... column_types>(std::tuple<column_types...>*) {
    return std::array<std::string_view, sizeof...(column_types)>{
        db_column_sql_name<target_entity, column_types::referenced>()...
    };
}(static_cast<columns_type*>(nullptr));

template <typename columns_type>
inline constexpr auto db_junction_filter_column_names = []<typename... column_types>(std::tuple<column_types...>*) {
    return std::array<std::string_view, sizeof...(column_types)>{
        column_types::referenced.view()...
    };
}(static_cast<columns_type*>(nullptr));

struct db_relation_join_spec final {
    std::string_view target_table_;
    std::string_view junction_table_{};
    std::span<const db_join_column_pair> source_columns_{};
    std::span<const db_join_column_pair> target_columns_{};
};

struct db_entity_relation_directory final {
    bool (*resolve_)(std::string_view relation_name, db_relation_join_spec& out_spec, const db_entity_relation_directory*& out_target) noexcept;
};

struct db_joined_relation_alias final {
    std::string alias_;
    const db_entity_relation_directory* directory_{nullptr};
};

struct db_preload_query_spec final {
    const db_entity_runtime_meta* target_meta_;
    std::string_view junction_table_{};
    std::span<const db_join_column_pair> target_join_columns_{};
    std::span<const std::string_view> filter_columns_{};
    bool is_collection_{false};
};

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
        std::string_view delete_date_column_{};
        const db_entity_relation_directory* directory_{nullptr};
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
    [[nodiscard]] bool has_soft_deletable_targets() const noexcept;
    void apply_soft_delete_filters(db_query& query) const;
    [[nodiscard]] static std::pair<std::string_view, std::string_view> split_relation_path(std::string_view path, std::size_t depth);
    [[nodiscard]] static db_query build_preload_query(const db_preload_query_spec& spec, std::span<const db_value> values, db_soft_delete_filter filter);

    template <typename entity_type>
    void add(db_query& query, std::string_view root_alias, std::string_view path, std::string_view alias = {}, db_join_type join = db_join_type::left, db_expression condition = {}) {
        if constexpr (db_primary_key_count<entity_type>() == 0) {
            throw std::invalid_argument("relation loading requires a primary key on the root entity");
        } else {
            validate_add_alias(alias);
            // normalize() reads a leading component as the root alias or a
            // loaded relation's alias; reject paths where it also names a
            // root relation, so the requested relation is never replaced.
            if (const auto dot = path.find('.'); dot != std::string_view::npos) {
                const auto head = path.substr(0, dot);
                if (has_alias_prefix(root_alias, head) && names_relation<entity_type>(head)) {
                    throw std::invalid_argument("relation path is ambiguous between an alias and a relation name");
                }
            }
            auto normalized = normalize(root_alias, path);
            validate_path<entity_type>(normalized, 0);
            require_available_alias(query, normalized, alias, join, condition.empty());
            if (nodes_.empty()) {
                column_count_ = std::tuple_size_v<db_model_columns_t<entity_type>>;
            }
            add_path<entity_type>(query, root_alias, normalized, root, alias, join, condition);
        }
    }

    template <typename entity_type>
    [[nodiscard]] static const db_entity_relation_directory& relation_directory() noexcept {
        static constexpr db_entity_relation_directory dir{
            .resolve_ = [](std::string_view relation_name, db_relation_join_spec& out_spec, const db_entity_relation_directory*& out_target) noexcept -> bool {
            bool matched = false;
            for_each_descriptor<db_model_relations_t<entity_type>>([&]<typename relation_type, std::size_t> {
                if (!matched && relation_name == relation_type::name.view()) {
                    validate_db_relation<entity_type, relation_type>();
                    using target_type = typename relation_type::target_entity_type;
                    out_spec = relation_join_spec<entity_type, relation_type>();
                    out_target = &relation_directory<target_type>();
                    matched = true;
                }
            });
            return matched;
        },
        };
        return dir;
    }

    template <typename entity_type>
    static void join_relation(
        db_query& query,
        std::string_view root_alias,
        std::vector<db_joined_relation_alias>& joined_aliases,
        const db_relation_plan* hydrated,
        std::string_view relation_path,
        std::string_view alias,
        db_join_type join,
        db_expression condition = {}) {
        join_relation_from_directory(query, root_alias, relation_directory<entity_type>(), joined_aliases, hydrated, relation_path, alias, join, condition);
    }

    template <typename entity_type>
    [[nodiscard]] std::optional<db_query> prepare(const db_query& query, std::string_view root_alias, db_driver driver) const {
        return prepare_entity_read(query, db_entity_meta<entity_type>.primary_keys_, root_alias, driver);
    }

private:
    friend class db_query_builder_core;

    static void validate_add_alias(std::string_view alias);
    [[nodiscard]] bool has_alias_prefix(std::string_view root_alias, std::string_view head) const noexcept;
    void require_available_alias(const db_query& query, std::string_view normalized, std::string_view alias, db_join_type join, bool no_condition) const;
    static void join_relation_from_directory(
        db_query& query,
        std::string_view root_alias,
        const db_entity_relation_directory& root_directory,
        std::vector<db_joined_relation_alias>& joined_aliases,
        const db_relation_plan* hydrated,
        std::string_view relation_path,
        std::string_view alias,
        db_join_type join,
        db_expression condition);
    static void join_relation_spec(db_query& query, std::string_view source_alias, std::string_view alias, db_join_type join, db_expression condition, const db_relation_join_spec& spec);
    [[nodiscard]] std::string normalize(std::string_view root_alias, std::string_view path) const;
    [[nodiscard]] static bool uses_source_name(const db_query& query, std::string_view name);
    [[nodiscard]] static bool uses_projection_name(const db_query& query, std::string_view name);
    // Returns the rewritten query, or nullopt when the original query can
    // load relations unchanged.
    [[nodiscard]] static std::optional<db_query> prepare_entity_read(const db_query& query, std::span<const std::string_view> primary_key, std::string_view root_alias, db_driver driver);
    [[nodiscard]] std::string unique_alias(const db_query& query, std::string_view reserved);
    [[nodiscard]] static std::string unique_projection(const db_query& query, std::size_t& next);
    static void append_preload_filter(db_query& query, std::string_view alias, std::span<const std::string_view> columns, std::span<const db_value> values);
    static void conjunction(db_query& query, db_expression& predicate, db_expression term);
    [[nodiscard]] static db_expression join_condition(db_query& query, std::string_view local, std::string_view referenced, std::span<const db_join_column_pair> columns);
    static void append_relation_joins(db_query& query, std::string_view source_alias, std::string_view target_alias, std::string_view junction_alias, db_join_type join, db_expression extra_condition, const db_relation_join_spec& spec);
    [[nodiscard]] std::size_t ensure_node(db_query& query, std::string_view root_alias, std::size_t parent_value, std::size_t relation_index, std::string_view name, bool is_terminal, std::string_view requested_alias, db_join_type requested_join, db_expression condition, const db_relation_join_spec& spec, const db_entity_runtime_meta& target_meta, const db_entity_relation_directory& target_directory);

    template <typename entity_type, typename relation_type>
    [[nodiscard]] static constexpr db_relation_join_spec relation_join_spec() noexcept {
        using mapping_type = db_relation_mapping<entity_type, relation_type>;
        using target_type = typename relation_type::target_entity_type;
        if constexpr (mapping_type::through_join_table) {
            return {
                .target_table_ = db_table_name<target_type>(),
                .junction_table_ = mapping_type::table_name(),
                .source_columns_ = db_junction_join_column_pairs<entity_type, typename mapping_type::source_columns_type>,
                .target_columns_ = db_junction_join_column_pairs<target_type, typename mapping_type::target_columns_type>,
            };
        } else {
            return {
                .target_table_ = db_table_name<target_type>(),
                .source_columns_ = db_join_column_pairs<entity_type, target_type, typename mapping_type::join_columns_type>,
            };
        }
    }

    template <typename entity_type>
    [[nodiscard]] static bool names_relation(std::string_view name) {
        bool found = false;
        for_each_descriptor<db_model_relations_t<entity_type>>([&]<typename relation_type, std::size_t> {
            found = found || name == relation_type::name.view();
        });
        return found;
    }

    template <typename entity_type>
    static void validate_path(std::string_view path, std::size_t depth) {
        const auto [name, rest] = split_relation_path(path, depth);
        bool found = false;
        for_each_descriptor<db_model_relations_t<entity_type>>([&]<typename relation_type, std::size_t> {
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

    template <typename entity_type>
    void add_path(db_query& query, std::string_view root_alias, std::string_view path, std::size_t parent_value, std::string_view requested_alias, db_join_type requested_join, db_expression condition) {
        const auto dot = path.find('.');
        const auto name = path.substr(0, dot);
        const auto rest = dot == std::string_view::npos ? std::string_view{} : path.substr(dot + 1);
        for_each_descriptor<db_model_relations_t<entity_type>>([&]<typename relation_type, std::size_t i> {
            if (name != relation_type::name.view()) {
                return;
            }
            using target_type = typename relation_type::target_entity_type;
            const auto index = ensure_node(
                query,
                root_alias,
                parent_value,
                i,
                name,
                rest.empty(),
                requested_alias,
                requested_join,
                rest.empty() ? condition : db_expression{},
                relation_join_spec<entity_type, relation_type>(),
                db_entity_meta<target_type>,
                relation_directory<target_type>());
            if (!rest.empty()) {
                add_path<target_type>(query, root_alias, rest, index, requested_alias, requested_join, condition);
            }
        });
    }

    std::vector<node_type> nodes_;
    std::size_t column_count_{0};
    std::size_t next_alias_{0};
    std::size_t next_projection_{0};
};

struct db_relation_entity_ops;

struct db_relation_child_ops final {
    bool is_collection_{false};
    const db_relation_entity_ops& (*target_ops_)() noexcept;
    void* (*ensure_collection_)(void* parent);
    void (*append_collection_child_)(void* collection, const db_row& row, std::span<const std::size_t> col_map);
    void* (*collection_at_)(void* collection, std::size_t index) noexcept;
    std::size_t (*collection_size_)(const void* collection) noexcept;
    void (*set_to_one_null_)(void* parent);
    void* (*emplace_to_one_child_)(void* parent, const db_row& row, std::span<const std::size_t> col_map);
    void* (*mutable_to_one_child_)(void* parent) noexcept;
};

struct db_relation_entity_ops final {
    const db_entity_runtime_meta* meta_;
    std::span<const db_relation_child_ops> relations_;
    std::size_t (*append_root_)(void* result_rows, const db_row& row, std::span<const std::size_t> col_map);
    void* (*root_at_)(void* result_rows, std::size_t index) noexcept;
};

void decode_related_entities(const db_relation_plan& plan, const db_rows& rows, const db_relation_entity_ops& ops, void* result);

template <typename entity_type>
void decode_relation_entity_columns(entity_type& entity, const db_row& row, std::span<const std::size_t> col_map) {
    for_each_descriptor<db_model_columns_t<entity_type>>([&]<typename column_type, std::size_t i> {
        decode_entity_field<entity_type, column_type>(entity, row[col_map[i]]);
    });
    entity.clear_dirty();
}

template <typename entity_type>
[[nodiscard]] const db_relation_entity_ops& relation_decode_ops() noexcept;

template <typename entity_type, typename relation_type>
[[nodiscard]] constexpr db_relation_child_ops make_relation_child_entry() noexcept {
    using target_type = typename relation_type::target_entity_type;
    if constexpr (relation_type::is_collection) {
        return {
            .is_collection_ = true,
            .target_ops_ = &relation_decode_ops<target_type>,
            .ensure_collection_ = [](void* parent) -> void* {
            return std::addressof(model_access::extension<relation_type::name>(*static_cast<entity_type*>(parent)).ensure());
        },
            .append_collection_child_ = [](void* collection, const db_row& row, std::span<const std::size_t> col_map) {
            target_type child_value;
            decode_relation_entity_columns(child_value, row, col_map);
            static_cast<model_array<target_type>*>(collection)->push_back(std::move(child_value));
        },
            .collection_at_ = [](void* collection, std::size_t index) noexcept -> void* {
            return std::addressof((*static_cast<model_array<target_type>*>(collection))[index]);
        },
            .collection_size_ = [](const void* collection) noexcept -> std::size_t {
            return static_cast<const model_array<target_type>*>(collection)->size();
        },
            .set_to_one_null_ = nullptr,
            .emplace_to_one_child_ = nullptr,
            .mutable_to_one_child_ = nullptr,
        };
    } else {
        return {
            .is_collection_ = false,
            .target_ops_ = &relation_decode_ops<target_type>,
            .ensure_collection_ = nullptr,
            .append_collection_child_ = nullptr,
            .collection_at_ = nullptr,
            .collection_size_ = nullptr,
            .set_to_one_null_ = [](void* parent) {
            auto& entity = *static_cast<entity_type*>(parent);
            if (entity.template is_present<relation_type::name>() && !entity.template is_null<relation_type::name>()) {
                throw conversion_error(conversion_error::code_type::unexpected_row_count, "inconsistent to-one rows in a relation query");
            }
            model_access::extension<relation_type::name>(entity).set_null();
        },
            .emplace_to_one_child_ = [](void* parent, const db_row& row, std::span<const std::size_t> col_map) -> void* {
            auto& entity = *static_cast<entity_type*>(parent);
            if (entity.template is_present<relation_type::name>()) {
                throw conversion_error(conversion_error::code_type::unexpected_row_count, "to-one relation returned more than one target");
            }
            auto& child_value = model_access::extension<relation_type::name>(entity).emplace();
            decode_relation_entity_columns(child_value, row, col_map);
            return std::addressof(child_value);
        },
            .mutable_to_one_child_ = [](void* parent) noexcept -> void* {
            return std::addressof(model_access::extension<relation_type::name>(*static_cast<entity_type*>(parent)).mutable_value());
        },
        };
    }
}

template <typename entity_type>
[[nodiscard]] const db_relation_entity_ops& relation_decode_ops() noexcept {
    using relations_type = db_model_relations_t<entity_type>;
    static constexpr auto relations = [] {
        std::array<db_relation_child_ops, std::tuple_size_v<relations_type>> entries{};
        for_each_descriptor<relations_type>([&]<typename relation_type, std::size_t i> {
            entries[i] = make_relation_child_entry<entity_type, relation_type>();
        });
        return entries;
    }();
    static constexpr db_relation_entity_ops ops{
        .meta_ = &db_entity_meta<entity_type>,
        .relations_ = std::tuple_size_v<relations_type> == 0
            ? std::span<const db_relation_child_ops>{}
            : std::span<const db_relation_child_ops>(relations),
        .append_root_ = [](void* result_rows, const db_row& row, std::span<const std::size_t> col_map) -> std::size_t {
        auto& result = *static_cast<model_array<entity_type>*>(result_rows);
        const auto index = result.size();
        entity_type entity;
        decode_relation_entity_columns(entity, row, col_map);
        result.push_back(std::move(entity));
        return index;
    },
        .root_at_ = [](void* result_rows, std::size_t index) noexcept -> void* {
        return std::addressof((*static_cast<model_array<entity_type>*>(result_rows))[index]);
    },
    };
    return ops;
}

template <typename entity_type>
struct db_map_related_entities final {
    db_relation_plan plan_;
    model_array<entity_type> operator()(const db_rows& rows) const {
        model_array<entity_type> result;
        decode_related_entities(plan_, rows, relation_decode_ops<entity_type>(), &result);
        return result;
    }
};

template <typename entity_type>
struct db_map_first_related_entity final {
    db_relation_plan plan_;
    std::optional<entity_type> operator()(db_rows&& rows) {
        model_array<entity_type> entities;
        decode_related_entities(plan_, rows, relation_decode_ops<entity_type>(), &entities);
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
    const auto [name, rest] = db_relation_plan::split_relation_path(path, depth);
    bool found = false;
    for_each_descriptor<db_model_relations_t<entity_type>>([&]<typename relation_type, std::size_t index> {
        if (name != relation_type::name.view()) {
            return;
        }
        found = true;
        validate_db_relation<entity_type, relation_type>();
        db_preload_node* existing = nullptr;
        for (auto& child : children) {
            if (child.relation_ == index) {
                existing = &child;
                break;
            }
        }
        // Publish a new prefix only after its entire suffix is valid.
        db_preload_node fresh{.relation_ = index};
        if (!rest.empty()) {
            auto& node = existing == nullptr ? fresh : *existing;
            add_preload_path_into<typename relation_type::target_entity_type>(node.children_, rest, depth + 1);
        }
        if (existing == nullptr) {
            children.push_back(std::move(fresh));
        }
    });
    if (!found) {
        throw std::invalid_argument("unknown database entity relation");
    }
}

void append_preload_key_bool(std::string& key, bool value);
void append_preload_key_signed(std::string& key, std::int64_t value);
void append_preload_key_unsigned(std::string& key, std::uint64_t value);
void append_preload_key_double(std::string& key, double value);
void append_preload_key_sized(std::string& key, char tag, std::string_view value);
void append_preload_key_uuid(std::string& key, std::string_view bytes);
void append_preload_key_decimal(std::string& key, const decimal& value);
void append_preload_key_civil_date(std::string& key, civil_date value);
void append_preload_key_timestamp(std::string& key, std::int64_t microseconds);

template <typename val_type>
void append_select_in_key_part(std::string& key, const val_type& value) {
    using type = std::remove_cvref_t<val_type>;
    if constexpr (std::is_same_v<type, bool>) {
        append_preload_key_bool(key, value);
    } else if constexpr (is_model_integer<type>) {
        if constexpr (std::is_signed_v<type>) {
            if (value < 0) {
                append_preload_key_signed(key, static_cast<std::int64_t>(value));
            } else {
                append_preload_key_unsigned(key, static_cast<std::uint64_t>(value));
            }
        } else {
            append_preload_key_unsigned(key, static_cast<std::uint64_t>(value));
        }
    } else if constexpr (std::is_floating_point_v<type>) {
        append_preload_key_double(key, static_cast<double>(value));
    } else if constexpr (std::is_same_v<type, std::string>) {
        append_preload_key_sized(key, 's', std::string_view(value));
    } else if constexpr (std::is_same_v<type, std::vector<std::byte>>) {
        append_preload_key_sized(key, 'x', as_chars(byte_view(value)));
    } else if constexpr (std::is_same_v<type, uuid>) {
        append_preload_key_uuid(key, as_chars(value.bytes()));
    } else if constexpr (std::is_same_v<type, decimal>) {
        append_preload_key_decimal(key, value);
    } else if constexpr (is_civil_date<type>) {
        append_preload_key_civil_date(key, value);
    } else if constexpr (is_chrono_timestamp<type>) {
        append_preload_key_timestamp(key, std::chrono::duration_cast<std::chrono::microseconds>(value.time_since_epoch()).count());
    } else if constexpr (is_ruvia_enum<type>) {
        append_preload_key_sized(key, 'e', require_enum_name(value));
    } else {
        static_assert(std::is_same_v<type, void>, "unsupported select_in relation key type");
    }
}

template <typename key_columns, typename entity_type>
[[nodiscard]] bool extract_join_key(const entity_type& entity, std::string& key) {
    key.clear();
    bool complete = true;
    for_each_descriptor<key_columns>([&]<typename column_type, std::size_t> {
        if (!entity.template has_value<column_type::local>() && !entity.template is_null<column_type::local>()) {
            throw std::logic_error("select_in relation preload requires join key column to be loaded");
        }
        if (entity.template is_null<column_type::local>()) {
            complete = false;
        } else if (complete) {
            append_select_in_key_part(key, model_field_direct_value<column_type::local>(entity));
        }
    });
    return complete;
}

struct db_preload_edge final {
    std::size_t owner_;
    std::size_t target_;
};

class db_preload_owner_index;
class db_preload_junction_index;

[[nodiscard]] std::size_t preload_owner_find(const db_preload_owner_index& index, std::string_view key) noexcept;
[[nodiscard]] bool preload_junction_record_edge(db_preload_junction_index& index, std::size_t owner_head, const std::string* pk_key, std::size_t current_target_count);

struct db_preload_ops final {
    db_preload_query_spec query_spec_;
    bool (*prepare_root_key_)(void* roots, std::size_t index, std::string& key);
    void (*append_owner_values_)(const void* roots, std::span<const std::size_t> owners, std::vector<db_value>& out);
    std::size_t (*process_direct_batch_)(const db_rows& rows, void* roots, std::size_t root_count, const db_preload_owner_index& owners, std::span<const std::size_t> previous, void* targets);
    void (*attach_direct_targets_)(void* roots, std::size_t root_count, const db_preload_owner_index& owners, std::span<const std::size_t> previous, void* targets);
    void (*process_junction_batch_)(const db_rows& rows, void* roots, std::size_t root_count, const db_preload_owner_index& owners, std::span<const std::size_t> previous, void* targets, db_preload_junction_index* junction);
    void (*attach_junction_targets_)(void* roots, std::size_t root_count, std::span<const std::size_t> previous, void* targets, std::span<const db_preload_edge> edges, std::span<std::size_t> references);
    task<void> (*run_nested_)(const db_statement_runner& runner, void* roots, std::size_t root_count, std::span<const db_preload_node> children, db_soft_delete_filter filter);
    task<void> (*preload_children_)(const db_statement_runner& runner, void* targets, std::span<const db_preload_node> children, db_soft_delete_filter filter);
};

using db_preload_ops_getter = const db_preload_ops& (*)() noexcept;

[[nodiscard]] task<void> execute_preload_relation(
    const db_statement_runner& runner,
    void* roots,
    std::size_t root_count,
    std::span<const db_preload_node> children,
    db_soft_delete_filter filter,
    const db_preload_ops& ops,
    void* targets);

[[nodiscard]] task<void> execute_preload_nodes(
    const db_statement_runner& runner,
    void* roots,
    std::size_t root_count,
    std::span<const db_preload_ops_getter> relation_ops,
    std::span<const db_preload_node> nodes,
    db_soft_delete_filter filter);

template <typename entity_type>
[[nodiscard]] task<void> preload_entity_rows(const db_statement_runner& runner, std::span<entity_type> roots, std::span<const db_preload_node> nodes, db_soft_delete_filter filter);

template <typename source_type, typename relation_type>
void attach_preloaded_target(source_type* roots, std::size_t root_count, std::span<const std::size_t> previous, std::size_t i, typename relation_type::target_entity_type& target, std::size_t remaining_edges = 0) {
    // Owners have independent graphs. Move only into the final owner of
    // the last junction edge; the common one-owner case needs no chain.
    while (i != root_count) {
        auto& owner = roots[i];
        i = previous.empty() ? root_count : previous[i];
        const bool last = remaining_edges == 0 && i == root_count;
        if constexpr (relation_type::is_collection) {
            auto& collection = model_access::extension<relation_type::name>(owner).mutable_value();
            if (last) {
                collection.push_back(std::move(target));
            } else {
                collection.push_back(target.clone());
            }
        } else {
            if (owner.template has_value<relation_type::name>()) {
                throw conversion_error(conversion_error::code_type::unexpected_row_count, "to-one relation returned more than one target");
            }
            model_access::extension<relation_type::name>(owner).emplace() = last ? std::move(target) : target.clone();
        }
    }
}

template <typename source_type, typename relation_type, typename key_columns>
[[nodiscard]] const db_preload_ops& preload_relation_ops() noexcept;

template <typename source_type, typename relation_type, typename key_columns>
[[nodiscard]] task<void> preload_nested_relation(const db_statement_runner& runner, void* raw_roots, std::size_t root_count, std::span<const db_preload_node> children, db_soft_delete_filter filter) {
    model_array<typename relation_type::target_entity_type> targets;
    co_await execute_preload_relation(runner, raw_roots, root_count, children, filter, preload_relation_ops<source_type, relation_type, key_columns>(), &targets);
}

template <typename source_type, typename relation_type, typename key_columns>
[[nodiscard]] const db_preload_ops& preload_relation_ops() noexcept {
    using target_type = typename relation_type::target_entity_type;
    using mapping_type = db_relation_mapping<source_type, relation_type>;

    static constexpr db_preload_query_spec query_spec = [] {
        if constexpr (mapping_type::through_join_table) {
            return db_preload_query_spec{
                .target_meta_ = &db_entity_meta<target_type>,
                .junction_table_ = mapping_type::table_name(),
                .target_join_columns_ = db_junction_join_column_pairs<target_type, typename mapping_type::target_columns_type>,
                .filter_columns_ = db_junction_filter_column_names<key_columns>,
                .is_collection_ = relation_type::is_collection,
            };
        } else {
            return db_preload_query_spec{
                .target_meta_ = &db_entity_meta<target_type>,
                .filter_columns_ = db_referenced_column_names<target_type, key_columns>,
                .is_collection_ = relation_type::is_collection,
            };
        }
    }();

    constexpr auto make_ops = []() constexpr -> db_preload_ops {
        db_preload_ops result{
            .query_spec_ = query_spec,
            .prepare_root_key_ = [](void* raw_roots, std::size_t index, std::string& key) -> bool {
            auto& owner = static_cast<source_type*>(raw_roots)[index];
            if constexpr (relation_type::is_collection) {
                (void)model_access::extension<relation_type::name>(owner).ensure();
            } else {
                model_access::extension<relation_type::name>(owner).set_null();
            }
            return extract_join_key<key_columns>(owner, key);
        },
            .append_owner_values_ = [](const void* raw_roots, std::span<const std::size_t> owners, std::vector<db_value>& out) {
            const auto* roots = static_cast<const source_type*>(raw_roots);
            for (const auto owner : owners) {
                for_each_descriptor<key_columns>([&]<typename column_type, std::size_t> {
                    out.push_back(entity_db_value(model_field_direct_value<column_type::local>(roots[owner])));
                });
            }
        },
            .process_direct_batch_ = nullptr,
            .attach_direct_targets_ = nullptr,
            .process_junction_batch_ = nullptr,
            .attach_junction_targets_ = nullptr,
            .run_nested_ = &preload_nested_relation<source_type, relation_type, key_columns>,
            .preload_children_ = [](const db_statement_runner& runner, void* raw_targets, std::span<const db_preload_node> children, db_soft_delete_filter filter) -> task<void> {
            auto& targets = *static_cast<model_array<target_type>*>(raw_targets);
            return preload_entity_rows<target_type>(runner, targets, children, filter);
        },
        };
        if constexpr (!mapping_type::through_join_table) {
            result.process_direct_batch_ = [](const db_rows& rows, void* raw_roots, std::size_t root_count, const db_preload_owner_index& owners, std::span<const std::size_t> previous, void* raw_targets) -> std::size_t {
                const db_entity_row_decoder<target_type> decoder(rows.column_names());
                if (raw_targets != nullptr) {
                    auto& targets = *static_cast<model_array<target_type>*>(raw_targets);
                    if (targets.empty()) {
                        targets.reserve(rows.size());
                    }
                    for (const auto& row : rows) {
                        targets.push_back(decoder.decode(row));
                    }
                    return targets.size();
                }
                auto* const roots = static_cast<source_type*>(raw_roots);
                std::string key;
                using reverse_columns = typename reverse_db_join_columns<key_columns>::type;
                for (const auto& row : rows) {
                    auto target = decoder.decode(row);
                    if (extract_join_key<reverse_columns>(target, key)) {
                        if (const auto match = preload_owner_find(owners, key); match != root_count) {
                            attach_preloaded_target<source_type, relation_type>(roots, root_count, previous, match, target);
                        }
                    }
                }
                return 0;
            };
            result.attach_direct_targets_ = [](void* raw_roots, std::size_t root_count, const db_preload_owner_index& owners, std::span<const std::size_t> previous, void* raw_targets) {
                auto* const roots = static_cast<source_type*>(raw_roots);
                auto& targets = *static_cast<model_array<target_type>*>(raw_targets);
                std::string key;
                using reverse_columns = typename reverse_db_join_columns<key_columns>::type;
                for (auto& target : targets) {
                    if (extract_join_key<reverse_columns>(target, key)) {
                        if (const auto match = preload_owner_find(owners, key); match != root_count) {
                            attach_preloaded_target<source_type, relation_type>(roots, root_count, previous, match, target);
                        }
                    }
                }
            };
        } else {
            result.process_junction_batch_ = [](const db_rows& rows, void* raw_roots, std::size_t root_count, const db_preload_owner_index& owners, std::span<const std::size_t> previous, void* raw_targets, db_preload_junction_index* junction) {
                const db_entity_row_decoder<target_type> decoder(rows.column_names());
                auto* const roots = static_cast<source_type*>(raw_roots);
                std::string key;
                for (const auto& row : rows) {
                    key.clear();
                    for_each_descriptor<key_columns>([&]<typename column_type, std::size_t i> {
                        using value_type = db_field_value_type_t<source_type, column_type::local>;
                        constexpr auto target_columns = std::tuple_size_v<db_model_columns_t<target_type>>;
                        append_select_in_key_part(key, decode_db_field<value_type>(row[target_columns + i]));
                    });
                    const auto match = preload_owner_find(owners, key);
                    if (match == root_count) {
                        continue;
                    }
                    auto target = decoder.decode(row);
                    if (raw_targets == nullptr) {
                        attach_preloaded_target<source_type, relation_type>(roots, root_count, previous, match, target);
                        continue;
                    }
                    auto& targets = *static_cast<model_array<target_type>*>(raw_targets);
                    const std::string* pk_key = nullptr;
                    if constexpr (db_primary_key_count<target_type>() > 0) {
                        key.clear();
                        for_each_descriptor<db_model_columns_t<target_type>>([&]<typename column_type, std::size_t> {
                            if constexpr (column_type::options.primary_key_) {
                                append_select_in_key_part(key, model_field_direct_value<column_type::name>(target));
                            }
                        });
                        pk_key = &key;
                    }
                    if (preload_junction_record_edge(*junction, match, pk_key, targets.size())) {
                        targets.push_back(std::move(target));
                    }
                }
            };
            result.attach_junction_targets_ = [](void* raw_roots, std::size_t root_count, std::span<const std::size_t> previous, void* raw_targets, std::span<const db_preload_edge> edges, std::span<std::size_t> references) {
                auto* const roots = static_cast<source_type*>(raw_roots);
                auto& targets = *static_cast<model_array<target_type>*>(raw_targets);
                for (const auto& link : edges) {
                    attach_preloaded_target<source_type, relation_type>(roots, root_count, previous, link.owner_, targets[link.target_], --references[link.target_]);
                }
            };
        }
        return result;
    };

    static constexpr db_preload_ops ops = make_ops();
    return ops;
}

template <typename entity_type>
task<void> preload_entity_rows(const db_statement_runner& runner, std::span<entity_type> roots, std::span<const db_preload_node> nodes, db_soft_delete_filter filter) {
    // Path resolution already selected the descriptor. Normalize the junction
    // direction here so that every loader reads the local key from its owner.
    using relations = db_model_relations_t<entity_type>;
    static constexpr auto loaders = [] {
        std::array<db_preload_ops_getter, std::tuple_size_v<relations>> result{};
        for_each_descriptor<relations>([&]<typename relation_type, std::size_t index> {
            using mapping = db_relation_mapping<entity_type, relation_type>;
            if constexpr (mapping::through_join_table) {
                using columns = typename reverse_db_join_columns<typename mapping::source_columns_type>::type;
                result[index] = &preload_relation_ops<entity_type, relation_type, columns>;
            } else {
                result[index] = &preload_relation_ops<entity_type, relation_type, typename mapping::join_columns_type>;
            }
        });
        return result;
    }();
    const auto table = std::tuple_size_v<relations> == 0
        ? std::span<const db_preload_ops_getter>{}
        : std::span<const db_preload_ops_getter>(loaders);
    return execute_preload_nodes(runner, roots.data(), roots.size(), table, nodes, filter);
}

}  // namespace detail

}  // namespace ruvia

#endif  // RUVIA_ENABLE_DATABASE
