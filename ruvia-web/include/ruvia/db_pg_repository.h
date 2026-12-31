#pragma once

#ifdef RUVIA_ENABLE_POSTGRESQL

#include <concepts>
#include <span>
#include <string_view>
#include <utility>

#include "ruvia/data_common.h"
#include "ruvia/db_entity.h"
#include "ruvia/db_expr.h"
#include "ruvia/db_pg_query.h"
#include "ruvia/db_pg_types.h"
#include "ruvia/db_query.h"
#include "ruvia/db_repository.h"
#include "ruvia/lifetimebound.h"

namespace ruvia {

namespace detail {

struct pg_builder_target final {
    db_query& query_;
    std::string_view root_table_;
    std::string_view root_alias_;
};

void pg_join_table(pg_builder_target target, pg_join_type type, std::string_view joined_table, std::string_view alias, const db_predicate& on);
void pg_join_using(db_query& query, pg_join_type type, std::string_view target, std::string_view alias, std::span<const std::string_view> using_columns);
void pg_join_builder(pg_builder_target target, pg_join_type type, const db_query_builder_core& source, std::string_view alias, const db_predicate& on, const pg_source_options& options);
void pg_join_query(pg_builder_target target, pg_join_type type, const db_query& source, std::string_view alias, const db_predicate& on, const pg_source_options& options);
void pg_join_cte(pg_builder_target target, pg_join_type type, std::string_view name, std::string_view alias, const db_predicate& on);
void pg_join_function(pg_builder_target target, pg_join_type type, const db_expr& function, std::string_view alias, const db_predicate& on, const pg_source_options& options);
void pg_with_query(db_query& query, std::string_view name, const db_query& source, const pg_cte_options& options);
void pg_with_values(db_query& query, std::string_view name, const db_values_builder& values, pg_materialization materialization);

void pg_qb_from_function(db_query_builder_core& core, const db_expr& function, std::string_view alias, const pg_source_options& options);
void pg_qb_distinct_on(db_query_builder_core& core, std::span<const db_expr> expressions);
void pg_qb_lock(db_query_builder_core& core, const pg_lock_options& options);
void pg_qb_with_builder(db_query_builder_core& core, std::string_view name, const db_query_builder_core& source, const pg_cte_options& options);
void pg_qb_with_query(db_query_builder_core& core, std::string_view name, const db_query& source, const pg_cte_options& options);
void pg_qb_combine(db_query_builder_core& core, pg_set_operation operation, const db_query_builder_core& source);

void pg_wb_source_table(db_write_builder_core& core, bool is_delete, std::string_view table, std::string_view alias);
void pg_wb_source_builder(db_write_builder_core& core, bool is_delete, const db_query_builder_core& source, std::string_view alias);
void pg_wb_with_builder(db_write_builder_core& core, std::string_view name, const db_query_builder_core& source, const pg_cte_options& options);
void pg_wb_on_conflict(db_write_builder_core& core, pg_conflict_options&& options);

}  // namespace detail

#define RUVIA_DETAIL_PG_REPO_EXPAND(...) __VA_ARGS__
#define RUVIA_DETAIL_PG_REPO_FLUENT(self_type, name, params, ...) \
    self_type& name params& RUVIA_LIFETIMEBOUND {                 \
        __VA_ARGS__;                                              \
        return *this;                                             \
    }                                                             \
    self_type&& name params&& RUVIA_LIFETIMEBOUND {               \
        __VA_ARGS__;                                              \
        return std::move(*this);                                  \
    }
#define RUVIA_DETAIL_PG_REPO_FLUENT_T(header, self_type, name, params, ...)            \
    RUVIA_DETAIL_PG_REPO_EXPAND header self_type& name params& RUVIA_LIFETIMEBOUND {   \
        __VA_ARGS__;                                                                   \
        return *this;                                                                  \
    }                                                                                  \
    RUVIA_DETAIL_PG_REPO_EXPAND header self_type&& name params&& RUVIA_LIFETIMEBOUND { \
        __VA_ARGS__;                                                                   \
        return std::move(*this);                                                       \
    }

// Lightweight non-owning PostgreSQL adapter over an ORM read query builder.
template <typename entity_type>
class pg_query_builder final {
public:
    explicit pg_query_builder(db_query_builder<entity_type>& builder RUVIA_LIFETIMEBOUND) noexcept :
        builder_(&builder) {}
    pg_query_builder(db_query_builder<entity_type>&&) = delete;
    pg_query_builder(const db_query_builder<entity_type>&&) = delete;

    [[nodiscard]] db_query_builder<entity_type>& builder() & noexcept {
        return *builder_;
    }
    [[nodiscard]] db_query_builder<entity_type>& builder() && noexcept {
        return *builder_;
    }
    [[nodiscard]] const db_query_builder<entity_type>& builder() const& noexcept {
        return *builder_;
    }

    RUVIA_DETAIL_PG_REPO_FLUENT(pg_query_builder, from_function, (const db_expr& function, std::string_view alias = {}, const pg_source_options& options = {}), detail::pg_qb_from_function(builder_->core_, function, alias, options))
    RUVIA_DETAIL_PG_REPO_FLUENT(pg_query_builder, join_function, (pg_join_type type, const db_expr& function, std::string_view alias, const db_predicate& on = {}, const pg_source_options& options = {}), detail::pg_join_function(target(), type, function, alias, on, options))
    RUVIA_DETAIL_PG_REPO_FLUENT(pg_query_builder, distinct_on, (argument_list<db_expr> expressions), detail::pg_qb_distinct_on(builder_->core_, expressions.span()))
    RUVIA_DETAIL_PG_REPO_FLUENT_T((template <typename joined_type>), pg_query_builder, join, (pg_join_type type, std::string_view alias, const db_predicate& on = {}), static_assert(db_entity<joined_type>, "SQL joins require a DB entity"); detail::pg_join_table(target(), type, db_table_name<joined_type>(), alias, on))
    RUVIA_DETAIL_PG_REPO_FLUENT_T((template <typename joined_type>), pg_query_builder, join_using, (pg_join_type type, std::string_view alias, argument_list<std::string_view> using_columns), static_assert(db_entity<joined_type>, "SQL joins require a DB entity"); detail::pg_join_using(builder_->core_.raw_query(), type, db_table_name<joined_type>(), alias, using_columns.span()))
    RUVIA_DETAIL_PG_REPO_FLUENT_T((template <typename source>), pg_query_builder, join, (pg_join_type type, const db_query_builder<source>& source_value, std::string_view alias, const db_predicate& on = {}, const pg_source_options& options = {}), detail::pg_join_builder(target(), type, source_value.core_, alias, on, options))
    RUVIA_DETAIL_PG_REPO_FLUENT(pg_query_builder, join, (pg_join_type type, const db_query& source_value, std::string_view alias, const db_predicate& on = {}, const pg_source_options& options = {}), detail::pg_join_query(target(), type, source_value, alias, on, options))
    RUVIA_DETAIL_PG_REPO_FLUENT(pg_query_builder, join, (pg_join_type type, const pg_query& source_value, std::string_view alias, const db_predicate& on = {}, const pg_source_options& options = {}), detail::pg_join_query(target(), type, source_value.query(), alias, on, options))
    RUVIA_DETAIL_PG_REPO_FLUENT(pg_query_builder, join_cte, (pg_join_type type, std::string_view name, std::string_view alias, const db_predicate& on = {}), detail::pg_join_cte(target(), type, name, alias, on))
    RUVIA_DETAIL_PG_REPO_FLUENT(pg_query_builder, join_cte_using, (pg_join_type type, std::string_view name, std::string_view alias, argument_list<std::string_view> using_columns), detail::pg_join_using(builder_->core_.raw_query(), type, name, alias, using_columns.span()))
    RUVIA_DETAIL_PG_REPO_FLUENT(pg_query_builder, lock, (const pg_lock_options& options), detail::pg_qb_lock(builder_->core_, options))
    RUVIA_DETAIL_PG_REPO_FLUENT_T((template <typename source>), pg_query_builder, with, (std::string_view name, const db_query_builder<source>& source_value, const pg_cte_options& options = {}), detail::pg_qb_with_builder(builder_->core_, name, source_value.core_, options))
    RUVIA_DETAIL_PG_REPO_FLUENT_T((template <typename source_type> requires requires(const source_type& source) { { source.query() } -> std::same_as<const db_query&>; }), pg_query_builder, with, (std::string_view name, const source_type& source, const pg_cte_options& options = {}), detail::pg_qb_with_query(builder_->core_, name, source.query(), options))
    RUVIA_DETAIL_PG_REPO_FLUENT(pg_query_builder, with, (std::string_view name, const db_query& source_value, const pg_cte_options& options = {}), detail::pg_qb_with_query(builder_->core_, name, source_value, options))
    RUVIA_DETAIL_PG_REPO_FLUENT(pg_query_builder, with, (std::string_view name, const db_values_builder& values, pg_materialization materialization = pg_materialization::default_), detail::pg_with_values(builder_->core_.raw_query(), name, values, materialization))
    RUVIA_DETAIL_PG_REPO_FLUENT_T((template <typename source>), pg_query_builder, combine, (pg_set_operation operation, const db_query_builder<source>& source_value), detail::pg_qb_combine(builder_->core_, operation, source_value.core_))

private:
    [[nodiscard]] detail::pg_builder_target target() noexcept {
        return {builder_->core_.raw_query(), builder_->core_.meta().table_name_, builder_->core_.alias()};
    }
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

    [[nodiscard]] db_write_query_builder<entity_type>& builder() & noexcept {
        return *builder_;
    }
    [[nodiscard]] db_write_query_builder<entity_type>& builder() && noexcept {
        return *builder_;
    }
    [[nodiscard]] const db_write_query_builder<entity_type>& builder() const& noexcept {
        return *builder_;
    }

    RUVIA_DETAIL_PG_REPO_FLUENT_T((template <typename source>), pg_write_query_builder, update_from, (std::string_view alias = {}), static_assert(db_entity<source>, "SQL update sources require a DB entity"); detail::pg_wb_source_table(builder_->core_, false, db_table_name<source>(), alias))
    RUVIA_DETAIL_PG_REPO_FLUENT_T((template <typename source>), pg_write_query_builder, update_from, (const db_query_builder<source>& source_value, std::string_view alias), detail::pg_wb_source_builder(builder_->core_, false, source_value.core_, alias))
    RUVIA_DETAIL_PG_REPO_FLUENT(pg_write_query_builder, update_from_cte, (std::string_view name, std::string_view alias = {}), detail::pg_wb_source_table(builder_->core_, false, name, alias))
    RUVIA_DETAIL_PG_REPO_FLUENT_T((template <typename source>), pg_write_query_builder, delete_using, (std::string_view alias = {}), static_assert(db_entity<source>, "SQL delete sources require a DB entity"); detail::pg_wb_source_table(builder_->core_, true, db_table_name<source>(), alias))
    RUVIA_DETAIL_PG_REPO_FLUENT_T((template <typename source>), pg_write_query_builder, delete_using, (const db_query_builder<source>& source_value, std::string_view alias), detail::pg_wb_source_builder(builder_->core_, true, source_value.core_, alias))
    RUVIA_DETAIL_PG_REPO_FLUENT(pg_write_query_builder, delete_using_cte, (std::string_view name, std::string_view alias = {}), detail::pg_wb_source_table(builder_->core_, true, name, alias))
    RUVIA_DETAIL_PG_REPO_FLUENT_T((template <typename joined_type>), pg_write_query_builder, join, (pg_join_type type, std::string_view alias, const db_predicate& on = {}), static_assert(db_entity<joined_type>, "SQL joins require a DB entity"); detail::pg_join_table(target(), type, db_table_name<joined_type>(), alias, on))
    RUVIA_DETAIL_PG_REPO_FLUENT_T((template <typename source>), pg_write_query_builder, join, (pg_join_type type, const db_query_builder<source>& source_value, std::string_view alias, const db_predicate& on = {}, const pg_source_options& options = {}), detail::pg_join_builder(target(), type, source_value.core_, alias, on, options))
    RUVIA_DETAIL_PG_REPO_FLUENT(pg_write_query_builder, join, (pg_join_type type, const db_query& source_value, std::string_view alias, const db_predicate& on = {}, const pg_source_options& options = {}), detail::pg_join_query(target(), type, source_value, alias, on, options))
    RUVIA_DETAIL_PG_REPO_FLUENT(pg_write_query_builder, join, (pg_join_type type, const pg_query& source_value, std::string_view alias, const db_predicate& on = {}, const pg_source_options& options = {}), detail::pg_join_query(target(), type, source_value.query(), alias, on, options))
    RUVIA_DETAIL_PG_REPO_FLUENT(pg_write_query_builder, join_cte, (pg_join_type type, std::string_view name, std::string_view alias, const db_predicate& on = {}), detail::pg_join_cte(target(), type, name, alias, on))
    RUVIA_DETAIL_PG_REPO_FLUENT(pg_write_query_builder, join_function, (pg_join_type type, const db_expr& function, std::string_view alias, const db_predicate& on = {}, const pg_source_options& options = {}), detail::pg_join_function(target(), type, function, alias, on, options))
    RUVIA_DETAIL_PG_REPO_FLUENT(pg_write_query_builder, on_conflict, (pg_conflict_options options), detail::pg_wb_on_conflict(builder_->core_, std::move(options)))
    RUVIA_DETAIL_PG_REPO_FLUENT_T((template <typename source>), pg_write_query_builder, with, (std::string_view name, const db_query_builder<source>& source_value, const pg_cte_options& options = {}), detail::pg_wb_with_builder(builder_->core_, name, source_value.core_, options))
    RUVIA_DETAIL_PG_REPO_FLUENT_T((template <typename source_type> requires requires(const source_type& source) { { source.query() } -> std::same_as<const db_query&>; }), pg_write_query_builder, with, (std::string_view name, const source_type& source, const pg_cte_options& options = {}), detail::pg_with_query(builder_->core_.raw_query(), name, source.query(), options))
    RUVIA_DETAIL_PG_REPO_FLUENT(pg_write_query_builder, with, (std::string_view name, const db_query& source_value, const pg_cte_options& options = {}), detail::pg_with_query(builder_->core_.raw_query(), name, source_value, options))
    RUVIA_DETAIL_PG_REPO_FLUENT(pg_write_query_builder, with, (std::string_view name, const db_values_builder& values, pg_materialization materialization = pg_materialization::default_), detail::pg_with_values(builder_->core_.raw_query(), name, values, materialization))

private:
    [[nodiscard]] detail::pg_builder_target target() noexcept {
        return {builder_->core_.raw_query(), builder_->core_.meta().table_name_, builder_->core_.alias()};
    }
    db_write_query_builder<entity_type>* builder_;
};

#undef RUVIA_DETAIL_PG_REPO_FLUENT_T
#undef RUVIA_DETAIL_PG_REPO_FLUENT
#undef RUVIA_DETAIL_PG_REPO_EXPAND

}  // namespace ruvia

#endif  // RUVIA_ENABLE_POSTGRESQL
