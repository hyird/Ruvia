#include "ruvia/db_query.h"

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "sql/query/db_query_internal.h"

namespace ruvia::detail {
namespace {

// Switching a query to INSERT, UPDATE or DELETE keeps only its WHERE and WITH
// clauses: a retained FROM would turn into UPDATE FROM / DELETE USING and
// silently widen the target, and the other clauses mean nothing there.
void require_statement_kind_change(const db_query_storage& s, db_query_kind next) {
    if (s.kind_ == next) {
        return;
    }
    if (s.source_ || !s.joins_.empty() || !s.projections_.empty() || !s.rows_.empty() || !s.assignments_.empty() || s.insert_query_ != no_db_node || s.conflict_ || !s.groups_.empty() || s.having_ != no_db_node || !s.order_by_.empty() || s.limit_ || s.offset_ || s.lock_ || !s.set_operations_.empty() || s.distinct_ || !s.distinct_on_.empty()) {
        throw std::invalid_argument("statement kind change requires a query without FROM/JOIN/SELECT/VALUES clauses");
    }
}

void set_source_options(db_query_source& source_value, const db_source_spec& options) {
    source_value.lateral_ = options.lateral_;
    source_value.ordinality_ = options.with_ordinality_;
    if (!options.typed_columns_.empty()) {
        source_value.columns_.reserve(options.typed_columns_.size());
        for (const auto& column : options.typed_columns_) {
            require_name(column.name_);
            source_value.columns_.emplace_back(column);
        }
    } else {
        source_value.columns_.reserve(options.column_names_.size());
        for (const auto& column : options.column_names_) {
            require_name(column);
            source_value.columns_.emplace_back(column.view());
        }
    }
}

template <class column_type, class acquire_query>
void append_cte(db_query_storage& s, std::string_view name, bool recursive, db_cte_materialization materialization, std::span<const column_type> columns, acquire_query&& acquire) {
    require_unqualified_name(name);
    if (std::ranges::any_of(s.ctes_, [&](const auto& existing) {
        return existing.name_ == name;
    })) {
        throw std::invalid_argument("duplicate CTE name");
    }
    for (const auto& column : columns) {
        require_name(std::string_view(column));
    }
    db_stored_cte cte(name, s.queries_.size(), recursive, materialization, columns);
    reserve_db_append(s.queries_, 1);
    reserve_db_append(s.ctes_, 1);

    // A self-reference must be cloned before either append becomes visible.
    auto query = std::forward<acquire_query>(acquire)();
    // Both slots are reserved and both moves are nonthrowing.
    s.queries_.push_back(std::move(query));
    s.ctes_.push_back(std::move(cte));
}

}  // namespace

std::span<const std::size_t> db_stored_rows::row(std::size_t index) const {
    if (index >= first_mismatch_) {
        throw std::invalid_argument("VALUES rows have different widths");
    }
    return nodes().subspan(index * width_, width_);
}

void db_stored_rows::require_append_count(std::size_t count) const {
    if (count > nodes_.max_size() - count_) {
        throw std::length_error("INSERT has too many rows");
    }
}

void db_stored_rows::append(std::vector<std::size_t> nodes, std::size_t count) {
    const auto width = nodes.size() / count;
    if (empty()) {
        nodes_ = std::move(nodes);
        width_ = width;
    } else {
        nodes_.insert(nodes_.end(), nodes.begin(), nodes.end());
        if (width != width_ && first_mismatch_ == no_db_node) {
            first_mismatch_ = count_;
        }
    }
    count_ += count;
}

std::span<std::size_t> db_stored_rows::append_filled(extension batch) {
    const auto& [count, width, fill] = batch;
    if (width > nodes_.max_size() / (count_ + count)) {
        throw std::length_error("INSERT has too many values");
    }
    // Grow once, then widen old rows from the back so the source of each
    // move remains intact. Only node indices move, never the expressions.
    nodes_.resize((count_ + count) * width, fill);
    std::span<std::size_t> cells(nodes_);
    if (width > width_) {
        for (auto end = count_; end != 0; --end) {
            auto row = cells.subspan((end - 1) * width, width);
            if (end > 1 && width_ != 0) {
                std::ranges::copy_backward(cells.subspan((end - 1) * width_, width_), row.first(width_).end());
            }
            std::ranges::fill(row.subspan(width_), fill);
        }
        width_ = width;
    }
    count_ += count;
    return cells.last(count * width);
}

}  // namespace ruvia::detail

namespace ruvia {

using detail::db_node_kind;
using detail::db_query_kind;
using detail::db_source_kind;
using detail::no_db_node;

db_query::db_query() :
    storage_(std::make_unique<detail::db_query_storage>()) {}
db_query::db_query(storage_owner_type storage) noexcept :
    storage_(std::move(storage)) {}
db_query::db_query(db_query&&) noexcept = default;
db_query& db_query::operator=(db_query&&) noexcept = default;
db_query::~db_query() = default;

detail::db_query_storage& db_query::storage() {
    if (!storage_) {
        throw std::logic_error("database query was moved from");
    }
    return *storage_;
}
const detail::db_query_storage& db_query::storage() const {
    if (!storage_) {
        throw std::logic_error("database query was moved from");
    }
    return *storage_;
}
bool db_query::do_returns_rows() const {
    return storage().returns_rows();
}
void db_query::require_select_query() const {
    if (has_writes()) {
        throw std::invalid_argument("subqueries require SELECT or VALUES; use a CTE for DML RETURNING");
    }
}
bool db_query::do_has_writes() const {
    const auto& s = storage();
    // Every source/expression subquery passes require_select_query(). Only
    // active CTEs and set operands can carry writes; queries_ also owns retired
    // sources and incomplete appends, which must not classify the current SQL.
    return (s.kind_ != db_query_kind::select && s.kind_ != db_query_kind::values) ||
        std::ranges::any_of(s.ctes_,
            [&](const auto& cte) {
        return s.queries_.at(cte.query_).has_writes();
    }) ||
        std::ranges::any_of(s.set_operations_, [&](const auto& operand) {
        return s.queries_.at(operand.query_).has_writes();
    });
}
bool db_query::do_has_where() const {
    return storage().predicate_ != no_db_node;
}
bool db_query::do_has_grouping() const {
    return !storage().groups_.empty() || storage().having_ != no_db_node;
}
std::size_t db_query::require_expression(db_expression expression) const {
    if (expression.owner_ != storage_.get() || expression.node_ >= storage().nodes_.size()) {
        throw std::invalid_argument("database expression belongs to another query; import it first");
    }
    return expression.node_;
}

db_query::storage_owner_type db_query::copy_storage(const detail::db_query_storage& source) {
    return std::make_unique<detail::db_query_storage>(source);
}
db_query db_query::clone() const {
    return db_query(copy_storage(storage()));
}
db_query db_query::snapshot(const detail::db_query_snapshot_options& options) const {
    return db_query(std::make_unique<detail::db_query_storage>(storage(), options));
}

detail::db_query_node db_query::make_node(db_node_kind kind, std::span<const db_expression> args) {
    return detail::expression_nodes(storage()).arguments(kind, args, [&](db_expression arg) {
        return require_expression(arg);
    });
}
db_expression db_query::push_node(detail::db_query_node&& node_value) {
    auto& s = storage();
    return db_expression(&s, detail::expression_nodes::push(s.nodes_, node_value));
}

db_expression db_query::column(std::string_view name, std::string_view table_value) {
    return push_node(detail::expression_nodes(storage()).named(db_node_kind::column, name, table_value));
}
db_expression db_query::star(std::string_view table_value) {
    return push_node(detail::expression_nodes(storage()).named(db_node_kind::star, {}, table_value));
}
db_expression db_query::value(const db_value& value) {
    return push_node(detail::expression_nodes(storage()).value(db_value(value)));
}
db_expression db_query::null_value() {
    return value(db_value(nullptr));
}
db_expression db_query::excluded(std::string_view column) {
    return push_node(detail::expression_nodes(storage()).named(db_node_kind::excluded, column));
}
db_expression db_query::default_value() {
    return push_node(make_node(db_node_kind::default_));
}
db_expression db_query::call(std::string_view function, std::span<const db_expression> args) {
    return push_node(detail::expression_nodes(storage()).call(db_node_kind::function, function, args, [&](db_expression arg) {
        return require_expression(arg);
    }));
}
db_expression db_query::binary(db_expression lhs, detail::db_binary_op op, db_expression rhs) {
    const auto left = require_expression(lhs);
    const auto right = require_expression(rhs);
    return push_node(detail::expression_nodes(storage()).binary(left, op, right));
}
db_expression db_query::unary(db_unary_operator op, db_expression value) {
    return push_node(detail::expression_nodes::unary(op, require_expression(value)));
}
db_expression db_query::alias(db_expression value, std::string_view name) {
    detail::require_name(name);
    const auto target_node = require_expression(value);
    auto& s = storage();
    auto node_value = make_node(db_node_kind::alias);
    node_value.set_left_node(target_node);
    node_value.text_ = detail::push_arena_text(s, name);
    return push_node(std::move(node_value));
}
db_query db_query::adopt(db_query&& query) const {
    if (&query == this) {
        return query.clone();
    }
    return std::move(query);
}
db_expression db_query::add_subquery(db_node_kind kind, db_query&& query) {
    query.require_select_query();
    auto& s = storage();
    auto node_value = detail::expression_nodes::subquery(kind, s.queries_.size());
    (void)detail::to_db_u32(s.nodes_.size());
    detail::reserve_db_append(s.nodes_, 1);
    detail::reserve_db_append(s.queries_, 1);
    s.queries_.push_back(adopt(std::move(query)));
    return push_node(std::move(node_value));
}
db_expression db_query::subquery(const db_query& query) {
    return subquery(query.clone());
}
db_expression db_query::subquery(db_query&& query) {
    return add_subquery(db_node_kind::subquery, std::move(query));
}
db_expression db_query::exists(const db_query& query) {
    return exists(query.clone());
}
db_expression db_query::exists(db_query&& query) {
    return add_subquery(db_node_kind::exists, std::move(query));
}
db_expression db_query::aggregate(std::string_view function, std::span<const db_expression> args, bool distinct, std::span<const db_order_term> order) {
    return push_node(detail::expression_nodes(storage()).aggregate(function, args, distinct, order, [&](const auto& arg) {
        if constexpr (std::same_as<std::remove_cvref_t<decltype(arg)>, db_expression>) {
            return require_expression(arg);
        } else {
            return require_expression(arg.expression(*this));
        }
    }));
}
db_expression db_query::import_expression(db_expression expression, std::string_view source_qualifier, std::string_view target_qualifier) {
    if (expression.empty() || expression.node_ >= expression.owner_->nodes_.size()) {
        throw std::invalid_argument("cannot import an empty database expression");
    }
    auto& target = storage();
    if (source_qualifier.empty() != target_qualifier.empty()) {
        throw std::invalid_argument("expression qualifier mapping requires both source and target");
    }
    if (!source_qualifier.empty()) {
        detail::require_name(source_qualifier, true);
        detail::require_name(target_qualifier, true);
    }
    if (expression.owner_ == &target && source_qualifier.empty()) {
        return expression;
    }
    detail::qualified_expression_importer importer{*expression.owner_, target, source_qualifier, target_qualifier};
    return db_expression(&target, importer.import(expression.node_));
}

std::size_t db_query::bind(const db_expr& expression) {
    if (expression.empty()) {
        throw std::invalid_argument("empty database expression");
    }
    return require_expression(expression.owned().import_into(*this));
}
std::size_t db_query::bind_projection(const db_selection& projection) {
    if (!projection.has_expression()) {
        return column(projection.column_).node_;
    }
    const auto expression = bind(projection.expression_);
    if (projection.column_.empty()) {
        return expression;
    }
    return alias(db_expression(storage_.get(), expression), projection.column_).node_;
}
std::vector<std::size_t> db_query::bind_projections(std::span<const db_selection> projections) {
    std::vector<std::size_t> nodes;
    nodes.reserve(projections.size());
    for (const auto& projection : projections) {
        nodes.push_back(bind_projection(projection));
    }
    return nodes;
}
std::vector<std::size_t> db_query::bind_all(std::span<const db_expr> expressions) {
    // Only an empty tree rules out expressions reusing this query's nodes.
    // Each input then contributes at least one node, even for a single bulk INSERT.
    if (auto& tree = storage().nodes_; tree.empty()) {
        tree.reserve(expressions.size());
    }
    std::vector<std::size_t> nodes;
    nodes.reserve(expressions.size());
    for (const auto& expression : expressions) {
        nodes.push_back(bind(expression));
    }
    return nodes;
}
db_query& db_query::combine_clause_predicate(std::size_t& clause, detail::db_binary_op op, const db_expr& predicate) {
    const auto term = bind(predicate);
    clause = clause == no_db_node ? term : binary(db_expression(storage_.get(), clause), op, db_expression(storage_.get(), term)).node_;
    return *this;
}
void db_query::do_select(std::span<const db_selection> projections) {
    auto nodes = bind_projections(projections);
    storage().projections_ = std::move(nodes);
}
void db_query::do_add_select(const db_selection& projection) {
    const auto index = bind_projection(projection);
    storage().projections_.push_back(index);
}
void db_query::do_from(std::string_view table_value, std::string_view alias) {
    detail::require_name(table_value, true);
    if (!alias.empty()) {
        detail::require_unqualified_name(alias);
    }
    auto& s = storage();
    detail::db_query_source source_value;
    source_value.name_ = table_value;
    source_value.alias_ = alias;
    s.source_ = std::move(source_value);
}
void db_query::do_from(const db_query& query, std::string_view alias, const detail::db_source_spec& options) {
    do_from(query.clone(), alias, options);
}
void db_query::do_from(db_query&& query, std::string_view alias, const detail::db_source_spec& options) {
    detail::require_unqualified_name(alias);
    query.require_select_query();
    auto& s = storage();
    detail::db_query_source source_value;
    source_value.kind_ = db_source_kind::query;
    source_value.alias_ = alias;
    source_value.query_ = s.queries_.size();
    detail::set_source_options(source_value, options);
    detail::reserve_db_append(s.queries_, 1);
    s.queries_.push_back(adopt(std::move(query)));
    s.source_.emplace(std::move(source_value));
}
void db_query::do_from_function(const db_expr& function, std::string_view alias, const detail::db_source_spec& options) {
    detail::require_unqualified_name(alias);
    const auto index = bind(function);
    auto& s = storage();
    detail::db_query_source source_value;
    source_value.kind_ = db_source_kind::function;
    source_value.expression_ = index;
    source_value.alias_ = alias;
    detail::set_source_options(source_value, options);
    s.source_ = std::move(source_value);
}
void db_query::do_clear_source() {
    storage().source_.reset();
}
void db_query::do_join(detail::db_join_kind type, std::string_view table_value, const db_expr& on, std::string_view alias, std::span<const std::string_view> using_columns) {
    detail::require_name(table_value, true);
    if (!alias.empty()) {
        detail::require_unqualified_name(alias);
    }
    const auto predicate = on.empty() ? no_db_node : bind(on);
    auto& s = storage();
    detail::db_query_source source_value;
    source_value.name_ = table_value;
    source_value.alias_ = alias;
    detail::db_stored_join join(type, std::move(source_value), predicate);
    join.using_columns_.reserve(using_columns.size());
    for (const auto name : using_columns) {
        detail::require_name(name);
        join.using_columns_.emplace_back(name);
    }
    s.joins_.push_back(std::move(join));
}
void db_query::do_join(detail::db_join_kind type, const db_query& query, const db_expr& on, std::string_view alias, const detail::db_source_spec& options) {
    do_join(type, query.clone(), on, alias, options);
}
void db_query::do_join(detail::db_join_kind type, db_query&& query, const db_expr& on, std::string_view alias, const detail::db_source_spec& options) {
    detail::require_unqualified_name(alias);
    const auto predicate = on.empty() ? no_db_node : bind(on);
    query.require_select_query();
    auto& s = storage();
    detail::db_query_source source_value;
    source_value.kind_ = db_source_kind::query;
    source_value.query_ = s.queries_.size();
    source_value.alias_ = alias;
    detail::set_source_options(source_value, options);
    detail::db_stored_join join_value(type, std::move(source_value), predicate);
    detail::reserve_db_append(s.queries_, 1);
    detail::reserve_db_append(s.joins_, 1);
    s.queries_.push_back(adopt(std::move(query)));
    s.joins_.push_back(std::move(join_value));
}
void db_query::do_join_function(detail::db_join_kind type, const db_expr& function, const db_expr& on, std::string_view alias, const detail::db_source_spec& options) {
    detail::require_unqualified_name(alias);
    const auto function_id = bind(function);
    const auto predicate = on.empty() ? no_db_node : bind(on);
    auto& s = storage();
    detail::db_query_source source_value;
    source_value.kind_ = db_source_kind::function;
    source_value.expression_ = function_id;
    source_value.alias_ = alias;
    detail::set_source_options(source_value, options);
    s.joins_.emplace_back(type, std::move(source_value), predicate);
}
void db_query::do_where(const db_expr& predicate) {
    const auto index = bind(predicate);
    storage().predicate_ = index;
}
void db_query::do_and_where(const db_expr& predicate) {
    (void)combine_clause_predicate(storage().predicate_, detail::db_binary_op::and_, predicate);
}
void db_query::do_or_where(const db_expr& predicate) {
    (void)combine_clause_predicate(storage().predicate_, detail::db_binary_op::or_, predicate);
}
void db_query::do_clear_where() {
    storage().predicate_ = no_db_node;
}
void db_query::do_group_by(std::span<const db_expr> expressions) {
    auto nodes = bind_all(expressions);
    storage().groups_ = std::move(nodes);
}
void db_query::do_add_group_by(const db_expr& expression) {
    const auto index = bind(expression);
    storage().groups_.push_back(index);
}
void db_query::do_having(const db_expr& predicate) {
    const auto index = bind(predicate);
    storage().having_ = index;
}
void db_query::do_and_having(const db_expr& predicate) {
    (void)combine_clause_predicate(storage().having_, detail::db_binary_op::and_, predicate);
}
void db_query::do_or_having(const db_expr& predicate) {
    (void)combine_clause_predicate(storage().having_, detail::db_binary_op::or_, predicate);
}
void db_query::do_clear_having() {
    storage().having_ = no_db_node;
}
void db_query::do_order_by(const db_expr& expression, order_direction direction, db_nulls_order nulls) {
    const auto index = bind(expression);
    auto& s = storage();
    s.order_by_.reserve(1);
    s.order_by_.clear();
    s.order_by_.push_back({index, direction, nulls});
}
void db_query::do_add_order_by(const db_expr& expression, order_direction direction, db_nulls_order nulls) {
    const auto index = bind(expression);
    storage().order_by_.push_back({index, direction, nulls});
}
void db_query::do_order_by(std::span<const db_order_term> terms) {
    std::vector<detail::db_stored_order> staged;
    staged.reserve(terms.size());
    for (const auto& term : terms) {
        staged.push_back({bind(term.expression_), term.direction_, term.nulls_});
    }
    storage().order_by_ = std::move(staged);
}
void db_query::do_add_order_by(std::span<const db_order_term> terms) {
    std::vector<detail::db_stored_order> staged;
    staged.reserve(terms.size());
    for (const auto& term : terms) {
        staged.push_back({bind(term.expression_), term.direction_, term.nulls_});
    }
    auto& out = storage().order_by_;
    out.reserve(out.size() + staged.size());
    for (const auto& item : staged) {
        out.push_back(item);
    }
}
void db_query::do_clear_order() {
    storage().order_by_.clear();
}
void db_query::do_limit(std::optional<query_row_count> count) {
    storage().limit_ = count ? std::optional<std::uint64_t>(count->value()) : std::nullopt;
}
void db_query::limit_to_at_most_one() {
    auto& limit = storage().limit_;
    if (!limit || *limit > 1) {
        limit = 1;
    }
}
void db_query::do_offset(std::optional<query_row_count> count) {
    storage().offset_ = count ? std::optional<std::uint64_t>(count->value()) : std::nullopt;
}
void db_query::do_distinct(bool enabled) {
    auto& s = storage();
    s.distinct_ = enabled;
    s.distinct_on_.clear();
}
void db_query::do_distinct_on(std::span<const db_expr> expressions) {
    if (expressions.empty()) {
        throw std::invalid_argument("DISTINCT ON requires an expression");
    }
    auto nodes = bind_all(expressions);
    auto& s = storage();
    s.distinct_on_ = std::move(nodes);
    s.distinct_ = false;
}
void db_query::do_returning(std::span<const db_selection> expressions) {
    auto nodes = bind_projections(expressions);
    storage().returning_ = std::move(nodes);
}
void db_query::do_insert_into(std::string_view table_value, std::span<const std::string_view> columns, std::string_view alias) {
    detail::require_name(table_value, true);
    if (!alias.empty()) {
        detail::require_unqualified_name(alias);
    }
    for (std::size_t i = 0; i < columns.size(); ++i) {
        detail::require_name(columns[i]);
        for (std::size_t j = 0; j < i; ++j) {
            if (columns[j] == columns[i]) {
                throw std::invalid_argument("duplicate INSERT column");
            }
        }
    }
    auto& s = storage();
    detail::require_statement_kind_change(s, db_query_kind::insert);
    if (s.kind_ == db_query_kind::insert && !s.rows_.empty() && !std::ranges::equal(s.columns_, columns)) {
        throw std::invalid_argument("INSERT rows already use a different column list");
    }
    std::string target(table_value);
    std::string target_alias(alias);
    std::vector<std::string> staged_columns;
    staged_columns.reserve(columns.size());
    for (const auto column : columns) {
        staged_columns.emplace_back(column);
    }
    s.target_.swap(target);
    s.target_alias_.swap(target_alias);
    s.columns_.swap(staged_columns);
    s.kind_ = db_query_kind::insert;
}
void db_query::do_values(std::span<const db_expr> row) {
    auto& s = storage();
    if (s.kind_ != db_query_kind::select && s.kind_ != db_query_kind::values && s.kind_ != db_query_kind::insert) {
        throw std::invalid_argument("VALUES requires an INSERT or a values query");
    }
    s.rows_.require_append_count(1);
    s.rows_.append(bind_all(row), 1);
    if (s.kind_ != db_query_kind::insert) {
        s.kind_ = db_query_kind::values;
    }
}
void db_query::do_insert_rows(std::span<const std::string_view> columns, std::span<const db_expr> values, std::size_t row_count) {
    auto& s = storage();
    if (s.kind_ != db_query_kind::insert || s.insert_query_ != no_db_node) {
        throw std::invalid_argument("named INSERT rows require an INSERT without SELECT");
    }
    if (row_count == 0 || (columns.empty() ? !values.empty() : values.size() / columns.size() != row_count || values.size() % columns.size() != 0)) {
        throw std::invalid_argument("INSERT batch dimensions differ");
    }
    s.rows_.require_append_count(row_count);
    if (!s.rows_.matches(s.columns_.size())) {
        throw std::invalid_argument("existing INSERT rows do not match their named columns");
    }
    auto nodes = bind_all(values);
    detail::node_index_map positions(columns.size());
    std::vector<std::string> new_columns;
    bool ordered = true;
    for (std::size_t index = 0; index < columns.size(); ++index) {
        detail::require_name(columns[index]);
        for (std::size_t earlier = 0; earlier < index; ++earlier) {
            if (columns[earlier] == columns[index]) {
                throw std::invalid_argument("duplicate INSERT column");
            }
        }
        const auto existing = std::ranges::find(s.columns_, columns[index]);
        if (existing != s.columns_.end()) {
            positions[index] = static_cast<std::size_t>(existing - s.columns_.begin());
        } else {
            if (new_columns.empty()) {
                new_columns = s.columns_;
            }
            positions[index] = new_columns.size();
            new_columns.emplace_back(columns[index]);
        }
        ordered = ordered && positions[index] == index;
    }
    const auto width = new_columns.empty() ? s.columns_.size() : new_columns.size();
    if (width == 0 && (row_count != 1 || !s.rows_.empty())) {
        throw std::invalid_argument("bulk default-only inserts require at least one explicit column");
    }
    const bool needs_default = width > columns.size() || (!s.rows_.empty() && width > s.columns_.size());
    if (ordered && !needs_default) {
        s.rows_.append(std::move(nodes), row_count);
    } else {
        const auto default_node = needs_default ? default_value().node_ : no_db_node;
        auto rows = s.rows_.append_filled({.count_ = row_count, .width_ = width, .default_node_ = default_node});
        for (std::size_t row = 0; row < row_count; ++row) {
            for (std::size_t column = 0; column < columns.size(); ++column) {
                rows[row * width + positions[column]] = nodes[row * columns.size() + column];
            }
        }
    }
    if (!new_columns.empty()) {
        s.columns_.swap(new_columns);
    }
}
void db_query::do_insert_from(const db_query& query) {
    do_insert_from(query.clone());
}
void db_query::do_insert_from(db_query&& query) {
    if (storage().kind_ != db_query_kind::insert || !storage().rows_.empty()) {
        throw std::invalid_argument("INSERT SELECT requires an INSERT target without VALUES");
    }
    query.require_select_query();
    auto& s = storage();
    const auto index = s.queries_.size();
    detail::reserve_db_append(s.queries_, 1);
    s.queries_.push_back(adopt(std::move(query)));
    s.insert_query_ = index;
}
db_conflict_columns::db_conflict_columns(borrowed_span<borrowed_text> columns, db_predicate index_predicate) :
    columns_(columns),
    index_predicate_(std::move(index_predicate)) {
    if (columns_.empty()) {
        throw std::invalid_argument("a column conflict target requires at least one column");
    }
    for (const auto& name : columns_) {
        detail::require_name(name);
    }
}

db_conflict_constraint::db_conflict_constraint(borrowed_text name) :
    name_(name) {
    detail::require_name(name_);
}

db_updates& db_updates::excluded(borrowed_text name) & {
    entries_.push_back({name});
    return *this;
}

db_updates& db_updates::set(borrowed_text name, db_expr value) & {
    entries_.push_back({name, std::move(value)});
    return *this;
}

void detail::validate_conflict_updates(std::span<const db_updates::entry> updates) {
    for (auto it = updates.begin(); it != updates.end(); ++it) {
        require_name(it->column_);
        if (it->value_ && it->value_->empty()) {
            throw std::invalid_argument("conflict update requires a nonempty expression");
        }
        if (std::ranges::find(updates.begin(), it, it->column_, &db_updates::entry::column_) != it) {
            throw std::invalid_argument("duplicate conflict update column");
        }
    }
}

bool detail::has_excluded_update(std::span<const db_updates::entry> updates) noexcept {
    return std::ranges::any_of(updates, [](const auto& item) {
        return !item.value_;
    });
}

db_query& db_query::on_conflict(const db_conflict_options& conflict) & {
    auto& s = storage();
    if (s.kind_ != db_query_kind::insert) {
        throw std::invalid_argument("ON CONFLICT requires an INSERT");
    }
    const auto import_target = [this](const db_conflict_target& target) -> detail::db_stored_conflict_target {
        if (const auto* constraint = std::get_if<db_conflict_constraint>(&target)) {
            return std::string(constraint->name().view());
        }
        const auto& columns = std::get<db_conflict_columns>(target);
        detail::db_stored_conflict_columns owned;
        owned.columns_.reserve(columns.columns().size());
        for (const auto& name : columns.columns()) {
            owned.columns_.emplace_back(name);
        }
        if (!columns.index_predicate().empty()) {
            owned.index_predicate_ = require_expression(columns.index_predicate().expression(*this));
        }
        return owned;
    };
    if (const auto* nothing = std::get_if<db_do_nothing>(&conflict)) {
        detail::db_stored_do_nothing owned;
        if (nothing->target_) {
            owned.emplace(import_target(*nothing->target_));
        }
        s.conflict_.emplace(std::move(owned));
        return *this;
    }
    const auto import_assignments = [this](std::span<const db_updates::entry> updates) {
        detail::validate_conflict_updates(updates);
        std::vector<detail::db_stored_assignment> assignments;
        assignments.reserve(updates.size());
        for (const auto& item : updates) {
            assignments.emplace_back(item.column_.view(), item.value_ ? bind(*item.value_) : excluded(item.column_).node_);
        }
        return assignments;
    };
    if (const auto* any = std::get_if<db_any_unique_key>(&conflict)) {
        s.conflict_.emplace(import_assignments(any->updates_.view()));
        return *this;
    }
    const auto& action = std::get<db_do_update>(conflict);
    detail::db_stored_do_update owned{import_target(action.target_), import_assignments(action.update_.updates_.view())};
    auto& update_where = owned.update_where_;
    if (action.update_.skip_update_if_no_values_changed_) {
        if (owned.assignments_.empty()) {
            throw std::invalid_argument("skipping unchanged conflict rows requires update assignments");
        }
        const std::string_view qualifier = s.target_alias_.empty() ? s.target_ : s.target_alias_;
        for (const auto& assignment : owned.assignments_) {
            const auto changed = binary(column(assignment.column_, qualifier), detail::db_binary_op::is_distinct_from, db_expression(&s, assignment.expression_));
            update_where = update_where == no_db_node ? changed.node_ : binary(db_expression(&s, update_where), detail::db_binary_op::or_, changed).node_;
        }
    }
    if (!action.update_.update_where_.empty()) {
        const auto condition = require_expression(action.update_.update_where_.expression(*this));
        update_where = update_where == no_db_node ? condition : binary(db_expression(&s, update_where), detail::db_binary_op::and_, db_expression(&s, condition)).node_;
    }
    s.conflict_.emplace(std::move(owned));
    return *this;
}
void db_query::do_update(std::string_view table_value, std::string_view alias) {
    detail::require_name(table_value, true);
    if (!alias.empty()) {
        detail::require_unqualified_name(alias);
    }
    auto& s = storage();
    detail::require_statement_kind_change(s, db_query_kind::update);
    s.kind_ = db_query_kind::update;
    s.target_ = table_value;
    s.target_alias_ = alias;
}
void db_query::do_set(std::string_view column, const db_expr& value) {
    detail::require_name(column);
    const auto expression = bind(value);
    auto& s = storage();
    if (s.kind_ != db_query_kind::update) {
        throw std::invalid_argument("SET requires an UPDATE");
    }
    for (auto& existing : s.assignments_) {
        if (existing.column_ == column) {
            existing.expression_ = expression;
            return;
        }
    }
    s.assignments_.emplace_back(column, expression);
}
void db_query::do_set(const db_assignment& assignment) {
    do_set(assignment.column_, assignment.value_);
}
void db_query::do_set(std::span<const db_assignment> assignments) {
    if (assignments.size() == 1) {
        do_set(assignments.front());
        return;
    }
    auto& s = storage();
    if (s.kind_ != db_query_kind::update) {
        throw std::invalid_argument("SET requires an UPDATE");
    }
    std::vector<detail::db_stored_assignment> prepared;
    prepared.reserve(assignments.size());
    detail::node_index_map positions(assignments.size());
    const auto previous_count = s.assignments_.size();
    std::size_t added = 0;
    for (const auto& assignment : assignments) {
        const auto column = assignment.column_.view();
        detail::require_name(column);
        const auto expression = bind(assignment.value_);
        const auto previous = std::ranges::find(prepared, column, &detail::db_stored_assignment::column_);
        if (previous != prepared.end()) {
            previous->expression_ = expression;
            continue;
        }
        const auto existing = std::ranges::find(s.assignments_, column, &detail::db_stored_assignment::column_);
        if (existing != s.assignments_.end()) {
            positions[prepared.size()] = static_cast<std::size_t>(existing - s.assignments_.begin());
        } else {
            if (added == s.assignments_.max_size() - previous_count) {
                throw std::length_error("UPDATE has too many assignments");
            }
            positions[prepared.size()] = previous_count + added++;
        }
        prepared.emplace_back(column, expression);
    }
    s.assignments_.reserve(previous_count + added);
    for (std::size_t index = 0; index < prepared.size(); ++index) {
        if (positions[index] < previous_count) {
            s.assignments_[positions[index]].expression_ = prepared[index].expression_;
        } else {
            s.assignments_.push_back(std::move(prepared[index]));
        }
    }
}
void db_query::do_update_from(std::string_view table_value, std::string_view alias) {
    if (storage().kind_ != db_query_kind::update) {
        throw std::invalid_argument("UPDATE FROM requires an UPDATE");
    }
    do_from(table_value, alias);
}
void db_query::do_update_from(const db_query& query, std::string_view alias) {
    if (storage().kind_ != db_query_kind::update) {
        throw std::invalid_argument("UPDATE FROM requires an UPDATE");
    }
    do_from(query, alias, {});
}
void db_query::do_delete_from(std::string_view table_value, std::string_view alias) {
    detail::require_name(table_value, true);
    if (!alias.empty()) {
        detail::require_unqualified_name(alias);
    }
    auto& s = storage();
    detail::require_statement_kind_change(s, db_query_kind::delete_);
    s.kind_ = db_query_kind::delete_;
    s.target_ = table_value;
    s.target_alias_ = alias;
}
void db_query::do_delete_using(std::string_view table_value, std::string_view alias) {
    if (storage().kind_ != db_query_kind::delete_) {
        throw std::invalid_argument("DELETE USING requires a DELETE");
    }
    do_from(table_value, alias);
}
void db_query::do_delete_using(const db_query& query, std::string_view alias) {
    if (storage().kind_ != db_query_kind::delete_) {
        throw std::invalid_argument("DELETE USING requires a DELETE");
    }
    do_from(query, alias, {});
}
void db_query::do_lock(const detail::db_lock_spec& options) {
    for (const auto& table : options.tables_) {
        detail::require_unqualified_name(table);
    }
    detail::db_stored_lock lock_value(options);
    storage().lock_.emplace(std::move(lock_value));
}
void db_query::do_clear_lock() {
    storage().lock_.reset();
}
void db_query::do_with(std::string_view name, const db_query& query, const detail::db_cte_spec& options) {
    detail::append_cte(storage(), name, options.recursive_, options.materialization_, options.columns_.view(), [&query] {
        return query.clone();
    });
}
void db_query::do_with(std::string_view name, db_query&& query, const detail::db_cte_spec& options) {
    detail::append_cte(storage(), name, options.recursive_, options.materialization_, options.columns_.view(), [this, &query] {
        return adopt(std::move(query));
    });
}
void db_query::with_columns(std::string_view name, const db_query& query, detail::db_cte_materialization materialization, std::span<const std::string> columns) {
    detail::append_cte(storage(), name, false, materialization, columns, [&query] {
        return query.clone();
    });
}
void db_query::do_combine(detail::db_set_op operation, const db_query& query) {
    do_combine(operation, query.clone());
}
void db_query::do_combine(detail::db_set_op operation, db_query&& query) {
    auto& s = storage();
    if ((s.kind_ != db_query_kind::select && s.kind_ != db_query_kind::values) || (query.storage().kind_ != db_query_kind::select && query.storage().kind_ != db_query_kind::values)) {
        throw std::invalid_argument("set operations require SELECT or VALUES queries");
    }
    const auto index = s.queries_.size();
    detail::reserve_db_append(s.queries_, 1);
    detail::reserve_db_append(s.set_operations_, 1);
    s.queries_.push_back(adopt(std::move(query)));
    s.set_operations_.push_back({operation, index});
}
db_statement& db_statement::operator=(db_statement&& other) noexcept {
    if (this != &other) {
        sql_ = std::move(other.sql_);
        params_ = std::move(other.params_);
        returns_rows_ = std::exchange(other.returns_rows_, false);
        other.sql_.clear();
        other.params_.clear();
    }
    return *this;
}

db_values_builder::db_values_builder(argument_list<std::string_view> column_list) {
    const auto columns = column_list.span();
    if (columns.empty()) {
        throw std::invalid_argument("db_values_builder requires at least one column");
    }
    columns_.reserve(columns.size());
    for (const auto column : columns) {
        columns_.emplace_back(column);
    }
}

db_values_builder& db_values_builder::row(argument_list<db_expr> values) & {
    if (values.span().size() != columns_.size()) {
        throw std::invalid_argument("db_values_builder row width differs from column count");
    }
    query_.values(values.span());
    return *this;
}

}  // namespace ruvia
