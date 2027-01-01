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
#include "fields/http_field_text.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/decimal_text.h"
#include "ruvia/detail/parsed_http_date.h"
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

[[nodiscard]] std::optional<detail::parsed_http_date> make_parsed_http_date(int year, int month, int day, int hour, int minute, int second, std::string_view day_name, bool ignore_case) noexcept {
    static constexpr std::array<std::string_view, 7> long_names{"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
    const auto& weekdays = day_name.size() == 3 ? http_weekday_names : long_names;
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
    if (!day_name.empty()) {
        const auto index = weekday{floor<days>(instant - seconds{second})}.c_encoding();
        if (!http_date_text_equals(day_name, weekdays[index], ignore_case)) {
            return std::nullopt;
        }
    }
    return detail::parsed_http_date{.seconds_ = *time, .leap_second_ = second == 60};
}

[[nodiscard]] bool parse_clock(std::string_view clock, int& hour, int& minute, int& second) noexcept {
    return clock[2] == ':' && detail::parse_fixed_digits(clock, 0, 2, hour) && detail::parse_fixed_digits(clock, 3, 2, minute) && (clock.size() == 5 || (clock[5] == ':' && detail::parse_fixed_digits(clock, 6, 2, second)));
}

[[nodiscard]] std::optional<detail::parsed_http_date> parse_asctime_date(std::string_view name, std::string_view rest, bool ignore_case) noexcept {
    const auto next = [&rest]() noexcept {
        const auto token = rest.substr(0, rest.find_first_of(" \t"));
        rest.remove_prefix(token.size());
        detail::skip_http_ows(rest);
        return token;
    };
    const auto month = detail::http_month_number(next(), ignore_case);
    const auto day_text = next();
    const auto clock = next();
    int day = 0;
    int hour = 0;
    int minute = 0;
    int second = 0;
    int year = 0;
    if (month == 0 || day_text.empty() || day_text.size() > 2 || clock.size() != 8 || rest.size() != 4 || !detail::parse_fixed_digits(day_text, 0, day_text.size(), day) || !parse_clock(clock, hour, minute, second) || !detail::parse_fixed_digits(rest, 0, 4, year)) {
        return std::nullopt;
    }
    return make_parsed_http_date(year, month, day, hour, minute, second, name, ignore_case);
}

// The year width, not the weekday spelling, determines whether a rolling reference is needed.
[[nodiscard]] std::optional<detail::parsed_http_date> parse_zoned_date(std::string_view name, std::string_view date, std::string_view clock, bool ignore_case, std::optional<std::time_t> rfc850_reference) noexcept {
    if (date.size() < 8) {
        return std::nullopt;
    }
    const auto day_digits = date[1] == '-' || is_http_ows_char(date[1]) ? 1U : 2U;
    const bool short_year_form = date.size() == day_digits + 7;
    const auto year_digits = short_year_form ? 2U : 4U;
    if (date.size() < day_digits + 5 + year_digits) {
        return std::nullopt;
    }
    auto month_text = date.substr(day_digits, date.size() - day_digits - year_digits);
    if (!short_year_form && is_http_ows_char(month_text.front()) && is_http_ows_char(month_text.back())) {
        month_text = month_text.size() == 5 ? month_text.substr(1, 3) : http_trim_ows(month_text);
    } else if (clock.size() == 8 && !name.empty() && month_text.front() == '-' && month_text.back() == '-') {
        month_text = month_text.substr(1, month_text.size() - 2);
    } else {
        return std::nullopt;
    }
    int day = 0;
    int wire_year = 0;
    int hour = 0;
    int minute = 0;
    int second = 0;
    const auto month = detail::http_month_number(month_text, ignore_case);
    if (month == 0 || !detail::parse_fixed_digits(date, 0, day_digits, day) || !detail::parse_fixed_digits(date, date.size() - year_digits, year_digits, wire_year) || !parse_clock(clock, hour, minute, second)) {
        return std::nullopt;
    }
    if (!short_year_form) {
        return make_parsed_http_date(wire_year, month, day, hour, minute, second, name, ignore_case);
    }
    if (!rfc850_reference) {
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
    auto year = upper_year - upper_year % 100 + wire_year;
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
    if (wire_year == 0 && month == 2 && day == 29) {
        year -= year % 400;
    }
    return make_parsed_http_date(year, month, day, hour, minute, second, name, ignore_case);
}

// RFC 9110 §5.6.7 imports RFC 5322's minimum year for HTTP dates.
constexpr auto http_date_first_second = detail::utc_year_start(1900);

void write_clock(std::span<char, 8> output, unsigned hour, unsigned minute, unsigned second) noexcept {
    detail::write_padded_decimal(output.first<2>(), hour);
    output[2] = ':';
    detail::write_padded_decimal(output.subspan<3, 2>(), minute);
    output[5] = ':';
    detail::write_padded_decimal(output.last<2>(), second);
}

// An out-of-range date leaves the output untouched. Use fixed English names
// independently of the process locale (RFC 9110 §5.6.7).
[[nodiscard]] bool write_utc_wire_date(std::span<char, http_imf_fixdate_size> output, std::time_t value) noexcept {
    const auto utc = detail::http_utc_tm(value, http_date_first_second, detail::utc_year_start(10000));
    if (!utc) {
        return false;
    }
    std::memcpy(output.data(), http_weekday_names[static_cast<std::size_t>(utc->tm_wday)].data(), 3);
    std::memcpy(output.data() + 3, ", ", 2);
    detail::write_padded_decimal(output.subspan<5, 2>(), static_cast<unsigned>(utc->tm_mday));
    output[7] = ' ';
    std::memcpy(output.data() + 8, detail::http_month_names[static_cast<std::size_t>(utc->tm_mon)].data(), 3);
    output[11] = ' ';
    detail::write_padded_decimal(output.subspan<12, 4>(), static_cast<unsigned>(utc->tm_year + 1900));
    output[16] = ' ';
    write_clock(output.subspan<17, 8>(), static_cast<unsigned>(utc->tm_hour), static_cast<unsigned>(utc->tm_min), static_cast<unsigned>(utc->tm_sec));
    std::memcpy(output.data() + 25, " GMT", 4);
    return true;
}

}  // namespace

bool detail::http_date_minute_elapsed(const parsed_http_date& start, const parsed_http_date& end) noexcept {
    using namespace std::chrono;
    const sys_seconds first{seconds{start.seconds_}};
    const sys_seconds last{seconds{end.seconds_}};
    const auto elapsed = last - first;
    // POSIX folds :60 into midnight. Only a 59-second difference can
    // cross the threshold, and only if the interval includes that leap.
    if (elapsed != seconds{59}) {
        return elapsed >= minutes{1};
    }
    const auto midnight = floor<days>(last);
    return start.leap_second_ || (!end.leap_second_ && first < midnight && follows_positive_leap_second(midnight));
}

int detail::http_month_number(std::string_view value, bool ignore_case) noexcept {
    if (value.size() != 3) {
        return 0;
    }
    for (std::size_t i = 0; i < http_month_names.size(); ++i) {
        if (http_date_text_equals(http_month_names[i], value, ignore_case)) {
            return static_cast<int>(i) + 1;
        }
    }
    return 0;
}

bool detail::valid_generated_http_date(std::string_view value) noexcept {
    return value.size() == http_imf_fixdate_size && value.substr(3, 2) == ", " && !is_http_ows_char(value[6]) && value[7] == ' ' && value[11] == ' ' && value[16] == ' ' && value.ends_with(" GMT") && parse_zoned_date(value.substr(0, 3), value.substr(5, 11), value.substr(17, 8), false, std::nullopt).has_value();
}

std::optional<std::array<char, http_imf_fixdate_size>> format_http_date(std::time_t value) noexcept {
    std::optional<std::array<char, http_imf_fixdate_size>> output(std::in_place);
    if (!write_utc_wire_date(*output, value)) {
        return std::nullopt;
    }
    return output;
}

std::string_view detail::format_http_date_header_line(std::array<char, http_date_header_line_size>& storage, std::optional<std::time_t> generated_date) noexcept {
    constexpr std::string_view prefix = "Date: ";
    constexpr std::string_view suffix = "\r\n";
    const auto date_bytes = std::span(storage).subspan<prefix.size(), http_imf_fixdate_size>();
    if (!generated_date || !write_utc_wire_date(date_bytes, *generated_date)) {
        return {};
    }
    std::memcpy(storage.data(), prefix.data(), prefix.size());
    std::memcpy(storage.data() + prefix.size() + date_bytes.size(), suffix.data(), suffix.size());
    return {storage.data(), storage.size()};
}

std::optional<detail::parsed_http_date> detail::parse_http_date_fields(std::string_view value, std::optional<std::time_t> rfc850_reference, http_date_case casing) noexcept {
    const bool ignore_case = casing == http_date_case::ascii_insensitive;
    value = http_trim_ows(value);
    constexpr std::string_view shortest = "6 Nov 1994 08:49UT";
    if (value.size() < shortest.size()) {
        return std::nullopt;
    }
    // A forwarded Internet Message Format date may omit the weekday and comma together.
    std::string_view name;
    if (value.front() < '0' || value.front() > '9') {
        // Bound the weekday, not the whitespace between date components.
        constexpr std::string_view longest_prefix = "Wednesday,";
        const auto end = value[3] == ',' ? 3U : value.substr(0, longest_prefix.size()).find_first_of(", \t");
        if (end == std::string_view::npos) {
            return std::nullopt;
        }
        name = value.substr(0, end);
        value.remove_prefix(end);
        detail::skip_http_ows(value);
        if (!value.starts_with(',')) {
            return name.size() == 3 ? parse_asctime_date(name, value, ignore_case) : std::nullopt;
        }
        value.remove_prefix(1);
        if (name.empty() || value.size() < shortest.size()) {
            return std::nullopt;
        }
    }
    // RFC 5322 §4.3 and erratum 6639: only named zones may abut the clock.
    const auto zone = value.substr(value.size() - 3);
    if (http_date_text_equals(zone, "GMT", ignore_case) || http_date_text_equals(zone, "UTC", ignore_case)) {
        value.remove_suffix(3);
    } else if (http_date_text_equals(zone.substr(1), "UT", ignore_case)) {
        value.remove_suffix(2);
    } else {
        // Also accept RFC 3339-style zero offsets on receipt, never local time.
        const auto zero = zone == ":00" ? std::string_view{"00:00"} : std::string_view{"0000"};
        const auto sign = value.size() - zero.size() - 1;
        if (!is_http_ows_char(value[sign - 1]) || (value[sign] != '+' && value[sign] != '-') || !value.ends_with(zero)) {
            return std::nullopt;
        }
        value = value.substr(0, sign);
    }
    // RFC 5322 §3.3 allows forwarded mail dates to omit seconds.
    const auto body = http_trim_ows(value);
    if (body.size() < 14) {
        return std::nullopt;
    }
    const auto width = body[body.size() - 6] == ':' ? 8U : 5U;
    if (!is_http_ows_char(body[body.size() - width - 1])) {
        return std::nullopt;
    }
    return parse_zoned_date(name, http_trim_ows(body.substr(0, body.size() - width - 1)), body.substr(body.size() - width), ignore_case, rfc850_reference);
}

std::string_view detail::limit_http_last_modified(std::string_view modified, std::string_view date) noexcept {
    if (date.size() != http_imf_fixdate_size || date == modified) {
        return modified;
    }
    const auto origin = parse_http_date_fields(date, std::nullopt);
    const auto last = parse_http_date_fields(modified, std::nullopt);
    if (origin && last && *last > *origin) {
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
    if (value.size() < 20 || (value[10] != 'T' && value[10] != 't' && value[10] != ' ')) {
        return std::nullopt;
    }
    const auto date = try_parse_civil_date(value.substr(0, civil_date_wire_size));
    int hour = 0;
    int minute = 0;
    int second = 0;
    if (!date || !parse_clock(value.substr(11, 8), hour, minute, second) || hour > 23 || minute > 59 || second > 60) {
        return std::nullopt;
    }
    auto tail = value.substr(19);
    int tz_offset_seconds = 0;
    if (tail.back() == 'Z' || tail.back() == 'z') {
        tail.remove_suffix(1);
    } else {
        if (tail.size() < 6) {
            return std::nullopt;
        }
        const auto zone = tail.substr(tail.size() - 6);
        int tz_hour = 0;
        int tz_minute = 0;
        if ((zone.front() != '+' && zone.front() != '-') || zone[3] != ':' || !detail::parse_fixed_digits(zone, 1, 2, tz_hour) || !detail::parse_fixed_digits(zone, 4, 2, tz_minute) || tz_hour > 23 || tz_minute > 59) {
            return std::nullopt;
        }
        tz_offset_seconds = (tz_hour * 3600 + tz_minute * 60) * (zone.front() == '-' ? -1 : 1);
        tail.remove_suffix(zone.size());
    }
    int subsecond_micros = 0;
    if (!tail.empty()) {
        if (tail.front() != '.' || tail.size() == 1) {
            return std::nullopt;
        }
        tail.remove_prefix(1);
        // RFC 3339 §5.6 permits arbitrary precision. Validate even the discarded digits.
        const auto digits = std::min<std::size_t>(tail.size(), 6);
        if (!detail::parse_fixed_digits(tail, 0, digits, subsecond_micros) || !std::ranges::all_of(tail.substr(digits), [](char ch) {
            return ch >= '0' && ch <= '9';
        })) {
            return std::nullopt;
        }
        for (auto i = digits; i < 6; ++i) {
            subsecond_micros *= 10;
        }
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
    const std::chrono::hh_mm_ss clock{value - dp};
    detail::write_civil_date(output.first<civil_date_wire_size>(), std::chrono::year_month_day{dp});
    output[10] = 'T';
    write_clock(output.subspan<11, 8>(), static_cast<unsigned>(clock.hours().count()), static_cast<unsigned>(clock.minutes().count()), static_cast<unsigned>(clock.seconds().count()));
    std::size_t size = 19;
    if (precision != rfc3339_subsecond_precision::seconds) {
        output[size++] = '.';
        const bool millis = precision == rfc3339_subsecond_precision::milliseconds;
        const auto digits = millis ? 3U : 6U;
        const auto micros = static_cast<unsigned>(clock.subseconds().count());
        detail::write_padded_decimal(output.subspan(size, digits), millis ? micros / 1000 : micros);
        size += digits;
    }
    output[size++] = 'Z';
    return std::string_view(output.data(), size);
}

std::optional<std::string> format_rfc3339_utc(std::chrono::sys_time<std::chrono::microseconds> value, rfc3339_subsecond_precision precision) {
    std::array<char, rfc3339_utc_max_size> buffer;
    const auto formatted = format_rfc3339_utc_to(value, buffer, precision);
    if (!formatted.has_value()) {
        return std::nullopt;
    }
    return std::string(*formatted);
}

}  // namespace ruvia
