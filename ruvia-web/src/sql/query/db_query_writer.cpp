#include "sql/query/db_query_writer.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <ranges>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ruvia/borrowed_text.h"
#include "ruvia/detail/db_sql_literal.h"

namespace ruvia::detail {
namespace {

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

constexpr std::uint32_t pg_every_argument = ~std::uint32_t{0};
// Every argument after a leading text one (a separator or format string).
constexpr std::uint32_t pg_after_first_argument = ~std::uint32_t{1};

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

// PostgreSQL's Bind message counts parameters in an Int16 (protocol 3.0).
constexpr std::size_t max_postgresql_parameters = 65535;

}  // namespace

const date_part_sql_spec& date_part_sql_spec_for(db_extract_part part) {
    return date_part_sql_specs.at(static_cast<std::size_t>(part));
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

bool is_numeric_or_null_value(const db_query_storage& s, const db_query_node& node) noexcept {
    if (node.kind_ != db_node_kind::value) {
        return false;
    }
    const auto type = s.values_[node.value_index()].type();
    return is_integer_db_value_type(type) || type == db_value_type::double_ || type == db_value_type::null;
}

const pg_function_parameter_casts* find_pg_function_parameter_casts(std::string_view function) noexcept {
    constexpr std::string_view catalog = "pg_catalog.";
    if (function.starts_with(catalog)) {
        function.remove_prefix(catalog.size());
    }
    const auto found = std::ranges::lower_bound(pg_function_parameter_cast_table, function, {}, &pg_function_parameter_casts::name_);
    return found != pg_function_parameter_cast_table.end() && found->name_ == function ? &*found : nullptr;
}

// Two unknown arithmetic operands select no overload. Bitwise integer
// operands need an integral SQL type rather than the wider numeric category.
// Concatenation resolves unknown || unknown to text || text.
pg_parameter_cast pg_binary_operand_cast(db_binary_op value) noexcept {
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

bool is_comparison_operator(db_binary_op op) noexcept {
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
bool is_untyped_value(const db_query_storage& s, const db_query_node& node) noexcept {
    return node.kind_ == db_node_kind::value && s.values_[node.value_index()].type() != db_value_type::null;
}

// Only bare integers acquire the bitwise range contract. Other numeric and
// boolean values retain their category; strings retain SQL context because a
// reused parameter may already have been typed by an earlier reference.
pg_parameter_cast pg_operator_operand_cast(const db_query_storage& s, const db_query_node& node, pg_parameter_cast cast) noexcept {
    if (!is_untyped_value(s, node)) {
        return pg_parameter_cast::context;
    }
    const auto type = s.values_[node.value_index()].type();
    if (type == db_value_type::string || type == db_value_type::bytes) {
        return pg_parameter_cast::context;
    }
    return cast == pg_parameter_cast::bitwise_integer && !is_integer_db_value_type(type) ? pg_parameter_cast::value_category : cast;
}

bool contains_pg_positional_parameter(std::string_view text) noexcept {
    const auto parameters = count_db_sql_parameters(text, db_driver::postgresql);
    return !parameters.valid_ || parameters.count_ != 0;
}

void query_sql_writer::unsupported(std::string_view feature) {
    throw std::invalid_argument(std::string(feature) + " is not supported by this database dialect");
}

void query_sql_writer::require_pg(std::string_view feature) const {
    if (!pg()) {
        unsupported(feature);
    }
}

void query_sql_writer::identifier(std::string_view name) {
    append_db_identifier(sql_, name, policy());
}

void query_sql_writer::qualified(std::string_view name) {
    append_db_qualified_identifier(sql_, name, policy());
}

void query_sql_writer::function_name(std::string_view name) {
    if (!pg() && is_mariadb_bare_function_name(name)) {
        sql_ += name;
    } else {
        qualified(name);
    }
}

void query_sql_writer::excluded_column(std::string_view column) {
    if (pg()) {
        sql_ += "excluded.";
        identifier(column);
    } else {
        sql_ += "VALUES(";
        identifier(column);
        sql_ += ')';
    }
}

void query_sql_writer::row_lock_clause(const db_stored_lock& lock) {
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
    switch (lock.wait_) {
        case db_row_lock_wait::wait:
            break;
        case db_row_lock_wait::nowait:
            sql_ += " NOWAIT";
            break;
        case db_row_lock_wait::skip_locked:
            if (!pg() && lock.mode_ != db_row_lock_mode::update) {
                unsupported("SKIP LOCKED for a shared lock");
            }
            sql_ += " SKIP LOCKED";
            break;
    }
}

std::string_view query_sql_writer::binary_operator_token(db_binary_op op) const {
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

void query_sql_writer::number(std::uint64_t value) {
    if (pg()) {
        if (!std::in_range<std::int64_t>(value)) {
            throw std::invalid_argument("PostgreSQL row count or offset exceeds bigint range");
        }
        bound(db_value(static_cast<std::int64_t>(value)));
    } else {
        bound(db_value(value));
    }
}

void query_sql_writer::type(const db_stored_type& value) {
    append_db_type_name(sql_, value.data_type_, value.custom_name_, value.length_, value.precision_, value.scale_, value.array_, policy(), db_sql_type_usage::cast);
}

void query_sql_writer::append_parameter(const db_value& value, pg_parameter_cast cast, const db_query_storage* value_owner, std::size_t value_index) {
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
std::uint32_t* query_sql_writer::parameter_position(const db_query_storage& s, std::size_t value_index) {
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

void query_sql_writer::pg_parameter(std::size_t position, const db_value& value, pg_parameter_cast cast) {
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

}  // namespace ruvia::detail
