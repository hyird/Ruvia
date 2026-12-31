#pragma once

#ifdef RUVIA_ENABLE_DATABASE

#include <algorithm>
#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "ruvia/borrowed_text.h"
#include "ruvia/capability_scope.h"
#include "ruvia/data_common.h"
#include "ruvia/db_entity.h"
#include "ruvia/db_entity_codec.h"
#include "ruvia/db_expr.h"
#include "ruvia/db_query.h"
#include "ruvia/db_relations.h"
#include "ruvia/db_result.h"
#include "ruvia/detail/db_statement_runner.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/model_containers.h"
#include "ruvia/task.h"

namespace ruvia {

// span 及元素中的文本均为借用；repository 调用入口同步复制或导入。
// 独立保存 options 时，数组及文本 owner 必须存活到入口消费完成。
struct db_find_options final {
    borrowed_span<db_selection> select_{};
    db_predicate where_{};
    borrowed_span<db_order_term> order_{};
    std::optional<query_row_count> offset_{};
    std::optional<query_row_count> limit_{};
    std::optional<db_lock_options> lock_{};
    bool with_deleted_{false};
};

// One 1-based page returned by db_repository::page().
template <typename entity_type>
struct db_page final {
    model_array<entity_type> items_{};
    std::uint64_t total_{0};
    std::uint64_t page_{1};
    std::uint64_t page_size_{20};

    [[nodiscard]] std::uint64_t total_pages() const noexcept {
        return page_size_ == 0 || total_ == 0 ? 0 : 1 + (total_ - 1) / page_size_;
    }
    [[nodiscard]] bool has_next() const noexcept {
        return page_ < total_pages();
    }
    [[nodiscard]] bool has_prev() const noexcept {
        return page_ > 1;
    }
};

namespace detail {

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
void stamp_lifecycle_columns(db_query& query, const db_entity_runtime_meta& meta, std::string_view qualifier);

// Multi-row conflict updates read EXCLUDED, which holds the column default for
// rows that left a column unset; every auto-updated column must be set in all
// rows or in none.
template <typename e_type>
void require_uniform_set_columns(std::span<const e_type> entities, std::span<const db_assignment> overridden) {
    for_each_descriptor<db_model_columns_t<e_type>>([&]<typename c_type, std::size_t> {
        if constexpr (is_conflict_updatable_db_column<c_type>()) {
            if (std::ranges::any_of(overridden, [](const db_assignment& item) {
                return item.column_ == c_type::sql_name.view();
            })) {
                return;
            }
            const auto set_count = static_cast<std::size_t>(std::ranges::count_if(entities, [](const e_type& entity) {
                return entity.template has_value<c_type::name>() || entity.template is_null<c_type::name>();
            }));
            if (set_count != 0 && set_count != entities.size()) {
                throw std::invalid_argument("bulk upsert requires identical set columns or explicit update_columns");
            }
        }
    });
}

[[nodiscard]] db_expression import_join_predicate(db_query& query, const db_predicate& on, std::string_view root_table, std::string_view alias, std::string_view joined_table, std::string_view join_alias);

struct db_map_count final {
    std::uint64_t operator()(db_rows&& rows) const {
        return db_count_value(rows);
    }
};

struct db_map_exists final {
    bool operator()(db_rows&& rows) const;
};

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

template <typename e_type, typename c_type>
db_expression entity_column_value(db_query& query, const e_type& entity) {
    if (!entity.template has_value<c_type::name>() && !entity.template is_null<c_type::name>()) {
        return query.default_value();
    }
    if (entity.template is_null<c_type::name>()) {
        return query.null_value();
    }
    return query.value(entity_db_value(model_field_direct_value<c_type::name>(entity)));
}

template <typename e_type>
void append_entity_insert_rows(db_query& query, std::span<const e_type> entities, std::array<std::string_view, std::tuple_size_v<db_model_columns_t<e_type>>>& columns, std::size_t& column_count) {
    if (entities.empty()) {
        throw std::invalid_argument("repository insert requires an entity");
    }
    std::array<bool, std::tuple_size_v<db_model_columns_t<e_type>>> selected{};
    column_count = 0;
    for_each_descriptor<db_model_columns_t<e_type>>([&]<typename c_type, std::size_t index> {
        if constexpr (is_writable_db_column<c_type>()) {
            if (std::ranges::any_of(entities, [](const e_type& entity) {
                return entity.template has_value<c_type::name>() || entity.template is_null<c_type::name>();
            })) {
                selected[index] = true;
                columns[column_count++] = c_type::sql_name.view();
            }
        }
    });
    std::vector<db_expr> values;
    if (column_count != 0 && entities.size() > values.max_size() / column_count) {
        throw std::length_error("repository insert batch is too large");
    }
    values.reserve(column_count * entities.size());
    for (const auto& entity : entities) {
        for_each_descriptor<db_model_columns_t<e_type>>([&]<typename c_type, std::size_t index> {
            if constexpr (is_writable_db_column<c_type>()) {
                if (selected[index]) {
                    values.push_back(db_expr(entity_column_value<e_type, c_type>(query, entity)));
                }
            }
        });
    }
    query.insert_rows(std::span<const std::string_view>(columns.data(), column_count), values, entities.size());
}

template <typename output_type>
concept db_owned_output = db_entity<output_type> || db_projection<output_type>;

template <db_owned_output e_type>
struct db_map_projection final {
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
        for_each_descriptor<db_model_columns_t<e_type>>([&]<typename c_type, std::size_t index> {
            selected_columns_[index] = std::ranges::find(selected, c_type::sql_name.view()) != selected.end();
        });
    }
    [[nodiscard]] db_entity_row_decoder<e_type> bind(const db_rows& rows) const {
        return db_entity_row_decoder<e_type>(rows.column_names(), selected_columns_, wildcard_);
    }
    model_array<e_type> operator()(const db_rows& rows) const {
        return bind(rows).decode_all(rows);
    }
    model_array<e_type> operator()(db_rows&& rows) const {
        return (*this)(std::as_const(rows));
    }

    std::array<bool, std::tuple_size_v<db_model_columns_t<e_type>>> selected_columns_{};
    bool wildcard_{false};
};

template <typename e_type>
struct db_map_first_projection final {
    db_map_projection<e_type> mapper_;
    std::optional<e_type> operator()(db_rows&& rows) const {
        const auto decoder = mapper_.bind(rows);
        if (rows.empty()) {
            return std::nullopt;
        }
        return decoder.decode(rows[0]);
    }
};

template <db_mapped_value scalar_type>
struct db_map_scalar final {
    std::optional<scalar_type> operator()(db_rows&& rows) const {
        if (rows.empty()) {
            return std::nullopt;
        }
        if (rows[0].size() == 0) {
            throw conversion_error(conversion_error::code_type::missing_column, "database scalar result has no column");
        }
        return decode_db_field<std::optional<scalar_type>>(rows[0][std::size_t{0}]);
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
            result.push_back(decode_non_null_field<scalar_type>(field));
        }
        return result;
    }
};

template <typename e_type, typename mapper_type>
struct db_map_raw_and_entities final {
    mapper_type mapper_;
    std::pair<model_array<e_type>, db_rows> operator()(db_rows&& rows) const {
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
    std::array<db_assignment, std::tuple_size_v<db_model_columns_t<entity_type>>> updates{};
    apply_entity_upsert(query, db_entity_columns<entity_type>, updates, inserted_columns, options, driver, db_table_name<entity_type>(), qualifier, update_date_column<entity_type>(), version_column<entity_type>());
}

// Non-template runtime core shared by all db_query_builder<entity_type, executor_type>
// instantiations; all clause mutation, query derivation and raw execution
// live out-of-line in db_repository.cpp.
class db_query_builder_core final {
public:
    db_query_builder_core(const db_entity_runtime_meta& meta, const db_statement_runner& runner, std::string_view alias);
    db_query_builder_core(const db_query_builder_core&) = delete;
    db_query_builder_core& operator=(const db_query_builder_core&) = delete;
    db_query_builder_core(db_query_builder_core&&) noexcept = default;
    db_query_builder_core& operator=(db_query_builder_core&&) = delete;
    ~db_query_builder_core() = default;

    void select(std::span<const db_selection> fields);
    void add_select(std::span<const db_selection> fields);
    void from_nothing();
    void join_table(db_join_type type, std::string_view joined_table, std::string_view alias, const db_predicate& on);
    void join_using_table(db_join_type type, std::string_view joined_table, std::string_view alias, std::span<const std::string_view> using_columns);
    void join_builder(db_join_type type, const db_query_builder_core& source, std::string_view alias, const db_predicate& on, const db_source_options& options);
    void join_query(db_join_type type, const db_query& source, std::string_view alias, const db_predicate& on, const db_source_options& options);
    void join_cte(db_join_type type, std::string_view name, std::string_view alias, const db_predicate& on);
    void join_cte_using(db_join_type type, std::string_view name, std::string_view alias, std::span<const std::string_view> using_columns);
    void with_builder(std::string_view name, const db_query_builder_core& source, const db_cte_options& options);
    void with_query(std::string_view name, const db_query& source, const db_cte_options& options);
    void with_values(std::string_view name, const db_values_builder& values);
    void from_cte(std::string_view name);
    [[nodiscard]] db_expr subquery() const;
    [[nodiscard]] db_predicate exists() const;
    [[nodiscard]] db_predicate not_exists() const;
    void combine(db_set_operation operation, const db_query_builder_core& source);
    void group_by(std::span<const db_expr> expressions);
    void add_group_by(std::span<const db_expr> expressions);
    void having(const db_predicate& predicate);
    void and_having(const db_predicate& predicate);
    void or_having(const db_predicate& predicate);
    void clear_having();
    void order_by(const db_expr& expression, order_direction direction, db_nulls_order nulls);
    void add_order_by(const db_expr& expression, order_direction direction, db_nulls_order nulls);
    void order_by_terms(std::span<const db_order_term> terms);
    void add_order_by_terms(std::span<const db_order_term> terms);
    void distinct(db_set_quantifier quantifier);
    void where(const db_predicate& predicate);
    void and_where(const db_predicate& predicate);
    void or_where(const db_predicate& predicate);
    void clear_where();
    void clear_order();
    void offset(std::optional<query_row_count> count);
    void limit(std::optional<query_row_count> count);
    void with_deleted(db_soft_delete_filter filter) noexcept;
    void lock(const db_lock_options& options);
    void clear_lock();
    void apply_find_options(const db_find_options& options);

    [[nodiscard]] task<db_rows> get_raw_many() const;
    [[nodiscard]] task<db_stream_result> stream() const;
    [[nodiscard]] task<std::uint64_t> get_count() const;
    [[nodiscard]] task<bool> get_exists() const;
    [[nodiscard]] db_statement compile() const;

    void require_plain_projection() const;
    void require_no_join_hydration() const;
    void require_join_hydration_allowed(std::string_view alias) const;
    void require_no_writes_for_relations() const;
    void require_countable_query() const;
    void require_dto_projection() const;

    [[nodiscard]] bool hydrates_joins() const noexcept {
        return relations_ && !relations_->empty();
    }
    [[nodiscard]] bool hydrates() const noexcept {
        return hydrates_joins() || !preloads_.empty();
    }
    [[nodiscard]] db_expression import_entity_expression(const db_expr& expression);
    [[nodiscard]] db_expression import_predicate(const db_predicate& predicate);
    [[nodiscard]] const db_query& target(std::optional<db_query>& scratch) const;
    [[nodiscard]] db_query owned_target() const;
    [[nodiscard]] db_query single_row_query() const;
    [[nodiscard]] db_query unpaged_source() const;
    [[nodiscard]] std::optional<db_query> effective_query() const;
    [[nodiscard]] std::optional<db_query> prepare_relation_query(const db_query& target_query) const;
    [[nodiscard]] db_query count_query() const;

    [[nodiscard]] const db_entity_runtime_meta& meta() const noexcept {
        return *meta_;
    }
    [[nodiscard]] const db_statement_runner& runner() const noexcept {
        return runner_;
    }
    [[nodiscard]] db_query& raw_query() noexcept {
        return query_;
    }
    [[nodiscard]] const db_query& raw_query() const noexcept {
        return query_;
    }
    [[nodiscard]] std::string_view alias() const noexcept {
        return alias_;
    }
    [[nodiscard]] const db_selected_projection& selected() const noexcept {
        return selected_;
    }
    [[nodiscard]] db_relation_plan& ensure_relations() {
        if (!relations_) {
            relations_.emplace();
        }
        return *relations_;
    }
    [[nodiscard]] const std::optional<db_relation_plan>& relations() const noexcept {
        return relations_;
    }
    [[nodiscard]] std::vector<db_joined_relation_alias>& joined_relation_aliases() noexcept {
        return joined_relation_aliases_;
    }
    [[nodiscard]] std::vector<db_preload_node>& preloads() noexcept {
        return preloads_;
    }
    [[nodiscard]] const std::vector<db_preload_node>& preloads() const noexcept {
        return preloads_;
    }
    [[nodiscard]] db_soft_delete_filter soft_delete_filter() const noexcept {
        return with_deleted_ ? db_soft_delete_filter::include_deleted : db_soft_delete_filter::active_only;
    }

private:
    const db_entity_runtime_meta* meta_;
    db_statement_runner runner_;
    db_query query_;
    std::string alias_;
    db_selected_projection selected_;
    std::optional<db_relation_plan> relations_{};
    std::vector<db_joined_relation_alias> joined_relation_aliases_{};
    std::vector<db_preload_node> preloads_;
    bool with_deleted_{false};
};

// Non-template runtime core shared by all db_write_query_builder<entity_type>
// instantiations; all clause mutation, validation and raw execution live
// out-of-line in db_repository.cpp.
class db_write_builder_core final {
public:
    db_write_builder_core(const db_entity_runtime_meta& meta, const db_statement_runner& runner, db_query query, bool inserting, std::string_view alias = {}, std::span<const std::string_view> inserted_columns = {});
    db_write_builder_core(const db_write_builder_core&) = delete;
    db_write_builder_core& operator=(const db_write_builder_core&) = delete;
    db_write_builder_core(db_write_builder_core&&) noexcept = default;
    db_write_builder_core& operator=(db_write_builder_core&&) = delete;
    ~db_write_builder_core() = default;

    [[nodiscard]] static db_write_builder_core make_update(const db_entity_runtime_meta& meta, const db_statement_runner& runner, std::string_view alias);
    [[nodiscard]] static db_write_builder_core make_delete(const db_entity_runtime_meta& meta, const db_statement_runner& runner, std::string_view alias);
    [[nodiscard]] static db_write_builder_core make_insert(const db_entity_runtime_meta& meta, const db_statement_runner& runner, std::string_view alias);

    void where(const db_predicate& predicate);
    void and_where(const db_predicate& predicate);
    void or_where(const db_predicate& predicate);
    void clear_where();
    void set_assignment(const db_assignment& assignment);
    void set_assignments(std::span<const db_assignment> assignments);
    void apply_dirty_assignments(std::span<const db_assignment> staged);
    void join_table(db_join_type type, std::string_view joined_table, std::string_view alias, const db_predicate& on);
    void join_builder(db_join_type type, const db_query_builder_core& source, std::string_view alias, const db_predicate& on, const db_source_options& options);
    void join_query(db_join_type type, const db_query& source, std::string_view alias, const db_predicate& on, const db_source_options& options);
    void join_cte(db_join_type type, std::string_view name, std::string_view alias, const db_predicate& on);
    void insert_from_builder(std::span<const std::string_view> columns, const db_query_builder_core& source);
    void insert_from_query(std::span<const std::string_view> columns, const db_query& source);
    void on_conflict(const db_conflict_options& options);
    void with_builder(std::string_view name, const db_query_builder_core& source, const db_cte_options& options);
    void with_query(std::string_view name, const db_query& source, const db_cte_options& options);
    void with_values(std::string_view name, const db_values_builder& values);
    void returning(std::span<const db_selection> fields);

    [[nodiscard]] task<db_exec_result> execute() const;
    [[nodiscard]] task<db_rows> get_raw_many() const;
    [[nodiscard]] db_statement compile() const;
    [[nodiscard]] const db_query& query() const& RUVIA_LIFETIMEBOUND;
    const db_query& query() const&& = delete;

    void require_inserting(const char* message) const;
    void record_inserted_columns(std::span<const std::string_view> columns);
    void validate() const;
    void require_returning(const char* message, bool require_explicit_projection) const;
    [[nodiscard]] std::string_view qualifier() const& noexcept RUVIA_LIFETIMEBOUND;
    std::string_view qualifier() const&& = delete;

    [[nodiscard]] const db_entity_runtime_meta& meta() const noexcept {
        return *meta_;
    }
    [[nodiscard]] const db_statement_runner& runner() const noexcept {
        return runner_;
    }
    [[nodiscard]] db_query& raw_query() noexcept {
        return query_;
    }
    [[nodiscard]] const db_query& raw_query() const noexcept {
        return query_;
    }
    [[nodiscard]] std::string_view alias() const noexcept {
        return alias_;
    }
    [[nodiscard]] const db_selected_projection& selected() const noexcept {
        return selected_;
    }

private:
    [[nodiscard]] db_assignment prepare_assignment(const db_assignment& assignment);
    void require_condition(const db_predicate& condition) const;

    const db_entity_runtime_meta* meta_;
    db_statement_runner runner_;
    db_query query_;
    bool inserting_;
    std::string alias_;
    db_selected_projection selected_;
    std::uint64_t inserted_mask_{0};
    std::vector<std::string_view> inserted_overflow_;
};

}  // namespace detail

#define RUVIA_DETAIL_REPO_EXPAND(...) __VA_ARGS__
#define RUVIA_DETAIL_REPO_FLUENT(self_type, name, params, ...) \
    self_type& name params& RUVIA_LIFETIMEBOUND {              \
        __VA_ARGS__;                                           \
        return *this;                                          \
    }                                                          \
    self_type&& name params&& RUVIA_LIFETIMEBOUND {            \
        __VA_ARGS__;                                           \
        return std::move(*this);                               \
    }
#define RUVIA_DETAIL_REPO_FLUENT_T(header, self_type, name, params, ...)            \
    RUVIA_DETAIL_REPO_EXPAND header self_type& name params& RUVIA_LIFETIMEBOUND {   \
        __VA_ARGS__;                                                                \
        return *this;                                                               \
    }                                                                               \
    RUVIA_DETAIL_REPO_EXPAND header self_type&& name params&& RUVIA_LIFETIMEBOUND { \
        __VA_ARGS__;                                                                \
        return std::move(*this);                                                    \
    }

template <typename entity_type>
class db_query_builder final {
public:
    db_query_builder(const db_query_builder&) = delete;
    db_query_builder& operator=(const db_query_builder&) = delete;
    db_query_builder(db_query_builder&&) noexcept = default;
    db_query_builder& operator=(db_query_builder&&) = delete;

    RUVIA_DETAIL_REPO_FLUENT(db_query_builder, select, (argument_list<db_selection> field_list), core_.select(field_list.span()))
    RUVIA_DETAIL_REPO_FLUENT_T((template <typename selection_type> requires(std::convertible_to<selection_type&&, db_selection> && !std::constructible_from<argument_list<db_selection>, selection_type&&>)), db_query_builder, select, (selection_type && field), const db_selection single(std::forward<selection_type>(field)); core_.select(std::span<const db_selection>(&single, 1)))
    RUVIA_DETAIL_REPO_FLUENT(db_query_builder, select, (const db_expr& expression, borrowed_text alias_name), (void)select({expression.as(alias_name)}))
    RUVIA_DETAIL_REPO_FLUENT(db_query_builder, add_select, (argument_list<db_selection> field_list), core_.add_select(field_list.span()))
    RUVIA_DETAIL_REPO_FLUENT_T((template <typename selection_type> requires(std::convertible_to<selection_type&&, db_selection> && !std::constructible_from<argument_list<db_selection>, selection_type&&>)), db_query_builder, add_select, (selection_type && field), const db_selection single(std::forward<selection_type>(field)); core_.add_select(std::span<const db_selection>(&single, 1)))
    RUVIA_DETAIL_REPO_FLUENT(db_query_builder, add_select, (const db_expr& expression, borrowed_text alias_name), (void)add_select({expression.as(alias_name)}))
    RUVIA_DETAIL_REPO_FLUENT(db_query_builder, from_nothing, (), core_.from_nothing())
    RUVIA_DETAIL_REPO_FLUENT_T((template <typename joined_type>), db_query_builder, join, (db_join_type type, std::string_view alias, const db_predicate& on = {}), static_assert(db_entity<joined_type>, "SQL joins require a DB entity"); core_.join_table(type, db_table_name<joined_type>(), alias, on))
    RUVIA_DETAIL_REPO_FLUENT_T((template <typename joined_type>), db_query_builder, join_using, (db_join_type type, std::string_view alias, argument_list<std::string_view> using_columns), static_assert(db_entity<joined_type>, "SQL joins require a DB entity"); core_.join_using_table(type, db_table_name<joined_type>(), alias, using_columns.span()))
    RUVIA_DETAIL_REPO_FLUENT_T((template <typename source>), db_query_builder, join, (db_join_type type, const db_query_builder<source>& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {}), core_.join_builder(type, source_value.core_, alias, on, options))
    RUVIA_DETAIL_REPO_FLUENT(db_query_builder, join, (db_join_type type, const db_query& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {}), core_.join_query(type, source_value, alias, on, options))
    RUVIA_DETAIL_REPO_FLUENT(db_query_builder, join_cte, (db_join_type type, std::string_view name, std::string_view alias, const db_predicate& on = {}), core_.join_cte(type, name, alias, on))
    RUVIA_DETAIL_REPO_FLUENT(db_query_builder, join_cte_using, (db_join_type type, std::string_view name, std::string_view alias, argument_list<std::string_view> using_columns), core_.join_cte_using(type, name, alias, using_columns.span()))
    RUVIA_DETAIL_REPO_FLUENT(db_query_builder, left_join, (std::string_view relation, std::string_view alias, const db_predicate& condition = {}), detail::db_relation_plan::template join_relation<entity_type>(core_.raw_query(), core_.alias(), core_.joined_relation_aliases(), core_.relations() ? std::addressof(*core_.relations()) : nullptr, relation, alias, db_join_type::left, core_.import_predicate(condition)))
    RUVIA_DETAIL_REPO_FLUENT(db_query_builder, inner_join, (std::string_view relation, std::string_view alias, const db_predicate& condition = {}), detail::db_relation_plan::template join_relation<entity_type>(core_.raw_query(), core_.alias(), core_.joined_relation_aliases(), core_.relations() ? std::addressof(*core_.relations()) : nullptr, relation, alias, db_join_type::inner, core_.import_predicate(condition)))
    RUVIA_DETAIL_REPO_FLUENT_T((template <typename joined_type>), db_query_builder, left_join, (std::string_view alias, const db_predicate& on = {}), (void)join<joined_type>(db_join_type::left, alias, on))
    RUVIA_DETAIL_REPO_FLUENT_T((template <typename joined_type>), db_query_builder, inner_join, (std::string_view alias, const db_predicate& on = {}), (void)join<joined_type>(db_join_type::inner, alias, on))
    RUVIA_DETAIL_REPO_FLUENT_T((template <typename source>), db_query_builder, left_join, (const db_query_builder<source>& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {}), (void)join(db_join_type::left, source_value, alias, on, options))
    RUVIA_DETAIL_REPO_FLUENT_T((template <typename source>), db_query_builder, inner_join, (const db_query_builder<source>& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {}), (void)join(db_join_type::inner, source_value, alias, on, options))
    RUVIA_DETAIL_REPO_FLUENT(db_query_builder, left_join, (const db_query& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {}), (void)join(db_join_type::left, source_value, alias, on, options))
    RUVIA_DETAIL_REPO_FLUENT(db_query_builder, inner_join, (const db_query& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {}), (void)join(db_join_type::inner, source_value, alias, on, options))
    RUVIA_DETAIL_REPO_FLUENT_T((template <fixed_string... paths> requires(sizeof...(paths) > 0)), db_query_builder, preload, (), static_assert((detail::db_has_relation_path<entity_type, paths>() && ...), "unknown database entity relation"); (void)preload({paths.view()...}))
    RUVIA_DETAIL_REPO_FLUENT_T((template <fixed_string... paths> requires(sizeof...(paths) > 0)), db_query_builder, preload, (db_relation_reference<entity_type, paths>...), (void)preload<paths...>())
    db_query_builder& preload(argument_list<std::string_view> paths) & RUVIA_LIFETIMEBOUND {
        core_.require_no_writes_for_relations();
        const auto batch = paths.span();
        if (batch.size() == 1) {
            detail::add_preload_path_into<entity_type>(core_.preloads(), batch.front(), 0);
        } else if (!batch.empty()) {
            auto staged = core_.preloads();
            for (const auto path : batch) {
                detail::add_preload_path_into<entity_type>(staged, path, 0);
            }
            core_.preloads().swap(staged);
        }
        return *this;
    }
    db_query_builder&& preload(argument_list<std::string_view> paths) && RUVIA_LIFETIMEBOUND {
        return std::move(preload(paths.span()));
    }
    RUVIA_DETAIL_REPO_FLUENT_T((template <typename source>), db_query_builder, with, (std::string_view name, const db_query_builder<source>& source_value, const db_cte_options& options = {}), core_.with_builder(name, source_value.core_, options))
    RUVIA_DETAIL_REPO_FLUENT_T((template <typename source_type> requires requires(const source_type& source) { { source.query() } -> std::same_as<const db_query&>; }), db_query_builder, with, (std::string_view name, const source_type& source, const db_cte_options& options = {}), core_.with_query(name, source.query(), options))
    RUVIA_DETAIL_REPO_FLUENT(db_query_builder, with, (std::string_view name, const db_query& source_value, const db_cte_options& options = {}), core_.with_query(name, source_value, options))
    RUVIA_DETAIL_REPO_FLUENT(db_query_builder, with, (std::string_view name, const db_values_builder& values), core_.with_values(name, values))
    RUVIA_DETAIL_REPO_FLUENT(db_query_builder, from_cte, (std::string_view name), core_.from_cte(name))
    // Composition entry points (subquery, exists, join, combine, with, and the
    // write builder's update_from / delete_using / insert_from) always embed
    // the filtered query, so soft-deleted rows never leak through subqueries.
    [[nodiscard]] db_expr subquery() const {
        return core_.subquery();
    }
    [[nodiscard]] db_predicate exists() const {
        return core_.exists();
    }
    [[nodiscard]] db_predicate not_exists() const {
        return core_.not_exists();
    }
    RUVIA_DETAIL_REPO_FLUENT_T((template <typename source>), db_query_builder, combine, (db_set_operation operation, const db_query_builder<source>& source_value), core_.combine(operation, source_value.core_))
    RUVIA_DETAIL_REPO_FLUENT(db_query_builder, group_by, (argument_list<db_expr> expressions), core_.group_by(expressions.span()))
    RUVIA_DETAIL_REPO_FLUENT(db_query_builder, add_group_by, (argument_list<db_expr> expressions), core_.add_group_by(expressions.span()))
    RUVIA_DETAIL_REPO_FLUENT(db_query_builder, add_group_by, (const db_expr& expression), core_.add_group_by(std::span<const db_expr>(&expression, 1)))
    RUVIA_DETAIL_REPO_FLUENT(db_query_builder, having, (const db_predicate& predicate), core_.having(predicate))
    RUVIA_DETAIL_REPO_FLUENT(db_query_builder, and_having, (const db_predicate& predicate), core_.and_having(predicate))
    RUVIA_DETAIL_REPO_FLUENT(db_query_builder, or_having, (const db_predicate& predicate), core_.or_having(predicate))
    RUVIA_DETAIL_REPO_FLUENT(db_query_builder, clear_having, (), core_.clear_having())
    RUVIA_DETAIL_REPO_FLUENT(db_query_builder, order_by, (const db_expr& expression, order_direction direction = order_direction::asc, db_nulls_order nulls = db_nulls_order::default_), core_.order_by(expression, direction, nulls))
    RUVIA_DETAIL_REPO_FLUENT(db_query_builder, add_order_by, (const db_expr& expression, order_direction direction = order_direction::asc, db_nulls_order nulls = db_nulls_order::default_), core_.add_order_by(expression, direction, nulls))
    RUVIA_DETAIL_REPO_FLUENT_T((template <typename term_type> requires std::same_as<std::remove_cvref_t<term_type>, db_order_term>), db_query_builder, order_by, (term_type && term), core_.order_by(term.expression_, term.direction_, term.nulls_))
    RUVIA_DETAIL_REPO_FLUENT(db_query_builder, order_by, (argument_list<db_order_term> term_list), core_.order_by_terms(term_list.span()))
    RUVIA_DETAIL_REPO_FLUENT_T((template <typename term_type> requires std::same_as<std::remove_cvref_t<term_type>, db_order_term>), db_query_builder, add_order_by, (term_type && term), core_.add_order_by(term.expression_, term.direction_, term.nulls_))
    RUVIA_DETAIL_REPO_FLUENT(db_query_builder, add_order_by, (argument_list<db_order_term> term_list), core_.add_order_by_terms(term_list.span()))
    RUVIA_DETAIL_REPO_FLUENT(db_query_builder, distinct, (db_set_quantifier quantifier = db_set_quantifier::distinct), core_.distinct(quantifier))
    RUVIA_DETAIL_REPO_FLUENT(db_query_builder, where, (const db_predicate& predicate), core_.where(predicate))
    RUVIA_DETAIL_REPO_FLUENT(db_query_builder, and_where, (const db_predicate& predicate), core_.and_where(predicate))
    RUVIA_DETAIL_REPO_FLUENT(db_query_builder, or_where, (const db_predicate& predicate), core_.or_where(predicate))
    RUVIA_DETAIL_REPO_FLUENT(db_query_builder, clear_where, (), core_.clear_where())
    RUVIA_DETAIL_REPO_FLUENT(db_query_builder, clear_order, (), core_.clear_order())
    RUVIA_DETAIL_REPO_FLUENT(db_query_builder, offset, (std::optional<query_row_count> count), core_.offset(count))
    RUVIA_DETAIL_REPO_FLUENT(db_query_builder, limit, (std::optional<query_row_count> count), core_.limit(count))
    db_query_builder& with_deleted(db_soft_delete_filter filter = db_soft_delete_filter::include_deleted) & noexcept RUVIA_LIFETIMEBOUND {
        core_.with_deleted(filter);
        return *this;
    }
    db_query_builder&& with_deleted(db_soft_delete_filter filter = db_soft_delete_filter::include_deleted) && noexcept RUVIA_LIFETIMEBOUND {
        return std::move(with_deleted(filter));
    }
    RUVIA_DETAIL_REPO_FLUENT(db_query_builder, left_join_and_select, (std::string_view relation, std::string_view alias, const db_predicate& condition = {}), (void)join_and_select(relation, alias, db_join_type::left, core_.import_predicate(condition)))
    RUVIA_DETAIL_REPO_FLUENT(db_query_builder, inner_join_and_select, (std::string_view relation, std::string_view alias, const db_predicate& condition = {}), (void)join_and_select(relation, alias, db_join_type::inner, core_.import_predicate(condition)))
    RUVIA_DETAIL_REPO_FLUENT(db_query_builder, lock, (const db_lock_options& options), core_.lock(options))
    RUVIA_DETAIL_REPO_FLUENT(db_query_builder, clear_lock, (), core_.clear_lock())

    template <detail::db_owned_output output_type = entity_type>
    [[nodiscard]] task<model_array<output_type>> get_many() const {
        auto mapper = projection_mapper<output_type>();
        std::optional<db_query> active_query;
        const auto& target_query = core_.target(active_query);
        if constexpr (std::same_as<output_type, entity_type>) {
            if (core_.hydrates()) {
                using result_type = model_array<entity_type>;
                auto prepared = core_.prepare_relation_query(target_query);
                auto [scope, source] = core_.runner().start_query_task(prepared ? *prepared : target_query);
                return attach_read(scope, core_.hydrates_joins() ? detail::map_db_query<result_type>(std::move(source), detail::db_map_related_entities<entity_type>{core_.relations()->clone()}) : detail::map_db_query<result_type>(std::move(source), std::move(mapper)));
            }
        }
        return core_.runner().template query_mapped<model_array<output_type>>(target_query, std::move(mapper));
    }
    template <detail::db_owned_output output_type = entity_type>
    [[nodiscard]] task<std::optional<output_type>> get_first() const {
        auto mapper = projection_mapper<output_type>();
        auto query = core_.single_row_query();
        if constexpr (std::same_as<output_type, entity_type>) {
            if (core_.hydrates()) {
                using result_type = std::optional<entity_type>;
                auto prepared = core_.prepare_relation_query(query);
                auto [scope, source] = core_.runner().start_query_task(prepared ? *prepared : query, detail::db_cache_shape::one);
                return attach_read(scope, core_.hydrates_joins() ? detail::map_db_query<result_type>(std::move(source), detail::db_map_first_related_entity<entity_type>{core_.relations()->clone()}) : detail::map_db_query<result_type>(std::move(source), detail::db_map_first_projection<entity_type>{std::move(mapper)}));
            }
        }
        return core_.runner().template query_mapped_as<std::optional<output_type>>(query, detail::db_map_first_projection<output_type>{std::move(mapper)}, detail::db_cache_shape::one);
    }
    [[nodiscard]] task<db_rows> get_raw_many() const {
        return core_.get_raw_many();
    }
    template <detail::db_owned_output output_type = entity_type>
    [[nodiscard]] task<std::pair<model_array<output_type>, db_rows>> get_raw_and_entities() const {
        std::optional<db_query> active_query;
        const auto& target_query = core_.target(active_query);
        using result_type = std::pair<model_array<output_type>, db_rows>;
        if constexpr (std::same_as<output_type, entity_type>) {
            if (core_.hydrates()) {
                using joined = detail::db_map_related_entities<entity_type>;
                using flat = detail::db_map_projection<entity_type>;
                auto mapper = projection_mapper<entity_type>(true);
                auto prepared = core_.prepare_relation_query(target_query);
                auto [scope, source] = core_.runner().start_query_task(prepared ? *prepared : target_query);
                return attach_read(scope, core_.hydrates_joins() ? detail::map_db_query<result_type>(std::move(source), detail::db_map_raw_and_entities<entity_type, joined>{{core_.relations()->clone()}}) : detail::map_db_query<result_type>(std::move(source), detail::db_map_raw_and_entities<entity_type, flat>{std::move(mapper)}));
            }
        }
        auto mapper = projection_mapper<output_type>(true);
        return core_.runner().template query_mapped<result_type>(target_query, detail::db_map_raw_and_entities<output_type, decltype(mapper)>{std::move(mapper)});
    }
    // Scalars own all decoded data; get_scalar returns nullopt for no row or
    // SQL NULL, while get_scalars rejects NULL rows. Arrays remain one-dimensional.
    template <db_mapped_value scalar_type>
    [[nodiscard]] task<std::optional<scalar_type>> get_scalar() const {
        auto query = core_.single_row_query();
        return core_.runner().template query_mapped_as<std::optional<scalar_type>>(query, detail::db_map_scalar<scalar_type>{}, detail::db_cache_shape::one);
    }
    template <db_mapped_value scalar_type>
    [[nodiscard]] task<std::vector<scalar_type>> get_scalars() const {
        std::optional<db_query> active_query;
        const auto& target_query = core_.target(active_query);
        return core_.runner().template query_mapped<std::vector<scalar_type>>(target_query, detail::db_map_scalars<scalar_type>{});
    }
    [[nodiscard]] task<db_stream_result> stream() const {
        return core_.stream();
    }
    [[nodiscard]] task<std::uint64_t> get_count() const {
        return core_.get_count();
    }
    [[nodiscard]] task<bool> get_exists() const {
        return core_.get_exists();
    }
    template <detail::db_owned_output output_type = entity_type>
    [[nodiscard]] task<std::pair<model_array<output_type>, std::uint64_t>> get_many_and_count() const {
        using result_type = std::pair<model_array<output_type>, std::uint64_t>;
        auto [pending, mapper] = prepare_many_and_count<output_type>();
        if constexpr (std::same_as<output_type, entity_type>) {
            if (core_.hydrates_joins()) {
                return attach_read(pending.scope_, detail::map_db_query_and_count<result_type>(std::move(pending.source_), detail::db_map_related_entities<entity_type>{core_.relations()->clone()}));
            }
            return attach_read(pending.scope_, detail::map_db_query_and_count<result_type>(std::move(pending.source_), std::move(mapper)));
        } else {
            return pending.scope_.attach(detail::map_db_query_and_count<result_type>(std::move(pending.source_), std::move(mapper)));
        }
    }
    [[nodiscard]] db_statement compile() const {
        return core_.compile();
    }

private:
    friend class db_repository<entity_type>;
    template <typename>
    friend class db_query_builder;
    template <typename>
    friend class db_write_query_builder;
    template <typename>
    friend class pg_query_builder;
    template <typename>
    friend class pg_write_query_builder;

    db_query_builder(const detail::db_statement_runner& runner, std::string_view alias) :
        core_(detail::db_entity_meta<entity_type>, runner, alias) {}

    // The caller chooses the final result shape before binding the cold read.
    template <typename output_type>
    [[nodiscard]] auto prepare_many_and_count() const {
        core_.require_countable_query();
        auto mapper = projection_mapper<output_type>();
        std::optional<db_query> active_query;
        const auto& target_query = core_.target(active_query);
        auto prepared = core_.prepare_relation_query(target_query);
        return std::pair{core_.runner().start_query_and_count_task(prepared ? *prepared : target_query, core_.count_query()), std::move(mapper)};
    }

    // Only the outermost task is attached. Its cold frame owns the prepared
    // statement (including a transaction borrow), mapping and relation plan.
    template <typename result_type>
    [[nodiscard]] task<result_type> attach_read(capability_scope& scope, task<result_type> mapped) const {
        if (!core_.preloads().empty()) {
            return scope.attach(run_with_preload(core_.runner().for_preload(), std::move(mapped), core_.preloads(), core_.soft_delete_filter()));
        }
        return scope.attach(std::move(mapped));
    }
    template <typename result_type>
    [[nodiscard]] static task<result_type> run_with_preload(detail::db_statement_runner runner, task<result_type> mapped, std::vector<detail::db_preload_node> preloads, db_soft_delete_filter filter) {
        auto result = co_await std::move(mapped);
        std::span<entity_type> roots;
        if constexpr (std::same_as<result_type, std::optional<entity_type>>) {
            if (result) {
                roots = {std::addressof(*result), 1};
            }
        } else if constexpr (std::same_as<result_type, model_array<entity_type>>) {
            roots = result;
        } else {
            roots = result.first;
        }
        if (!roots.empty()) {
            co_await detail::preload_entity_rows<entity_type>(runner, roots, preloads, filter);
        }
        co_return result;
    }
    template <typename output_type>
    detail::db_map_projection<output_type> projection_mapper(bool allow_extra_columns = false) const {
        if constexpr (!std::same_as<output_type, entity_type>) {
            core_.require_dto_projection();
        }
        return detail::db_map_projection<output_type>(core_.selected().columns_, allow_extra_columns, core_.selected().wildcard_);
    }
    db_query_builder& join_and_select(std::string_view relation, std::string_view alias, db_join_type join, db_expression condition = {}) {
        core_.require_join_hydration_allowed(alias);
        core_.ensure_relations().template add<entity_type>(core_.raw_query(), core_.alias(), relation, alias, join, condition);
        return *this;
    }

    detail::db_query_builder_core core_;
};

template <typename entity_type>
class db_write_query_builder final {
public:
    db_write_query_builder(const db_write_query_builder&) = delete;
    db_write_query_builder& operator=(const db_write_query_builder&) = delete;
    db_write_query_builder(db_write_query_builder&&) noexcept = default;
    db_write_query_builder& operator=(db_write_query_builder&&) = delete;

    RUVIA_DETAIL_REPO_FLUENT(db_write_query_builder, where, (const db_predicate& predicate), core_.where(predicate))
    RUVIA_DETAIL_REPO_FLUENT(db_write_query_builder, and_where, (const db_predicate& predicate), core_.and_where(predicate))
    RUVIA_DETAIL_REPO_FLUENT(db_write_query_builder, or_where, (const db_predicate& predicate), core_.or_where(predicate))
    RUVIA_DETAIL_REPO_FLUENT(db_write_query_builder, clear_where, (), core_.clear_where())
    RUVIA_DETAIL_REPO_FLUENT_T((template <typename assignment_type> requires std::same_as<std::remove_cvref_t<assignment_type>, db_assignment>), db_write_query_builder, set, (assignment_type && assignment), core_.set_assignment(assignment))
    RUVIA_DETAIL_REPO_FLUENT(db_write_query_builder, set, (argument_list<db_assignment> assignment_list), core_.set_assignments(assignment_list.span()))
    db_write_query_builder& set(const entity_type& changes) & RUVIA_LIFETIMEBOUND {
        std::array<db_assignment, column_capacity> staged{};
        std::size_t count = 0;
        detail::for_each_descriptor<detail::db_model_columns_t<entity_type>>([&]<typename c_type, std::size_t> {
            if constexpr (detail::is_writable_db_column<c_type>()) {
                if (changes.template is_dirty<c_type::name>()) {
                    staged[count++] = {c_type::sql_name.view(), db_expr(detail::entity_column_value<entity_type, c_type>(core_.raw_query(), changes), {}, db_qualifier_binding::explicit_alias)};
                }
            }
        });
        core_.apply_dirty_assignments(std::span<const db_assignment>(staged.data(), count));
        return *this;
    }
    db_write_query_builder&& set(const entity_type& changes) && RUVIA_LIFETIMEBOUND {
        return std::move(set(changes));
    }
    RUVIA_DETAIL_REPO_FLUENT_T((template <typename joined_type>), db_write_query_builder, join, (db_join_type type, std::string_view alias, const db_predicate& on = {}), static_assert(db_entity<joined_type>, "SQL joins require a DB entity"); core_.join_table(type, db_table_name<joined_type>(), alias, on))
    RUVIA_DETAIL_REPO_FLUENT_T((template <typename source>), db_write_query_builder, join, (db_join_type type, const db_query_builder<source>& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {}), core_.join_builder(type, source_value.core_, alias, on, options))
    RUVIA_DETAIL_REPO_FLUENT(db_write_query_builder, join, (db_join_type type, const db_query& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {}), core_.join_query(type, source_value, alias, on, options))
    RUVIA_DETAIL_REPO_FLUENT(db_write_query_builder, join_cte, (db_join_type type, std::string_view name, std::string_view alias, const db_predicate& on = {}), core_.join_cte(type, name, alias, on))
    RUVIA_DETAIL_REPO_FLUENT(db_write_query_builder, values, (const entity_type& entity), (void)values(std::span<const entity_type>(&entity, 1)))
    RUVIA_DETAIL_REPO_FLUENT(db_write_query_builder, values, (std::initializer_list<entity_type> entities), (void)values(std::span<const entity_type>(entities.begin(), entities.size())))
    db_write_query_builder& values(std::span<const entity_type> entities) & RUVIA_LIFETIMEBOUND {
        core_.require_inserting("values requires an insert builder");
        std::array<std::string_view, column_capacity> columns{};
        std::size_t column_count = 0;
        detail::append_entity_insert_rows(core_.raw_query(), entities, columns, column_count);
        core_.record_inserted_columns(std::span<const std::string_view>(columns.data(), column_count));
        return *this;
    }
    db_write_query_builder&& values(std::span<const entity_type> entities) && RUVIA_LIFETIMEBOUND {
        return std::move(values(entities));
    }
    RUVIA_DETAIL_REPO_FLUENT_T((template <typename source>), db_write_query_builder, insert_from, (argument_list<std::string_view> column_list, const db_query_builder<source>& source_value), core_.insert_from_builder(column_list.span(), source_value.core_))
    RUVIA_DETAIL_REPO_FLUENT(db_write_query_builder, insert_from, (argument_list<std::string_view> column_list, const db_query& source_value), core_.insert_from_query(column_list.span(), source_value))
    RUVIA_DETAIL_REPO_FLUENT(db_write_query_builder, on_conflict, (const db_conflict_options& options), core_.on_conflict(options))
    RUVIA_DETAIL_REPO_FLUENT_T((template <typename source>), db_write_query_builder, with, (std::string_view name, const db_query_builder<source>& source_value, const db_cte_options& options = {}), core_.with_builder(name, source_value.core_, options))
    RUVIA_DETAIL_REPO_FLUENT_T((template <typename source_type> requires requires(const source_type& source) { { source.query() } -> std::same_as<const db_query&>; }), db_write_query_builder, with, (std::string_view name, const source_type& source, const db_cte_options& options = {}), core_.with_query(name, source.query(), options))
    RUVIA_DETAIL_REPO_FLUENT(db_write_query_builder, with, (std::string_view name, const db_query& source_value, const db_cte_options& options = {}), core_.with_query(name, source_value, options))
    RUVIA_DETAIL_REPO_FLUENT(db_write_query_builder, with, (std::string_view name, const db_values_builder& values), core_.with_values(name, values))
    RUVIA_DETAIL_REPO_FLUENT(db_write_query_builder, returning, (argument_list<db_selection> field_list = {}), core_.returning(field_list.span()))
#undef RUVIA_DETAIL_REPO_FLUENT_T
#undef RUVIA_DETAIL_REPO_FLUENT
#undef RUVIA_DETAIL_REPO_EXPAND
    [[nodiscard]] task<db_exec_result> execute() const {
        return core_.execute();
    }
    template <detail::db_owned_output output_type = entity_type>
    [[nodiscard]] task<model_array<output_type>> get_many() const {
        core_.require_returning("get_many requires RETURNING", !std::same_as<output_type, entity_type>);
        return core_.runner().template query_mapped<model_array<output_type>>(core_.raw_query(), detail::db_map_projection<output_type>(core_.selected().columns_, false, core_.selected().wildcard_));
    }
    template <detail::db_owned_output output_type = entity_type>
    [[nodiscard]] task<std::optional<output_type>> get_first() const {
        core_.require_returning("get_first requires RETURNING", !std::same_as<output_type, entity_type>);
        return core_.runner().template query_mapped<std::optional<output_type>>(core_.raw_query(), detail::db_map_first_projection<output_type>{detail::db_map_projection<output_type>(core_.selected().columns_, false, core_.selected().wildcard_)});
    }
    [[nodiscard]] task<db_rows> get_raw_many() const {
        return core_.get_raw_many();
    }
    // RETURNING uses the same owning value and NULL contract as read scalars.
    template <db_mapped_value scalar_type>
    [[nodiscard]] task<std::optional<scalar_type>> get_scalar() const {
        core_.require_returning("get_scalar requires RETURNING", false);
        return core_.runner().template query_mapped<std::optional<scalar_type>>(core_.raw_query(), detail::db_map_scalar<scalar_type>{});
    }
    template <db_mapped_value scalar_type>
    [[nodiscard]] task<std::vector<scalar_type>> get_scalars() const {
        core_.require_returning("get_scalars requires RETURNING", false);
        return core_.runner().template query_mapped<std::vector<scalar_type>>(core_.raw_query(), detail::db_map_scalars<scalar_type>{});
    }
    [[nodiscard]] db_statement compile() const {
        return core_.compile();
    }
    // Borrows the complete validated DML AST, including RETURNING and parameters.
    // The builder must outlive the view; with() clones on import.
    [[nodiscard]] const db_query& query() const& RUVIA_LIFETIMEBOUND {
        return core_.query();
    }
    const db_query& query() const&& = delete;

private:
    static constexpr std::size_t column_capacity = std::tuple_size_v<detail::db_model_columns_t<entity_type>>;
    template <typename>
    friend class db_repository;
    template <typename>
    friend class db_query_builder;
    template <typename>
    friend class db_write_query_builder;
    template <typename>
    friend class pg_write_query_builder;

    explicit db_write_query_builder(detail::db_write_builder_core core) noexcept :
        core_(std::move(core)) {}

    detail::db_write_builder_core core_;
};

template <typename entity_type>
concept db_soft_deletable_entity = db_entity<entity_type> && !detail::delete_date_column<entity_type>().empty();

template <typename entity_type>
class db_repository final {
    static_assert(db_entity<entity_type>, "SQL repositories require a RUVIA_MODEL with RUVIA_DB_TABLE(...)");

public:
    explicit db_repository(const db_executor& executor) noexcept :
        runner_(executor) {}
    explicit db_repository(const db_cached_executor& executor) noexcept :
        runner_(executor) {}
    explicit db_repository(const db_transaction& transaction) noexcept :
        runner_(transaction) {}
    explicit db_repository(const db_connection& connection) noexcept :
        runner_(connection) {}

    [[nodiscard]] db_query_builder<entity_type> query_builder(std::string_view alias = {}) const {
        return db_query_builder<entity_type>(runner_, alias);
    }
    // Update builders start with the lifecycle stamps; set() on update_date_
    // or version_ replaces the stamp.
    [[nodiscard]] db_write_query_builder<entity_type> update_builder(std::string_view alias = {}) const {
        runner_.require_writable();
        return db_write_query_builder<entity_type>(detail::db_write_builder_core::make_update(detail::db_entity_meta<entity_type>, runner_, alias));
    }
    [[nodiscard]] db_write_query_builder<entity_type> delete_builder(std::string_view alias = {}) const {
        runner_.require_writable();
        return db_write_query_builder<entity_type>(detail::db_write_builder_core::make_delete(detail::db_entity_meta<entity_type>, runner_, alias));
    }
    [[nodiscard]] db_write_query_builder<entity_type> insert_builder(std::string_view alias = {}) const {
        runner_.require_writable();
        return db_write_query_builder<entity_type>(detail::db_write_builder_core::make_insert(detail::db_entity_meta<entity_type>, runner_, alias));
    }
    [[nodiscard]] db_write_query_builder<entity_type> insert_builder(const entity_type& entity, std::string_view alias = {}) const {
        return insert_builder(std::span<const entity_type>(&entity, 1), alias);
    }
    [[nodiscard]] db_write_query_builder<entity_type> insert_builder(std::span<const entity_type> entities, std::string_view alias = {}) const {
        runner_.require_writable();
        auto inserted = insert_query(entities, alias);
        return db_write_query_builder<entity_type>(detail::db_write_builder_core(detail::db_entity_meta<entity_type>, runner_, std::move(inserted.query_), true, alias, inserted.columns()));
    }
    template <db_parameter id_type>
        requires(detail::db_primary_key_count<entity_type>() == 1)
    [[nodiscard]] task<std::optional<entity_type>> find_by_id(id_type&& id) const {
        constexpr auto pk_column = detail::db_entity_primary_keys<entity_type>[0];
        return query_builder()
            .where(db_expr::table_column(db_table_name<entity_type>(), pk_column) == std::forward<id_type>(id))
            .get_first();
    }
    template <db_parameter id_type>
        requires(detail::db_primary_key_count<entity_type>() == 1)
    [[nodiscard]] task<db_exec_result> delete_by_id(id_type&& id) const {
        constexpr auto pk_column = detail::db_entity_primary_keys<entity_type>[0];
        return delete_builder()
            .where(db_expr::table_column(db_table_name<entity_type>(), pk_column) == std::forward<id_type>(id))
            .execute();
    }
    [[nodiscard]] task<model_array<entity_type>> find(const db_find_options& options = {}) const {
        return find_builder(options).get_many();
    }
    [[nodiscard]] task<std::optional<entity_type>> find_first(const db_find_options& options = {}) const {
        return find_builder(options).get_first();
    }
    [[nodiscard]] task<std::pair<model_array<entity_type>, std::uint64_t>> find_and_count(const db_find_options& options = {}) const {
        return find_builder(options).get_many_and_count();
    }
    // 1-based pagination helper over find_and_count(). Throws
    // std::invalid_argument if page_number == 0, page_size == 0, or offset overflows.
    [[nodiscard]] task<db_page<entity_type>> page(std::uint64_t page_number, std::uint64_t page_size, db_find_options options = {}) const {
        if (page_number == 0 || page_size == 0) {
            throw std::invalid_argument("repository page() requires page_number >= 1 and page_size >= 1");
        }
        if (page_number - 1 > (std::numeric_limits<std::uint64_t>::max)() / page_size) {
            throw std::invalid_argument("repository page() offset overflows");
        }
        options.offset_ = query_row_count((page_number - 1) * page_size);
        options.limit_ = query_row_count(page_size);
        auto [pending, mapper] = find_builder(options).template prepare_many_and_count<entity_type>();
        return pending.scope_.attach(detail::map_db_query_and_count<db_page<entity_type>>(std::move(pending.source_), std::move(mapper), page_number, page_size));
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
        runner_.require_writable();
        auto sql = detail::format_truncate_table(db_table_name<entity_type>(), runner_.query_driver());
        return runner_.execute_prepared(std::move(sql));
    }
    [[nodiscard]] task<db_exec_result> insert(const entity_type& entity) const {
        return insert(std::span<const entity_type>(&entity, 1));
    }
    [[nodiscard]] task<db_exec_result> insert(std::span<const entity_type> entities) const {
        return insert_builder(entities).execute();
    }
    // Incremental dirty-field UPDATE keyed by primary key (and optimistic-lock
    // version column when declared); short-circuits without touching the
    // database when no writable non-key/non-version column is dirty.
    [[nodiscard]] task<db_exec_result> update(const entity_type& entity) const {
        runner_.require_writable();
        if constexpr (detail::db_primary_key_count<entity_type>() == 0) {
            throw std::invalid_argument("repository update requires an entity primary key");
        }
        db_query query;
        query.update(db_table_name<entity_type>(), {});
        detail::for_each_descriptor<detail::db_model_columns_t<entity_type>>([&]<typename c_type, std::size_t> {
            if constexpr (c_type::options.primary_key_) {
                if (!entity.template has_value<c_type::name>()) {
                    throw std::invalid_argument("repository update requires all primary key values");
                }
                query.and_where(query.binary(query.column(c_type::sql_name.view()), detail::db_binary_op::equal, detail::entity_column_value<entity_type, c_type>(query, entity)));
            } else if constexpr (c_type::options.version_) {
                if (!entity.template has_value<c_type::name>()) {
                    throw std::invalid_argument("repository update requires loaded version column value");
                }
                query.and_where(query.binary(query.column(c_type::sql_name.view()), detail::db_binary_op::equal, detail::entity_column_value<entity_type, c_type>(query, entity)));
            }
        });
        std::array<db_assignment, column_capacity> dirty_assignments{};
        std::size_t dirty_count = 0;
        detail::for_each_descriptor<detail::db_model_columns_t<entity_type>>([&]<typename c_type, std::size_t> {
            if constexpr (!c_type::options.primary_key_ && !c_type::options.version_ && detail::is_writable_db_column<c_type>()) {
                if (entity.template is_dirty<c_type::name>()) {
                    dirty_assignments[dirty_count++] = {c_type::sql_name.view(), db_expr(detail::entity_column_value<entity_type, c_type>(query, entity), {}, db_qualifier_binding::explicit_alias)};
                }
            }
        });
        if (dirty_count == 0) {
            return runner_.completed_exec_result(0);
        }
        detail::stamp_lifecycle_columns(query, detail::db_entity_meta<entity_type>, db_table_name<entity_type>());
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
        runner_.require_writable();
        db_query query;
        query.delete_from(db_table_name<entity_type>());
        detail::for_each_descriptor<detail::db_model_columns_t<entity_type>>([&]<typename c_type, std::size_t> {
            if constexpr (c_type::options.primary_key_) {
                if (!entity.template has_value<c_type::name>()) {
                    throw std::invalid_argument("remove requires all primary key values");
                }
                query.and_where(query.binary(query.column(c_type::sql_name.view()), detail::db_binary_op::equal, detail::entity_column_value<entity_type, c_type>(query, entity)));
            }
        });
        if (!query.has_where()) {
            throw std::invalid_argument("remove requires an entity primary key");
        }
        return runner_.execute(query);
    }
    [[nodiscard]] task<db_exec_result> upsert(const entity_type& entity, borrowed_text conflict_target, db_conflict_update update = {}) const {
        return upsert(std::span<const entity_type>(&entity, 1), conflict_target, std::move(update));
    }
    [[nodiscard]] task<db_exec_result> upsert(std::span<const entity_type> entities, borrowed_text conflict_target, db_conflict_update update = {}) const {
        const std::array<borrowed_text, 1> target{conflict_target};
        return upsert(entities, db_do_update{db_conflict_columns{target}, std::move(update)});
    }
    [[nodiscard]] task<db_exec_result> upsert(const entity_type& entity, argument_list<borrowed_text> conflict_target, db_conflict_update update = {}) const {
        return upsert(std::span<const entity_type>(&entity, 1), conflict_target.span(), std::move(update));
    }
    [[nodiscard]] task<db_exec_result> upsert(std::span<const entity_type> entities, argument_list<borrowed_text> conflict_target, db_conflict_update update = {}) const {
        return upsert(entities, db_do_update{db_conflict_columns{conflict_target.span()}, std::move(update)});
    }
    [[nodiscard]] task<db_exec_result> upsert(const entity_type& entity, const db_conflict_options& options) const {
        return upsert(std::span<const entity_type>(&entity, 1), options);
    }
    [[nodiscard]] task<db_exec_result> upsert(std::span<const entity_type> entities, const db_conflict_options& options) const {
        runner_.require_writable();
        auto query = upsert_query(entities, options);
        return runner_.execute(query);
    }

    [[nodiscard]] task<db_exec_result> update(const db_predicate& predicate, argument_list<db_assignment> changes) const {
        return update_builder().set(changes.span()).where(predicate).execute();
    }

private:
    static constexpr std::size_t column_capacity = std::tuple_size_v<detail::db_model_columns_t<entity_type>>;
    [[nodiscard]] db_query_builder<entity_type> find_builder(const db_find_options& options) const {
        auto builder = query_builder();
        builder.core_.apply_find_options(options);
        return builder;
    }
    db_query upsert_query(std::span<const entity_type> entities, const db_conflict_options& options) const {
        auto inserted = insert_query(entities);
        if (entities.size() > 1) {
            if (const auto* action = std::get_if<db_do_update>(&options); action && action->update_.update_columns_.empty()) {
                detail::require_uniform_set_columns<entity_type>(entities, action->update_.update_set_.view());
            } else if (const auto* any = std::get_if<db_any_unique_key>(&options); any && any->update_columns_.empty()) {
                detail::require_uniform_set_columns<entity_type>(entities, any->update_set_.view());
            }
        }
        detail::apply_entity_upsert<entity_type>(inserted.query_, inserted.columns(), options, runner_.query_driver(), db_table_name<entity_type>());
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
        result.query_.insert_into(db_table_name<entity_type>(), {}, alias);
        detail::append_entity_insert_rows(result.query_, entities, result.columns_, result.count_);
        return result;
    }
    detail::db_statement_runner runner_;
};

template <typename entity_type>
db_repository<entity_type> db_executor::repository() const {
    registration_.require_active();
    return db_repository<entity_type>(*this);
}
template <typename entity_type>
db_repository<entity_type> db_cached_executor::repository() const {
    executor_.registration_.require_active();
    return db_repository<entity_type>(*this);
}
template <typename entity_type>
db_repository<entity_type> db_transaction::repository() const {
    (void)lock_state();
    return db_repository<entity_type>(*this);
}
template <typename entity_type>
db_repository<entity_type> db_connection::repository() const {
    (void)lock_state();
    return db_repository<entity_type>(*this);
}

}  // namespace ruvia

#endif  // RUVIA_ENABLE_DATABASE
