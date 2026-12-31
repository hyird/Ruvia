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

// IMF-fixdate month names (RFC 9110 section 5.6.7), in calendar order.
inline constexpr std::array<std::string_view, 12> http_month_names{"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};

// Seconds since the epoch for UTC civil fields, or no value for an invalid
// calendar date, out-of-range clock fields or a time_t overflow. A second of 60
// is accepted as the leap second and counts into the following minute.
[[nodiscard]] std::optional<std::time_t> http_civil_to_time_t(int year, int month, int day, int hour, int minute, int second) noexcept;

// Cookie Expires uses the same wire layout as IMF-fixdate, but RFC 6265
// section 5.1.1 allows years as early as 1601.
[[nodiscard]] std::optional<std::array<char, http_imf_fixdate_size>> format_cookie_expires(std::time_t value) noexcept;

struct parsed_http_date final {
    // time_t normalizes :60 into the following minute; keep its wire identity.
    std::time_t seconds_;
    bool leap_second_;

    friend bool operator==(const parsed_http_date&, const parsed_http_date&) = default;
};

enum class http_date_case : bool {
    exact,
    ascii_insensitive,
};

// Cache freshness accepts ASCII case variations (RFC 9111 section 4.2).
[[nodiscard]] std::optional<parsed_http_date> parse_http_date_fields(std::string_view value, std::optional<std::time_t> rfc850_reference, http_date_case casing = http_date_case::exact) noexcept;

// RFC 9110 §8.8.2.1. Both generated fields use IMF-fixdate, so capping
// Last-Modified cannot change a field section's measured wire size.
[[nodiscard]] std::string_view limit_http_last_modified(std::string_view modified, std::string_view date) noexcept;

// Wire width of a generated "Date: <IMF-fixdate>\r\n" header field line.
inline constexpr std::size_t http_date_header_line_size = 6 + http_imf_fixdate_size + 2;

// Formats "Date: <value>\r\n" into `storage` for `generated_date`, or returns an
// empty view when no timestamp is supplied or outside the wire year range.
[[nodiscard]] std::string_view format_http_date_header_line(std::array<char, http_date_header_line_size>& storage, std::optional<std::time_t> generated_date) noexcept;

}  // namespace ruvia::detail
