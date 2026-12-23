#include <array>
#include <charconv>
#include <cmath>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string_view>
#include <system_error>
#include <xlocale.h>

#include "ruvia/decimal_text.h"

namespace ruvia::detail {

// Darwin's strto*_l needs a terminated string. Normalize a bounded prefix
// to integer digits and an exponent without allocating or reading past the
// caller's view. Every binary rounding midpoint has a terminating decimal
// expansion: even the smallest one has at most 1 + digits - min_exponent
// fractional places. One extra nonzero digit preserves which side we are on.
template <std::floating_point number_type>
std::errc parse_darwin_decimal(std::string_view text, number_type& value) noexcept {
    using limits = std::numeric_limits<number_type>;
    constexpr std::size_t max_digits = 2 * limits::digits - limits::min_exponent + 1;
    std::array<char, max_digits + max_decimal_size + 5> buffer;
    auto* out = buffer.data();
    const bool negative = text.starts_with('-');
    if (negative) {
        *out++ = '-';
        text.remove_prefix(1);
    }
    const auto* first = out;
    std::uint64_t positive = 0, negative_places = 0;
    bool fraction = false, has_digits = false, sticky = false;
    while (!text.empty()) {
        const char ch = text.front();
        if (ch == '.' && !fraction) {
            fraction = true;
        } else if (ch >= '0' && ch <= '9') {
            has_digits = true;
            if (out == first + max_digits) {
                positive += !fraction;
                sticky |= ch != '0';
            } else {
                negative_places += fraction;
                if (ch != '0' || out != first) {
                    *out++ = ch;
                }
            }
        } else {
            break;
        }
        text.remove_prefix(1);
    }
    if (!has_digits) {
        return std::errc::invalid_argument;
    }
    if (!text.empty()) {
        if (text.front() != 'e' && text.front() != 'E') {
            return std::errc::invalid_argument;
        }
        text.remove_prefix(1);
        const bool subtract = text.starts_with('-');
        if (subtract || text.starts_with('+')) {
            text.remove_prefix(1);
        }
        const auto exponent = parse_saturating_decimal(text);
        if (!exponent) {
            return std::errc::invalid_argument;
        }
        auto& places = subtract ? negative_places : positive;
        places = saturating_add(places, *exponent);
    }
    if (out == first) {
        value = negative ? -number_type{0} : number_type{0};
        return {};
    }
    if (sticky) {
        *out++ = '1';
        negative_places = saturating_add(negative_places, std::uint64_t{1});
    }
    *out++ = 'e';
    if (negative_places > positive) {
        *out++ = '-';
    }
    const auto magnitude = negative_places > positive ? negative_places - positive : positive - negative_places;
    const auto end = std::to_chars(out, out + max_decimal_size, magnitude).ptr;
    *end = '\0';

    number_type parsed;
    if constexpr (std::same_as<number_type, float>) {
        parsed = ::strtof_l(buffer.data(), nullptr, LC_C_LOCALE);
    } else if constexpr (std::same_as<number_type, double>) {
        parsed = ::strtod_l(buffer.data(), nullptr, LC_C_LOCALE);
    } else {
        parsed = ::strtold_l(buffer.data(), nullptr, LC_C_LOCALE);
    }
    if (!std::isfinite(parsed) || parsed == 0) {
        return std::errc::result_out_of_range;
    }
    value = parsed;
    return {};
}

template std::errc parse_darwin_decimal(std::string_view, float&) noexcept;
template std::errc parse_darwin_decimal(std::string_view, double&) noexcept;
template std::errc parse_darwin_decimal(std::string_view, long double&) noexcept;

}  // namespace ruvia::detail
