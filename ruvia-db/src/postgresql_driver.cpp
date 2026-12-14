#include "postgresql_driver.h"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <libpq-fe.h>

#include "db_pipeline.h"
#include "db_pool.h"
#include "db_slot_socket.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/client_tls.h"
#include "ruvia/crypto.h"
#include "ruvia/db_executor.h"
#include "ruvia/decimal_text.h"
#include "ruvia/dns_resolver.h"
#include "ruvia/http_header.h"

namespace ruvia::detail {
namespace {

using postgresql_pool = db_pool<postgresql_driver>;

// PostgreSQL built-in pg_type OIDs.
constexpr unsigned int pg_bool_oid = 16;
constexpr unsigned int pg_bytea_oid = 17;
constexpr unsigned int pg_char_oid = 18;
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
constexpr unsigned int pg_unknown_oid = 705;
constexpr unsigned int pg_inet_oid = 869;
constexpr unsigned int pg_bool_array_oid = 1000;
constexpr unsigned int pg_bytea_array_oid = 1001;
constexpr unsigned int pg_char_array_oid = 1002;
constexpr unsigned int pg_name_array_oid = 1003;
constexpr unsigned int pg_int2_array_oid = 1005;
constexpr unsigned int pg_int4_array_oid = 1007;
constexpr unsigned int pg_text_array_oid = 1009;
constexpr unsigned int pg_bpchar_array_oid = 1014;
constexpr unsigned int pg_varchar_array_oid = 1015;
constexpr unsigned int pg_int8_array_oid = 1016;
constexpr unsigned int pg_float4_array_oid = 1021;
constexpr unsigned int pg_float8_array_oid = 1022;
constexpr unsigned int pg_oid_array_oid = 1028;
constexpr unsigned int pg_bpchar_oid = 1042;
constexpr unsigned int pg_varchar_oid = 1043;
constexpr unsigned int pg_date_oid = 1082;
constexpr unsigned int pg_time_oid = 1083;
constexpr unsigned int pg_timestamp_oid = 1114;
constexpr unsigned int pg_timestamp_array_oid = 1115;
constexpr unsigned int pg_date_array_oid = 1182;
constexpr unsigned int pg_timestamptz_oid = 1184;
constexpr unsigned int pg_timestamptz_array_oid = 1185;
constexpr unsigned int pg_numeric_array_oid = 1231;
constexpr unsigned int pg_numeric_oid = 1700;
constexpr unsigned int pg_cstring_oid = 2275;
constexpr unsigned int pg_uuid_oid = 2950;
constexpr unsigned int pg_uuid_array_oid = 2951;
constexpr unsigned int pg_jsonb_oid = 3802;
constexpr unsigned int pg_jsonb_array_oid = 3807;
constexpr unsigned int pg_first_normal_oid = 16384;

// PostgreSQL epoch 2000-01-01 00:00:00 UTC relative to Unix 1970-01-01 00:00:00 UTC.
constexpr std::int64_t pg_epoch_days_offset = 10957LL;
constexpr std::int64_t pg_epoch_micros_offset = pg_epoch_days_offset * 86'400'000'000LL;
// 公历每 400 年重复一次。先平移到 chrono::year 可表示的年份，再补回真实年份。
constexpr std::chrono::days pg_calendar_cycle{146097};
constexpr std::int64_t min_chrono_unix_days = std::chrono::sys_days{(std::chrono::year::min)() / std::chrono::January / std::chrono::day{1}}.time_since_epoch().count();
constexpr std::int64_t max_chrono_unix_days = std::chrono::sys_days{(std::chrono::year::max)() / std::chrono::December / std::chrono::day{31}}.time_since_epoch().count();
constexpr std::int64_t min_four_digit_unix_days = std::chrono::sys_days{std::chrono::year{0} / std::chrono::January / std::chrono::day{1}}.time_since_epoch().count();
constexpr std::int64_t max_four_digit_unix_days = std::chrono::sys_days{std::chrono::year{9999} / std::chrono::December / std::chrono::day{31}}.time_since_epoch().count();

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

void encode_pg_timestamp(char* slot, utc_microseconds value) {
    const std::span<char, rfc3339_utc_max_size> buffer(slot, rfc3339_utc_max_size);
    if (const auto text = format_rfc3339_utc_to(value, buffer, rfc3339_subsecond_precision::microseconds)) {
        const auto length = text->starts_with("0000") ? replace_pg_calendar_year(slot, text->size(), 0) : text->size();
        slot[length] = '\0';
        return;
    }
    constexpr std::chrono::microseconds cycle = pg_calendar_cycle;
    const auto elapsed = value.time_since_epoch();
    const utc_microseconds representative{elapsed % cycle};
    const auto text = format_model_timestamp(representative, buffer);
    const civil_date date{std::chrono::floor<std::chrono::days>(representative)};
    const auto year = static_cast<int>(date.year()) + static_cast<int>(elapsed / cycle) * 400;
    slot[replace_pg_calendar_year(slot, text.size(), year)] = '\0';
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

[[nodiscard]] std::uint64_t postgresql_affected_rows(pg_result& result_value) noexcept {
    const std::string_view count = PQcmdTuples(&result_value);
    return parse_integer<std::uint64_t>(count).value_or(0);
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

[[nodiscard]] db_error postgresql_protocol_failure(std::string_view message) {
    return db_error(backend_error_code::protocol_error, db_driver::postgresql, message,
        db_error_info{.kind_ = db_error_kind::protocol_mismatch});
}

[[nodiscard]] std::size_t postgresql_field_count(const PGresult& result_value) {
    const int field_count = PQnfields(&result_value);
    if (field_count < 0) {
        throw postgresql_protocol_failure("PostgreSQL result reported negative field count");
    }
    return static_cast<std::size_t>(field_count);
}

void populate_postgresql_column_names(std::vector<std::string>& column_names, PGresult& result_value, std::size_t field_count) {
    column_names.reserve(field_count);
    for (std::size_t field = 0; field < field_count; ++field) {
        const char* name = PQfname(&result_value, static_cast<int>(field));
        if (name == nullptr) {
            throw postgresql_protocol_failure("PostgreSQL result has an unnamed field");
        }
        column_names.emplace_back(name);
    }
}

[[nodiscard]] bool postgresql_text_oid(unsigned int oid) noexcept {
    return oid == pg_text_oid || oid == pg_varchar_oid || oid == pg_bpchar_oid ||
        oid == pg_char_oid || oid == pg_name_oid || oid == pg_json_oid ||
        oid == pg_xml_oid || oid == pg_unknown_oid || oid == pg_cstring_oid;
}

[[nodiscard]] bool postgresql_known_array_oid(unsigned int oid) noexcept {
    switch (oid) {
        case pg_bool_array_oid:
        case pg_bytea_array_oid:
        case pg_char_array_oid:
        case pg_name_array_oid:
        case pg_int2_array_oid:
        case pg_int4_array_oid:
        case pg_text_array_oid:
        case pg_bpchar_array_oid:
        case pg_varchar_array_oid:
        case pg_int8_array_oid:
        case pg_float4_array_oid:
        case pg_float8_array_oid:
        case pg_oid_array_oid:
        case pg_timestamp_array_oid:
        case pg_date_array_oid:
        case pg_timestamptz_array_oid:
        case pg_numeric_array_oid:
        case pg_uuid_array_oid:
        case pg_jsonb_array_oid:
            return true;
        default:
            return false;
    }
}

[[nodiscard]] bool postgresql_all_columns_binary_safe(std::span<const unsigned int> oids) noexcept {
    if (oids.empty()) {
        return false;
    }
    for (const auto oid : oids) {
        switch (oid) {
            case pg_bool_oid:
            case pg_int2_oid:
            case pg_int4_oid:
            case pg_int8_oid:
            case pg_oid_oid:
            case pg_xid_oid:
            case pg_cid_oid:
            case pg_float4_oid:
            case pg_float8_oid:
            case pg_bytea_oid:
            case pg_uuid_oid:
            case pg_date_oid:
            case pg_timestamp_oid:
            case pg_timestamptz_oid:
            case pg_numeric_oid:
            case pg_text_oid:
            case pg_varchar_oid:
            case pg_bpchar_oid:
            case pg_name_oid:
            case pg_char_oid:
            case pg_json_oid:
            case pg_jsonb_oid:
            case pg_xml_oid:
            case pg_inet_oid:
            case pg_cidr_oid:
            case pg_time_oid:
                break;
            default:
                return false;
        }
    }
    return true;
}

template <typename sink_type>
void append_four_digit_group(sink_type& out, std::uint16_t digit, bool trim_leading_zeros) {
    const std::array<char, 4> chars{
        static_cast<char>('0' + (digit / 1000U) % 10U),
        static_cast<char>('0' + (digit / 100U) % 10U),
        static_cast<char>('0' + (digit / 10U) % 10U),
        static_cast<char>('0' + digit % 10U),
    };
    if (trim_leading_zeros) {
        std::size_t start = 0;
        while (start < 3U && chars[start] == '0') {
            ++start;
        }
        out.append(chars.data() + start, 4U - start);
    } else {
        out.append(chars.data(), 4U);
    }
}

struct pg_binary_numeric_header final {
    std::uint16_t ndigits_{0};
    std::int16_t weight_{0};
    std::uint16_t sign_{0};
    std::uint16_t dscale_{0};
};

[[nodiscard]] pg_binary_numeric_header parse_pg_binary_numeric_header(const std::byte* data, std::size_t len) {
    if (len < 8U || (len & 1U) != 0U) {
        throw postgresql_protocol_failure("PostgreSQL binary numeric has invalid length");
    }
    const auto ndigits = read_be_u16(data + 0);
    const auto weight = read_be_i16(data + 2);
    const auto sign = read_be_u16(data + 4);
    const auto dscale = read_be_u16(data + 6);
    if (len != 8U + static_cast<std::size_t>(ndigits) * 2U) {
        throw postgresql_protocol_failure("PostgreSQL binary numeric digit count mismatch");
    }
    if (sign != 0x0000U && sign != 0x4000U && sign != 0xC000U && sign != 0xD000U && sign != 0xF000U) {
        throw postgresql_protocol_failure("PostgreSQL binary numeric has unsupported sign");
    }
    return {ndigits, weight, sign, dscale};
}

template <typename sink_type>
void format_pg_binary_numeric_digits(const std::byte* data, pg_binary_numeric_header header, sink_type& out) {
    if (header.sign_ == 0x4000U && header.ndigits_ > 0) {
        out.push_back('-');
    }

    std::size_t idx = 0;
    if (header.weight_ < 0) {
        out.push_back('0');
    } else {
        for (std::int16_t w = header.weight_; w >= 0; --w) {
            std::uint16_t d = 0;
            if (idx < header.ndigits_) {
                d = read_be_u16(data + 8U + idx * 2U);
                if (d >= 10000U) {
                    throw postgresql_protocol_failure("PostgreSQL binary numeric digit out of range");
                }
                ++idx;
            }
            append_four_digit_group(out, d, w == header.weight_);
        }
    }

    if (header.dscale_ > 0) {
        out.push_back('.');
        std::size_t frac_written = 0;
        std::int16_t leading_zero_groups = header.weight_ < -1 ? static_cast<std::int16_t>(-header.weight_ - 1) : 0;
        while (leading_zero_groups > 0 && frac_written < header.dscale_) {
            const auto take = static_cast<std::size_t>((std::min<std::size_t>)(4U, header.dscale_ - frac_written));
            out.append(take, '0');
            frac_written += take;
            --leading_zero_groups;
        }
        while (frac_written < header.dscale_) {
            std::uint16_t d = 0;
            if (idx < header.ndigits_) {
                d = read_be_u16(data + 8U + idx * 2U);
                if (d >= 10000U) {
                    throw postgresql_protocol_failure("PostgreSQL binary numeric digit out of range");
                }
                ++idx;
            }
            const std::array<char, 4> group{
                static_cast<char>('0' + (d / 1000U) % 10U),
                static_cast<char>('0' + (d / 100U) % 10U),
                static_cast<char>('0' + (d / 10U) % 10U),
                static_cast<char>('0' + d % 10U),
            };
            const auto take = static_cast<std::size_t>((std::min<std::size_t>)(4U, header.dscale_ - frac_written));
            out.append(group.data(), take);
            frac_written += take;
        }
    }
}

[[nodiscard]] std::string format_pg_binary_numeric_text(const std::byte* data, std::size_t len) {
    const auto header = parse_pg_binary_numeric_header(data, len);
    if (header.sign_ == 0xC000U) {
        return "NaN";
    }
    if (header.sign_ == 0xD000U) {
        return "Infinity";
    }
    if (header.sign_ == 0xF000U) {
        return "-Infinity";
    }
    std::string out;
    format_pg_binary_numeric_digits(data, header, out);
    return out;
}

void append_pg_binary_numeric_field(db_rows_storage& storage, const std::byte* data, std::size_t len) {
    const auto header = parse_pg_binary_numeric_header(data, len);
    if (header.sign_ == 0xC000U) {
        db_result_access::append_text(storage, "NaN");
        return;
    }
    if (header.sign_ == 0xD000U) {
        db_result_access::append_text(storage, "Infinity");
        return;
    }
    if (header.sign_ == 0xF000U) {
        db_result_access::append_text(storage, "-Infinity");
        return;
    }
    struct stack_numeric_sink final {
        std::array<char, 64> buf_{};
        std::size_t size_{0};
        bool overflow_{false};

        void push_back(char ch) noexcept {
            if (size_ < buf_.size()) {
                buf_[size_++] = ch;
            } else {
                overflow_ = true;
            }
        }
        void append(const char* ptr, std::size_t count) noexcept {
            if (count <= buf_.size() - size_) {
                for (std::size_t i = 0; i < count; ++i) {
                    buf_[size_++] = ptr[i];
                }
            } else {
                overflow_ = true;
            }
        }
        void append(std::size_t count, char ch) noexcept {
            if (count <= buf_.size() - size_) {
                for (std::size_t i = 0; i < count; ++i) {
                    buf_[size_++] = ch;
                }
            } else {
                overflow_ = true;
            }
        }
        [[nodiscard]] std::string_view view() const noexcept {
            return {buf_.data(), size_};
        }
    } stack_out;
    format_pg_binary_numeric_digits(data, header, stack_out);
    if (!stack_out.overflow_) {
        const auto text = stack_out.view();
        if (const auto parsed = decimal::try_parse(text); parsed.has_value()) {
            db_result_access::append_decimal(storage, *parsed);
        } else {
            db_result_access::append_text(storage, text);
        }
        return;
    }
    std::string formatted;
    format_pg_binary_numeric_digits(data, header, formatted);
    if (const auto parsed = decimal::try_parse(formatted); parsed.has_value()) {
        db_result_access::append_decimal(storage, *parsed);
    } else {
        db_result_access::append_text(storage, formatted);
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

[[nodiscard]] std::string format_pg_wide_date_text(std::chrono::days since_unix) {
    const civil_date representative{std::chrono::sys_days{since_unix % pg_calendar_cycle}};
    std::array<char, 32> text;
    format_model_civil_date(representative, std::span(text).first<civil_date_wire_size>());
    const int year = static_cast<int>(representative.year()) + static_cast<int>(since_unix / pg_calendar_cycle) * 400;
    const auto length = replace_pg_calendar_year(text.data(), civil_date_wire_size, year);
    return std::string(text.data(), length);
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

[[nodiscard]] utc_microseconds decode_pg_binary_timestamp(std::int64_t pg_micros) {
    if (pg_micros > (std::numeric_limits<std::int64_t>::max)() - pg_epoch_micros_offset ||
        pg_micros < (std::numeric_limits<std::int64_t>::min)() + pg_epoch_micros_offset) {
        throw postgresql_protocol_failure("PostgreSQL binary timestamp out of supported range");
    }
    return utc_microseconds{std::chrono::microseconds{pg_micros + pg_epoch_micros_offset}};
}

[[nodiscard]] std::string format_pg_binary_inet(const std::byte* data, std::size_t len) {
    if (len < 4U) {
        throw postgresql_protocol_failure("PostgreSQL binary inet has invalid length");
    }
    const auto family = std::to_integer<std::uint8_t>(data[0]);
    const auto bits = std::to_integer<std::uint8_t>(data[1]);
    const auto addr_len = std::to_integer<std::uint8_t>(data[3]);
    if (len != 4U + addr_len) {
        throw postgresql_protocol_failure("PostgreSQL binary inet address length mismatch");
    }
    if (family == 2U && addr_len == 4U) {
        std::string out;
        for (std::size_t i = 0; i < 4U; ++i) {
            if (i > 0) {
                out.push_back('.');
            }
            append_decimal(out, std::to_integer<std::uint8_t>(data[4U + i]));
        }
        if (bits != 32U || std::to_integer<std::uint8_t>(data[2]) != 0U) {
            out.push_back('/');
            append_decimal(out, bits);
        }
        return out;
    }
    if (family == 3U && addr_len == 16U) {
        constexpr char hex_digits[] = "0123456789abcdef";
        std::string out;
        for (std::size_t i = 0; i < 8U; ++i) {
            if (i > 0) {
                out.push_back(':');
            }
            const auto word = read_be_u16(data + 4U + i * 2U);
            if (word == 0) {
                out.push_back('0');
            } else {
                bool started = false;
                for (int shift = 12; shift >= 0; shift -= 4) {
                    const auto nibble = static_cast<unsigned>((word >> shift) & 0xfU);
                    if (nibble != 0 || started) {
                        started = true;
                        out.push_back(hex_digits[nibble]);
                    }
                }
            }
        }
        if (bits != 128U || std::to_integer<std::uint8_t>(data[2]) != 0U) {
            out.push_back('/');
            append_decimal(out, bits);
        }
        return out;
    }
    throw postgresql_protocol_failure("PostgreSQL binary inet has unsupported address family");
}

void append_pg_array_quoted(std::string& out, std::string_view raw) {
    bool needs_quotes = raw.empty() || http_ascii_equals_ignore_case(raw, "null");
    if (!needs_quotes) {
        for (unsigned char ch : raw) {
            if (ch <= ' ' || ch == '"' || ch == '\\' || ch == '{' || ch == '}' || ch == ',') {
                needs_quotes = true;
                break;
            }
        }
    }
    if (!needs_quotes) {
        out.append(raw);
        return;
    }
    out.push_back('"');
    for (char ch : raw) {
        if (ch == '"' || ch == '\\') {
            out.push_back('\\');
        }
        out.push_back(ch);
    }
    out.push_back('"');
}

[[nodiscard]] std::string format_pg_binary_scalar_for_array(unsigned int elem_oid, const std::byte* data, std::size_t len, bool& quote) {
    quote = false;
    switch (elem_oid) {
        case pg_bool_oid:
            if (len != 1U) {
                throw postgresql_protocol_failure("PostgreSQL binary array bool element invalid length");
            }
            return std::to_integer<std::uint8_t>(data[0]) != 0 ? "t" : "f";
        case pg_int2_oid:
            if (len != 2U) {
                throw postgresql_protocol_failure("PostgreSQL binary array int2 element invalid length");
            }
            {
                std::string s;
                append_decimal(s, static_cast<std::int64_t>(read_be_i16(data)));
                return s;
            }
        case pg_int4_oid:
            if (len != 4U) {
                throw postgresql_protocol_failure("PostgreSQL binary array int4 element invalid length");
            }
            {
                std::string s;
                append_decimal(s, static_cast<std::int64_t>(read_be_i32(data)));
                return s;
            }
        case pg_int8_oid:
            if (len != 8U) {
                throw postgresql_protocol_failure("PostgreSQL binary array int8 element invalid length");
            }
            {
                std::string s;
                append_decimal(s, read_be_i64(data));
                return s;
            }
        case pg_oid_oid:
            if (len != 4U) {
                throw postgresql_protocol_failure("PostgreSQL binary array oid element invalid length");
            }
            {
                std::string s;
                append_decimal(s, static_cast<std::uint64_t>(read_be_u32(data)));
                return s;
            }
        case pg_float4_oid:
            if (len != 4U) {
                throw postgresql_protocol_failure("PostgreSQL binary array float4 element invalid length");
            }
            {
                std::array<char, 64> buf{};
                const float val = std::bit_cast<float>(read_be_u32(data));
                if (!std::isfinite(val)) {
                    quote = true;
                    return std::isnan(val) ? "NaN" : (val < 0 ? "-Infinity" : "Infinity");
                }
                const auto res = std::to_chars(buf.data(), buf.data() + buf.size(), val);
                return std::string(buf.data(), res.ptr);
            }
        case pg_float8_oid:
            if (len != 8U) {
                throw postgresql_protocol_failure("PostgreSQL binary array float8 element invalid length");
            }
            {
                std::array<char, 64> buf{};
                const double val = std::bit_cast<double>(read_be_u64(data));
                if (!std::isfinite(val)) {
                    quote = true;
                    return std::isnan(val) ? "NaN" : (val < 0 ? "-Infinity" : "Infinity");
                }
                const auto res = std::to_chars(buf.data(), buf.data() + buf.size(), val);
                return std::string(buf.data(), res.ptr);
            }
        case pg_numeric_oid:
            return format_pg_binary_numeric_text(data, len);
        case pg_date_oid:
            if (len != 4U) {
                throw postgresql_protocol_failure("PostgreSQL binary array date element invalid length");
            }
            {
                const auto days = read_be_i32(data);
                if (days == (std::numeric_limits<std::int32_t>::max)()) {
                    return "infinity";
                }
                if (days == (std::numeric_limits<std::int32_t>::min)()) {
                    return "-infinity";
                }
                const std::int64_t unix_days = static_cast<std::int64_t>(days) + pg_epoch_days_offset;
                if (unix_days > min_four_digit_unix_days && unix_days <= max_four_digit_unix_days) {
                    const civil_date ymd{std::chrono::sys_days{std::chrono::days{unix_days}}};
                    if (ymd.year() > std::chrono::year{0}) {
                        std::string s;
                        append_civil_date(s, ymd);
                        return s;
                    }
                }
                std::string s = format_pg_wide_date_text(std::chrono::days{unix_days});
                if (s.find(' ') != std::string::npos) {
                    quote = true;
                }
                return s;
            }
        case pg_timestamp_oid:
        case pg_timestamptz_oid:
            if (len != 8U) {
                throw postgresql_protocol_failure("PostgreSQL binary array timestamp element invalid length");
            }
            {
                const auto us = read_be_i64(data);
                if (us == (std::numeric_limits<std::int64_t>::max)()) {
                    return "infinity";
                }
                if (us == (std::numeric_limits<std::int64_t>::min)()) {
                    return "-infinity";
                }
                quote = true;
                const auto tp = decode_pg_binary_timestamp(us);
                std::array<char, rfc3339_utc_max_size> buf{};
                if (const auto text = format_rfc3339_utc_to(tp, buf, rfc3339_subsecond_precision::microseconds)) {
                    return std::string(*text);
                }
                std::array<char, postgresql_params::value_slot_size> slot{};
                encode_pg_timestamp(slot.data(), tp);
                return std::string(slot.data());
            }
        case pg_uuid_oid:
            if (len != 16U) {
                throw postgresql_protocol_failure("PostgreSQL binary array uuid element invalid length");
            }
            return ::ruvia::uuid(std::span<const std::byte, 16>(data, 16)).to_string();
        case pg_bytea_oid: {
            constexpr char hex_digits[] = "0123456789abcdef";
            quote = true;
            std::string s;
            s.reserve(2U + len * 2U);
            s.append("\\x");
            for (std::size_t i = 0; i < len; ++i) {
                const auto b = std::to_integer<std::uint8_t>(data[i]);
                s.push_back(hex_digits[b >> 4]);
                s.push_back(hex_digits[b & 0xfU]);
            }
            return s;
        }
        case pg_jsonb_oid:
            if (len == 0U || std::to_integer<std::uint8_t>(data[0]) != 1U) {
                throw postgresql_protocol_failure("PostgreSQL binary jsonb array element has invalid version");
            }
            quote = true;
            return std::string(reinterpret_cast<const char*>(data + 1), len - 1U);
        default:
            quote = true;
            return std::string(reinterpret_cast<const char*>(data), len);
    }
}

void append_pg_binary_array_dimension(
    std::string& out,
    const std::byte* data,
    std::size_t len,
    std::size_t& offset,
    unsigned int elem_oid,
    std::span<const std::int32_t> dims,
    std::size_t dim_index) {
    out.push_back('{');
    const std::int32_t count = dims[dim_index];
    const bool leaf = dim_index + 1U == dims.size();
    for (std::int32_t i = 0; i < count; ++i) {
        if (i > 0) {
            out.push_back(',');
        }
        if (!leaf) {
            append_pg_binary_array_dimension(out, data, len, offset, elem_oid, dims, dim_index + 1U);
            continue;
        }
        if (offset + 4U > len) {
            throw postgresql_protocol_failure("PostgreSQL binary array element header truncated");
        }
        const auto elem_len = read_be_i32(data + offset);
        offset += 4U;
        if (elem_len == -1) {
            out.append("NULL");
            continue;
        }
        if (elem_len < 0 || offset + static_cast<std::size_t>(elem_len) > len) {
            throw postgresql_protocol_failure("PostgreSQL binary array element payload truncated");
        }
        bool quote = false;
        const std::string formatted = format_pg_binary_scalar_for_array(elem_oid, data + offset, static_cast<std::size_t>(elem_len), quote);
        offset += static_cast<std::size_t>(elem_len);
        if (quote) {
            append_pg_array_quoted(out, formatted);
        } else {
            out.append(formatted);
        }
    }
    out.push_back('}');
}

[[nodiscard]] std::string format_pg_binary_array_text(const std::byte* data, std::size_t len) {
    if (len < 12U) {
        throw postgresql_protocol_failure("PostgreSQL binary array header truncated");
    }
    const auto ndim = read_be_i32(data + 0);
    const auto has_null = read_be_i32(data + 4);
    const auto elem_oid = read_be_u32(data + 8);
    if (ndim < 0 || ndim > 6 || (has_null != 0 && has_null != 1)) {
        throw postgresql_protocol_failure("PostgreSQL binary array dimensions unsupported");
    }
    if (ndim == 0) {
        if (len != 12U) {
            throw postgresql_protocol_failure("PostgreSQL empty binary array has trailing bytes");
        }
        return "{}";
    }
    const std::size_t dim_count = static_cast<std::size_t>(ndim);
    const std::size_t header_bytes = 12U + dim_count * 8U;
    if (len < header_bytes) {
        throw postgresql_protocol_failure("PostgreSQL binary array dimension header truncated");
    }
    std::array<std::int32_t, 6> dims{};
    std::array<std::int32_t, 6> lbounds{};
    bool non_default_lbound = false;
    std::size_t offset = 12U;
    for (std::size_t d = 0; d < dim_count; ++d) {
        dims[d] = read_be_i32(data + offset);
        lbounds[d] = read_be_i32(data + offset + 4U);
        offset += 8U;
        if (dims[d] <= 0) {
            throw postgresql_protocol_failure("PostgreSQL binary array dimension must be positive");
        }
        if (lbounds[d] != 1) {
            non_default_lbound = true;
        }
    }
    std::string out;
    if (non_default_lbound) {
        for (std::size_t d = 0; d < dim_count; ++d) {
            out.push_back('[');
            append_decimal(out, static_cast<std::int64_t>(lbounds[d]));
            out.push_back(':');
            append_decimal(out, static_cast<std::int64_t>(lbounds[d]) + dims[d] - 1);
            out.push_back(']');
        }
        out.push_back('=');
    }
    append_pg_binary_array_dimension(out, data, len, offset, elem_oid, std::span<const std::int32_t>(dims.data(), dim_count), 0);
    if (offset != len) {
        throw postgresql_protocol_failure("PostgreSQL binary array has unconsumed trailing bytes");
    }
    return out;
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

void append_pg_text_field(db_rows_storage& storage, unsigned int oid, std::string_view raw) {
    switch (oid) {
        case pg_bytea_oid:
            try {
                append_unescaped_postgresql_bytea(storage, raw);
            } catch (const conversion_error& err) {
                throw postgresql_protocol_failure(err.what());
            }
            return;
        case pg_bool_oid:
            if (raw == "t" || raw == "true") {
                db_result_access::append_bool(storage, true);
                return;
            }
            if (raw == "f" || raw == "false") {
                db_result_access::append_bool(storage, false);
                return;
            }
            break;
        case pg_int2_oid:
            if (const auto parsed = parse_text_scalar<std::int16_t>(raw)) {
                db_result_access::append_signed(storage, static_cast<std::int64_t>(*parsed));
                return;
            }
            break;
        case pg_int4_oid:
            if (const auto parsed = parse_text_scalar<std::int32_t>(raw)) {
                db_result_access::append_signed(storage, static_cast<std::int64_t>(*parsed));
                return;
            }
            break;
        case pg_int8_oid:
            if (const auto parsed = parse_text_scalar<std::int64_t>(raw)) {
                db_result_access::append_signed(storage, *parsed);
                return;
            }
            break;
        case pg_oid_oid:
        case pg_xid_oid:
        case pg_cid_oid:
            if (const auto parsed = parse_text_scalar<std::uint32_t>(raw)) {
                db_result_access::append_unsigned(storage, static_cast<std::uint64_t>(*parsed));
                return;
            }
            break;
        case pg_float4_oid:
            if (const auto parsed = try_parse_pg_text_float<float>(raw)) {
                db_result_access::append_float(storage, *parsed);
                return;
            }
            break;
        case pg_float8_oid:
            if (const auto parsed = try_parse_pg_text_float<double>(raw)) {
                db_result_access::append_double(storage, *parsed);
                return;
            }
            break;
        case pg_uuid_oid:
            if (const auto parsed = ::ruvia::uuid::try_parse(raw)) {
                const auto octets = parsed->bytes();
                db_result_access::append_uuid(storage, octets);
                return;
            }
            break;
        case pg_date_oid:
            if (const auto parsed = parse_pg_date(raw)) {
                db_result_access::append_date(storage, *parsed);
                return;
            }
            break;
        case pg_timestamp_oid:
        case pg_timestamptz_oid:
            if (const auto parsed = parse_text_scalar<utc_microseconds>(raw)) {
                if (try_rfc3339_microseconds(*parsed).has_value()) {
                    db_result_access::append_timestamp(storage, *parsed);
                    return;
                }
            }
            break;
        case pg_numeric_oid:
            if (const auto parsed = decimal::try_parse(raw)) {
                db_result_access::append_decimal(storage, *parsed);
                return;
            }
            break;
        default:
            break;
    }
    db_result_access::append_text(storage, raw);
}

void append_pg_field(db_rows_storage& storage, const PGresult& result_value, int row_index, int field_index) {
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
    const unsigned int oid = PQftype(&result_value, field_index);
    if (PQfformat(&result_value, field_index) == 0) {
        append_pg_text_field(storage, oid, std::string_view(raw_ptr, len));
        return;
    }

    const auto* bytes = reinterpret_cast<const std::byte*>(raw_ptr);
    switch (oid) {
        case pg_bool_oid:
            if (len != 1U) {
                throw postgresql_protocol_failure("PostgreSQL binary bool has invalid length");
            }
            db_result_access::append_bool(storage, std::to_integer<std::uint8_t>(bytes[0]) != 0);
            return;
        case pg_int2_oid:
            if (len != 2U) {
                throw postgresql_protocol_failure("PostgreSQL binary int2 has invalid length");
            }
            db_result_access::append_signed(storage, static_cast<std::int64_t>(read_be_i16(bytes)));
            return;
        case pg_int4_oid:
            if (len != 4U) {
                throw postgresql_protocol_failure("PostgreSQL binary int4 has invalid length");
            }
            db_result_access::append_signed(storage, static_cast<std::int64_t>(read_be_i32(bytes)));
            return;
        case pg_int8_oid:
            if (len != 8U) {
                throw postgresql_protocol_failure("PostgreSQL binary int8 has invalid length");
            }
            db_result_access::append_signed(storage, read_be_i64(bytes));
            return;
        case pg_oid_oid:
        case pg_xid_oid:
        case pg_cid_oid:
            if (len != 4U) {
                throw postgresql_protocol_failure("PostgreSQL binary unsigned 32-bit id has invalid length");
            }
            db_result_access::append_unsigned(storage, static_cast<std::uint64_t>(read_be_u32(bytes)));
            return;
        case pg_float4_oid:
            if (len != 4U) {
                throw postgresql_protocol_failure("PostgreSQL binary float4 has invalid length");
            }
            db_result_access::append_float(storage, std::bit_cast<float>(read_be_u32(bytes)));
            return;
        case pg_float8_oid:
            if (len != 8U) {
                throw postgresql_protocol_failure("PostgreSQL binary float8 has invalid length");
            }
            db_result_access::append_double(storage, std::bit_cast<double>(read_be_u64(bytes)));
            return;
        case pg_bytea_oid:
            db_result_access::append_bytes(storage, byte_view(bytes, len));
            return;
        case pg_uuid_oid:
            if (len != 16U) {
                throw postgresql_protocol_failure("PostgreSQL binary uuid has invalid length");
            }
            db_result_access::append_uuid(storage, byte_view(bytes, 16U));
            return;
        case pg_date_oid:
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
                    db_result_access::append_text(storage, format_pg_wide_date_text(std::chrono::days{unix_days}));
                } else {
                    db_result_access::append_date(storage, decode_pg_binary_date(days));
                }
            }
            return;
        case pg_timestamp_oid:
        case pg_timestamptz_oid:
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
                    db_result_access::append_timestamp(storage, decode_pg_binary_timestamp(us));
                }
            }
            return;
        case pg_numeric_oid:
            append_pg_binary_numeric_field(storage, bytes, len);
            return;
        case pg_jsonb_oid:
            if (len == 0U || std::to_integer<std::uint8_t>(bytes[0]) != 1U) {
                throw postgresql_protocol_failure("PostgreSQL binary jsonb version unsupported");
            }
            db_result_access::append_text(storage, std::string_view(raw_ptr + 1, len - 1U));
            return;
        case pg_inet_oid:
        case pg_cidr_oid:
            db_result_access::append_text(storage, format_pg_binary_inet(bytes, len));
            return;
        case pg_time_oid:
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
        default:
            if (postgresql_text_oid(oid)) {
                db_result_access::append_text(storage, std::string_view(raw_ptr, len));
                return;
            }
            if (postgresql_known_array_oid(oid)) {
                db_result_access::append_text(storage, format_pg_binary_array_text(bytes, len));
                return;
            }
            if (oid >= pg_first_normal_oid) {
                // User-defined types (such as ENUM labels created by schema DDL
                // or custom arrays): decode 1-D arrays if array header matches,
                // otherwise enum/citext wire format is UTF-8 label bytes.
                const std::string_view raw_sv(raw_ptr, len);
                if (len >= 12U && raw_sv.find('\0') != std::string_view::npos) {
                    const auto ndim = read_be_i32(bytes);
                    const auto has_null = read_be_i32(bytes + 4);
                    if ((ndim == 0 || ndim == 1) && (has_null == 0 || has_null == 1)) {
                        try {
                            db_result_access::append_text(storage, format_pg_binary_array_text(bytes, len));
                            return;
                        } catch (const db_error&) {
                        }
                    }
                }
                if (raw_sv.find('\0') == std::string_view::npos) {
                    db_result_access::append_text(storage, raw_sv);
                    return;
                }
            }
            db_result_access::append_bytes(storage, byte_view(bytes, len));
            return;
    }
}

void materialize_result_storage(db_rows& output, PGresult& result_value) {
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
    for (std::size_t row = 0; row < row_count; ++row) {
        const int r = static_cast<int>(row);
        for (std::size_t field = 0; field < field_count; ++field) {
            append_pg_field(storage, result_value, r, static_cast<int>(field));
        }
        db_result_access::finish_row(storage);
    }
}

void materialize_stream_single_row(PGresult& result_value, db_rows_storage& row_storage) {
    const auto field_count = postgresql_field_count(result_value);
    if (PQntuples(&result_value) != 1 || row_storage.column_names_.size() != field_count) {
        throw postgresql_protocol_failure("PostgreSQL stream row does not match its result metadata");
    }
    db_result_access::clear_stream_row(row_storage);
    for (std::size_t field = 0; field < field_count; ++field) {
        append_pg_field(row_storage, result_value, 0, static_cast<int>(field));
    }
    db_result_access::finish_row(row_storage);
}

struct postgresql_result_deleter final {
    void operator()(PGresult* result_value) const noexcept {
        PQclear(result_value);
    }
};

using postgresql_result_owner = std::unique_ptr<PGresult, postgresql_result_deleter>;

[[nodiscard]] db_slot_socket::native_socket_type postgresql_socket(postgresql_pool& pool, std::size_t slot) {
    const auto native = PQsocket(pool.slot(slot).connection_);
    if (native < 0) {
        throw db_error(backend_error_code::io_error, db_driver::postgresql, "PostgreSQL connection socket is unavailable",
            db_error_info{.kind_ = db_error_kind::connection_lost});
    }
    return static_cast<db_slot_socket::native_socket_type>(native);
}

[[nodiscard]] bool flush_postgresql(pg_conn& connection) {
    const auto status = PQflush(&connection);
    if (status < 0) {
        throw postgresql_error(connection, "PQflush", backend_error_code::io_error);
    }
    return status != 0;
}

[[nodiscard]] bool exchange_postgresql_io(pg_conn& connection, bool output_pending) {
    if (PQconsumeInput(&connection) == 0) {
        throw postgresql_error(connection, "PQconsumeInput", backend_error_code::io_error);
    }
    return output_pending && flush_postgresql(connection);
}

[[nodiscard]] db_driver_socket_wait<postgresql_driver> wait_for_postgresql(postgresql_pool& pool, std::size_t index, db_socket_readiness wanted, const operation_deadline& deadline_value) {
    if (deadline_value.expired()) {
        throw pool.timed_out();
    }
    return db_driver_socket_wait<postgresql_driver>{
        pool,
        pool.wait_socket(
            index,
            postgresql_socket(pool, index),
            wanted,
            deadline_value.constrained_by(db_io_timeout(pool.config(), wanted)).deadline(),
            deadline_value)
    };
}

task<void> flush_output(postgresql_pool& pool, std::size_t index, const operation_deadline& deadline_value) {
    auto& connection = *pool.slot(index).connection_;
    do {
        co_await wait_for_postgresql(pool, index, db_socket_readiness::read | db_socket_readiness::write, deadline_value);
    } while (exchange_postgresql_io(connection, true));
}

task<void> wait_until_result_ready(postgresql_pool& pool, std::size_t index, const operation_deadline& deadline_value) {
    auto* connection = pool.slot(index).connection_;
    while (PQisBusy(connection) != 0) {
        co_await wait_for_postgresql(pool, index, db_socket_readiness::read, deadline_value);
        (void)exchange_postgresql_io(*connection, false);
    }
}

[[nodiscard]] std::string_view postgresql_error_field(const PGresult& result_value, int field) noexcept {
    const char* value = PQresultErrorField(&result_value, field);
    return value == nullptr ? std::string_view{} : std::string_view(value);
}

[[nodiscard]] db_error_kind classify_postgresql_error(backend_error_code error_code, std::string_view state) noexcept {
    if (state == "23505") {
        return db_error_kind::unique_violation;
    }
    if (state == "23503") {
        return db_error_kind::foreign_key_violation;
    }
    if (state == "23514") {
        return db_error_kind::check_violation;
    }
    if (state == "23502") {
        return db_error_kind::not_null_violation;
    }
    if (state == "40001") {
        return db_error_kind::serialization_failure;
    }
    if (state == "40P01") {
        return db_error_kind::deadlock_detected;
    }
    if (state == "55P03") {
        return db_error_kind::lock_timeout;
    }
    if (state == "57014") {
        return db_error_kind::statement_timeout;
    }
    if (state.starts_with("08") || state == "57P01" || state == "57P02" || state == "57P03") {
        return db_error_kind::connection_lost;
    }
    if (state.starts_with("42")) {
        return db_error_kind::syntax_or_schema_error;
    }
    if (state.starts_with("22")) {
        return db_error_kind::data_conversion_error;
    }

    switch (error_code) {
        case backend_error_code::timeout:
            return db_error_kind::statement_timeout;
        case backend_error_code::connect_failed:
        case backend_error_code::io_error:
        case backend_error_code::closing:
            return db_error_kind::connection_lost;
        case backend_error_code::protocol_error:
            return db_error_kind::protocol_mismatch;
        default:
            return db_error_kind::other;
    }
}

[[nodiscard]] bool postgresql_stale_statement(const PGresult& result_value) noexcept {
    const auto state = postgresql_error_field(result_value, PG_DIAG_SQLSTATE);
    return state == "26000" || state == "0A000";
}

[[nodiscard]] bool postgresql_stale_before_execution(const PGresult& result_value) noexcept {
    const auto state = postgresql_error_field(result_value, PG_DIAG_SQLSTATE);
    const auto routine = postgresql_error_field(result_value, PG_DIAG_SOURCE_FUNCTION);
    return (state == "26000" && routine == "FetchPreparedStatement") || (state == "0A000" && routine == "RevalidateCachedQuery");
}

void remember_sql_error(pg_conn& connection, const PGresult& result_value, std::optional<db_error>& failure, std::string_view operation) {
    if (PQstatus(&connection) == CONNECTION_BAD) {
        throw postgresql_error(connection, operation, backend_error_code::io_error, &result_value);
    }
    if (!failure.has_value()) {
        failure.emplace(postgresql_error(connection, operation, backend_error_code::command_failed, &result_value));
    }
}

[[nodiscard]] bool consume_sync_result(pg_conn& connection, const PGresult* result_value, std::optional<db_error>& failure, bool& awaiting_error_boundary, std::string_view operation) {
    if (result_value == nullptr) {
        if (std::exchange(awaiting_error_boundary, false)) {
            return false;
        }
    } else {
        const auto status = PQresultStatus(result_value);
        if (status == PGRES_PIPELINE_SYNC) {
            return true;
        }
        if (status == PGRES_FATAL_ERROR) {
            remember_sql_error(connection, *result_value, failure, operation);
            awaiting_error_boundary = true;
            return false;
        }
    }
    throw postgresql_protocol_failure("PostgreSQL pipeline ended without its Sync");
}

[[nodiscard]] bool postgresql_column_oids_match(const PGresult& result_value, std::span<const unsigned int> expected) {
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

void store_postgresql_column_oids(std::vector<unsigned int>& target, const PGresult& result_value) {
    const auto field_count = postgresql_field_count(result_value);
    target.resize(field_count);
    for (std::size_t i = 0; i < field_count; ++i) {
        target[i] = static_cast<unsigned int>(PQftype(&result_value, static_cast<int>(i)));
    }
}

void apply_postgresql_describe_result(
    postgresql_cached_statement& payload,
    const PGresult& result_value,
    std::uint64_t describe_ddl_epoch,
    bool check_existing_drift,
    bool& column_drift) {
    if (check_existing_drift && payload.has_describe_ && !postgresql_column_oids_match(result_value, payload.column_oids_)) {
        column_drift = true;
        return;
    }
    store_postgresql_column_oids(payload.column_oids_, result_value);
    payload.has_describe_ = true;
    payload.verified_ddl_epoch_ = describe_ddl_epoch;
}

void consume_postgresql_setup_step(
    postgresql_statement_cache& statements,
    const postgresql_flight& flight,
    std::size_t sub_command_index,
    const PGresult& result_value,
    ExecStatusType status,
    std::string_view protocol_error_message,
    bool& parsed,
    bool& column_drift) {
    if (status != PGRES_COMMAND_OK) {
        throw postgresql_protocol_failure(protocol_error_message);
    }
    const std::size_t sentinel = flight.setup_commands_ + 1U;
    const std::size_t describe_cmd_idx = flight.describe_cmds_ > 0 ? (flight.setup_commands_ - 1U) : sentinel;
    const std::size_t prepare_cmd_idx = flight.prepare_cmds_ > 0 ? (flight.setup_commands_ - 1U - flight.describe_cmds_) : sentinel;
    if (flight.prepare_cmds_ > 0 && sub_command_index == prepare_cmd_idx) {
        parsed = true;
    }
    if (flight.describe_cmds_ > 0 && sub_command_index == describe_cmd_idx && flight.statement_.has_value()) {
        if (auto* payload = statements.payload(*flight.statement_)) {
            apply_postgresql_describe_result(*payload, result_value, flight.describe_ddl_epoch_, !flight.parses_, column_drift);
        }
    }
}

void verify_postgresql_tuple_oids(
    postgresql_statement_cache& statements,
    const postgresql_flight& flight,
    const PGresult& result_value,
    bool& column_drift) {
    if (!flight.statement_.has_value()) {
        return;
    }
    if (const auto* payload = statements.payload(*flight.statement_); payload != nullptr && payload->has_describe_) {
        if (!postgresql_column_oids_match(result_value, payload->column_oids_)) {
            column_drift = true;
        }
    }
}

[[nodiscard]] bool send_stream_query(postgresql_pool& pool, std::size_t index, db_c_str_view sql, std::span<const db_value> params) {
    auto* connection = pool.slot(index).connection_;
    const postgresql_params encoded(params);
    if (PQenterPipelineMode(connection) == 0) {
        throw postgresql_error(*connection, "PQenterPipelineMode", backend_error_code::io_error);
    }
    if (PQsendQueryParams(connection, sql.c_str(), encoded.count(), encoded.types(), encoded.values(), encoded.lengths(), encoded.formats(), 0) == 0) {
        throw postgresql_error(*connection, "PQsendQueryParams", backend_error_code::io_error);
    }
    if (PQsetSingleRowMode(connection) == 0) {
        throw postgresql_error(*connection, "PQsetSingleRowMode", backend_error_code::io_error);
    }
    if (PQsendPipelineSync(connection) == 0) {
        throw postgresql_error(*connection, "PQsendPipelineSync", backend_error_code::io_error);
    }
    return flush_postgresql(*connection);
}

task<void> finish_stream_query(postgresql_pool& pool, std::size_t index, const PGresult& terminal, const operation_deadline& deadline_value) {
    auto* connection = pool.slot(index).connection_;
    std::optional<db_error> failure;
    switch (PQresultStatus(&terminal)) {
        case PGRES_FATAL_ERROR:
            remember_sql_error(*connection, terminal, failure, "PostgreSQL stream");
            break;
        case PGRES_TUPLES_OK:
        case PGRES_COMMAND_OK:
        case PGRES_EMPTY_QUERY:
            break;
        default:
            throw postgresql_protocol_failure("PostgreSQL stream returned an unsupported result status");
    }

    try {
        for (;;) {
            if (PQisBusy(connection) != 0) {
                co_await wait_until_result_ready(pool, index, deadline_value);
            }
            const postgresql_result_owner boundary(PQgetResult(connection));
            if (boundary == nullptr) {
                break;
            }
            if (PQresultStatus(boundary.get()) != PGRES_FATAL_ERROR) {
                throw postgresql_protocol_failure("PostgreSQL stream command boundary is missing");
            }
            remember_sql_error(*connection, *boundary, failure, "PostgreSQL stream");
        }
        bool awaiting_sync_error_boundary = false;
        for (;;) {
            if (PQisBusy(connection) != 0) {
                co_await wait_until_result_ready(pool, index, deadline_value);
            }
            const postgresql_result_owner sync(PQgetResult(connection));
            if (consume_sync_result(*connection, sync.get(), failure, awaiting_sync_error_boundary, "PostgreSQL stream")) {
                break;
            }
        }
        if (PQexitPipelineMode(connection) == 0) {
            throw postgresql_error(*connection, "PQexitPipelineMode", backend_error_code::protocol_error);
        }
    } catch (const db_error& error) {
        const auto code = error.code();
        if (!failure.has_value() || code == backend_error_code::cancelled || code == backend_error_code::timeout || code == backend_error_code::closing) {
            throw;
        }
        pool.close_slot(index);
    }
    if (failure.has_value()) {
        throw std::move(*failure);
    }
}

enum class postgresql_result_shape : std::uint8_t {
    rows,
    command,
};

// Probes DescribePrepared on an existing cached statement after DDL epochs advance.
// Returns true when metadata still matches cached shape, or false if the cached
// statement went stale / column OIDs drifted (forgetting the entry).
task<bool> verify_described_shape(postgresql_pool& pool, std::size_t index, postgresql_statement_cache::entry_ref entry_ref, const operation_deadline& deadline_value) {
    auto* connection = pool.slot(index).connection_;
    auto& statements = pool.slot(index).session_.statements_;
    auto* payload = statements.payload(entry_ref);
    if (payload == nullptr) {
        co_return false;
    }
    const auto send_epoch = pool.ddl_epoch();
    if (PQenterPipelineMode(connection) == 0) {
        throw postgresql_error(*connection, "PQenterPipelineMode", backend_error_code::io_error);
    }
    if (PQsendDescribePrepared(connection, payload->name_.data()) == 0) {
        throw postgresql_error(*connection, "PQsendDescribePrepared", backend_error_code::io_error);
    }
    if (PQsendPipelineSync(connection) == 0) {
        throw postgresql_error(*connection, "PQsendPipelineSync", backend_error_code::io_error);
    }
    if (flush_postgresql(*connection)) {
        co_await flush_output(pool, index, deadline_value);
    }

    std::optional<db_error> failure;
    bool stale = false;
    bool drift = false;
    bool awaiting_sync_error_boundary = false;
    std::size_t cmd_idx = 0;
    for (;;) {
        if (PQisBusy(connection) != 0) {
            co_await wait_until_result_ready(pool, index, deadline_value);
        }
        const postgresql_result_owner res(PQgetResult(connection));
        if (cmd_idx == 1U) {
            if (consume_sync_result(*connection, res.get(), failure, awaiting_sync_error_boundary, "PostgreSQL describe")) {
                break;
            }
            continue;
        }
        if (res.get() == nullptr) {
            ++cmd_idx;
            continue;
        }
        const auto status = PQresultStatus(res.get());
        if (status == PGRES_PIPELINE_SYNC) {
            throw postgresql_protocol_failure("PostgreSQL pipeline Sync arrived early");
        }
        if (status == PGRES_PIPELINE_ABORTED) {
            continue;
        }
        if (status == PGRES_FATAL_ERROR) {
            if (PQstatus(connection) == CONNECTION_BAD) {
                throw postgresql_error(*connection, "PQsendDescribePrepared", backend_error_code::io_error, res.get());
            }
            stale = stale || postgresql_stale_statement(*res);
            remember_sql_error(*connection, *res, failure, "PostgreSQL describe");
            continue;
        }
        if (status == PGRES_COMMAND_OK) {
            apply_postgresql_describe_result(*payload, *res, send_epoch, true, drift);
        }
    }
    if (PQexitPipelineMode(connection) == 0) {
        throw postgresql_error(*connection, "PQexitPipelineMode", backend_error_code::protocol_error);
    }
    if (stale || drift) {
        (void)statements.forget(entry_ref, false);
        if (PQtransactionStatus(connection) == PQTRANS_INERROR && failure.has_value()) {
            throw std::move(*failure);
        }
        co_return false;
    }
    if (failure.has_value()) {
        throw std::move(*failure);
    }
    co_return true;
}

[[nodiscard]] postgresql_flight queue_statement(
    postgresql_pool& pool,
    std::size_t slot_index,
    db_c_str_view sql,
    const postgresql_params& encoded,
    db_statement_policy policy,
    bool force_prepare) {
    auto* connection = pool.slot(slot_index).connection_;
    auto& statements = pool.slot(slot_index).session_.statements_;
    const auto count = encoded.count();
    const auto* values = encoded.values();
    const auto* types = encoded.types();
    const auto* lengths = encoded.lengths();
    const auto* formats = encoded.formats();
    const auto queue_failure = [connection](std::string_view op) {
        return postgresql_error(*connection, op, backend_error_code::io_error);
    };

    if (policy == db_statement_policy::unnamed_one_shot) {
        if (PQsendQueryParams(connection, sql.c_str(), count, types, values, lengths, formats, 0) == 0) {
            throw queue_failure("PQsendQueryParams");
        }
        return postgresql_flight{};
    }

    const auto lookup = statements.find(
        sql,
        encoded.type_span(),
        true,
        [](std::string_view s, std::span<const unsigned int> t) {
        return postgresql_cached_statement{.name_ = make_postgresql_statement_name(s, t)};
    },
        force_prepare);
    if (!lookup.statement_.has_value()) {
        if (PQsendQueryParams(connection, sql.c_str(), count, types, values, lengths, formats, 0) == 0) {
            throw queue_failure("PQsendQueryParams");
        }
        return postgresql_flight{};
    }

    postgresql_flight flight;
    flight.statement_ = lookup.statement_;
    flight.parses_ = lookup.inserted_;
    const auto* payload = statements.payload(*lookup.statement_);
    const char* name = payload->name_.data();
    if (lookup.evicted_.has_value()) {
        if (PQsendClosePrepared(connection, lookup.evicted_->name_.data()) == 0) {
            throw queue_failure("PQsendClosePrepared");
        }
        flight.close_evicted_cmds_ = 1;
        ++flight.setup_commands_;
    }
    const auto send_epoch = pool.ddl_epoch();
    const bool epoch_drifted = !lookup.inserted_ && payload != nullptr && payload->verified_ddl_epoch_ != send_epoch;
    if (lookup.inserted_) {
        if (PQsendClosePrepared(connection, name) == 0) {
            throw queue_failure("PQsendClosePrepared");
        }
        if (PQsendPrepare(connection, name, sql.c_str(), count, types) == 0) {
            throw queue_failure("PQsendPrepare");
        }
        if (PQsendDescribePrepared(connection, name) == 0) {
            throw queue_failure("PQsendDescribePrepared");
        }
        flight.close_self_cmds_ = 1;
        flight.prepare_cmds_ = 1;
        flight.describe_cmds_ = 1;
        flight.describe_ddl_epoch_ = send_epoch;
        flight.setup_commands_ += 3;
    } else if (epoch_drifted) {
        if (PQsendDescribePrepared(connection, name) == 0) {
            throw queue_failure("PQsendDescribePrepared");
        }
        flight.describe_cmds_ = 1;
        flight.describe_ddl_epoch_ = send_epoch;
        ++flight.setup_commands_;
    }
    const int result_format = (!lookup.inserted_ && !epoch_drifted && payload != nullptr && payload->has_describe_ && postgresql_all_columns_binary_safe(payload->column_oids_)) ? 1 : 0;
    if (PQsendQueryPrepared(connection, name, count, values, lengths, formats, result_format) == 0) {
        throw queue_failure("PQsendQueryPrepared");
    }
    return flight;
}

[[nodiscard]] bool consume_flight_result(postgresql_pool& pool, std::size_t index, const postgresql_flight& flight, postgresql_flight_results& results, PGresult* next_result, postgresql_result_shape shape, db_rows* output, bool require_commit = false) {
    auto& connection = *pool.slot(index).connection_;
    auto& statements = pool.slot(index).session_.statements_;
    const std::string_view operation = shape == postgresql_result_shape::rows ? "PostgreSQL query" : "PostgreSQL execute";
    postgresql_result_owner result_value(next_result);
    if (results.command_ == flight.setup_commands_ + 1U) {
        return consume_sync_result(connection, result_value.get(), results.failure_, results.awaiting_sync_error_boundary_, operation);
    }
    if (result_value.get() == nullptr) {
        ++results.command_;
        return false;
    }
    const auto status = PQresultStatus(result_value.get());
    if (status == PGRES_PIPELINE_SYNC) {
        throw postgresql_protocol_failure("PostgreSQL pipeline Sync arrived early");
    }
    if (status == PGRES_PIPELINE_ABORTED) {
        return false;
    }
    if (status == PGRES_FATAL_ERROR) {
        if (PQstatus(&connection) == CONNECTION_BAD) {
            throw postgresql_error(connection, operation, backend_error_code::io_error, result_value.get());
        }
        if (!results.failure_.has_value()) {
            results.statement_failed_ = (results.command_ == flight.setup_commands_) || (flight.describe_cmds_ > 0 && !flight.parses_ && results.command_ + 1U == flight.setup_commands_);
            results.stale_ = postgresql_stale_statement(*result_value);
            results.stale_before_execution_ = postgresql_stale_before_execution(*result_value);
            results.failure_.emplace(postgresql_error(connection, operation, backend_error_code::command_failed, result_value.get()));
        }
        return false;
    }
    if (results.command_ < flight.setup_commands_) {
        consume_postgresql_setup_step(
            statements,
            flight,
            results.command_,
            *result_value,
            status,
            "PostgreSQL statement setup returned an unexpected result",
            results.parsed_,
            results.column_drift_);
        return false;
    }
    if (results.command_ != flight.setup_commands_ || (status != PGRES_TUPLES_OK && status != PGRES_COMMAND_OK && status != PGRES_EMPTY_QUERY)) {
        throw postgresql_protocol_failure("PostgreSQL statement returned an unsupported result status");
    }
    if (status != PGRES_TUPLES_OK) {
        if (require_commit && std::string_view(PQcmdStatus(result_value.get())) != "COMMIT") {
            results.failure_.emplace(backend_error_code::command_failed, db_driver::postgresql, "PostgreSQL transaction was not committed");
            return false;
        }
        results.affected_rows_ = postgresql_affected_rows(*result_value);
        return false;
    }
    if (results.returned_rows_) {
        throw postgresql_protocol_failure("PostgreSQL returned multiple tuple results");
    }
    results.returned_rows_ = true;
    verify_postgresql_tuple_oids(statements, flight, *result_value, results.column_drift_);
    if (shape == postgresql_result_shape::rows && output != nullptr && results.output_failure_ == nullptr) {
        try {
            materialize_result_storage(*output, *result_value);
        } catch (...) {
            db_result_access::clear(*output);
            results.output_failure_ = std::current_exception();
        }
    }
    return false;
}

enum class postgresql_flight_retry : std::uint8_t {
    forbidden,
    stale_before_execution,
};

enum class postgresql_flight_end : std::uint8_t {
    completed,
    failed,
    output_failed,
    rows_required,
    rows_refused,
    retry,
};

[[nodiscard]] postgresql_flight_end finish_flight(postgresql_statement_cache& statements, const postgresql_flight& flight, const postgresql_flight_results& results, postgresql_result_shape shape, postgresql_flight_retry retry) noexcept {
    if (flight.statement_.has_value() && ((flight.parses_ && !results.parsed_) || results.column_drift_)) {
        (void)statements.forget(*flight.statement_, false);
    }
    if (results.failure_.has_value()) {
        if (results.statement_failed_ && flight.statement_.has_value() && !flight.parses_ && results.stale_) {
            (void)statements.forget(*flight.statement_, false);
            if (retry == postgresql_flight_retry::stale_before_execution && results.stale_before_execution_) {
                return postgresql_flight_end::retry;
            }
        }
        return postgresql_flight_end::failed;
    }
    if (results.output_failure_ != nullptr) {
        return postgresql_flight_end::output_failed;
    }
    if (shape == postgresql_result_shape::rows && !results.returned_rows_) {
        return postgresql_flight_end::rows_required;
    }
    if (shape == postgresql_result_shape::command && results.returned_rows_) {
        return postgresql_flight_end::rows_refused;
    }
    return postgresql_flight_end::completed;
}

[[nodiscard]] std::exception_ptr flight_failure(postgresql_flight_end end, postgresql_flight_results& results) {
    switch (end) {
        case postgresql_flight_end::failed:
            return std::make_exception_ptr(std::move(*results.failure_));
        case postgresql_flight_end::output_failed:
            return results.output_failure_;
        case postgresql_flight_end::rows_required:
            return std::make_exception_ptr(std::invalid_argument("query() requires row-producing SQL"));
        case postgresql_flight_end::rows_refused:
            return std::make_exception_ptr(std::invalid_argument("execute() does not accept row-producing SQL"));
        case postgresql_flight_end::completed:
        case postgresql_flight_end::retry:
            std::terminate();
    }
    std::terminate();
}

enum class postgresql_boundary : std::uint8_t {
    none,
    commit,
    rollback,
    prepare,
    commit_prepared,
};

struct postgresql_transaction_control final {
    postgresql_boundary boundary_{postgresql_boundary::none};
    bool chains_{false};
};

[[nodiscard]] postgresql_transaction_control postgresql_control(std::string_view sql) noexcept {
    const auto next_word = [&sql] {
        const auto word = leading_sql_keyword(sql);
        sql.remove_prefix(static_cast<std::size_t>(word.data() - sql.data()) + word.size());
        return word;
    };
    auto word = next_word();
    while (word.empty() && sql.starts_with(';')) {
        sql.remove_prefix(1);
        word = next_word();
    }
    if (ascii_iequals_token(word, "PREPARE")) {
        return {ascii_iequals_token(next_word(), "TRANSACTION") ? postgresql_boundary::prepare : postgresql_boundary::none};
    }
    const bool commits = ascii_iequals_token(word, "COMMIT") || ascii_iequals_token(word, "END");
    const bool rolls_back = ascii_iequals_token(word, "ROLLBACK") || ascii_iequals_token(word, "ABORT");
    if (!commits && !rolls_back) {
        return {};
    }

    word = next_word();
    if (ascii_iequals_token(word, "PREPARED")) {
        return {commits ? postgresql_boundary::commit_prepared : postgresql_boundary::none};
    }
    if (ascii_iequals_token(word, "WORK") || ascii_iequals_token(word, "TRANSACTION")) {
        word = next_word();
    }
    if (rolls_back && ascii_iequals_token(word, "TO")) {
        return {};
    }
    return {
        commits ? postgresql_boundary::commit : postgresql_boundary::rollback,
        ascii_iequals_token(word, "AND") && ascii_iequals_token(next_word(), "CHAIN"),
    };
}

template <typename result_type>
task<result_type> run_single_statement(
    postgresql_pool& pool,
    std::size_t index,
    db_c_str_view sql,
    std::span<const db_value> params,
    const operation_deadline& deadline_value,
    db_statement_policy policy,
    bool require_commit = false) {
    constexpr auto shape = std::is_same_v<result_type, db_rows> ? postgresql_result_shape::rows : postgresql_result_shape::command;
    const postgresql_params encoded(params);
    auto* connection = pool.slot(index).connection_;
    auto& statements = pool.slot(index).session_.statements_;
    bool force_prepare = false;

    for (bool may_retry = true;; may_retry = false) {
        if (policy == db_statement_policy::cached && !force_prepare) {
            const auto probe = statements.peek(sql, encoded.type_span());
            if (probe.has_value()) {
                auto* payload = statements.payload(*probe);
                if (payload != nullptr && payload->verified_ddl_epoch_ != pool.ddl_epoch()) {
                    if (!co_await verify_described_shape(pool, index, *probe, deadline_value)) {
                        force_prepare = true;
                    }
                }
            }
        }

        if (PQenterPipelineMode(connection) == 0) {
            throw postgresql_error(*connection, "PQenterPipelineMode", backend_error_code::io_error);
        }
        const auto flight = queue_statement(pool, index, sql, encoded, policy, force_prepare);
        force_prepare = false;
        if (PQsendPipelineSync(connection) == 0) {
            throw postgresql_error(*connection, "PQsendPipelineSync", backend_error_code::io_error);
        }
        if (flush_postgresql(*connection)) {
            co_await flush_output(pool, index, deadline_value);
        }

        auto output = db_result_access::make_result();
        postgresql_flight_results results;
        for (;;) {
            while (PQisBusy(connection) != 0) {
                co_await wait_for_postgresql(pool, index, db_socket_readiness::read, deadline_value);
                (void)exchange_postgresql_io(*connection, false);
            }
            if (consume_flight_result(pool, index, flight, results, PQgetResult(connection), shape, shape == postgresql_result_shape::rows ? &output : nullptr, require_commit)) {
                break;
            }
        }

        if (PQexitPipelineMode(connection) == 0) {
            throw postgresql_error(*connection, "PQexitPipelineMode", backend_error_code::protocol_error);
        }

        const auto retry = may_retry && PQtransactionStatus(connection) == PQTRANS_IDLE
            ? postgresql_flight_retry::stale_before_execution
            : postgresql_flight_retry::forbidden;
        const auto end = finish_flight(statements, flight, results, shape, retry);
        if (end == postgresql_flight_end::retry) {
            force_prepare = true;
            continue;
        }
        if (end != postgresql_flight_end::completed) {
            std::rethrow_exception(flight_failure(end, results));
        }
        if constexpr (shape == postgresql_result_shape::rows) {
            co_return output;
        } else {
            co_return db_result_access::make_exec_result(results.affected_rows_);
        }
    }
}

}  // namespace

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

db_error postgresql_error(const pg_conn& connection, std::string_view operation, backend_error_code error_code, const pg_result* result_value) {
    if (error_code == backend_error_code::command_failed && PQstatus(&connection) == CONNECTION_BAD) {
        error_code = backend_error_code::io_error;
    }
    std::string error(operation);
    error.append(" failed");
    std::string_view state_view{};
    std::string_view message_view{};
    std::string_view constraint_view{};
    std::string_view table_view{};
    std::string_view column_view{};
    if (result_value != nullptr) {
        state_view = postgresql_error_field(*result_value, PG_DIAG_SQLSTATE);
        message_view = postgresql_error_field(*result_value, PG_DIAG_MESSAGE_PRIMARY);
        constraint_view = postgresql_error_field(*result_value, PG_DIAG_CONSTRAINT_NAME);
        table_view = postgresql_error_field(*result_value, PG_DIAG_TABLE_NAME);
        column_view = postgresql_error_field(*result_value, PG_DIAG_COLUMN_NAME);
        const std::array<std::pair<std::string_view, std::string_view>, 4> fields{{
            {" [sqlstate=", state_view},
            {" [constraint=", constraint_view},
            {" [table=", table_view},
            {" [column=", column_view},
        }};
        for (const auto& [label, value] : fields) {
            if (!value.empty()) {
                error.append(label);
                error.append(value);
                error.push_back(']');
            }
        }
    } else if (error_code == backend_error_code::connect_failed) {
        const char* message = PQerrorMessage(&connection);
        if (message != nullptr && message[0] != '\0') {
            while (*message == ' ' || *message == '\r' || *message == '\n') {
                ++message;
            }
            message_view = message;
            while (!message_view.empty() && (message_view.back() == '\r' || message_view.back() == '\n')) {
                message_view.remove_suffix(1);
            }
        }
        if (!message_view.empty()) {
            error.append(": ");
            error.append(message_view);
        }
    }
    return db_error(
        error_code,
        db_driver::postgresql,
        error,
        db_error_info{
            .kind_ = classify_postgresql_error(error_code, state_view),
            .vendor_code_ = std::nullopt,
            .sqlstate_ = state_view,
            .server_message_ = message_view,
            .constraint_name_ = constraint_view,
            .table_name_ = table_view,
            .column_name_ = column_view,
        });
}

namespace {

constexpr char pg_binary_false_byte = '\x00';
constexpr char pg_binary_true_byte = '\x01';
constexpr std::size_t pg_integer_text_scratch_bytes = 24;
constexpr std::size_t pg_decimal_binary_scratch_bytes = 40;

[[nodiscard]] std::int32_t encode_pg_binary_date_days(civil_date ymd) {
    const auto days_unix = std::chrono::sys_days{ymd}.time_since_epoch().count();
    const std::int64_t pg_days = static_cast<std::int64_t>(days_unix) - pg_epoch_days_offset;
    if (pg_days <= (std::numeric_limits<std::int32_t>::min)() || pg_days >= (std::numeric_limits<std::int32_t>::max)()) {
        throw std::out_of_range("PostgreSQL binary date parameter out of int32 range");
    }
    return static_cast<std::int32_t>(pg_days);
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
            (void)encode_pg_binary_date_days(param.civil_date_value());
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
                static_assert(value_slot_size >= rfc3339_utc_max_size + 6);
                char* slot = alloc_scratch(i, value_slot_size);
                encode_pg_timestamp(slot, param.utc_microseconds_value());
                data_ptr = slot;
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

postgresql_pipeline_io::statement_type postgresql_pipeline_io::prepare(db_c_str_view sql, std::span<const db_value> params, db_statement_policy policy) {
    return {sql, params, policy};
}

db_slot_socket::native_socket_type postgresql_pipeline_io::socket(pool_type& pool, std::size_t slot) {
    const auto native = PQsocket(pool.slot(slot).connection_);
    if (native < 0) {
        throw db_error(backend_error_code::io_error, db_driver::postgresql, "PostgreSQL connection socket is unavailable");
    }
    return static_cast<db_slot_socket::native_socket_type>(native);
}

void postgresql_pipeline_io::open(state_type& state, std::size_t slot) {
    auto* connection = state.pool().slot(slot).connection_;
    if (PQenterPipelineMode(connection) == 0) {
        auto failure = postgresql_error(*connection, "PQenterPipelineMode", backend_error_code::io_error);
        state.pool().close_slot(slot);
        throw failure;
    }
}

bool postgresql_pipeline_io::queue(state_type& state, std::size_t index, member_type& member, statement_type& statement, flight_type& flight) {
    auto& slot = state.pool().slot(index);
    auto* connection = slot.connection_;
    bool flush_pending = false;
    try {
        flight = queue_statement(state.pool(), index, statement.sql_, statement.encoded_, statement.policy_, false);
        if (member.commit_ != nullptr) {
            *member.commit_ = db_statement_commit::possible;
        }
        if (PQsendPipelineSync(connection) == 0) {
            throw postgresql_error(*connection, "PQsendPipelineSync", backend_error_code::io_error);
        }
        flush_pending = flush_postgresql(*connection);
    } catch (...) {
        state.fail_group(index, std::current_exception());
        throw;
    }
    auto& data = slot.session_.pipeline_.io_;
    data.flush_pending_ = data.flush_pending_ || flush_pending;
    return flush_pending || (slot.wait_active_ && PQisBusy(connection) == 0);
}

bool postgresql_pipeline_io::advance(state_type& state, std::size_t index, member_type& reader) {
    auto& slot = state.pool().slot(index);
    auto* connection = slot.connection_;
    if (PQisBusy(connection) != 0) {
        return false;
    }
    auto& reading = slot.session_.pipeline_;
    auto& record = reading.records_[reading.head_];
    auto* member = record.member_;
    auto& results = reading.io_.head_results_;
    const auto shape = record.returns_rows_ ? postgresql_result_shape::rows : postgresql_result_shape::command;
    const bool synced = consume_flight_result(state.pool(), index, record.flight_, results, PQgetResult(connection), shape, member == nullptr ? nullptr : member->rows_);
    if (member != nullptr && member->commit_ != nullptr && results.failure_.has_value()) {
        *member->commit_ = db_statement_commit::none;
    }
    if (!synced) {
        return true;
    }
    // libpq reports a transaction status only once nothing follows in its
    // queue; later flights make it PQTRANS_ACTIVE. A shared statement never
    // runs inside a transaction block, so a status libpq cannot tell yet is
    // outside one.
    const auto status = PQtransactionStatus(connection);
    if (member != nullptr && member->commit_ != nullptr && !results.failure_.has_value()) {
        if (status == PQTRANS_IDLE || status == PQTRANS_ACTIVE) {
            *member->commit_ = db_statement_commit::confirmed;
        } else if (status == PQTRANS_INTRANS || status == PQTRANS_INERROR) {
            *member->commit_ = db_statement_commit::none;
        }
    }
    const auto retry = member != nullptr && member->may_retry_ && (status == PQTRANS_IDLE || status == PQTRANS_ACTIVE)
        ? postgresql_flight_retry::stale_before_execution
        : postgresql_flight_retry::forbidden;
    const auto end = finish_flight(slot.session_.statements_, record.flight_, results, shape, retry);
    db_pipeline_outcome outcome;
    if (end == postgresql_flight_end::retry) {
        outcome.retry_ = true;
    } else if (end == postgresql_flight_end::completed) {
        outcome.affected_rows_ = results.affected_rows_;
    } else if (member != nullptr) {
        outcome.failure_ = flight_failure(end, results);
    }
    results = {};
    state.complete_head(index, reader, std::move(outcome));
    return true;
}

db_socket_readiness postgresql_pipeline_io::wanted(pool_type& pool, std::size_t slot) noexcept {
    return pool.slot(slot).session_.pipeline_.io_.flush_pending_ ? db_socket_readiness::read | db_socket_readiness::write : db_socket_readiness::read;
}

void postgresql_pipeline_io::exchange(state_type& state, std::size_t index, db_socket_readiness) {
    auto& slot = state.pool().slot(index);
    auto& data = slot.session_.pipeline_.io_;
    data.flush_pending_ = exchange_postgresql_io(*slot.connection_, data.flush_pending_);
}

bool postgresql_pipeline_io::reusable(state_type& state, std::size_t index) noexcept {
    auto& slot = state.pool().slot(index);
    auto* connection = slot.connection_;
    return slot.session_.pipeline_.pending_ == 0 && PQexitPipelineMode(connection) != 0;
}

template class db_pipeline_state<postgresql_pipeline_io>;

task<void> postgresql_driver::connect(pool_type& pool, std::size_t index, const operation_deadline& deadline_value) {
    const auto& config = pool.config();
    auto& slot = pool.slot(index);
    slot.session_.statements_.clear();

    auto tls_host = config.tls_.tls_host(config.host_);
    if (tls_host.ends_with('.') && !is_client_ip_address(tls_host)) {
        tls_host.remove_suffix(1);
    }
    const bool use_tls = config.tls_.mode_ == client_tls_mode::verify_identity;
    pool.require_connecting(index, deadline_value);

    auto resolved_hosts = make_postgresql_resolved_host_list(tls_host, co_await pool.resolve_host(index, deadline_value));
    pool.require_connecting(index, deadline_value);

    const auto port = format_db_port(config.port_);
    const char* minimum_tls = config.tls_.minimum_version_ == tls_version::tls_1_3 ? "TLSv1.3" : "TLSv1.2";
    const std::array<const char*, 14> keywords{
        "host",
        "hostaddr",
        "port",
        "user",
        "password",
        "dbname",
        "client_encoding",
        "options",
        "sslmode",
        "sslcertmode",
        "sslsni",
        "gssencmode",
        "ssl_min_protocol_version",
        nullptr
    };
    const std::array<const char*, 14> values{
        resolved_hosts.hosts_.c_str(),
        resolved_hosts.addresses_.c_str(),
        port.data(),
        config.username_.c_str(),
        config.password_.c_str(),
        config.database_.c_str(),
        "UTF8",
        "-c TimeZone=UTC",
        use_tls ? "require" : "disable",
        "disable",
        "0",
        "disable",
        minimum_tls,
        nullptr
    };

    {
        native_tls_context_scope tls_scope(borrowed_text(config.host_), pool.tls_storage());
        slot.connection_ = PQconnectStartParams(keywords.data(), values.data(), 0);
        tls_scope.rethrow_failure();
    }
    pool.require_connecting(index, deadline_value);
    if (slot.connection_ == nullptr) {
        throw db_error(backend_error_code::connect_failed, db_driver::postgresql, "PQconnectStartParams failed",
            db_error_info{.kind_ = db_error_kind::connection_lost});
    }
    if (PQstatus(slot.connection_) == CONNECTION_BAD) {
        throw postgresql_error(*slot.connection_, "PQconnectStartParams", backend_error_code::connect_failed);
    }

    auto status = PGRES_POLLING_WRITING;
    while (status == PGRES_POLLING_READING || status == PGRES_POLLING_WRITING || status == PGRES_POLLING_ACTIVE) {
        if (status != PGRES_POLLING_ACTIVE) {
            co_await wait_for_postgresql(
                pool,
                index,
                status == PGRES_POLLING_READING ? db_socket_readiness::read : db_socket_readiness::write,
                deadline_value);
        }
        pool.require_connecting(index, deadline_value);
        {
            native_tls_context_scope tls_scope(borrowed_text(config.host_), pool.tls_storage());
            status = PQconnectPoll(slot.connection_);
            tls_scope.rethrow_failure();
        }
        pool.require_connecting(index, deadline_value);
    }

    if (status != PGRES_POLLING_OK || PQstatus(slot.connection_) != CONNECTION_OK) {
        throw postgresql_error(*slot.connection_, "PQconnectPoll", backend_error_code::connect_failed);
    }
    if (use_tls && PQsslInUse(slot.connection_) != 1) {
        throw db_error(backend_error_code::connect_failed, db_driver::postgresql, "PostgreSQL refused required TLS",
            db_error_info{.kind_ = db_error_kind::connection_lost});
    }
    if (PQsetnonblocking(slot.connection_, 1) != 0) {
        throw postgresql_error(*slot.connection_, "PQsetnonblocking", backend_error_code::connect_failed);
    }
}

void postgresql_driver::close_connection(connection_type& connection) noexcept {
    PQfinish(&connection);
}

bool postgresql_driver::reusable_connection(connection_type& connection) noexcept {
    return PQstatus(&connection) == CONNECTION_OK && PQisBusy(&connection) == 0 && transaction_open(connection) == false && PQpipelineStatus(&connection) == PQ_PIPELINE_OFF;
}

bool postgresql_driver::can_rollback_on_drop(connection_type& connection) noexcept {
    if (PQstatus(&connection) != CONNECTION_OK || PQpipelineStatus(&connection) != PQ_PIPELINE_OFF || PQisBusy(&connection) != 0) {
        return false;
    }
    const auto tx_status = PQtransactionStatus(&connection);
    return tx_status == PQTRANS_INTRANS || tx_status == PQTRANS_INERROR;
}

std::optional<bool> postgresql_driver::transaction_open(connection_type& connection) noexcept {
    if (PQstatus(&connection) != CONNECTION_OK) {
        return std::nullopt;
    }
    switch (PQtransactionStatus(&connection)) {
        case PQTRANS_IDLE:
            return false;
        case PQTRANS_INTRANS:
        case PQTRANS_INERROR:
            return true;
        case PQTRANS_ACTIVE:
        case PQTRANS_UNKNOWN:
            return std::nullopt;
    }
    return std::nullopt;
}

bool postgresql_driver::idle_connection_alive(connection_type& connection) noexcept {
    const auto native = PQsocket(&connection);
    if (PQstatus(&connection) != CONNECTION_OK || PQpipelineStatus(&connection) != PQ_PIPELINE_OFF || native < 0) {
        return false;
    }
    const auto driver_socket = static_cast<db_slot_socket::native_socket_type>(native);
    auto status = peek_db_idle_socket(driver_socket);
    if (status == db_idle_socket_status::pending_data) {
        if (PQconsumeInput(&connection) == 0 || PQstatus(&connection) != CONNECTION_OK) {
            return false;
        }
        status = peek_db_idle_socket(driver_socket);
    }
    return status == db_idle_socket_status::quiet;
}

postgresql_single_boundary postgresql_driver::classify_transaction_boundary(std::string_view sql) noexcept {
    switch (postgresql_control(sql).boundary_) {
        case postgresql_boundary::commit:
        case postgresql_boundary::commit_prepared:
            return postgresql_single_boundary::commit;
        case postgresql_boundary::rollback:
            return postgresql_single_boundary::rollback;
        case postgresql_boundary::none:
        case postgresql_boundary::prepare:
            return postgresql_single_boundary::none;
    }
    return postgresql_single_boundary::none;
}

task<db_rows> postgresql_driver::query(pool_type& pool, std::size_t index, db_c_str_view sql, std::span<const db_value> params, const operation_deadline& deadline_value, db_statement_policy policy) {
    return run_single_statement<db_rows>(pool, index, sql, params, deadline_value, policy);
}

task<db_exec_result> postgresql_driver::execute(pool_type& pool, std::size_t index, db_c_str_view sql, std::span<const db_value> params, const operation_deadline& deadline_value, db_statement_policy policy) {
    return run_single_statement<db_exec_result>(pool, index, sql, params, deadline_value, policy);
}

task<db_exec_result> postgresql_driver::commit(pool_type& pool, std::size_t index, const operation_deadline& deadline_value) {
    return run_single_statement<db_exec_result>(pool, index, "COMMIT", {}, deadline_value, pool.config().statement_policy_, true);
}

task<std::vector<db_pipeline_result>> postgresql_driver::execute_pipeline(pool_type& pool, std::size_t index, db_pipeline_batch& batch, const operation_deadline& deadline_value) {
    const auto commands = batch.commands_;
    if (commands.empty()) {
        co_return std::vector<db_pipeline_result>{};
    }

    auto* connection = pool.slot(index).connection_;
    auto& statements = pool.slot(index).session_.statements_;
    postgresql_params encoder;

    // Validate all command parameters upfront and revalidate any cached statements
    // whose pool DDL epoch drifted before entering batch pipeline mode.
    std::vector<std::uint8_t> force_prepare;
    for (std::size_t i = 0; i < commands.size(); ++i) {
        encoder.encode_types(commands[i].params_);
        if (commands[i].policy_ != db_statement_policy::cached) {
            continue;
        }
        const auto probe = statements.peek(commands[i].sql_, encoder.type_span());
        if (probe.has_value()) {
            auto* payload = statements.payload(*probe);
            if (payload != nullptr && payload->verified_ddl_epoch_ != pool.ddl_epoch()) {
                if (!co_await verify_described_shape(pool, index, *probe, deadline_value)) {
                    if (force_prepare.empty()) {
                        force_prepare.assign(commands.size(), 0U);
                    }
                    force_prepare[i] = 1U;
                }
            }
        }
    }

    if (PQenterPipelineMode(connection) == 0) {
        throw postgresql_error(*connection, "PQenterPipelineMode", backend_error_code::io_error);
    }

    struct batch_entry final {
        postgresql_flight flight_{};
        postgresql_transaction_control control_{};
        bool returns_rows_{false};
        bool tuple_seen_{false};
        bool parsed_{false};
        bool drift_{false};
    };

    std::vector<batch_entry> entries;
    entries.reserve(commands.size());
    std::vector<db_pipeline_result> out;
    out.reserve(commands.size());
    std::optional<db_error> first_error;
    std::exception_ptr first_non_db_error;

    std::size_t recv_cmd_idx = 0;
    std::size_t recv_sub_cmd = 0;
    bool awaiting_sync_error_boundary = false;
    bool sync_queued = false;
    bool sync_done = false;
    bool server_failed = false;
    bool explicit_transaction = transaction_open(*connection).value_or(false);
    auto& progress = batch.postgresql_.emplace();
    std::size_t queued_commit_end = 0;
    std::size_t queued_transaction_exit = 0;
    // An unacknowledged COMMIT can take effect even before the sole Sync.
    // Sync can commit the tail only if it leaves no explicit transaction open.
    const auto update_commit_progress = [&] {
        auto end = progress.pending_begin_;
        if (!server_failed) {
            if (sync_queued && (!explicit_transaction || queued_transaction_exit > progress.pending_begin_)) {
                end = commands.size();
            } else {
                end = (std::max)(end, queued_commit_end);
            }
        }
        progress.pending_commit_end_ = end;
        progress.pending_commit_ = end > progress.pending_begin_ ? db_statement_commit::possible : db_statement_commit::none;
    };
    const auto confirm_boundary = [&](std::size_t end, db_postgresql_batch::boundary boundary, bool chains) {
        if (boundary == db_postgresql_batch::boundary::committed) {
            if (batch.track_cache_writes_) {
                if (!progress.committed_.empty() && progress.committed_.back().end_ == progress.pending_begin_) {
                    progress.committed_.back().end_ = end;
                } else {
                    progress.committed_.push_back({progress.pending_begin_, end});
                }
            }
            batch.committed_prefix_ = end;
            batch.possibly_applied_ = (std::max)(batch.possibly_applied_, end);
        }
        if (progress.first_boundary_ == db_postgresql_batch::boundary::none) {
            progress.first_boundary_ = boundary;
        }
        progress.pending_begin_ = end;
        explicit_transaction = chains;
        update_commit_progress();
    };
    const auto record_server_failure = [&] {
        server_failed = true;
        batch.possibly_applied_ = batch.committed_prefix_;
        update_commit_progress();
    };

    auto consume_result_record = [&](PGresult* raw) {
        postgresql_result_owner res(raw);
        while (recv_cmd_idx < entries.size()) {
            auto& ent = entries[recv_cmd_idx];
            const std::size_t total_sub = ent.flight_.setup_commands_ + 1U;
            if (recv_sub_cmd >= total_sub) {
                ++recv_cmd_idx;
                recv_sub_cmd = 0;
                continue;
            }
            if (res.get() == nullptr) {
                ++recv_sub_cmd;
                if (recv_sub_cmd >= total_sub) {
                    ++recv_cmd_idx;
                    recv_sub_cmd = 0;
                }
                return;
            }
            const auto status = PQresultStatus(res.get());
            if (status == PGRES_PIPELINE_SYNC) {
                throw postgresql_protocol_failure("PostgreSQL batch pipeline Sync arrived early");
            }
            if (status == PGRES_PIPELINE_ABORTED) {
                return;
            }
            if (status == PGRES_FATAL_ERROR) {
                if (PQstatus(connection) == CONNECTION_BAD) {
                    throw postgresql_error(*connection, "PostgreSQL pipeline", backend_error_code::io_error, res.get());
                }
                record_server_failure();
                if (ent.flight_.statement_.has_value() && postgresql_stale_statement(*res)) {
                    (void)statements.forget(*ent.flight_.statement_, false);
                }
                if (!first_error.has_value() && first_non_db_error == nullptr) {
                    first_error.emplace(postgresql_error(*connection, "PostgreSQL pipeline", backend_error_code::command_failed, res.get()));
                }
                return;
            }
            if (recv_sub_cmd < ent.flight_.setup_commands_) {
                consume_postgresql_setup_step(
                    statements,
                    ent.flight_,
                    recv_sub_cmd,
                    *res,
                    status,
                    "PostgreSQL pipeline setup returned an unexpected result",
                    ent.parsed_,
                    ent.drift_);
                return;
            }
            if (status == PGRES_TUPLES_OK) {
                if (ent.tuple_seen_) {
                    throw postgresql_protocol_failure("PostgreSQL returned multiple tuple results in pipeline");
                }
                ent.tuple_seen_ = true;
                verify_postgresql_tuple_oids(statements, ent.flight_, *res, ent.drift_);
                if (ent.returns_rows_) {
                    if (!first_error.has_value() && first_non_db_error == nullptr) {
                        try {
                            auto rows = db_result_access::make_result();
                            materialize_result_storage(rows, *res);
                            out.emplace_back(std::move(rows));
                        } catch (...) {
                            first_non_db_error = std::current_exception();
                        }
                    }
                } else if (first_non_db_error == nullptr && !first_error.has_value()) {
                    first_non_db_error = std::make_exception_ptr(std::invalid_argument("pipeline execute() does not accept row-producing SQL"));
                }
                return;
            }
            if (status == PGRES_COMMAND_OK || status == PGRES_EMPTY_QUERY) {
                const std::string_view tag = PQcmdStatus(res.get());
                if (tag == "COMMIT" || tag == "COMMIT PREPARED") {
                    confirm_boundary(recv_cmd_idx + 1U, db_postgresql_batch::boundary::committed, ent.control_.chains_);
                } else if ((tag == "ROLLBACK" && (ent.control_.boundary_ == postgresql_boundary::rollback || ent.control_.boundary_ == postgresql_boundary::commit)) || tag == "PREPARE TRANSACTION") {
                    confirm_boundary(recv_cmd_idx + 1U, db_postgresql_batch::boundary::discarded, ent.control_.chains_);
                } else if (tag == "BEGIN") {
                    explicit_transaction = true;
                    update_commit_progress();
                }
                if (ent.returns_rows_) {
                    if (first_non_db_error == nullptr && !first_error.has_value()) {
                        first_non_db_error = std::make_exception_ptr(std::invalid_argument("pipeline query() requires row-producing SQL"));
                    }
                } else if (!first_error.has_value() && first_non_db_error == nullptr) {
                    out.emplace_back(db_result_access::make_exec_result(postgresql_affected_rows(*res)));
                }
                return;
            }
            throw postgresql_protocol_failure("PostgreSQL pipeline returned an unsupported result status");
        }
        if (!sync_queued) {
            throw postgresql_protocol_failure("PostgreSQL pipeline produced unexpected trailing result before Sync");
        }
        sync_done = consume_sync_result(*connection, res.get(), first_error, awaiting_sync_error_boundary, "PostgreSQL pipeline");
        if (first_error.has_value()) {
            record_server_failure();
        }
        if (sync_done && !server_failed) {
            progress.pending_commit_end_ = progress.pending_begin_;
            progress.pending_commit_ = db_statement_commit::none;
            if (PQtransactionStatus(connection) == PQTRANS_IDLE && progress.pending_begin_ < commands.size()) {
                progress.pending_commit_end_ = commands.size();
                progress.pending_commit_ = db_statement_commit::confirmed;
            }
        }
    };

    for (std::size_t i = 0; i < commands.size(); ++i) {
        batch_entry ent;
        ent.returns_rows_ = commands[i].returns_rows_;
        ent.control_ = postgresql_control(commands[i].sql_);
        if (ent.control_.boundary_ == postgresql_boundary::commit || ent.control_.boundary_ == postgresql_boundary::commit_prepared) {
            queued_commit_end = i + 1U;
            update_commit_progress();
        }
        if (ent.control_.boundary_ != postgresql_boundary::none && !ent.control_.chains_) {
            queued_transaction_exit = i + 1U;
        }
        encoder.encode(commands[i].params_);
        const bool forced = !force_prepare.empty() && force_prepare[i] != 0U;
        ent.flight_ = queue_statement(pool, index, commands[i].sql_, encoder, commands[i].policy_, forced);
        entries.push_back(std::move(ent));
        while (flush_postgresql(*connection)) {
            co_await wait_for_postgresql(pool, index, db_socket_readiness::read | db_socket_readiness::write, deadline_value);
            if (PQconsumeInput(connection) == 0) {
                throw postgresql_error(*connection, "PQconsumeInput", backend_error_code::io_error);
            }
            while (recv_cmd_idx < entries.size() && PQisBusy(connection) == 0) {
                consume_result_record(PQgetResult(connection));
            }
        }
        while (recv_cmd_idx < entries.size() && PQisBusy(connection) == 0) {
            consume_result_record(PQgetResult(connection));
        }
    }

    sync_queued = true;
    if (!server_failed) {
        batch.possibly_applied_ = commands.size();
    }
    update_commit_progress();
    if (PQsendPipelineSync(connection) == 0) {
        throw postgresql_error(*connection, "PQsendPipelineSync", backend_error_code::io_error);
    }
    if (flush_postgresql(*connection)) {
        co_await flush_output(pool, index, deadline_value);
    }
    while (!sync_done) {
        while (PQisBusy(connection) != 0) {
            co_await wait_for_postgresql(pool, index, db_socket_readiness::read, deadline_value);
            (void)exchange_postgresql_io(*connection, false);
        }
        consume_result_record(PQgetResult(connection));
    }

    if (PQexitPipelineMode(connection) == 0) {
        throw postgresql_error(*connection, "PQexitPipelineMode", backend_error_code::protocol_error);
    }

    for (auto& ent : entries) {
        if ((ent.flight_.parses_ && !ent.parsed_) || ent.drift_) {
            if (ent.flight_.statement_.has_value()) {
                (void)statements.forget(*ent.flight_.statement_, false);
            }
        }
    }

    if (first_error.has_value()) {
        throw std::move(*first_error);
    }
    if (first_non_db_error != nullptr) {
        std::rethrow_exception(first_non_db_error);
    }
    co_return out;
}

task<db_stream_start> postgresql_driver::start_stream(pool_type& pool, std::size_t index, db_c_str_view sql, std::span<const db_value> params, const operation_deadline& deadline_value, db_statement_policy) {
    if (send_stream_query(pool, index, sql, params)) {
        co_await flush_output(pool, index, deadline_value);
    }
    auto* connection = pool.slot(index).connection_;
    if (PQisBusy(connection) != 0) {
        co_await wait_until_result_ready(pool, index, deadline_value);
    }
    postgresql_result_owner first(PQgetResult(connection));
    if (first.get() == nullptr) {
        throw postgresql_protocol_failure("PostgreSQL stream ended without its result");
    }
    db_stream_start result;
    const auto status = PQresultStatus(first.get());
    if (status == PGRES_SINGLE_TUPLE || status == PGRES_TUPLES_OK) {
        const auto count = postgresql_field_count(*first);
        populate_postgresql_column_names(result.column_names_, *first, count);
    }
    result.result_ = first.release();
    co_return result;
}

task<db_stream_step> postgresql_driver::read_stream_row(pool_type& pool, std::size_t index, void*& pending_result, db_rows_storage& row_storage, const operation_deadline& deadline_value) {
    auto* connection = pool.slot(index).connection_;
    postgresql_result_owner result_value(static_cast<PGresult*>(std::exchange(pending_result, nullptr)));
    if (result_value.get() == nullptr) {
        if (PQisBusy(connection) != 0) {
            co_await wait_until_result_ready(pool, index, deadline_value);
        }
        result_value.reset(PQgetResult(connection));
    }
    if (result_value.get() == nullptr) {
        throw postgresql_protocol_failure("PostgreSQL stream ended without its result");
    }
    const auto status = PQresultStatus(result_value.get());
    if (status == PGRES_SINGLE_TUPLE) {
        materialize_stream_single_row(*result_value, row_storage);
        co_return db_stream_step::row;
    }
    if (status == PGRES_TUPLES_OK && postgresql_field_count(*result_value) != row_storage.column_names_.size()) {
        throw postgresql_protocol_failure("PostgreSQL stream result does not match its column metadata");
    }
    co_await finish_stream_query(pool, index, *result_value, deadline_value);
    co_return status == PGRES_TUPLES_OK ? db_stream_step::exhausted : db_stream_step::no_row_set;
}

void postgresql_driver::close_stream(pool_type& pool, std::size_t index, void*& pending_result) noexcept {
    discard_stream(std::exchange(pending_result, nullptr));
    pool.close_slot(index);
}

void postgresql_driver::discard_stream(void* pending_result) noexcept {
    PQclear(static_cast<PGresult*>(pending_result));
}

}  // namespace ruvia::detail
