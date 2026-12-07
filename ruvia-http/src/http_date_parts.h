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
[[nodiscard]] std::optional<std::time_t> parse_http_cache_date(std::string_view value, std::optional<std::time_t> rfc850_reference = std::nullopt) noexcept;

// Wire width of a generated "Date: <IMF-fixdate>\r\n" header field line.
inline constexpr std::size_t http_date_header_line_size = 6 + http_imf_fixdate_size + 2;

// Formats "Date: <value>\r\n" into `storage` for `generated_date`, or returns an
// empty view when no timestamp is supplied or outside the wire year range.
[[nodiscard]] std::string_view format_http_date_header_line(std::array<char, http_date_header_line_size>& storage, std::optional<std::time_t> generated_date) noexcept;

}  // namespace ruvia::detail
