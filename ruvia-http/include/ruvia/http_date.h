#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <optional>
#include <span>
#include <string>
#include <string_view>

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
// invalid. Coarser sys_time types (seconds, milliseconds) convert implicitly.
[[nodiscard]] std::optional<std::string_view> format_rfc3339_utc_to(std::chrono::sys_time<std::chrono::microseconds> value, std::span<char, rfc3339_utc_max_size> output RUVIA_LIFETIMEBOUND, rfc3339_subsecond_precision precision = rfc3339_subsecond_precision::seconds) noexcept;

// Owning counterpart of format_rfc3339_utc_to().
[[nodiscard]] std::optional<std::string> format_rfc3339_utc(std::chrono::sys_time<std::chrono::microseconds> value, rfc3339_subsecond_precision precision = rfc3339_subsecond_precision::seconds);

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
