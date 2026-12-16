#pragma once

#ifdef RUVIA_ENABLE_DATABASE

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "ruvia/borrowed_text.h"
#include "ruvia/db_config.h"
#include "ruvia/db_entity.h"
#include "ruvia/db_expr.h"
#include "ruvia/db_migration.h"
#include "ruvia/db_query.h"
#include "ruvia/entity_storage.h"

namespace ruvia {

class db_schema;
class pg_schema;
class pg_timescale;
class pg_procedure;
template <typename derived_type>
class db_schema_clauses;

enum class db_referential_action : std::uint8_t { no_action,
    restrict,
    cascade,
    set_null,
    set_default };
enum class db_constraint_kind : std::uint8_t { primary_key,
    unique,
    foreign_key,
    check };

struct db_schema_column final {
    borrowed_text name_{};
    db_type_definition type_{};
    bool nullable_{false};
    bool primary_key_{false};
    bool unique_{false};
    bool identity_{false};
    db_expr default_value_{};
    db_generated_type generated_type_{db_generated_type::none};
    db_expr as_expression_{};
};

struct db_schema_constraint final {
    borrowed_text name_{};
    db_constraint_kind kind_{db_constraint_kind::check};
    std::vector<borrowed_text> columns_{};
    borrowed_text referenced_table_{};
    std::vector<borrowed_text> referenced_columns_{};
    db_referential_action on_delete_{db_referential_action::no_action};
    db_referential_action on_update_{db_referential_action::no_action};
    db_expr check_{};
};

struct db_table_definition final {
    borrowed_text name_{};
    std::vector<db_schema_column> columns_{};
    std::vector<db_schema_constraint> constraints_{};
    bool if_not_exists_{false};
    bool temporary_{false};
};

struct db_index_key final {
    borrowed_text column_{};
    order_direction order_{order_direction::asc};
};

struct db_index_definition final {
    borrowed_text name_{};
    borrowed_text table_{};
    std::vector<db_index_key> keys_{};
    bool unique_{false};
    bool if_not_exists_{false};
};

struct db_schema_options final {
    db_driver driver_{db_driver::unspecified};
};

struct db_column_default final {
    borrowed_text column_{};
    db_expr value_{};
};
struct db_column_generated final {
    borrowed_text column_{};
    db_expr expression_{};
};
struct db_entity_table_options final {
    std::vector<db_column_default> defaults_{};
    std::vector<db_column_generated> generated_columns_{};
    std::vector<db_schema_constraint> constraints_{};
    bool if_not_exists_{false};
    bool temporary_{false};
};

struct db_create_options final {
    bool if_not_exists_{false};
};

struct db_drop_options final {
    bool if_exists_{false};
};

struct db_replace_options final {
    bool replace_{false};
};

struct db_column_rename final {
    borrowed_text from_{};
    borrowed_text to_{};
};

namespace detail {

[[nodiscard]] std::string db_constraint_name(std::string_view table, std::string_view relation, std::string_view suffix, db_driver driver);

template <typename column_type>
[[nodiscard]] db_type_definition entity_column_type() {
    db_type_definition type{.data_type_ = column_type::data_type, .length_ = column_type::options.length_, .precision_ = column_type::options.precision_, .scale_ = column_type::options.scale_};
    if constexpr (is_std_vector<typename column_type::value_type>::value) {
        using item_type = typename is_std_vector<typename column_type::value_type>::value_type;
        if constexpr (column_type::options.data_type_ == db_data_type::inferred || column_type::options.data_type_ == db_data_type::array) {
            type.data_type_ = db_entity_type_traits<item_type>::data_type;
        }
        type.array_ = true;
    }
    if constexpr (!column_type::options.enum_name_.view().empty()) {
        type.custom_name_ = column_type::options.enum_name_.view();
        type.data_type_ = db_data_type::inferred;
    }
    return type;
}

template <typename entity_type, typename table_type, typename options_type>
void populate_entity_table(table_type& table_value, const options_type& options, db_driver driver, std::vector<std::string>& generated_names) {
    using column_item_type = typename decltype(table_value.columns_)::value_type;
    using constraint_item_type = typename decltype(table_value.constraints_)::value_type;
    table_value.columns_.reserve(std::tuple_size_v<typename entity_type::columns_type>);
    table_value.constraints_.reserve(options.constraints_.size() + 1U + std::tuple_size_v<typename entity_type::relations_type> * 2U);
    table_value.constraints_.assign(options.constraints_.begin(), options.constraints_.end());
    std::vector<borrowed_text> primary;
    primary.reserve(db_primary_key_count<entity_type>());
    for_each_descriptor<typename entity_type::columns_type>([&]<typename c_type, std::size_t> {
        column_item_type column{};
        column.name_ = c_type::name.view();
        column.type_ = entity_column_type<c_type>();
        column.nullable_ = c_type::options.nullable_;
        column.generated_type_ = c_type::options.generated_type_;
        if constexpr (!c_type::options.enum_name_.view().empty()) {
            if (driver != db_driver::postgresql) {
                throw std::invalid_argument("entity enum_name requires PostgreSQL");
            }
        }
        if constexpr (!c_type::options.default_expression_.view().empty()) {
            column.default_value_ = db_expr::raw_sql(c_type::options.default_expression_.view());
        } else if constexpr (c_type::options.create_date_ || c_type::options.update_date_) {
            column.default_value_ = db_expr::now();
        } else if constexpr (c_type::options.version_) {
            column.default_value_ = db_expr::value(1);
        }
        if constexpr (c_type::options.primary_key_) {
            primary.push_back(column.name_);
        }
        if constexpr (c_type::options.identity_) {
            if constexpr (std::same_as<decltype(column.identity_), bool>) {
                column.identity_ = true;
            } else {
                column.identity_ = static_cast<decltype(column.identity_)>(1);
            }
        }
        for (const auto& value : options.generated_columns_) {
            if (value.column_ == column.name_) {
                if (!column.as_expression_.empty()) {
                    throw std::invalid_argument("duplicate entity generated column");
                }
                column.as_expression_ = value.expression_;
            }
        }
        for (const auto& value : options.defaults_) {
            if (value.column_ == column.name_) {
                if (!column.default_value_.empty()) {
                    throw std::invalid_argument("duplicate entity column default");
                }
                column.default_value_ = value.value_;
            }
        }
        table_value.columns_.push_back(std::move(column));
    });
    for (const auto& value : options.generated_columns_) {
        bool found = false;
        for (const auto& column : table_value.columns_) {
            if (column.name_ == value.column_) {
                found = true;
                if (value.expression_.empty()) {
                    throw std::invalid_argument("entity generated column requires an expression");
                }
                if (column.generated_type_ == db_generated_type::none) {
                    throw std::invalid_argument("entity generated column requires generated metadata");
                }
            }
        }
        if (!found) {
            throw std::invalid_argument("entity generated column requires a known column");
        }
    }
    for (auto& column : table_value.columns_) {
        if (column.generated_type_ != db_generated_type::none) {
            if (column.as_expression_.empty()) {
                throw std::invalid_argument("generated column requires an expression");
            }
            const bool has_identity = [&] {
                if constexpr (std::same_as<decltype(column.identity_), bool>) {
                    return column.identity_;
                } else {
                    return static_cast<std::uint8_t>(column.identity_) != 0;
                }
            }();
            if (has_identity || !column.default_value_.empty()) {
                throw std::invalid_argument("generated column conflicts with identity or default");
            }
        }
    }
    for (const auto& value : options.defaults_) {
        bool found = false;
        for (const auto& column : table_value.columns_) {
            found |= column.name_ == value.column_;
        }
        if (!found || value.value_.empty()) {
            throw std::invalid_argument("entity default requires a known column and an expression");
        }
    }
    // Constraints borrow their names, so the reserve keeps these strings in place.
    generated_names.reserve(1 + std::tuple_size_v<typename entity_type::relations_type> * 2);
    if (!primary.empty()) {
        const auto& pkey_name = generated_names.emplace_back(db_constraint_name(entity_type::table_name(), {}, "pkey", driver));
        constraint_item_type pk{};
        pk.name_ = pkey_name;
        pk.kind_ = db_constraint_kind::primary_key;
        pk.columns_ = std::move(primary);
        table_value.constraints_.push_back(std::move(pk));
    }
    for_each_descriptor<typename entity_type::relations_type>([&]<typename r_type, std::size_t> {
        if constexpr (!r_type::is_collection && r_type::is_owning) {
            validate_db_relation<entity_type, r_type>();
            using mapping_type = db_relation_mapping<entity_type, r_type>;
            using target_type = typename r_type::target_entity_type;
            const auto& fkey_name = generated_names.emplace_back(db_constraint_name(entity_type::table_name(), r_type::name.view(), "fkey", driver));
            constraint_item_type fk{};
            fk.name_ = fkey_name;
            fk.kind_ = db_constraint_kind::foreign_key;
            fk.referenced_table_ = target_type::table_name();
            constexpr std::size_t join_col_count = std::tuple_size_v<typename mapping_type::join_columns_type>;
            fk.columns_.reserve(join_col_count);
            fk.referenced_columns_.reserve(join_col_count);
            for_each_descriptor<typename mapping_type::join_columns_type>([&]<typename j_type, std::size_t> {
                fk.columns_.emplace_back(j_type::local.view());
                fk.referenced_columns_.emplace_back(j_type::referenced.view());
            });
            table_value.constraints_.push_back(std::move(fk));
            if constexpr (r_type::kind == db_relation_kind::one_to_one) {
                const auto& key_name = generated_names.emplace_back(db_constraint_name(entity_type::table_name(), r_type::name.view(), "key", driver));
                constraint_item_type uq{};
                uq.name_ = key_name;
                uq.kind_ = db_constraint_kind::unique;
                uq.columns_ = table_value.constraints_.back().columns_;
                table_value.constraints_.push_back(std::move(uq));
            }
        }
    });
}

}  // namespace detail

// Shared portable DDL operations mixed into db_schema and dialect-specific
// schema builders via zero-overhead CRTP.
template <typename derived_type>
class db_schema_clauses {
public:
    void create_schema(std::string_view name, const db_create_options& options = {});
    void create_table(const db_table_definition& table);
    template <typename entity_type>
    void create_relation_tables();
    void rename_table(std::string_view table, std::string_view new_name);
    void add_column(std::string_view table, const db_schema_column& column, const db_create_options& options = {});
    void rename_column(std::string_view table, const db_column_rename& rename);
    void set_column_default(std::string_view table, std::string_view column, const db_expr& expression);
    void drop_column_default(std::string_view table, std::string_view column);
    void add_constraint(std::string_view table, const db_schema_constraint& constraint);
    void create_index(const db_index_definition& index);
    template <typename query_type>
    void create_view(std::string_view name, const db_query_clauses<query_type>& query, const db_replace_options& options = {});
    template <typename query_type>
    void execute(const db_query_clauses<query_type>& query);
    [[nodiscard]] std::vector<db_migration> compile(std::string_view id) const;

protected:
    db_schema_clauses() noexcept = default;
    db_schema_clauses(const db_schema_clauses&) = default;
    db_schema_clauses& operator=(const db_schema_clauses&) = default;
    db_schema_clauses(db_schema_clauses&&) noexcept = default;
    db_schema_clauses& operator=(db_schema_clauses&&) noexcept = default;
    ~db_schema_clauses() = default;

private:
    [[nodiscard]] db_schema& target_schema() noexcept {
        return static_cast<derived_type&>(*this).target_schema();
    }
    [[nodiscard]] const db_schema& target_schema() const noexcept {
        return static_cast<const derived_type&>(*this).target_schema();
    }
};

// Portable, versioned schema changes shared by PostgreSQL and MariaDB.
// PostgreSQL-exclusive DDL, PL/pgSQL procedures, and TimescaleDB extensions
// live in db_pg_schema.h. Each operation consumes its expressions synchronously and
// stores only generated, owning SQL.
class db_schema final : public db_schema_clauses<db_schema> {
    using base_type = db_schema_clauses<db_schema>;

public:
    explicit db_schema(db_schema_options options);
    db_schema(const db_schema&) = delete;
    db_schema& operator=(const db_schema&) = delete;
    db_schema(db_schema&&) noexcept = default;
    db_schema& operator=(db_schema&&) = delete;

    using base_type::create_table;
    template <typename entity_type>
    void create_table(const db_entity_table_options& options = {});
    void drop_schema(std::string_view name, const db_drop_options& options = {});
    void drop_table(std::string_view table, const db_drop_options& options = {});
    void drop_column(std::string_view table, std::string_view column, const db_drop_options& options = {});
    void drop_constraint(std::string_view table, std::string_view name, const db_drop_options& options = {});
    void drop_index(std::string_view table, std::string_view name, const db_drop_options& options = {});
    void drop_view(std::string_view name, const db_drop_options& options = {});

    [[nodiscard]] db_driver driver() const noexcept {
        return driver_;
    }

private:
    template <typename>
    friend class db_schema_clauses;
    friend class pg_schema;
    friend class pg_timescale;
    friend class pg_procedure;

    [[nodiscard]] db_schema& target_schema() noexcept {
        return *this;
    }
    [[nodiscard]] const db_schema& target_schema() const noexcept {
        return *this;
    }

    void do_create_schema(std::string_view name, bool if_not_exists);
    void do_create_table(const db_table_definition& table);
    void do_rename_table(std::string_view table, std::string_view name);
    void do_add_column(std::string_view table, const db_schema_column& column, bool if_not_exists);
    void do_rename_column(std::string_view table, std::string_view column, std::string_view name);
    void do_set_column_default(std::string_view table, std::string_view column, const db_expr& expression);
    void do_drop_column_default(std::string_view table, std::string_view column);
    void do_add_constraint(std::string_view table, const db_schema_constraint& constraint);
    void do_create_index(const db_index_definition& index);
    void do_create_view(std::string_view name, const db_query& query, bool replace);
    void do_execute(const db_query& query);
    [[nodiscard]] std::vector<db_migration> do_compile(std::string_view id) const;

    struct statement_type final {
        std::string sql_;
        db_migration_atomicity atomicity_{db_migration_atomicity::transactional};
        bool procedural_{false};
    };
    void append(std::string sql, db_migration_atomicity atomicity = db_migration_atomicity::transactional, bool procedural = false);
    void append_type(std::string& sql, const db_type_definition& type) const;
    void append_column(std::string& sql, const db_schema_column& column) const;
    void append_constraint(std::string& sql, const db_schema_constraint& constraint) const;
    void append_expression(std::string& sql, const db_expr& expression) const;

    db_driver driver_;
    std::vector<statement_type> statements_;
};

template <typename derived_type>
void db_schema_clauses<derived_type>::create_schema(std::string_view name, const db_create_options& options) {
    target_schema().do_create_schema(name, options.if_not_exists_);
}
template <typename derived_type>
void db_schema_clauses<derived_type>::create_table(const db_table_definition& table) {
    target_schema().do_create_table(table);
}
template <typename derived_type>
void db_schema_clauses<derived_type>::rename_table(std::string_view table, std::string_view new_name) {
    target_schema().do_rename_table(table, new_name);
}
template <typename derived_type>
void db_schema_clauses<derived_type>::add_column(std::string_view table, const db_schema_column& column, const db_create_options& options) {
    target_schema().do_add_column(table, column, options.if_not_exists_);
}
template <typename derived_type>
void db_schema_clauses<derived_type>::rename_column(std::string_view table, const db_column_rename& rename) {
    target_schema().do_rename_column(table, rename.from_, rename.to_);
}
template <typename derived_type>
void db_schema_clauses<derived_type>::set_column_default(std::string_view table, std::string_view column, const db_expr& expression) {
    target_schema().do_set_column_default(table, column, expression);
}
template <typename derived_type>
void db_schema_clauses<derived_type>::drop_column_default(std::string_view table, std::string_view column) {
    target_schema().do_drop_column_default(table, column);
}
template <typename derived_type>
void db_schema_clauses<derived_type>::add_constraint(std::string_view table, const db_schema_constraint& constraint) {
    target_schema().do_add_constraint(table, constraint);
}
template <typename derived_type>
void db_schema_clauses<derived_type>::create_index(const db_index_definition& index) {
    target_schema().do_create_index(index);
}
template <typename derived_type>
template <typename query_type>
void db_schema_clauses<derived_type>::create_view(std::string_view name, const db_query_clauses<query_type>& query, const db_replace_options& options) {
    target_schema().do_create_view(name, query.target_query(), options.replace_);
}
template <typename derived_type>
template <typename query_type>
void db_schema_clauses<derived_type>::execute(const db_query_clauses<query_type>& query) {
    target_schema().do_execute(query.target_query());
}
template <typename derived_type>
std::vector<db_migration> db_schema_clauses<derived_type>::compile(std::string_view id) const {
    return target_schema().do_compile(id);
}

template <typename entity_type>
void db_schema::create_table(const db_entity_table_options& options) {
    db_table_definition table_value{.name_ = entity_type::table_name(), .if_not_exists_ = options.if_not_exists_, .temporary_ = options.temporary_};
    std::vector<std::string> generated_names;
    detail::populate_entity_table<entity_type>(table_value, options, driver_, generated_names);
    create_table(table_value);
}

template <typename derived_type>
template <typename entity_type>
void db_schema_clauses<derived_type>::create_relation_tables() {
    detail::for_each_descriptor<typename entity_type::relations_type>([&]<typename r_type, std::size_t> {
        if constexpr (r_type::kind == db_relation_kind::many_to_many && r_type::is_owning) {
            detail::validate_db_relation<entity_type, r_type>();
            using m_type = detail::db_relation_mapping<entity_type, r_type>;
            using target_type = typename r_type::target_entity_type;
            db_table_definition table_value{.name_ = m_type::table_name()};
            table_value.columns_.reserve(std::tuple_size_v<typename m_type::source_columns_type> + std::tuple_size_v<typename m_type::target_columns_type>);
            table_value.constraints_.reserve(3U);
            const auto driver = target_schema().driver();
            const auto owner_fk_name = detail::db_constraint_name(m_type::table_name(), {}, "owner_fkey", driver);
            const auto inverse_fk_name = detail::db_constraint_name(m_type::table_name(), {}, "inverse_fkey", driver);
            const auto pkey_name = detail::db_constraint_name(m_type::table_name(), {}, "pkey", driver);
            const auto add_side = [&]<typename referenced_entity_type, typename columns_type>(const std::string& fk_name) {
                db_schema_constraint fk{.name_ = fk_name, .kind_ = db_constraint_kind::foreign_key, .referenced_table_ = referenced_entity_type::table_name()};
                constexpr std::size_t side_count = std::tuple_size_v<columns_type>;
                fk.columns_.reserve(side_count);
                fk.referenced_columns_.reserve(side_count);
                detail::for_each_descriptor<columns_type>([&]<typename j_type, std::size_t> {
                    using c_type = std::tuple_element_t<referenced_entity_type::template column_index<j_type::referenced>(), typename referenced_entity_type::columns_type>;
                    table_value.columns_.push_back({.name_ = j_type::local.view(), .type_ = detail::entity_column_type<c_type>(), .nullable_ = false});
                    fk.columns_.emplace_back(j_type::local.view());
                    fk.referenced_columns_.emplace_back(j_type::referenced.view());
                });
                table_value.constraints_.push_back(std::move(fk));
            };
            add_side.template operator()<entity_type, typename m_type::source_columns_type>(owner_fk_name);
            add_side.template operator()<target_type, typename m_type::target_columns_type>(inverse_fk_name);
            std::vector<borrowed_text> primary;
            primary.reserve(table_value.columns_.size());
            for (const auto& column : table_value.columns_) {
                primary.push_back(column.name_);
            }
            table_value.constraints_.push_back({.name_ = pkey_name, .kind_ = db_constraint_kind::primary_key, .columns_ = std::move(primary)});
            create_table(table_value);
        }
    });
}

}  // namespace ruvia

#endif  // RUVIA_ENABLE_DATABASE
