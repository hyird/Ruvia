#pragma once

#include <array>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <limits>
#include <optional>
#include <ratio>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>

#include "ruvia/borrowed_text.h"

namespace ruvia {
// Wire width of an RFC 9110 IMF-fixdate, e.g. "Sun, 06 Nov 1994 08:49:37 GMT".
inline constexpr std::size_t http_imf_fixdate_size = 29;

// RFC 9110 IMF-fixdate, or no value if the timestamp cannot be represented.
// The fixed-size result contains the 29 wire bytes without a terminator.
[[nodiscard]] std::optional<std::array<char, http_imf_fixdate_size>> format_http_date(std::time_t value) noexcept;

// Parse an HTTP-date (RFC 9110 §5.6.7: IMF-fixdate / RFC 850 / asctime).
// Obsolete two-digit-year RFC 850 dates require `rfc850_reference` for the
// rolling 50-year future cutoff; when omitted, RFC 850 inputs return nullopt.
[[nodiscard]] std::optional<std::time_t> parse_http_date(std::string_view value, std::optional<std::time_t> rfc850_reference = std::nullopt) noexcept;

// Fractional-second width emitted by format_rfc3339_utc() / format_rfc3339_utc_to().
enum class rfc3339_subsecond_precision : std::uint8_t {
    seconds = 0,
    milliseconds = 3,
    microseconds = 6,
};

// Maximum wire width of a 4-digit-year RFC 3339 UTC timestamp with
// microsecond precision: "YYYY-MM-DDTHH:MM:SS.ffffffZ" (27 bytes).
inline constexpr std::size_t rfc3339_utc_max_size = 27;

// Parses an RFC 3339 date-time (UTC 'Z'/'z' or explicit ±HH:MM offset). A
// fractional part may contain any positive number of digits; the result is
// floored to UTC microseconds. Announced positive leap seconds map to the
// last microsecond before the following UTC midnight, as in utc_clock::to_sys.
// Returns std::nullopt for invalid input.
[[nodiscard]] std::optional<std::chrono::sys_time<std::chrono::microseconds>> parse_rfc3339_utc(std::string_view value) noexcept;

// Formats a UTC timestamp in RFC 3339 form ("YYYY-MM-DDTHH:MM:SS[.fff[fff]]Z")
// with 0, 3 or 6 fractional digits into `output` without allocating. Returns
// std::nullopt when `value` falls outside years 0000..9999 or `precision` is
// invalid. Coarser sys_time types are range-checked in their source domain
// before scaling to microseconds.
[[nodiscard]] std::optional<std::string_view> format_rfc3339_utc_to(std::chrono::sys_time<std::chrono::microseconds> value, std::span<char, rfc3339_utc_max_size> output RUVIA_LIFETIMEBOUND, rfc3339_subsecond_precision precision = rfc3339_subsecond_precision::seconds) noexcept;

// Owning counterpart of format_rfc3339_utc_to().
[[nodiscard]] std::optional<std::string> format_rfc3339_utc(std::chrono::sys_time<std::chrono::microseconds> value, rfc3339_subsecond_precision precision = rfc3339_subsecond_precision::seconds);

namespace detail {

template <typename duration_type>
[[nodiscard]] constexpr std::optional<std::chrono::sys_time<std::chrono::microseconds>> try_rfc3339_microseconds(std::chrono::sys_time<duration_type> value) noexcept {
    using microseconds = std::chrono::microseconds;
    using comparison_rep = std::common_type_t<typename duration_type::rep, microseconds::rep, std::intmax_t>;
    constexpr auto first_day = std::chrono::sys_days{std::chrono::year{0} / std::chrono::January / 1};
    constexpr auto end_day = std::chrono::sys_days{std::chrono::year{10000} / std::chrono::January / 1};
    constexpr auto first_us = microseconds(first_day.time_since_epoch()).count();
    constexpr auto last_us = microseconds(end_day.time_since_epoch()).count() - 1;
    constexpr auto tick_us = std::ratio_divide<typename duration_type::period, microseconds::period>::num;
    const auto ticks = static_cast<comparison_rep>(value.time_since_epoch().count());

    // Accepted source ticks are whole microseconds. Truncating the negative
    // lower bound rounds it up, and truncating the positive upper bound rounds it down.
    if constexpr (!std::numeric_limits<comparison_rep>::is_specialized || std::numeric_limits<comparison_rep>::is_signed) {
        if (ticks < static_cast<comparison_rep>(first_us / tick_us)) {
            return std::nullopt;
        }
    }
    if (ticks > static_cast<comparison_rep>(last_us / tick_us)) {
        return std::nullopt;
    }
    return std::chrono::sys_time<microseconds>(value);
}

}  // namespace detail

template <typename duration_type>
    requires(!std::same_as<duration_type, std::chrono::microseconds> && std::convertible_to<std::chrono::sys_time<duration_type>, std::chrono::sys_time<std::chrono::microseconds>>)
[[nodiscard]] inline std::optional<std::string_view> format_rfc3339_utc_to(std::chrono::sys_time<duration_type> value, std::span<char, rfc3339_utc_max_size> output RUVIA_LIFETIMEBOUND, rfc3339_subsecond_precision precision = rfc3339_subsecond_precision::seconds) noexcept {
    const auto bounded = detail::try_rfc3339_microseconds(value);
    if (!bounded.has_value()) {
        return std::nullopt;
    }
    return format_rfc3339_utc_to(*bounded, output, precision);
}

template <typename duration_type>
    requires(!std::same_as<duration_type, std::chrono::microseconds> && std::convertible_to<std::chrono::sys_time<duration_type>, std::chrono::sys_time<std::chrono::microseconds>>)
[[nodiscard]] inline std::optional<std::string> format_rfc3339_utc(std::chrono::sys_time<duration_type> value, rfc3339_subsecond_precision precision = rfc3339_subsecond_precision::seconds) {
    const auto bounded = detail::try_rfc3339_microseconds(value);
    if (!bounded.has_value()) {
        return std::nullopt;
    }
    return format_rfc3339_utc(*bounded, precision);
}

namespace detail {

// Parses exactly `count` ASCII digits at `offset`, the field shape shared by
// HTTP-date, RFC 3339 and civil-date text.
[[nodiscard]] constexpr bool parse_fixed_digits(std::string_view text, std::size_t offset, std::size_t count, int& out) noexcept {
    if (offset > text.size() || count > text.size() - offset) {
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

}  // namespace detail

// Fixed wire width of an ISO 8601 / RFC 3339 calendar date ("YYYY-MM-DD").
inline constexpr std::size_t civil_date_wire_size = 10;

// Parses a calendar date in exact "YYYY-MM-DD" wire form (years 0000..9999,
// valid month and day for that calendar year). Returns std::nullopt otherwise.
[[nodiscard]] constexpr std::optional<std::chrono::year_month_day> try_parse_civil_date(std::string_view text) noexcept {
    if (text.size() != civil_date_wire_size || text[4] != '-' || text[7] != '-') {
        return std::nullopt;
    }
    int year = 0;
    int month = 0;
    int day = 0;
    if (!detail::parse_fixed_digits(text, 0, 4, year) || !detail::parse_fixed_digits(text, 5, 2, month) || !detail::parse_fixed_digits(text, 8, 2, day)) {
        return std::nullopt;
    }
    const std::chrono::year_month_day date{std::chrono::year{year}, std::chrono::month{static_cast<unsigned>(month)}, std::chrono::day{static_cast<unsigned>(day)}};
    if (!date.ok()) {
        return std::nullopt;
    }
    return date;
}

}  // namespace ruvia
