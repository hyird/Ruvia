#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "db_compiled_plan.h"
#include "db_query_storage.h"
#include "db_sql_dialect.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/db_executor.h"
#include "ruvia/db_query.h"

namespace ruvia::detail {
namespace {

void validate_query_shape(const db_query_storage& s) {
    const bool select = s.kind_ == db_query_kind::select;
    const bool values = s.kind_ == db_query_kind::values;
    const bool insert = s.kind_ == db_query_kind::insert;
    const bool update = s.kind_ == db_query_kind::update;
    if (!select && (!s.projections_.empty() || s.distinct_ || !s.distinct_on_.empty() || !s.groups_.empty() || s.having_ != no_db_node)) {
        throw std::invalid_argument("SELECT clauses cannot be attached to a non-SELECT query");
    }
    if ((select || values) && (!s.returning_.empty() || !s.target_.empty())) {
        throw std::invalid_argument("a row query cannot have a DML target or RETURNING");
    }
    if ((insert || values) && (s.source_ || !s.joins_.empty() || s.predicate_ != no_db_node)) {
        throw std::invalid_argument("INSERT/VALUES cannot have FROM/JOIN/WHERE clauses");
    }
    if (!s.source_ && !s.joins_.empty()) {
        throw std::invalid_argument("JOIN requires a FROM source");
    }
    if (!insert && (s.conflict_ || s.insert_query_ != no_db_node || !s.columns_.empty())) {
        throw std::invalid_argument("INSERT clauses on a non-INSERT query");
    }
    if (!insert && !values && !s.rows_.empty()) {
        throw std::invalid_argument("VALUES on an incompatible query");
    }
    if (!update && !s.assignments_.empty()) {
        throw std::invalid_argument("SET on a non-UPDATE query");
    }
    if (!select && !values && (!s.order_by_.empty() || s.limit_ || s.offset_ || s.lock_ || !s.set_operations_.empty())) {
        throw std::invalid_argument("ordering, pagination, locks and set operations require a row query");
    }
    if (s.lock_ && (!select || !s.set_operations_.empty() || s.distinct_ || !s.distinct_on_.empty() || !s.groups_.empty() || s.having_ != no_db_node)) {
        throw std::invalid_argument("row locks require an ungrouped SELECT without DISTINCT or set operations");
    }
}

[[nodiscard]] std::string ascii_lower_copy(std::string_view input) {
    std::string lowered(input);
    for (char& ch : lowered) {
        const auto byte = static_cast<unsigned char>(ch);
        if (byte >= 'A' && byte <= 'Z') {
            ch = static_cast<char>(byte - 'A' + 'a');
        }
    }
    return lowered;
}

void record_normalized_table(std::vector<std::string>& tables, std::string_view name) {
    if (name.empty()) {
        return;
    }
    if (const auto dot = name.rfind('.'); dot != std::string_view::npos) {
        tables.push_back(ascii_lower_copy(name));
        tables.push_back(ascii_lower_copy(name.substr(dot + 1)));
        return;
    }
    tables.push_back(ascii_lower_copy(name));
}

void dedup_sorted_tables(std::vector<std::string>& tables) {
    std::ranges::sort(tables);
    const auto [first, last] = std::ranges::unique(tables);
    tables.erase(first, last);
}

bool is_mariadb_bare_function_name(std::string_view name) noexcept {
    if (name.empty() || name.size() > 64) {
        return false;
    }
    const auto is_ascii_letter = [](char value) noexcept {
        return (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z');
    };
    if (!is_ascii_letter(name.front()) && name.front() != '_') {
        return false;
    }
    return std::ranges::all_of(name.substr(1), [&](char value) noexcept {
        return is_ascii_letter(value) || (value >= '0' && value <= '9') || value == '_' || value == '$';
    });
}

void reject_pg_syntax_function(std::string_view name) {
    struct syntax_function final {
        std::string_view name_;
        const char* error_;
    };
    static constexpr std::array<syntax_function, 4> syntax_functions{{
        {"coalesce", "PostgreSQL COALESCE is SQL syntax; use db_expr::coalesce()"},
        {"nullif", "PostgreSQL NULLIF is SQL syntax; use db_expr::null_if()"},
        {"greatest", "PostgreSQL GREATEST is SQL syntax; use db_expr::greatest()"},
        {"least", "PostgreSQL LEAST is SQL syntax; use db_expr::least()"},
    }};
    for (const auto& function : syntax_functions) {
        if (http_ascii_equals_ignore_case(name, function.name_)) {
            throw std::invalid_argument(function.error_);
        }
    }
}

[[nodiscard]] bool same_db_value(const db_value& a, const db_value& b, bool exact) noexcept {
    if (a.type() != b.type()) {
        return false;
    }
    switch (a.type()) {
        case db_value_type::null:
            return true;
        case db_value_type::string:
            return a.text() == b.text();
        case db_value_type::signed_value:
            return a.signed_value() == b.signed_value();
        case db_value_type::unsigned_value:
            return a.unsigned_value() == b.unsigned_value();
        case db_value_type::double_:
            // PostgreSQL receives -0 separately from +0 and functions such as atan2 distinguish them.
            return exact ? std::bit_cast<std::uint64_t>(a.double_value()) == std::bit_cast<std::uint64_t>(b.double_value()) : a.double_value() == b.double_value();
        case db_value_type::bool_:
            return a.bool_value() == b.bool_value();
        case db_value_type::bytes:
            return std::ranges::equal(a.bytes(), b.bytes());
        case db_value_type::civil_date:
            return a.civil_date_value() == b.civil_date_value();
        case db_value_type::utc_microseconds:
            return a.utc_microseconds_value() == b.utc_microseconds_value();
        case db_value_type::uuid:
            return a.uuid_value() == b.uuid_value();
        case db_value_type::decimal:
            return a.decimal_value() == b.decimal_value();
    }
    return false;
}

struct date_part_sql_spec final {
    std::string_view token_;
    std::string_view pg_feature_{};
};

constexpr std::array<date_part_sql_spec, 11> date_part_sql_specs{{
    {"YEAR"},
    {"MONTH"},
    {"DAY"},
    {"HOUR"},
    {"MINUTE"},
    {"SECOND"},
    {"WEEK"},
    {"QUARTER"},
    {"EPOCH", "EXTRACT EPOCH"},
    {"DOW", "EXTRACT DOW"},
    {"DOY", "EXTRACT DOY"},
}};
static_assert(static_cast<std::size_t>(db_extract_part::doy) + 1 == date_part_sql_specs.size());

struct binary_operator_sql_spec final {
    std::string_view pg_token_;
    std::string_view maria_token_{};
    std::string_view pg_feature_{};
};

constexpr std::string_view pg_extended_operator_feature = "PostgreSQL JSON, array, regex or network operator";

constexpr std::array<binary_operator_sql_spec, 47> binary_operator_sql_specs{{
    {"="},
    {"<>"},
    {"<"},
    {"<="},
    {">"},
    {">="},
    {"AND"},
    {"OR"},
    {"+"},
    {"-"},
    {"*"},
    {"/"},
    {"%"},
    {"||"},
    {"LIKE"},
    {"NOT LIKE"},
    {"IN"},
    {"NOT IN"},
    {"IS DISTINCT FROM", "<=>"},
    {"IS NOT DISTINCT FROM", "<=>"},
    {"&"},
    {"|"},
    {"#", "^"},
    {"ILIKE", {}, "ILIKE"},
    {"NOT ILIKE", {}, "NOT ILIKE"},
    {"->", {}, pg_extended_operator_feature},
    {"->>", {}, pg_extended_operator_feature},
    {"#>", {}, pg_extended_operator_feature},
    {"#>>", {}, pg_extended_operator_feature},
    {"@>", {}, pg_extended_operator_feature},
    {"<@", {}, pg_extended_operator_feature},
    {"?", {}, pg_extended_operator_feature},
    {"?|", {}, pg_extended_operator_feature},
    {"?&", {}, pg_extended_operator_feature},
    {"||", {}, pg_extended_operator_feature},
    {"-", {}, pg_extended_operator_feature},
    {"#-", {}, pg_extended_operator_feature},
    {"@>", {}, pg_extended_operator_feature},
    {"<@", {}, pg_extended_operator_feature},
    {"&&", {}, pg_extended_operator_feature},
    {"~", {}, pg_extended_operator_feature},
    {"~*", {}, pg_extended_operator_feature},
    {">>", {}, pg_extended_operator_feature},
    {">>=", {}, pg_extended_operator_feature},
    {"<<", {}, pg_extended_operator_feature},
    {"<<=", {}, pg_extended_operator_feature},
    {"&&", {}, pg_extended_operator_feature},
}};
static_assert(static_cast<std::size_t>(db_binary_op::inet_overlap) + 1 == binary_operator_sql_specs.size());

// How a bound PostgreSQL parameter is typed in compiled SQL. By default it is
// sent untyped and PostgreSQL infers its type from the surrounding SQL: the
// other operand, the target column, the parameter type of the selected
// function or operator overload, a Boolean context, an explicit cast. A value
// carries its C++ value category only where PostgreSQL provably cannot type an
// unknown parameter: "any" and polymorphic-only function arguments, numeric
// and boolean operands of arithmetic operators whose operands are all bound
// values, the null predicates, and CASE, COALESCE, NULLIF, GREATEST and LEAST
// over bound values only, which PostgreSQL would otherwise resolve as text.
enum class pg_parameter_cast : std::uint8_t {
    // The surrounding SQL types the value.
    context,
    // Nothing types the value: signed integers render ::int8, unsigned
    // integers ::numeric, doubles ::float8, booleans ::bool and text ::text.
    value_category,
    // Exact integer arithmetic or a numeric-only parameter.
    numeric,
    // Bare integer bitwise operands use bigint's signed range.
    bitwise_integer,
    // The PostgreSQL signature at this position accepts only int4; other
    // values stay untyped.
    int4,
};

struct pg_function_parameter_casts final {
    std::string_view name_;
    // Bit i selects argument i; bit 31 also selects the rest of a variadic tail.
    std::uint32_t value_category_positions_{0};
    std::uint32_t int4_positions_{0};
    pg_parameter_cast numeric_first_{pg_parameter_cast::context};
    bool type_ordered_value_{false};
    pg_parameter_cast integer_prefix_cast_{pg_parameter_cast::context};
    std::uint8_t binary_numeric_positions_{0};
    // Zero selects all positional operands.
    std::uint8_t integer_prefix_size_{2};
};

constexpr std::uint32_t pg_every_argument = ~std::uint32_t{0};
// Every argument after a leading text one (a separator or format string).
constexpr std::uint32_t pg_after_first_argument = ~std::uint32_t{1};

[[nodiscard]] constexpr bool is_integer_db_value_type(db_value_type type) noexcept {
    return type == db_value_type::signed_value || type == db_value_type::unsigned_value;
}

[[nodiscard]] bool is_numeric_or_null_value(const db_query_storage& s, const db_query_node& node) noexcept {
    if (node.kind_ != db_node_kind::value) {
        return false;
    }
    const auto type = s.values_[node.value_index()].type();
    return is_integer_db_value_type(type) || type == db_value_type::double_ || type == db_value_type::null;
}

// Built-ins that need help selecting a type: polymorphic arguments, positions
// restricted to int4, and numeric inputs to overloaded functions. Other
// arguments keep the type of their selected overload.
// Function names are emitted quoted, so the match is exact.
constexpr std::array pg_function_parameter_cast_table{
    pg_function_parameter_casts{"abs", 0, 0, pg_parameter_cast::value_category},
    pg_function_parameter_casts{"any_value", 0b1, 0},
    pg_function_parameter_casts{"array_agg", 0b1, 0},
    pg_function_parameter_casts{"array_length", 0, 0b10},
    pg_function_parameter_casts{"array_lower", 0, 0b10},
    pg_function_parameter_casts{"array_upper", 0, 0b10},
    pg_function_parameter_casts{"avg", 0, 0, pg_parameter_cast::value_category},
    pg_function_parameter_casts{"bit_and", 0, 0, pg_parameter_cast::bitwise_integer},
    pg_function_parameter_casts{"bit_or", 0, 0, pg_parameter_cast::bitwise_integer},
    pg_function_parameter_casts{"bit_xor", 0, 0, pg_parameter_cast::bitwise_integer},
    pg_function_parameter_casts{"ceil", 0, 0, pg_parameter_cast::numeric},
    pg_function_parameter_casts{"ceiling", 0, 0, pg_parameter_cast::numeric},
    pg_function_parameter_casts{"chr", 0, 0b1},
    pg_function_parameter_casts{"concat", pg_every_argument, 0},
    pg_function_parameter_casts{"concat_ws", pg_after_first_argument, 0},
    pg_function_parameter_casts{"count", 0b1, 0},
    pg_function_parameter_casts{"first_value", 0b1, 0},
    pg_function_parameter_casts{"floor", 0, 0, pg_parameter_cast::numeric},
    pg_function_parameter_casts{"format", pg_after_first_argument, 0},
    pg_function_parameter_casts{.name_ = "gcd", .integer_prefix_cast_ = pg_parameter_cast::value_category},
    pg_function_parameter_casts{.name_ = "generate_series", .integer_prefix_cast_ = pg_parameter_cast::value_category, .integer_prefix_size_ = 0},
    pg_function_parameter_casts{"json_agg", 0b1, 0},
    pg_function_parameter_casts{"json_agg_strict", 0b1, 0},
    pg_function_parameter_casts{"json_build_array", pg_every_argument, 0},
    pg_function_parameter_casts{"json_build_object", pg_every_argument, 0},
    pg_function_parameter_casts{"json_object_agg", 0b11, 0},
    pg_function_parameter_casts{"json_object_agg_strict", 0b11, 0},
    pg_function_parameter_casts{"json_object_agg_unique", 0b11, 0},
    pg_function_parameter_casts{"json_object_agg_unique_strict", 0b11, 0},
    pg_function_parameter_casts{"jsonb_agg", 0b1, 0},
    pg_function_parameter_casts{"jsonb_agg_strict", 0b1, 0},
    pg_function_parameter_casts{"jsonb_build_array", pg_every_argument, 0},
    pg_function_parameter_casts{"jsonb_build_object", pg_every_argument, 0},
    pg_function_parameter_casts{"jsonb_object_agg", 0b11, 0},
    pg_function_parameter_casts{"jsonb_object_agg_strict", 0b11, 0},
    pg_function_parameter_casts{"jsonb_object_agg_unique", 0b11, 0},
    pg_function_parameter_casts{"jsonb_object_agg_unique_strict", 0b11, 0},
    pg_function_parameter_casts{"lag", 0, 0b10},
    pg_function_parameter_casts{"last_value", 0b1, 0},
    pg_function_parameter_casts{.name_ = "lcm", .integer_prefix_cast_ = pg_parameter_cast::value_category},
    pg_function_parameter_casts{"lead", 0, 0b10},
    pg_function_parameter_casts{"left", 0, 0b10},
    pg_function_parameter_casts{.name_ = "log", .binary_numeric_positions_ = 0b11},
    pg_function_parameter_casts{"lpad", 0, 0b10},
    pg_function_parameter_casts{"make_date", 0, 0b111},
    pg_function_parameter_casts{"make_interval", 0, 0b111111},
    pg_function_parameter_casts{"make_time", 0, 0b11},
    pg_function_parameter_casts{"make_timestamp", 0, 0b11111},
    pg_function_parameter_casts{"make_timestamptz", 0, 0b11111},
    pg_function_parameter_casts{"max", 0, 0, pg_parameter_cast::value_category},
    pg_function_parameter_casts{"min", 0, 0, pg_parameter_cast::value_category},
    pg_function_parameter_casts{.name_ = "mod", .integer_prefix_cast_ = pg_parameter_cast::value_category},
    pg_function_parameter_casts{"mode", 0, 0, pg_parameter_cast::context, true},
    pg_function_parameter_casts{"nth_value", 0b1, 0b10},
    pg_function_parameter_casts{"ntile", 0, 0b1},
    pg_function_parameter_casts{"num_nonnulls", pg_every_argument, 0},
    pg_function_parameter_casts{"num_nulls", pg_every_argument, 0},
    pg_function_parameter_casts{"percentile_disc", 0, 0, pg_parameter_cast::context, true},
    pg_function_parameter_casts{"pg_typeof", 0b1, 0},
    pg_function_parameter_casts{.name_ = "pow", .integer_prefix_cast_ = pg_parameter_cast::numeric},
    pg_function_parameter_casts{.name_ = "power", .integer_prefix_cast_ = pg_parameter_cast::numeric},
    pg_function_parameter_casts{"regexp_replace", 0, 0b11000},
    pg_function_parameter_casts{"repeat", 0, 0b10},
    pg_function_parameter_casts{"right", 0, 0b10},
    pg_function_parameter_casts{.name_ = "round", .int4_positions_ = 0b10, .numeric_first_ = pg_parameter_cast::numeric, .binary_numeric_positions_ = 0b1},
    pg_function_parameter_casts{"rpad", 0, 0b10},
    pg_function_parameter_casts{"split_part", 0, 0b100},
    pg_function_parameter_casts{"substr", 0, 0b110},
    pg_function_parameter_casts{"substring", 0, 0b110},
    pg_function_parameter_casts{"sum", 0, 0, pg_parameter_cast::value_category},
    pg_function_parameter_casts{"to_char", 0, 0, pg_parameter_cast::value_category},
    pg_function_parameter_casts{"to_json", 0b1, 0},
    pg_function_parameter_casts{"to_jsonb", 0b1, 0},
    pg_function_parameter_casts{"trim_array", 0, 0b10},
    pg_function_parameter_casts{.name_ = "trunc", .int4_positions_ = 0b10, .numeric_first_ = pg_parameter_cast::numeric, .binary_numeric_positions_ = 0b1},
    pg_function_parameter_casts{.name_ = "width_bucket", .int4_positions_ = 0b1000, .integer_prefix_cast_ = pg_parameter_cast::numeric, .integer_prefix_size_ = 3},
};

static_assert(std::ranges::is_sorted(pg_function_parameter_cast_table, {}, &pg_function_parameter_casts::name_));

[[nodiscard]] const pg_function_parameter_casts* find_pg_function_parameter_casts(std::string_view function) noexcept {
    constexpr std::string_view catalog = "pg_catalog.";
    if (function.starts_with(catalog)) {
        function.remove_prefix(catalog.size());
    }
    const auto found = std::ranges::lower_bound(pg_function_parameter_cast_table, function, {}, &pg_function_parameter_casts::name_);
    return found != pg_function_parameter_cast_table.end() && found->name_ == function ? &*found : nullptr;
}

[[nodiscard]] pg_parameter_cast pg_function_parameter_cast(const db_query_storage& storage, const db_query_node& node, std::size_t position) noexcept {
    if (const auto* found = find_pg_function_parameter_casts(arena_text(storage, node.text_))) {
        const auto args = arena_node_list(storage, node.args_);
        const auto clamped_position = (std::min)(position, std::size_t{31});
        if ((found->int4_positions_ >> clamped_position) & 1U) {
            return pg_parameter_cast::int4;
        }
        if ((found->value_category_positions_ >> clamped_position) & 1U) {
            return pg_parameter_cast::value_category;
        }
        if (args.size() == 2 && ((found->binary_numeric_positions_ >> clamped_position) & 1U) &&
            is_numeric_or_null_value(storage, storage.nodes_[args[position]])) {
            return pg_parameter_cast::numeric;
        }
        // Resolve the integer group only when no operand supplies its own type.
        // A trailing argument (such as a bucket count) is independent.
        const std::size_t prefix_size = found->integer_prefix_size_;
        if (found->integer_prefix_cast_ != pg_parameter_cast::context &&
            (prefix_size == 0 || (position < prefix_size && args.size() >= prefix_size))) {
            const auto is_integer_or_null = [&](std::size_t index) noexcept {
                const auto& operand = storage.nodes_[index];
                if (operand.kind_ != db_node_kind::value) {
                    return false;
                }
                const auto op_type = storage.values_[operand.value_index()].type();
                return is_integer_db_value_type(op_type) || op_type == db_value_type::null;
            };
            const auto prefix = prefix_size == 0 ? args : args.first(prefix_size);
            if (std::ranges::all_of(prefix, is_integer_or_null)) {
                return found->integer_prefix_cast_;
            }
        }
        const auto cast = found->numeric_first_;
        if (position == 0 && cast != pg_parameter_cast::context) {
            const auto& argument = storage.nodes_[args[0]];
            if (is_numeric_or_null_value(storage, argument) &&
                (cast == pg_parameter_cast::value_category || is_integer_db_value_type(storage.values_[argument.value_index()].type()))) {
                return cast;
            }
        }
        // The value and default of lag/lead share a type; the offset does not.
        // Let PostgreSQL use either typed expression to resolve the other.
        if ((position == 0 || position == 2) && (found->name_ == "lag" || found->name_ == "lead") &&
            storage.nodes_[args[0]].kind_ == db_node_kind::value &&
            (args.size() < 3 || storage.nodes_[args[2]].kind_ == db_node_kind::value)) {
            return pg_parameter_cast::value_category;
        }
    }
    return pg_parameter_cast::context;
}

// Two unknown arithmetic operands select no overload. Bitwise integer
// operands need an integral SQL type rather than the wider numeric category.
// Concatenation resolves unknown || unknown to text || text.
[[nodiscard]] pg_parameter_cast pg_binary_operand_cast(db_binary_op value) noexcept {
    switch (value) {
        case db_binary_op::add:
        case db_binary_op::subtract:
        case db_binary_op::multiply:
        case db_binary_op::divide:
        case db_binary_op::modulo:
            return pg_parameter_cast::value_category;
        case db_binary_op::bit_and:
        case db_binary_op::bit_or:
        case db_binary_op::bit_xor:
            return pg_parameter_cast::bitwise_integer;
        default:
            return pg_parameter_cast::context;
    }
}

[[nodiscard]] bool is_comparison_operator(db_binary_op op) noexcept {
    switch (op) {
        case db_binary_op::equal:
        case db_binary_op::not_equal:
        case db_binary_op::less:
        case db_binary_op::less_equal:
        case db_binary_op::greater:
        case db_binary_op::greater_equal:
        case db_binary_op::is_distinct_from:
        case db_binary_op::is_not_distinct_from:
            return true;
        default:
            return false;
    }
}

// A bound non-NULL value: it has no SQL type until a cast or its context gives one.
[[nodiscard]] bool is_untyped_value(const db_query_storage& s, const db_query_node& node) noexcept {
    return node.kind_ == db_node_kind::value && s.values_[node.value_index()].type() != db_value_type::null;
}

// Only bare integers acquire the bitwise range contract. Other numeric and
// boolean values retain their category; strings retain SQL context because a
// reused parameter may already have been typed by an earlier reference.
[[nodiscard]] pg_parameter_cast pg_operator_operand_cast(const db_query_storage& s, const db_query_node& node, pg_parameter_cast cast) noexcept {
    if (!is_untyped_value(s, node)) {
        return pg_parameter_cast::context;
    }
    const auto type = s.values_[node.value_index()].type();
    if (type == db_value_type::string || type == db_value_type::bytes) {
        return pg_parameter_cast::context;
    }
    return cast == pg_parameter_cast::bitwise_integer && !is_integer_db_value_type(type) ? pg_parameter_cast::value_category : cast;
}

// PostgreSQL's Bind message counts parameters in an Int16 (protocol 3.0).
constexpr std::size_t max_postgresql_parameters = 65535;

[[nodiscard]] bool contains_pg_positional_parameter(std::string_view text) noexcept {
    const auto parameters = count_db_sql_parameters(text, db_driver::postgresql);
    return !parameters.valid_ || parameters.count_ != 0;
}

class query_sql_writer final {
public:
    query_sql_writer(db_driver driver, db_parameter_mode mode) :
        policy_(&sql_dialect_policy(driver)),
        mode_(mode) {}

    std::string sql_;
    std::vector<db_value> params_;

    [[nodiscard]] const db_dialect_policy& policy() const noexcept {
        return *policy_;
    }

    [[nodiscard]] db_driver driver() const noexcept {
        return policy_->driver_;
    }

    [[nodiscard]] bool pg() const noexcept {
        return policy_->supports_pg_extensions_;
    }

    [[noreturn]] static void unsupported(std::string_view feature) {
        throw std::invalid_argument(std::string(feature) + " is not supported by this database dialect");
    }

    void require_pg(std::string_view feature) const {
        if (!pg()) {
            unsupported(feature);
        }
    }

    void identifier(std::string_view name) {
        append_db_identifier(sql_, name, policy());
    }

    void qualified(std::string_view name) {
        append_db_qualified_identifier(sql_, name, policy());
    }

    void function_name(std::string_view name) {
        if (!pg() && is_mariadb_bare_function_name(name)) {
            sql_ += name;
        } else {
            qualified(name);
        }
    }

    void excluded_column(std::string_view column) {
        if (pg()) {
            sql_ += "excluded.";
            identifier(column);
        } else {
            sql_ += "VALUES(";
            identifier(column);
            sql_ += ')';
        }
    }

    void default_values() {
        sql_ += policy_->default_values_clause_;
    }

    void unbounded_limit_for_offset() {
        if (!pg()) {
            sql_ += " LIMIT 18446744073709551615";
        }
    }

    void row_lock_clause(const db_stored_lock& lock) {
        switch (lock.mode_) {
            case db_row_lock_mode::update:
                sql_ += " FOR UPDATE";
                break;
            case db_row_lock_mode::no_key_update:
                require_pg("FOR NO KEY UPDATE");
                sql_ += " FOR NO KEY UPDATE";
                break;
            case db_row_lock_mode::share:
                sql_ += policy_->share_lock_clause_;
                break;
            case db_row_lock_mode::key_share:
                require_pg("FOR KEY SHARE");
                sql_ += " FOR KEY SHARE";
                break;
        }
        if (!lock.tables_.empty()) {
            require_pg("row lock OF");
            sql_ += " OF ";
            for (std::size_t i = 0; i < lock.tables_.size(); ++i) {
                if (i != 0) {
                    sql_ += ", ";
                }
                identifier(lock.tables_[i]);
            }
        }
        if (lock.nowait_) {
            sql_ += " NOWAIT";
        }
        if (lock.skip_locked_) {
            if (!pg() && lock.mode_ != db_row_lock_mode::update) {
                unsupported("SKIP LOCKED for a shared lock");
            }
            sql_ += " SKIP LOCKED";
        }
    }

    [[nodiscard]] std::string_view binary_operator_token(db_binary_op op) const {
        const auto op_index = static_cast<std::size_t>(op);
        if (op_index >= binary_operator_sql_specs.size()) {
            std::terminate();
        }
        const auto& op_spec = binary_operator_sql_specs[op_index];
        if (!op_spec.pg_feature_.empty()) {
            require_pg(op_spec.pg_feature_);
        }
        return (!pg() && !op_spec.maria_token_.empty()) ? op_spec.maria_token_ : op_spec.pg_token_;
    }

    // `cast` refines PostgreSQL parameter typing for the position the value
    // fills. Bare bitwise integers share the same range and SQL type in bound
    // and literal output; other casts leave literals to PostgreSQL's parser.
    void bound(const db_value& value, pg_parameter_cast cast = pg_parameter_cast::context) {
        append_parameter(value, cast);
    }

    // Binds value node `index` of `s`. PostgreSQL numbers each node once,
    // however often grouped or repeated SQL emits it.
    void bound_node(const db_query_storage& s, std::size_t index, pg_parameter_cast cast) {
        const auto val_index = s.nodes_[index].value_index();
        append_parameter(s.values_[val_index], cast, &s, val_index);
    }

    void number(std::uint64_t value) {
        if (pg()) {
            if (!std::in_range<std::int64_t>(value)) {
                throw std::invalid_argument("PostgreSQL row count or offset exceeds bigint range");
            }
            bound(db_value(static_cast<std::int64_t>(value)));
        } else {
            bound(db_value(value));
        }
    }

    void type(const db_stored_type& value) {
        append_db_type_name(sql_, value.data_type_, value.custom_name_, value.length_, value.precision_, value.scale_, value.array_, policy(), db_sql_type_usage::cast);
    }

private:
    void append_parameter(const db_value& value, pg_parameter_cast cast, const db_query_storage* value_owner = nullptr, std::size_t value_index = 0) {
        const auto value_type = value.type();
        const bool postgres = pg();
        const bool bitwise_integer = postgres && cast == pg_parameter_cast::bitwise_integer;
        if (bitwise_integer && value_type == db_value_type::unsigned_value && value.unsigned_value() > static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)())) {
            throw std::invalid_argument("PostgreSQL integer bitwise operand exceeds bigint range");
        }
        if (mode_ == db_parameter_mode::literal || value_type == db_value_type::null) {
            const bool decimal = postgres && cast == pg_parameter_cast::numeric;
            if (bitwise_integer || decimal) {
                sql_ += '(';
            }
            append_db_literal(sql_, value, policy());
            if (bitwise_integer || decimal) {
                // Cast the whole literal, including a possible minus.
                sql_ += bitwise_integer ? ")::int8" : ")::numeric";
            }
            return;
        }
        auto* const position = postgres && value_owner != nullptr ? parameter_position(*value_owner, value_index) : nullptr;
        if (position != nullptr && *position != 0) {
            pg_parameter(*position, value, cast);
            return;
        }
        if (postgres && params_.size() == max_postgresql_parameters) {
            throw std::length_error("PostgreSQL statement exceeds 65535 bound parameters");
        }
        // 即使输入来自另一条已编译语句，也只采用当前语句的类型上下文。
        db_value_access::set_pg_contextual(params_.emplace_back(value), false);
        if (position != nullptr) {
            *position = static_cast<std::uint32_t>(params_.size());
        }
        if (postgres) {
            pg_parameter(params_.size(), value, cast);
        } else {
            sql_ += '?';
        }
    }

    // Sized to `s.values_.size()` rather than raw node capacity so historical
    // or non-value AST nodes never bloat the parameter map.
    [[nodiscard]] std::uint32_t* parameter_position(const db_query_storage& s, std::size_t value_index) {
        if (positions_owner_ != &s) {
            const auto value_count = s.values_.size();
            if (inline_positions_owner_ == nullptr && value_count <= inline_positions_.size()) {
                inline_positions_owner_ = &s;
                std::fill_n(inline_positions_.data(), value_count, std::uint32_t{0});
                positions_ = inline_positions_.data();
            } else if (inline_positions_owner_ == &s) {
                positions_ = inline_positions_.data();
            } else {
                const auto existing = std::ranges::find_if(parameter_positions_, [&s](const auto& entry_value) noexcept {
                    return entry_value.owner_ == &s;
                });
                if (existing != parameter_positions_.end()) {
                    positions_ = existing->positions_.data();
                } else {
                    auto& added = parameter_positions_.emplace_back(&s, std::vector<std::uint32_t>(value_count, 0));
                    positions_ = added.positions_.data();
                }
            }
            positions_owner_ = &s;
        }
        return &positions_[value_index];
    }

    void pg_parameter(std::size_t position, const db_value& value, pg_parameter_cast cast) {
        sql_ += '$';
        append_db_number(sql_, static_cast<std::uint64_t>(position));
        const auto type = value.type();
        const bool integer = type == db_value_type::signed_value || type == db_value_type::unsigned_value;
        if (cast == pg_parameter_cast::bitwise_integer) {
            sql_ += "::int8";
            return;
        }
        if (cast == pg_parameter_cast::numeric) {
            sql_ += "::numeric";
            return;
        }
        if (cast == pg_parameter_cast::int4 && integer) {
            sql_ += "::int4";
            return;
        }
        if (cast == pg_parameter_cast::context || cast == pg_parameter_cast::int4) {
            // 同一 $n 只有一个协议 OID。任一引用依赖上下文时，保留服务端推导。
            if (integer || type == db_value_type::bool_) {
                db_value_access::set_pg_contextual(params_[position - 1], true);
            }
            return;
        }
        switch (type) {
            case db_value_type::signed_value:
                sql_ += "::int8";
                break;
            case db_value_type::unsigned_value:
                // The whole uint64 range exceeds bigint; numeric holds every
                // value exactly, independent of the bound value.
                sql_ += "::numeric";
                break;
            case db_value_type::double_:
                sql_ += "::float8";
                break;
            case db_value_type::bool_:
                sql_ += "::bool";
                break;
            case db_value_type::string:
                sql_ += "::text";
                break;
            case db_value_type::bytes:
                sql_ += "::bytea";
                break;
            case db_value_type::civil_date:
                sql_ += "::date";
                break;
            case db_value_type::utc_microseconds:
                sql_ += "::timestamptz";
                break;
            case db_value_type::uuid:
                sql_ += "::uuid";
                break;
            case db_value_type::decimal:
                sql_ += "::numeric";
                break;
            case db_value_type::null:
                break;
        }
    }

    const db_dialect_policy* policy_;
    db_parameter_mode mode_;
    // One dense table per compiled storage, indexed by value slot and holding
    // its 1-based parameter number (0: not yet bound); positions_ caches the
    // table of positions_owner_.
    struct storage_parameter_positions final {
        const db_query_storage* owner_{nullptr};
        std::vector<std::uint32_t> positions_;
    };
    std::array<std::uint32_t, 32> inline_positions_{};
    const db_query_storage* inline_positions_owner_{nullptr};
    std::vector<storage_parameter_positions> parameter_positions_;
    const db_query_storage* positions_owner_{nullptr};
    std::uint32_t* positions_{nullptr};
};

}  // namespace

class db_query_compiler final {
public:
    db_query_compiler(db_driver driver, db_parameter_mode mode) :
        output_(driver, mode),
        mode_(mode),
        grouped_{nullptr, std::vector<std::pair<std::size_t, std::size_t>>{}} {}

    query_sql_writer output_;
    db_parameter_mode mode_;
    std::vector<std::string> read_tables_;
    std::vector<std::string> write_tables_;
    db_statement_effect effect_{db_statement_effect::pure_read};
    bool has_opaque_sql_{false};

    void expression(db_expression value) {
        if (value.empty()) {
            throw std::invalid_argument("empty database expression");
        }
        expr(*value.owner_, value.node_, 0);
    }

    void query(const db_query& value) {
        query(value.storage());
    }

    [[nodiscard]] db_compiled_plan compile_plan(const db_query& value) {
        query(value);
        dedup_sorted_tables(read_tables_);
        dedup_sorted_tables(write_tables_);
        return db_compiled_plan{
            .statement_ = db_statement(std::move(output_.sql_), std::move(output_.params_), value.returns_rows()),
            .read_tables_ = std::move(read_tables_),
            .write_tables_ = std::move(write_tables_),
            .effect_ = effect_,
            .has_opaque_sql_ = has_opaque_sql_,
        };
    }

    void query(const db_query_storage& s, std::size_t depth = 0) {
        require_depth(depth);
        validate_query_shape(s);
        if (depth == 0) {
            const auto node_estimate = (std::min)(s.nodes_.size(), std::size_t{256});
            output_.sql_.reserve(output_.sql_.size() + 64U + node_estimate * 16U + s.projections_.size() * 12U + s.order_by_.size() * 16U + s.joins_.size() * 48U + s.ctes_.size() * 48U + s.assignments_.size() * 20U + s.rows_.nodes().size() * 4U);
            if (mode_ == db_parameter_mode::bound && s.queries_.empty() && !s.values_.empty()) {
                output_.params_.reserve((std::min)(s.values_.size(), std::size_t{256}));
            }
        }
        struct cte_scope_guard final {
            std::vector<std::string_view>& active_;
            std::size_t saved_size_;
            ~cte_scope_guard() {
                active_.resize(saved_size_);
            }
        } cte_guard{active_ctes_, active_ctes_.size()};

        auto enclosing_groups = std::exchange(grouped_, bound_groups(s));
        if (!s.ctes_.empty()) {
            if (!output_.pg() && s.kind_ != db_query_kind::select) {
                output_.unsupported("data-changing WITH");
            }
            output_.sql_ += "WITH ";
            const bool recursive_with = std::ranges::any_of(s.ctes_, [](const auto& cte) {
                return cte.recursive_;
            });
            if (recursive_with) {
                output_.sql_ += "RECURSIVE ";
            }
            separated(s.ctes_, [&](const auto& cte) {
                output_.identifier(cte.name_);
                if (!cte.columns_.empty()) {
                    output_.sql_ += " (";
                    identifiers(cte.columns_);
                    output_.sql_ += ')';
                }
                output_.sql_ += " AS ";
                switch (cte.materialization_) {
                    case db_cte_materialization::default_:
                        break;
                    case db_cte_materialization::materialized:
                        output_.require_pg("materialized CTE");
                        output_.sql_ += "MATERIALIZED ";
                        break;
                    case db_cte_materialization::not_materialized:
                        output_.require_pg("not-materialized CTE");
                        output_.sql_ += "NOT MATERIALIZED ";
                        break;
                }
                const auto& child_value = nested(s, cte.query_);
                if (child_value.kind_ != db_query_kind::select && child_value.kind_ != db_query_kind::values) {
                    output_.require_pg("data-changing CTE");
                    if (depth != 0) {
                        throw std::invalid_argument("data-changing CTE requires a top-level WITH statement");
                    }
                }
                if (recursive_with) {
                    active_ctes_.push_back(cte.name_);
                }
                output_.sql_ += '(';
                query(child_value, depth + 1);
                output_.sql_ += ')';
                if (!recursive_with) {
                    active_ctes_.push_back(cte.name_);
                }
            });
            output_.sql_ += ' ';
        }
        for (std::size_t i = 0; i < s.set_operations_.size(); ++i) {
            output_.sql_ += '(';
        }
        body(s, depth + 1);
        for (const auto& operation : s.set_operations_) {
            output_.sql_ += ')';
            switch (operation.operation_) {
                case db_set_op::union_:
                    output_.sql_ += " UNION ";
                    break;
                case db_set_op::union_all:
                    output_.sql_ += " UNION ALL ";
                    break;
                case db_set_op::intersect:
                    output_.sql_ += " INTERSECT ";
                    break;
                case db_set_op::intersect_all:
                    output_.require_pg("INTERSECT ALL");
                    output_.sql_ += " INTERSECT ALL ";
                    break;
                case db_set_op::except:
                    output_.sql_ += " EXCEPT ";
                    break;
                case db_set_op::except_all:
                    output_.require_pg("EXCEPT ALL");
                    output_.sql_ += " EXCEPT ALL ";
                    break;
            }
            output_.sql_ += '(';
            query(nested(s, operation.query_), depth + 1);
            output_.sql_ += ')';
        }
        if (!s.order_by_.empty()) {
            output_.sql_ += " ORDER BY ";
            orders(s, s.order_by_, depth + 1, s.set_operations_.empty());
        }
        if (s.limit_) {
            output_.sql_ += " LIMIT ";
            output_.number(*s.limit_);
        } else if (s.offset_) {
            output_.unbounded_limit_for_offset();
        }
        if (s.offset_) {
            output_.sql_ += " OFFSET ";
            output_.number(*s.offset_);
        }
        if (s.lock_) {
            output_.row_lock_clause(*s.lock_);
        }
        if (!s.returning_.empty()) {
            // MariaDB (>= 10.5) accepts RETURNING on INSERT and DELETE but not
            // on UPDATE (MDEV-10014).
            if (s.kind_ == db_query_kind::update) {
                output_.require_pg("UPDATE ... RETURNING");
            }
            output_.sql_ += " RETURNING ";
            expressions(s, s.returning_, depth + 1, true);
        }
        grouped_ = std::move(enclosing_groups);
    }

private:
    // Grouped bound expressions of one storage. PostgreSQL must see the same
    // parameter numbers wherever SELECT, GROUP BY and HAVING repeat a grouped
    // expression, but an imported copy has its own value nodes; each entry
    // maps such a GROUP BY expression to the node emitted for it.
    struct grouped_bound_values final {
        const db_query_storage* storage_{nullptr};
        // (GROUP BY node, node emitted for every equal expression)
        std::vector<std::pair<std::size_t, std::size_t>> groups_;
    };

    static void require_depth(std::size_t depth) {
        if (depth > max_db_query_depth) {
            throw std::length_error("database query nesting exceeds 256 levels");
        }
    }
    static const db_query_storage& nested(const db_query_storage& s, std::size_t index) {
        return s.queries_.at(index).storage();
    }
    [[nodiscard]] bool is_in_scope_cte(std::string_view table_name) const noexcept {
        if (table_name.find('.') != std::string_view::npos) {
            return false;
        }
        return std::ranges::find(active_ctes_, table_name) != active_ctes_.end();
    }
    [[nodiscard]] grouped_bound_values bound_groups(const db_query_storage& s) const {
        grouped_bound_values result{&s, std::vector<std::pair<std::size_t, std::size_t>>{}};
        if (!output_.pg() || mode_ != db_parameter_mode::bound) {
            return result;
        }
        for (const auto group : s.groups_) {
            if (!contains_bound_value(s, group)) {
                continue;
            }
            auto emitted = group;
            for (auto projection : s.projections_) {
                if (s.nodes_[projection].kind_ == db_node_kind::alias) {
                    projection = s.nodes_[projection].left_node();
                }
                if (same_expression(s, group, projection)) {
                    emitted = projection;
                    break;
                }
            }
            result.groups_.emplace_back(group, emitted);
        }
        return result;
    }
    // The node to emit for `index`: the grouped expression it repeats, if any.
    [[nodiscard]] std::size_t grouped_node(const db_query_storage& s, std::size_t index) const {
        if (grouped_.storage_ != &s || grouped_.groups_.empty()) {
            return index;
        }
        const auto kind = s.nodes_.at(index).kind_;
        for (const auto& [group, emitted] : grouped_.groups_) {
            if (s.nodes_[group].kind_ == kind && same_expression(s, group, index)) {
                return emitted;
            }
        }
        return index;
    }

    // PostgreSQL compares DISTINCT ON and ORDER BY expression trees before binding,
    // including when ORDER BY resolves to a SELECT output alias.
    [[nodiscard]] std::size_t distinct_key(const db_query_storage& s, std::size_t index) const {
        if (s.distinct_on_.empty() || mode_ != db_parameter_mode::bound || !output_.pg()) {
            return index;
        }
        for (const auto key : s.distinct_on_) {
            if (key == index) {
                break;
            }
            if (same_expression(s, key, index, true)) {
                return contains_bound_value(s, key) ? key : index;
            }
        }
        return index;
    }

    template <class range_type, class fn_type>
    void separated(const range_type& range, fn_type&& fn) {
        bool first = true;
        for (const auto& item : range) {
            if (!first) {
                output_.sql_ += ", ";
            }
            first = false;
            fn(item);
        }
    }
    template <class range_type>
    void identifiers(const range_type& range) {
        separated(range, [&](const auto& name) {
            output_.identifier(name);
        });
    }
    template <class range_type>
    void expressions(const db_query_storage& s, const range_type& range, std::size_t depth, bool aliases = false, pg_parameter_cast cast = pg_parameter_cast::context, bool explicit_array_type = false) {
        separated(range, [&](std::size_t index) {
            expr(s, index, depth, aliases, cast, explicit_array_type);
        });
    }
    [[nodiscard]] static std::uint64_t maria_order_ordinal(const db_query_storage& s, const db_query_node& order) {
        if (order.kind_ == db_node_kind::value) {
            const auto& val = s.values_[order.value_index()];
            switch (val.type()) {
                case db_value_type::signed_value: {
                    const auto value = val.signed_value();
                    return value > 0 ? static_cast<std::uint64_t>(value) : 0;
                }
                case db_value_type::unsigned_value:
                    return val.unsigned_value();
                case db_value_type::bool_:
                    return val.bool_value() ? 1 : 0;
                default:
                    return 0;
            }
        }
        if (order.kind_ != db_node_kind::sql || !order.named_span().empty()) {
            return 0;
        }
        // Raw ORDER BY may spell an ordinal as a parenthesized integer.
        // Do not infer ordinals from SQL expressions or quoted identifiers.
        std::string_view text = arena_text(s, order.text_);
        const auto skip_space = [&] {
            while (!text.empty() && is_sql_whitespace(text.front())) {
                text.remove_prefix(1);
            }
        };
        std::size_t parentheses = 0;
        skip_space();
        while (!text.empty() && (text.front() == '(' || text.front() == '+')) {
            parentheses += text.front() == '(' ? 1U : 0U;
            text.remove_prefix(1);
            skip_space();
        }
        std::uint64_t value = 0;
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
        if (error != std::errc{}) {
            return 0;
        }
        text.remove_prefix(static_cast<std::size_t>(end - text.data()));
        skip_space();
        while (parentheses != 0 && text.starts_with(')')) {
            --parentheses;
            text.remove_prefix(1);
            skip_space();
        }
        return parentheses == 0 && text.empty() ? value : 0;
    }

    [[nodiscard]] static std::size_t maria_null_order_key(const db_query_storage& s, std::size_t index) {
        const auto& order = s.nodes_[index];
        if (order.kind_ == db_node_kind::column && order.qualifier_index() == no_db_u32) {
            const auto order_name = arena_text(s, order.text_);
            auto field_key = index;
            for (const auto projection : s.projections_) {
                const auto& node = s.nodes_[projection];
                if ((node.kind_ != db_node_kind::alias && node.kind_ != db_node_kind::column) || !http_ascii_equals_ignore_case(arena_text(s, node.text_), order_name)) {
                    continue;
                }
                const auto key = node.kind_ == db_node_kind::alias ? node.left_node() : projection;
                // A matching expression alias can supersede a projected field.
                // The bare ORDER BY term still lets MariaDB diagnose ambiguity.
                if (s.nodes_[key].kind_ != db_node_kind::column) {
                    return key;
                }
                if (field_key == index) {
                    field_key = key;
                }
            }
            if (field_key != index) {
                return field_key;
            }
        }
        auto ordinal = maria_order_ordinal(s, order);
        if (ordinal != 0 && s.kind_ == db_query_kind::select) {
            if (s.projections_.empty()) {
                throw std::invalid_argument("explicit NULL ordering by position requires explicit SELECT columns through that position");
            }
            for (const auto projection : s.projections_) {
                const auto& node = s.nodes_[projection];
                const auto key = node.kind_ == db_node_kind::alias ? node.left_node() : projection;
                if (s.nodes_[key].kind_ == db_node_kind::star) {
                    throw std::invalid_argument("explicit NULL ordering by position requires explicit SELECT columns through that position");
                }
                if (--ordinal == 0) {
                    return key;
                }
            }
        }
        return index;
    }

    void orders(const db_query_storage& s, std::span<const db_stored_order> terms, std::size_t depth, bool query_order = false, pg_parameter_cast order_value_cast = pg_parameter_cast::context) {
        separated(terms, [&](const auto& term) {
            const bool ascending = term.direction_ == order_direction::asc;
            const bool nulls_first = term.nulls_ == db_nulls_order::first;
            if (!output_.pg() && term.nulls_ != db_nulls_order::default_ && nulls_first != ascending) {
                // A bare ORDER BY name or position can refer to a SELECT
                // output. Inside IS NULL, a name can bind to a same-named
                // input instead, and a position is just the integer itself.
                output_.sql_ += '(';
                expr(s, query_order ? maria_null_order_key(s, term.expression_) : term.expression_, depth);
                output_.sql_ += " IS NULL)";
                output_.sql_ += nulls_first ? " DESC, " : " ASC, ";
            }
            expr(s, query_order ? distinct_key(s, term.expression_) : term.expression_, depth, false, order_value_cast);
            output_.sql_ += ascending ? " ASC" : " DESC";
            if (output_.pg()) {
                if (term.nulls_ == db_nulls_order::first) {
                    output_.sql_ += " NULLS FIRST";
                }
                if (term.nulls_ == db_nulls_order::last) {
                    output_.sql_ += " NULLS LAST";
                }
            }
        });
    }
    void boundary(const db_window_boundary& boundary) {
        if (boundary.kind_ != db_frame_boundary::preceding && boundary.kind_ != db_frame_boundary::following && boundary.offset_.value() != 0) {
            throw std::invalid_argument("a non-offset window frame boundary has an offset");
        }
        switch (boundary.kind_) {
            case db_frame_boundary::unbounded_preceding:
                output_.sql_ += "UNBOUNDED PRECEDING";
                break;
            case db_frame_boundary::preceding:
                append_db_number(output_.sql_, boundary.offset_.value());
                output_.sql_ += " PRECEDING";
                break;
            case db_frame_boundary::current_row:
                output_.sql_ += "CURRENT ROW";
                break;
            case db_frame_boundary::following:
                append_db_number(output_.sql_, boundary.offset_.value());
                output_.sql_ += " FOLLOWING";
                break;
            case db_frame_boundary::unbounded_following:
                output_.sql_ += "UNBOUNDED FOLLOWING";
                break;
        }
    }
    // Imports own their nodes. Repeated GROUP BY and DISTINCT ON expressions
    // sometimes need to reuse parameter nodes to compare equal in PostgreSQL.
    static bool same_expression(const db_query_storage& s, std::size_t lhs, std::size_t rhs, bool exact_parameters = false, std::size_t depth = 0) {
        while (lhs != rhs) {
            if (lhs == no_db_node || rhs == no_db_node || depth > max_db_query_depth) {
                return false;
            }
            const auto& a = s.nodes_.at(lhs);
            const auto& b = s.nodes_.at(rhs);
            if (a.kind_ != b.kind_ || a.op_ != b.op_ || a.flag_ != b.flag_ ||
                a.query_index() != no_db_node || b.query_index() != no_db_node ||
                a.args_.size_ != b.args_.size_ ||
                a.named_span().size_ != b.named_span().size_ ||
                a.orders_span().size_ != b.orders_span().size_ ||
                (a.type_index() != no_db_node) != (b.type_index() != no_db_node) ||
                (a.frame_index() != no_db_node) != (b.frame_index() != no_db_node) ||
                arena_text(s, a.text_) != arena_text(s, b.text_) ||
                arena_text(s, a.qualifier_index()) != arena_text(s, b.qualifier_index())) {
                return false;
            }
            if (a.type_index() != no_db_node) {
                const auto& ta = s.types_[a.type_index()];
                const auto& tb = s.types_[b.type_index()];
                if (ta.data_type_ != tb.data_type_ || ta.custom_name_ != tb.custom_name_ ||
                    ta.length_ != tb.length_ || ta.precision_ != tb.precision_ ||
                    ta.scale_ != tb.scale_ || ta.array_ != tb.array_) {
                    return false;
                }
            }
            if (a.frame_index() != no_db_node) {
                const auto& fa = s.window_frames_[a.frame_index()];
                const auto& fb = s.window_frames_[b.frame_index()];
                if (fa.kind_ != fb.kind_ || fa.start_.kind_ != fb.start_.kind_ ||
                    fa.start_.offset_ != fb.start_.offset_ || fa.end_.kind_ != fb.end_.kind_ ||
                    fa.end_.offset_ != fb.end_.offset_) {
                    return false;
                }
            }
            if (a.kind_ == db_node_kind::value &&
                !same_db_value(s.values_[a.value_index()], s.values_[b.value_index()], exact_parameters)) {
                return false;
            }
            const auto same = [&](std::size_t x, std::size_t y) {
                return same_expression(s, x, y, exact_parameters, depth + 1);
            };
            if (!same(a.right_node(), b.right_node())) {
                return false;
            }
            const auto a_args = arena_node_list(s, a.args_);
            const auto b_args = arena_node_list(s, b.args_);
            for (std::size_t i = 0; i < a_args.size(); ++i) {
                if (!same(a_args[i], b_args[i])) {
                    return false;
                }
            }
            const auto a_named = arena_named_args(s, a.named_span());
            const auto b_named = arena_named_args(s, b.named_span());
            for (std::size_t i = 0; i < a_named.size(); ++i) {
                if (a_named[i].name_ != b_named[i].name_ || !same(a_named[i].expression_, b_named[i].expression_)) {
                    return false;
                }
            }
            const auto a_orders = arena_orders(s, a.orders_span());
            const auto b_orders = arena_orders(s, b.orders_span());
            for (std::size_t i = 0; i < a_orders.size(); ++i) {
                if (a_orders[i].direction_ != b_orders[i].direction_ ||
                    a_orders[i].nulls_ != b_orders[i].nulls_ ||
                    !same(a_orders[i].expression_, b_orders[i].expression_)) {
                    return false;
                }
            }
            if (!(continues_logical_chain(s.nodes_, a, a.left_node()) && continues_logical_chain(s.nodes_, b, b.left_node()))) {
                ++depth;
            }
            lhs = a.left_node();
            rhs = b.left_node();
        }
        return true;
    }
    [[nodiscard]] static bool contains_bound_value(const db_query_storage& s, std::size_t index, std::size_t depth = 0) noexcept {
        while (index < s.nodes_.size() && depth <= max_db_query_depth) {
            const auto& n = s.nodes_[index];
            switch (n.kind_) {
                case db_node_kind::column:
                case db_node_kind::star:
                case db_node_kind::default_:
                case db_node_kind::excluded:
                    return false;
                case db_node_kind::value:
                    return s.values_[n.value_index()].type() != db_value_type::null;
                default:
                    break;
            }
            if (any_db_node_edge(
                    s,
                    n,
                    db_left_edge_visit::exclude_left,
                    [&](std::size_t child) noexcept {
                return contains_bound_value(s, child, depth + 1);
            },
                    [](std::size_t) noexcept {
                return false;
            })) {
                return true;
            }
            if (!continues_logical_chain(s.nodes_, n, n.left_node())) {
                ++depth;
            }
            index = n.left_node();
        }
        return false;
    }
    // `cast` applies when the expression is a bound value; see pg_parameter_cast.
    void expr(const db_query_storage& s, std::size_t index, std::size_t depth, bool aliases = false, pg_parameter_cast cast = pg_parameter_cast::context, bool explicit_array_type = false) {
        require_depth(depth);
        index = grouped_node(s, aliases ? distinct_key(s, index) : index);
        const auto& n = s.nodes_.at(index);
        const auto child_value = [&](std::size_t id) {
            expr(s, id, depth + 1);
        };
        switch (n.kind_) {
            case db_node_kind::sql: {
                has_opaque_sql_ = true;
                const auto tail_text = arena_text(s, n.text_);
                const auto named = arena_named_args(s, n.named_span());
                if (output_.pg() && mode_ == db_parameter_mode::bound && (contains_pg_positional_parameter(tail_text) || std::ranges::any_of(named, [](const auto& part) {
                    return contains_pg_positional_parameter(part.name_);
                }))) {
                    // It would silently address the compiler's own numbering.
                    throw std::invalid_argument("raw SQL cannot contain PostgreSQL positional parameters; pass value() arguments");
                }
                output_.sql_ += '(';
                for (const auto& part : named) {
                    output_.sql_ += part.name_;
                    // A following negative literal or `*` would otherwise
                    // start a `--` line comment or a `/*` block comment.
                    if (!part.name_.empty() && (part.name_.back() == '-' || part.name_.back() == '/')) {
                        output_.sql_ += ' ';
                    }
                    child_value(part.expression_);
                }
                output_.sql_ += tail_text;
                output_.sql_ += ')';
                break;
            }
            case db_node_kind::column:
            case db_node_kind::star: {
                const auto qualifier = arena_text(s, n.qualifier_index());
                if (!qualifier.empty()) {
                    output_.qualified(qualifier);
                    output_.sql_ += '.';
                }
                if (n.kind_ == db_node_kind::star) {
                    output_.sql_ += '*';
                } else {
                    output_.identifier(arena_text(s, n.text_));
                }
                break;
            }
            case db_node_kind::value:
                output_.bound_node(s, index, cast);
                break;
            case db_node_kind::default_:
                output_.sql_ += "DEFAULT";
                break;
            case db_node_kind::excluded:
                output_.excluded_column(arena_text(s, n.text_));
                break;
            case db_node_kind::function:
            case db_node_kind::aggregate:
            case db_node_kind::coalesce:
            case db_node_kind::null_if:
            case db_node_kind::greatest:
            case db_node_kind::least: {
                const auto fn_name = arena_text(s, n.text_);
                switch (n.kind_) {
                    case db_node_kind::coalesce:
                        output_.sql_ += "COALESCE";
                        break;
                    case db_node_kind::null_if:
                        output_.sql_ += "NULLIF";
                        break;
                    case db_node_kind::greatest:
                        output_.sql_ += "GREATEST";
                        break;
                    case db_node_kind::least:
                        output_.sql_ += "LEAST";
                        break;
                    case db_node_kind::function:
                        if (output_.pg()) {
                            reject_pg_syntax_function(fn_name);
                        }
                        [[fallthrough]];
                    default:
                        output_.function_name(fn_name);
                        break;
                }
                output_.sql_ += '(';
                if (n.kind_ == db_node_kind::aggregate && n.flag_) {
                    output_.sql_ += "DISTINCT ";
                }
                const auto args = arena_node_list(s, n.args_);
                // COALESCE, NULLIF, GREATEST and LEAST take their type from
                // their arguments; with only bound values there is none.
                const bool only_values = std::ranges::all_of(args, [&](std::size_t arg) {
                    return s.nodes_.at(arg).kind_ == db_node_kind::value;
                });
                for (std::size_t position = 0; position < args.size(); ++position) {
                    if (position != 0) {
                        output_.sql_ += ", ";
                    }
                    auto argument_cast = pg_parameter_cast::context;
                    if (output_.pg()) {
                        if (n.kind_ == db_node_kind::function || n.kind_ == db_node_kind::aggregate) {
                            argument_cast = pg_function_parameter_cast(s, n, position);
                        } else if (only_values) {
                            argument_cast = pg_parameter_cast::value_category;
                        }
                    }
                    expr(s, args[position], depth + 1, false, argument_cast);
                }
                const auto named = arena_named_args(s, n.named_span());
                if (!named.empty()) {
                    output_.require_pg("named function arguments");
                    if (!args.empty()) {
                        output_.sql_ += ", ";
                    }
                    separated(named, [&](const auto& arg) {
                        output_.identifier(arg.name_);
                        output_.sql_ += " => ";
                        child_value(arg.expression_);
                    });
                }
                const auto agg_orders = arena_orders(s, n.orders_span());
                if (!agg_orders.empty()) {
                    output_.require_pg("ordered aggregate");
                    output_.sql_ += " ORDER BY ";
                    orders(s, agg_orders, depth + 1);
                }
                output_.sql_ += ')';
                break;
            }
            case db_node_kind::binary:
                binary(s, n, depth + 1);
                break;
            case db_node_kind::unary: {
                // Negation retains the value category; bitwise NOT selects an
                // integer type for bare integer operands. Null predicates take
                // any category. NOT and IS TRUE/FALSE coerce theirs to boolean.
                const auto left_id = n.left_node();
                const auto& operand = s.nodes_.at(left_id);
                const auto op = n.unary_op();
                auto operand_cast = pg_parameter_cast::context;
                if (output_.pg()) {
                    if (op == db_unary_operator::negate || op == db_unary_operator::bit_not) {
                        operand_cast = pg_operator_operand_cast(s, operand, op == db_unary_operator::bit_not ? pg_parameter_cast::bitwise_integer : pg_parameter_cast::value_category);
                    } else if ((op == db_unary_operator::is_null || op == db_unary_operator::is_not_null) && is_untyped_value(s, operand)) {
                        operand_cast = pg_parameter_cast::value_category;
                    }
                }
                output_.sql_ += '(';
                switch (op) {
                    case db_unary_operator::not_:
                        output_.sql_ += "NOT ";
                        child_value(left_id);
                        break;
                    case db_unary_operator::negate:
                        // Keep the operator apart from its operand: a negative
                        // literal would otherwise render "--5", which
                        // PostgreSQL lexes as a line comment, and "~-5", which
                        // it lexes as the single operator "~-".
                        output_.sql_ += "- ";
                        expr(s, left_id, depth + 1, false, operand_cast);
                        break;
                    case db_unary_operator::bit_not:
                        output_.sql_ += "~ ";
                        expr(s, left_id, depth + 1, false, operand_cast);
                        break;
                    default:
                        expr(s, left_id, depth + 1, false, operand_cast);
                        switch (op) {
                            case db_unary_operator::is_null:
                                output_.sql_ += " IS NULL";
                                break;
                            case db_unary_operator::is_not_null:
                                output_.sql_ += " IS NOT NULL";
                                break;
                            case db_unary_operator::is_true:
                                output_.sql_ += " IS TRUE";
                                break;
                            case db_unary_operator::is_false:
                                output_.sql_ += " IS FALSE";
                                break;
                            case db_unary_operator::is_not_true:
                                output_.sql_ += " IS NOT TRUE";
                                break;
                            case db_unary_operator::is_not_false:
                                output_.sql_ += " IS NOT FALSE";
                                break;
                            default:
                                std::terminate();
                        }
                }
                output_.sql_ += ')';
                break;
            }
            case db_node_kind::between: {
                const auto args = arena_node_list(s, n.args_);
                const auto operand_cast = output_.pg() && mode_ == db_parameter_mode::bound && std::ranges::all_of(args, [&](auto arg) {
                    return is_numeric_or_null_value(s, s.nodes_[arg]);
                })
                    ? pg_parameter_cast::value_category
                    : pg_parameter_cast::context;
                output_.sql_ += '(';
                expr(s, args[0], depth + 1, false, operand_cast);
                output_.sql_ += n.flag_ ? " NOT BETWEEN " : " BETWEEN ";
                expr(s, args[1], depth + 1, false, operand_cast);
                output_.sql_ += " AND ";
                expr(s, args[2], depth + 1, false, operand_cast);
                output_.sql_ += ')';
                break;
            }
            case db_node_kind::array: {
                output_.require_pg("SQL arrays");
                const auto args = arena_node_list(s, n.args_);
                // Bound scalars alone can otherwise infer text[]. Preserve
                // numeric and boolean families without choosing between them.
                std::optional<bool> boolean_elements;
                const auto element_cast = !explicit_array_type && mode_ == db_parameter_mode::bound && std::ranges::all_of(args, [&](auto arg) {
                    const auto& element = s.nodes_[arg];
                    if (element.kind_ != db_node_kind::value) {
                        return false;
                    }
                    const auto type = s.values_[element.value_index()].type();
                    if (type == db_value_type::null) {
                        return true;
                    }
                    const bool is_boolean = type == db_value_type::bool_;
                    if ((boolean_elements && *boolean_elements != is_boolean) ||
                        (!is_boolean && !is_integer_db_value_type(type) && type != db_value_type::double_)) {
                        return false;
                    }
                    boolean_elements = is_boolean;
                    return true;
                })
                    ? pg_parameter_cast::value_category
                    : pg_parameter_cast::context;
                output_.sql_ += "ARRAY[";
                expressions(s, args, depth + 1, false, element_cast, explicit_array_type);
                output_.sql_ += ']';
                break;
            }
            case db_node_kind::tuple:
            case db_node_kind::list: {
                const auto args = arena_node_list(s, n.args_);
                if (args.empty()) {
                    throw std::invalid_argument("empty SQL tuple or list");
                }
                output_.sql_ += n.kind_ == db_node_kind::tuple ? "ROW(" : "(";
                expressions(s, args, depth + 1, false, n.kind_ == db_node_kind::list ? cast : pg_parameter_cast::context);
                output_.sql_ += ')';
                break;
            }
            case db_node_kind::any:
            case db_node_kind::all:
                output_.require_pg("array ANY/ALL");
                output_.sql_ += n.kind_ == db_node_kind::any ? "ANY(" : "ALL(";
                child_value(n.left_node());
                output_.sql_ += ')';
                break;
            case db_node_kind::cast: {
                const auto& cast_type = s.types_[n.type_index()];
                output_.sql_ += "CAST(";
                // A named type can resolve array elements without a written [].
                expr(s, n.left_node(), depth + 1, false, pg_parameter_cast::context, cast_type.array_ || !cast_type.custom_name_.empty());
                output_.sql_ += " AS ";
                output_.type(cast_type);
                output_.sql_ += ')';
                break;
            }
            case db_node_kind::alias:
                if (!aliases) {
                    throw std::invalid_argument("an alias is only valid in a projection or RETURNING");
                }
                expr(s, distinct_key(s, n.left_node()), depth + 1);
                output_.sql_ += " AS ";
                output_.identifier(arena_text(s, n.text_));
                break;
            case db_node_kind::case_value: {
                const auto args = arena_node_list(s, n.args_);
                const auto else_id = n.left_node();
                // Only result arms choose the type; a typed arm supplies
                // the context for other arms. With no such arm, PostgreSQL
                // would choose text for all bound results.
                auto use_value_category = output_.pg() && mode_ == db_parameter_mode::bound &&
                    (else_id == no_db_node || s.nodes_[else_id].kind_ == db_node_kind::value);
                for (std::size_t i = 1; use_value_category && i < args.size(); i += 2) {
                    use_value_category = s.nodes_[args[i]].kind_ == db_node_kind::value;
                }
                const auto result = [&](std::size_t id) {
                    // Text still resolves naturally or is coerced by a
                    // sibling's type, just like an unknown SQL string.
                    const auto result_cast = use_value_category && s.values_[s.nodes_[id].value_index()].type() != db_value_type::string
                        ? pg_parameter_cast::value_category
                        : pg_parameter_cast::context;
                    expr(s, id, depth + 1, false, result_cast);
                };
                output_.sql_ += "CASE";
                for (std::size_t i = 0; i < args.size(); i += 2) {
                    output_.sql_ += " WHEN ";
                    child_value(args[i]);
                    output_.sql_ += " THEN ";
                    result(args[i + 1]);
                }
                if (else_id != no_db_node) {
                    output_.sql_ += " ELSE ";
                    result(else_id);
                }
                output_.sql_ += " END";
                break;
            }
            case db_node_kind::exists:
            case db_node_kind::subquery:
                if (n.kind_ == db_node_kind::exists) {
                    output_.sql_ += "EXISTS ";
                }
                output_.sql_ += '(';
                query(nested(s, n.query_index()), depth + 1);
                output_.sql_ += ')';
                break;
            case db_node_kind::filter:
                output_.require_pg("aggregate FILTER");
                child_value(n.left_node());
                output_.sql_ += " FILTER (WHERE ";
                child_value(n.right_node());
                output_.sql_ += ')';
                break;
            case db_node_kind::window: {
                child_value(n.left_node());
                output_.sql_ += " OVER (";
                bool space = false;
                const auto partition_args = arena_node_list(s, n.args_);
                if (!partition_args.empty()) {
                    output_.sql_ += "PARTITION BY ";
                    expressions(s, partition_args, depth + 1);
                    space = true;
                }
                const auto win_orders = arena_orders(s, n.orders_span());
                if (!win_orders.empty()) {
                    if (space) {
                        output_.sql_ += ' ';
                    }
                    output_.sql_ += "ORDER BY ";
                    orders(s, win_orders, depth + 1);
                    space = true;
                }
                if (n.frame_index() != no_db_node) {
                    if (space) {
                        output_.sql_ += ' ';
                    }
                    const auto& frame = s.window_frames_[n.frame_index()];
                    if (frame.start_.kind_ == db_frame_boundary::unbounded_following || frame.end_.kind_ == db_frame_boundary::unbounded_preceding || frame.start_.kind_ > frame.end_.kind_) {
                        throw std::invalid_argument("invalid window frame boundaries");
                    }
                    switch (frame.kind_) {
                        case db_window_frame_kind::rows:
                            output_.sql_ += "ROWS";
                            break;
                        case db_window_frame_kind::range:
                            output_.sql_ += "RANGE";
                            break;
                        case db_window_frame_kind::groups:
                            output_.require_pg("GROUPS window frame");
                            output_.sql_ += "GROUPS";
                            break;
                    }
                    output_.sql_ += " BETWEEN ";
                    boundary(frame.start_);
                    output_.sql_ += " AND ";
                    boundary(frame.end_);
                }
                output_.sql_ += ')';
                break;
            }
            case db_node_kind::within_group: {
                output_.require_pg("ordered-set aggregate");
                const auto fn_id = n.left_node();
                child_value(fn_id);
                output_.sql_ += " WITHIN GROUP (ORDER BY ";
                const auto& function = s.nodes_[fn_id];
                const auto* casts = function.kind_ == db_node_kind::aggregate || function.kind_ == db_node_kind::function
                    ? find_pg_function_parameter_casts(arena_text(s, function.text_))
                    : nullptr;
                // WITHIN GROUP sort values are the aggregate's input arguments.
                orders(s, arena_orders(s, n.orders_span()), depth + 1, false, casts && casts->type_ordered_value_ ? pg_parameter_cast::value_category : pg_parameter_cast::context);
                output_.sql_ += ')';
                break;
            }
            case db_node_kind::extract: {
                const auto& spec = date_part_sql_specs.at(static_cast<std::size_t>(n.extract_part()));
                if (!spec.pg_feature_.empty()) {
                    output_.require_pg(spec.pg_feature_);
                }
                output_.sql_ += "EXTRACT(";
                output_.sql_ += spec.token_;
                output_.sql_ += " FROM ";
                child_value(n.left_node());
                output_.sql_ += ')';
                break;
            }
            case db_node_kind::subscript:
                output_.require_pg("array subscript");
                output_.sql_ += '(';
                child_value(n.left_node());
                output_.sql_ += ")[";
                child_value(n.right_node());
                output_.sql_ += ']';
                break;
            case db_node_kind::collate:
                output_.sql_ += '(';
                child_value(n.left_node());
                output_.sql_ += " COLLATE ";
                output_.qualified(arena_text(s, n.text_));
                output_.sql_ += ')';
                break;
            case db_node_kind::at_time_zone: {
                output_.require_pg("AT TIME ZONE");
                const auto right_id = n.right_node();
                const auto& zone = s.nodes_.at(right_id);
                const auto zone_cast = is_untyped_value(s, zone) ? pg_parameter_cast::value_category : pg_parameter_cast::context;
                output_.sql_ += '(';
                child_value(n.left_node());
                output_.sql_ += " AT TIME ZONE ";
                expr(s, right_id, depth + 1, false, zone_cast);
                output_.sql_ += ')';
                break;
            }
        }
    }
    // Emits a left-deep AND/OR chain flat, `(a AND b AND c)`, at one nesting
    // level. A link that repeats a grouped expression goes through expr().
    void logical_chain(const db_query_storage& s, const db_query_node& n, std::size_t depth) {
        std::vector<const db_query_node*> spine;
        spine.push_back(&n);
        while (continues_logical_chain(s.nodes_, *spine.back(), spine.back()->left_node()) && grouped_node(s, spine.back()->left_node()) == spine.back()->left_node()) {
            spine.push_back(&s.nodes_[spine.back()->left_node()]);
        }
        const std::string_view token = n.binary_op() == db_binary_op::and_ ? " AND " : " OR ";
        output_.sql_ += '(';
        expr(s, spine.back()->left_node(), depth);
        for (auto link = spine.rbegin(); link != spine.rend(); ++link) {
            output_.sql_ += token;
            expr(s, (*link)->right_node(), depth);
        }
        output_.sql_ += ')';
    }
    void binary(const db_query_storage& s, const db_query_node& n, std::size_t depth) {
        const auto left_id = n.left_node();
        const auto right_id = n.right_node();
        if (continues_logical_chain(s.nodes_, n, left_id) && grouped_node(s, left_id) == left_id) {
            logical_chain(s, n, depth);
            return;
        }
        const auto& left = s.nodes_.at(left_id);
        const auto& right = s.nodes_.at(right_id);
        const auto op = n.binary_op();
        const bool membership = op == db_binary_op::in || op == db_binary_op::not_in;
        const auto right_args = arena_node_list(s, right.args_);
        if (membership && right.kind_ == db_node_kind::list && right_args.empty()) {
            output_.sql_ += op == db_binary_op::in ? "FALSE" : "TRUE";
            return;
        }
        if (op == db_binary_op::concat && !output_.pg()) {
            output_.sql_ += "CONCAT(";
            expr(s, left_id, depth);
            output_.sql_ += ", ";
            expr(s, right_id, depth);
            output_.sql_ += ')';
            return;
        }
        const bool maria_distinct = !output_.pg() && op == db_binary_op::is_distinct_from;
        output_.sql_ += '(';
        if (maria_distinct) {
            output_.sql_ += "NOT (";
        }
        auto left_cast = pg_parameter_cast::context;
        auto right_cast = pg_parameter_cast::context;
        if (output_.pg()) {
            // Keep types supplied by SQL expressions. With two bare values,
            // including NULL, the numeric operand can resolve the overload.
            const auto operand_cast = pg_binary_operand_cast(op);
            if (operand_cast != pg_parameter_cast::context && left.kind_ == db_node_kind::value && right.kind_ == db_node_kind::value) {
                left_cast = pg_operator_operand_cast(s, left, operand_cast);
                right_cast = pg_operator_operand_cast(s, right, operand_cast);
            }
            // Without a typed operand PostgreSQL otherwise compares text, e.g.
            // "2" sorts after "10". Leave columns and nonnumeric inputs to SQL.
            if (mode_ == db_parameter_mode::bound && is_numeric_or_null_value(s, left) &&
                ((is_comparison_operator(op) && is_numeric_or_null_value(s, right)) ||
                    (membership && right.kind_ == db_node_kind::list && std::ranges::all_of(right_args, [&](auto arg) {
                return is_numeric_or_null_value(s, s.nodes_[arg]);
            })))) {
                left_cast = right_cast = pg_parameter_cast::value_category;
            }
            // jsonb -> n, ->> n and - n index arrays with int4 only; untyped,
            // an integer would be read as a text key.
            if (op == db_binary_op::json_get || op == db_binary_op::json_get_text || op == db_binary_op::json_delete) {
                right_cast = pg_parameter_cast::int4;
            }
        }
        expr(s, left_id, depth, false, left_cast);
        const auto token = output_.binary_operator_token(op);
        if (membership && right.kind_ != db_node_kind::list && right.kind_ != db_node_kind::subquery) {
            throw std::invalid_argument("IN requires a list or a subquery");
        }
        output_.sql_ += ' ';
        output_.sql_ += token;
        output_.sql_ += ' ';
        expr(s, right_id, depth, false, right_cast);
        if (maria_distinct) {
            output_.sql_ += ')';
        }
        output_.sql_ += ')';
    }
    void source(const db_query_storage& s, const db_query_source& value, std::size_t depth) {
        if (value.lateral_) {
            output_.require_pg("LATERAL");
            output_.sql_ += "LATERAL ";
        }
        switch (value.kind_) {
            case db_source_kind::table:
                if (!is_in_scope_cte(value.name_)) {
                    record_normalized_table(read_tables_, value.name_);
                }
                output_.qualified(value.name_);
                break;
            case db_source_kind::query:
                output_.sql_ += '(';
                query(nested(s, value.query_), depth + 1);
                output_.sql_ += ')';
                break;
            case db_source_kind::function:
                output_.require_pg("table function");
                expr(s, value.expression_, depth + 1);
                break;
        }
        if (value.ordinality_) {
            output_.require_pg("WITH ORDINALITY");
            if (value.kind_ != db_source_kind::function) {
                throw std::invalid_argument("WITH ORDINALITY requires a table function");
            }
            output_.sql_ += " WITH ORDINALITY";
        }
        if (!value.alias_.empty()) {
            output_.sql_ += " AS ";
            output_.identifier(value.alias_);
        }
        if (!value.columns_.empty()) {
            if (value.alias_.empty()) {
                throw std::invalid_argument("source column names require an alias");
            }
            output_.sql_ += " (";
            const bool typed = value.columns_.front().type_.data_type_ != db_data_type::inferred || !value.columns_.front().type_.custom_name_.empty();
            if (typed && (value.kind_ != db_source_kind::function || value.ordinality_)) {
                throw std::invalid_argument("record definitions require a function without ordinality");
            }
            separated(value.columns_, [&](const auto& column) {
                const bool has_type = column.type_.data_type_ != db_data_type::inferred || !column.type_.custom_name_.empty();
                if (has_type != typed) {
                    throw std::invalid_argument("source column definitions must all specify a type or all omit it");
                }
                output_.identifier(column.name_);
                if (typed) {
                    output_.sql_ += ' ';
                    const auto& t = column.type_;
                    append_db_type_name(output_.sql_, t.data_type_, t.custom_name_, t.length_, t.precision_, t.scale_, t.array_, output_.policy());
                }
            });
            output_.sql_ += ')';
        }
    }
    void sources(const db_query_storage& s, std::size_t depth) {
        source(s, *s.source_, depth);
        for (const auto& join : s.joins_) {
            switch (join.type_) {
                case db_join_kind::inner:
                    output_.sql_ += " INNER JOIN ";
                    break;
                case db_join_kind::left:
                    output_.sql_ += " LEFT JOIN ";
                    break;
                case db_join_kind::right:
                    output_.sql_ += " RIGHT JOIN ";
                    break;
                case db_join_kind::full:
                    output_.require_pg("FULL JOIN");
                    output_.sql_ += " FULL JOIN ";
                    break;
                case db_join_kind::cross:
                    output_.sql_ += " CROSS JOIN ";
                    break;
            }
            if (join.type_ == db_join_kind::cross) {
                if (join.on_ != no_db_node || !join.using_columns_.empty()) {
                    throw std::invalid_argument("CROSS JOIN has no ON or USING");
                }
            } else if ((join.on_ != no_db_node) == !join.using_columns_.empty()) {
                throw std::invalid_argument("JOIN requires exactly one of ON or USING");
            }
            source(s, join.source_, depth + 1);
            if (join.on_ != no_db_node) {
                output_.sql_ += " ON ";
                expr(s, join.on_, depth + 1);
            }
            if (!join.using_columns_.empty()) {
                output_.sql_ += " USING (";
                identifiers(join.using_columns_);
                output_.sql_ += ')';
            }
        }
    }
    void assignments(const db_query_storage& s, const std::vector<db_stored_assignment>& values, std::size_t depth) {
        if (values.empty()) {
            throw std::invalid_argument("UPDATE requires assignments");
        }
        separated(values, [&](const auto& assignment) {
            output_.identifier(assignment.column_);
            output_.sql_ += " = ";
            expr(s, assignment.expression_, depth + 1);
        });
    }
    void pg_conflict(const db_query_storage& s, const db_stored_conflict& value, std::size_t depth) {
        if (value.any_unique_key_) {
            throw std::invalid_argument("any_unique_key is specific to MariaDB");
        }
        if (!value.columns_.empty() && !value.constraint_.empty()) {
            throw std::invalid_argument("conflict target cannot have both columns and a constraint");
        }
        if (value.index_predicate_ != no_db_node && value.columns_.empty()) {
            throw std::invalid_argument("a conflict predicate requires target columns");
        }
        output_.sql_ += " ON CONFLICT";
        if (!value.columns_.empty()) {
            output_.sql_ += " (";
            identifiers(value.columns_);
            output_.sql_ += ')';
        }
        if (!value.constraint_.empty()) {
            output_.sql_ += " ON CONSTRAINT ";
            output_.identifier(value.constraint_);
        }
        if (value.index_predicate_ != no_db_node) {
            output_.sql_ += " WHERE ";
            expr(s, value.index_predicate_, depth + 1);
        }
        if (value.do_nothing_) {
            output_.sql_ += " DO NOTHING";
            return;
        }
        if (value.columns_.empty() && value.constraint_.empty()) {
            throw std::invalid_argument("DO UPDATE requires a conflict target");
        }
        output_.sql_ += " DO UPDATE SET ";
        assignments(s, value.assignments_, depth);
        if (value.update_where_ != no_db_node) {
            output_.sql_ += " WHERE ";
            expr(s, value.update_where_, depth + 1);
        }
    }
    void mariadb_conflict(const db_query_storage& s, const db_stored_conflict& value, std::size_t depth) {
        if (!value.any_unique_key_ || !value.columns_.empty() || !value.constraint_.empty() || value.index_predicate_ != no_db_node || value.update_where_ != no_db_node || value.do_nothing_) {
            output_.unsupported("targeted or conditional upsert / DO NOTHING");
        }
        output_.sql_ += " ON DUPLICATE KEY UPDATE ";
        assignments(s, value.assignments_, depth);
    }
    void conflict(const db_query_storage& s, std::size_t depth) {
        const auto& value = *s.conflict_;
        if (value.do_nothing_ && (!value.assignments_.empty() || value.update_where_ != no_db_node)) {
            throw std::invalid_argument("DO NOTHING cannot specify updates");
        }
        if (output_.pg()) {
            pg_conflict(s, value, depth);
        } else {
            mariadb_conflict(s, value, depth);
        }
    }
    void rows(const db_query_storage& s, std::size_t depth) {
        if (s.rows_.width() == 0) {
            throw std::invalid_argument("VALUES requires nonempty rows");
        }
        if (!s.columns_.empty() && s.rows_.width() != s.columns_.size()) {
            throw std::invalid_argument("INSERT column and row widths differ");
        }
        output_.sql_ += "VALUES ";
        for (std::size_t index = 0; index < s.rows_.size(); ++index) {
            const auto row = s.rows_.row(index);
            output_.sql_ += index == 0 ? "(" : ", (";
            expressions(s, row, depth + 1);
            output_.sql_ += ')';
        }
    }
    void body(const db_query_storage& s, std::size_t depth) {
        switch (s.kind_) {
            case db_query_kind::select:
                output_.sql_ += "SELECT ";
                if (s.distinct_) {
                    output_.sql_ += "DISTINCT ";
                }
                if (!s.distinct_on_.empty()) {
                    output_.require_pg("DISTINCT ON");
                    output_.sql_ += "DISTINCT ON (";
                    separated(s.distinct_on_, [&](const auto key) {
                        expr(s, distinct_key(s, key), depth + 1);
                    });
                    output_.sql_ += ") ";
                }
                if (s.projections_.empty()) {
                    output_.sql_ += '*';
                } else {
                    expressions(s, s.projections_, depth + 1, true);
                }
                if (s.source_) {
                    output_.sql_ += " FROM ";
                    sources(s, depth + 1);
                }
                break;
            case db_query_kind::values:
                rows(s, depth);
                break;
            case db_query_kind::insert:
                effect_ = db_statement_effect::dml_write;
                record_normalized_table(write_tables_, s.target_);
                output_.sql_ += "INSERT INTO ";
                output_.qualified(s.target_);
                if (!s.target_alias_.empty()) {
                    output_.require_pg("INSERT target alias");
                    output_.sql_ += " AS ";
                    output_.identifier(s.target_alias_);
                }
                if (!s.columns_.empty()) {
                    output_.sql_ += " (";
                    identifiers(s.columns_);
                    output_.sql_ += ')';
                }
                output_.sql_ += ' ';
                if (s.insert_query_ != no_db_node) {
                    if (!s.rows_.empty()) {
                        throw std::invalid_argument("INSERT cannot have both VALUES and SELECT");
                    }
                    query(nested(s, s.insert_query_), depth + 1);
                } else if (s.rows_.empty() || (s.columns_.empty() && s.rows_.size() == 1 && s.rows_.width() == 0)) {
                    if (!s.columns_.empty()) {
                        throw std::invalid_argument("INSERT column list requires input rows");
                    }
                    output_.default_values();
                } else {
                    rows(s, depth);
                }
                if (s.conflict_) {
                    conflict(s, depth + 1);
                }
                break;
            case db_query_kind::update:
            case db_query_kind::delete_:
                effect_ = db_statement_effect::dml_write;
                record_normalized_table(write_tables_, s.target_);
                output_.sql_ += s.kind_ == db_query_kind::update ? "UPDATE " : "DELETE FROM ";
                output_.qualified(s.target_);
                if (!s.target_alias_.empty()) {
                    if (!output_.pg() && s.kind_ == db_query_kind::delete_) {
                        output_.unsupported("DELETE target alias");
                    }
                    output_.sql_ += " AS ";
                    output_.identifier(s.target_alias_);
                }
                if (s.kind_ == db_query_kind::update) {
                    output_.sql_ += " SET ";
                    assignments(s, s.assignments_, depth + 1);
                }
                if (s.source_) {
                    output_.require_pg("UPDATE FROM / DELETE USING");
                    output_.sql_ += s.kind_ == db_query_kind::update ? " FROM " : " USING ";
                    sources(s, depth + 1);
                }
                break;
        }
        if (s.predicate_ != no_db_node) {
            output_.sql_ += " WHERE ";
            expr(s, s.predicate_, depth + 1);
        }
        if (!s.groups_.empty()) {
            output_.sql_ += " GROUP BY ";
            expressions(s, s.groups_, depth + 1);
        }
        if (s.having_ != no_db_node) {
            output_.sql_ += " HAVING ";
            expr(s, s.having_, depth + 1);
        }
    }

    grouped_bound_values grouped_;
    std::vector<std::string_view> active_ctes_;
};

namespace {

template <typename render_type>
void append_literal_sql(std::string& output, db_driver driver, render_type render) {
    db_query_compiler compiler(driver, db_parameter_mode::literal);
    const auto initial_size = output.size();
    compiler.output_.sql_.swap(output);
    try {
        render(compiler);
    } catch (...) {
        compiler.output_.sql_.resize(initial_size);
        compiler.output_.sql_.swap(output);
        throw;
    }
    compiler.output_.sql_.swap(output);
}

}  // namespace

db_compiled_plan compile_db_query_plan(const db_query& query, db_driver driver, db_parameter_mode mode) {
    db_query_compiler compiler(driver, mode);
    return compiler.compile_plan(query);
}

void append_db_literal_query(std::string& output, const db_query& query, db_driver driver) {
    append_literal_sql(output, driver, [&](db_query_compiler& compiler) {
        compiler.query(query);
    });
}

void append_db_expression(std::string& output, const db_expr& expression, db_driver driver) {
    if (expression.empty()) {
        throw std::invalid_argument("empty database expression");
    }
    // Literal rendering reads one node tree; an owned expression is imported
    // into a scratch query first.
    db_query scratch;
    const auto bound = expression.owned().import_into(scratch);
    append_literal_sql(output, driver, [&](db_query_compiler& compiler) {
        auto& sql = compiler.output_.sql_;
        if (sql.capacity() - sql.size() < 32U) {
            sql.reserve(sql.size() + 64U);
        }
        compiler.expression(bound);
    });
}

}  // namespace ruvia::detail

namespace ruvia {

db_statement db_query::compile(db_driver driver, db_parameter_mode mode) const {
    return detail::compile_db_query_plan(*this, driver, mode).statement_;
}

std::string db_query::render_expression(const db_expr& expression, db_driver driver) {
    std::string output;
    detail::append_db_expression(output, expression, driver);
    return output;
}

}  // namespace ruvia
