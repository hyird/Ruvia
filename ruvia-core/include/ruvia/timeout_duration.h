#pragma once

#include <bit>
#include <chrono>
#include <compare>
#include <concepts>
#include <cstdint>
#include <limits>
#include <ratio>
#include <type_traits>
#include <utility>

namespace ruvia {
namespace detail {

// Converts directly from the original count domain to the requested tick type.
// Integral counts up to uintmax_t width stay exact, rounding positive fractions
// upward and saturating at both bounds. Other conversions use long double;
// NaN maps to zero, infinities saturate.
template <typename target_type, typename rep_type, typename period_type>
[[nodiscard]] constexpr target_type saturating_tick_cast(std::chrono::duration<rep_type, period_type> value) noexcept {
    if constexpr (std::is_unsigned_v<typename target_type::rep> && !std::is_unsigned_v<rep_type>) {
        if (value.count() <= 0) {
            return target_type::zero();
        }
    }
    using factor = std::ratio_divide<period_type, typename target_type::period>;
    if constexpr (std::is_integral_v<rep_type> && std::numeric_limits<rep_type>::digits <= std::numeric_limits<std::uintmax_t>::digits && (factor::num == 1 || factor::den == 1)) {
        using count_type = std::conditional_t<std::is_signed_v<rep_type>, std::intmax_t, std::uintmax_t>;
        const auto raw = static_cast<count_type>(value.count());
        auto count = raw / factor::den;
        if constexpr (factor::den > 1) {
            if (raw > 0 && raw % factor::den != 0) {
                if (std::cmp_greater_equal(count, (target_type::max)().count() / factor::num)) {
                    return (target_type::max)();
                }
                ++count;
            }
        }
        if (std::cmp_greater(count, (target_type::max)().count() / factor::num)) {
            return (target_type::max)();
        }
        if (std::cmp_less(count, (target_type::min)().count() / factor::num)) {
            return (target_type::min)();
        }
        return target_type(static_cast<typename target_type::rep>(count) * factor::num);
    } else if constexpr (std::is_integral_v<rep_type> && std::numeric_limits<rep_type>::digits <= std::numeric_limits<std::uintmax_t>::digits) {
        using count_type = std::conditional_t<std::is_signed_v<rep_type>, std::intmax_t, std::uintmax_t>;
        using target_rep = typename target_type::rep;
        const bool negative = std::cmp_less(static_cast<count_type>(value.count()), 0);
        const auto raw = static_cast<std::uintmax_t>(value.count());
        const auto magnitude = negative ? std::uintmax_t{0} - raw : raw;
        const auto limit = negative ? std::uintmax_t{0} - static_cast<std::uintmax_t>((target_type::min)().count()) : static_cast<std::uintmax_t>((target_type::max)().count());
        constexpr auto numerator = static_cast<std::uintmax_t>(factor::num);
        constexpr auto denominator = static_cast<std::uintmax_t>(factor::den);
        const auto whole = magnitude / denominator;
        if (whole > limit / numerator) {
            return negative ? (target_type::min)() : (target_type::max)();
        }
        const auto integral = whole * numerator;
        const auto remainder = magnitude % denominator;
        std::uintmax_t fraction = 0;
        std::uintmax_t residue = 0;
        if (remainder <= (std::numeric_limits<std::uintmax_t>::max)() / numerator) {
            const auto product = remainder * numerator;
            fraction = product / denominator;
            residue = product % denominator;
        } else {
            // Divide the remainder product bitwise instead of overflowing it.
            // Each residue addition is below 2 * denominator <= UINTMAX_MAX.
            for (auto bit = std::bit_floor(numerator); bit != 0; bit >>= 1) {
                fraction *= 2;
                residue *= 2;
                if (residue >= denominator) {
                    residue -= denominator;
                    ++fraction;
                }
                if ((numerator & bit) != 0) {
                    residue += remainder;
                    if (residue >= denominator) {
                        residue -= denominator;
                        ++fraction;
                    }
                }
            }
        }
        if (!negative && residue != 0) {
            ++fraction;
        }
        if (fraction >= limit - integral) {
            return negative ? (target_type::min)() : (target_type::max)();
        }
        const auto ticks = static_cast<target_rep>(integral + fraction);
        if constexpr (std::is_signed_v<target_rep>) {
            if (negative) {
                return target_type(-ticks);
            }
        }
        return target_type(ticks);
    } else {
        // Discard this alternative for integral conversions so MSVC /WX does
        // not reject an emitted unreachable fallback.
        const auto input = static_cast<long double>(value.count());
        // Classify NaN before scaling: arithmetic that produces NaN is not
        // reliably usable in C++20 constant expressions.
        if (input != input) {
            return target_type::zero();
        }
        if constexpr (factor::num > 1) {
            // If the numerator multiplication could overflow long double,
            // even dividing by the largest ratio denominator cannot bring
            // the result back into the integral tick range.
            constexpr auto max_input = (std::numeric_limits<long double>::max)() / static_cast<long double>(factor::num);
            if (input >= max_input) {
                return (target_type::max)();
            }
            if (input <= -max_input) {
                return (target_type::min)();
            }
        }
        using wide_type = std::chrono::duration<long double, typename target_type::period>;
        const auto count = std::chrono::duration_cast<wide_type>(std::chrono::duration<long double, period_type>(input)).count();
        // Unit conversion may underflow before ceil sees the positive input.
        if (count == 0.0L && value.count() > 0) {
            return target_type(1);
        }
        const auto maximum = static_cast<long double>((target_type::max)().count());
        if (count >= maximum) {
            return (target_type::max)();
        }
        const auto minimum = static_cast<long double>((target_type::min)().count());
        if (count <= minimum) {
            return (target_type::min)();
        }
        // The checked conversion truncates toward zero. Advance only for a
        // positive fraction so this also works in C++20 constant expressions.
        auto ticks = static_cast<typename target_type::rep>(count);
        if (count > 0.0L && count > static_cast<long double>(ticks)) {
            ++ticks;
        }
        return target_type(ticks);
    }
}

}  // namespace detail

template <typename target_type = std::chrono::steady_clock::duration, typename rep_type, typename period_type>
[[nodiscard]] constexpr target_type saturating_duration_cast(std::chrono::duration<rep_type, period_type> value) noexcept {
    static_assert(std::is_integral_v<typename target_type::rep> && std::is_signed_v<typename target_type::rep>);
    return detail::saturating_tick_cast<target_type>(value);
}

// Public relative-time inputs retain their original representation until this
// boundary. Non-positive values remain available to each consumer's policy.
class timeout_duration final {
public:
    constexpr timeout_duration() noexcept = default;

    template <std::integral rep_type, typename period_type>
    constexpr timeout_duration(std::chrono::duration<rep_type, period_type> value) noexcept :
        value_(saturating_duration_cast<std::chrono::milliseconds>(value)) {}

    template <std::integral count_type>
    explicit constexpr timeout_duration(count_type milliseconds) noexcept :
        timeout_duration(std::chrono::duration<count_type, std::milli>(milliseconds)) {}

    [[nodiscard]] constexpr std::chrono::milliseconds value() const noexcept {
        return value_;
    }

    // Mixed comparisons must unwrap explicitly: rounding elapsed time here
    // could otherwise make a positive fractional millisecond expire early.
    template <typename left_type, typename right_type>
        requires std::same_as<std::remove_cvref_t<left_type>, timeout_duration> && std::same_as<std::remove_cvref_t<right_type>, timeout_duration>
    friend constexpr auto operator<=>(left_type&& left, right_type&& right) noexcept {
        return left.value_ <=> right.value_;
    }

    template <typename left_type, typename right_type>
        requires std::same_as<std::remove_cvref_t<left_type>, timeout_duration> && std::same_as<std::remove_cvref_t<right_type>, timeout_duration>
    friend constexpr bool operator==(left_type&& left, right_type&& right) noexcept {
        return left.value_ == right.value_;
    }

private:
    std::chrono::milliseconds value_{};
};

// `now + delay`, saturating: a non-positive delay yields `now`, and a sum
// past the clock's range yields time_point::max(). The one-argument form
// starts at steady_clock::now().
template <typename rep_type, typename period_type>
[[nodiscard]] inline std::chrono::steady_clock::time_point deadline_after(std::chrono::steady_clock::time_point now, std::chrono::duration<rep_type, period_type> delay) noexcept {
    using clock_type = std::chrono::steady_clock;
    using duration = clock_type::duration;
    using wide_duration = std::chrono::duration<std::uintmax_t, clock_type::period>;
    constexpr auto maximum = (clock_type::time_point::max)();
    constexpr auto max_ticks = static_cast<std::uintmax_t>((duration::max)().count());
    // A negative start can leave more room than the signed duration can hold.
    auto ticks = detail::saturating_tick_cast<wide_duration>(delay).count();
    const auto room = max_ticks - static_cast<std::uintmax_t>(now.time_since_epoch().count());
    if (ticks >= room) {
        return maximum;
    }
    if (ticks > max_ticks) {
        now += (duration::max)();
        ticks -= max_ticks;
    }
    return now + duration(static_cast<duration::rep>(ticks));
}

template <typename rep_type, typename period_type>
[[nodiscard]] inline std::chrono::steady_clock::time_point deadline_after(std::chrono::duration<rep_type, period_type> delay) noexcept {
    return deadline_after(std::chrono::steady_clock::now(), delay);
}

// Non-positive delays map to zero; positive delays round up to whole
// milliseconds and saturate at the representable maximum.
template <typename rep_type, typename period_type>
[[nodiscard]] constexpr std::chrono::milliseconds ceil_milliseconds(std::chrono::duration<rep_type, period_type> value) noexcept {
    if (value <= std::chrono::duration<rep_type, period_type>::zero()) {
        return std::chrono::milliseconds::zero();
    }
    return saturating_duration_cast<std::chrono::milliseconds>(value);
}

}  // namespace ruvia
