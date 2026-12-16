#pragma once

#ifdef RUVIA_ENABLE_POSTGRESQL

#include <concepts>
#include <span>
#include <string_view>

#include "ruvia/db_entity.h"
#include "ruvia/db_expr.h"
#include "ruvia/db_pg_query.h"
#include "ruvia/db_pg_types.h"
#include "ruvia/db_query.h"
#include "ruvia/db_repository.h"
#include "ruvia/entity_storage.h"
#include "ruvia/lifetimebound.h"

namespace ruvia {

namespace detail {

void pg_qb_from_function(db_query_builder_core& core, const db_expr& function, std::string_view alias, const pg_source_options& options);
void pg_qb_join_function(db_query_builder_core& core, pg_join_type type, const db_expr& function, std::string_view alias, const db_predicate& on, const pg_source_options& options);
void pg_qb_distinct_on(db_query_builder_core& core, std::span<const db_expr> expressions);
void pg_qb_join_table(db_query_builder_core& core, pg_join_type type, std::string_view joined_table, std::string_view alias, const db_predicate& on);
void pg_qb_join_using_table(db_query_builder_core& core, pg_join_type type, std::string_view joined_table, std::string_view alias, std::span<const std::string_view> using_columns);
void pg_qb_join_builder(db_query_builder_core& core, pg_join_type type, const db_query_builder_core& source, std::string_view alias, const db_predicate& on, const pg_source_options& options);
void pg_qb_join_query(db_query_builder_core& core, pg_join_type type, const db_query& source, std::string_view alias, const db_predicate& on, const pg_source_options& options);
void pg_qb_join_cte(db_query_builder_core& core, pg_join_type type, std::string_view name, std::string_view alias, const db_predicate& on);
void pg_qb_join_cte_using(db_query_builder_core& core, pg_join_type type, std::string_view name, std::string_view alias, std::span<const std::string_view> using_columns);
void pg_qb_lock(db_query_builder_core& core, const pg_lock_options& options);
void pg_qb_with_query(db_query_builder_core& core, std::string_view name, const db_query& source, const pg_cte_options& options);
void pg_qb_with_values(db_query_builder_core& core, std::string_view name, const db_values_builder& values, pg_materialization materialization);
void pg_qb_combine(db_query_builder_core& core, pg_set_operation operation, const db_query_builder_core& source);

void pg_wb_update_from_table(db_write_builder_core& core, std::string_view table, std::string_view alias);
void pg_wb_update_from_builder(db_write_builder_core& core, const db_query_builder_core& source, std::string_view alias);
void pg_wb_delete_using_table(db_write_builder_core& core, std::string_view table, std::string_view alias);
void pg_wb_delete_using_builder(db_write_builder_core& core, const db_query_builder_core& source, std::string_view alias);
void pg_wb_join_table(db_write_builder_core& core, pg_join_type type, std::string_view joined_table, std::string_view alias, const db_predicate& on);
void pg_wb_join_builder(db_write_builder_core& core, pg_join_type type, const db_query_builder_core& source, std::string_view alias, const db_predicate& on, const pg_source_options& options);
void pg_wb_join_query(db_write_builder_core& core, pg_join_type type, const db_query& source, std::string_view alias, const db_predicate& on, const pg_source_options& options);
void pg_wb_join_cte(db_write_builder_core& core, pg_join_type type, std::string_view name, std::string_view alias, const db_predicate& on);
void pg_wb_join_function(db_write_builder_core& core, pg_join_type type, const db_expr& function, std::string_view alias, const db_predicate& on, const pg_source_options& options);
void pg_wb_on_conflict(db_write_builder_core& core, const pg_conflict_options& options);
void pg_wb_with_query(db_write_builder_core& core, std::string_view name, const db_query& source, const pg_cte_options& options);
void pg_wb_with_values(db_write_builder_core& core, std::string_view name, const db_values_builder& values, pg_materialization materialization);

}  // namespace detail

// Lightweight non-owning PostgreSQL adapter over an ORM read query builder.
template <typename entity_type>
class pg_query_builder final {
public:
    explicit pg_query_builder(db_query_builder<entity_type>& builder RUVIA_LIFETIMEBOUND) noexcept :
        builder_(&builder) {}
    pg_query_builder(db_query_builder<entity_type>&&) = delete;
    pg_query_builder(const db_query_builder<entity_type>&&) = delete;

    [[nodiscard]] db_query_builder<entity_type>& builder() const noexcept {
        return *builder_;
    }

    pg_query_builder from_function(const db_expr& function, std::string_view alias = {}, const pg_source_options& options = {}) const {
        detail::pg_qb_from_function(builder_->core_, function, alias, options);
        return *this;
    }
    pg_query_builder join_function(pg_join_type type, const db_expr& function, std::string_view alias, const db_predicate& on = {}, const pg_source_options& options = {}) const {
        detail::pg_qb_join_function(builder_->core_, type, function, alias, on, options);
        return *this;
    }
    pg_query_builder distinct_on(argument_list<db_expr> expressions) const {
        detail::pg_qb_distinct_on(builder_->core_, expressions.span());
        return *this;
    }
    template <typename joined_type>
    pg_query_builder join(pg_join_type type, std::string_view alias, const db_predicate& on = {}) const {
        static_assert(db_entity<joined_type>, "SQL joins require a DB entity");
        detail::pg_qb_join_table(builder_->core_, type, joined_type::table_name(), alias, on);
        return *this;
    }
    template <typename joined_type>
    pg_query_builder join_using(pg_join_type type, std::string_view alias, argument_list<std::string_view> using_columns) const {
        static_assert(db_entity<joined_type>, "SQL joins require a DB entity");
        detail::pg_qb_join_using_table(builder_->core_, type, joined_type::table_name(), alias, using_columns.span());
        return *this;
    }
    template <typename source>
    pg_query_builder join(pg_join_type type, const db_query_builder<source>& source_value, std::string_view alias, const db_predicate& on = {}, const pg_source_options& options = {}) const {
        detail::pg_qb_join_builder(builder_->core_, type, source_value.core_, alias, on, options);
        return *this;
    }
    pg_query_builder join(pg_join_type type, const db_query& source_value, std::string_view alias, const db_predicate& on = {}, const pg_source_options& options = {}) const {
        detail::pg_qb_join_query(builder_->core_, type, source_value, alias, on, options);
        return *this;
    }
    pg_query_builder join(pg_join_type type, const pg_query& source_value, std::string_view alias, const db_predicate& on = {}, const pg_source_options& options = {}) const {
        return join(type, source_value.query(), alias, on, options);
    }
    pg_query_builder join_cte(pg_join_type type, std::string_view name, std::string_view alias, const db_predicate& on = {}) const {
        detail::pg_qb_join_cte(builder_->core_, type, name, alias, on);
        return *this;
    }
    pg_query_builder join_cte_using(pg_join_type type, std::string_view name, std::string_view alias, argument_list<std::string_view> using_columns) const {
        detail::pg_qb_join_cte_using(builder_->core_, type, name, alias, using_columns.span());
        return *this;
    }
    pg_query_builder lock(const pg_lock_options& options) const {
        detail::pg_qb_lock(builder_->core_, options);
        return *this;
    }
    template <typename source_type>
        requires requires(const source_type& source) {
            { source.query() } -> std::same_as<const db_query&>;
        }
    pg_query_builder with(std::string_view name, const source_type& source, const pg_cte_options& options = {}) const {
        return with(name, source.query(), options);
    }
    pg_query_builder with(std::string_view name, const db_query& source_value, const pg_cte_options& options = {}) const {
        detail::pg_qb_with_query(builder_->core_, name, source_value, options);
        return *this;
    }
    pg_query_builder with(std::string_view name, const db_values_builder& values, pg_materialization materialization = pg_materialization::default_) const {
        detail::pg_qb_with_values(builder_->core_, name, values, materialization);
        return *this;
    }
    template <typename source>
    pg_query_builder combine(pg_set_operation operation, const db_query_builder<source>& source_value) const {
        detail::pg_qb_combine(builder_->core_, operation, source_value.core_);
        return *this;
    }

private:
    db_query_builder<entity_type>* builder_;
};

// Lightweight non-owning PostgreSQL adapter over an ORM write query builder.
template <typename entity_type>
class pg_write_query_builder final {
public:
    explicit pg_write_query_builder(db_write_query_builder<entity_type>& builder RUVIA_LIFETIMEBOUND) noexcept :
        builder_(&builder) {}
    pg_write_query_builder(db_write_query_builder<entity_type>&&) = delete;
    pg_write_query_builder(const db_write_query_builder<entity_type>&&) = delete;

    [[nodiscard]] db_write_query_builder<entity_type>& builder() const noexcept {
        return *builder_;
    }

    template <typename source>
    pg_write_query_builder update_from(std::string_view alias = {}) const {
        static_assert(db_entity<source>, "SQL update sources require a DB entity");
        detail::pg_wb_update_from_table(builder_->core_, source::table_name(), alias);
        return *this;
    }
    template <typename source>
    pg_write_query_builder update_from(const db_query_builder<source>& source_value, std::string_view alias) const {
        detail::pg_wb_update_from_builder(builder_->core_, source_value.core_, alias);
        return *this;
    }
    pg_write_query_builder update_from_cte(std::string_view name, std::string_view alias = {}) const {
        detail::pg_wb_update_from_table(builder_->core_, name, alias);
        return *this;
    }
    template <typename source>
    pg_write_query_builder delete_using(std::string_view alias = {}) const {
        static_assert(db_entity<source>, "SQL delete sources require a DB entity");
        detail::pg_wb_delete_using_table(builder_->core_, source::table_name(), alias);
        return *this;
    }
    template <typename source>
    pg_write_query_builder delete_using(const db_query_builder<source>& source_value, std::string_view alias) const {
        detail::pg_wb_delete_using_builder(builder_->core_, source_value.core_, alias);
        return *this;
    }
    pg_write_query_builder delete_using_cte(std::string_view name, std::string_view alias = {}) const {
        detail::pg_wb_delete_using_table(builder_->core_, name, alias);
        return *this;
    }
    template <typename joined_type>
    pg_write_query_builder join(pg_join_type type, std::string_view alias, const db_predicate& on = {}) const {
        static_assert(db_entity<joined_type>, "SQL joins require a DB entity");
        detail::pg_wb_join_table(builder_->core_, type, joined_type::table_name(), alias, on);
        return *this;
    }
    template <typename source>
    pg_write_query_builder join(pg_join_type type, const db_query_builder<source>& source_value, std::string_view alias, const db_predicate& on = {}, const pg_source_options& options = {}) const {
        detail::pg_wb_join_builder(builder_->core_, type, source_value.core_, alias, on, options);
        return *this;
    }
    pg_write_query_builder join(pg_join_type type, const db_query& source_value, std::string_view alias, const db_predicate& on = {}, const pg_source_options& options = {}) const {
        detail::pg_wb_join_query(builder_->core_, type, source_value, alias, on, options);
        return *this;
    }
    pg_write_query_builder join(pg_join_type type, const pg_query& source_value, std::string_view alias, const db_predicate& on = {}, const pg_source_options& options = {}) const {
        return join(type, source_value.query(), alias, on, options);
    }
    pg_write_query_builder join_cte(pg_join_type type, std::string_view name, std::string_view alias, const db_predicate& on = {}) const {
        detail::pg_wb_join_cte(builder_->core_, type, name, alias, on);
        return *this;
    }
    pg_write_query_builder join_function(pg_join_type type, const db_expr& function, std::string_view alias, const db_predicate& on = {}, const pg_source_options& options = {}) const {
        detail::pg_wb_join_function(builder_->core_, type, function, alias, on, options);
        return *this;
    }
    pg_write_query_builder on_conflict(const pg_conflict_options& options) const {
        detail::pg_wb_on_conflict(builder_->core_, options);
        return *this;
    }
    template <typename source_type>
        requires requires(const source_type& source) {
            { source.query() } -> std::same_as<const db_query&>;
        }
    pg_write_query_builder with(std::string_view name, const source_type& source, const pg_cte_options& options = {}) const {
        return with(name, source.query(), options);
    }
    pg_write_query_builder with(std::string_view name, const db_query& source_value, const pg_cte_options& options = {}) const {
        detail::pg_wb_with_query(builder_->core_, name, source_value, options);
        return *this;
    }
    pg_write_query_builder with(std::string_view name, const db_values_builder& values, pg_materialization materialization = pg_materialization::default_) const {
        detail::pg_wb_with_values(builder_->core_, name, values, materialization);
        return *this;
    }

private:
    db_write_query_builder<entity_type>* builder_;
};

}  // namespace ruvia

#endif  // RUVIA_ENABLE_POSTGRESQL
