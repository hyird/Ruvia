#include "db_query_cache.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

#include "ruvia/binary_text_encoding.h"
#include "ruvia/crypto.h"
#include "ruvia/db_executor.h"
#include "ruvia/decimal_text.h"
#include "ruvia/failure_report.h"
#include "ruvia/server_observation.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/worker_timer.h"

#ifdef RUVIA_ENABLE_REDIS
#include "redis_codec.h"
#include "redis_pool.h"
#include "ruvia/redis_executor.h"
#endif

namespace ruvia::detail {

task<db_rows> db_cache_query::operator()(operation_options options) && {
    return query_db_backend(backend_, std::move(sql_), std::move(params_), options, nullptr, policy_);
}

namespace {

constexpr std::string_view db_cache_entry_magic = "RUVIAQC\x03";
constexpr std::string_view cache_prefix = "ruvia:qc:";
constexpr std::string_view global_generation_tag = "__global__";
// Keep generation counters shared across deployments, but never read an
// entry written by a deployment with different wire/dependency semantics.
constexpr std::string_view id_entry_prefix = "v3:id:";
constexpr std::string_view sql_entry_prefix = "v3:sql:";
constexpr std::size_t digest_text_bytes = 2 * sha256_digest_size;
constexpr char db_cache_row_marker = '\2';

enum class cache_cell_tag : char {
    null_value = 0,
    wire_text = 1,
    signed_int = 2,
    unsigned_int = 3,
    float64 = 4,
    float32 = 5,
    boolean = 6,
    wire_bytes = 7,
    date = 8,
    timestamp = 9,
    uuid = 10,
    decimal = 11,
};

struct cache_entry_size final {
    void add(std::size_t bytes) {
        if (bytes > (std::numeric_limits<std::size_t>::max)() - size_) {
            throw std::length_error("database query cache entry is too large");
        }
        size_ += bytes;
    }

    void append(std::string_view bytes) {
        add(bytes.size());
    }

    void push_back(char) {
        add(1);
    }

    std::size_t size_{0};
};

template <typename output_type, typename read_type>
void cache_integer(output_type& out, read_type read) {
    using integer_type = std::invoke_result_t<read_type>;
    if constexpr (std::is_same_v<output_type, cache_entry_size>) {
        out.add(sizeof(integer_type));
    } else {
        const auto value = read();
        std::array<char, sizeof(integer_type)> encoded;
        for (std::size_t index = 0; index < encoded.size(); ++index) {
            encoded[index] = static_cast<char>((value >> (index * 8)) & 255);
        }
        out.append(encoded.data(), encoded.size());
    }
}

template <typename output_type>
void cache_text(output_type& out, std::string_view value) {
    cache_integer(out, [value] {
        return static_cast<std::uint64_t>(value.size());
    });
    out.append(value);
}

struct reader final {
    std::string_view bytes_;

    template <typename integer_type>
    std::optional<integer_type> number() noexcept {
        if (bytes_.size() < sizeof(integer_type)) {
            return std::nullopt;
        }
        integer_type value = 0;
        for (unsigned index = 0; index < sizeof(integer_type); ++index) {
            value |= integer_type(static_cast<unsigned char>(bytes_[index])) << (index * 8);
        }
        bytes_.remove_prefix(sizeof(integer_type));
        return value;
    }

    std::optional<char> byte() noexcept {
        if (bytes_.empty()) {
            return std::nullopt;
        }
        const char value = bytes_.front();
        bytes_.remove_prefix(1);
        return value;
    }

    std::optional<std::string_view> text() noexcept {
        const auto size = number<std::uint64_t>();
        if (!size.has_value() || *size > bytes_.size()) {
            return std::nullopt;
        }
        if (*size == 0) {
            return std::string_view("");
        }
        auto result_value = bytes_.substr(0, static_cast<std::size_t>(*size));
        bytes_.remove_prefix(static_cast<std::size_t>(*size));
        return result_value;
    }
};

[[nodiscard]] std::string make_id_key_from_hex(std::string_view prefix, db_cache_shape shape, std::string_view digest_hex) {
    const auto shape_tag = db_cache_shape_tag(shape);
    std::string result;
    result.reserve(prefix.size() + id_entry_prefix.size() + shape_tag.size() + 1 + digest_hex.size());
    result.append(prefix).append(id_entry_prefix).append(shape_tag).push_back(':');
    result.append(digest_hex);
    return result;
}

[[nodiscard]] std::string make_id_key(std::string_view prefix, db_cache_shape shape, const sha256_digest& hash) {
    std::array<char, digest_text_bytes> hex{};
    (void)encode_lower_hex(hex, hash);
    return make_id_key_from_hex(prefix, shape, std::string_view(hex.data(), hex.size()));
}

void digest_text(sha256& digest, std::string_view value) {
    digest.update_u64_le(value.size());
    digest.update(value);
}

void digest_bytes(sha256& digest, byte_view value) {
    digest.update_u64_le(value.size());
    digest.update(value);
}

template <typename output_type>
void encode_cell(const db_field& field, output_type& out) {
    const auto kind = db_result_access::cell_kind(field);
    switch (kind) {
        case db_cell_kind::null_value:
            out.push_back(static_cast<char>(cache_cell_tag::null_value));
            return;
        case db_cell_kind::wire_text:
            out.push_back(static_cast<char>(cache_cell_tag::wire_text));
            cache_text(out, *field.raw_text());
            return;
        case db_cell_kind::wire_bytes:
            out.push_back(static_cast<char>(cache_cell_tag::wire_bytes));
            cache_text(out, as_chars(*field.raw_bytes()));
            return;
        case db_cell_kind::boolean: {
            out.push_back(static_cast<char>(cache_cell_tag::boolean));
            const auto& slot = db_result_access::cell_slot(field);
            cache_integer(out, [&slot] {
                return static_cast<std::uint8_t>(slot.primary_ != 0 ? 1U : 0U);
            });
            return;
        }
        case db_cell_kind::signed_int: {
            out.push_back(static_cast<char>(cache_cell_tag::signed_int));
            const auto& slot = db_result_access::cell_slot(field);
            cache_integer(out, [&slot] {
                return slot.primary_;
            });
            return;
        }
        case db_cell_kind::unsigned_int: {
            out.push_back(static_cast<char>(cache_cell_tag::unsigned_int));
            const auto& slot = db_result_access::cell_slot(field);
            cache_integer(out, [&slot] {
                return slot.primary_;
            });
            return;
        }
        case db_cell_kind::float32: {
            out.push_back(static_cast<char>(cache_cell_tag::float32));
            const auto& slot = db_result_access::cell_slot(field);
            cache_integer(out, [&slot] {
                return static_cast<std::uint32_t>(slot.primary_);
            });
            return;
        }
        case db_cell_kind::float64: {
            out.push_back(static_cast<char>(cache_cell_tag::float64));
            const auto& slot = db_result_access::cell_slot(field);
            cache_integer(out, [&slot] {
                return slot.primary_;
            });
            return;
        }
        case db_cell_kind::date: {
            out.push_back(static_cast<char>(cache_cell_tag::date));
            const auto& slot = db_result_access::cell_slot(field);
            cache_integer(out, [&slot] {
                return static_cast<std::uint32_t>(slot.primary_);
            });
            cache_integer(out, [&slot] {
                return slot.secondary_;
            });
            return;
        }
        case db_cell_kind::timestamp: {
            out.push_back(static_cast<char>(cache_cell_tag::timestamp));
            const auto& slot = db_result_access::cell_slot(field);
            cache_integer(out, [&slot] {
                return slot.primary_;
            });
            out.push_back(static_cast<char>(slot.secondary_));
            return;
        }
        case db_cell_kind::uuid:
            out.push_back(static_cast<char>(cache_cell_tag::uuid));
            cache_text(out, as_chars(*field.raw_bytes()));
            return;
        case db_cell_kind::decimal: {
            out.push_back(static_cast<char>(cache_cell_tag::decimal));
            const auto& slot = db_result_access::cell_slot(field);
            const auto& dec = db_result_access::cell_storage(field).decimals_.at(static_cast<std::size_t>(slot.primary_));
            std::array<char, decimal::max_text_size> text_buf{};
            cache_text(out, dec.format_to(text_buf));
            return;
        }
    }
}

template <typename output_type>
void encode_db_cache_entry(
    std::span<const std::string> generation_keys,
    std::span<const std::uint64_t> generations,
    const db_rows& rows,
    output_type& out) {
    const auto names = rows.column_names();
    out.append(db_cache_entry_magic);
    cache_integer(out, [&generation_keys] {
        return static_cast<std::uint32_t>(generation_keys.size());
    });
    for (std::size_t i = 0; i < generation_keys.size(); ++i) {
        cache_text(out, generation_keys[i]);
        cache_integer(out, [&generations, i] {
            return generations[i];
        });
    }
    cache_integer(out, [&rows] {
        return static_cast<std::uint64_t>(rows.size());
    });
    cache_integer(out, [names] {
        return static_cast<std::uint64_t>(names.size());
    });
    for (const auto& name : names) {
        cache_text(out, name);
    }
    for (const auto row : rows) {
        if constexpr (std::is_same_v<output_type, cache_entry_size>) {
            if (row.size() != names.size()) {
                throw conversion_error(conversion_error::code_type::invalid_format, "invalid database query cache entry");
            }
        }
        out.push_back(db_cache_row_marker);
        for (std::size_t index = 0; index < row.size(); ++index) {
            encode_cell(row[index], out);
        }
    }
}

[[nodiscard]] bool read_cached_cell(reader& reader_value, db_rows_storage& storage) {
    const auto tag_byte = reader_value.byte();
    if (!tag_byte.has_value()) {
        return false;
    }
    switch (static_cast<cache_cell_tag>(*tag_byte)) {
        case cache_cell_tag::null_value:
            db_result_access::append_null(storage);
            return true;
        case cache_cell_tag::wire_text:
            if (const auto value = reader_value.text()) {
                db_result_access::append_text(storage, *value);
                return true;
            }
            return false;
        case cache_cell_tag::signed_int:
            if (const auto value = reader_value.number<std::uint64_t>()) {
                db_result_access::append_signed(storage, static_cast<std::int64_t>(*value));
                return true;
            }
            return false;
        case cache_cell_tag::unsigned_int:
            if (const auto value = reader_value.number<std::uint64_t>()) {
                db_result_access::append_unsigned(storage, *value);
                return true;
            }
            return false;
        case cache_cell_tag::float64:
            if (const auto value = reader_value.number<std::uint64_t>()) {
                db_result_access::append_double(storage, std::bit_cast<double>(*value));
                return true;
            }
            return false;
        case cache_cell_tag::float32:
            if (const auto value = reader_value.number<std::uint32_t>()) {
                db_result_access::append_float(storage, std::bit_cast<float>(*value));
                return true;
            }
            return false;
        case cache_cell_tag::boolean:
            if (const auto flag = reader_value.byte(); flag == '\0' || flag == '\1') {
                db_result_access::append_bool(storage, *flag == '\1');
                return true;
            }
            return false;
        case cache_cell_tag::wire_bytes:
            if (const auto value = reader_value.text()) {
                db_result_access::append_bytes(storage, as_bytes(*value));
                return true;
            }
            return false;
        case cache_cell_tag::date: {
            const auto year = reader_value.number<std::uint32_t>();
            const auto md = reader_value.number<std::uint32_t>();
            if (!year.has_value() || !md.has_value()) {
                return false;
            }
            const auto month = static_cast<unsigned>((*md >> 8) & 0xFFU);
            const auto day = static_cast<unsigned>(*md & 0xFFU);
            const civil_date ymd{std::chrono::year{static_cast<int>(static_cast<std::int32_t>(*year))}, std::chrono::month{month}, std::chrono::day{day}};
            if (!ymd.ok()) {
                return false;
            }
            db_result_access::append_date(storage, ymd);
            return true;
        }
        case cache_cell_tag::timestamp: {
            const auto value = reader_value.number<std::uint64_t>();
            const auto digits = reader_value.byte();
            if (value && digits && static_cast<unsigned char>(*digits) <= 6) {
                db_result_access::append_timestamp(storage, utc_microseconds(std::chrono::microseconds(static_cast<std::int64_t>(*value))), static_cast<unsigned char>(*digits));
                return true;
            }
            return false;
        }
        case cache_cell_tag::uuid:
            if (const auto value = reader_value.text(); value && value->size() == 16) {
                db_result_access::append_uuid(storage, as_bytes(*value));
                return true;
            }
            return false;
        case cache_cell_tag::decimal:
            if (const auto value = reader_value.text()) {
                if (const auto parsed = decimal::try_parse(*value)) {
                    db_result_access::append_decimal(storage, *parsed);
                    return true;
                }
            }
            return false;
    }
    return false;
}

struct decoded_cache_entry final {
    bool tags_match_;
    std::vector<std::uint64_t> generations_;
    db_rows rows_;
};

[[nodiscard]] std::optional<decoded_cache_entry> decode_db_cache_entry(std::string_view raw_bytes, std::span<const std::string> expected_tags) {
    if (!raw_bytes.starts_with(db_cache_entry_magic)) {
        return std::nullopt;
    }
    reader reader_value{raw_bytes.substr(db_cache_entry_magic.size())};
    const auto gen_count = reader_value.number<std::uint32_t>();
    if (!gen_count.has_value() || *gen_count > reader_value.bytes_.size() / 16) {
        return std::nullopt;
    }
    bool tags_match = *gen_count == expected_tags.size();
    std::vector<std::uint64_t> gens;
    gens.reserve(*gen_count);
    for (std::uint32_t i = 0; i < *gen_count; ++i) {
        const auto gk = reader_value.text();
        const auto gv = reader_value.number<std::uint64_t>();
        if (!gk.has_value() || gk->empty() || !gv.has_value()) {
            return std::nullopt;
        }
        tags_match = tags_match && *gk == expected_tags[i];
        gens.push_back(*gv);
    }

    const auto count = reader_value.number<std::uint64_t>();
    const auto columns = reader_value.number<std::uint64_t>();
    if (!count.has_value() || !columns.has_value() || !std::in_range<std::size_t>(*columns) || !std::in_range<std::size_t>(*count) || *columns > reader_value.bytes_.size() / 8) {
        return std::nullopt;
    }
    auto result_value = db_result_access::make_result();
    auto& storage = db_result_access::storage(result_value);
    storage.column_names_.reserve(static_cast<std::size_t>(*columns));
    for (std::uint64_t index = 0; index < *columns; ++index) {
        const auto name = reader_value.text();
        if (!name.has_value()) {
            return std::nullopt;
        }
        storage.column_names_.emplace_back(*name);
    }
    if (*count > reader_value.bytes_.size() / (*columns + 1)) {
        return std::nullopt;
    }
    db_result_access::reserve_result(storage, static_cast<std::size_t>(*count), static_cast<std::size_t>(*columns));
    for (std::uint64_t row_index = 0; row_index < *count; ++row_index) {
        if (reader_value.byte() != db_cache_row_marker) {
            return std::nullopt;
        }
        for (std::uint64_t index = 0; index < *columns; ++index) {
            if (!read_cached_cell(reader_value, storage)) {
                return std::nullopt;
            }
        }
        db_result_access::finish_row(storage);
    }
    if (!reader_value.bytes_.empty()) {
        return std::nullopt;
    }
    db_result_access::finalize_columns(storage);
    return decoded_cache_entry{tags_match, std::move(gens), std::move(result_value)};
}

// --- Lightweight SQL Lexical Scanner for Read/Write Table Tags ---

struct sql_token final {
    enum class kind_type : std::uint8_t {
        eof,
        word,
        quoted_identifier,
        punct,
    };
    kind_type kind_{kind_type::eof};
    std::string_view text_{};
    char quote_{'\0'};
};

[[nodiscard]] bool is_sql_ident_start(char ch) noexcept {
    const auto byte = static_cast<unsigned char>(ch);
    return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') || byte == '_' || byte >= 0x80;
}

[[nodiscard]] bool is_sql_ident_char(char ch) noexcept {
    const auto byte = static_cast<unsigned char>(ch);
    return is_sql_ident_start(ch) || (byte >= '0' && byte <= '9') || byte == '$';
}

[[nodiscard]] char ascii_lower(char ch) noexcept {
    return (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch;
}

[[nodiscard]] bool ascii_iequals(std::string_view left, std::string_view right) noexcept {
    if (left.size() != right.size()) {
        return false;
    }
    for (std::size_t i = 0; i < left.size(); ++i) {
        if (ascii_lower(left[i]) != ascii_lower(right[i])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] sql_token next_sql_token(std::string_view& sql, bool* saw_ambiguous = nullptr) noexcept {
    while (!sql.empty()) {
        const char ch = sql.front();
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == '\f' || ch == '\v') {
            sql.remove_prefix(1);
            continue;
        }
        if (ch == '-' && sql.size() >= 2 && sql[1] == '-') {
            const auto nl = sql.find('\n');
            sql = (nl == std::string_view::npos) ? std::string_view{} : sql.substr(nl + 1);
            continue;
        }
        if (ch == '#' && (sql.size() == 1 || (sql[1] != '>' && sql[1] != '-'))) {
            const auto nl = sql.find('\n');
            sql = (nl == std::string_view::npos) ? std::string_view{} : sql.substr(nl + 1);
            continue;
        }
        if (ch == '/' && sql.size() >= 2 && sql[1] == '*') {
            const bool executable = sql.starts_with("/*!") || sql.starts_with("/*M!");
            std::size_t depth = 1;
            std::size_t pos = 2;
            while (pos + 1 < sql.size() && depth > 0) {
                if (sql[pos] == '/' && sql[pos + 1] == '*') {
                    ++depth;
                    pos += 2;
                } else if (sql[pos] == '*' && sql[pos + 1] == '/') {
                    --depth;
                    pos += 2;
                } else {
                    ++pos;
                }
            }
            if (depth > 0) {
                sql = {};
                if (saw_ambiguous != nullptr) {
                    *saw_ambiguous = true;
                }
                return {sql_token::kind_type::eof, {}};
            }
            sql = sql.substr(pos);
            if (executable && saw_ambiguous != nullptr) {
                *saw_ambiguous = true;
            }
            continue;
        }
        if ((ch == 'E' || ch == 'e') && sql.size() >= 2 && sql[1] == '\'') {
            sql.remove_prefix(2);
            bool closed = false;
            while (!sql.empty()) {
                if (sql.front() == '\\' && sql.size() >= 2) {
                    sql.remove_prefix(2);
                } else if (sql.front() == '\'') {
                    sql.remove_prefix(1);
                    if (!sql.empty() && sql.front() == '\'') {
                        sql.remove_prefix(1);
                        continue;
                    }
                    closed = true;
                    break;
                } else {
                    sql.remove_prefix(1);
                }
            }
            if (!closed && saw_ambiguous != nullptr) {
                *saw_ambiguous = true;
            }
            continue;
        }
        if ((ch == 'U' || ch == 'u') && sql.size() >= 3 && sql[1] == '&' && (sql[2] == '\'' || sql[2] == '"')) {
            const char quote = sql[2];
            sql.remove_prefix(3);
            while (!sql.empty()) {
                if (sql.front() == quote) {
                    sql.remove_prefix(1);
                    if (!sql.empty() && sql.front() == quote) {
                        sql.remove_prefix(1);
                        continue;
                    }
                    break;
                }
                sql.remove_prefix(1);
            }
            std::string_view probe = sql;
            while (!probe.empty() && (probe.front() == ' ' || probe.front() == '\t' || probe.front() == '\r' || probe.front() == '\n' || probe.front() == '\f' || probe.front() == '\v')) {
                probe.remove_prefix(1);
            }
            if (probe.size() >= 8 && ascii_iequals(probe.substr(0, 7), "UESCAPE") && !is_sql_ident_char(probe[7])) {
                probe.remove_prefix(7);
                while (!probe.empty() && (probe.front() == ' ' || probe.front() == '\t' || probe.front() == '\r' || probe.front() == '\n' || probe.front() == '\f' || probe.front() == '\v')) {
                    probe.remove_prefix(1);
                }
                if (!probe.empty() && probe.front() == '\'') {
                    probe.remove_prefix(1);
                    while (!probe.empty()) {
                        if (probe.front() == '\'') {
                            probe.remove_prefix(1);
                            if (!probe.empty() && probe.front() == '\'') {
                                probe.remove_prefix(1);
                                continue;
                            }
                            break;
                        }
                        probe.remove_prefix(1);
                    }
                    sql = probe;
                }
            }
            if (saw_ambiguous != nullptr) {
                *saw_ambiguous = true;
            }
            if (quote == '\'') {
                continue;
            }
            return {sql_token::kind_type::punct, "&", '\0'};
        }
        if (ch == '\'') {
            sql.remove_prefix(1);
            bool closed = false;
            std::size_t trailing_backslashes = 0;
            bool backslash_quote = false;
            while (!sql.empty()) {
                if (sql.front() == '\'') {
                    const bool odd_backslashes = (trailing_backslashes & 1U) != 0;
                    sql.remove_prefix(1);
                    if (!sql.empty() && sql.front() == '\'') {
                        sql.remove_prefix(1);
                        trailing_backslashes = 0;
                        continue;
                    }
                    if (odd_backslashes) {
                        backslash_quote = true;
                    }
                    closed = true;
                    break;
                }
                if (sql.front() == '\\') {
                    ++trailing_backslashes;
                } else {
                    trailing_backslashes = 0;
                }
                sql.remove_prefix(1);
            }
            if (saw_ambiguous != nullptr && (!closed || backslash_quote)) {
                *saw_ambiguous = true;
            }
            continue;
        }
        if (ch == '$' && sql.size() >= 2 && (sql[1] == '$' || is_sql_ident_start(sql[1]))) {
            std::size_t end_tag = 1;
            while (end_tag < sql.size() && is_sql_ident_char(sql[end_tag]) && sql[end_tag] != '$') {
                ++end_tag;
            }
            if (end_tag < sql.size() && sql[end_tag] == '$') {
                const auto tag = sql.substr(0, end_tag + 1);
                const auto close = sql.find(tag, end_tag + 1);
                if (close == std::string_view::npos) {
                    sql = {};
                    if (saw_ambiguous != nullptr) {
                        *saw_ambiguous = true;
                    }
                    return {sql_token::kind_type::eof, {}};
                }
                sql = sql.substr(close + tag.size());
                continue;
            }
        }
        if (ch == '"' || ch == '`') {
            const char quote = ch;
            sql.remove_prefix(1);
            const char* start = sql.data();
            std::size_t len = 0;
            bool closed = false;
            while (!sql.empty()) {
                if (sql.front() == quote) {
                    sql.remove_prefix(1);
                    if (!sql.empty() && sql.front() == quote) {
                        sql.remove_prefix(1);
                        len += 2;
                        continue;
                    }
                    closed = true;
                    break;
                }
                ++len;
                sql.remove_prefix(1);
            }
            if (!closed && saw_ambiguous != nullptr) {
                *saw_ambiguous = true;
            }
            return {sql_token::kind_type::quoted_identifier, std::string_view(start, len), quote};
        }
        if (is_sql_ident_char(ch)) {
            std::size_t len = 1;
            while (len < sql.size() && is_sql_ident_char(sql[len])) {
                ++len;
            }
            const auto word = sql.substr(0, len);
            sql.remove_prefix(len);
            return {sql_token::kind_type::word, word};
        }
        const auto punct = sql.substr(0, 1);
        sql.remove_prefix(1);
        return {sql_token::kind_type::punct, punct};
    }
    return {sql_token::kind_type::eof, {}};
}

[[nodiscard]] std::string normalize_sql_table_token(const sql_token& tok) {
    std::string out;
    out.reserve(tok.text_.size());
    for (std::size_t i = 0; i < tok.text_.size(); ++i) {
        const char ch = tok.text_[i];
        if (tok.kind_ == sql_token::kind_type::quoted_identifier && tok.quote_ != '\0' && ch == tok.quote_ && i + 1 < tok.text_.size() && tok.text_[i + 1] == tok.quote_) {
            out.push_back(ascii_lower(ch));
            ++i;
            continue;
        }
        out.push_back(ascii_lower(ch));
    }
    return out;
}

void push_normalized_table_tag(std::vector<std::string>& out, const sql_token& schema, const sql_token& table) {
    if (table.text_.empty()) {
        return;
    }
    auto lower_table = normalize_sql_table_token(table);
    if (!schema.text_.empty()) {
        std::string qualified = normalize_sql_table_token(schema);
        qualified.push_back('.');
        qualified.append(lower_table);
        out.push_back(std::move(qualified));
    }
    out.push_back(std::move(lower_table));
}

struct cte_binding final {
    sql_token name_;
    std::size_t depth_;
    bool recursive_;
    bool defining_;
};

// Consume only the header, not the body: FROM/JOIN in the body must pass
// through exactly the same dependency scan as the final SELECT.
bool enter_cte(std::string_view& sql, std::vector<cte_binding>& names, std::size_t depth, bool recursive) {
    auto probe = sql;
    const auto name = next_sql_token(probe);
    if (name.kind_ != sql_token::kind_type::word && name.kind_ != sql_token::kind_type::quoted_identifier) {
        return false;
    }
    auto token = next_sql_token(probe);
    if (token.kind_ == sql_token::kind_type::punct && token.text_ == "(") {
        do {
            token = next_sql_token(probe);
        } while (token.kind_ != sql_token::kind_type::eof && !(token.kind_ == sql_token::kind_type::punct && token.text_ == ")"));
        token = next_sql_token(probe);
    }
    if (token.kind_ != sql_token::kind_type::word || !ascii_iequals(token.text_, "AS")) {
        return false;
    }
    token = next_sql_token(probe);
    if (token.kind_ == sql_token::kind_type::word && ascii_iequals(token.text_, "NOT")) {
        token = next_sql_token(probe);
    }
    if (token.kind_ == sql_token::kind_type::word && ascii_iequals(token.text_, "MATERIALIZED")) {
        token = next_sql_token(probe);
    }
    if (token.kind_ != sql_token::kind_type::punct || token.text_ != "(") {
        return false;
    }
    names.push_back({name, depth, recursive, true});
    sql = probe;
    return true;
}

[[nodiscard]] bool is_from_clause_terminator(std::string_view word) noexcept {
    constexpr std::array<std::string_view, 16> terminators{
        "WHERE", "GROUP", "HAVING", "WINDOW", "ORDER", "LIMIT", "OFFSET",
        "FETCH", "FOR", "LOCK", "UNION", "INTERSECT", "EXCEPT", "SET",
        "INTO", "RETURNING"
    };
    return std::ranges::any_of(terminators, [word](std::string_view kw) {
        return ascii_iequals(word, kw);
    });
}

[[nodiscard]] bool is_join_keyword(std::string_view word) noexcept {
    constexpr std::array<std::string_view, 8> join_words{
        "JOIN", "STRAIGHT_JOIN", "INNER", "LEFT", "RIGHT", "FULL", "CROSS", "NATURAL"
    };
    return std::ranges::any_of(join_words, [word](std::string_view kw) {
        return ascii_iequals(word, kw);
    });
}

void skip_optional_only(std::string_view& sql, bool* saw_ambiguous = nullptr) noexcept {
    std::string_view probe = sql;
    const auto tok = next_sql_token(probe, saw_ambiguous);
    if (tok.kind_ != sql_token::kind_type::word || !ascii_iequals(tok.text_, "ONLY")) {
        return;
    }
    std::string_view after = probe;
    const auto next = next_sql_token(after);
    if (next.kind_ == sql_token::kind_type::quoted_identifier ||
        (next.kind_ == sql_token::kind_type::punct && next.text_ == "(") ||
        (next.kind_ == sql_token::kind_type::word && !is_from_clause_terminator(next.text_) && !is_join_keyword(next.text_) &&
            !ascii_iequals(next.text_, "AS") && !ascii_iequals(next.text_, "ON") && !ascii_iequals(next.text_, "USING") &&
            !ascii_iequals(next.text_, "RENAME") && !ascii_iequals(next.text_, "ADD") && !ascii_iequals(next.text_, "DROP") &&
            !ascii_iequals(next.text_, "ALTER") && !ascii_iequals(next.text_, "VALUES"))) {
        sql = probe;
    }
}

[[nodiscard]] bool is_subquery_starter(const sql_token& token) noexcept {
    return token.kind_ == sql_token::kind_type::word &&
        (ascii_iequals(token.text_, "SELECT") || ascii_iequals(token.text_, "WITH") ||
            ascii_iequals(token.text_, "VALUES") || ascii_iequals(token.text_, "TABLE"));
}

[[nodiscard]] bool is_non_write_statement_starter(std::string_view word) noexcept {
    constexpr std::array<std::string_view, 32> starters{
        "SELECT", "WITH", "VALUES", "TABLE", "SHOW", "DESCRIBE", "DESC", "EXPLAIN",
        "FETCH", "DECLARE", "CLOSE", "MOVE", "BEGIN", "START", "COMMIT", "END",
        "ROLLBACK", "ABORT", "SAVEPOINT", "RELEASE", "SET", "RESET", "LISTEN",
        "UNLISTEN", "NOTIFY", "PREPARE", "DEALLOCATE", "LOCK", "UNLOCK", "USE",
        "HELP", "CHECKPOINT"
    };
    return std::ranges::any_of(starters, [word](std::string_view kw) {
        return ascii_iequals(word, kw);
    });
}

[[nodiscard]] bool read_table_reference(std::string_view& sql, std::vector<std::string>& out_tags, std::span<const cte_binding> cte_names = {}, bool* saw_ambiguous = nullptr) {
    std::string_view remaining = sql;
    skip_optional_only(remaining, saw_ambiguous);
    const auto first = next_sql_token(remaining, saw_ambiguous);
    if (first.kind_ != sql_token::kind_type::word && first.kind_ != sql_token::kind_type::quoted_identifier) {
        return false;
    }
    // Reject subquery `FROM (` or table function `FROM fn(`.
    std::string_view probe = remaining;
    const auto peek = next_sql_token(probe, saw_ambiguous);
    if (peek.kind_ == sql_token::kind_type::punct && peek.text_ == ".") {
        const auto second = next_sql_token(probe, saw_ambiguous);
        if (second.kind_ != sql_token::kind_type::word && second.kind_ != sql_token::kind_type::quoted_identifier) {
            return false;
        }
        std::string_view after_second = probe;
        const auto peek2 = next_sql_token(after_second);
        if (peek2.kind_ == sql_token::kind_type::punct && peek2.text_ == "(") {
            sql = probe;
            return false;
        }
        sql = probe;
        push_normalized_table_tag(out_tags, first, second);
        return true;
    }
    sql = remaining;
    if (peek.kind_ == sql_token::kind_type::punct && peek.text_ == "(" && first.kind_ == sql_token::kind_type::word && ascii_iequals(first.text_, "SELECT")) {
        return false;
    }
    for (const auto& cte : cte_names) {
        // Quoted identifiers may be case-sensitive. A redundant tag is
        // safe; mistaking a real table for a differently cased CTE is not.
        if ((!cte.defining_ || cte.recursive_) && first.kind_ == cte.name_.kind_ &&
            (first.kind_ == sql_token::kind_type::word ? ascii_iequals(first.text_, cte.name_.text_) : first.text_ == cte.name_.text_)) {
            return true;
        }
    }
    push_normalized_table_tag(out_tags, {}, first);
    return true;
}

template <typename stop_pred_type>
[[nodiscard]] sql_token parse_write_table_list(std::string_view& cursor, std::vector<std::string>& out_tags, bool& out_wildcard, stop_pred_type is_stop_word) {
    std::size_t depth = 0;
    bool found_any = false;
    auto read_factor = [&]() {
        for (;;) {
            skip_optional_only(cursor, &out_wildcard);
            std::string_view probe = cursor;
            const auto next = next_sql_token(probe, &out_wildcard);
            if (next.kind_ == sql_token::kind_type::punct && next.text_ == "(") {
                cursor = probe;
                ++depth;
                std::string_view inside = cursor;
                if (is_subquery_starter(next_sql_token(inside))) {
                    return;
                }
                continue;
            }
            if (read_table_reference(cursor, out_tags, {}, &out_wildcard)) {
                found_any = true;
            } else {
                out_wildcard = true;
            }
            return;
        }
    };

    read_factor();
    for (;;) {
        std::string_view probe = cursor;
        const auto tok = next_sql_token(probe, &out_wildcard);
        if (tok.kind_ == sql_token::kind_type::eof) {
            cursor = probe;
            if (!found_any) {
                out_wildcard = true;
            }
            return tok;
        }
        if (tok.kind_ == sql_token::kind_type::punct) {
            if (tok.text_ == ";") {
                if (!found_any) {
                    out_wildcard = true;
                }
                return tok;
            }
            if (tok.text_ == "(") {
                cursor = probe;
                ++depth;
                continue;
            }
            if (tok.text_ == ")") {
                if (depth == 0) {
                    if (!found_any) {
                        out_wildcard = true;
                    }
                    return tok;
                }
                cursor = probe;
                --depth;
                continue;
            }
            if (tok.text_ == "," && depth == 0) {
                cursor = probe;
                read_factor();
                continue;
            }
        }
        if (tok.kind_ == sql_token::kind_type::word) {
            if (depth == 0 && is_stop_word(tok.text_)) {
                cursor = probe;
                if (!found_any) {
                    out_wildcard = true;
                }
                return tok;
            }
            if (ascii_iequals(tok.text_, "JOIN") || ascii_iequals(tok.text_, "STRAIGHT_JOIN")) {
                cursor = probe;
                read_factor();
                continue;
            }
        }
        cursor = probe;
    }
}

void dedup_sorted(std::vector<std::string>& tags) {
    std::ranges::sort(tags);
    const auto [first, last] = std::ranges::unique(tags);
    tags.erase(first, last);
}

// Snapshot borrowed tags as final store keys before creating a cold task.
template <typename text_type>
std::vector<std::string> generation_keys(std::string_view prefix, std::span<const text_type> tags, bool include_global) {
    std::vector<std::string> keys;
    keys.reserve(tags.size() + (include_global ? 1U : 0U));
    if (include_global) {
        keys.push_back(db_cache_generation_key(prefix, global_generation_tag));
    }
    for (const auto& tag : tags) {
        if (!tag.empty()) {
            auto& key = keys.emplace_back(db_cache_generation_key(prefix, tag));
            for (auto i = key.size() - tag.size(); i < key.size(); ++i) {
                key[i] = ascii_lower(key[i]);
            }
        }
    }
    dedup_sorted(keys);
    return keys;
}

[[noreturn]] void throw_db_cache_timeout() {
    throw db_error(backend_error_code::timeout, std::nullopt, "database query cache operation timed out");
}

[[nodiscard]] operation_options remaining_cache_options(const operation_options& base, const operation_deadline& timeout) {
    if (timeout.expired()) {
        throw_db_cache_timeout();
    }
    return db_remaining_options(base, timeout);
}

[[nodiscard]] bool is_fatal_cache_error_code(const std::error_code& code) noexcept {
    return code == backend_error_code::cancelled || code == backend_error_code::closing || code == std::errc::operation_canceled;
}

void rethrow_unless_ignorable_cache_store_error(const std::exception_ptr& failure, const operation_deadline& deadline, bool ignore_errors) {
    try {
        std::rethrow_exception(failure);
    } catch (const std::system_error& error) {
        if (is_fatal_cache_error_code(error.code())) {
            throw;
        }
    } catch (const std::runtime_error&) {
    }
    if (deadline.expired()) {
        throw_db_cache_timeout();
    }
    if (!ignore_errors) {
        std::rethrow_exception(failure);
    }
}

[[nodiscard]] std::optional<decoded_cache_entry> validate_and_decode_cached_entry(
    std::string_view bytes_value,
    std::span<const std::string> expected_tags,
    const operation_deadline& deadline,
    bool ignore_errors) {
    auto decoded = decode_db_cache_entry(bytes_value, expected_tags);
    if (deadline.expired()) {
        throw_db_cache_timeout();
    }
    if (!decoded.has_value()) {
        if (!ignore_errors) {
            throw conversion_error(conversion_error::code_type::invalid_format, "invalid database query cache entry");
        }
        return std::nullopt;
    }
    if (!decoded->tags_match_) {
        return std::nullopt;
    }
    return decoded;
}

#ifdef RUVIA_ENABLE_REDIS
task<void> completed_void_task() {
    co_return;
}

template <typename result_type>
task<void> discard_redis_result(task<result_type> op) {
    (void)co_await std::move(op);
}

[[nodiscard]] task<std::int64_t> start_redis_delete_batch(const redis_executor& redis, std::span<const std::string> keys, const operation_options& options, const operation_deadline& deadline_value) {
    static constexpr std::size_t inline_capacity = 64;
    if (keys.size() <= inline_capacity) {
        std::array<std::string_view, inline_capacity> inline_views;
        for (std::size_t i = 0; i < keys.size(); ++i) {
            inline_views[i] = keys[i];
        }
        return redis.with_options(remaining_cache_options(options, deadline_value)).del(std::span<const std::string_view>(inline_views.data(), keys.size()));
    }
    std::vector<std::string_view> heap_views;
    heap_views.reserve(keys.size());
    for (const auto& key : keys) {
        heap_views.emplace_back(key);
    }
    return redis.with_options(remaining_cache_options(options, deadline_value)).del(heap_views);
}

task<void> clear_redis_pattern(redis_executor redis, std::string pattern, operation_options options) {
    const operation_deadline deadline_value(options.timeout_);
    std::optional<redis_scan_cursor> cursor;
    do {
        std::optional<redis_scan_result> result;
        result.emplace(co_await redis.with_options(remaining_cache_options(options, deadline_value)).scan({.cursor_ = cursor, .match_ = std::string_view(pattern), .count_ = 256}));
        if (deadline_value.expired()) {
            throw_db_cache_timeout();
        }
        cursor = result->next_cursor();
        if (!result->entries().empty()) {
            auto deletion = start_redis_delete_batch(redis, result->entries(), options, deadline_value);
            result.reset();
            (void)co_await std::move(deletion);
            if (deadline_value.expired()) {
                throw_db_cache_timeout();
            }
        }
    } while (cursor);
}

[[nodiscard]] std::string redis_prefix_pattern(std::string prefix) {
    constexpr std::string_view metacharacters = "*?[]\\";
    const auto first = prefix.find_first_of(metacharacters);
    if (first == std::string::npos) {
        prefix.push_back('*');
        return prefix;
    }
    std::string pattern;
    pattern.reserve(prefix.size() + 2);
    pattern.append(prefix, 0, first);
    for (const char ch : std::string_view(prefix).substr(first)) {
        if (metacharacters.find(ch) != std::string_view::npos) {
            pattern.push_back('\\');
        }
        pattern.push_back(ch);
    }
    pattern.push_back('*');
    return pattern;
}

class redis_query_cache_store final : public db_query_cache_store {
public:
    explicit redis_query_cache_store(const redis_executor& redis) :
        max_entry_reply_bytes_(redis_client_runtime::executor_config(redis).max_reply_bytes_),
        redis_(redis.with_options({})),
        cas_script_(
            "for i = 2, #KEYS do "
            "local cur = redis.call('GET', KEYS[i]); "
            "if not cur then cur = '0' end; "
            "if cur ~= ARGV[i + 1] then return 0 end; "
            "end; "
            "redis.call('SET', KEYS[1], ARGV[1], 'PX', ARGV[2]); "
            "return 1"),
        advance_script_(
            "for i = 1, #KEYS do "
            "redis.call('INCR', KEYS[i]); "
            "end; "
            "return #KEYS") {}

    task<std::optional<std::string>> get(std::string_view key, operation_options options) override {
        return redis_.with_options(std::move(options)).get(key);
    }

    task<bool> set(std::string_view key, std::string_view value, std::chrono::milliseconds ttl, operation_options options) override {
        auto op = redis_.with_options(std::move(options)).set(key, value, {.expiration_ = redis_set_expiration::expires_after(ttl)});
        return finish_set(std::move(op));
    }

    task<void> remove(std::string_view key, operation_options options) override {
        const std::string_view keys[]{key};
        return discard_redis_result(redis_.with_options(std::move(options)).del(std::span<const std::string_view>(keys)));
    }

    task<void> clear_prefix(std::string_view prefix, operation_options options) override {
        return clear_redis_pattern(redis_, redis_prefix_pattern(std::string(prefix)), std::move(options));
    }

    bool accepts_entry_size(std::size_t encoded_bytes) const noexcept override {
        if (!max_entry_reply_bytes_.has_value()) {
            return true;
        }
        const auto reply_bytes = try_resp_bulk_serialized_size(encoded_bytes);
        return reply_bytes.has_value() && *reply_bytes <= *max_entry_reply_bytes_;
    }

    task<std::vector<std::uint64_t>> get_generations(std::span<const std::string_view> generation_keys, operation_options options) override {
        if (generation_keys.empty()) {
            return empty_generations_task();
        }
        auto op = redis_.with_options(std::move(options)).mget(generation_keys);
        return finish_get_generations(std::move(op), generation_keys.size());
    }

    task<bool> compare_and_set(
        std::string_view key,
        std::string_view value,
        std::chrono::milliseconds ttl,
        std::span<const db_cache_generation_expectation> expected_generations,
        operation_options options) override {
        std::vector<std::string_view> keys;
        keys.reserve(1 + expected_generations.size());
        keys.push_back(key);
        for (const auto& expectation : expected_generations) {
            keys.push_back(expectation.generation_key_);
        }

        std::vector<std::string> owned_numbers;
        owned_numbers.reserve(1 + expected_generations.size());
        owned_numbers.push_back(std::to_string(ttl.count()));
        for (const auto& expectation : expected_generations) {
            owned_numbers.push_back(std::to_string(expectation.expected_generation_));
        }

        std::vector<std::string_view> args;
        args.reserve(2 + expected_generations.size());
        args.push_back(value);
        args.push_back(owned_numbers[0]);
        for (std::size_t i = 0; i < expected_generations.size(); ++i) {
            args.push_back(owned_numbers[1 + i]);
        }
        auto op = redis_.with_options(std::move(options)).eval_script(cas_script_, keys, args);
        return finish_cas(std::move(op));
    }

    task<void> advance_generations(std::span<const std::string_view> generation_keys, operation_options options) override {
        if (generation_keys.empty()) {
            return completed_void_task();
        }
        auto op = redis_.with_options(std::move(options)).eval_script(advance_script_, generation_keys, std::span<const std::string_view>{});
        return finish_advance(std::move(op), generation_keys.size());
    }

private:
    static task<bool> finish_set(task<redis_set_result> op) {
        const auto result = co_await std::move(op);
        co_return result.applied();
    }

    static task<std::vector<std::uint64_t>> empty_generations_task() {
        co_return std::vector<std::uint64_t>{};
    }

    static task<std::vector<std::uint64_t>> finish_get_generations(task<std::vector<std::optional<std::string>>> op, std::size_t expected_size) {
        const auto values = co_await std::move(op);
        if (values.size() != expected_size) {
            throw db_error(backend_error_code::protocol_error, std::nullopt, "Redis MGET generation count mismatch");
        }
        std::vector<std::uint64_t> result;
        result.reserve(values.size());
        for (const auto& item : values) {
            if (!item.has_value()) {
                result.push_back(0);
                continue;
            }
            const auto parsed = parse_integer<std::uint64_t>(*item);
            if (!parsed.has_value()) {
                throw db_error(backend_error_code::protocol_error, std::nullopt, "Redis query cache generation value is invalid");
            }
            result.push_back(*parsed);
        }
        co_return result;
    }

    static task<bool> finish_cas(task<redis_value> op) {
        const auto result = decode_redis_integer(co_await std::move(op));
        if (result != 0 && result != 1) {
            throw redis_error(backend_error_code::protocol_error, "unexpected Redis query cache CAS result");
        }
        co_return result == 1;
    }

    static task<void> finish_advance(task<redis_value> op, std::size_t count) {
        const auto advanced = decode_redis_integer(co_await std::move(op));
        if (!std::cmp_equal(advanced, count)) {
            throw redis_error(backend_error_code::protocol_error, "Redis query cache generation advance count mismatch");
        }
    }

    std::optional<std::size_t> max_entry_reply_bytes_;
    redis_executor redis_;
    const redis_script cas_script_;
    const redis_script advance_script_;
};
#endif

}  // namespace

std::string db_cache_generation_key(std::string_view prefix, std::string_view normalized_tag) {
    std::string key;
    key.reserve(prefix.size() + 4 + normalized_tag.size());
    key.append(prefix).append("gen:").append(normalized_tag);
    return key;
}

void extract_sql_read_tags_checked(std::string_view sql, std::vector<std::string>& out_tags, bool* saw_ambiguous) {
    std::vector<cte_binding> cte_names;
    std::vector<std::size_t> from_depths;
    std::string_view cursor = sql;
    std::size_t paren_depth = 0;

    auto consume_table_factor = [&]() {
        for (;;) {
            std::string_view probe = cursor;
            auto next = next_sql_token(probe, saw_ambiguous);
            if (next.kind_ == sql_token::kind_type::word && ascii_iequals(next.text_, "LATERAL")) {
                cursor = probe;
                continue;
            }
            skip_optional_only(cursor, saw_ambiguous);
            probe = cursor;
            next = next_sql_token(probe, saw_ambiguous);
            if (next.kind_ == sql_token::kind_type::punct && next.text_ == "(") {
                cursor = probe;
                ++paren_depth;
                std::string_view inside = cursor;
                if (is_subquery_starter(next_sql_token(inside, saw_ambiguous))) {
                    return;
                }
                if (from_depths.empty() || from_depths.back() != paren_depth) {
                    from_depths.push_back(paren_depth);
                }
                continue;
            }
            (void)read_table_reference(cursor, out_tags, cte_names, saw_ambiguous);
            return;
        }
    };

    sql_token token = next_sql_token(cursor, saw_ambiguous);
    while (token.kind_ != sql_token::kind_type::eof) {
        if (token.kind_ == sql_token::kind_type::punct) {
            if (token.text_ == "(") {
                ++paren_depth;
            } else if (token.text_ == ")" && paren_depth > 0) {
                --paren_depth;
                while (!from_depths.empty() && from_depths.back() > paren_depth) {
                    from_depths.pop_back();
                }
                while (!cte_names.empty() && cte_names.back().depth_ > paren_depth) {
                    cte_names.pop_back();
                }
                if (!cte_names.empty() && cte_names.back().depth_ == paren_depth && cte_names.back().defining_) {
                    auto& binding = cte_names.back();
                    binding.defining_ = false;
                    auto probe = cursor;
                    const auto sep = next_sql_token(probe);
                    if (sep.kind_ == sql_token::kind_type::punct && sep.text_ == "," && enter_cte(probe, cte_names, paren_depth, binding.recursive_)) {
                        cursor = probe;
                        ++paren_depth;
                    }
                }
            } else if (token.text_ == ";") {
                if (paren_depth == 0) {
                    from_depths.clear();
                }
            } else if (token.text_ == "," && !from_depths.empty() && from_depths.back() == paren_depth) {
                consume_table_factor();
            }
        } else if (token.kind_ == sql_token::kind_type::word) {
            if (ascii_iequals(token.text_, "WITH")) {
                auto probe = cursor;
                const auto modifier = next_sql_token(probe);
                const bool recursive = modifier.kind_ == sql_token::kind_type::word && ascii_iequals(modifier.text_, "RECURSIVE");
                if (!recursive) {
                    probe = cursor;
                }
                if (enter_cte(probe, cte_names, paren_depth, recursive)) {
                    cursor = probe;
                    ++paren_depth;
                }
            } else if (ascii_iequals(token.text_, "FROM")) {
                if (from_depths.empty() || from_depths.back() != paren_depth) {
                    from_depths.push_back(paren_depth);
                }
                consume_table_factor();
            } else if (ascii_iequals(token.text_, "JOIN") || ascii_iequals(token.text_, "STRAIGHT_JOIN")) {
                consume_table_factor();
            } else if (!from_depths.empty() && from_depths.back() == paren_depth && is_from_clause_terminator(token.text_)) {
                from_depths.pop_back();
            }
        }
        token = next_sql_token(cursor, saw_ambiguous);
    }
    dedup_sorted(out_tags);
}

void extract_sql_read_tags(std::string_view sql, std::vector<std::string>& out_tags) {
    extract_sql_read_tags_checked(sql, out_tags, nullptr);
}

void extract_sql_write_tags(std::string_view sql, std::vector<std::string>& out_tags, bool& out_wildcard) {
    out_wildcard = false;
    std::string_view cursor = sql;
    std::size_t paren_depth = 0;
    bool at_statement_start = true;
    sql_token prev_token{};
    sql_token token = next_sql_token(cursor, &out_wildcard);
    while (token.kind_ != sql_token::kind_type::eof) {
        if (token.kind_ == sql_token::kind_type::punct) {
            if (token.text_ == "(") {
                ++paren_depth;
            } else if (token.text_ == ")" && paren_depth > 0) {
                --paren_depth;
            } else if (token.text_ == ";" && paren_depth == 0) {
                at_statement_start = true;
                prev_token = token;
                token = next_sql_token(cursor, &out_wildcard);
                continue;
            } else if (at_statement_start) {
                out_wildcard = true;
                at_statement_start = false;
            }
            prev_token = token;
            token = next_sql_token(cursor, &out_wildcard);
            continue;
        }
        if (token.kind_ == sql_token::kind_type::word) {
            const bool stmt_start = at_statement_start;
            at_statement_start = false;
            const bool after_dml_modifier = prev_token.kind_ == sql_token::kind_type::word &&
                (ascii_iequals(prev_token.text_, "FOR") || ascii_iequals(prev_token.text_, "KEY") ||
                    ascii_iequals(prev_token.text_, "DO") || ascii_iequals(prev_token.text_, "ON") ||
                    ascii_iequals(prev_token.text_, "BEFORE") || ascii_iequals(prev_token.text_, "AFTER") ||
                    ascii_iequals(prev_token.text_, "INSTEAD"));

            if (ascii_iequals(token.text_, "INSERT") || ascii_iequals(token.text_, "REPLACE")) {
                if (!after_dml_modifier) {
                    std::string_view probe = cursor;
                    auto next_tok = next_sql_token(probe, &out_wildcard);
                    while (next_tok.kind_ == sql_token::kind_type::word && (ascii_iequals(next_tok.text_, "IGNORE") || ascii_iequals(next_tok.text_, "LOW_PRIORITY") || ascii_iequals(next_tok.text_, "HIGH_PRIORITY") || ascii_iequals(next_tok.text_, "DELAYED") || ascii_iequals(next_tok.text_, "OR") || ascii_iequals(next_tok.text_, "INTO"))) {
                        cursor = probe;
                        if (ascii_iequals(next_tok.text_, "OR")) {
                            (void)next_sql_token(cursor, &out_wildcard);
                        }
                        probe = cursor;
                        next_tok = next_sql_token(probe, &out_wildcard);
                    }
                    if (!read_table_reference(cursor, out_tags, {}, &out_wildcard)) {
                        out_wildcard = true;
                    }
                }
            } else if (ascii_iequals(token.text_, "UPDATE")) {
                if (!after_dml_modifier) {
                    std::string_view probe = cursor;
                    auto next_tok = next_sql_token(probe, &out_wildcard);
                    while (next_tok.kind_ == sql_token::kind_type::word && (ascii_iequals(next_tok.text_, "LOW_PRIORITY") || ascii_iequals(next_tok.text_, "IGNORE"))) {
                        cursor = probe;
                        probe = cursor;
                        next_tok = next_sql_token(probe, &out_wildcard);
                    }
                    const auto stopped = parse_write_table_list(cursor, out_tags, out_wildcard, [](std::string_view word) noexcept {
                        return ascii_iequals(word, "SET");
                    });
                    if (stopped.kind_ != sql_token::kind_type::word || !ascii_iequals(stopped.text_, "SET")) {
                        out_wildcard = true;
                    }
                }
            } else if (ascii_iequals(token.text_, "DELETE")) {
                if (!after_dml_modifier) {
                    std::string_view probe = cursor;
                    auto next_tok = next_sql_token(probe, &out_wildcard);
                    while (next_tok.kind_ != sql_token::kind_type::eof &&
                        !(next_tok.kind_ == sql_token::kind_type::word && ascii_iequals(next_tok.text_, "FROM")) &&
                        !(next_tok.kind_ == sql_token::kind_type::punct && next_tok.text_ == ";")) {
                        cursor = probe;
                        probe = cursor;
                        next_tok = next_sql_token(probe, &out_wildcard);
                    }
                    if (next_tok.kind_ == sql_token::kind_type::word && ascii_iequals(next_tok.text_, "FROM")) {
                        cursor = probe;
                        const auto stopped = parse_write_table_list(cursor, out_tags, out_wildcard, [](std::string_view word) noexcept {
                            return ascii_iequals(word, "WHERE") || ascii_iequals(word, "USING") || ascii_iequals(word, "ORDER") || ascii_iequals(word, "LIMIT") || ascii_iequals(word, "RETURNING");
                        });
                        if (stopped.kind_ == sql_token::kind_type::word && ascii_iequals(stopped.text_, "USING")) {
                            (void)parse_write_table_list(cursor, out_tags, out_wildcard, [](std::string_view word) noexcept {
                                return ascii_iequals(word, "WHERE") || ascii_iequals(word, "ORDER") || ascii_iequals(word, "LIMIT") || ascii_iequals(word, "RETURNING");
                            });
                        }
                    } else {
                        out_wildcard = true;
                    }
                }
            } else if (ascii_iequals(token.text_, "MERGE")) {
                if (!after_dml_modifier) {
                    std::string_view probe = cursor;
                    if (const auto into_tok = next_sql_token(probe, &out_wildcard); into_tok.kind_ == sql_token::kind_type::word && ascii_iequals(into_tok.text_, "INTO")) {
                        cursor = probe;
                    }
                    if (!read_table_reference(cursor, out_tags, {}, &out_wildcard)) {
                        out_wildcard = true;
                    }
                }
            } else if (stmt_start && ascii_iequals(token.text_, "TRUNCATE")) {
                std::string_view probe = cursor;
                if (const auto tbl_tok = next_sql_token(probe, &out_wildcard); tbl_tok.kind_ == sql_token::kind_type::word && ascii_iequals(tbl_tok.text_, "TABLE")) {
                    cursor = probe;
                }
                for (;;) {
                    if (!read_table_reference(cursor, out_tags, {}, &out_wildcard)) {
                        out_wildcard = true;
                        break;
                    }
                    probe = cursor;
                    auto sep = next_sql_token(probe, &out_wildcard);
                    if (sep.kind_ == sql_token::kind_type::punct && sep.text_ == "*") {
                        // Inheritance can truncate unnamed descendants.
                        out_wildcard = true;
                        cursor = probe;
                        probe = cursor;
                        sep = next_sql_token(probe, &out_wildcard);
                    }
                    if (sep.kind_ != sql_token::kind_type::punct || sep.text_ != ",") {
                        // CASCADE (and other dialect-specific tails) can
                        // affect relations other than the named targets.
                        if (sep.kind_ != sql_token::kind_type::eof && !(sep.kind_ == sql_token::kind_type::punct && sep.text_ == ";")) {
                            out_wildcard = true;
                        }
                        break;
                    }
                    cursor = probe;
                }
            } else if (stmt_start && ascii_iequals(token.text_, "RENAME")) {
                std::string_view probe = cursor;
                const auto tbl_tok = next_sql_token(probe, &out_wildcard);
                if (tbl_tok.kind_ == sql_token::kind_type::word && ascii_iequals(tbl_tok.text_, "TABLE")) {
                    cursor = probe;
                    for (;;) {
                        if (!read_table_reference(cursor, out_tags, {}, &out_wildcard)) {
                            out_wildcard = true;
                            break;
                        }
                        const auto to_tok = next_sql_token(cursor, &out_wildcard);
                        if (to_tok.kind_ != sql_token::kind_type::word || !ascii_iequals(to_tok.text_, "TO")) {
                            out_wildcard = true;
                            break;
                        }
                        if (!read_table_reference(cursor, out_tags, {}, &out_wildcard)) {
                            out_wildcard = true;
                            break;
                        }
                        probe = cursor;
                        const auto sep = next_sql_token(probe, &out_wildcard);
                        if (sep.kind_ == sql_token::kind_type::punct && sep.text_ == ",") {
                            cursor = probe;
                            continue;
                        }
                        break;
                    }
                } else {
                    out_wildcard = true;
                }
            } else if (stmt_start && ascii_iequals(token.text_, "ALTER")) {
                std::string_view probe = cursor;
                auto next_tok = next_sql_token(probe, &out_wildcard);
                if (next_tok.kind_ == sql_token::kind_type::word && ascii_iequals(next_tok.text_, "TABLE")) {
                    cursor = probe;
                    probe = cursor;
                    auto cond = next_sql_token(probe, &out_wildcard);
                    if (cond.kind_ == sql_token::kind_type::word && ascii_iequals(cond.text_, "IF")) {
                        cursor = probe;
                        (void)next_sql_token(cursor, &out_wildcard);
                    }
                    if (!read_table_reference(cursor, out_tags, {}, &out_wildcard)) {
                        out_wildcard = true;
                    }
                    // Scan the remainder of ALTER TABLE for RENAME [TO|AS] new_name or SET SCHEMA.
                    for (;;) {
                        probe = cursor;
                        const auto tail = next_sql_token(probe, &out_wildcard);
                        if (tail.kind_ == sql_token::kind_type::eof || (tail.kind_ == sql_token::kind_type::punct && tail.text_ == ";")) {
                            break;
                        }
                        cursor = probe;
                        if (tail.kind_ == sql_token::kind_type::word && ascii_iequals(tail.text_, "RENAME")) {
                            std::string_view rename_probe = cursor;
                            const auto target_kw = next_sql_token(rename_probe, &out_wildcard);
                            if (target_kw.kind_ == sql_token::kind_type::word && (ascii_iequals(target_kw.text_, "TO") || ascii_iequals(target_kw.text_, "AS"))) {
                                cursor = rename_probe;
                                if (!read_table_reference(cursor, out_tags, {}, &out_wildcard)) {
                                    out_wildcard = true;
                                }
                            }
                        } else if (tail.kind_ == sql_token::kind_type::word && ascii_iequals(tail.text_, "SET")) {
                            std::string_view set_probe = cursor;
                            const auto schema_kw = next_sql_token(set_probe, &out_wildcard);
                            if (schema_kw.kind_ == sql_token::kind_type::word && ascii_iequals(schema_kw.text_, "SCHEMA")) {
                                out_wildcard = true;
                            }
                        }
                    }
                } else {
                    out_wildcard = true;
                }
            } else if (stmt_start && ascii_iequals(token.text_, "DROP")) {
                std::string_view probe = cursor;
                auto next_tok = next_sql_token(probe, &out_wildcard);
                while (next_tok.kind_ == sql_token::kind_type::word && (ascii_iequals(next_tok.text_, "TEMP") || ascii_iequals(next_tok.text_, "TEMPORARY"))) {
                    cursor = probe;
                    probe = cursor;
                    next_tok = next_sql_token(probe, &out_wildcard);
                }
                if (next_tok.kind_ == sql_token::kind_type::word && ascii_iequals(next_tok.text_, "TABLE")) {
                    cursor = probe;
                    probe = cursor;
                    auto cond = next_sql_token(probe, &out_wildcard);
                    if (cond.kind_ == sql_token::kind_type::word && ascii_iequals(cond.text_, "IF")) {
                        cursor = probe;
                        (void)next_sql_token(cursor, &out_wildcard);
                    }
                    for (;;) {
                        if (!read_table_reference(cursor, out_tags, {}, &out_wildcard)) {
                            out_wildcard = true;
                            break;
                        }
                        probe = cursor;
                        const auto sep = next_sql_token(probe, &out_wildcard);
                        if (sep.kind_ == sql_token::kind_type::punct && sep.text_ == ",") {
                            cursor = probe;
                            continue;
                        }
                        if (sep.kind_ == sql_token::kind_type::word && ascii_iequals(sep.text_, "RESTRICT")) {
                            cursor = probe;
                            break;
                        }
                        if (sep.kind_ != sql_token::kind_type::eof && !(sep.kind_ == sql_token::kind_type::punct && sep.text_ == ";")) {
                            out_wildcard = true;
                        }
                        break;
                    }
                } else {
                    out_wildcard = true;
                }
            } else if (stmt_start && ascii_iequals(token.text_, "CREATE")) {
                std::string_view probe = cursor;
                auto next_tok = next_sql_token(probe, &out_wildcard);
                while (next_tok.kind_ == sql_token::kind_type::word && (ascii_iequals(next_tok.text_, "OR") || ascii_iequals(next_tok.text_, "REPLACE") || ascii_iequals(next_tok.text_, "TEMP") || ascii_iequals(next_tok.text_, "TEMPORARY") || ascii_iequals(next_tok.text_, "UNLOGGED"))) {
                    cursor = probe;
                    probe = cursor;
                    next_tok = next_sql_token(probe, &out_wildcard);
                }
                if (next_tok.kind_ == sql_token::kind_type::word && ascii_iequals(next_tok.text_, "TABLE")) {
                    cursor = probe;
                    probe = cursor;
                    auto cond = next_sql_token(probe, &out_wildcard);
                    if (cond.kind_ == sql_token::kind_type::word && ascii_iequals(cond.text_, "IF")) {
                        cursor = probe;
                        (void)next_sql_token(cursor, &out_wildcard);
                        (void)next_sql_token(cursor, &out_wildcard);
                    }
                    if (!read_table_reference(cursor, out_tags, {}, &out_wildcard)) {
                        out_wildcard = true;
                    }
                } else {
                    out_wildcard = true;
                }
            } else if (stmt_start && ascii_iequals(token.text_, "COMMIT")) {
                auto probe = cursor;
                const auto next = next_sql_token(probe, &out_wildcard);
                if (next.kind_ == sql_token::kind_type::word && ascii_iequals(next.text_, "PREPARED")) {
                    // The writes were prepared on a potentially different connection.
                    out_wildcard = true;
                }
            } else if (stmt_start && !is_non_write_statement_starter(token.text_)) {
                out_wildcard = true;
            } else if (!stmt_start && (ascii_iequals(token.text_, "CALL") || ascii_iequals(token.text_, "EXECUTE"))) {
                out_wildcard = true;
            }
        } else if (at_statement_start) {
            out_wildcard = true;
            at_statement_start = false;
        }
        prev_token = token;
        token = next_sql_token(cursor, &out_wildcard);
    }
    dedup_sorted(out_tags);
}

std::string db_cache_prefix(std::string_view name_space, std::string_view alias, const db_config_storage& config) {
    const auto server_name = config.tls_.server_name_ ? std::string_view(*config.tls_.server_name_) : std::string_view{};
    sha256 identity;
    digest_text(identity, name_space);
    digest_text(identity, alias);
    identity.update_u64_le(static_cast<std::uint64_t>(config.driver_));
    digest_text(identity, config.host_);
    identity.update_u64_le(config.port_);
    digest_text(identity, config.database_);
    digest_text(identity, config.username_);
    digest_text(identity, server_name);
    std::string result_value;
    result_value.reserve(cache_prefix.size() + digest_text_bytes + 1);
    result_value.append(cache_prefix);
    append_lower_hex(result_value, identity.finish());
    result_value.push_back(':');
    return result_value;
}

void append_db_cache_id_keys(std::vector<std::string>& keys, std::string_view prefix, std::string_view id) {
    const auto hash = sha256_of(id);
    std::array<char, digest_text_bytes> hex{};
    (void)encode_lower_hex(hex, hash);
    const std::string_view hex_view(hex.data(), hex.size());
    for (const auto shape : db_cache_shapes) {
        keys.push_back(make_id_key_from_hex(prefix, shape, hex_view));
    }
}

std::string db_cache_key(std::string_view prefix, std::string_view id, db_cache_shape shape, std::string_view sql, std::span<const db_value> params, db_driver driver) {
    if (!id.empty()) {
        return make_id_key(prefix, shape, sha256_of(id));
    }
    std::string result_value;
    result_value.reserve(prefix.size() + sql_entry_prefix.size() + digest_text_bytes);
    result_value.append(prefix);
    sha256 input;
    input.update_u64_le(static_cast<std::uint64_t>(driver));
    digest_text(input, sql);
    input.update_u64_le(params.size());
    for (const auto& value : params) {
        const auto type = value.type();
        const auto type_byte = static_cast<char>(static_cast<unsigned>(type) | (db_value_access::pg_contextual(value) ? 0x80U : 0U));
        input.update({&type_byte, 1});
        switch (type) {
            case db_value_type::null:
                break;
            case db_value_type::string:
                digest_text(input, value.text());
                break;
            case db_value_type::signed_value:
                input.update_u64_le(static_cast<std::uint64_t>(value.signed_value()));
                break;
            case db_value_type::unsigned_value:
                input.update_u64_le(value.unsigned_value());
                break;
            case db_value_type::double_:
                input.update_u64_le(std::bit_cast<std::uint64_t>(value.double_value()));
                break;
            case db_value_type::bool_:
                input.update_u64_le(value.bool_value() ? 1ULL : 0ULL);
                break;
            case db_value_type::bytes:
                digest_bytes(input, value.bytes());
                break;
            case db_value_type::civil_date: {
                const auto d = value.civil_date_value();
                input.update_u64_le(static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<int>(d.year()))));
                input.update_u64_le(static_cast<unsigned>(d.month()));
                input.update_u64_le(static_cast<unsigned>(d.day()));
                break;
            }
            case db_value_type::utc_microseconds:
                input.update_u64_le(static_cast<std::uint64_t>(value.utc_microseconds_value().time_since_epoch().count()));
                break;
            case db_value_type::uuid: {
                const auto uuid_value = value.uuid_value();
                digest_bytes(input, uuid_value.bytes());
                break;
            }
            case db_value_type::decimal: {
                std::array<char, decimal::max_text_size> text_buf{};
                digest_text(input, value.decimal_value().format_to(text_buf));
                break;
            }
        }
    }
    result_value.append(sql_entry_prefix);
    append_lower_hex(result_value, input.finish());
    return result_value;
}

db_query_cache_state::db_query_cache_state(const worker_ref& worker_value, std::shared_ptr<db_query_cache_store> store, const db_cache_config_storage& config, std::string prefix, bool tracks_redis_io_metrics) :
    worker_(worker_value),
    duration_(config.duration_),
    ignore_errors_(config.ignore_errors_),
    tracks_redis_io_metrics_(tracks_redis_io_metrics),
    prefix_(std::move(prefix)),
    store_(std::move(store)),
    fills_(),
    maintenance_scope_(worker_value) {
    if (!store_) {
        throw std::invalid_argument("database query cache store must not be null");
    }
}

db_query_cache_state::~db_query_cache_state() = default;

class db_query_cache_state::fill_lead final {
public:
    fill_lead(db_query_cache_state& state, fill_pointer listed) noexcept :
        state_(state),
        fill_(std::move(listed)) {}
    fill_lead(const fill_lead&) = delete;
    fill_lead& operator=(const fill_lead&) = delete;
    ~fill_lead() {
        state_.unlist_fill(*fill_);
        fill_->done_.request_stop();
    }

    [[nodiscard]] fill& get() const noexcept {
        return *fill_;
    }

private:
    db_query_cache_state& state_;
    fill_pointer fill_;
};

void db_query_cache_state::close_now() noexcept {
    // Write retirement outlives ordinary cache admission and cancellation.
    closed_ = true;
    stop_.request_stop();
}

task<void> db_query_cache_state::join() {
    co_await maintenance_scope_.join();
}

task<void> db_query_cache_state::run_scheduled_write_invalidation(db_query_cache_state& self, db_write_set owned_writes) {
    try {
        co_await self.invalidate_committed_writes(owned_writes, nullptr);
    } catch (...) {
        report_unhandled_failure("invalidating cache after dropped transaction implicit commit", std::current_exception());
    }
}

void db_query_cache_state::schedule_invalidate_writes(db_write_set writes) noexcept {
    if (writes.empty()) {
        return;
    }
    try {
        maintenance_scope_.spawn(run_scheduled_write_invalidation(*this, std::move(writes)));
    } catch (...) {
        report_unhandled_failure("scheduling cache invalidation after dropped transaction implicit commit", std::current_exception());
    }
}

void db_query_cache_state::require_open() const {
    if (closed_) {
        throw db_error(backend_error_code::closing, std::nullopt, "database query cache is closing");
    }
}

void db_query_cache_state::require_running(const stop_token& stop) const {
    if (stop.stop_requested()) {
        require_open();
        throw db_error(backend_error_code::cancelled, std::nullopt, "database query cache operation cancelled");
    }
}

void db_query_cache_state::check_wait(sleep_status status, const stop_source& signal, const stop_token& stop, const operation_deadline& deadline) const {
    require_running(stop);
    if (deadline.expired()) {
        throw_db_cache_timeout();
    }
    if (status == sleep_status::worker_stopping && !signal.stop_requested()) {
        throw db_error(backend_error_code::closing, std::nullopt, "database query cache is closing");
    }
}

void db_query_cache_state::unlist_fill(const fill& ended) noexcept {
    const auto it = fills_.find(ended.key_);
    if (it != fills_.end() && it->second.get() == &ended) {
        fills_.erase(it);
    }
}

std::optional<std::string> db_query_cache_state::key(const db_query& query, const db_statement& statement, db_driver driver) {
    if (query.cache_enabled() != true || !query.cacheable()) {
        return std::nullopt;
    }
    return db_cache_key(prefix_, query.cache_id(), query.cache_shape(), statement.sql(), statement.params(), driver);
}

task<db_rows> db_query_cache_state::wrap(std::optional<std::chrono::milliseconds> duration, std::string key, std::vector<std::string> tags, db_cache_query database, operation_options options, operation_deadline deadline) {
    require_open();
    return query(std::move(key), duration.value_or(duration_), std::move(tags), std::move(database), std::move(options), deadline);
}

task<db_rows> db_query_cache_state::query(std::string key, std::chrono::milliseconds duration, std::vector<std::string> entry_tags, db_cache_query database, operation_options caller_options, operation_deadline deadline) {
    const linked_operation_options linked(caller_options, stop_.token());
    const operation_options& options = linked.options();
    require_running(options.stop_token_);
    const auto started = std::chrono::steady_clock::now();

    std::erase_if(entry_tags, [](const std::string& tag) {
        return tag.empty();
    });
    for (auto& tag : entry_tags) {
        std::ranges::transform(tag, tag.begin(), ascii_lower);
    }
    entry_tags.emplace_back(global_generation_tag);
    bool read_tags_ambiguous = false;
    extract_sql_read_tags_checked(database.sql(), entry_tags, &read_tags_ambiguous);
    // Explicit tags are additional invalidation dependencies, not a
    // replacement for the tables inferred from SQL. If the scanner cannot
    // establish the complete read set, caching would permit a stale result.
    if (read_tags_ambiguous) {
        co_return co_await std::move(database)(options);
    }
    std::vector<std::string> gen_keys;
    gen_keys.reserve(entry_tags.size());
    for (const auto& tag : entry_tags) {
        gen_keys.push_back(db_cache_generation_key(prefix_, tag));
    }
    std::vector<std::string_view> gen_key_views;
    gen_key_views.reserve(gen_keys.size());
    for (const auto& gk : gen_keys) {
        gen_key_views.emplace_back(gk);
    }

    for (;;) {
        std::optional<std::string> bytes_value;
        bool store_read_ok = true;
        try {
            bytes_value = co_await store_->get(key, remaining_cache_options(options, deadline));
        } catch (...) {
            store_read_ok = false;
            rethrow_unless_ignorable_cache_store_error(std::current_exception(), deadline, ignore_errors_);
        }
        require_running(options.stop_token_);
        if (store_read_ok && bytes_value.has_value()) {
            if (auto entry = validate_and_decode_cached_entry(*bytes_value, entry_tags, deadline, ignore_errors_)) {
                bool gen_match = false;
                try {
                    gen_match = (co_await store_->get_generations(gen_key_views, remaining_cache_options(options, deadline))) == entry->generations_;
                } catch (...) {
                    rethrow_unless_ignorable_cache_store_error(std::current_exception(), deadline, ignore_errors_);
                }
                require_running(options.stop_token_);
                if (gen_match) {
                    co_return std::move(entry->rows_);
                }
            }
        }
        const auto running = fills_.find(key);
        if (running == fills_.end()) {
            break;
        }
        const auto joined = running->second;
        // A store operation can already have validated remotely while its
        // reply is in flight. Only earlier waiters can share that validation.
        const bool may_share = joined->phase_ == fill::phase::reading && !joined->invalidated_;
        if (may_share) {
            joined->awaited_ = true;
        }
        const auto& signal = joined->done_;
        const stop_group wake{options.stop_token_, signal.token()};
        const auto woken = co_await sleep_until(worker_, deadline.deadline().value_or((std::chrono::steady_clock::time_point::max)()), wake.token());
        check_wait(woken, signal, options.stop_token_, deadline);
        if (may_share && !joined->invalidated_ && !joined->encoded_bytes_.empty()) {
            if (auto entry = validate_and_decode_cached_entry(joined->encoded_bytes_, entry_tags, deadline, ignore_errors_)) {
                co_return std::move(entry->rows_);
            }
        }
    }

    auto listed = std::make_shared<fill>(std::move(key));
    fills_.emplace(std::string_view(listed->key_), listed);
    fill_lead lead(*this, std::move(listed));
    if (deadline.expired()) {
        throw_db_cache_timeout();
    }

    // Record read-time generations BEFORE reading the database so concurrent commits advance CAS and prevent stale writes.
    std::vector<std::uint64_t> read_gens;
    try {
        read_gens = co_await store_->get_generations(gen_key_views, remaining_cache_options(options, deadline));
    } catch (...) {
        rethrow_unless_ignorable_cache_store_error(std::current_exception(), deadline, ignore_errors_);
    }
    require_running(options.stop_token_);

    auto rows = co_await std::move(database)(db_remaining_options(options, deadline));
    require_running(options.stop_token_);
    if (deadline.expired()) {
        throw_db_cache_timeout();
    }

    const auto elapsed = std::chrono::floor<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);
    auto& filled = lead.get();
    if (filled.invalidated_ || read_gens.size() != gen_keys.size() || (elapsed >= duration && !filled.awaited_)) {
        co_return rows;
    }

    cache_entry_size entry_size;
    encode_db_cache_entry(entry_tags, read_gens, rows, entry_size);
    const bool write_to_store = elapsed < duration && store_->accepts_entry_size(entry_size.size_);
    if (!write_to_store) {
        if (!filled.awaited_) {
            co_return rows;
        }
        // No CAS will check the snapshot. Validate it once for the readers
        // already waiting; without a match they must run a fresh lookup.
        filled.phase_ = fill::phase::checking;
        bool current = false;
        try {
            current = (co_await store_->get_generations(gen_key_views, remaining_cache_options(options, deadline))) == read_gens;
        } catch (...) {
            rethrow_unless_ignorable_cache_store_error(std::current_exception(), deadline, ignore_errors_);
        }
        require_running(options.stop_token_);
        if (deadline.expired()) {
            throw_db_cache_timeout();
        }
        if (!current || filled.invalidated_) {
            co_return rows;
        }
    }

    std::string encoded_bytes;
    encoded_bytes.reserve(entry_size.size_);
    encode_db_cache_entry(entry_tags, read_gens, rows, encoded_bytes);

    if (write_to_store) {
        std::vector<db_cache_generation_expectation> expectations;
        expectations.reserve(gen_keys.size());
        for (std::size_t i = 0; i < gen_keys.size(); ++i) {
            expectations.push_back({gen_keys[i], read_gens[i]});
        }
        filled.phase_ = fill::phase::writing;
        bool stored = false;
        try {
            stored = co_await store_->compare_and_set(filled.key_, encoded_bytes, duration - elapsed, expectations, remaining_cache_options(options, deadline));
        } catch (...) {
            rethrow_unless_ignorable_cache_store_error(std::current_exception(), deadline, ignore_errors_);
        }
        require_running(options.stop_token_);
        if (deadline.expired()) {
            throw_db_cache_timeout();
        }
        if (!stored) {
            co_return rows;
        }
    }
    if (filled.awaited_ && !filled.invalidated_) {
        filled.encoded_bytes_ = std::move(encoded_bytes);
    }
    co_return rows;
}

task<void> db_query_cache_state::invalidate(std::optional<std::vector<std::string>> keys, request_io_metrics* io_metrics, operation_options caller_options, stop_token request_stop) {
    const linked_operation_options linked(caller_options, stop_.token(), request_stop);
    const operation_options& options = linked.options();
    scoped_request_io_timer timer(tracks_redis_io_metrics_ ? io_metrics : nullptr, "redis");
    const operation_deadline deadline(options.timeout_);
    require_running(options.stop_token_);
    if (deadline.expired()) {
        throw_db_cache_timeout();
    }
    if (keys && keys->empty()) {
        co_return;
    }
    {
        std::vector<fill_pointer> writes;
        const auto invalidate_fill = [&writes](const fill_pointer& listed) {
            if (listed->phase_ == fill::phase::writing) {
                writes.push_back(listed);
            }
            listed->invalidated_ = true;
            return listed->phase_ != fill::phase::writing;
        };
        if (keys) {
            for (const auto& key : *keys) {
                const auto it = fills_.find(key);
                if (it != fills_.end() && invalidate_fill(it->second)) {
                    fills_.erase(it);
                }
            }
        } else {
            std::erase_if(fills_, [&](const auto& item) {
                return invalidate_fill(item.second);
            });
        }
        for (const auto& writer : writes) {
            const auto& signal = writer->done_;
            if (!signal.stop_requested()) {
                const stop_group wake{options.stop_token_, signal.token()};
                const auto woken = co_await sleep_until(worker_, deadline.deadline().value_or((std::chrono::steady_clock::time_point::max)()), wake.token());
                check_wait(woken, signal, options.stop_token_, deadline);
            }
        }
    }
    require_running(options.stop_token_);
    try {
        auto remaining = remaining_cache_options(options, deadline);
        if (keys) {
            for (const auto& key : *keys) {
                co_await store_->remove(key, remaining);
            }
        } else {
            const auto global_key = db_cache_generation_key(prefix_, global_generation_tag);
            const std::string_view global_view[]{global_key};
            co_await store_->advance_generations(std::span<const std::string_view>(global_view), remaining);
            // Generation keys are permanent: deleting even the global counter
            // would let a remote fill that observed zero pass its CAS again.
            std::string entry_prefix;
            entry_prefix.reserve(prefix_.size() + (std::max)(id_entry_prefix.size(), sql_entry_prefix.size()));
            entry_prefix.append(prefix_);
            for (const auto kind : {id_entry_prefix, sql_entry_prefix}) {
                entry_prefix.resize(prefix_.size());
                entry_prefix.append(kind);
                co_await store_->clear_prefix(entry_prefix, remaining_cache_options(options, deadline));
            }
        }
    } catch (...) {
        rethrow_unless_ignorable_cache_store_error(std::current_exception(), deadline, false);
    }
    require_running(options.stop_token_);
    if (deadline.expired()) {
        throw_db_cache_timeout();
    }
}

task<void> db_query_cache_state::invalidate_tags(std::span<const std::string_view> tags, request_io_metrics* io_metrics, operation_options options, stop_token request_stop) {
    return advance_generations(generation_keys(prefix_, tags, false), false, io_metrics, std::move(options), std::move(request_stop));
}

task<void> db_query_cache_state::advance_generations(std::vector<std::string> gen_keys, bool ignore_errors, request_io_metrics* io_metrics, operation_options caller_options, stop_token request_stop, invalidation_context context) {
    const bool ordinary = context == invalidation_context::ordinary;
    if (ordinary) {
        require_open();
    }
    if (gen_keys.empty()) {
        co_return;
    }
    const linked_operation_options linked(caller_options, ordinary ? stop_.token() : stop_token{}, request_stop);
    const operation_options& options = linked.options();
    scoped_request_io_timer timer(tracks_redis_io_metrics_ ? io_metrics : nullptr, "redis");
    const operation_deadline deadline(options.timeout_);
    require_running(options.stop_token_);
    if (deadline.expired()) {
        throw_db_cache_timeout();
    }

    for (auto& [key_view, listed] : fills_) {
        (void)key_view;
        listed->invalidated_ = true;
    }

    std::vector<std::string_view> key_views;
    key_views.reserve(gen_keys.size());
    for (const auto& k : gen_keys) {
        key_views.emplace_back(k);
    }

    try {
        co_await store_->advance_generations(key_views, remaining_cache_options(options, deadline));
    } catch (...) {
        rethrow_unless_ignorable_cache_store_error(std::current_exception(), deadline, ignore_errors);
    }
    require_running(options.stop_token_);
    if (deadline.expired()) {
        throw_db_cache_timeout();
    }
}

task<void> db_query_cache_state::invalidate_committed_writes(const db_write_set& writes, request_io_metrics* io_metrics) {
    // Neither a caller deadline nor cache shutdown can undo database durability.
    return advance_generations(generation_keys(prefix_, std::span<const std::string>(writes.tables_), writes.wildcard_),
        ignore_errors_, io_metrics, {.timeout_ = std::chrono::seconds(5)}, {}, invalidation_context::committed_write);
}

task<void> db_query_cache_state::remove(std::span<const std::string_view> ids, request_io_metrics* io_metrics, operation_options options, stop_token request_stop) {
    require_open();
    for (const auto id : ids) {
        if (id.empty()) {
            throw std::invalid_argument("cache identifier must not be empty");
        }
    }
    std::vector<std::string> keys;
    keys.reserve(ids.size() * db_cache_shapes.size());
    for (const auto id : ids) {
        append_db_cache_id_keys(keys, prefix_, id);
    }
    return invalidate(std::move(keys), io_metrics, std::move(options), std::move(request_stop));
}

task<void> db_query_cache_state::clear(request_io_metrics* io_metrics, operation_options options, stop_token request_stop) {
    require_open();
    return invalidate(std::nullopt, io_metrics, std::move(options), std::move(request_stop));
}

}  // namespace ruvia::detail

namespace ruvia {

#ifdef RUVIA_ENABLE_REDIS
std::shared_ptr<db_query_cache_store> make_redis_query_cache_store(const redis_executor& redis) {
    if (!redis.worker().is_current()) {
        throw std::logic_error("Redis query cache store must be created on its bound worker");
    }
    return std::make_shared<detail::redis_query_cache_store>(redis);
}
#endif

db_query_result_cache::db_query_result_cache(detail::db_query_cache_state& state_value, ::ruvia::operation_scope& scope, request_io_metrics* io_metrics, operation_options options, stop_token request_stop) noexcept :
    state_(&state_value),
    io_metrics_(io_metrics),
    options_(std::move(options)),
    request_stop_(std::move(request_stop)),
    registration_(scope, *this) {}

db_query_result_cache::db_query_result_cache(const db_query_result_cache& other) noexcept :
    state_(other.state_),
    io_metrics_(other.io_metrics_),
    options_(other.options_),
    request_stop_(other.request_stop_),
    registration_(other.registration_, *this) {}

void db_query_result_cache::expire_capability() noexcept {
    state_ = nullptr;
    io_metrics_ = nullptr;
    options_ = {};
    request_stop_ = {};
}

task<void> db_query_result_cache::remove(std::span<const std::string_view> ids) const {
    registration_.require_active();
    return registration_.attach(state_->remove(ids, io_metrics_, options_, request_stop_));
}

task<void> db_query_result_cache::invalidate_tags(std::span<const std::string_view> tags) const {
    registration_.require_active();
    return registration_.attach(state_->invalidate_tags(tags, io_metrics_, options_, request_stop_));
}

task<void> db_query_result_cache::clear() const {
    registration_.require_active();
    return registration_.attach(state_->clear(io_metrics_, options_, request_stop_));
}

}  // namespace ruvia
