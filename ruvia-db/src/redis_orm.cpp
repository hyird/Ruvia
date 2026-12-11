#include "ruvia/redis_orm.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "redis_codec.h"
#include "redis_pool.h"
#include "ruvia/binary_text_encoding.h"
#include "ruvia/decimal_text.h"

namespace ruvia::detail {

struct redis_predicate_access final {
    // Null for an empty predicate.
    static const redis_predicate_storage* storage(const redis_predicate& predicate) noexcept {
        return predicate.storage_.get();
    }
};

namespace {

// ARGV: mode, ttl policy, milliseconds, required count, required names,
// followed by mutation triples (set/delete, field, value). All validation
// precedes writes: Redis scripts are atomic but do not roll back runtime errors.
constexpr std::string_view write_script = R"lua(
local kind = redis.call('TYPE', KEYS[1]).ok
local exists = kind ~= 'none'
if exists and kind ~= 'hash' then return redis.error_reply('WRONGTYPE entity key is not a hash') end
if (ARGV[1] == 'insert' and exists) or (ARGV[1] == 'update' and not exists) then return 0 end
local required = tonumber(ARGV[4])
local start = 5 + required
local changes = {}
for i = start, #ARGV, 3 do changes[ARGV[i + 1]] = ARGV[i] end
for i = 5, 4 + required do
    local field = ARGV[i]
    if changes[field] == 'd' or
       (changes[field] ~= 's' and (not exists or redis.call('HEXISTS', KEYS[1], field) == 0)) then
        return redis.error_reply('required entity field is missing: ' .. field)
    end
end
for i = start, #ARGV, 3 do
    if ARGV[i] == 's' then redis.call('HSET', KEYS[1], ARGV[i + 1], ARGV[i + 2])
    else redis.call('HDEL', KEYS[1], ARGV[i + 1]) end
end
if ARGV[2] == 'expire' then redis.call('PEXPIRE', KEYS[1], ARGV[3])
elseif ARGV[2] == 'persist' then redis.call('PERSIST', KEYS[1]) end
if exists then return 2 else return 1 end
)lua";

constexpr std::string_view delete_script = R"lua(
local kind = redis.call('TYPE', KEYS[1]).ok
if kind == 'none' then return 0 end
if kind ~= 'hash' then return redis.error_reply('WRONGTYPE entity key is not a hash') end
return redis.call('DEL', KEYS[1])
)lua";

void append_prefixed_resp_bulk(std::string& output, std::string_view prefix, std::string_view suffix) {
    if (suffix.size() > (std::numeric_limits<std::size_t>::max)() - prefix.size()) {
        throw std::length_error("redis RESP command is too large");
    }
    const auto size = prefix.size() + suffix.size();
    append_resp_bulk_prefix(output, size);
    output.append(prefix);
    output.append(suffix);
    output.append("\r\n", 2);
}

}  // namespace

const redis_script& redis_orm_write_script() {
    static const redis_script script(write_script);
    return script;
}

const redis_script& redis_orm_delete_script() {
    static const redis_script script(delete_script);
    return script;
}

redis_encoded_script_call make_redis_orm_delete_call(std::string_view storage_prefix, std::string_view id) {
    if (id.empty()) {
        throw std::invalid_argument("Redis entity ID must not be empty");
    }
    const auto sha1 = redis_orm_delete_script().sha1();
    if (id.size() > (std::numeric_limits<std::size_t>::max)() - storage_prefix.size()) {
        throw std::length_error("redis RESP command is too large");
    }
    const std::size_t key_size = storage_prefix.size() + id.size();
    auto tail_bytes = resp_bulk_serialized_size(1);
    add_resp_serialized_size(tail_bytes, resp_bulk_serialized_size(key_size));
    auto call = begin_redis_evalsha(sha1, {.argument_count_ = 4, .tail_capacity_ = tail_bytes});
    append_resp_bulk(call.evalsha_wire_, "1");
    append_prefixed_resp_bulk(call.evalsha_wire_, storage_prefix, id);
    return call;
}

redis_write_result redis_orm_exec_result(redis_value&& reply) {
    const auto value = redis_value_integer(reply);
    switch (value) {
        case 0:
            return redis_write_result(0);
        case 1:
        case 2:
            return redis_write_result(1);
        default:
            throw redis_error(backend_error_code::protocol_error, "invalid entity write affected-row reply");
    }
}

redis_write_result redis_orm_delete_result(redis_value&& reply) {
    const auto value = redis_value_integer(reply);
    if (value == 0 || value == 1) {
        return redis_write_result(static_cast<std::uint64_t>(value));
    }
    throw redis_error(backend_error_code::protocol_error, "invalid entity delete affected-row reply");
}

void redis_orm_status_result(redis_value&& reply) {
    if (redis_value_string(reply) != "OK") {
        throw redis_error(backend_error_code::protocol_error, "invalid entity index status reply");
    }
}

std::uint64_t redis_orm_count(const redis_value& reply) {
    const auto count = redis_value_integer(reply);
    if (count < 0) {
        throw redis_error(backend_error_code::protocol_error, "negative entity result count");
    }
    return static_cast<std::uint64_t>(count);
}

std::uint64_t redis_orm_count_result(redis_value&& reply) {
    if (reply.is_map()) {
        for (const auto& entry : reply.map()) {
            if (redis_value_string(entry.key_) == "total_results") {
                return redis_orm_count(entry.value_);
            }
        }
        throw redis_error(backend_error_code::protocol_error, "invalid entity count map reply");
    }
    const auto values = redis_value_array(reply);
    if (values.size() != 1) {
        throw redis_error(backend_error_code::protocol_error, "invalid entity count reply");
    }
    return redis_orm_count(values.front());
}

bool redis_orm_exists_result(redis_value&& reply) {
    return redis_orm_count_result(std::move(reply)) != 0;
}

}  // namespace ruvia::detail

namespace ruvia::detail {
namespace {

// RediSearch NUMERIC fields are doubles: 2^53 - 1 is the largest magnitude
// below which every integer is stored exactly, so predicate literals and
// written values both stay within it.
constexpr double redis_max_exact_integer = 9007199254740991.0;
constexpr std::string_view tag_shadow = "__ruvia_tag_";
constexpr std::string_view tag_sort_alias = "__ruvia_sort_";

std::string tag_sort_field(std::string_view column) {
    std::string result;
    result.reserve(tag_sort_alias.size() + column.size());
    result.append(tag_sort_alias);
    result.append(column);
    return result;
}

using node_kind = redis_predicate_node::kind_type;

[[noreturn]] void throw_inexact_redis_number() {
    throw std::invalid_argument("numeric search values must be finite and within the exact integer range of Redis Search");
}

void require_redis_exact_number(double value) {
    if (!(std::fabs(value) <= redis_max_exact_integer)) {
        throw_inexact_redis_number();
    }
}

[[nodiscard]] bool is_safe_identifier(std::string_view value) noexcept {
    if (value.empty()) {
        return false;
    }
    for (const unsigned char ch : value) {
        if (!(ch == '_' || (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9'))) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool is_numeric_column_kind(redis_column_kind kind) noexcept {
    return kind == redis_column_kind::signed_value || kind == redis_column_kind::unsigned_value || kind == redis_column_kind::float32 || kind == redis_column_kind::float64;
}

void require_index_fits_column(redis_index_kind index_kind, redis_column_kind column_kind) {
    switch (index_kind) {
        case redis_index_kind::tag:
            if (column_kind != redis_column_kind::text && column_kind != redis_column_kind::bool_) {
                throw std::invalid_argument("Redis TAG indexes require string or boolean columns");
            }
            return;
        case redis_index_kind::text:
            if (column_kind != redis_column_kind::text) {
                throw std::invalid_argument("Redis TEXT indexes require string columns");
            }
            return;
        case redis_index_kind::numeric:
            if (!is_numeric_column_kind(column_kind)) {
                throw std::invalid_argument("Redis NUMERIC indexes require numeric columns");
            }
            return;
        case redis_index_kind::none:
            break;
    }
    throw std::invalid_argument("Redis index kind must be TAG, TEXT or NUMERIC");
}

[[nodiscard]] std::string redis_index_name(std::string_view prefix) {
    std::string result_value;
    result_value.reserve(prefix.size() + 4U);
    result_value.append(prefix);
    result_value.append(":idx");
    return result_value;
}

[[nodiscard]] const redis_column_info& find_column_info(std::span<const redis_column_info> columns, std::string_view name) {
    const auto column = std::ranges::find(columns, name, &redis_column_info::name_);
    if (column == columns.end()) {
        throw std::invalid_argument("unknown Redis query column");
    }
    return *column;
}

void validate_entity_prefix(std::string_view entity_prefix, std::string_view table_value) {
    if (!table_value.empty() && table_value != entity_prefix) {
        throw std::invalid_argument("Redis predicate belongs to another entity prefix");
    }
}

// Search stores and compares NUMERIC values as doubles. Widen float operands
// before encoding so the decimal round-trips to the exact widened value.
// The optional exclusive marker '(' precedes the number in the same buffer.
using redis_numeric_bound_buffer = std::array<char, redis_scalar_scratch_size + 1>;

[[nodiscard]] std::string_view format_canonical_numeric(redis_numeric_bound_buffer& buffer, const redis_literal& value, bool exclusive = false) {
    const std::span<char, redis_scalar_scratch_size> scratch(buffer.data() + 1, redis_scalar_scratch_size);
    std::string_view number;
    switch (value.kind()) {
        case redis_literal_kind::signed_integer:
            require_redis_exact_number(static_cast<double>(value.signed_value()));
            number = encode_redis_number(value.signed_value(), scratch);
            break;
        case redis_literal_kind::unsigned_integer:
            require_redis_exact_number(static_cast<double>(value.unsigned_value()));
            number = encode_redis_number(value.unsigned_value(), scratch);
            break;
        case redis_literal_kind::real: {
            const double real = value.real_value();
            require_redis_exact_number(real);
            number = encode_redis_number(real, scratch);
            break;
        }
        default:
            throw std::invalid_argument("Redis numeric predicate requires a numeric value");
    }
    if (!exclusive) {
        return number;
    }
    // The number lies inside scratch, which starts one byte into the buffer.
    const auto offset = static_cast<std::size_t>(number.data() - buffer.data());
    buffer[offset - 1] = '(';
    return std::string_view(buffer.data() + offset - 1, number.size() + 1);
}

// TAG indexes only cover text and boolean columns.
[[nodiscard]] std::string_view raw_tag_value(const redis_literal& value, redis_column_kind column_kind) {
    if (value.kind() == redis_literal_kind::string && column_kind == redis_column_kind::text) {
        return value.text();
    }
    if (value.kind() == redis_literal_kind::boolean && column_kind == redis_column_kind::bool_) {
        return value.boolean_value() ? std::string_view("1") : std::string_view("0");
    }
    throw std::invalid_argument("Redis TAG predicate value type does not match column");
}

// Primary keys are text or integer columns (is_redis_entity_primary_key_scalar).
[[nodiscard]] std::string_view canonical_primary_key(const redis_literal& value, redis_column_kind column_kind, std::span<char, redis_scalar_scratch_size> scratch) {
    if (column_kind == redis_column_kind::text) {
        if (value.kind() != redis_literal_kind::string) {
            throw std::invalid_argument("Redis TEXT predicate requires a string value");
        }
        return value.text();
    }
    constexpr auto max_signed = static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)());
    switch (value.kind()) {
        case redis_literal_kind::signed_integer:
            if (column_kind == redis_column_kind::unsigned_value && value.signed_value() < 0) {
                throw std::invalid_argument("Redis integer primary key is invalid");
            }
            return encode_redis_number(value.signed_value(), scratch);
        case redis_literal_kind::unsigned_integer:
            if (column_kind == redis_column_kind::signed_value && value.unsigned_value() > max_signed) {
                throw std::invalid_argument("Redis integer primary key is invalid");
            }
            return encode_redis_number(value.unsigned_value(), scratch);
        case redis_literal_kind::real: {
            const double number = value.real_value();
            if (!std::isfinite(number) || std::trunc(number) != number || std::fabs(number) > redis_max_exact_integer || (column_kind == redis_column_kind::unsigned_value && number < 0.0)) {
                throw std::invalid_argument("Redis integer primary key is invalid");
            }
            return encode_redis_number(static_cast<std::int64_t>(number), scratch);
        }
        default:
            throw std::invalid_argument("Redis primary key requires a string or integer value");
    }
}

[[nodiscard]] redis_index_kind require_index_kind(redis_index_kind kind) {
    if (kind == redis_index_kind::none) {
        throw std::invalid_argument("Redis query column is not indexed");
    }
    return kind;
}

// The column of a comparison, IN or BETWEEN node and its first value operand:
// a literal, the IN list or the BETWEEN lower bound.
struct redis_column_comparison final {
    const redis_column_info& column_;
    const redis_predicate_node& operand_;
    redis_index_kind index_kind_;
};

[[nodiscard]] redis_column_comparison column_comparison(const redis_mapping& mapping, std::span<const redis_predicate_node> nodes, const redis_predicate_node& node) {
    if (node.operands_.size() < 2U || nodes[node.operands_[0]].kind_ != node_kind::field) {
        throw std::logic_error("invalid Redis predicate expression");
    }
    const auto& field = nodes[node.operands_[0]];
    validate_entity_prefix(mapping.prefix_, field.entity_prefix_);
    const auto& column = find_column_info(mapping.columns_, field.field_);
    const auto ordinal = static_cast<std::size_t>(&column - mapping.columns_.data());
    return {column, nodes[node.operands_[1]], mapping.column_index_kinds_[ordinal]};
}

[[nodiscard]] bool needs_text_escape(unsigned char ch) noexcept {
    switch (ch) {
        case ',':
        case '.':
        case '<':
        case '>':
        case '{':
        case '}':
        case '[':
        case ']':
        case '"':
        case '\'':
        case ':':
        case ';':
        case '!':
        case '@':
        case '#':
        case '$':
        case '%':
        case '^':
        case '&':
        case '*':
        case '(':
        case ')':
        case '-':
        case '+':
        case '=':
        case '~':
        case '|':
        case '\\':
        case '/':
        case '?':
        case ' ':
        case '\t':
        case '\r':
        case '\n':
            return true;
        default:
            return false;
    }
}

// HASH TAG strings split on commas, trim whitespace and stop at NUL.
// Use only ASCII tokens. Search truncates each token at 4096 bytes, so
// long values use positional chunks and distinguish the last chunk.
constexpr std::size_t tag_chunk_bytes = 2000;

template <typename emit_type>
void visit_tag_chunks(std::string_view raw, emit_type emit) {
    std::array<char, max_decimal_size> digits;
    std::size_t index = 0;
    do {
        const auto chunk = raw.substr(0, tag_chunk_bytes);
        raw.remove_prefix(chunk.size());
        const auto position = index == 0 ? std::string_view{} : format_decimal(digits, index);
        emit(position, chunk, !raw.empty());
        ++index;
    } while (!raw.empty());
}

void append_tag_chunk(std::string& output, std::string_view position, std::string_view chunk, bool more) {
    if (!position.empty()) {
        output.push_back('p');
        output.append(position);
    }
    output.push_back('x');
    append_lower_hex(output, chunk);
    if (more) {
        output.push_back('z');
    }
}

void append_tag_bulk(std::string& output, std::string_view value) {
    std::size_t size = 0;
    visit_tag_chunks(value, [&](std::string_view position, std::string_view chunk, bool more) {
        // Later chunks have a comma separator and a 'p' before the position.
        add_resp_serialized_size(size, 1U + chunk.size() * 2U + (more ? 1U : 0U) + (position.empty() ? 0U : 2U + position.size()));
    });
    append_resp_bulk_prefix(output, size);
    visit_tag_chunks(value, [&](std::string_view position, std::string_view chunk, bool more) {
        if (!position.empty()) {
            output.push_back(',');
        }
        append_tag_chunk(output, position, chunk, more);
    });
    output.append("\r\n");
}

void append_tag_term(std::string& output, std::string_view field, std::string_view value) {
    const bool multiple = value.size() > tag_chunk_bytes;
    if (multiple) {
        output.push_back('(');
    }
    visit_tag_chunks(value, [&](std::string_view position, std::string_view chunk, bool more) {
        if (!position.empty()) {
            output.push_back(' ');
        }
        output.push_back('@');
        output.append(tag_shadow);
        output.append(field);
        output.append(":{");
        append_tag_chunk(output, position, chunk, more);
        output.push_back('}');
    });
    if (multiple) {
        output.push_back(')');
    }
}

void append_escaped_text_phrase(std::string& output, std::string_view raw) {
    if (raw.empty()) {
        throw std::invalid_argument("Redis TEXT predicate value cannot be empty");
    }
    output.push_back('"');
    for (const char ch : raw) {
        if (ch == '"' || ch == '\\') {
            output.push_back('\\');
        }
        output.push_back(ch);
    }
    output.push_back('"');
}

[[nodiscard]] bool is_text_whitespace(unsigned char ch) noexcept {
    return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
}

void append_escaped_text_word(std::string& output, std::string_view token) {
    for (const unsigned char ch : token) {
        if (needs_text_escape(ch)) {
            output.push_back('\\');
        }
        output.push_back(static_cast<char>(ch));
    }
}

void append_escaped_text_tokens(std::string& output, std::string_view raw, bool wrap_prefix, bool wrap_suffix, bool wrap_group_always) {
    if (raw.empty()) {
        throw std::invalid_argument("Redis TEXT query must not be empty");
    }
    auto for_each_token = [raw](auto&& emit) {
        std::size_t pos = 0;
        while (pos < raw.size()) {
            while (pos < raw.size() && is_text_whitespace(static_cast<unsigned char>(raw[pos]))) {
                ++pos;
            }
            const std::size_t start = pos;
            while (pos < raw.size() && !is_text_whitespace(static_cast<unsigned char>(raw[pos]))) {
                ++pos;
            }
            if (pos > start) {
                emit(raw.substr(start, pos - start));
            }
        }
    };
    std::size_t count = 0;
    for_each_token([&](std::string_view) noexcept {
        ++count;
    });
    if (count == 0U) {
        throw std::invalid_argument("Redis TEXT query must contain at least one token");
    }
    const bool group = wrap_group_always || count > 1U;
    if (group) {
        output.push_back('(');
    }
    bool first = true;
    for_each_token([&](std::string_view token) {
        if (!first) {
            output.push_back(' ');
        }
        first = false;
        if (wrap_prefix) {
            output.push_back('*');
        }
        append_escaped_text_word(output, token);
        if (wrap_suffix) {
            output.push_back('*');
        }
    });
    if (group) {
        output.push_back(')');
    }
}

void append_text_term(std::string& output, std::string_view field, std::string_view raw, redis_binary_operator operation) {
    output.reserve(output.size() + 8U + field.size() + raw.size());
    output.push_back('@');
    output.append(field);
    output.push_back(':');
    switch (operation) {
        case redis_binary_operator::equal:
        case redis_binary_operator::not_equal:
            append_escaped_text_phrase(output, raw);
            return;
        case redis_binary_operator::matches:
            append_escaped_text_tokens(output, raw, false, false, true);
            return;
        case redis_binary_operator::starts_with:
            append_escaped_text_tokens(output, raw, false, true, false);
            return;
        case redis_binary_operator::contains:
            append_escaped_text_tokens(output, raw, true, true, false);
            return;
        default:
            throw std::invalid_argument("unsupported Redis TEXT predicate");
    }
}

// `@field:[low high]`; a bound prefixed with '(' is exclusive.
void append_numeric_range(std::string& output, std::string_view field, std::string_view low, std::string_view high) {
    output.reserve(output.size() + 5U + field.size() + low.size() + high.size());
    output.push_back('@');
    output.append(field);
    output.append(":[");
    output.append(low);
    output.push_back(' ');
    output.append(high);
    output.push_back(']');
}

void append_ismissing(std::string& output, std::string_view field, redis_index_kind kind) {
    output.append("ismissing(@");
    if (kind == redis_index_kind::tag) {
        output.append(tag_shadow);
    }
    output.append(field);
    output.push_back(')');
}

void append_presence(std::string& output, std::string_view field, redis_index_kind kind) {
    if (kind == redis_index_kind::numeric) {
        append_numeric_range(output, field, "-inf", "+inf");
        return;
    }
    output.push_back('-');
    append_ismissing(output, field, kind);
}

// `field IS NULL` / `field IS NOT NULL`
void append_null_comparison(std::string& output, std::string_view field, redis_index_kind kind, redis_binary_operator operation, const char* unsupported) {
    if (operation == redis_binary_operator::equal) {
        if (kind == redis_index_kind::numeric) {
            output.push_back('-');
            append_numeric_range(output, field, "-inf", "+inf");
        } else {
            append_ismissing(output, field, kind);
        }
    } else if (operation == redis_binary_operator::not_equal) {
        append_presence(output, field, kind);
    } else {
        throw std::invalid_argument(unsupported);
    }
}

void append_tag_comparison(std::string& output, std::string_view field, const redis_literal& value, redis_column_kind column_kind, redis_binary_operator operation) {
    if (value.kind() == redis_literal_kind::null) {
        append_null_comparison(output, field, redis_index_kind::tag, operation, "unsupported NULL TAG comparison");
        return;
    }
    const auto raw = raw_tag_value(value, column_kind);
    switch (operation) {
        case redis_binary_operator::equal:
            append_tag_term(output, field, raw);
            return;
        case redis_binary_operator::not_equal:
            output.push_back('(');
            append_presence(output, field, redis_index_kind::tag);
            output.append(" -");
            append_tag_term(output, field, raw);
            output.push_back(')');
            return;
        default:
            throw std::invalid_argument("Redis TAG indexes only support equality predicates");
    }
}

void append_text_comparison(std::string& output, std::string_view field, const redis_literal& value, redis_binary_operator operation) {
    if (value.kind() == redis_literal_kind::null) {
        append_null_comparison(output, field, redis_index_kind::text, operation, "unsupported NULL TEXT comparison");
        return;
    }
    if (value.kind() != redis_literal_kind::string) {
        throw std::invalid_argument("Redis TEXT predicate requires a string value");
    }
    const auto raw = value.text();
    if (operation == redis_binary_operator::not_equal) {
        output.push_back('(');
        append_presence(output, field, redis_index_kind::text);
        output.append(" -");
        append_text_term(output, field, raw, redis_binary_operator::equal);
        output.push_back(')');
        return;
    }
    append_text_term(output, field, raw, operation);
}

void append_numeric_comparison(std::string& output, std::string_view field, const redis_literal& value, redis_binary_operator operation) {
    if (value.kind() == redis_literal_kind::null) {
        append_null_comparison(output, field, redis_index_kind::numeric, operation, "unsupported NULL NUMERIC comparison");
        return;
    }
    redis_numeric_bound_buffer number_buffer;
    switch (operation) {
        case redis_binary_operator::equal: {
            const auto number = format_canonical_numeric(number_buffer, value);
            append_numeric_range(output, field, number, number);
            return;
        }
        case redis_binary_operator::not_equal: {
            const auto number = format_canonical_numeric(number_buffer, value);
            output.reserve(output.size() + 23U + field.size() * 2U + number.size() * 2U);
            output.push_back('(');
            append_numeric_range(output, field, "-inf", "+inf");
            output.append(" -");
            append_numeric_range(output, field, number, number);
            output.push_back(')');
            return;
        }
        case redis_binary_operator::less: {
            const auto number = format_canonical_numeric(number_buffer, value, true);
            append_numeric_range(output, field, "-inf", number);
            return;
        }
        case redis_binary_operator::less_equal: {
            const auto number = format_canonical_numeric(number_buffer, value);
            append_numeric_range(output, field, "-inf", number);
            return;
        }
        case redis_binary_operator::greater: {
            const auto number = format_canonical_numeric(number_buffer, value, true);
            append_numeric_range(output, field, number, "+inf");
            return;
        }
        case redis_binary_operator::greater_equal: {
            const auto number = format_canonical_numeric(number_buffer, value);
            append_numeric_range(output, field, number, "+inf");
            return;
        }
        default:
            throw std::invalid_argument("unsupported Redis NUMERIC comparison");
    }
}

// Compiles one predicate tree against one repository mapping.
class redis_query_compiler final {
public:
    redis_query_compiler(const redis_mapping& mapping) noexcept :
        mapping_(mapping) {}

    void append_predicate(std::string& output, const redis_predicate_storage& predicate) const {
        append_expression(output, predicate.nodes_, predicate.nodes_[predicate.root_], 0U);
    }

    void validate_sort_field(std::string_view field) const {
        (void)find_column_info(mapping_.columns_, field);
        if (!mapping_.sortable(field)) {
            throw std::invalid_argument("Redis order column is not sortable");
        }
    }

    [[nodiscard]] std::string sort_field(std::string_view field) const {
        validate_sort_field(field);
        if (mapping_.index_kind(field) == redis_index_kind::tag) {
            return tag_sort_field(field);
        }
        return std::string(field);
    }

private:
    using nodes_type = std::span<const redis_predicate_node>;

    void append_expression(std::string& output, nodes_type nodes, const redis_predicate_node& node, std::size_t depth) const {
        constexpr std::size_t max_depth = 64U;
        if (depth > max_depth) {
            throw std::invalid_argument("Redis predicate nesting is too deep");
        }
        if (node.kind_ == node_kind::between) {
            append_between(output, nodes, node);
            return;
        }
        if (node.kind_ == node_kind::logical_not) {
            if (node.operands_.empty()) {
                throw std::logic_error("invalid Redis predicate expression");
            }
            output.append("-(");
            append_expression(output, nodes, nodes[node.operands_[0]], depth + 1U);
            output.push_back(')');
            return;
        }
        switch (node.binary_) {
            case redis_binary_operator::logical_and:
            case redis_binary_operator::logical_or:
                if (node.operands_.size() < 2U) {
                    throw std::logic_error("invalid Redis predicate expression");
                }
                output.push_back('(');
                append_expression(output, nodes, nodes[node.operands_[0]], depth + 1U);
                output.push_back(node.binary_ == redis_binary_operator::logical_and ? ' ' : '|');
                append_expression(output, nodes, nodes[node.operands_[1]], depth + 1U);
                output.push_back(')');
                return;
            case redis_binary_operator::in:
            case redis_binary_operator::not_in:
                append_in_list(output, nodes, node);
                return;
            default:
                append_comparison(output, nodes, node);
                return;
        }
    }

    void append_comparison(std::string& output, nodes_type nodes, const redis_predicate_node& node) const {
        const auto comparison = column_comparison(mapping_, nodes, node);
        const auto field = comparison.column_.name_;
        const auto& value = comparison.operand_.literal_;
        if (comparison.column_.primary_key_ && comparison.column_.kind_ == redis_column_kind::text && value.kind() == redis_literal_kind::string && value.text().empty()) {
            throw std::invalid_argument("Redis primary key cannot be empty");
        }
        switch (require_index_kind(comparison.index_kind_)) {
            case redis_index_kind::tag:
                append_tag_comparison(output, field, value, comparison.column_.kind_, node.binary_);
                return;
            case redis_index_kind::text:
                append_text_comparison(output, field, value, node.binary_);
                return;
            case redis_index_kind::numeric:
                append_numeric_comparison(output, field, value, node.binary_);
                return;
            default:
                break;
        }
        throw std::invalid_argument("Redis query column has unsupported index kind");
    }

    void append_in_list(std::string& output, nodes_type nodes, const redis_predicate_node& node) const {
        const auto comparison = column_comparison(mapping_, nodes, node);
        const auto field = comparison.column_.name_;
        const auto& items = comparison.operand_.operands_;
        const bool negated = node.binary_ == redis_binary_operator::not_in;
        const auto kind = require_index_kind(comparison.index_kind_);
        if (items.empty() && negated) {
            append_presence(output, field, kind);
            return;
        }
        if (items.empty()) {
            if (kind == redis_index_kind::numeric) {
                append_numeric_range(output, field, "1", "0");
            } else if (kind == redis_index_kind::tag) {
                // No encoded TAG chunk starts with 'n'.
                output.push_back('@');
                output.append(tag_shadow);
                output.append(field);
                output.append(":{n}");
            } else {
                output.push_back('(');
                append_text_term(output, field, "_ruvia_empty", redis_binary_operator::equal);
                output.append(" -");
                append_text_term(output, field, "_ruvia_empty", redis_binary_operator::equal);
                output.push_back(')');
            }
            return;
        }
        output.push_back('(');
        if (negated) {
            append_presence(output, field, kind);
            output.append(" -(");
        }
        for (std::size_t index = 0; index < items.size(); ++index) {
            if (index != 0U) {
                output.push_back('|');
            }
            const auto& value = nodes[items[index]].literal_;
            if (value.kind() == redis_literal_kind::null) {
                throw std::invalid_argument("Redis IN list requires non-null literal values");
            }
            if (comparison.column_.primary_key_ && comparison.column_.kind_ == redis_column_kind::text && value.kind() == redis_literal_kind::string && value.text().empty()) {
                throw std::invalid_argument("Redis primary key cannot be empty");
            }
            if (kind == redis_index_kind::tag) {
                append_tag_term(output, field, raw_tag_value(value, comparison.column_.kind_));
            } else if (kind == redis_index_kind::text) {
                if (value.kind() != redis_literal_kind::string) {
                    throw std::invalid_argument("Redis TEXT IN list requires string values");
                }
                append_text_term(output, field, value.text(), redis_binary_operator::equal);
            } else {
                redis_numeric_bound_buffer number_buffer;
                const auto number = format_canonical_numeric(number_buffer, value);
                append_numeric_range(output, field, number, number);
            }
        }
        output.push_back(')');
        if (negated) {
            output.push_back(')');
        }
    }

    void append_between(std::string& output, nodes_type nodes, const redis_predicate_node& node) const {
        const auto comparison = column_comparison(mapping_, nodes, node);
        if (node.operands_.size() < 3U) {
            throw std::logic_error("invalid Redis predicate expression");
        }
        const auto field = comparison.column_.name_;
        const auto& lower = comparison.operand_.literal_;
        const auto& upper = nodes[node.operands_[2]].literal_;
        if (require_index_kind(comparison.index_kind_) != redis_index_kind::numeric || lower.kind() == redis_literal_kind::null || upper.kind() == redis_literal_kind::null) {
            throw std::invalid_argument("Redis BETWEEN requires a NUMERIC indexed column");
        }
        redis_numeric_bound_buffer low_buffer;
        redis_numeric_bound_buffer high_buffer;
        const auto low = format_canonical_numeric(low_buffer, lower);
        const auto high = format_canonical_numeric(high_buffer, upper);
        append_numeric_range(output, field, low, high);
    }

    const redis_mapping& mapping_;
};

// Written values are our own encodings of numeric columns, so this only
// enforces the exact range RediSearch can index.
void require_exact_numeric_text(std::string_view value) {
    const auto number = parse_finite_float<double>(value);
    if (!number) {
        throw_inexact_redis_number();
    }
    require_redis_exact_number(*number);
}

[[nodiscard]] std::string redis_entity_storage_prefix(std::string_view prefix) {
    std::string result;
    result.reserve(prefix.size() + 1U);
    // ':' separates the namespace from the opaque (possibly binary) id.
    // Escape the escape marker too, so even literal "%3A" is unambiguous.
    for (const char ch : prefix) {
        if (ch == ':') {
            result.append("%3A");
        } else if (ch == '%') {
            result.append("%25");
        } else {
            result.push_back(ch);
        }
    }
    result.push_back(':');
    return result;
}

}  // namespace

redis_mapping normalize_redis_mapping(std::span<const redis_column_info> columns, std::string_view prefix, const redis_repository_config& config) {
    if (prefix.empty()) {
        throw std::invalid_argument("Redis entity prefix cannot be empty");
    }
    if (prefix.find('\0') != std::string_view::npos) {
        throw std::invalid_argument("invalid Redis entity prefix");
    }
    for (const auto& column : columns) {
        if (column.name_.starts_with("__ruvia_")) {
            throw std::invalid_argument("Redis entity column uses reserved __ruvia_ namespace");
        }
    }
    redis_mapping result_value{columns, std::string(prefix), redis_entity_storage_prefix(prefix), std::vector<redis_index_definition>{}, std::vector<redis_index_kind>(columns.size(), redis_index_kind::none)};
    result_value.indexes_.reserve(config.indexes_.size());
    for (const auto& index : config.indexes_) {
        const std::string_view field = index.column_;
        const auto column = std::ranges::find(columns, field, &redis_column_info::name_);
        if (column == columns.end()) {
            throw std::invalid_argument("unknown Redis index column");
        }
        auto& column_index_kind = result_value.column_index_kinds_[static_cast<std::size_t>(column - columns.begin())];
        if (column_index_kind != redis_index_kind::none) {
            throw std::invalid_argument("duplicate Redis index column");
        }
        // Index columns name query fields and shadow hash fields.
        if (!is_safe_identifier(field)) {
            throw std::invalid_argument("invalid Redis index column name");
        }
        require_index_fits_column(index.kind_, column->kind_);
        result_value.indexes_.push_back({std::string(field), index.kind_, index.sortable_});
        column_index_kind = index.kind_;
    }
    return result_value;
}

}  // namespace ruvia::detail

namespace ruvia {

redis_search_mapping::redis_search_mapping(const redis_search_mapping& other) :
    mapping_{other.mapping_.columns_, std::string(other.mapping_.prefix_), std::string(other.mapping_.storage_prefix_), std::vector<detail::redis_index_definition>{}, std::vector<redis_index_kind>(other.mapping_.column_index_kinds_)} {
    mapping_.indexes_.reserve(other.mapping_.indexes_.size());
    for (const auto& index : other.mapping_.indexes_) {
        mapping_.indexes_.push_back({std::string(index.column_), index.kind_, index.sortable_});
    }
}

redis_search_mapping& redis_search_mapping::operator=(const redis_search_mapping& other) {
    if (this != &other) {
        redis_search_mapping replacement(other);
        swap(replacement);
    }
    return *this;
}

redis_search_mapping& redis_search_mapping::operator=(redis_search_mapping&& other) noexcept {
    if (this != &other) {
        swap(other);
    }
    return *this;
}

void redis_search_mapping::swap(redis_search_mapping& other) noexcept {
    std::swap(mapping_.columns_, other.mapping_.columns_);
    mapping_.prefix_.swap(other.mapping_.prefix_);
    mapping_.storage_prefix_.swap(other.mapping_.storage_prefix_);
    mapping_.indexes_.swap(other.mapping_.indexes_);
    mapping_.column_index_kinds_.swap(other.mapping_.column_index_kinds_);
}

void redis_search_mapping::require_valid() const {
    if (mapping_.prefix_.empty()) {
        throw std::logic_error("Redis search mapping has been moved from");
    }
}

redis_compiled_command redis_search_mapping::compile_find(const redis_find_options& options, redis_search_mode mode) const {
    require_valid();
    const auto& mapping = mapping_;
    const detail::redis_query_compiler compiler(mapping);
    const auto offset = options.offset_ ? options.offset_->value() : 0U;
    const auto requested_limit = options.limit_ ? options.limit_->value() : redis_find_default_limit;
    if (!std::in_range<std::int64_t>(offset) || !std::in_range<std::int64_t>(requested_limit)) {
        throw std::invalid_argument("Redis search offset and limit must fit in 64-bit signed range");
    }
    std::uint64_t limit = requested_limit;
    switch (mode) {
        case redis_search_mode::rows:
            break;
        case redis_search_mode::first:
            limit = (std::min)(limit, std::uint64_t{1});
            break;
        case redis_search_mode::count:
            limit = 0;
            break;
        default:
            throw std::invalid_argument("invalid Redis search mode");
    }
    std::optional<std::string> sort_field_name;
    if (options.order_.has_value()) {
        const auto& order = *options.order_;
        if (limit == 0) {
            compiler.validate_sort_field(order.column());
        } else {
            sort_field_name = compiler.sort_field(order.column());
        }
        switch (order.direction()) {
            case order_direction::asc:
            case order_direction::desc:
                break;
            default:
                throw std::invalid_argument("invalid Redis order direction");
        }
    }
    std::vector<std::string_view> selected_fields;
    if (!options.select_.empty()) {
        selected_fields.reserve(options.select_.size());
        for (const auto& item : options.select_.view()) {
            const auto field_name = item.view();
            if (field_name.empty()) {
                throw std::invalid_argument("Redis projection field name must not be empty");
            }
            (void)detail::find_column_info(mapping.columns_, field_name);
            if (std::ranges::find(selected_fields, field_name) != selected_fields.end()) {
                throw std::invalid_argument("duplicate Redis projection field");
            }
            selected_fields.push_back(field_name);
        }
    }
    std::string query;
    if (const auto* predicate = detail::redis_predicate_access::storage(options.where_)) {
        query.reserve(predicate->nodes_.size() * 24U);
        compiler.append_predicate(query, *predicate);
    } else {
        query = "*";
    }
    std::vector<std::string> args;
    args.reserve((sort_field_name.has_value() ? 11U : 8U) + (limit != 0 && !selected_fields.empty() ? 2U + selected_fields.size() : 0U));
    args.emplace_back("FT.SEARCH");
    args.push_back(detail::redis_index_name(mapping.prefix_));
    args.emplace_back(std::move(query));
    args.emplace_back("LIMIT");
    // Redis Search accepts a count-only page only as LIMIT 0 0.
    if (limit == 0) {
        args.emplace_back("0");
        args.emplace_back("0");
    } else {
        std::string encoded_offset, encoded_limit;
        append_decimal(encoded_offset, offset);
        append_decimal(encoded_limit, limit);
        args.emplace_back(std::move(encoded_offset));
        args.emplace_back(std::move(encoded_limit));
    }
    if (limit != 0 && !selected_fields.empty()) {
        args.emplace_back("RETURN");
        std::string encoded_return_count;
        append_decimal(encoded_return_count, selected_fields.size());
        args.emplace_back(std::move(encoded_return_count));
        for (const auto field_name : selected_fields) {
            args.emplace_back(field_name);
        }
    }
    if (sort_field_name.has_value()) {
        args.emplace_back("SORTBY");
        args.push_back(std::move(*sort_field_name));
        args.emplace_back(options.order_->direction() == order_direction::asc ? "ASC" : "DESC");
    }
    args.emplace_back("DIALECT");
    args.emplace_back("2");
    return redis_compiled_command(std::move(args));
}

redis_compiled_command redis_search_mapping::compile_create_index() const {
    require_valid();
    const auto& mapping = mapping_;
    // A mapping without indexes is valid for key-based access only.
    if (mapping.indexes_.empty()) {
        throw std::invalid_argument("Redis repository requires at least one index column");
    }
    std::size_t arg_count = 8U;
    for (const auto& definition : mapping.indexes_) {
        switch (definition.kind_) {
            case redis_index_kind::tag:
                arg_count += definition.sortable_ ? 10U : 4U;
                break;
            case redis_index_kind::text:
                arg_count += definition.sortable_ ? 4U : 3U;
                break;
            case redis_index_kind::numeric:
                arg_count += definition.sortable_ ? 3U : 2U;
                break;
            case redis_index_kind::none:
                break;
        }
    }
    std::vector<std::string> args;
    args.reserve(arg_count);
    args.emplace_back("FT.CREATE");
    args.push_back(detail::redis_index_name(mapping.prefix_));
    args.emplace_back("ON");
    args.emplace_back("HASH");
    args.emplace_back("PREFIX");
    args.emplace_back("1");
    args.emplace_back(mapping.storage_prefix_);
    args.emplace_back("SCHEMA");
    for (const auto& definition : mapping.indexes_) {
        switch (definition.kind_) {
            case redis_index_kind::tag:
                args.emplace_back(detail::tag_shadow).append(definition.column_);
                args.emplace_back("TAG");
                args.emplace_back("CASESENSITIVE");
                args.emplace_back("INDEXMISSING");
                if (definition.sortable_) {
                    // Sort the raw value under a separate name. RETURN <column>
                    // must load the original bytes, not a normalized sort key.
                    args.emplace_back(definition.column_);
                    args.emplace_back("AS");
                    args.push_back(detail::tag_sort_field(definition.column_));
                    args.emplace_back("TAG");
                    args.emplace_back("SORTABLE");
                    args.emplace_back("NOINDEX");
                }
                break;
            case redis_index_kind::text:
                args.emplace_back(definition.column_);
                args.emplace_back("TEXT");
                if (definition.sortable_) {
                    args.emplace_back("SORTABLE");
                }
                args.emplace_back("INDEXMISSING");
                break;
            case redis_index_kind::numeric:
                args.emplace_back(definition.column_);
                args.emplace_back("NUMERIC");
                if (definition.sortable_) {
                    args.emplace_back("SORTABLE");
                }
                break;
            case redis_index_kind::none:
                break;
        }
    }
    return redis_compiled_command(std::move(args));
}

redis_compiled_command redis_search_mapping::compile_drop_index() const {
    require_valid();
    std::vector<std::string> args;
    args.reserve(2U);
    args.emplace_back("FT.DROPINDEX");
    args.push_back(detail::redis_index_name(mapping_.prefix_));
    return redis_compiled_command(std::move(args));
}

}  // namespace ruvia

namespace ruvia::detail {

std::optional<std::string_view> redis_primary_key(const redis_mapping& mapping, const redis_predicate& predicate, std::span<char, redis_scalar_scratch_size> scratch) {
    const auto* storage = redis_predicate_access::storage(predicate);
    if (storage == nullptr) {
        return std::nullopt;
    }
    const auto& root = storage->nodes_[storage->root_];
    if (root.kind_ != node_kind::binary || root.binary_ != redis_binary_operator::equal) {
        return std::nullopt;
    }
    const auto comparison = column_comparison(mapping, storage->nodes_, root);
    if (!comparison.column_.primary_key_) {
        return std::nullopt;
    }
    const auto& value = comparison.operand_.literal_;
    if (value.kind() == redis_literal_kind::null) {
        throw std::invalid_argument("Redis primary key cannot be NULL");
    }
    const auto result_value = canonical_primary_key(value, comparison.column_.kind_, scratch);
    if (result_value.empty()) {
        throw std::invalid_argument("Redis primary key cannot be empty");
    }
    return result_value;
}

namespace {

void consume_write_arg(std::size_t& remaining_args) {
    if (remaining_args == 0) {
        throw std::logic_error("unexpected Redis write argument count");
    }
    --remaining_args;
}

}  // namespace

redis_orm_write_builder::redis_orm_write_builder(std::string_view storage_prefix, std::string_view id, std::string_view mode, redis_write_options options, std::size_t required_count, std::size_t mutation_arguments) {
    if (id.empty()) {
        throw std::invalid_argument("Redis entity ID must not be empty");
    }
    std::int64_t ttl_ms = 0;
    if (options.ttl_) {
        if (options.persist_ || options.ttl_->value().count() <= 0) {
            throw std::invalid_argument("entity TTL must be positive, at most 2^53-1 milliseconds, and cannot combine with persist");
        }
        ttl_ms = ceil_milliseconds(options.ttl_->value()).count();
        if (ttl_ms <= 0 || ttl_ms > 9007199254740991LL) {
            throw std::invalid_argument("entity TTL must be positive, at most 2^53-1 milliseconds, and cannot combine with persist");
        }
    }
    if (id.size() > (std::numeric_limits<std::size_t>::max)() - storage_prefix.size()) {
        throw std::length_error("redis RESP command is too large");
    }
    std::size_t total_args = 8;
    add_resp_serialized_size(total_args, required_count);
    add_resp_serialized_size(total_args, mutation_arguments);
    remaining_args_ = total_args - 2;

    std::size_t estimated_tail_bytes = 64U;
    add_resp_serialized_size(estimated_tail_bytes, storage_prefix.size() + id.size());
    add_resp_serialized_size(estimated_tail_bytes, required_count <= (std::numeric_limits<std::size_t>::max)() / 24U ? required_count * 24U : (std::numeric_limits<std::size_t>::max)());
    add_resp_serialized_size(estimated_tail_bytes, mutation_arguments <= (std::numeric_limits<std::size_t>::max)() / 24U ? mutation_arguments * 24U : (std::numeric_limits<std::size_t>::max)());
    call_ = begin_redis_evalsha(redis_orm_write_script().sha1(), {.argument_count_ = total_args, .tail_capacity_ = estimated_tail_bytes});

    append_arg("1");
    consume_write_arg(remaining_args_);
    append_prefixed_resp_bulk(call_.evalsha_wire_, storage_prefix, id);
    append_arg(mode);
    append_arg(options.ttl_ ? "expire" : (options.persist_ ? "persist" : "keep"));
    if (options.ttl_) {
        std::array<char, max_decimal_size> ttl_scratch{};
        append_arg(format_decimal(ttl_scratch, ttl_ms));
    } else {
        append_arg("0");
    }
}

void redis_orm_write_builder::append_arg(std::string_view value) {
    consume_write_arg(remaining_args_);
    append_resp_bulk(call_.evalsha_wire_, value);
}

void redis_orm_write_builder::append_field(std::string_view field, std::optional<std::string_view> value, redis_column_kind column_kind, bool numeric_index) {
    if (value && numeric_index) {
        require_exact_numeric_text(*value);
    }
    const std::string_view op = value ? "s" : "d";
    append_arg(op);
    append_arg(field);
    append_arg(value.value_or(std::string_view{}));
    if (redis_has_tag_shadow(column_kind)) {
        append_arg(op);
        consume_write_arg(remaining_args_);
        append_prefixed_resp_bulk(call_.evalsha_wire_, tag_shadow, field);
        if (value) {
            consume_write_arg(remaining_args_);
            append_tag_bulk(call_.evalsha_wire_, *value);
        } else {
            append_arg({});
        }
    }
}

redis_encoded_script_call redis_orm_write_builder::finish() && {
    if (remaining_args_ != 0) {
        throw std::logic_error("unexpected Redis write argument count");
    }
    return std::move(call_);
}

redis_literal::redis_literal(std::nullptr_t) noexcept {}

redis_literal::redis_literal(std::string_view value) :
    storage_(std::in_place_type<std::string>, value) {}

redis_literal::redis_literal(const char* value) :
    redis_literal(value ? std::string_view(value) : throw std::invalid_argument("Redis predicate text must not be null")) {}

redis_literal::redis_literal(const string& value) :
    redis_literal(value.view()) {}

redis_literal::redis_literal(const bytes& value) :
    redis_literal(as_chars(value.view())) {}

redis_literal::redis_literal(byte_view value) :
    redis_literal(as_chars(value)) {}

redis_literal::redis_literal(const uuid& value) :
    storage_(std::in_place_type<std::string>, value.to_string()) {}

redis_literal::redis_literal(const decimal& value) :
    storage_(std::in_place_type<std::string>, value.to_string()) {}

redis_literal::redis_literal(civil_date value) {
    std::string rendered;
    rendered.reserve(10);
    append_civil_date(rendered, value);
    storage_.emplace<std::string>(std::move(rendered));
}

redis_literal_kind redis_literal::kind() const noexcept {
    return static_cast<redis_literal_kind>(storage_.index());
}

std::string_view redis_literal::text() const& noexcept {
    return std::get<std::string>(storage_);
}

std::int64_t redis_literal::signed_value() const noexcept {
    return std::get<std::int64_t>(storage_);
}

std::uint64_t redis_literal::unsigned_value() const noexcept {
    return std::get<std::uint64_t>(storage_);
}

double redis_literal::real_value() const noexcept {
    return std::get<double>(storage_);
}

bool redis_literal::boolean_value() const noexcept {
    return std::get<bool>(storage_);
}

redis_predicate_node::redis_predicate_node(kind_type kind) noexcept :
    kind_(kind) {}

redis_predicate_node::redis_predicate_node(redis_literal&& value) noexcept :
    kind_(kind_type::literal),
    literal_(std::move(value)) {}

redis_predicate_node::redis_predicate_node(const redis_predicate_node& other, std::size_t offset) :
    kind_(other.kind_),
    binary_(other.binary_),
    field_(other.field_),
    entity_prefix_(other.entity_prefix_),
    literal_(other.literal_),
    operands_(other.operands_) {
    for (auto& operand : operands_) {
        operand += offset;
    }
}

redis_predicate_storage::redis_predicate_storage(std::size_t initial_capacity) {
    if (initial_capacity != 0) {
        nodes_.reserve(initial_capacity);
    }
}

std::size_t redis_predicate_storage::add(redis_predicate_node::kind_type kind) {
    nodes_.emplace_back(kind);
    return nodes_.size() - 1;
}

redis_index_kind redis_mapping::index_kind(std::string_view column) const noexcept {
    for (const auto& index : indexes_) {
        if (index.column_ == column) {
            return index.kind_;
        }
    }
    return redis_index_kind{};
}

bool redis_mapping::sortable(std::string_view column) const noexcept {
    for (const auto& index : indexes_) {
        if (index.column_ == column) {
            return index.sortable_;
        }
    }
    return false;
}

}  // namespace ruvia::detail

namespace ruvia {

redis_predicate::redis_predicate(const redis_predicate& other) {
    if (other.storage_) {
        storage_ = std::make_unique<detail::redis_predicate_storage>(*other.storage_);
    }
}

redis_predicate& redis_predicate::operator=(const redis_predicate& other) {
    if (this != &other) {
        *this = redis_predicate(other);
    }
    return *this;
}

bool redis_predicate::empty() const noexcept {
    return storage_ == nullptr;
}

redis_predicate& redis_predicate::and_where(const redis_predicate& other) & {
    return combine(detail::redis_binary_operator::logical_and, other);
}

redis_predicate&& redis_predicate::and_where(const redis_predicate& other) && {
    return std::move(and_where(other));
}

redis_predicate& redis_predicate::or_where(const redis_predicate& other) & {
    return combine(detail::redis_binary_operator::logical_or, other);
}

redis_predicate&& redis_predicate::or_where(const redis_predicate& other) && {
    return std::move(or_where(other));
}

redis_predicate operator&&(redis_predicate left, const redis_predicate& right) {
    left.append(detail::redis_binary_operator::logical_and, right);
    return left;
}

redis_predicate operator||(redis_predicate left, const redis_predicate& right) {
    left.append(detail::redis_binary_operator::logical_or, right);
    return left;
}

redis_predicate redis_predicate::operator!() const {
    if (empty()) {
        throw std::invalid_argument("cannot negate an empty Redis predicate");
    }
    redis_predicate result(*this);
    auto& storage = *result.storage_;
    const auto operand = storage.root_;
    storage.root_ = storage.add(detail::redis_predicate_node::kind_type::logical_not);
    storage.nodes_[storage.root_].operands_ = {operand};
    return result;
}

redis_predicate redis_predicate::create(std::size_t initial_capacity) {
    redis_predicate result;
    result.storage_ = std::make_unique<detail::redis_predicate_storage>(initial_capacity);
    return result;
}

redis_predicate& redis_predicate::combine(detail::redis_binary_operator operation, const redis_predicate& other) {
    if (other.empty()) {
        throw std::invalid_argument("cannot combine empty Redis predicates");
    }
    if (empty()) {
        *this = other;
    } else {
        append(operation, other);
    }
    return *this;
}

void redis_predicate::append(detail::redis_binary_operator operation, const redis_predicate& right) {
    if (empty() || right.empty()) {
        throw std::invalid_argument("cannot combine empty Redis predicates");
    }
    auto& storage = *storage_;
    const auto left_root = storage.root_;
    const auto offset = storage.nodes_.size();
    const auto right_root = right.storage_->root_ + offset;
    const auto count = right.storage_->nodes_.size();
    detail::redis_predicate_node root_node(detail::redis_predicate_node::kind_type::binary);
    root_node.binary_ = operation;
    root_node.operands_ = {left_root, right_root};
    storage.nodes_.reserve(offset + count + 1);
    try {
        for (std::size_t index = 0; index < count; ++index) {
            storage.nodes_.emplace_back(right.storage_->nodes_[index], offset);
        }
        storage.nodes_.push_back(std::move(root_node));
    } catch (...) {
        while (storage.nodes_.size() > offset) {
            storage.nodes_.pop_back();
        }
        throw;
    }
    storage.root_ = storage.nodes_.size() - 1;
}

}  // namespace ruvia
