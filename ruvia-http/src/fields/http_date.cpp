#include "ruvia/http_date.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

#include "fields/http_date_parts.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http_field_syntax.h"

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

}  // namespace ruvia::detail

namespace ruvia {
namespace {

// UTC midnights immediately after positive leap seconds. IERS Bulletin C 72:
// https://hpiers.obspm.fr/iers/bul/bulc/Leap_Second.dat (1972-01-01 is the baseline).
[[nodiscard]] bool follows_positive_leap_second(std::chrono::sys_seconds utc) noexcept {
    using namespace std::chrono;
    static constexpr std::array<sys_days, 27> boundaries{
        1972y / July / 1,
        1973y / January / 1,
        1974y / January / 1,
        1975y / January / 1,
        1976y / January / 1,
        1977y / January / 1,
        1978y / January / 1,
        1979y / January / 1,
        1980y / January / 1,
        1981y / July / 1,
        1982y / July / 1,
        1983y / July / 1,
        1985y / July / 1,
        1988y / January / 1,
        1990y / January / 1,
        1991y / January / 1,
        1992y / July / 1,
        1993y / July / 1,
        1994y / July / 1,
        1996y / January / 1,
        1997y / July / 1,
        1999y / January / 1,
        2006y / January / 1,
        2009y / January / 1,
        2012y / July / 1,
        2015y / July / 1,
        2017y / January / 1,
    };
    return std::ranges::binary_search(boundaries, utc);
}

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

[[nodiscard]] std::optional<detail::parsed_http_date> make_parsed_http_date(int year, int month, int day, int hour, int minute, int second, std::string_view day_name, bool ignore_case, const std::array<std::string_view, 7>& weekdays = http_weekday_names) noexcept {
    // RFC 9110 §5.6.7 imports the calendar semantics of RFC 5322 §3.3.
    if (year < 1900) {
        return std::nullopt;
    }
    const auto time = detail::http_civil_to_time_t(year, month, day, hour, minute, second);
    if (!time) {
        return std::nullopt;
    }
    // Check the wire date, not the following midnight that :60 maps to.
    using namespace std::chrono;
    const sys_seconds instant{seconds{static_cast<seconds::rep>(*time)}};
    if (second == 60 && !follows_positive_leap_second(instant)) {
        return std::nullopt;
    }
    const auto index = weekday{floor<days>(instant - seconds{second})}.c_encoding();
    if (!http_date_text_equals(day_name, weekdays[index], ignore_case)) {
        return std::nullopt;
    }
    return detail::parsed_http_date{.seconds_ = *time, .leap_second_ = second == 60};
}

[[nodiscard]] std::optional<detail::parsed_http_date> parse_imf_fixdate(std::string_view value, bool ignore_case) noexcept {
    if (value[3] != ',' || value[4] != ' ' || value[7] != ' ' || value[11] != ' ' || value[16] != ' ' || value[19] != ':' || value[22] != ':' || value[25] != ' ' || !http_date_text_equals(value.substr(26, 3), "GMT", ignore_case)) {
        return std::nullopt;
    }
    int day = 0;
    int year = 0;
    int hour = 0;
    int minute = 0;
    int second = 0;
    const auto month = month_index(value.substr(8, 3), ignore_case);
    if (!detail::parse_fixed_digits(value, 5, 2, day) || month == 0 || !detail::parse_fixed_digits(value, 12, 4, year) || !detail::parse_fixed_digits(value, 17, 2, hour) || !detail::parse_fixed_digits(value, 20, 2, minute) || !detail::parse_fixed_digits(value, 23, 2, second)) {
        return std::nullopt;
    }
    return make_parsed_http_date(year, month, day, hour, minute, second, value.substr(0, 3), ignore_case);
}

[[nodiscard]] std::optional<detail::parsed_http_date> parse_asctime_date(std::string_view value, bool ignore_case) noexcept {
    if (value[3] != ' ' || value[7] != ' ' || value[10] != ' ' || value[13] != ':' || value[16] != ':' || value[19] != ' ') {
        return std::nullopt;
    }
    const auto month = month_index(value.substr(4, 3), ignore_case);
    // asctime pads a one-digit day with a space.
    const bool padded_day = value[8] == ' ';
    int day = 0;
    int hour = 0;
    int minute = 0;
    int second = 0;
    int year = 0;
    if (month == 0 || !detail::parse_fixed_digits(value, padded_day ? 9 : 8, padded_day ? 1 : 2, day) || !detail::parse_fixed_digits(value, 11, 2, hour) || !detail::parse_fixed_digits(value, 14, 2, minute) || !detail::parse_fixed_digits(value, 17, 2, second) || !detail::parse_fixed_digits(value, 20, 4, year)) {
        return std::nullopt;
    }
    return make_parsed_http_date(year, month, day, hour, minute, second, value.substr(0, 3), ignore_case);
}

[[nodiscard]] std::optional<detail::parsed_http_date> parse_rfc850_date(std::string_view value, bool ignore_case, std::optional<std::time_t> rfc850_reference) noexcept {
    constexpr std::array<std::string_view, 7> weekdays{"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
    constexpr std::string_view separator = ", ";
    constexpr std::size_t tail_size = separator.size() + 22;  // ", DD-Mon-YY HH:MM:SS GMT"
    if (!rfc850_reference || value.size() <= tail_size) {
        return std::nullopt;
    }
    const auto weekday_size = value.size() - tail_size;
    if (value.substr(weekday_size, separator.size()) != separator) {
        return std::nullopt;
    }
    const auto body = value.substr(weekday_size + separator.size());
    if (body[2] != '-' || body[6] != '-' || body[9] != ' ' || body[12] != ':' || body[15] != ':' || body[18] != ' ' || !http_date_text_equals(body.substr(19, 3), "GMT", ignore_case)) {
        return std::nullopt;
    }
    int day = 0;
    int short_year = 0;
    int hour = 0;
    int minute = 0;
    int second = 0;
    const auto month = month_index(body.substr(3, 3), ignore_case);
    if (!detail::parse_fixed_digits(body, 0, 2, day) || month == 0 || !detail::parse_fixed_digits(body, 7, 2, short_year) || !detail::parse_fixed_digits(body, 10, 2, hour) || !detail::parse_fixed_digits(body, 13, 2, minute) || !detail::parse_fixed_digits(body, 16, 2, second)) {
        return std::nullopt;
    }
    using namespace std::chrono;
    // The clock reference is not an IMF-fixdate and need not fit its four-digit year.
    constexpr auto calendar_end = duration_cast<seconds>((sys_days{(year::max)() / December / 31} + days{1}).time_since_epoch()).count();
    const auto current_utc = detail::http_utc_tm(*rfc850_reference, detail::utc_year_start(0), calendar_end);
    if (!current_utc) {
        return std::nullopt;
    }
    const int upper_year = current_utc->tm_year + 1900 + 50;
    auto year = upper_year - upper_year % 100 + short_year;
    // RFC 9110 section 5.6.7 applies the rolling 50-year pivot to the full
    // timestamp. Equal years alone do not establish that a date is in range.
    const std::array date_fields{month, day, hour, minute, second};
    const std::array reference_fields{current_utc->tm_mon + 1, current_utc->tm_mday, current_utc->tm_hour, current_utc->tm_min, current_utc->tm_sec};
    if (year > upper_year || (year == upper_year && date_fields > reference_fields)) {
        year -= 100;
    }
    // A year ending in 00 can represent February 29 only every 400 years.
    // If the selected century has no leap day, use the most recent one
    // that can represent this timestamp.
    if (short_year == 0 && month == 2 && day == 29) {
        year -= year % 400;
    }
    return make_parsed_http_date(year, month, day, hour, minute, second, value.substr(0, weekday_size), ignore_case, weekdays);
}

// RFC 9110 §5.6.7 imports RFC 5322's minimum year for HTTP dates.
constexpr auto http_date_first_second = detail::utc_year_start(1900);

// An out-of-range date leaves the output untouched. Use fixed English names
// independently of the process locale (RFC 9110 §5.6.7).
[[nodiscard]] bool write_utc_wire_date(std::span<char, http_imf_fixdate_size> output, std::time_t value, std::chrono::seconds::rep first) noexcept {
    const auto utc = detail::http_utc_tm(value, first, detail::utc_year_start(10000));
    if (!utc) {
        return false;
    }
    auto* out = output.data();
    const long year = static_cast<long>(utc->tm_year) + 1900;

    std::size_t i = 0;
    const auto put2 = [out, &i](int field) noexcept {
        detail::write_padded_decimal(std::span(out + i, 2), static_cast<unsigned>(field));
        i += 2;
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
    detail::write_padded_decimal(std::span(out + i, 4), static_cast<unsigned>(year));
    i += 4;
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
    return true;
}

[[nodiscard]] std::optional<std::array<char, http_imf_fixdate_size>> format_utc_wire_date(std::time_t value, std::chrono::seconds::rep first) noexcept {
    std::optional<std::array<char, http_imf_fixdate_size>> output(std::in_place);
    if (!write_utc_wire_date(*output, value, first)) {
        return std::nullopt;
    }
    return output;
}

}  // namespace

std::optional<std::array<char, http_imf_fixdate_size>> format_http_date(std::time_t value) noexcept {
    return format_utc_wire_date(value, http_date_first_second);
}

std::optional<std::array<char, http_imf_fixdate_size>> detail::format_cookie_expires(std::time_t value) noexcept {
    return format_utc_wire_date(value, detail::utc_year_start(1601));
}

std::string_view detail::format_http_date_header_line(std::array<char, http_date_header_line_size>& storage, std::optional<std::time_t> generated_date) noexcept {
    constexpr std::string_view prefix = "Date: ";
    constexpr std::string_view suffix = "\r\n";
    const auto date_bytes = std::span(storage).subspan<prefix.size(), http_imf_fixdate_size>();
    if (!generated_date || !write_utc_wire_date(date_bytes, *generated_date, http_date_first_second)) {
        return {};
    }
    std::memcpy(storage.data(), prefix.data(), prefix.size());
    std::memcpy(storage.data() + prefix.size() + date_bytes.size(), suffix.data(), suffix.size());
    return {storage.data(), storage.size()};
}

std::optional<detail::parsed_http_date> detail::parse_http_date_fields(std::string_view value, std::optional<std::time_t> rfc850_reference, http_date_case casing) noexcept {
    const bool ignore_case = casing == http_date_case::ascii_insensitive;
    value = http_trim_ows(value);
    // RFC 9110 §5.6.7: the full weekday makes RFC 850 dates longer
    // than either fixed-width format.
    switch (value.size()) {
        case http_imf_fixdate_size:
            return parse_imf_fixdate(value, ignore_case);
        case 24:  // asctime-date, including its day padding.
            return parse_asctime_date(value, ignore_case);
        default:
            return parse_rfc850_date(value, ignore_case, rfc850_reference);
    }
}

std::string_view detail::limit_http_last_modified(std::string_view modified, std::string_view date) noexcept {
    if (date.size() != http_imf_fixdate_size || date == modified) {
        return modified;
    }
    const auto origin = parse_http_date_fields(date, std::nullopt);
    const auto last = parse_http_date_fields(modified, std::nullopt);
    // A leap second precedes the next minute even when time_t is identical.
    if (origin && last && (last->seconds_ > origin->seconds_ || (last->seconds_ == origin->seconds_ && origin->leap_second_ && !last->leap_second_))) {
        return date;
    }
    return modified;
}

std::optional<std::time_t> parse_http_date(std::string_view value, std::optional<std::time_t> rfc850_reference) noexcept {
    if (const auto date = detail::parse_http_date_fields(value, rfc850_reference)) {
        return date->seconds_;
    }
    return std::nullopt;
}

std::optional<std::chrono::sys_time<std::chrono::microseconds>> parse_rfc3339_utc(std::string_view value) noexcept {
    // Minimum "YYYY-MM-DDTHH:MM:SSZ" is 20 bytes.
    if (value.size() < 20 || (value[10] != 'T' && value[10] != 't' && value[10] != ' ') || value[13] != ':' || value[16] != ':') {
        return std::nullopt;
    }
    const auto date = try_parse_civil_date(value.substr(0, civil_date_wire_size));
    int hour = 0;
    int minute = 0;
    int second = 0;
    if (!date || !detail::parse_fixed_digits(value, 11, 2, hour) || !detail::parse_fixed_digits(value, 14, 2, minute) || !detail::parse_fixed_digits(value, 17, 2, second) || hour > 23 || minute > 59 || second > 60) {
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
        if (pos + 5 != value.size() || value[pos + 2] != ':' || !detail::parse_fixed_digits(value, pos, 2, tz_hour) || !detail::parse_fixed_digits(value, pos + 3, 2, tz_minute) || tz_hour > 23 || tz_minute > 59) {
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
    const auto utc = std::chrono::sys_days{*date} + std::chrono::seconds{hour * 3600 + minute * 60 + second - tz_offset_seconds};
    if (second == 60) {
        // RFC 3339 §5.7: validate the instant after applying the offset.
        // sys_time has no leap second; use the utc_clock::to_sys mapping.
        if (!follows_positive_leap_second(utc)) {
            return std::nullopt;
        }
        return utc - std::chrono::microseconds{1};
    }
    return utc + std::chrono::microseconds{subsecond_micros};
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

    detail::write_civil_date(output.first<civil_date_wire_size>(), ymd);
    auto* out = output.data() + civil_date_wire_size;
    const auto put_digits = [&out](unsigned number, std::size_t width) noexcept {
        detail::write_padded_decimal(std::span(out, width), number);
        out += width;
    };
    *out++ = 'T';
    put_digits(static_cast<unsigned>(hh.count()), 2);
    *out++ = ':';
    put_digits(static_cast<unsigned>(mm.count()), 2);
    *out++ = ':';
    put_digits(static_cast<unsigned>(ss.count()), 2);
    if (precision == rfc3339_subsecond_precision::milliseconds) {
        *out++ = '.';
        put_digits(static_cast<unsigned>(us.count() / 1000), 3);
    } else if (precision == rfc3339_subsecond_precision::microseconds) {
        *out++ = '.';
        put_digits(static_cast<unsigned>(us.count()), 6);
    }
    *out++ = 'Z';
    return std::string_view(output.data(), static_cast<std::size_t>(out - output.data()));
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
