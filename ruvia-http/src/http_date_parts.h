#pragma once

#include <array>
#include <ctime>
#include <optional>
#include <string_view>

#include "ruvia/http_date.h"

namespace ruvia::detail {

// IMF-fixdate month names (RFC 9110 section 5.6.7), in calendar order.
inline constexpr std::array<std::string_view, 12> http_month_names{"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};

// Seconds since the epoch for UTC civil fields, or no value for an invalid
// calendar date, out-of-range clock fields or a time_t overflow. A second of 60
// is accepted as the leap second and counts into the following minute.
[[nodiscard]] std::optional<std::time_t> http_civil_to_time_t(int year, int month, int day, int hour, int minute, int second) noexcept;

// Cookie Expires uses the same wire layout as IMF-fixdate, but RFC 6265
// section 5.1.1 allows years as early as 1601.
[[nodiscard]] std::optional<std::array<char, http_imf_fixdate_size>> format_cookie_expires(std::time_t value) noexcept;

// The three accepted HTTP-date grammars delimit the second with a space.
// Compare this bit only after validation: time_t normalizes :60 into :00.
[[nodiscard]] constexpr bool http_date_uses_leap_second(std::string_view parsed_date) noexcept {
    return parsed_date.find(":60 ") != std::string_view::npos;
}

// Cache freshness accepts ASCII case variations (RFC 9111 section 4.2).
[[nodiscard]] std::optional<std::time_t> parse_http_cache_date(std::string_view value) noexcept;

// Full "Date: <value>\r\n" line for the current second, for HTTP/1 text response
// heads. Empty when the clock reports failure (-1) or a date outside the
// four-digit wire year range.
[[nodiscard]] std::string_view cached_date_header() noexcept;

// Bare date value (no field name, no CRLF) for HTTP/2 and HTTP/3 headers.
[[nodiscard]] std::string_view cached_date_value() noexcept;

}  // namespace ruvia::detail
