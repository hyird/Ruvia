#include "postgresql/postgresql_codec.h"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <libpq-fe.h>

#include "ruvia/binary_text_encoding.h"
#include "ruvia/crypto.h"
#include "ruvia/db_result.h"
#include "ruvia/decimal_text.h"
#include "ruvia/ip_address.h"
#include "ruvia/model_scalars.h"

namespace ruvia::detail {
namespace {

// PostgreSQL built-in pg_type OIDs.
constexpr unsigned int pg_bool_oid = 16;
constexpr unsigned int pg_bytea_oid = 17;
constexpr unsigned int pg_name_oid = 19;
constexpr unsigned int pg_int8_oid = 20;
constexpr unsigned int pg_int2_oid = 21;
constexpr unsigned int pg_int4_oid = 23;
constexpr unsigned int pg_text_oid = 25;
constexpr unsigned int pg_oid_oid = 26;
constexpr unsigned int pg_xid_oid = 28;
constexpr unsigned int pg_cid_oid = 29;
constexpr unsigned int pg_json_oid = 114;
constexpr unsigned int pg_xml_oid = 142;
constexpr unsigned int pg_cidr_oid = 650;
constexpr unsigned int pg_float4_oid = 700;
constexpr unsigned int pg_float8_oid = 701;
constexpr unsigned int pg_inet_oid = 869;
constexpr unsigned int pg_bpchar_oid = 1042;
constexpr unsigned int pg_varchar_oid = 1043;
constexpr unsigned int pg_date_oid = 1082;
constexpr unsigned int pg_time_oid = 1083;
constexpr unsigned int pg_timestamp_oid = 1114;
constexpr unsigned int pg_timestamptz_oid = 1184;
constexpr unsigned int pg_numeric_oid = 1700;
constexpr unsigned int pg_uuid_oid = 2950;
constexpr unsigned int pg_jsonb_oid = 3802;

// PostgreSQL epoch 2000-01-01 00:00:00 UTC relative to Unix 1970-01-01 00:00:00 UTC.
constexpr std::int64_t pg_epoch_days_offset = 10957LL;
constexpr std::int64_t pg_epoch_micros_offset = pg_epoch_days_offset * 86'400'000'000LL;
// 公历每 400 年重复一次。先平移到 chrono::year 可表示的年份，再补回真实年份。
constexpr std::chrono::days pg_calendar_cycle{146097};
constexpr std::int64_t min_chrono_unix_days = std::chrono::sys_days{(std::chrono::year::min)() / std::chrono::January / std::chrono::day{1}}.time_since_epoch().count();
constexpr std::int64_t max_chrono_unix_days = std::chrono::sys_days{(std::chrono::year::max)() / std::chrono::December / std::chrono::day{31}}.time_since_epoch().count();

// slot 已包含四位年份的 ISO 日期（或时间戳）。PG 没有公元 0 年。
[[nodiscard]] std::size_t replace_pg_calendar_year(char* slot, std::size_t length, int year) noexcept {
    std::array<char, 12> digits;
    const auto end = std::to_chars(digits.data(), digits.data() + digits.size(), year > 0 ? year : 1 - year).ptr;
    const auto count = static_cast<std::size_t>(end - digits.data());
    const auto width = (std::max)(count, std::size_t{4});
    std::memmove(slot + width, slot + 4, length - 4);
    std::fill_n(slot, width - count, '0');
    std::memcpy(slot + width - count, digits.data(), count);
    length += width - 4;
    if (year <= 0) {
        std::memcpy(slot + length, " BC", 3);
        length += 3;
    }
    return length;
}

void validate_postgresql_date_param(civil_date value) {
    // sys_days normalizes invalid month/day combinations instead of rejecting them.
    if (!value.ok()) {
        throw std::invalid_argument("PostgreSQL date parameter must be a valid calendar date");
    }
}

constexpr std::uint16_t read_be_u16(const std::byte* p) noexcept {
    return static_cast<std::uint16_t>((std::to_integer<std::uint16_t>(p[0]) << 8) | std::to_integer<std::uint16_t>(p[1]));
}

constexpr std::int16_t read_be_i16(const std::byte* p) noexcept {
    return static_cast<std::int16_t>(read_be_u16(p));
}

constexpr std::uint32_t read_be_u32(const std::byte* p) noexcept {
    return (std::to_integer<std::uint32_t>(p[0]) << 24) |
        (std::to_integer<std::uint32_t>(p[1]) << 16) |
        (std::to_integer<std::uint32_t>(p[2]) << 8) |
        std::to_integer<std::uint32_t>(p[3]);
}

constexpr std::int32_t read_be_i32(const std::byte* p) noexcept {
    return static_cast<std::int32_t>(read_be_u32(p));
}

constexpr std::uint64_t read_be_u64(const std::byte* p) noexcept {
    return (static_cast<std::uint64_t>(read_be_u32(p)) << 32) | static_cast<std::uint64_t>(read_be_u32(p + 4));
}

constexpr std::int64_t read_be_i64(const std::byte* p) noexcept {
    return static_cast<std::int64_t>(read_be_u64(p));
}

void write_be_u16(char* dst, std::uint16_t v) noexcept {
    dst[0] = static_cast<char>((v >> 8) & 0xffU);
    dst[1] = static_cast<char>(v & 0xffU);
}

void write_be_u32(char* dst, std::uint32_t v) noexcept {
    dst[0] = static_cast<char>((v >> 24) & 0xffU);
    dst[1] = static_cast<char>((v >> 16) & 0xffU);
    dst[2] = static_cast<char>((v >> 8) & 0xffU);
    dst[3] = static_cast<char>(v & 0xffU);
}

void write_be_u64(char* dst, std::uint64_t v) noexcept {
    write_be_u32(dst, static_cast<std::uint32_t>(v >> 32));
    write_be_u32(dst + 4, static_cast<std::uint32_t>(v & 0xffffffffULL));
}

[[nodiscard]] int encode_pg_binary_numeric(const ::ruvia::decimal& value, char* dst) noexcept {
    if (value.is_zero()) {
        write_be_u16(dst + 0, 0U);
        write_be_u16(dst + 2, 0U);
        write_be_u16(dst + 4, 0x0000U);
        write_be_u16(dst + 6, static_cast<std::uint16_t>(value.scale()));
        return 8;
    }

    std::array<char, decimal::max_text_size> text_buf{};
    std::string_view text = value.format_to(text_buf);
    const std::uint16_t sign = (!text.empty() && text.front() == '-') ? 0x4000U : 0x0000U;
    if (!text.empty() && text.front() == '-') {
        text.remove_prefix(1);
    }

    const auto dot = text.find('.');
    std::string_view int_part = (dot == std::string_view::npos) ? text : text.substr(0, dot);
    std::string_view frac_part = (dot == std::string_view::npos) ? std::string_view{} : text.substr(dot + 1);
    while (!int_part.empty() && int_part.front() == '0') {
        int_part.remove_prefix(1);
    }
    while (!frac_part.empty() && frac_part.back() == '0') {
        frac_part.remove_suffix(1);
    }

    std::array<std::uint16_t, 16> digits{};
    std::size_t ndigits = 0;
    std::int16_t weight = 0;

    if (!int_part.empty()) {
        const std::size_t int_groups = (int_part.size() + 3U) / 4U;
        weight = static_cast<std::int16_t>(int_groups - 1U);
        std::size_t first_len = int_part.size() % 4U;
        if (first_len == 0) {
            first_len = 4U;
        }
        std::size_t pos = 0;
        for (std::size_t g = 0; g < int_groups; ++g) {
            const std::size_t len = (g == 0) ? first_len : 4U;
            std::uint16_t chunk = 0;
            for (std::size_t k = 0; k < len; ++k) {
                chunk = static_cast<std::uint16_t>(chunk * 10U + static_cast<unsigned>(int_part[pos++] - '0'));
            }
            digits[ndigits++] = chunk;
        }
    }

    if (!frac_part.empty()) {
        const std::size_t frac_groups = (frac_part.size() + 3U) / 4U;
        std::size_t pos = 0;
        for (std::size_t g = 0; g < frac_groups; ++g) {
            std::uint16_t chunk = 0;
            for (std::size_t k = 0; k < 4U; ++k) {
                const char ch = (pos < frac_part.size()) ? frac_part[pos++] : '0';
                chunk = static_cast<std::uint16_t>(chunk * 10U + static_cast<unsigned>(ch - '0'));
            }
            if (ndigits == 0 && chunk == 0) {
                --weight;
            } else {
                digits[ndigits++] = chunk;
            }
        }
        if (ndigits > 0 && int_part.empty()) {
            weight = static_cast<std::int16_t>(weight - 1);
        }
    }

    while (ndigits > 0 && digits[ndigits - 1] == 0) {
        --ndigits;
    }

    if (ndigits == 0) {
        write_be_u16(dst + 0, 0U);
        write_be_u16(dst + 2, 0U);
        write_be_u16(dst + 4, 0x0000U);
        write_be_u16(dst + 6, static_cast<std::uint16_t>(value.scale()));
        return 8;
    }

    write_be_u16(dst + 0, static_cast<std::uint16_t>(ndigits));
    write_be_u16(dst + 2, static_cast<std::uint16_t>(weight));
    write_be_u16(dst + 4, sign);
    write_be_u16(dst + 6, static_cast<std::uint16_t>(value.scale()));
    for (std::size_t i = 0; i < ndigits; ++i) {
        write_be_u16(dst + 8 + i * 2U, digits[i]);
    }
    return static_cast<int>(8U + ndigits * 2U);
}

void validate_postgresql_string_param(std::string_view value) {
    if (value.find('\0') != std::string_view::npos) {
        throw std::invalid_argument("PostgreSQL string parameter must not contain NUL bytes");
    }
    if (value.size() > static_cast<std::size_t>((std::numeric_limits<int>::max)())) {
        throw std::length_error("PostgreSQL parameter is too large");
    }
}

void validate_postgresql_bytes_param(byte_view value) {
    if (value.size() > static_cast<std::size_t>((std::numeric_limits<int>::max)())) {
        throw std::length_error("PostgreSQL binary parameter is too large");
    }
}

void validate_postgresql_double_param(double value) {
    if (!std::isfinite(value)) {
        throw std::invalid_argument("database double value must be finite");
    }
}

// Bind selects one format for the entire result. Keep that choice and the
// decoder for each actual RowDescription in the same OID table. Arrays and
// user-defined types need the server's text output, including session settings.
enum class pg_field_codec : std::uint8_t {
    text,
    text_bytea,
    text_bool,
    text_int2,
    text_int4,
    text_int8,
    text_uint4,
    text_float4,
    text_float8,
    text_uuid,
    text_date,
    text_timestamp,
    text_numeric,
    binary_bytea,
    binary_bool,
    binary_int2,
    binary_int4,
    binary_int8,
    binary_uint4,
    binary_float4,
    binary_float8,
    binary_uuid,
    binary_date,
    binary_timestamp,
    binary_timestamptz,
    binary_numeric,
    binary_jsonb,
    binary_inet,
    binary_time,
    unsupported_binary,
};

struct pg_column_codecs final {
    pg_field_codec text_;
    pg_field_codec binary_;
};

[[nodiscard]] constexpr pg_column_codecs pg_codecs_for(unsigned int oid) noexcept {
    using enum pg_field_codec;
    switch (oid) {
        case pg_bytea_oid:
            return {text_bytea, binary_bytea};
        case pg_bool_oid:
            return {text_bool, binary_bool};
        case pg_int2_oid:
            return {text_int2, binary_int2};
        case pg_int4_oid:
            return {text_int4, binary_int4};
        case pg_int8_oid:
            return {text_int8, binary_int8};
        case pg_oid_oid:
        case pg_xid_oid:
        case pg_cid_oid:
            return {text_uint4, binary_uint4};
        case pg_float4_oid:
            return {text_float4, binary_float4};
        case pg_float8_oid:
            return {text_float8, binary_float8};
        case pg_uuid_oid:
            return {text_uuid, binary_uuid};
        case pg_date_oid:
            return {text_date, binary_date};
        case pg_timestamp_oid:
            return {text_timestamp, binary_timestamp};
        case pg_timestamptz_oid:
            return {text_timestamp, binary_timestamptz};
        case pg_numeric_oid:
            return {text_numeric, binary_numeric};
        case pg_jsonb_oid:
            return {text, binary_jsonb};
        case pg_inet_oid:
        case pg_cidr_oid:
            return {text, binary_inet};
        case pg_time_oid:
            return {text, binary_time};
        case pg_text_oid:
        case pg_varchar_oid:
        case pg_bpchar_oid:
        case pg_name_oid:
        case pg_json_oid:
        case pg_xml_oid:
            return {text, text};
        default:
            // Includes catalog "char" (OID 18): its zero byte is empty in
            // text output, not a NUL that could be rebound as a text parameter.
            return {text, unsupported_binary};
    }
}

void append_pg_binary_numeric_field(db_rows_storage& storage, const std::byte* data, std::size_t len) {
    if (len < 8U || (len & 1U) != 0U) {
        throw postgresql_protocol_failure("PostgreSQL binary numeric has invalid length");
    }
    const int ndigits = read_be_u16(data);
    const int first_weight = read_be_i16(data + 2);
    const auto sign = read_be_u16(data + 4);
    const int scale = read_be_u16(data + 6);
    if (len != 8U + static_cast<std::size_t>(ndigits) * 2U) {
        throw postgresql_protocol_failure("PostgreSQL binary numeric digit count mismatch");
    }
    switch (sign) {
        case 0x0000U:
        case 0x4000U:
            break;
        case 0xC000U:
            return db_result_access::append_text(storage, "NaN");
        case 0xD000U:
            return db_result_access::append_text(storage, "Infinity");
        case 0xF000U:
            return db_result_access::append_text(storage, "-Infinity");
        default:
            throw postgresql_protocol_failure("PostgreSQL binary numeric has unsupported sign");
    }

    // PostgreSQL stores base-10000 groups, omitting leading and trailing
    // zero groups. Weight zero is the group immediately before the point.
    const auto group = [data, first_weight, ndigits](int weight) -> std::uint16_t {
        const int index = first_weight - weight;
        if (index < 0 || index >= ndigits) {
            return 0;
        }
        const auto value = read_be_u16(data + 8U + static_cast<std::size_t>(index) * 2U);
        if (value >= 10000U) {
            throw postgresql_protocol_failure("PostgreSQL binary numeric digit out of range");
        }
        return value;
    };
    const int highest = (std::max)(0, first_weight);
    const int lowest = -((scale + 3) / 4);
    const auto first = group(highest);
    const auto integer_digits = static_cast<std::size_t>(highest) * 4U + decimal_size(first);
    const bool negative = sign == 0x4000U && ndigits != 0;

    // The zero before the point is free; all fractional positions count.
    // 28 digits fit in 96 bits. Keep the low 32 separate so a whole group
    // can be accumulated without a non-standard 128-bit intermediate.
    static_assert(decimal::max_digits <= 28);
    const auto precision = (highest == 0 && first == 0 ? 0U : integer_digits) + static_cast<std::size_t>(scale);
    if (precision <= decimal::max_digits) {
        std::uint64_t upper = 0;
        std::uint32_t lower = first;
        for (int weight = highest - 1; weight >= lowest; --weight) {
            auto value = group(weight);
            std::uint64_t base = 10000;
            for (int padding = -4 * weight - scale; padding > 0; --padding) {
                value /= 10;
                base /= 10;
            }
            const auto next = lower * base + value;
            lower = static_cast<std::uint32_t>(next);
            upper = upper * base + (next >> 32);
        }
        db_result_access::append_decimal(storage, decimal_parse_access::from_parts(upper >> 32, (upper << 32) | lower, static_cast<std::uint8_t>(scale), negative));
        return;
    }

    // Wider values retain their exact spelling in the result's own storage.
    auto& text = storage.text_arena_;
    const auto offset = text.size();
    try {
        if (negative) {
            text.push_back('-');
        }
        append_decimal(text, first);
        for (int weight = highest - 1; weight >= lowest; --weight) {
            if (weight == -1) {
                text.push_back('.');
            }
            std::array<char, 4> digits;
            write_padded_decimal(digits, group(weight));
            const auto count = (std::min)(4, scale + 4 * (weight + 1));
            text.append(digits.data(), static_cast<std::size_t>(count));
        }
        // Both weight and scale are 16-bit fields.
        storage.cells_.push_back({offset, static_cast<std::uint32_t>(text.size() - offset), db_cell_kind::wire_text});
    } catch (...) {
        text.resize(offset);
        throw;
    }
}

[[nodiscard]] std::optional<civil_date> parse_pg_date(std::string_view text) noexcept {
    const bool bc = text.ends_with(" BC");
    if (bc) {
        text.remove_suffix(3);
    }
    // 五位 AD 年份在构造 chrono::year 之前检查，避免窄化后绕回四位年份。
    if (text.size() != 10 && (text.size() != 11 || text.substr(0, 5) > "32767")) {
        return std::nullopt;
    }
    return try_parse_db_calendar_date(text, text.size() - 6, bc);
}

[[nodiscard]] std::string_view format_pg_wide_date_text(pg_temporal_buffer slot, std::chrono::days since_unix) {
    const civil_date representative{std::chrono::sys_days{since_unix % pg_calendar_cycle}};
    format_model_civil_date(representative, slot.first<civil_date_wire_size>());
    const int year = static_cast<int>(representative.year()) + static_cast<int>(since_unix / pg_calendar_cycle) * 400;
    return {slot.data(), replace_pg_calendar_year(slot.data(), civil_date_wire_size, year)};
}

[[nodiscard]] civil_date decode_pg_binary_date(std::int32_t pg_days) {
    const std::int64_t unix_days = static_cast<std::int64_t>(pg_days) + pg_epoch_days_offset;
    if (unix_days < min_chrono_unix_days || unix_days > max_chrono_unix_days) {
        throw postgresql_protocol_failure("PostgreSQL binary date out of supported range");
    }
    const std::chrono::sys_days sys{std::chrono::days{unix_days}};
    const civil_date ymd{sys};
    if (!ymd.ok()) {
        throw postgresql_protocol_failure("PostgreSQL binary date out of supported range");
    }
    return ymd;
}

void append_pg_binary_timestamp(db_rows_storage& storage, std::int64_t pg_micros, bool zoned) {
    using namespace std::chrono;
    constexpr sys_days epoch{year{2000} / January / 1};
    constexpr auto first = duration_cast<microseconds>(sys_days{year{0} / January / 1} - epoch);
    constexpr auto end = duration_cast<microseconds>(sys_days{year{10000} / January / 1} - epoch);
    const microseconds elapsed{pg_micros};
    if (elapsed >= first && elapsed < end) {
        db_result_access::append_timestamp(storage, utc_microseconds{elapsed + microseconds{pg_epoch_micros_offset}});
        return;
    }

    // Preserve extended years as PostgreSQL text. Reduce before shifting
    // epochs: the last decades of PG timestamps overflow Unix microseconds.
    constexpr microseconds cycle = pg_calendar_cycle;
    const utc_microseconds representative = epoch + elapsed % cycle;
    const civil_date date{floor<days>(representative)};
    const int full_year = static_cast<int>(date.year()) + static_cast<int>(elapsed / cycle) * 400;
    std::array<char, postgresql_params::value_slot_size> text;
    auto length = format_model_timestamp(representative, std::span(text).first<rfc3339_utc_max_size>()).size() - 1;  // omit Z
    text[civil_date_wire_size] = ' ';
    while (text[length - 1] == '0') {
        --length;
    }
    if (text[length - 1] == '.') {
        --length;
    }
    if (zoned) {
        std::memcpy(text.data() + length, "+00", 3);
        length += 3;
    }
    length = replace_pg_calendar_year(text.data(), length, full_year);
    db_result_access::append_text(storage, {text.data(), length});
}

void append_pg_binary_inet(db_rows_storage& storage, const std::byte* data, std::size_t len) {
    if (len < 4U) {
        throw postgresql_protocol_failure("PostgreSQL binary inet has invalid length");
    }
    const auto family = std::to_integer<std::uint8_t>(data[0]);
    const auto bits = std::to_integer<std::uint8_t>(data[1]);
    const auto addr_len = std::to_integer<std::uint8_t>(data[3]);
    if (len != 4U + addr_len) {
        throw postgresql_protocol_failure("PostgreSQL binary inet address length mismatch");
    }
    ip_address address;
    if (family == 2U && addr_len == 4U) {
        std::array<std::uint8_t, 4> bytes;
        std::memcpy(bytes.data(), data + 4, bytes.size());
        address = ip_address::ipv4(bytes);
    } else if (family == 3U && addr_len == 16U) {
        std::array<std::uint8_t, 16> bytes;
        std::memcpy(bytes.data(), data + 4, bytes.size());
        address = ip_address::ipv6(bytes);
    } else {
        throw postgresql_protocol_failure("PostgreSQL binary inet has unsupported address family");
    }

    // Match text results after switching to prepared binary rows: compress
    // IPv6 zero runs and omit a full-width mask only for inet, not cidr.
    std::array<char, ip_prefix::max_text_size> text;
    if (bits == addr_len * 8U && data[2] == std::byte{0}) {
        db_result_access::append_text(storage, address.format_to(std::span(text).first<ip_address::max_text_size>()));
    } else {
        const auto prefix = ip_prefix::try_from_value(address, bits);
        if (!prefix) {
            throw postgresql_protocol_failure("PostgreSQL binary inet has invalid prefix length");
        }
        db_result_access::append_text(storage, prefix->format_to(text));
    }
}

template <typename float_type>
[[nodiscard]] std::optional<float_type> try_parse_pg_text_float(std::string_view raw) noexcept {
    if (const auto parsed = parse_text_scalar<float_type>(raw)) {
        return *parsed;
    }
    if (raw == "NaN") {
        return std::numeric_limits<float_type>::quiet_NaN();
    }
    if (raw == "Infinity") {
        return std::numeric_limits<float_type>::infinity();
    }
    if (raw == "-Infinity") {
        return -std::numeric_limits<float_type>::infinity();
    }
    return std::nullopt;
}

[[nodiscard]] pg_field_codec pg_result_codec(const PGresult& result, int column) noexcept {
    const auto codecs = pg_codecs_for(PQftype(&result, column));
    return PQfformat(&result, column) == 0 ? codecs.text_ : codecs.binary_;
}

void append_pg_field(db_rows_storage& storage, const PGresult& result_value, int row_index, int field_index, pg_field_codec codec) {
    if (PQgetisnull(&result_value, row_index, field_index) != 0) {
        db_result_access::append_null(storage);
        return;
    }
    const auto* raw_ptr = PQgetvalue(&result_value, row_index, field_index);
    const int raw_length = PQgetlength(&result_value, row_index, field_index);
    if (raw_length < 0) {
        throw postgresql_protocol_failure("PostgreSQL result reported negative field length");
    }
    const auto len = static_cast<std::size_t>(raw_length);
    const std::string_view raw(raw_ptr, len);
    const auto* bytes = reinterpret_cast<const std::byte*>(raw_ptr);
    switch (codec) {
        case pg_field_codec::text:
            break;
        case pg_field_codec::text_bytea:
            try {
                append_unescaped_postgresql_bytea(storage, raw);
            } catch (const conversion_error& err) {
                throw postgresql_protocol_failure(err.what());
            }
            return;
        case pg_field_codec::text_bool:
            if (raw == "t" || raw == "true") {
                db_result_access::append_bool(storage, true);
                return;
            }
            if (raw == "f" || raw == "false") {
                db_result_access::append_bool(storage, false);
                return;
            }
            break;
        case pg_field_codec::text_int2:
            if (const auto parsed = parse_text_scalar<std::int16_t>(raw)) {
                db_result_access::append_signed(storage, static_cast<std::int64_t>(*parsed));
                return;
            }
            break;
        case pg_field_codec::text_int4:
            if (const auto parsed = parse_text_scalar<std::int32_t>(raw)) {
                db_result_access::append_signed(storage, static_cast<std::int64_t>(*parsed));
                return;
            }
            break;
        case pg_field_codec::text_int8:
            if (const auto parsed = parse_text_scalar<std::int64_t>(raw)) {
                db_result_access::append_signed(storage, *parsed);
                return;
            }
            break;
        case pg_field_codec::text_uint4:
            if (const auto parsed = parse_text_scalar<std::uint32_t>(raw)) {
                db_result_access::append_unsigned(storage, static_cast<std::uint64_t>(*parsed));
                return;
            }
            break;
        case pg_field_codec::text_float4:
            if (const auto parsed = try_parse_pg_text_float<float>(raw)) {
                db_result_access::append_float(storage, *parsed);
                return;
            }
            break;
        case pg_field_codec::text_float8:
            if (const auto parsed = try_parse_pg_text_float<double>(raw)) {
                db_result_access::append_double(storage, *parsed);
                return;
            }
            break;
        case pg_field_codec::text_uuid:
            if (const auto parsed = ::ruvia::uuid::try_parse(raw)) {
                const auto octets = parsed->bytes();
                db_result_access::append_uuid(storage, octets);
                return;
            }
            break;
        case pg_field_codec::text_date:
            if (const auto parsed = parse_pg_date(raw)) {
                db_result_access::append_date(storage, *parsed);
                return;
            }
            break;
        case pg_field_codec::text_timestamp:
            if (const auto parsed = parse_text_scalar<utc_microseconds>(raw)) {
                if (try_rfc3339_microseconds(*parsed).has_value()) {
                    db_result_access::append_timestamp(storage, *parsed);
                    return;
                }
            }
            break;
        case pg_field_codec::text_numeric:
            if (const auto parsed = decimal::try_parse(raw)) {
                db_result_access::append_decimal(storage, *parsed);
                return;
            }
            break;
        case pg_field_codec::binary_bool:
            if (len != 1U) {
                throw postgresql_protocol_failure("PostgreSQL binary bool has invalid length");
            }
            db_result_access::append_bool(storage, std::to_integer<std::uint8_t>(bytes[0]) != 0);
            return;
        case pg_field_codec::binary_int2:
            if (len != 2U) {
                throw postgresql_protocol_failure("PostgreSQL binary int2 has invalid length");
            }
            db_result_access::append_signed(storage, static_cast<std::int64_t>(read_be_i16(bytes)));
            return;
        case pg_field_codec::binary_int4:
            if (len != 4U) {
                throw postgresql_protocol_failure("PostgreSQL binary int4 has invalid length");
            }
            db_result_access::append_signed(storage, static_cast<std::int64_t>(read_be_i32(bytes)));
            return;
        case pg_field_codec::binary_int8:
            if (len != 8U) {
                throw postgresql_protocol_failure("PostgreSQL binary int8 has invalid length");
            }
            db_result_access::append_signed(storage, read_be_i64(bytes));
            return;
        case pg_field_codec::binary_uint4:
            if (len != 4U) {
                throw postgresql_protocol_failure("PostgreSQL binary unsigned 32-bit id has invalid length");
            }
            db_result_access::append_unsigned(storage, static_cast<std::uint64_t>(read_be_u32(bytes)));
            return;
        case pg_field_codec::binary_float4:
            if (len != 4U) {
                throw postgresql_protocol_failure("PostgreSQL binary float4 has invalid length");
            }
            db_result_access::append_float(storage, std::bit_cast<float>(read_be_u32(bytes)));
            return;
        case pg_field_codec::binary_float8:
            if (len != 8U) {
                throw postgresql_protocol_failure("PostgreSQL binary float8 has invalid length");
            }
            db_result_access::append_double(storage, std::bit_cast<double>(read_be_u64(bytes)));
            return;
        case pg_field_codec::binary_bytea:
            db_result_access::append_bytes(storage, byte_view(bytes, len));
            return;
        case pg_field_codec::binary_uuid:
            if (len != 16U) {
                throw postgresql_protocol_failure("PostgreSQL binary uuid has invalid length");
            }
            db_result_access::append_uuid(storage, byte_view(bytes, 16U));
            return;
        case pg_field_codec::binary_date:
            if (len != 4U) {
                throw postgresql_protocol_failure("PostgreSQL binary date has invalid length");
            }
            {
                const auto days = read_be_i32(bytes);
                if (days == (std::numeric_limits<std::int32_t>::max)()) {
                    db_result_access::append_text(storage, "infinity");
                } else if (days == (std::numeric_limits<std::int32_t>::min)()) {
                    db_result_access::append_text(storage, "-infinity");
                } else if (const std::int64_t unix_days = static_cast<std::int64_t>(days) + pg_epoch_days_offset;
                    unix_days < min_chrono_unix_days || unix_days > max_chrono_unix_days) {
                    // 合法的 PG DATE 可能超出 chrono::year；保留文本，不能把它截成另一个日期。
                    std::array<char, postgresql_params::value_slot_size> text;
                    db_result_access::append_text(storage, format_pg_wide_date_text(text, std::chrono::days{unix_days}));
                } else {
                    db_result_access::append_date(storage, decode_pg_binary_date(days));
                }
            }
            return;
        case pg_field_codec::binary_timestamp:
        case pg_field_codec::binary_timestamptz:
            if (len != 8U) {
                throw postgresql_protocol_failure("PostgreSQL binary timestamp has invalid length");
            }
            {
                const auto us = read_be_i64(bytes);
                if (us == (std::numeric_limits<std::int64_t>::max)()) {
                    db_result_access::append_text(storage, "infinity");
                } else if (us == (std::numeric_limits<std::int64_t>::min)()) {
                    db_result_access::append_text(storage, "-infinity");
                } else {
                    append_pg_binary_timestamp(storage, us, codec == pg_field_codec::binary_timestamptz);
                }
            }
            return;
        case pg_field_codec::binary_numeric:
            append_pg_binary_numeric_field(storage, bytes, len);
            return;
        case pg_field_codec::binary_jsonb:
            if (len == 0U || std::to_integer<std::uint8_t>(bytes[0]) != 1U) {
                throw postgresql_protocol_failure("PostgreSQL binary jsonb version unsupported");
            }
            db_result_access::append_text(storage, std::string_view(raw_ptr + 1, len - 1U));
            return;
        case pg_field_codec::binary_inet:
            append_pg_binary_inet(storage, bytes, len);
            return;
        case pg_field_codec::binary_time:
            if (len != 8U) {
                throw postgresql_protocol_failure("PostgreSQL binary time has invalid length");
            }
            {
                const auto micros = read_be_i64(bytes);
                if (micros < 0) {
                    throw postgresql_protocol_failure("PostgreSQL binary time negative");
                }
                const auto total_sec = micros / 1'000'000LL;
                const auto rem_us = micros % 1'000'000LL;
                const auto hh = total_sec / 3600LL;
                const auto mm = (total_sec / 60LL) % 60LL;
                const auto ss = total_sec % 60LL;
                std::string text;
                if (hh < 10) {
                    text.push_back('0');
                }
                append_decimal(text, hh);
                text.push_back(':');
                if (mm < 10) {
                    text.push_back('0');
                }
                append_decimal(text, mm);
                text.push_back(':');
                if (ss < 10) {
                    text.push_back('0');
                }
                append_decimal(text, ss);
                if (rem_us > 0) {
                    text.push_back('.');
                    std::array<char, 6> us_buf{};
                    auto v = rem_us;
                    for (int idx = 5; idx >= 0; --idx) {
                        us_buf[static_cast<std::size_t>(idx)] = static_cast<char>('0' + (v % 10));
                        v /= 10;
                    }
                    std::size_t keep = 6;
                    while (keep > 0 && us_buf[keep - 1] == '0') {
                        --keep;
                    }
                    text.append(us_buf.data(), keep);
                }
                db_result_access::append_text(storage, text);
            }
            return;
        case pg_field_codec::unsupported_binary:
            throw postgresql_protocol_failure("PostgreSQL returned a binary field without a negotiated decoder");
    }
    db_result_access::append_text(storage, raw);
}

void append_pg_single_row(db_rows_storage& storage, const PGresult& result, std::size_t field_count) {
    for (std::size_t field = 0; field < field_count; ++field) {
        const int column = static_cast<int>(field);
        append_pg_field(storage, result, 0, column, pg_result_codec(result, column));
    }
    db_result_access::finish_row(storage);
}

constexpr char pg_binary_false_byte = '\x00';
constexpr char pg_binary_true_byte = '\x01';
constexpr std::size_t pg_integer_text_scratch_bytes = 24;
constexpr std::size_t pg_decimal_binary_scratch_bytes = 40;

[[nodiscard]] std::int32_t encode_pg_binary_date_days(civil_date ymd) noexcept {
    static_assert(min_chrono_unix_days - pg_epoch_days_offset > (std::numeric_limits<std::int32_t>::min)());
    static_assert(max_chrono_unix_days - pg_epoch_days_offset < (std::numeric_limits<std::int32_t>::max)());
    return static_cast<std::int32_t>(std::chrono::sys_days{ymd}.time_since_epoch().count() - pg_epoch_days_offset);
}

struct postgresql_param_layout final {
    unsigned int oid_{0U};
    std::size_t scratch_bytes_{0U};
};

[[nodiscard]] postgresql_param_layout classify_and_validate_postgresql_param(const db_value& param) {
    switch (param.type()) {
        case db_value_type::null:
            return {};
        case db_value_type::string:
            validate_postgresql_string_param(db_value_access::owned_text(param));
            return {};
        case db_value_type::bytes:
            validate_postgresql_bytes_param(db_value_access::owned_byte_span(param));
            return {pg_bytea_oid, 0U};
        case db_value_type::bool_:
            return {db_value_access::pg_contextual(param) ? 0U : pg_bool_oid, 0U};
        case db_value_type::signed_value:
            return db_value_access::pg_contextual(param)
                ? postgresql_param_layout{0U, pg_integer_text_scratch_bytes}
                : postgresql_param_layout{pg_int8_oid, 8U};
        case db_value_type::unsigned_value: {
            const std::uint64_t v = param.unsigned_value();
            if (!db_value_access::pg_contextual(param) && v <= static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)())) {
                return {pg_int8_oid, 8U};
            }
            return {0U, pg_integer_text_scratch_bytes};
        }
        case db_value_type::double_:
            validate_postgresql_double_param(param.double_value());
            return {pg_float8_oid, 8U};
        case db_value_type::civil_date:
            validate_postgresql_date_param(param.civil_date_value());
            return {pg_date_oid, 4U};
        case db_value_type::utc_microseconds:
            return {0U, postgresql_params::value_slot_size};
        case db_value_type::uuid:
            return {pg_uuid_oid, 16U};
        case db_value_type::decimal:
            return {pg_numeric_oid, pg_decimal_binary_scratch_bytes};
    }
    return {};
}

}  // namespace

std::string_view encode_pg_date(pg_temporal_buffer slot, civil_date value) {
    const int year = static_cast<int>(value.year());
    if (year > 0 && year <= 9999) {
        format_model_civil_date(value, slot.first<civil_date_wire_size>());
        return {slot.data(), civil_date_wire_size};
    }
    validate_postgresql_date_param(value);
    return format_pg_wide_date_text(slot, std::chrono::sys_days{value}.time_since_epoch());
}

std::string_view encode_pg_timestamp(pg_temporal_buffer slot, utc_microseconds value) {
    // Up to six year digits, " BC", and a terminator for libpq text parameters.
    static_assert(postgresql_params::value_slot_size >= rfc3339_utc_max_size + 6);
    const auto buffer = slot.first<rfc3339_utc_max_size>();
    if (const auto text = format_rfc3339_utc_to(value, buffer, rfc3339_subsecond_precision::microseconds)) {
        if (!text->starts_with("0000")) {
            return *text;
        }
        return {slot.data(), replace_pg_calendar_year(slot.data(), text->size(), 0)};
    }
    constexpr std::chrono::microseconds cycle = pg_calendar_cycle;
    const auto elapsed = value.time_since_epoch();
    const utc_microseconds representative{elapsed % cycle};
    const auto text = format_model_timestamp(representative, buffer);
    const civil_date date{std::chrono::floor<std::chrono::days>(representative)};
    const auto year = static_cast<int>(date.year()) + static_cast<int>(elapsed / cycle) * 400;
    return {slot.data(), replace_pg_calendar_year(slot.data(), text.size(), year)};
}

db_error postgresql_protocol_failure(std::string_view message) {
    return db_error(backend_error_code::protocol_error, db_driver::postgresql, message,
        db_error_info{.kind_ = db_error_kind::protocol_mismatch});
}

std::uint64_t postgresql_affected_rows(pg_result& result_value) noexcept {
    const std::string_view count = PQcmdTuples(&result_value);
    return parse_integer<std::uint64_t>(count).value_or(0);
}

std::size_t postgresql_field_count(const pg_result& result_value) {
    const int field_count = PQnfields(&result_value);
    if (field_count < 0) {
        throw postgresql_protocol_failure("PostgreSQL result reported negative field count");
    }
    return static_cast<std::size_t>(field_count);
}

void populate_postgresql_column_names(std::vector<std::string>& column_names, pg_result& result_value, std::size_t field_count) {
    column_names.reserve(field_count);
    for (std::size_t field = 0; field < field_count; ++field) {
        const char* name = PQfname(&result_value, static_cast<int>(field));
        if (name == nullptr) {
            throw postgresql_protocol_failure("PostgreSQL result has an unnamed field");
        }
        column_names.emplace_back(name);
    }
}

bool pg_supports_binary_oid(unsigned int oid) noexcept {
    return pg_codecs_for(oid).binary_ != pg_field_codec::unsupported_binary;
}

bool postgresql_column_oids_match(const pg_result& result_value, std::span<const unsigned int> expected) {
    const auto field_count = postgresql_field_count(result_value);
    if (field_count != expected.size()) {
        return false;
    }
    for (std::size_t i = 0; i < field_count; ++i) {
        if (static_cast<unsigned int>(PQftype(&result_value, static_cast<int>(i))) != expected[i]) {
            return false;
        }
    }
    return true;
}

void materialize_result_storage(db_rows& output, pg_result& result_value) {
    const int raw_rows = PQntuples(&result_value);
    if (raw_rows < 0) {
        throw postgresql_protocol_failure("PostgreSQL result reported negative row count");
    }
    const auto row_count = static_cast<std::size_t>(raw_rows);
    const auto field_count = postgresql_field_count(result_value);
    auto& storage = db_result_access::storage(output);
    db_result_access::reserve_result(storage, row_count, field_count);
    populate_postgresql_column_names(storage.column_names_, result_value, field_count);
    db_result_access::finalize_columns(storage);
    if (row_count == 0) {
        return;
    }
    if (row_count == 1) {
        append_pg_single_row(storage, result_value, field_count);
        return;
    }

    // RowDescription is constant across the PGresult, not across executions.
    std::array<pg_field_codec, 64> local;
    const auto wide = field_count > local.size() ? std::make_unique_for_overwrite<pg_field_codec[]>(field_count) : nullptr;
    auto* const codecs = wide ? wide.get() : local.data();
    for (std::size_t field = 0; field < field_count; ++field) {
        codecs[field] = pg_result_codec(result_value, static_cast<int>(field));
    }
    for (int row = 0; row < raw_rows; ++row) {
        for (std::size_t field = 0; field < field_count; ++field) {
            append_pg_field(storage, result_value, row, static_cast<int>(field), codecs[field]);
        }
        db_result_access::finish_row(storage);
    }
}

void materialize_stream_single_row(pg_result& result_value, db_rows_storage& row_storage) {
    const auto field_count = postgresql_field_count(result_value);
    if (PQntuples(&result_value) != 1 || row_storage.column_names_.size() != field_count) {
        throw postgresql_protocol_failure("PostgreSQL stream row does not match its result metadata");
    }
    db_result_access::clear_stream_row(row_storage);
    append_pg_single_row(row_storage, result_value, field_count);
}

postgresql_statement_name make_postgresql_statement_name(std::string_view sql, std::span<const unsigned int> types) {
    sha256 key;
    key.update(sql);
    key.update(std::string_view("\0", 1));
    for (const auto type : types) {
        const std::array<char, 4> encoded{
            static_cast<char>((type >> 24) & 0xffU),
            static_cast<char>((type >> 16) & 0xffU),
            static_cast<char>((type >> 8) & 0xffU),
            static_cast<char>(type & 0xffU),
        };
        key.update({encoded.data(), encoded.size()});
    }
    const auto digest = key.finish();
    constexpr std::string_view prefix{"ruvia_"};
    postgresql_statement_name name{};
    prefix.copy(name.data(), prefix.size());
    (void)encode_lower_hex(std::span<char>(name).subspan(prefix.size(), name.size() - prefix.size() - 1),
        std::span<const std::byte>(digest.data(), (name.size() - prefix.size()) / 2));
    name.back() = '\0';
    return name;
}

postgresql_params::postgresql_params(std::span<const db_value> params) {
    encode(params);
}

void postgresql_params::encode_types(std::span<const db_value> params) {
    if (!std::in_range<int>(params.size())) {
        throw std::invalid_argument("too many PostgreSQL query parameters");
    }
    count_ = params.size();
    inline_scratch_mask_ = 0;
    if (params.empty()) {
        return;
    }
    if (params.size() <= inline_capacity) {
        for (std::size_t i = 0; i < params.size(); ++i) {
            inline_types_[i] = classify_and_validate_postgresql_param(params[i]).oid_;
        }
    } else {
        heap_types_.resize(params.size());
        for (std::size_t i = 0; i < params.size(); ++i) {
            heap_types_[i] = classify_and_validate_postgresql_param(params[i]).oid_;
        }
    }
}

void postgresql_params::encode(std::span<const db_value> params) {
    if (!std::in_range<int>(params.size())) {
        throw std::invalid_argument("too many PostgreSQL query parameters");
    }
    count_ = params.size();
    inline_scratch_mask_ = 0;
    if (params.empty()) {
        return;
    }

    const bool inline_params = params.size() <= inline_capacity;
    if (!inline_params) {
        heap_values_.resize(params.size());
        heap_types_.resize(params.size());
        heap_lengths_.resize(params.size());
        heap_formats_.resize(params.size());
    }

    std::size_t total_scratch = 0;
    for (std::size_t i = 0; i < params.size(); ++i) {
        const auto layout = classify_and_validate_postgresql_param(params[i]);
        total_scratch += layout.scratch_bytes_;
        if (inline_params) {
            inline_types_[i] = layout.oid_;
        } else {
            heap_types_[i] = layout.oid_;
        }
    }

    const bool use_inline_scratch = inline_params && total_scratch <= inline_scratch_size;
    if (!use_inline_scratch && total_scratch != 0) {
        heap_scratch_.resize(total_scratch);
    }

    std::size_t scratch_offset = 0;
    const auto alloc_scratch = [&](std::size_t index, std::size_t bytes_needed) noexcept -> char* {
        if (use_inline_scratch) {
            inline_scratch_offsets_[index] = static_cast<std::uint8_t>(scratch_offset);
            inline_scratch_mask_ = static_cast<std::uint8_t>(inline_scratch_mask_ | (1U << index));
            char* dst = inline_scratch_.data() + scratch_offset;
            scratch_offset += bytes_needed;
            return dst;
        }
        char* dst = heap_scratch_.data() + scratch_offset;
        scratch_offset += bytes_needed;
        return dst;
    };

    for (std::size_t i = 0; i < params.size(); ++i) {
        const auto& param = params[i];
        const char* data_ptr = nullptr;
        int length = 0;
        int format = 0;

        const auto encode_integer_text = [&](auto value) noexcept {
            char* slot = alloc_scratch(i, pg_integer_text_scratch_bytes);
            const auto formatted = std::to_chars(slot, slot + pg_integer_text_scratch_bytes - 1U, value);
            static_assert(pg_integer_text_scratch_bytes > std::numeric_limits<decltype(value)>::digits10 + 2U);
            *formatted.ptr = '\0';
            data_ptr = slot;
        };

        switch (param.type()) {
            case db_value_type::null:
                break;
            case db_value_type::string: {
                data_ptr = db_value_access::owned_text(param).c_str();
                break;
            }
            case db_value_type::bytes: {
                const auto raw = db_value_access::owned_byte_span(param);
                data_ptr = raw.empty() ? "" : reinterpret_cast<const char*>(raw.data());
                length = static_cast<int>(raw.size());
                format = 1;
                break;
            }
            case db_value_type::bool_: {
                if (db_value_access::pg_contextual(param)) {
                    data_ptr = param.bool_value() ? "true" : "false";
                } else {
                    data_ptr = param.bool_value() ? &pg_binary_true_byte : &pg_binary_false_byte;
                    length = 1;
                    format = 1;
                }
                break;
            }
            case db_value_type::signed_value: {
                if (db_value_access::pg_contextual(param)) {
                    encode_integer_text(param.signed_value());
                } else {
                    char* slot = alloc_scratch(i, 8U);
                    write_be_u64(slot, static_cast<std::uint64_t>(param.signed_value()));
                    data_ptr = slot;
                    length = 8;
                    format = 1;
                }
                break;
            }
            case db_value_type::unsigned_value: {
                const std::uint64_t v = param.unsigned_value();
                if (!db_value_access::pg_contextual(param) && v <= static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)())) {
                    char* slot = alloc_scratch(i, 8U);
                    write_be_u64(slot, v);
                    data_ptr = slot;
                    length = 8;
                    format = 1;
                } else {
                    encode_integer_text(v);
                }
                break;
            }
            case db_value_type::double_: {
                char* slot = alloc_scratch(i, 8U);
                write_be_u64(slot, std::bit_cast<std::uint64_t>(param.double_value()));
                data_ptr = slot;
                length = 8;
                format = 1;
                break;
            }
            case db_value_type::civil_date: {
                const auto pg_days = encode_pg_binary_date_days(param.civil_date_value());
                char* slot = alloc_scratch(i, 4U);
                write_be_u32(slot, static_cast<std::uint32_t>(pg_days));
                data_ptr = slot;
                length = 4;
                format = 1;
                break;
            }
            case db_value_type::utc_microseconds: {
                // timestamptz 转 timestamp 会应用会话时区。让服务器直接按目标类型
                // 解析同一个带 Z 的 UTC 值，而不是预先把所有参数定型为 timestamptz。
                const pg_temporal_buffer slot(alloc_scratch(i, value_slot_size), value_slot_size);
                const auto text = encode_pg_timestamp(slot, param.utc_microseconds_value());
                slot[text.size()] = '\0';
                data_ptr = slot.data();
                break;
            }
            case db_value_type::uuid: {
                char* slot = alloc_scratch(i, 16U);
                const auto id = param.uuid_value();
                const auto octets = id.bytes();
                std::memcpy(slot, octets.data(), 16U);
                data_ptr = slot;
                length = 16;
                format = 1;
                break;
            }
            case db_value_type::decimal: {
                char* slot = alloc_scratch(i, pg_decimal_binary_scratch_bytes);
                length = encode_pg_binary_numeric(param.decimal_value(), slot);
                data_ptr = slot;
                format = 1;
                break;
            }
        }

        if (inline_params) {
            inline_values_[i] = data_ptr;
            inline_lengths_[i] = length;
            inline_formats_[i] = format;
        } else {
            heap_values_[i] = data_ptr;
            heap_lengths_[i] = length;
            heap_formats_[i] = format;
        }
    }
}

postgresql_params::postgresql_params(postgresql_params&& other) noexcept :
    count_(std::exchange(other.count_, 0)),
    inline_scratch_(other.inline_scratch_),
    inline_values_(other.inline_values_),
    inline_types_(other.inline_types_),
    inline_lengths_(other.inline_lengths_),
    inline_formats_(other.inline_formats_),
    inline_scratch_offsets_(other.inline_scratch_offsets_),
    inline_scratch_mask_(std::exchange(other.inline_scratch_mask_, 0)),
    heap_scratch_(std::move(other.heap_scratch_)),
    heap_values_(std::move(other.heap_values_)),
    heap_types_(std::move(other.heap_types_)),
    heap_lengths_(std::move(other.heap_lengths_)),
    heap_formats_(std::move(other.heap_formats_)) {
    if (inline_scratch_mask_ != 0) {
        for (std::size_t idx = 0; idx < count_ && idx < inline_capacity; ++idx) {
            if ((inline_scratch_mask_ & (1U << idx)) != 0U) {
                inline_values_[idx] = inline_scratch_.data() + inline_scratch_offsets_[idx];
            }
        }
    }
}

}  // namespace ruvia::detail
