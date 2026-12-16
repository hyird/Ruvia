#pragma once

#ifdef RUVIA_ENABLE_DATABASE

#include <algorithm>
#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "ruvia/borrowed_text.h"
#include "ruvia/db_entity.h"
#include "ruvia/db_entity_codec.h"
#include "ruvia/db_executor.h"
#include "ruvia/db_expr.h"
#include "ruvia/db_query.h"
#include "ruvia/db_relations.h"
#include "ruvia/db_result.h"
#include "ruvia/entity_storage.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/task.h"

namespace ruvia {

template <typename entity_type>
class db_write_query_builder;
template <typename entity_type>
class pg_query_builder;
template <typename entity_type>
class pg_write_query_builder;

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

[[nodiscard]] db_expression import_join_predicate(db_query& query, const db_predicate& on, std::string_view root_table, std::string_view alias, std::string_view joined_table, std::string_view join_alias);

struct db_map_count final {
    std::uint64_t operator()(db_rows&& rows) const {
        return db_count_value(rows);
    }
};

struct db_map_exists final {
    bool operator()(db_rows&& rows) const;
};

[[nodiscard]] task<db_exec_result> completed_db_exec_result(std::uint64_t affected_rows);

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

// Non-template runtime core shared by all db_query_builder<entity_type>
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
    void with_query(std::string_view name, const db_query& source, const db_cte_options& options);
    void with_values(std::string_view name, const db_values_builder& values);
    void from_cte(std::string_view name);
    [[nodiscard]] const db_query& query() const& RUVIA_LIFETIMEBOUND;
    const db_query& query() const&& = delete;
    [[nodiscard]] db_expr subquery() const;
    [[nodiscard]] db_predicate exists() const;
    [[nodiscard]] db_predicate not_exists() const;
    void combine(db_set_operation operation, const db_query_builder_core& source);
    void group_by(std::span<const db_expr> expressions);
    void add_group_by(std::span<const db_expr> expressions);
    void having(const db_predicate& predicate);
    void and_having(const db_predicate& predicate);
    void or_having(const db_predicate& predicate);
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
    void cache(const db_cache_options& options);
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

template <typename entity_type>
class db_query_builder final {
public:
    db_query_builder(const db_query_builder&) = delete;
    db_query_builder& operator=(const db_query_builder&) = delete;
    db_query_builder(db_query_builder&&) noexcept = default;
    db_query_builder& operator=(db_query_builder&&) = delete;

    db_query_builder& select(argument_list<db_selection> field_list) & RUVIA_LIFETIMEBOUND {
        core_.select(field_list.span());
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
        core_.add_select(field_list.span());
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
        core_.from_nothing();
        return *this;
    }
    db_query_builder&& from_nothing() && RUVIA_LIFETIMEBOUND {
        return std::move(from_nothing());
    }
    template <typename joined_type>
    db_query_builder& join(db_join_type type, std::string_view alias, const db_predicate& on = {}) & RUVIA_LIFETIMEBOUND {
        static_assert(db_entity<joined_type>, "SQL joins require a DB entity");
        core_.join_table(type, joined_type::table_name(), alias, on);
        return *this;
    }
    template <typename joined_type>
    db_query_builder&& join(db_join_type type, std::string_view alias, const db_predicate& on = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(join<joined_type>(type, alias, on));
    }
    template <typename joined_type>
    db_query_builder& join_using(db_join_type type, std::string_view alias, argument_list<std::string_view> using_columns) & RUVIA_LIFETIMEBOUND {
        static_assert(db_entity<joined_type>, "SQL joins require a DB entity");
        core_.join_using_table(type, joined_type::table_name(), alias, using_columns.span());
        return *this;
    }
    template <typename joined_type>
    db_query_builder&& join_using(db_join_type type, std::string_view alias, argument_list<std::string_view> using_columns) && RUVIA_LIFETIMEBOUND {
        return std::move(join_using<joined_type>(type, alias, using_columns.span()));
    }
    template <typename source>
    db_query_builder& join(db_join_type type, const db_query_builder<source>& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {}) & RUVIA_LIFETIMEBOUND {
        core_.join_builder(type, source_value.core_, alias, on, options);
        return *this;
    }
    template <typename source>
    db_query_builder&& join(db_join_type type, const db_query_builder<source>& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(join(type, source_value, alias, on, options));
    }
    db_query_builder& join(db_join_type type, const db_query& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {}) & RUVIA_LIFETIMEBOUND {
        core_.join_query(type, source_value, alias, on, options);
        return *this;
    }
    db_query_builder&& join(db_join_type type, const db_query& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(join(type, source_value, alias, on, options));
    }
    db_query_builder& join_cte(db_join_type type, std::string_view name, std::string_view alias, const db_predicate& on = {}) & RUVIA_LIFETIMEBOUND {
        core_.join_cte(type, name, alias, on);
        return *this;
    }
    db_query_builder&& join_cte(db_join_type type, std::string_view name, std::string_view alias, const db_predicate& on = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(join_cte(type, name, alias, on));
    }
    db_query_builder& join_cte_using(db_join_type type, std::string_view name, std::string_view alias, argument_list<std::string_view> using_columns) & RUVIA_LIFETIMEBOUND {
        core_.join_cte_using(type, name, alias, using_columns.span());
        return *this;
    }
    db_query_builder&& join_cte_using(db_join_type type, std::string_view name, std::string_view alias, argument_list<std::string_view> using_columns) && RUVIA_LIFETIMEBOUND {
        return std::move(join_cte_using(type, name, alias, using_columns.span()));
    }
    db_query_builder& left_join(std::string_view relation, std::string_view alias, const db_predicate& condition = {}) & RUVIA_LIFETIMEBOUND {
        detail::db_relation_plan::template join_relation<entity_type>(core_.raw_query(), core_.alias(), relation, alias, db_join_type::left, core_.import_predicate(condition));
        return *this;
    }
    db_query_builder&& left_join(std::string_view relation, std::string_view alias, const db_predicate& condition = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(left_join(relation, alias, condition));
    }
    db_query_builder& inner_join(std::string_view relation, std::string_view alias, const db_predicate& condition = {}) & RUVIA_LIFETIMEBOUND {
        detail::db_relation_plan::template join_relation<entity_type>(core_.raw_query(), core_.alias(), relation, alias, db_join_type::inner, core_.import_predicate(condition));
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
        return with_relations({paths.view()...});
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
        core_.with_query(name, source_value, options);
        return *this;
    }
    db_query_builder&& with(std::string_view name, const db_query& source_value, const db_cte_options& options = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(with(name, source_value, options));
    }
    db_query_builder& with(std::string_view name, const db_values_builder& values) & RUVIA_LIFETIMEBOUND {
        core_.with_values(name, values);
        return *this;
    }
    db_query_builder&& with(std::string_view name, const db_values_builder& values) && RUVIA_LIFETIMEBOUND {
        return std::move(with(name, values));
    }
    db_query_builder& from_cte(std::string_view name) & RUVIA_LIFETIMEBOUND {
        core_.from_cte(name);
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
        return core_.query();
    }
    const db_query& query() const&& = delete;
    [[nodiscard]] db_expr subquery() const {
        return core_.subquery();
    }
    [[nodiscard]] db_predicate exists() const {
        return core_.exists();
    }
    [[nodiscard]] db_predicate not_exists() const {
        return core_.not_exists();
    }
    template <typename source>
    db_query_builder& combine(db_set_operation operation, const db_query_builder<source>& source_value) & RUVIA_LIFETIMEBOUND {
        core_.combine(operation, source_value.core_);
        return *this;
    }
    template <typename source>
    db_query_builder&& combine(db_set_operation operation, const db_query_builder<source>& source_value) && RUVIA_LIFETIMEBOUND {
        return std::move(combine(operation, source_value));
    }
    db_query_builder& group_by(argument_list<db_expr> expressions) & RUVIA_LIFETIMEBOUND {
        core_.group_by(expressions.span());
        return *this;
    }
    db_query_builder&& group_by(argument_list<db_expr> expressions) && RUVIA_LIFETIMEBOUND {
        return std::move(group_by(expressions.span()));
    }
    db_query_builder& add_group_by(argument_list<db_expr> expressions) & RUVIA_LIFETIMEBOUND {
        core_.add_group_by(expressions.span());
        return *this;
    }
    db_query_builder&& add_group_by(argument_list<db_expr> expressions) && RUVIA_LIFETIMEBOUND {
        return std::move(add_group_by(expressions.span()));
    }
    db_query_builder& having(const db_predicate& predicate) & RUVIA_LIFETIMEBOUND {
        core_.having(predicate);
        return *this;
    }
    db_query_builder&& having(const db_predicate& predicate) && RUVIA_LIFETIMEBOUND {
        return std::move(having(predicate));
    }
    db_query_builder& and_having(const db_predicate& predicate) & RUVIA_LIFETIMEBOUND {
        core_.and_having(predicate);
        return *this;
    }
    db_query_builder&& and_having(const db_predicate& predicate) && RUVIA_LIFETIMEBOUND {
        return std::move(and_having(predicate));
    }
    db_query_builder& or_having(const db_predicate& predicate) & RUVIA_LIFETIMEBOUND {
        core_.or_having(predicate);
        return *this;
    }
    db_query_builder&& or_having(const db_predicate& predicate) && RUVIA_LIFETIMEBOUND {
        return std::move(or_having(predicate));
    }
    db_query_builder& order_by(const db_expr& expression, order_direction direction = order_direction::asc, db_nulls_order nulls = db_nulls_order::default_) & RUVIA_LIFETIMEBOUND {
        core_.order_by(expression, direction, nulls);
        return *this;
    }
    db_query_builder&& order_by(const db_expr& expression, order_direction direction = order_direction::asc, db_nulls_order nulls = db_nulls_order::default_) && RUVIA_LIFETIMEBOUND {
        return std::move(order_by(expression, direction, nulls));
    }
    db_query_builder& add_order_by(const db_expr& expression, order_direction direction = order_direction::asc, db_nulls_order nulls = db_nulls_order::default_) & RUVIA_LIFETIMEBOUND {
        core_.add_order_by(expression, direction, nulls);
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
        core_.order_by_terms(term_list.span());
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
        core_.add_order_by_terms(term_list.span());
        return *this;
    }
    db_query_builder&& add_order_by(argument_list<db_order_term> term_list) && RUVIA_LIFETIMEBOUND {
        return std::move(add_order_by(term_list.span()));
    }
    db_query_builder& distinct(db_set_quantifier quantifier = db_set_quantifier::distinct) & RUVIA_LIFETIMEBOUND {
        core_.distinct(quantifier);
        return *this;
    }
    db_query_builder&& distinct(db_set_quantifier quantifier = db_set_quantifier::distinct) && RUVIA_LIFETIMEBOUND {
        return std::move(distinct(quantifier));
    }
    db_query_builder& where(const db_predicate& predicate) & RUVIA_LIFETIMEBOUND {
        core_.where(predicate);
        return *this;
    }
    db_query_builder&& where(const db_predicate& predicate) && RUVIA_LIFETIMEBOUND {
        return std::move(where(predicate));
    }
    db_query_builder& and_where(const db_predicate& predicate) & RUVIA_LIFETIMEBOUND {
        core_.and_where(predicate);
        return *this;
    }
    db_query_builder&& and_where(const db_predicate& predicate) && RUVIA_LIFETIMEBOUND {
        return std::move(and_where(predicate));
    }
    db_query_builder& or_where(const db_predicate& predicate) & RUVIA_LIFETIMEBOUND {
        core_.or_where(predicate);
        return *this;
    }
    db_query_builder&& or_where(const db_predicate& predicate) && RUVIA_LIFETIMEBOUND {
        return std::move(or_where(predicate));
    }
    db_query_builder& clear_where() & RUVIA_LIFETIMEBOUND {
        core_.clear_where();
        return *this;
    }
    db_query_builder&& clear_where() && RUVIA_LIFETIMEBOUND {
        return std::move(clear_where());
    }
    db_query_builder& clear_order() & RUVIA_LIFETIMEBOUND {
        core_.clear_order();
        return *this;
    }
    db_query_builder&& clear_order() && RUVIA_LIFETIMEBOUND {
        return std::move(clear_order());
    }
    db_query_builder& offset(std::optional<query_row_count> count) & RUVIA_LIFETIMEBOUND {
        core_.offset(count);
        return *this;
    }
    db_query_builder&& offset(std::optional<query_row_count> count) && RUVIA_LIFETIMEBOUND {
        return std::move(offset(count));
    }
    db_query_builder& limit(std::optional<query_row_count> count) & RUVIA_LIFETIMEBOUND {
        core_.limit(count);
        return *this;
    }
    db_query_builder&& limit(std::optional<query_row_count> count) && RUVIA_LIFETIMEBOUND {
        return std::move(limit(count));
    }
    db_query_builder& with_deleted(db_soft_delete_filter filter = db_soft_delete_filter::include_deleted) & noexcept RUVIA_LIFETIMEBOUND {
        core_.with_deleted(filter);
        return *this;
    }
    db_query_builder&& with_deleted(db_soft_delete_filter filter = db_soft_delete_filter::include_deleted) && noexcept RUVIA_LIFETIMEBOUND {
        return std::move(with_deleted(filter));
    }
    db_query_builder& left_join_and_select(std::string_view relation, std::string_view alias, const db_predicate& condition = {}) & RUVIA_LIFETIMEBOUND {
        return join_and_select(relation, alias, db_join_type::left, core_.import_predicate(condition));
    }
    db_query_builder&& left_join_and_select(std::string_view relation, std::string_view alias, const db_predicate& condition = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(left_join_and_select(relation, alias, condition));
    }
    db_query_builder& inner_join_and_select(std::string_view relation, std::string_view alias, const db_predicate& condition = {}) & RUVIA_LIFETIMEBOUND {
        return join_and_select(relation, alias, db_join_type::inner, core_.import_predicate(condition));
    }
    db_query_builder&& inner_join_and_select(std::string_view relation, std::string_view alias, const db_predicate& condition = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(inner_join_and_select(relation, alias, condition));
    }
    db_query_builder& cache(const db_cache_options& options = {}) & RUVIA_LIFETIMEBOUND {
        core_.cache(options);
        return *this;
    }
    db_query_builder&& cache(const db_cache_options& options = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(cache(options));
    }
    db_query_builder& lock(const db_lock_options& options) & RUVIA_LIFETIMEBOUND {
        core_.lock(options);
        return *this;
    }
    db_query_builder&& lock(const db_lock_options& options) && RUVIA_LIFETIMEBOUND {
        return std::move(lock(options));
    }
    db_query_builder& clear_lock() & RUVIA_LIFETIMEBOUND {
        core_.clear_lock();
        return *this;
    }
    db_query_builder&& clear_lock() && RUVIA_LIFETIMEBOUND {
        return std::move(clear_lock());
    }

    template <typename output_type = entity_type>
    [[nodiscard]] task<entity_rows<output_type>> get_many() const {
        auto mapper = projection_mapper<output_type>();
        std::optional<db_query> active_query;
        const auto& target_query = core_.target(active_query);
        if constexpr (std::same_as<output_type, entity_type>) {
            if (core_.hydrates()) {
                using result_type = entity_rows<entity_type>;
                auto prepared = core_.prepare_relation_query(target_query);
                auto source = core_.runner().start_query_task(prepared ? *prepared : target_query);
                return attach_read(core_.hydrates_joins()
                        ? detail::map_db_query<result_type>(std::move(source), detail::db_map_related_entities<entity_type>{core_.relations()->clone()})
                        : detail::map_db_query<result_type>(std::move(source), std::move(mapper)));
            }
        }
        return core_.runner().template query_mapped<entity_rows<output_type>>(target_query, std::move(mapper));
    }
    template <typename output_type = entity_type>
    [[nodiscard]] task<std::optional<output_type>> get_first() const {
        auto mapper = projection_mapper<output_type>();
        auto query = core_.single_row_query();
        if constexpr (std::same_as<output_type, entity_type>) {
            if (core_.hydrates()) {
                using result_type = std::optional<entity_type>;
                auto prepared = core_.prepare_relation_query(query);
                auto source = core_.runner().start_query_task(prepared ? *prepared : query);
                return attach_read(core_.hydrates_joins()
                        ? detail::map_db_query<result_type>(std::move(source), detail::db_map_first_related_entity<entity_type>{core_.relations()->clone()})
                        : detail::map_db_query<result_type>(std::move(source), detail::db_map_first_projection<entity_type>{std::move(mapper)}));
            }
        }
        return core_.runner().template query_mapped<std::optional<output_type>>(query, detail::db_map_first_projection<output_type>{std::move(mapper)});
    }
    [[nodiscard]] task<db_rows> get_raw_many() const {
        return core_.get_raw_many();
    }
    template <typename output_type = entity_type>
    [[nodiscard]] task<std::pair<entity_rows<output_type>, db_rows>> get_raw_and_entities() const {
        std::optional<db_query> active_query;
        const auto& target_query = core_.target(active_query);
        using result_type = std::pair<entity_rows<output_type>, db_rows>;
        if constexpr (std::same_as<output_type, entity_type>) {
            if (core_.hydrates()) {
                using joined = detail::db_map_related_entities<entity_type>;
                using flat = detail::db_map_projection<entity_type>;
                auto mapper = projection_mapper<entity_type>(true);
                auto prepared = core_.prepare_relation_query(target_query);
                auto source = core_.runner().start_query_task(prepared ? *prepared : target_query);
                return attach_read(core_.hydrates_joins()
                        ? detail::map_db_query<result_type>(std::move(source), detail::db_map_raw_and_entities<entity_type, joined>{{core_.relations()->clone()}})
                        : detail::map_db_query<result_type>(std::move(source), detail::db_map_raw_and_entities<entity_type, flat>{std::move(mapper)}));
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
        return core_.runner().template query_mapped<std::optional<scalar_type>>(query, detail::db_map_scalar<scalar_type>{});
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
    template <typename output_type = entity_type>
    [[nodiscard]] task<std::pair<entity_rows<output_type>, std::uint64_t>> get_many_and_count() const {
        core_.require_countable_query();
        auto mapper = projection_mapper<output_type>();
        std::optional<db_query> active_query;
        const auto& target_query = core_.target(active_query);
        auto count = core_.count_query();
        if constexpr (std::same_as<output_type, entity_type>) {
            if (core_.hydrates()) {
                using result_type = entity_rows<entity_type>;
                auto prepared = core_.prepare_relation_query(target_query);
                auto source = core_.runner().start_query_and_count_task(prepared ? *prepared : target_query, count);
                return attach_read(core_.hydrates_joins()
                        ? detail::map_db_query_and_count<result_type>(std::move(source), detail::db_map_related_entities<entity_type>{core_.relations()->clone()})
                        : detail::map_db_query_and_count<result_type>(std::move(source), std::move(mapper)));
            }
        }
        return core_.runner().template query_mapped_and_count<entity_rows<output_type>>(target_query, count, std::move(mapper));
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

    db_query_builder(const db_statement_runner& runner, std::string_view alias) :
        core_(detail::db_entity_meta<entity_type>, runner, alias) {}

    // Only the outermost task is attached. Its cold frame owns the prepared
    // statement (including a transaction borrow), mapping and relation plan.
    template <typename result_type>
    [[nodiscard]] task<result_type> attach_read(task<result_type> mapped) const {
        if (!core_.preloads().empty()) {
            return core_.runner().capability_scope().attach(run_with_preload(core_.runner(), std::move(mapped), core_.preloads(), core_.soft_delete_filter()));
        }
        return core_.runner().capability_scope().attach(std::move(mapped));
    }
    template <typename result_type>
    [[nodiscard]] static task<result_type> run_with_preload(db_statement_runner runner, task<result_type> mapped, std::vector<detail::db_preload_node> preloads, db_soft_delete_filter filter) {
        auto result = co_await std::move(mapped);
        std::span<entity_type> roots;
        if constexpr (std::same_as<result_type, std::optional<entity_type>>) {
            if (result) {
                roots = {std::addressof(*result), 1};
            }
        } else if constexpr (std::same_as<result_type, entity_rows<entity_type>>) {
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

    db_write_query_builder& where(const db_predicate& predicate) & RUVIA_LIFETIMEBOUND {
        core_.where(predicate);
        return *this;
    }
    db_write_query_builder&& where(const db_predicate& predicate) && RUVIA_LIFETIMEBOUND {
        return std::move(where(predicate));
    }
    db_write_query_builder& and_where(const db_predicate& predicate) & RUVIA_LIFETIMEBOUND {
        core_.and_where(predicate);
        return *this;
    }
    db_write_query_builder&& and_where(const db_predicate& predicate) && RUVIA_LIFETIMEBOUND {
        return std::move(and_where(predicate));
    }
    db_write_query_builder& or_where(const db_predicate& predicate) & RUVIA_LIFETIMEBOUND {
        core_.or_where(predicate);
        return *this;
    }
    db_write_query_builder&& or_where(const db_predicate& predicate) && RUVIA_LIFETIMEBOUND {
        return std::move(or_where(predicate));
    }
    template <typename assignment_type>
        requires std::same_as<std::remove_cvref_t<assignment_type>, db_assignment>
    db_write_query_builder& set(assignment_type&& assignment) & RUVIA_LIFETIMEBOUND {
        core_.set_assignment(assignment);
        return *this;
    }
    template <typename assignment_type>
        requires std::same_as<std::remove_cvref_t<assignment_type>, db_assignment>
    db_write_query_builder&& set(assignment_type&& assignment) && RUVIA_LIFETIMEBOUND {
        return std::move(set(assignment));
    }
    db_write_query_builder& set(argument_list<db_assignment> assignment_list) & RUVIA_LIFETIMEBOUND {
        core_.set_assignments(assignment_list.span());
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
                    staged[count++] = {c_type::name.view(), db_expr(detail::entity_column_value<entity_type, c_type>(core_.raw_query(), changes), {}, db_qualifier_binding::explicit_alias)};
                }
            }
        });
        core_.apply_dirty_assignments(std::span<const db_assignment>(staged.data(), count));
        return *this;
    }
    db_write_query_builder&& set(const entity_type& changes) && RUVIA_LIFETIMEBOUND {
        return std::move(set(changes));
    }
    template <typename joined_type>
    db_write_query_builder& join(db_join_type type, std::string_view alias, const db_predicate& on = {}) & RUVIA_LIFETIMEBOUND {
        static_assert(db_entity<joined_type>, "SQL joins require a DB entity");
        core_.join_table(type, joined_type::table_name(), alias, on);
        return *this;
    }
    template <typename joined_type>
    db_write_query_builder&& join(db_join_type type, std::string_view alias, const db_predicate& on = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(join<joined_type>(type, alias, on));
    }
    template <typename source>
    db_write_query_builder& join(db_join_type type, const db_query_builder<source>& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {}) & RUVIA_LIFETIMEBOUND {
        core_.join_builder(type, source_value.core_, alias, on, options);
        return *this;
    }
    template <typename source>
    db_write_query_builder&& join(db_join_type type, const db_query_builder<source>& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(join(type, source_value, alias, on, options));
    }
    db_write_query_builder& join(db_join_type type, const db_query& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {}) & RUVIA_LIFETIMEBOUND {
        core_.join_query(type, source_value, alias, on, options);
        return *this;
    }
    db_write_query_builder&& join(db_join_type type, const db_query& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(join(type, source_value, alias, on, options));
    }
    db_write_query_builder& join_cte(db_join_type type, std::string_view name, std::string_view alias, const db_predicate& on = {}) & RUVIA_LIFETIMEBOUND {
        core_.join_cte(type, name, alias, on);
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
    template <typename source>
    db_write_query_builder& insert_from(argument_list<std::string_view> column_list, const db_query_builder<source>& source_value) & RUVIA_LIFETIMEBOUND {
        core_.insert_from_builder(column_list.span(), source_value.core_);
        return *this;
    }
    template <typename source>
    db_write_query_builder&& insert_from(argument_list<std::string_view> column_list, const db_query_builder<source>& source_value) && RUVIA_LIFETIMEBOUND {
        return std::move(insert_from(column_list.span(), source_value));
    }
    db_write_query_builder& insert_from(argument_list<std::string_view> column_list, const db_query& source_value) & RUVIA_LIFETIMEBOUND {
        core_.insert_from_query(column_list.span(), source_value);
        return *this;
    }
    db_write_query_builder&& insert_from(argument_list<std::string_view> column_list, const db_query& source_value) && RUVIA_LIFETIMEBOUND {
        return std::move(insert_from(column_list.span(), source_value));
    }
    db_write_query_builder& on_conflict(const db_conflict_options& options) & RUVIA_LIFETIMEBOUND {
        core_.on_conflict(options);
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
        core_.with_query(name, source_value, options);
        return *this;
    }
    db_write_query_builder&& with(std::string_view name, const db_query& source_value, const db_cte_options& options = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(with(name, source_value, options));
    }
    db_write_query_builder& with(std::string_view name, const db_values_builder& values) & RUVIA_LIFETIMEBOUND {
        core_.with_values(name, values);
        return *this;
    }
    db_write_query_builder&& with(std::string_view name, const db_values_builder& values) && RUVIA_LIFETIMEBOUND {
        return std::move(with(name, values));
    }
    db_write_query_builder& returning(argument_list<db_selection> field_list = {}) & RUVIA_LIFETIMEBOUND {
        core_.returning(field_list.span());
        return *this;
    }
    db_write_query_builder&& returning(argument_list<db_selection> field_list = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(returning(field_list.span()));
    }
    [[nodiscard]] task<db_exec_result> execute() const {
        return core_.execute();
    }
    template <typename output_type = entity_type>
    [[nodiscard]] task<entity_rows<output_type>> get_many() const {
        core_.require_returning("get_many requires RETURNING", !std::same_as<output_type, entity_type>);
        return core_.runner().template query_mapped<entity_rows<output_type>>(core_.raw_query(), detail::db_map_projection<output_type>(core_.selected().columns_, false, core_.selected().wildcard_));
    }
    template <typename output_type = entity_type>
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
    static constexpr std::size_t column_capacity = std::tuple_size_v<typename entity_type::columns_type>;
    friend class db_repository<entity_type>;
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
        return db_write_query_builder<entity_type>(detail::db_write_builder_core::make_update(detail::db_entity_meta<entity_type>, runner_, alias));
    }
    [[nodiscard]] db_write_query_builder<entity_type> delete_builder(std::string_view alias = {}) const {
        return db_write_query_builder<entity_type>(detail::db_write_builder_core::make_delete(detail::db_entity_meta<entity_type>, runner_, alias));
    }
    [[nodiscard]] db_write_query_builder<entity_type> insert_builder(std::string_view alias = {}) const {
        return db_write_query_builder<entity_type>(detail::db_write_builder_core::make_insert(detail::db_entity_meta<entity_type>, runner_, alias));
    }
    [[nodiscard]] db_write_query_builder<entity_type> insert_builder(const entity_type& entity, std::string_view alias = {}) const {
        return insert_builder(std::span<const entity_type>(&entity, 1), alias);
    }
    [[nodiscard]] db_write_query_builder<entity_type> insert_builder(std::span<const entity_type> entities, std::string_view alias = {}) const {
        auto inserted = insert_query(entities, alias);
        return db_write_query_builder<entity_type>(detail::db_write_builder_core(detail::db_entity_meta<entity_type>, runner_, std::move(inserted.query_), true, alias, inserted.columns()));
    }
    [[nodiscard]] task<entity_rows<entity_type>> find(const db_find_options& options = {}) const {
        return find_builder(options).get_many();
    }
    template <fixed_string... relations>
        requires(sizeof...(relations) > 0)
    [[nodiscard]] task<entity_rows<entity_type>> find(const db_find_options& options = {}) const {
        return find_builder(options).template with<relations...>().get_many();
    }
    [[nodiscard]] task<std::optional<entity_type>> find_first(const db_find_options& options = {}) const {
        return find_builder(options).get_first();
    }
    template <fixed_string... relations>
        requires(sizeof...(relations) > 0)
    [[nodiscard]] task<std::optional<entity_type>> find_first(const db_find_options& options = {}) const {
        return find_builder(options).template with<relations...>().get_first();
    }
    [[nodiscard]] task<std::pair<entity_rows<entity_type>, std::uint64_t>> find_and_count(const db_find_options& options = {}) const {
        return find_builder(options).get_many_and_count();
    }
    template <fixed_string... relations>
        requires(sizeof...(relations) > 0)
    [[nodiscard]] task<std::pair<entity_rows<entity_type>, std::uint64_t>> find_and_count(const db_find_options& options = {}) const {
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
        detail::stamp_lifecycle_columns(query, detail::db_entity_meta<entity_type>, entity_type::table_name());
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
        builder.core_.apply_find_options(options);
        for (const auto& path : options.relations_) {
            detail::add_preload_path_into<entity_type>(builder.core_.preloads(), path, 0);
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
