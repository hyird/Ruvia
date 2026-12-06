#pragma once

#include <array>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <ctime>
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
// RFC 850 uses a rolling 50-year future cutoff. Returns std::nullopt if malformed.
[[nodiscard]] std::optional<std::time_t> parse_http_date(std::string_view value) noexcept;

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
// floored to UTC microseconds. Returns std::nullopt for invalid input.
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
    constexpr auto first_day = std::chrono::sys_days{std::chrono::year{0} / std::chrono::January / 1};
    constexpr auto end_day = std::chrono::sys_days{std::chrono::year{10000} / std::chrono::January / 1};
    if constexpr (std::ratio_less_equal_v<typename duration_type::period, std::chrono::days::period>) {
        // Divide in the source domain rather than multiplying an extreme count.
        const auto dp = std::chrono::floor<std::chrono::days>(value);
        if (dp < first_day || dp >= end_day) {
            return std::nullopt;
        }
    } else {
        using rep = typename duration_type::rep;
        constexpr auto min_bound = std::chrono::ceil<duration_type>(first_day);
        constexpr auto max_bound = std::chrono::floor<duration_type>(end_day);
        if constexpr (std::is_signed_v<rep>) {
            const auto dp = std::chrono::duration_cast<std::chrono::duration<long double, std::chrono::days::period>>(value.time_since_epoch());
            if (dp.count() < static_cast<long double>(first_day.time_since_epoch().count()) || dp.count() >= static_cast<long double>(end_day.time_since_epoch().count())) {
                return std::nullopt;
            }
        } else if (value < min_bound || value >= max_bound) {
            return std::nullopt;
        }
    }
    return std::chrono::floor<std::chrono::microseconds>(value);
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
}  // namespace ruvia
