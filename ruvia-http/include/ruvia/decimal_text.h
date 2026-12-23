#pragma once

#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>

#include "ruvia/borrowed_text.h"

namespace ruvia {

namespace detail {
template <typename t_type>
concept parsed_integer = std::integral<t_type> && !std::same_as<std::remove_cv_t<t_type>, bool> && !std::same_as<std::remove_cv_t<t_type>, char> && !std::same_as<std::remove_cv_t<t_type>, wchar_t> && !std::same_as<std::remove_cv_t<t_type>, char8_t> && !std::same_as<std::remove_cv_t<t_type>, char16_t> && !std::same_as<std::remove_cv_t<t_type>, char32_t>;

#if defined(__APPLE__)
template <std::floating_point number_type>
[[nodiscard]] std::errc parse_darwin_decimal(std::string_view text, number_type& value) noexcept;
#endif

// Only a complete decimal can be out of range. A suffix always makes the
// input invalid, including when its numeric prefix overflows.
template <typename number_type>
    requires(parsed_integer<number_type> || std::floating_point<number_type>)
[[nodiscard]] std::errc parse_decimal_value(std::string_view text, number_type& value) noexcept {
    if (text.empty()) {
        return std::errc::invalid_argument;
    }
    // Apple Silicon uses binary64 for long double, but libc++ only provides
    // floating-point from_chars overloads for float and double.
    using limits = std::numeric_limits<number_type>;
    using double_limits = std::numeric_limits<double>;
    constexpr bool same_as_double = std::same_as<number_type, long double> && limits::digits == double_limits::digits && limits::min_exponent == double_limits::min_exponent && limits::max_exponent == double_limits::max_exponent;
    std::conditional_t<same_as_double, double, number_type> parsed{};
    const auto* last = text.data() + text.size();
#if defined(__APPLE__)
    // Availability depends on both the SDK and the deployment target.
    if constexpr (!requires { std::from_chars(text.data(), last, parsed); }) {
        return parse_darwin_decimal(text, value);
    } else
#endif
    {
        const auto [end, error] = std::from_chars(text.data(), last, parsed);
        if (end != last || error != std::errc{}) {
            return end == last ? error : std::errc::invalid_argument;
        }
        if constexpr (std::floating_point<number_type>) {
            if (!std::isfinite(parsed)) {
                return std::errc::invalid_argument;
            }
        }
        value = parsed;
        return {};
    }
}

// Writes exactly the requested number of low decimal digits, including leading zeros.
inline void write_padded_decimal(std::span<char> output, std::uint64_t value) noexcept {
    for (auto i = output.size(); i != 0; --i) {
        output[i - 1] = static_cast<char>('0' + value % 10U);
        value /= 10U;
    }
}
}  // namespace detail

// The single strict decimal integer parser: no value for empty input,
// whitespace, a leading '+', trailing characters or a value out of range. A
// leading '-' is accepted only for signed integers, so an unsigned result is
// exactly 1*DIGIT.
template <detail::parsed_integer t_type>
[[nodiscard]] constexpr std::optional<t_type> parse_integer(std::string_view text) noexcept {
    using value_type = std::remove_cv_t<t_type>;
    if (std::is_constant_evaluated()) {
        if (text.empty()) {
            return std::nullopt;
        }
        // Integer from_chars is not constexpr in C++20. Accumulate the
        // magnitude so the most negative signed value never needs negating.
        const bool negative = std::is_signed_v<value_type> && text.front() == '-';
        if (negative) {
            text.remove_prefix(1);
            if (text.empty()) {
                return std::nullopt;
            }
        }
        using magnitude_type = std::make_unsigned_t<value_type>;
        const magnitude_type limit = static_cast<magnitude_type>((std::numeric_limits<value_type>::max)()) + negative;
        magnitude_type magnitude = 0;
        for (const char c : text) {
            if (c < '0' || c > '9') {
                return std::nullopt;
            }
            const auto digit = static_cast<magnitude_type>(c - '0');
            if (magnitude > (limit - digit) / 10) {
                return std::nullopt;
            }
            magnitude = static_cast<magnitude_type>(magnitude * 10 + digit);
        }
        return static_cast<value_type>(negative ? magnitude_type{0} - magnitude : magnitude);
    }
    value_type value{};
    if (detail::parse_decimal_value(text, value) != std::errc{}) {
        return std::nullopt;
    }
    return value;
}

// Parse a complete, finite decimal floating-point value without trimming.
template <std::floating_point number_type>
    requires std::same_as<number_type, std::remove_cv_t<number_type>>
[[nodiscard]] std::optional<number_type> parse_finite_float(std::string_view text) noexcept {
    number_type value{};
    if (detail::parse_decimal_value(text, value) != std::errc{}) {
        return std::nullopt;
    }
    return value;
}

// The single saturating addition for sizes, counters and durations: the sum,
// or the type's maximum when the sum would wrap.
template <std::unsigned_integral value_type>
[[nodiscard]] constexpr value_type saturating_add(value_type left, value_type right) noexcept {
    constexpr auto maximum = (std::numeric_limits<value_type>::max)();
    return left > maximum - right ? maximum : static_cast<value_type>(left + right);
}

// Appends one decimal digit (0-9) to `value`, which must not exceed
// `maximum`; the result saturates at `maximum`. Streaming parsers that cannot
// hand the whole number to parse_saturating_decimal() step with this.
[[nodiscard]] constexpr std::uint64_t accumulate_decimal_digit(std::uint64_t value, unsigned digit, std::uint64_t maximum = (std::numeric_limits<std::uint64_t>::max)()) noexcept {
    return digit > maximum || value > (maximum - digit) / 10 ? maximum : value * 10 + digit;
}

namespace detail {

struct bounded_decimal final {
    std::uint64_t value_;
    bool saturated_;
};

// An exact maximum is not saturation, even at UINT64_MAX.
[[nodiscard]] inline std::optional<bounded_decimal> parse_bounded_decimal(std::string_view digits, std::uint64_t maximum) noexcept {
    if (digits.empty()) {
        return std::nullopt;
    }
    std::uint64_t value = 0;
    const auto* last = digits.data() + digits.size();
    const auto [end, error] = std::from_chars(digits.data(), last, value);
    if (end != last || (error != std::errc{} && error != std::errc::result_out_of_range)) {
        return std::nullopt;
    }
    const bool saturated = error == std::errc::result_out_of_range || value > maximum;
    return bounded_decimal{.value_ = saturated ? maximum : value, .saturated_ = saturated};
}

}  // namespace detail

// The single parser for 1*DIGIT fields whose overflow clamps to a bound
// (delta-seconds, byte-range positions): no value for empty
// input or any non-digit byte, otherwise the number saturated at `maximum`.
[[nodiscard]] constexpr std::optional<std::uint64_t> parse_saturating_decimal(std::string_view digits, std::uint64_t maximum = (std::numeric_limits<std::uint64_t>::max)()) noexcept {
    if (!std::is_constant_evaluated()) {
        const auto parsed = detail::parse_bounded_decimal(digits, maximum);
        return parsed ? std::optional(parsed->value_) : std::nullopt;
    }
    if (digits.empty()) {
        return std::nullopt;
    }
    std::uint64_t value = 0;
    for (const char c : digits) {
        if (c < '0' || c > '9') {
            return std::nullopt;
        }
        value = accumulate_decimal_digit(value, static_cast<unsigned>(c - '0'), maximum);
    }
    return value;
}

// Longest decimal form of a 64-bit integer: the 20 digits of the largest
// std::uint64_t (18446744073709551615), or the sign plus the 19 digits of the
// most negative std::int64_t.
inline constexpr std::size_t max_decimal_size = 20;

[[nodiscard]] constexpr std::size_t decimal_size(std::uint64_t value) noexcept {
    constexpr std::array<std::uint64_t, max_decimal_size> powers_of_10{
        1ULL,
        10ULL,
        100ULL,
        1000ULL,
        10000ULL,
        100000ULL,
        1000000ULL,
        10000000ULL,
        100000000ULL,
        1000000000ULL,
        10000000000ULL,
        100000000000ULL,
        1000000000000ULL,
        10000000000000ULL,
        100000000000000ULL,
        1000000000000000ULL,
        10000000000000000ULL,
        100000000000000000ULL,
        1000000000000000000ULL,
        10000000000000000000ULL,
    };
    const auto non_zero = value | 1ULL;
    const auto approx = (static_cast<unsigned>(std::bit_width(non_zero)) * 1233U) >> 12U;
    return static_cast<std::size_t>(approx + 1U) - static_cast<std::size_t>(non_zero < powers_of_10[approx]);
}

// The single integer formatter: writes the decimal form of `value` at the start
// of `output` and returns that prefix. Signed types keep their sign; every
// width is widened to 64 bits first. Writers that measured an exact slice with
// decimal_size() copy the result instead of formatting in place, so no pointer
// past the slice is ever formed.
template <detail::parsed_integer integer_type>
[[nodiscard]] inline std::string_view format_decimal(std::span<char, max_decimal_size> output RUVIA_LIFETIMEBOUND, integer_type value) noexcept {
    char* end = nullptr;
    if constexpr (std::signed_integral<integer_type>) {
        if constexpr (sizeof(integer_type) <= sizeof(std::int32_t)) {
            end = std::to_chars(output.data(), output.data() + output.size(), static_cast<std::int32_t>(value)).ptr;
        } else {
            end = std::to_chars(output.data(), output.data() + output.size(), static_cast<std::int64_t>(value)).ptr;
        }
    } else {
        if constexpr (sizeof(integer_type) <= sizeof(std::uint32_t)) {
            end = std::to_chars(output.data(), output.data() + output.size(), static_cast<std::uint32_t>(value)).ptr;
        } else {
            end = std::to_chars(output.data(), output.data() + output.size(), static_cast<std::uint64_t>(value)).ptr;
        }
    }
    return {output.data(), static_cast<std::size_t>(end - output.data())};
}

template <detail::parsed_integer integer_type>
inline void append_decimal(std::string& output, integer_type value) {
    std::array<char, max_decimal_size> digits;
    output.append(format_decimal(digits, value));
}

// Append the shortest decimal form of an arithmetic value; `error_message` is
// thrown as std::logic_error if formatting fails. Integers go through
// append_decimal(), which cannot fail.
template <typename number_type>
    requires(detail::parsed_integer<number_type> || std::floating_point<number_type>)
void append_number(std::string& output, number_type value, [[maybe_unused]] const char* error_message) {
    if constexpr (detail::parsed_integer<number_type>) {
        append_decimal(output, value);
    } else {
        std::array<char, 64> buffer;
        const auto [ptr, ec] = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
        if (ec != std::errc{}) {
            throw std::logic_error(error_message);
        }
        output.append(buffer.data(), static_cast<std::size_t>(ptr - buffer.data()));
    }
}

// Floating-point variant that rejects NaN and infinities with
// std::invalid_argument before touching `output`.
template <std::floating_point number_type>
void append_finite_number(std::string& output, number_type value, const char* finite_error_message, const char* format_error_message) {
    if (!std::isfinite(value)) {
        throw std::invalid_argument(finite_error_message);
    }
    append_number(output, value, format_error_message);
}

}  // namespace ruvia
