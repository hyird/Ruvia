#pragma once

#include <array>
#include <chrono>
#include <ctime>
#include <optional>
#include <span>
#include <string_view>

#include "ruvia/detail/civil_date.h"
#include "ruvia/http_date.h"

namespace ruvia::detail {

struct parsed_http_date;

[[nodiscard]] bool http_date_minute_elapsed(const parsed_http_date& start, const parsed_http_date& end) noexcept;

// IMF-fixdate month names (RFC 9110 section 5.6.7), in calendar order.
inline constexpr std::array<std::string_view, 12> http_month_names{"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};

// Calendar month (1..12), or zero for an unknown abbreviation.
[[nodiscard]] int http_month_number(std::string_view value, bool ignore_case) noexcept;

// Seconds since the epoch for UTC civil fields, or no value for an invalid
// calendar date, out-of-range clock fields or a time_t overflow. A second of 60
// is accepted as the leap second and counts into the following minute.
[[nodiscard]] std::optional<std::time_t> http_civil_to_time_t(int year, int month, int day, int hour, int minute, int second) noexcept;

[[nodiscard]] bool valid_generated_http_date(std::string_view value) noexcept;

// A forwarded Date need not be IMF-fixdate. Keep the generated validator
// in writer-owned storage at its measured wire width (RFC 9110 §8.8.2.1).
using http_date_buffer = std::array<char, http_imf_fixdate_size>;
[[nodiscard]] std::string_view limit_http_last_modified(std::string_view modified, std::string_view date, http_date_buffer& storage) noexcept;

// Wire width of a generated "Date: <IMF-fixdate>\r\n" header field line.
inline constexpr std::size_t http_date_header_line_size = 6 + http_imf_fixdate_size + 2;

// Formats "Date: <value>\r\n" into `storage` for `generated_date`, or returns an
// empty view when no timestamp is supplied or outside the wire year range.
[[nodiscard]] std::string_view format_http_date_header_line(std::array<char, http_date_header_line_size>& storage, std::optional<std::time_t> generated_date) noexcept;

}  // namespace ruvia::detail
