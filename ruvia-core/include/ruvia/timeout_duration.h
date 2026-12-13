#pragma once

#include <bit>
#include <chrono>
#include <compare>
#include <concepts>
#include <cstdint>
#include <limits>
#include <numeric>
#include <type_traits>

namespace ruvia {

template <typename rep_type>
concept duration_rep =
    (std::integral<rep_type> || std::floating_point<rep_type>) &&
    !std::same_as<std::remove_cv_t<rep_type>, bool> &&
    !std::same_as<std::remove_cv_t<rep_type>, char> &&
    !std::same_as<std::remove_cv_t<rep_type>, wchar_t> &&
    !std::same_as<std::remove_cv_t<rep_type>, char8_t> &&
    !std::same_as<std::remove_cv_t<rep_type>, char16_t> &&
    !std::same_as<std::remove_cv_t<rep_type>, char32_t>;

namespace detail {

// A count times the two numerator factors needs at most three uintmax_t
// words. Keep these operations on the uncommon oversized-ratio path.
struct duration_product final {
    std::uintmax_t high_{};
    std::uintmax_t middle_{};
    std::uintmax_t low_{};

    constexpr auto operator<=>(const duration_product&) const noexcept = default;

    constexpr void shift_left() noexcept {
        constexpr auto top = std::numeric_limits<std::uintmax_t>::digits - 1;
        high_ = (high_ << 1) | (middle_ >> top);
        middle_ = (middle_ << 1) | (low_ >> top);
        low_ <<= 1;
    }

    constexpr void shift_right() noexcept {
        constexpr auto top = std::numeric_limits<std::uintmax_t>::digits - 1;
        low_ = (low_ >> 1) | (middle_ << top);
        middle_ = (middle_ >> 1) | (high_ << top);
        high_ >>= 1;
    }

    constexpr void add(const duration_product& other) noexcept {
        const auto low = low_ + other.low_;
        const auto middle = middle_ + other.middle_;
        const auto carry = static_cast<std::uintmax_t>(low < low_);
        high_ += other.high_ + static_cast<std::uintmax_t>(middle < middle_ || middle + carry < middle);
        middle_ = middle + carry;
        low_ = low;
    }

    constexpr void subtract(const duration_product& other) noexcept {
        const auto low = low_ - other.low_;
        const auto middle = middle_ - other.middle_;
        const auto borrow = static_cast<std::uintmax_t>(low_ < other.low_);
        high_ -= other.high_ + static_cast<std::uintmax_t>(middle_ < other.middle_ || middle < borrow);
        middle_ = middle - borrow;
        low_ = low;
    }
};

[[nodiscard]] constexpr duration_product multiply_duration_product(const duration_product& value, std::uintmax_t factor) noexcept {
    duration_product product;
    for (auto bit = std::bit_floor(factor); bit != 0; bit >>= 1) {
        product.shift_left();
        if ((factor & bit) != 0) {
            product.add(value);
        }
    }
    return product;
}

[[nodiscard]] constexpr std::uintmax_t bounded_wide_duration_quotient(duration_product dividend, const duration_product& denominator, std::uintmax_t limit, bool round_up) noexcept {
    std::uintmax_t quotient = 0;
    if (dividend >= denominator) {
        // The denominator occupies at most two words. A quotient needing
        // more than one word necessarily exceeds the caller's limit.
        duration_product divisor{.high_ = denominator.middle_, .middle_ = denominator.low_};
        if (dividend >= divisor) {
            return limit;
        }
        constexpr auto top_bit = std::bit_floor((std::numeric_limits<std::uintmax_t>::max)());
        for (auto bit = top_bit; bit != 0; bit >>= 1) {
            divisor.shift_right();
            if (dividend >= divisor) {
                quotient |= bit;
                if (quotient >= limit) {
                    return limit;
                }
                dividend.subtract(divisor);
            }
        }
    }
    return quotient + static_cast<std::uintmax_t>(round_up && dividend != duration_product{});
}

template <std::uintmax_t numerator, std::uintmax_t denominator>
[[nodiscard]] constexpr std::uintmax_t bounded_duration_quotient(std::uintmax_t magnitude, std::uintmax_t limit, bool round_up) noexcept {
    const auto whole = magnitude / denominator;
    if (whole > limit / numerator) {
        return limit;
    }
    const auto integral = whole * numerator;
    std::uintmax_t fraction = 0;
    if constexpr (denominator > 1) {
        const auto remainder = magnitude % denominator;
        if constexpr (numerator == 1) {
            fraction = round_up && remainder != 0 ? std::uintmax_t{1} : std::uintmax_t{0};
        } else {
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
            if (round_up && residue != 0) {
                ++fraction;
            }
        }
    }
    return fraction >= limit - integral ? limit : integral + fraction;
}

// Converts directly from the original count domain to the requested tick type.
// Whole counts whose magnitude fits uintmax_t use exact ratio arithmetic,
// even when supplied in a floating-point duration.
template <typename target_type, typename rep_type, typename period_type>
[[nodiscard]] constexpr target_type saturating_tick_cast(std::chrono::duration<rep_type, period_type> value) noexcept {
    using target_rep = typename target_type::rep;
    using target_period = typename target_type::period;
    if constexpr (std::is_unsigned_v<target_rep> && !std::is_unsigned_v<rep_type>) {
        if (!(value.count() > 0)) {
            return target_type::zero();
        }
    }
    // Reduce the ratio without instantiating std::ratio_divide: even after
    // cross-cancellation, either product can exceed intmax_t.
    constexpr auto num_gcd = std::gcd(period_type::num, target_period::num);
    constexpr auto den_gcd = std::gcd(period_type::den, target_period::den);
    constexpr auto num_left = static_cast<std::uintmax_t>(period_type::num / num_gcd);
    constexpr auto num_right = static_cast<std::uintmax_t>(target_period::den / den_gcd);
    constexpr auto den_left = static_cast<std::uintmax_t>(period_type::den / den_gcd);
    constexpr auto den_right = static_cast<std::uintmax_t>(target_period::num / num_gcd);
    constexpr auto ratio_limit = static_cast<std::uintmax_t>((std::numeric_limits<std::intmax_t>::max)());
    constexpr bool narrow_ratio = num_left <= ratio_limit / num_right && den_left <= ratio_limit / den_right;
    const auto from_whole = [&](std::uintmax_t magnitude, bool negative) noexcept -> target_type {
        const auto limit = negative ? std::uintmax_t{0} - static_cast<std::uintmax_t>((target_type::min)().count()) : static_cast<std::uintmax_t>((target_type::max)().count());
        std::uintmax_t magnitude_ticks;
        if constexpr (narrow_ratio) {
            magnitude_ticks = bounded_duration_quotient<num_left * num_right, den_left * den_right>(magnitude, limit, !negative);
        } else {
            constexpr auto numerator = multiply_duration_product({.low_ = num_left}, num_right);
            constexpr auto denominator = multiply_duration_product({.low_ = den_left}, den_right);
            magnitude_ticks = bounded_wide_duration_quotient(multiply_duration_product(numerator, magnitude), denominator, limit, !negative);
        }
        if (magnitude_ticks == limit) {
            return negative ? (target_type::min)() : (target_type::max)();
        }
        const auto ticks = static_cast<target_rep>(magnitude_ticks);
        if constexpr (std::is_signed_v<target_rep>) {
            if (negative) {
                return target_type(-ticks);
            }
        }
        return target_type(ticks);
    };
    if constexpr (std::is_integral_v<rep_type> && std::numeric_limits<rep_type>::digits <= std::numeric_limits<std::uintmax_t>::digits) {
        bool negative = false;
        if constexpr (std::is_signed_v<rep_type>) {
            negative = value.count() < 0;
        }
        const auto raw = static_cast<std::uintmax_t>(value.count());
        return from_whole(negative ? std::uintmax_t{0} - raw : raw, negative);
    } else {
        const auto input = static_cast<long double>(value.count());
        // Classify NaN before scaling: arithmetic that produces NaN is not
        // reliably usable in C++20 constant expressions.
        if (input != input) {
            return target_type::zero();
        }
        // Scaling first can round away the remainder before ceil. Compare
        // against the exclusive power of two: UINTMAX_MAX itself may round up.
        constexpr auto word_end = static_cast<long double>(std::bit_floor((std::numeric_limits<std::uintmax_t>::max)())) * 2;
        const auto magnitude = input < 0 ? -input : input;
        if (magnitude < word_end) {
            const auto whole = static_cast<std::uintmax_t>(magnitude);
            if (static_cast<long double>(whole) == magnitude) {
                return from_whole(whole, input < 0);
            }
        }
        constexpr auto numerator = narrow_ratio ? static_cast<long double>(num_left * num_right) : static_cast<long double>(num_left) * static_cast<long double>(num_right);
        constexpr auto denominator = narrow_ratio ? static_cast<long double>(den_left * den_right) : static_cast<long double>(den_left) * static_cast<long double>(den_right);
        // Keep the multiply-then-divide order for ordinary ratios. For
        // oversized ratios combine the scale first so a large numerator
        // cannot overflow the input before a similarly large division.
        constexpr auto multiplier = narrow_ratio ? numerator : numerator / denominator;
        constexpr auto divisor = narrow_ratio ? denominator : 1.0L;
        if constexpr (multiplier > 1.0L) {
            constexpr auto max_input = (std::numeric_limits<long double>::max)() / multiplier;
            if (input >= max_input) {
                return (target_type::max)();
            }
            if (input <= -max_input) {
                return (target_type::min)();
            }
        }
        const auto count = input * multiplier / divisor;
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

template <typename target_type = std::chrono::steady_clock::duration, duration_rep rep_type, typename period_type>
[[nodiscard]] constexpr target_type saturating_duration_cast(std::chrono::duration<rep_type, period_type> value) noexcept {
    static_assert(std::is_integral_v<typename target_type::rep> && std::is_signed_v<typename target_type::rep>);
    return detail::saturating_tick_cast<target_type>(value);
}

// Public relative-time inputs retain their original representation until this
// boundary. Non-positive values remain available to each consumer's policy.
class timeout_duration final {
public:
    using duration_type = std::chrono::steady_clock::duration;

    constexpr timeout_duration() noexcept = default;

    template <duration_rep rep_type, typename period_type>
    constexpr timeout_duration(std::chrono::duration<rep_type, period_type> value) noexcept :
        value_(saturating_duration_cast(value)) {}

    [[nodiscard]] constexpr duration_type value() const noexcept {
        return value_;
    }

    // Mixed comparisons must unwrap explicitly: rounding elapsed time here
    // could otherwise make a positive fractional tick expire early.
    template <typename left_type, typename right_type>
        requires std::same_as<std::remove_cvref_t<left_type>, timeout_duration> && std::same_as<std::remove_cvref_t<right_type>, timeout_duration>
    [[nodiscard]] friend constexpr auto operator<=>(left_type&& left, right_type&& right) noexcept {
        return left.value_ <=> right.value_;
    }

    template <typename left_type, typename right_type>
        requires std::same_as<std::remove_cvref_t<left_type>, timeout_duration> && std::same_as<std::remove_cvref_t<right_type>, timeout_duration>
    [[nodiscard]] friend constexpr bool operator==(left_type&& left, right_type&& right) noexcept {
        return left.value_ == right.value_;
    }

private:
    duration_type value_{};
};

// `now + delay`, saturating: a non-positive delay yields `now`, and a sum
// past the clock's range yields time_point::max(). The one-argument form
// starts at steady_clock::now().
template <duration_rep rep_type, typename period_type>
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

template <duration_rep rep_type, typename period_type>
[[nodiscard]] inline std::chrono::steady_clock::time_point deadline_after(std::chrono::duration<rep_type, period_type> delay) noexcept {
    return deadline_after(std::chrono::steady_clock::now(), delay);
}

// Non-positive delays map to zero; positive delays round up to whole
// milliseconds and saturate at the representable maximum.
template <duration_rep rep_type, typename period_type>
[[nodiscard]] constexpr std::chrono::milliseconds ceil_milliseconds(std::chrono::duration<rep_type, period_type> value) noexcept {
    if (!(value.count() > 0)) {
        return std::chrono::milliseconds::zero();
    }
    return saturating_duration_cast<std::chrono::milliseconds>(value);
}

}  // namespace ruvia
