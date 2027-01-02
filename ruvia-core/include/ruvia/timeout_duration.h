#pragma once

#include <bit>
#include <chrono>
#include <compare>
#include <concepts>
#include <cstdint>
#include <limits>
#include <ratio>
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

struct tick_division final {
    std::uintmax_t quotient_;
    std::uintmax_t remainder_;
};

template <std::uintmax_t num, std::uintmax_t den>
[[nodiscard]] constexpr tick_division divide_ticks(std::uintmax_t magnitude, std::uintmax_t limit) noexcept {
    const auto whole = magnitude / den;
    if (whole > limit / num) {
        return {limit, 0};
    }
    const auto integral = whole * num;
    std::uintmax_t fraction = 0;
    std::uintmax_t residue = 0;
    if constexpr (den > 1) {
        const auto rem = magnitude % den;
        if constexpr (num == 1) {
            residue = rem;
        } else {
            if (rem <= (std::numeric_limits<std::uintmax_t>::max)() / num) {
                const auto product = rem * num;
                fraction = product / den;
                residue = product % den;
            } else {
                // Divide rem * num by den bitwise when both ratio factors exceed 2^32.
                for (auto bit = std::bit_floor(num); bit != 0; bit >>= 1) {
                    fraction <<= 1;
                    residue <<= 1;
                    if (residue >= den) {
                        residue -= den;
                        ++fraction;
                    }
                    if ((num & bit) != 0) {
                        residue += rem;
                        if (residue >= den) {
                            residue -= den;
                            ++fraction;
                        }
                    }
                }
            }
        }
    }
    return fraction >= limit - integral ? tick_division{limit, 0} : tick_division{integral + fraction, residue};
}

template <typename first, typename second>
[[nodiscard]] constexpr std::uintmax_t checked_scale(std::uintmax_t magnitude, std::uintmax_t limit, bool round_up) noexcept {
    constexpr auto maximum = (std::numeric_limits<std::intmax_t>::max)();
    if constexpr (first::num <= maximum / second::num && first::den <= maximum / second::den) {
        const auto [ticks, remainder] = divide_ticks<first::num * second::num, first::den * second::den>(magnitude, limit);
        return ticks + (round_up && remainder != 0);
    } else {
        // The combined ratio cannot be represented. Apply a shrinking factor
        // first, if any, so an overflowing intermediate implies saturation.
        using left = std::conditional_t<(second::num < second::den), second, first>;
        using right = std::conditional_t<(second::num < second::den), first, second>;
        constexpr auto word_max = (std::numeric_limits<std::uintmax_t>::max)();
        const auto [whole, fraction] = divide_ticks<left::num, left::den>(magnitude, word_max);
        const auto [ticks, remainder] = divide_ticks<right::num, right::den>(whole, limit);
        if (ticks == limit) {
            return limit;
        }
        // (whole + fraction / left.den) * right.num / right.den.
        // Both addends are below intmax_t::max(); round only the final residue.
        const auto [extra, residue] = divide_ticks<right::num, left::den>(fraction, word_max);
        const auto combined = remainder + extra;
        const auto carry = combined / right::den + (round_up && (combined % right::den != 0 || residue != 0));
        return carry >= limit - ticks ? limit : ticks + carry;
    }
}

template <typename target_type, typename rep_type, typename period_type>
[[nodiscard]] constexpr target_type saturating_tick_cast(std::chrono::duration<rep_type, period_type> value) noexcept {
    using target_rep = typename target_type::rep;
    using target_period = typename target_type::period;
    using first = std::ratio<period_type::num, target_period::num>;
    using second = std::ratio<target_period::den, period_type::den>;

    if constexpr (std::is_unsigned_v<target_rep> && !std::is_unsigned_v<rep_type>) {
        if (!(value.count() > 0)) {
            return target_type::zero();
        }
    }
    const auto from_whole = [](std::uintmax_t magnitude, bool negative) noexcept -> target_type {
        const auto limit = negative ? std::uintmax_t{0} - static_cast<std::uintmax_t>((target_type::min)().count()) : static_cast<std::uintmax_t>((target_type::max)().count());
        const auto ticks = checked_scale<first, second>(magnitude, limit, !negative);
        if (ticks == limit) {
            return negative ? (target_type::min)() : (target_type::max)();
        }
        const auto signed_ticks = static_cast<target_rep>(ticks);
        if constexpr (std::is_signed_v<target_rep>) {
            if (negative) {
                return target_type(-signed_ticks);
            }
        }
        return target_type(signed_ticks);
    };
    if constexpr (std::is_integral_v<rep_type>) {
        bool negative = false;
        if constexpr (std::is_signed_v<rep_type>) {
            negative = value.count() < 0;
        }
        const auto raw = static_cast<std::uintmax_t>(value.count());
        return from_whole(negative ? std::uintmax_t{0} - raw : raw, negative);
    } else {
        const auto input = static_cast<long double>(value.count());
        if (input != input) {
            return target_type::zero();
        }
        constexpr auto word_end = static_cast<long double>(std::bit_floor((std::numeric_limits<std::uintmax_t>::max)())) * 2;
        const auto magnitude = input < 0 ? -input : input;
        if (magnitude < word_end) {
            const auto whole = static_cast<std::uintmax_t>(magnitude);
            if (static_cast<long double>(whole) == magnitude) {
                return from_whole(whole, input < 0);
            }
        }
        constexpr auto num_f = static_cast<long double>(first::num) * static_cast<long double>(second::num);
        constexpr auto den_f = static_cast<long double>(first::den) * static_cast<long double>(second::den);
        if constexpr (num_f > 1.0L) {
            constexpr auto max_input = (std::numeric_limits<long double>::max)() / num_f;
            if (input >= max_input) {
                return (target_type::max)();
            }
            if (input <= -max_input) {
                return (target_type::min)();
            }
        }
        const auto count = input * num_f / den_f;
        if (count == 0.0L && value.count() > 0) {
            return target_type(1);
        }
        if (count >= static_cast<long double>((target_type::max)().count())) {
            return (target_type::max)();
        }
        if (count <= static_cast<long double>((target_type::min)().count())) {
            return (target_type::min)();
        }
        auto ticks = static_cast<target_rep>(count);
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

// Relative-time boundary value; preserves non-positive values for consumer policy.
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

// Saturating `now + delay`: non-positive yields `now`, overflow yields max().
template <duration_rep rep_type, typename period_type>
[[nodiscard]] inline std::chrono::steady_clock::time_point deadline_after(std::chrono::steady_clock::time_point now, std::chrono::duration<rep_type, period_type> delay) noexcept {
    using clock_type = std::chrono::steady_clock;
    using duration = clock_type::duration;
    using wide_duration = std::chrono::duration<std::uintmax_t, clock_type::period>;
    constexpr auto maximum = (clock_type::time_point::max)();
    constexpr auto max_ticks = static_cast<std::uintmax_t>((duration::max)().count());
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

// Non-positive delays map to zero; positive delays round up to milliseconds, saturating at max().
template <duration_rep rep_type, typename period_type>
[[nodiscard]] constexpr std::chrono::milliseconds ceil_milliseconds(std::chrono::duration<rep_type, period_type> value) noexcept {
    if (!(value.count() > 0)) {
        return std::chrono::milliseconds::zero();
    }
    return saturating_duration_cast<std::chrono::milliseconds>(value);
}

}  // namespace ruvia
