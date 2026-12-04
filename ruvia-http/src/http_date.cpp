#include "ruvia/http_date.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <optional>
#include <string_view>
#include <utility>

#include "http_date_parts.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http_header.h"

namespace ruvia::detail {

namespace {

[[nodiscard]] constexpr auto utc_year_start(int year) noexcept {
    using namespace std::chrono;
    return duration_cast<seconds>(sys_days{std::chrono::year{year} / January / 1}.time_since_epoch()).count();
}

// Civil conversion is independent of the C runtime's date range and locale;
// in particular, Windows gmtime_s cannot represent pre-1970 UTC timestamps.
// Check the range before calendar conversion so huge time_t values cannot
// overflow it.
[[nodiscard]] std::optional<std::tm> http_utc_tm(std::time_t time, std::chrono::seconds::rep first, std::chrono::seconds::rep end) noexcept {
    using namespace std::chrono;
    if (std::cmp_less(time, first) || std::cmp_greater_equal(time, end)) {
        return std::nullopt;
    }
    const sys_seconds instant{seconds{static_cast<seconds::rep>(time)}};
    const auto date = floor<days>(instant);
    const year_month_day calendar{date};
    const hh_mm_ss clock{instant - date};
    std::tm utc{};
    utc.tm_year = static_cast<int>(calendar.year()) - 1900;
    utc.tm_mon = static_cast<int>(static_cast<unsigned>(calendar.month())) - 1;
    utc.tm_mday = static_cast<int>(static_cast<unsigned>(calendar.day()));
    utc.tm_wday = static_cast<int>(weekday{date}.c_encoding());
    utc.tm_hour = static_cast<int>(clock.hours().count());
    utc.tm_min = static_cast<int>(clock.minutes().count());
    utc.tm_sec = static_cast<int>(clock.seconds().count());
    return utc;
}

}  // namespace

std::optional<std::time_t> http_civil_to_time_t(int year, int month, int day, int hour, int minute, int second) noexcept {
    if (year < static_cast<int>((std::chrono::year::min)()) || year > static_cast<int>((std::chrono::year::max)()) || month < 1 || month > 12 || day < 1 || day > 31 || hour < 0 || hour > 23 || minute < 0 || minute > 59 || second < 0 || second > 60) {
        return std::nullopt;
    }
    const std::chrono::year_month_day date{std::chrono::year{year}, std::chrono::month{static_cast<unsigned>(month)}, std::chrono::day{static_cast<unsigned>(day)}};
    if (!date.ok()) {
        return std::nullopt;
    }
    const auto days_since_epoch = static_cast<std::int64_t>(std::chrono::sys_days{date}.time_since_epoch().count());
    const auto total = days_since_epoch * 86400 + static_cast<std::int64_t>(hour) * 3600 + static_cast<std::int64_t>(minute) * 60 + static_cast<std::int64_t>(second);
    if (!std::in_range<std::time_t>(total)) {
        return std::nullopt;
    }
    return static_cast<std::time_t>(total);
}

namespace {

// "Date: <value>\r\n" -- the cache is the single owner of this wire format.
// Both the full-line accessor (HTTP/1 text response) and the
// value-only accessor (HPACK :date for HTTP/2) derive their views from these
// constants, so the framing lives in exactly one place.
inline constexpr std::string_view date_header_prefix = "Date: ";
inline constexpr std::string_view date_header_suffix = "\r\n";

struct date_cache final {
    std::array<char, 64> line_{};
    std::size_t size_{0};
    std::time_t second_{};
    bool initialized_{false};
};

[[nodiscard]] date_cache& worker_date_cache() noexcept {
    thread_local date_cache cache;
    return cache;
}

}  // namespace

std::string_view cached_date_header() noexcept {
    const auto now = std::time(nullptr);
    auto& cache = worker_date_cache();
    if (!cache.initialized_ || cache.second_ != now) {
        cache.second_ = now;
        cache.initialized_ = true;
        cache.size_ = 0;
        // RFC 9110 section 6.6.1: do not generate Date without a usable clock.
        if (now != std::time_t{-1}) {
            if (const auto date = format_http_date(now)) {
                std::memcpy(cache.line_.data(), date_header_prefix.data(), date_header_prefix.size());
                std::memcpy(cache.line_.data() + date_header_prefix.size(), date->data(), date->size());
                cache.size_ = date_header_prefix.size() + date->size();
                cache.line_[cache.size_++] = date_header_suffix[0];
                cache.line_[cache.size_++] = date_header_suffix[1];
            }
        }
    }
    return std::string_view(cache.line_.data(), cache.size_);
}

std::string_view cached_date_value() noexcept {
    const auto line = cached_date_header();
    constexpr std::size_t framing = date_header_prefix.size() + date_header_suffix.size();
    if (line.size() <= framing) {
        return {};
    }
    return line.substr(date_header_prefix.size(), line.size() - framing);
}

}  // namespace ruvia::detail

namespace ruvia {
namespace {

// IMF-fixdate day names (RFC 9110 section 5.6.7), indexed by tm_wday.
constexpr std::array<std::string_view, 7> http_weekday_names{"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};

[[nodiscard]] bool http_date_text_equals(std::string_view left, std::string_view right, bool ignore_case) noexcept {
    return ignore_case ? http_ascii_equals_ignore_case(left, right) : left == right;
}

[[nodiscard]] int month_index(std::string_view value, bool ignore_case) noexcept {
    for (std::size_t i = 0; i < detail::http_month_names.size(); ++i) {
        if (http_date_text_equals(detail::http_month_names[i], value, ignore_case)) {
            return static_cast<int>(i) + 1;
        }
    }
    return 0;
}

[[nodiscard]] bool is_short_weekday(std::string_view value, bool ignore_case) noexcept {
    return std::ranges::any_of(http_weekday_names, [value, ignore_case](std::string_view weekday) {
        return http_date_text_equals(weekday, value, ignore_case);
    });
}

[[nodiscard]] bool is_long_weekday(std::string_view value, bool ignore_case) noexcept {
    constexpr std::array<std::string_view, 7> weekdays{"Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday", "Sunday"};
    return std::ranges::any_of(weekdays, [value, ignore_case](std::string_view weekday) {
        return http_date_text_equals(weekday, value, ignore_case);
    });
}

[[nodiscard]] std::optional<int> parse_fixed_digits(std::string_view value) noexcept {
    if (value.empty()) {
        return std::nullopt;
    }
    int parsed_value = 0;
    for (const auto c : value) {
        if (c < '0' || c > '9') {
            return std::nullopt;
        }
        parsed_value = parsed_value * 10 + (c - '0');
    }
    return parsed_value;
}

[[nodiscard]] std::optional<std::time_t> parse_imf_fixdate(std::string_view value, bool ignore_case) noexcept {
    if (value.size() != http_imf_fixdate_size || !is_short_weekday(value.substr(0, 3), ignore_case) || value[3] != ',' || value[4] != ' ' || value[7] != ' ' || value[11] != ' ' || value[16] != ' ' || value[19] != ':' || value[22] != ':' || value[25] != ' ' || !http_date_text_equals(value.substr(26, 3), "GMT", ignore_case)) {
        return std::nullopt;
    }
    const auto day = parse_fixed_digits(value.substr(5, 2));
    const auto month = month_index(value.substr(8, 3), ignore_case);
    const auto year = parse_fixed_digits(value.substr(12, 4));
    const auto hour = parse_fixed_digits(value.substr(17, 2));
    const auto minute = parse_fixed_digits(value.substr(20, 2));
    const auto second = parse_fixed_digits(value.substr(23, 2));
    if (!day || month == 0 || !year || !hour || !minute || !second) {
        return std::nullopt;
    }
    return detail::http_civil_to_time_t(*year, month, *day, *hour, *minute, *second);
}

[[nodiscard]] std::optional<std::time_t> parse_asctime_date(std::string_view value, bool ignore_case) noexcept {
    if (value.size() != 24 || value[3] != ' ' || value[7] != ' ' || value[10] != ' ' || value[13] != ':' || value[16] != ':' || value[19] != ' ' || !is_short_weekday(value.substr(0, 3), ignore_case)) {
        return std::nullopt;
    }
    const auto month = month_index(value.substr(4, 3), ignore_case);
    auto day_field = value.substr(8, 2);
    if (day_field.front() == ' ') {
        day_field.remove_prefix(1);
    }
    const auto day = parse_fixed_digits(day_field);
    const auto hour = parse_fixed_digits(value.substr(11, 2));
    const auto minute = parse_fixed_digits(value.substr(14, 2));
    const auto second = parse_fixed_digits(value.substr(17, 2));
    const auto year = parse_fixed_digits(value.substr(20, 4));
    if (month == 0 || !day || !hour || !minute || !second || !year) {
        return std::nullopt;
    }
    return detail::http_civil_to_time_t(*year, month, *day, *hour, *minute, *second);
}

[[nodiscard]] std::optional<std::time_t> parse_rfc850_date(std::string_view value, bool ignore_case) noexcept {
    const auto comma = value.find(", ");
    if (comma == std::string_view::npos || !is_long_weekday(value.substr(0, comma), ignore_case)) {
        return std::nullopt;
    }
    const auto body = value.substr(comma + 2);
    if (body.size() != 22 || body[2] != '-' || body[6] != '-' || body[9] != ' ' || body[12] != ':' || body[15] != ':' || body[18] != ' ' || !http_date_text_equals(body.substr(19, 3), "GMT", ignore_case)) {
        return std::nullopt;
    }
    const auto day = parse_fixed_digits(body.substr(0, 2));
    const auto month = month_index(body.substr(3, 3), ignore_case);
    const auto short_year = parse_fixed_digits(body.substr(7, 2));
    const auto hour = parse_fixed_digits(body.substr(10, 2));
    const auto minute = parse_fixed_digits(body.substr(13, 2));
    const auto second = parse_fixed_digits(body.substr(16, 2));
    if (!day || month == 0 || !short_year || !hour || !minute || !second) {
        return std::nullopt;
    }
    const auto now = std::time(nullptr);
    if (now == std::time_t{-1}) {
        return std::nullopt;
    }
    using namespace std::chrono;
    // The clock reference is not an IMF-fixdate and need not fit its four-digit year.
    constexpr auto calendar_end = duration_cast<seconds>((sys_days{(year::max)() / December / 31} + days{1}).time_since_epoch()).count();
    const auto current_utc = detail::http_utc_tm(now, detail::utc_year_start(0), calendar_end);
    if (!current_utc) {
        return std::nullopt;
    }
    const int upper_year = current_utc->tm_year + 1900 + 50;
    auto year = upper_year - upper_year % 100 + *short_year;
    // RFC 9110 section 5.6.7 applies the rolling 50-year pivot to the full
    // timestamp. Equal years alone do not establish that a date is in range.
    const std::array date_fields{month, *day, *hour, *minute, *second};
    const std::array reference_fields{current_utc->tm_mon + 1, current_utc->tm_mday, current_utc->tm_hour, current_utc->tm_min, current_utc->tm_sec};
    if (year > upper_year || (year == upper_year && date_fields > reference_fields)) {
        year -= 100;
    }
    // A year ending in 00 can represent February 29 only every 400 years.
    // If the selected century has no leap day, use the most recent one
    // that can represent this timestamp.
    if (*short_year == 0 && month == 2 && *day == 29) {
        year -= year % 400;
    }
    return detail::http_civil_to_time_t(year, month, *day, *hour, *minute, *second);
}

[[nodiscard]] std::optional<std::time_t> parse_http_date_impl(std::string_view value, bool ignore_case) noexcept {
    value = http_trim_ows(value);
    if (const auto imf = parse_imf_fixdate(value, ignore_case)) {
        return imf;
    }
    if (const auto rfc850 = parse_rfc850_date(value, ignore_case)) {
        return rfc850;
    }
    return parse_asctime_date(value, ignore_case);
}

// Allocation-free wire value; an unrepresentable date must not be truncated or
// substituted with a different timestamp. Fixed English names are independent
// of the process locale, as required by RFC 9110 section 5.6.7.
[[nodiscard]] std::optional<std::array<char, http_imf_fixdate_size>> format_utc_wire_date(std::time_t value, std::chrono::seconds::rep first) noexcept {
    const auto utc = detail::http_utc_tm(value, first, detail::utc_year_start(10000));
    if (!utc) {
        return std::nullopt;
    }
    std::array<char, http_imf_fixdate_size> output{};
    auto* out = output.data();
    const long year = static_cast<long>(utc->tm_year) + 1900;

    std::size_t i = 0;
    const auto put2 = [out, &i](int field) noexcept {
        out[i++] = static_cast<char>('0' + (field / 10) % 10);
        out[i++] = static_cast<char>('0' + field % 10);
    };
    const auto put3 = [out, &i](std::string_view name) noexcept {
        out[i++] = name[0];
        out[i++] = name[1];
        out[i++] = name[2];
    };

    put3(http_weekday_names[static_cast<std::size_t>(utc->tm_wday)]);
    out[i++] = ',';
    out[i++] = ' ';
    put2(utc->tm_mday);
    out[i++] = ' ';
    put3(detail::http_month_names[static_cast<std::size_t>(utc->tm_mon)]);
    out[i++] = ' ';
    out[i++] = static_cast<char>('0' + static_cast<int>((year / 1000) % 10));
    out[i++] = static_cast<char>('0' + static_cast<int>((year / 100) % 10));
    out[i++] = static_cast<char>('0' + static_cast<int>((year / 10) % 10));
    out[i++] = static_cast<char>('0' + static_cast<int>(year % 10));
    out[i++] = ' ';
    put2(utc->tm_hour);
    out[i++] = ':';
    put2(utc->tm_min);
    out[i++] = ':';
    put2(utc->tm_sec);
    out[i++] = ' ';
    out[i++] = 'G';
    out[i++] = 'M';
    out[i++] = 'T';
    return output;
}

}  // namespace

std::optional<std::array<char, http_imf_fixdate_size>> format_http_date(std::time_t value) noexcept {
    // RFC 9110 section 5.6.7 imports the year semantics of RFC 5322
    // section 3.3, which restricts years to 1900 or later.
    return format_utc_wire_date(value, detail::utc_year_start(1900));
}

std::optional<std::array<char, http_imf_fixdate_size>> detail::format_cookie_expires(std::time_t value) noexcept {
    return format_utc_wire_date(value, detail::utc_year_start(1601));
}

std::optional<std::time_t> parse_http_date(std::string_view value) noexcept {
    return parse_http_date_impl(value, false);
}

std::optional<std::time_t> detail::parse_http_cache_date(std::string_view value) noexcept {
    return parse_http_date_impl(value, true);
}

namespace {

[[nodiscard]] constexpr bool parse_rfc3339_digits(std::string_view text, std::size_t offset, std::size_t count, int& out) noexcept {
    if (offset + count > text.size()) {
        return false;
    }
    int value = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const char ch = text[offset + i];
        if (ch < '0' || ch > '9') {
            return false;
        }
        value = value * 10 + (ch - '0');
    }
    out = value;
    return true;
}

inline void write_padded_digits(char* out, unsigned value, std::size_t width) noexcept {
    for (std::size_t i = width; i > 0; --i) {
        out[i - 1] = static_cast<char>('0' + (value % 10U));
        value /= 10U;
    }
}

}  // namespace

std::optional<std::chrono::sys_time<std::chrono::microseconds>> parse_rfc3339_utc(std::string_view value) noexcept {
    // Minimum "YYYY-MM-DDTHH:MM:SSZ" is 20 bytes.
    if (value.size() < 20 || value[4] != '-' || value[7] != '-' || (value[10] != 'T' && value[10] != 't' && value[10] != ' ') || value[13] != ':' || value[16] != ':') {
        return std::nullopt;
    }
    int year = 0;
    int month = 0;
    int day = 0;
    int hour = 0;
    int minute = 0;
    int second = 0;
    if (!parse_rfc3339_digits(value, 0, 4, year) || !parse_rfc3339_digits(value, 5, 2, month) || !parse_rfc3339_digits(value, 8, 2, day) || !parse_rfc3339_digits(value, 11, 2, hour) || !parse_rfc3339_digits(value, 14, 2, minute) || !parse_rfc3339_digits(value, 17, 2, second)) {
        return std::nullopt;
    }
    const std::chrono::year_month_day ymd{std::chrono::year{year}, std::chrono::month{static_cast<unsigned>(month)}, std::chrono::day{static_cast<unsigned>(day)}};
    if (!ymd.ok() || hour > 23 || minute > 59 || second > 59) {
        return std::nullopt;
    }
    std::size_t pos = 19;
    std::int64_t subsecond_micros = 0;
    if (pos < value.size() && value[pos] == '.') {
        ++pos;
        std::size_t frac_digits = 0;
        while (pos < value.size() && value[pos] >= '0' && value[pos] <= '9') {
            if (frac_digits < 6) {
                subsecond_micros = subsecond_micros * 10 + (value[pos] - '0');
            }
            ++frac_digits;
            ++pos;
        }
        if (frac_digits == 0) {
            return std::nullopt;
        }
        while (frac_digits++ < 6) {
            subsecond_micros *= 10;
        }
    }
    if (pos >= value.size()) {
        return std::nullopt;
    }
    int tz_offset_seconds = 0;
    if (value[pos] == 'Z' || value[pos] == 'z') {
        ++pos;
    } else if (value[pos] == '+' || value[pos] == '-') {
        const bool negative = value[pos] == '-';
        ++pos;
        int tz_hour = 0;
        int tz_minute = 0;
        if (pos + 5 != value.size() || value[pos + 2] != ':' || !parse_rfc3339_digits(value, pos, 2, tz_hour) || !parse_rfc3339_digits(value, pos + 3, 2, tz_minute) || tz_hour > 23 || tz_minute > 59) {
            return std::nullopt;
        }
        pos += 5;
        tz_offset_seconds = (tz_hour * 3600 + tz_minute * 60) * (negative ? -1 : 1);
    } else {
        return std::nullopt;
    }
    if (pos != value.size()) {
        return std::nullopt;
    }
    const auto day_micros = std::chrono::time_point_cast<std::chrono::microseconds>(std::chrono::sys_days{ymd});
    const auto offset_seconds = static_cast<std::int64_t>(hour) * 3600 + static_cast<std::int64_t>(minute) * 60 + static_cast<std::int64_t>(second - tz_offset_seconds);
    return day_micros + std::chrono::microseconds{offset_seconds * 1'000'000 + subsecond_micros};
}

std::optional<std::string_view> format_rfc3339_utc_to(std::chrono::sys_time<std::chrono::microseconds> value, std::span<char, rfc3339_utc_max_size> output, rfc3339_subsecond_precision precision) noexcept {
    if (precision != rfc3339_subsecond_precision::seconds && precision != rfc3339_subsecond_precision::milliseconds && precision != rfc3339_subsecond_precision::microseconds) {
        return std::nullopt;
    }
    constexpr auto first = std::chrono::time_point_cast<std::chrono::microseconds>(std::chrono::sys_days{std::chrono::year{0} / std::chrono::January / 1});
    constexpr auto end = std::chrono::time_point_cast<std::chrono::microseconds>(std::chrono::sys_days{std::chrono::year{10000} / std::chrono::January / 1});
    if (value < first || value >= end) {
        return std::nullopt;
    }
    const auto dp = std::chrono::floor<std::chrono::days>(value);
    const std::chrono::year_month_day ymd{dp};
    const auto time_of_day = value - dp;
    const auto hh = std::chrono::duration_cast<std::chrono::hours>(time_of_day);
    const auto mm = std::chrono::duration_cast<std::chrono::minutes>(time_of_day - hh);
    const auto ss = std::chrono::duration_cast<std::chrono::seconds>(time_of_day - hh - mm);
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(time_of_day - hh - mm - ss);

    char* const out = output.data();
    std::size_t pos = 0;
    write_padded_digits(out + pos, static_cast<unsigned>(static_cast<int>(ymd.year())), 4);
    pos += 4;
    out[pos++] = '-';
    write_padded_digits(out + pos, static_cast<unsigned>(ymd.month()), 2);
    pos += 2;
    out[pos++] = '-';
    write_padded_digits(out + pos, static_cast<unsigned>(ymd.day()), 2);
    pos += 2;
    out[pos++] = 'T';
    write_padded_digits(out + pos, static_cast<unsigned>(hh.count()), 2);
    pos += 2;
    out[pos++] = ':';
    write_padded_digits(out + pos, static_cast<unsigned>(mm.count()), 2);
    pos += 2;
    out[pos++] = ':';
    write_padded_digits(out + pos, static_cast<unsigned>(ss.count()), 2);
    pos += 2;
    if (precision == rfc3339_subsecond_precision::milliseconds) {
        out[pos++] = '.';
        write_padded_digits(out + pos, static_cast<unsigned>(us.count() / 1000), 3);
        pos += 3;
    } else if (precision == rfc3339_subsecond_precision::microseconds) {
        out[pos++] = '.';
        write_padded_digits(out + pos, static_cast<unsigned>(us.count()), 6);
        pos += 6;
    }
    out[pos++] = 'Z';
    return std::string_view(out, pos);
}

std::optional<std::string> format_rfc3339_utc(std::chrono::sys_time<std::chrono::microseconds> value, rfc3339_subsecond_precision precision) {
    std::array<char, rfc3339_utc_max_size> buffer{};
    const auto formatted = format_rfc3339_utc_to(value, buffer, precision);
    if (!formatted.has_value()) {
        return std::nullopt;
    }
    return std::string(*formatted);
}

}  // namespace ruvia
