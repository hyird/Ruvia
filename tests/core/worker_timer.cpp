#include "ruvia/worker_timer.h"

#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <ratio>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <asio/error.hpp>
#include <asio/io_context.hpp>
#include <asio/post.hpp>
#include <gtest/gtest.h>

#include "core/handoff_fixture.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/function_ref.h"
#include "ruvia/lane_lease.h"
#include "ruvia/move_only_function.h"
#include "ruvia/operation_abort.h"
#include "ruvia/operation_options.h"
#include "ruvia/pool_lease.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/task_group.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_wait.h"

namespace worker_timer_tests {

using clock_type = std::chrono::steady_clock;
using status_type = ruvia::worker_timer_status;

template <typename bounds_type>
concept can_start_wait_bounds = requires(bounds_type&& bounds) { std::forward<bounds_type>(bounds).start(); };
template <typename bounds_type>
concept can_borrow_wait_worker = requires(bounds_type&& bounds) {
    { std::forward<bounds_type>(bounds).worker() } -> std::same_as<const ruvia::worker_ref&>;
};
template <typename bounds_type>
concept can_borrow_wait_token = requires(bounds_type&& bounds) {
    { std::forward<bounds_type>(bounds).token() } -> std::same_as<const ruvia::stop_token&>;
};
template <typename worker_type, typename... token_types>
concept can_sleep_for = requires(worker_type&& worker, token_types&&... tokens) { ruvia::sleep_for(std::forward<worker_type>(worker), std::chrono::milliseconds(1), std::forward<token_types>(tokens)...); };
template <typename worker_type, typename... token_types>
concept can_sleep_until = requires(worker_type&& worker, token_types&&... tokens) { ruvia::sleep_until(std::forward<worker_type>(worker), clock_type::time_point{}, std::forward<token_types>(tokens)...); };
template <typename callback_type>
concept timer_schedulable_with = requires(ruvia::worker_timer_registration& reg, const ruvia::worker_ref& worker, clock_type::time_point deadline, callback_type&& cb) {
    reg.schedule(worker, deadline, std::forward<callback_type>(cb));
};
template <typename left_type, typename right_type>
concept timeout_orderable = requires(left_type left, right_type right) { left < right; };
template <typename left_type, typename right_type>
concept timeout_equatable = requires(left_type left, right_type right) { left == right; };
template <typename duration_type>
concept supports_try_from_value = requires(duration_type value) { ruvia::operation_timeout::try_from_value(value); };

static_assert(can_start_wait_bounds<ruvia::wait_bounds&> && !can_start_wait_bounds<ruvia::wait_bounds&&>);
static_assert(can_borrow_wait_worker<ruvia::wait_bounds&> && can_borrow_wait_worker<const ruvia::wait_bounds&>);
static_assert(!can_borrow_wait_worker<ruvia::wait_bounds&&> && !can_borrow_wait_worker<const ruvia::wait_bounds&&>);
static_assert(can_borrow_wait_token<ruvia::wait_bounds&> && can_borrow_wait_token<const ruvia::wait_bounds&>);
static_assert(!can_borrow_wait_token<ruvia::wait_bounds&&> && !can_borrow_wait_token<const ruvia::wait_bounds&&>);
static_assert(can_sleep_for<ruvia::worker_ref&> && can_sleep_for<const ruvia::worker_ref&> && can_sleep_for<ruvia::worker_ref&&> && can_sleep_for<ruvia::worker_ref&&, ruvia::stop_token>);
static_assert(can_sleep_until<ruvia::worker_ref&> && can_sleep_until<const ruvia::worker_ref&> && can_sleep_until<ruvia::worker_ref&&> && can_sleep_until<ruvia::worker_ref&&, ruvia::stop_token>);
static_assert(!timer_schedulable_with<decltype([](status_type) {
    throw std::runtime_error("noexcept");
})>);
static_assert(timer_schedulable_with<decltype([](status_type) noexcept {})>);
static_assert(std::totally_ordered<ruvia::timeout_duration>);
static_assert(!timeout_orderable<ruvia::timeout_duration, std::chrono::nanoseconds> && !timeout_orderable<std::chrono::nanoseconds, ruvia::timeout_duration>);
static_assert(!timeout_equatable<ruvia::timeout_duration, std::chrono::nanoseconds> && !timeout_equatable<std::chrono::nanoseconds, ruvia::timeout_duration>);
static_assert(!std::is_convertible_v<ruvia::timeout_duration, clock_type::duration> && !std::is_convertible_v<ruvia::timeout_duration, std::chrono::milliseconds>);
static_assert(std::is_constructible_v<ruvia::timeout_duration, std::chrono::duration<double>>);
static_assert(!std::is_constructible_v<ruvia::timeout_duration, std::int64_t> && !std::is_constructible_v<ruvia::timeout_duration, int>);
static_assert(!ruvia::duration_rep<bool> && !ruvia::duration_rep<char> && !ruvia::duration_rep<wchar_t> && !ruvia::duration_rep<char8_t> && !ruvia::duration_rep<char16_t> && !ruvia::duration_rep<char32_t>);
static_assert(ruvia::duration_rep<signed char> && ruvia::duration_rep<unsigned char> && ruvia::duration_rep<int> && ruvia::duration_rep<double> && ruvia::duration_rep<float>);
static_assert(!std::is_constructible_v<ruvia::timeout_duration, std::chrono::duration<bool>> && !std::is_constructible_v<ruvia::timeout_duration, std::chrono::duration<char>>);
static_assert(!std::is_constructible_v<ruvia::timeout_duration, std::chrono::duration<wchar_t>> && !std::is_constructible_v<ruvia::timeout_duration, std::chrono::duration<char8_t>>);
static_assert(!std::is_constructible_v<ruvia::timeout_duration, std::chrono::duration<char16_t>> && !std::is_constructible_v<ruvia::timeout_duration, std::chrono::duration<char32_t>>);
static_assert(std::is_convertible_v<std::chrono::seconds, ruvia::operation_timeout> && std::is_convertible_v<ruvia::timeout_duration, ruvia::operation_timeout>);
static_assert(!std::is_convertible_v<clock_type::time_point, ruvia::operation_timeout> && std::is_constructible_v<ruvia::operation_timeout, std::chrono::duration<double>>);
static_assert(!std::is_constructible_v<ruvia::operation_timeout, std::chrono::duration<bool>> && !std::is_constructible_v<ruvia::operation_timeout, std::chrono::duration<char>>);
static_assert(!supports_try_from_value<std::chrono::duration<bool>> && !supports_try_from_value<std::chrono::duration<char>>);
static_assert(!std::is_move_constructible_v<ruvia::operation_abort_guard> && !std::is_copy_constructible_v<ruvia::operation_abort_guard>);
static_assert(!ruvia::linked_operation_starter<int> && ruvia::linked_operation_starter<ruvia::task<int> (*)(const ruvia::operation_options&)>);

enum class deadline_kind : std::uint8_t { read,
    write };

template <typename pred_type>
void run_until(ruvia::test::handoff_worker& owner, pred_type&& done, std::chrono::seconds limit = std::chrono::seconds(2)) {
    const ruvia::worker_runner_guard runner(owner.attachment_);
    const auto watchdog = clock_type::now() + limit;
    while (!done() && owner.io_.run_one_until(watchdog) != 0) {
    }
}

void retire(ruvia::test::handoff_worker& owner) {
    owner.attachment_.request_stop();
    owner.io_.restart();
    owner.attachment_.run();
}

TEST(Ruvia, timer_duration_and_deadline_arithmetic) {
    using namespace std::chrono;
    using ticks = clock_type::duration;

    // 1. Integer tick preservation, saturation, and ceil_milliseconds.
    for (const nanoseconds v : {nanoseconds(9'000'000'000'000'000'001LL), nanoseconds(-9'000'000'000'000'000'001LL), nanoseconds(1), nanoseconds(-1)}) {
        EXPECT_EQ(ruvia::saturating_duration_cast(v), duration_cast<ticks>(v));
    }
    const milliseconds coarse(9'000'000'000'001LL);
    using pico_t = duration<std::int64_t, std::pico>;
    EXPECT_EQ(ruvia::saturating_duration_cast(coarse), duration_cast<ticks>(coarse));
    EXPECT_EQ(ruvia::saturating_duration_cast(pico_t(9'223'000'000'000'001'000LL)), duration_cast<ticks>(pico_t(9'223'000'000'000'001'000LL)));
    EXPECT_EQ(ruvia::saturating_duration_cast(seconds::max()), ticks::max());
    EXPECT_EQ(ruvia::saturating_duration_cast(seconds::min()), ticks::min());
    EXPECT_EQ(ruvia::saturating_duration_cast(duration<std::uint64_t, std::nano>::max()), ticks::max());
    EXPECT_EQ(ruvia::ceil_milliseconds(duration_cast<ticks>(nanoseconds(9'000'000'000'000'000'001LL))), coarse);
    EXPECT_EQ(ruvia::ceil_milliseconds(duration_cast<ticks>(milliseconds(1))), milliseconds(1));
    EXPECT_EQ(ruvia::ceil_milliseconds(duration_cast<ticks>(nanoseconds(1))), milliseconds(1));
    EXPECT_EQ(ruvia::ceil_milliseconds(ticks::min()), milliseconds::zero());
    EXPECT_EQ(ruvia::ceil_milliseconds(duration<std::uint64_t, std::milli>::max()), milliseconds::max());

    // 2. Fractional ratios (rounding, bounds, avoiding intermediate overflow).
    using p35 = std::ratio_multiply<ticks::period, std::ratio<3, 5>>;
    using s35 = duration<std::int64_t, p35>;
    using u35 = duration<std::uint64_t, p35>;
    for (const auto& [in, out] : {std::pair<std::int64_t, std::int64_t>{0, 0}, {1, 1}, {5, 3}, {-1, 0}, {-5, -3}, {9'000'000'000'000'000'003LL, 5'400'000'000'000'000'002LL}, {-9'000'000'000'000'000'003LL, -5'400'000'000'000'000'001LL}}) {
        EXPECT_EQ(ruvia::saturating_duration_cast(s35(in)).count(), out);
    }
    EXPECT_EQ(ruvia::saturating_duration_cast(u35(10'000'000'000'000'000'002ULL)).count(), 6'000'000'000'000'000'002LL);
    EXPECT_EQ(ruvia::saturating_duration_cast(u35::max()), ticks::max());
    EXPECT_EQ(ruvia::saturating_duration_cast(s35::min()).count(), -5'534'023'222'112'865'484LL);

    using p_ovf = std::ratio_multiply<ticks::period, std::ratio<9'000'000'001LL, 9'000'000'000LL>>;
    using s_ovf = duration<std::int64_t, p_ovf>;
    EXPECT_EQ(ruvia::saturating_duration_cast(s_ovf(8'999'999'999LL)).count(), 9'000'000'000LL);
    EXPECT_EQ(ruvia::saturating_duration_cast(s_ovf(-8'999'999'999LL)).count(), -8'999'999'999LL);
    EXPECT_EQ(ruvia::saturating_duration_cast(s_ovf::max()), ticks::max());
    EXPECT_EQ(ruvia::saturating_duration_cast(s_ovf::min()), ticks::min());
    EXPECT_EQ(ruvia::saturating_duration_cast(duration<std::uint64_t, p_ovf>::max()), ticks::max());

    // The two periods fit separately, but their quotient differs from one
    // by less than a floating-point ulp and cannot fit in std::ratio.
    constexpr auto m = (std::numeric_limits<std::intmax_t>::max)();
    using shorter = duration<std::int64_t, std::ratio<m, m - 1>>;
    using longer = duration<std::int64_t, std::ratio<m - 1, m - 2>>;
    static_assert(ruvia::saturating_duration_cast<longer>(shorter{3}).count() == 3);
    static_assert(ruvia::saturating_duration_cast<longer>(shorter{-3}).count() == -2);
    static_assert(ruvia::saturating_duration_cast<shorter>(longer{3}).count() == 4);
    static_assert(ruvia::saturating_duration_cast<shorter>(longer{-3}).count() == -3);
    static_assert(ruvia::saturating_duration_cast<shorter>(duration<double, longer::period>{3.0}).count() == 4);
    using huge = duration<std::int64_t, std::ratio<m>>;
    using tiny_period = duration<std::int64_t, std::ratio<1, m>>;
    static_assert(ruvia::saturating_duration_cast<tiny_period>(huge{1}) == (tiny_period::max)());
    static_assert(ruvia::saturating_duration_cast<tiny_period>(huge{-1}) == (tiny_period::min)());
    static_assert(ruvia::saturating_duration_cast<huge>((tiny_period::max)()).count() == 1);

    // 3. Whole & C++20 constexpr floating durations, NaN/Inf, and denorm_min underflow.
    using p79 = std::ratio_multiply<ticks::period, std::ratio<7, 9>>;
    constexpr duration<double, p79> big_float{0x1p63};
    constexpr ticks expected_79{7'173'733'806'442'603'407LL};
    static_assert(ruvia::timeout_duration(big_float).value() == expected_79);
    EXPECT_EQ(ruvia::operation_timeout(big_float).duration(), expected_79);
    EXPECT_EQ(ruvia::deadline_after(clock_type::time_point{}, big_float), clock_type::time_point{expected_79});

    using quarters = duration<double, std::ratio<1, 4>>;
    static_assert(ruvia::saturating_duration_cast<seconds>(quarters{0x1p64}) == seconds{1LL << 62});
    static_assert(ruvia::saturating_duration_cast<seconds>(quarters{-0x1p64}) == seconds{-(1LL << 62)});

    using d_ms = duration<double, std::milli>;
    using narrow = duration<signed char, std::milli>;
    using frac_ld = duration<long double, std::ratio<3, 5000>>;
    static_assert(ruvia::ceil_milliseconds(d_ms{1.25}) == milliseconds{2} && ruvia::ceil_milliseconds(d_ms{1.0}) == milliseconds{1});
    static_assert(ruvia::saturating_duration_cast<milliseconds>(d_ms{-1.25}) == milliseconds{-1});
    static_assert(ruvia::saturating_duration_cast<narrow>(d_ms{126.5}) == narrow{127});
    static_assert(ruvia::saturating_duration_cast<narrow>(d_ms{1000.0}) == (narrow::max)() && ruvia::saturating_duration_cast<narrow>(d_ms{-1000.0}) == (narrow::min)());
    static_assert(ruvia::saturating_duration_cast<milliseconds>((frac_ld::max)()) == (milliseconds::max)() && ruvia::saturating_duration_cast<milliseconds>((frac_ld::min)()) == (milliseconds::min)());
    static_assert(ruvia::saturating_duration_cast<milliseconds>(frac_ld{2.0L}) == milliseconds{2});
    static_assert(ruvia::saturating_duration_cast<milliseconds>(frac_ld{std::numeric_limits<long double>::quiet_NaN()}) == milliseconds::zero());
    static_assert(ruvia::ceil_milliseconds(duration<long double, std::micro>{std::numeric_limits<long double>::quiet_NaN()}) == milliseconds::zero());

    const auto inf = std::numeric_limits<double>::infinity();
    EXPECT_EQ(ruvia::saturating_duration_cast<milliseconds>(d_ms{inf}), (milliseconds::max)());
    EXPECT_EQ(ruvia::saturating_duration_cast<milliseconds>(d_ms{-inf}), (milliseconds::min)());
    EXPECT_EQ(ruvia::ceil_milliseconds(d_ms{std::numeric_limits<double>::quiet_NaN()}), milliseconds::zero());

    using ld_us = duration<long double, std::micro>;
    using fine_ld = duration<long double, std::ratio_divide<ticks::period, std::kilo>>;
    const auto tiny = (std::numeric_limits<long double>::denorm_min)();
    ASSERT_GT(tiny, 0.0L);
    EXPECT_EQ(ruvia::ceil_milliseconds(ld_us(tiny)), milliseconds(1));
    EXPECT_EQ(ruvia::saturating_duration_cast<milliseconds>(ld_us(tiny)), milliseconds(1));
    EXPECT_EQ(ruvia::saturating_duration_cast(fine_ld(tiny)), ticks(1));
    EXPECT_EQ(ruvia::saturating_duration_cast<milliseconds>(ld_us(-tiny)), milliseconds::zero());
    EXPECT_EQ(ruvia::ceil_milliseconds(ld_us(-tiny)), milliseconds::zero());
    EXPECT_EQ(ruvia::saturating_duration_cast<milliseconds>(ld_us::zero()), milliseconds::zero());

    // 4. deadline_after saturation & unsigned scaling; timeout_duration integer/floating domain.
    using wide_ticks = duration<std::uint64_t, clock_type::period>;
    using frac_delay = duration<std::uint64_t, std::ratio_multiply<clock_type::period, std::ratio<3, 2>>>;
    using fine_u = duration<std::uintmax_t, std::ratio_divide<clock_type::period, std::ratio<2>>>;
    using coarse_u = duration<std::uintmax_t, std::ratio_multiply<clock_type::period, std::ratio<2>>>;
    const auto max_ticks = static_cast<std::uint64_t>((ticks::max)().count());
    const auto start = clock_type::time_point{} - ticks{2};
    const auto maximum = (clock_type::time_point::max)();
    EXPECT_EQ(ruvia::deadline_after(start, wide_ticks{max_ticks + 1}), maximum - ticks{1});
    EXPECT_EQ(ruvia::deadline_after(start, wide_ticks{max_ticks + 2}), maximum);
    EXPECT_EQ(ruvia::deadline_after(start, wide_ticks{max_ticks + 3}), maximum);
    EXPECT_EQ(ruvia::deadline_after((clock_type::time_point::min)(), wide_ticks{max_ticks + 1}), clock_type::time_point{});
    EXPECT_EQ(ruvia::deadline_after((clock_type::time_point::min)(), frac_delay{max_ticks + 2}), clock_type::time_point(ticks(static_cast<ticks::rep>((max_ticks + 1) / 2) + 2)));
    EXPECT_EQ(ruvia::deadline_after(start, ticks{-1}), start);
    EXPECT_EQ(ruvia::deadline_after(clock_type::time_point{}, wide_ticks::max()), maximum);
    EXPECT_EQ(ruvia::deadline_after(clock_type::time_point{}, fine_u{3}), clock_type::time_point{ticks{2}});
    EXPECT_EQ(ruvia::deadline_after(clock_type::time_point{}, coarse_u{3}), clock_type::time_point{ticks{6}});
    EXPECT_EQ(ruvia::deadline_after(clock_type::time_point{}, (coarse_u::max)()), maximum);

    static_assert(ruvia::timeout_duration(duration<std::uint64_t, std::milli>::max()).value() == ticks::max());
    constexpr ruvia::timeout_duration one_half(1.5s);
    EXPECT_EQ(one_half.value(), duration_cast<ticks>(1500ms));
    using thirds = duration<std::int64_t, std::ratio<1, 3>>;
    EXPECT_EQ(ruvia::timeout_duration(thirds(7)).value(), ceil<ticks>(thirds(7)));
    EXPECT_EQ(ruvia::timeout_duration(thirds(-7)).value(), ceil<ticks>(thirds(-7)));
    EXPECT_EQ(ruvia::timeout_duration(duration<std::int64_t, std::ratio<3600>>::min()).value(), ticks::min());
}

TEST(Ruvia, operation_timeout_deadline_options_and_lifecycle_contracts) {
    using namespace std::chrono;

    // 1. operation_timeout validation, floating-point rounding/saturation, try_from_value, absolute deadline.
    const ruvia::operation_timeout relative = nanoseconds(1);
    EXPECT_EQ(relative.duration(), nanoseconds(1));
    EXPECT_FALSE(relative.deadline().has_value());
    EXPECT_EQ(ruvia::operation_timeout(ruvia::timeout_duration(seconds(2))).duration(), seconds(2));
    EXPECT_EQ(ruvia::operation_timeout(1.5s).duration(), duration_cast<clock_type::duration>(1500ms));
    EXPECT_GE(ruvia::operation_timeout(duration<double, std::nano>(0.2)).duration()->count(), 1);
    EXPECT_EQ(ruvia::operation_timeout(duration<double>(1e300)).duration(), (clock_type::duration::max)());
    EXPECT_EQ(ruvia::operation_timeout(duration<std::uint64_t, std::milli>::max()).duration(), (clock_type::duration::max)());

    const auto expect_invalid = [](auto bad) {
        EXPECT_FALSE(ruvia::operation_timeout::try_from_value(bad).has_value());
        EXPECT_THROW((void)ruvia::operation_timeout(bad), std::invalid_argument);
    };
    const duration<double> nan_d(std::numeric_limits<double>::quiet_NaN());
    EXPECT_EQ(ruvia::timeout_duration(nan_d).value(), clock_type::duration::zero());
    EXPECT_LT(ruvia::timeout_duration(duration<double>(-1.5)).value().count(), 0);
    expect_invalid(milliseconds(0));
    expect_invalid(nanoseconds(-1));
    expect_invalid(ruvia::timeout_duration{});
    expect_invalid(nan_d);
    expect_invalid(duration<double>(0.0));
    expect_invalid(duration<double>(-1.5));
    EXPECT_THROW((void)ruvia::operation_options{.timeout_ = seconds(-1)}, std::invalid_argument);
    EXPECT_EQ(ruvia::operation_timeout::try_from_value(microseconds(1500)), ruvia::operation_timeout(microseconds(1500)));
    EXPECT_EQ(ruvia::operation_timeout::try_from_value(ruvia::timeout_duration(seconds(1))), ruvia::operation_timeout(seconds(1)));

    const ruvia::operation_timeout passed(clock_type::time_point{});
    const auto start = clock_type::now();
    EXPECT_EQ(passed.deadline(), clock_type::time_point{});
    EXPECT_FALSE(passed.duration().has_value());
    EXPECT_EQ(passed.deadline_from(start), clock_type::time_point{});
    EXPECT_EQ(relative.deadline_from(start), start + nanoseconds(1));
    EXPECT_EQ(ruvia::operation_timeout(hours::max()).deadline_from(start), clock_type::time_point::max());

    // 2. operation_deadline & deadline_lifecycle transitions.
    const ruvia::operation_deadline unlimited;
    EXPECT_FALSE(unlimited.deadline() || unlimited.remaining() || unlimited.expired() || unlimited.timeout());
    for (const auto tp : {clock_type::time_point{}, (clock_type::time_point::min)()}) {
        const ruvia::operation_deadline exp(tp);
        EXPECT_TRUE(exp.deadline() && exp.expired() && exp.remaining() == milliseconds::zero());
    }
    const ruvia::operation_deadline active(std::optional<ruvia::operation_timeout>(seconds(1)));
    ASSERT_TRUE(active.deadline() && active.remaining() && active.timeout());
    EXPECT_GT(active.remaining()->count(), 0);
    EXPECT_LE(*active.remaining(), seconds(1));
    EXPECT_EQ(active.timeout()->deadline(), active.deadline());
    EXPECT_FALSE(active.timeout()->duration());
    EXPECT_EQ(active.constrained_by(seconds(2)).deadline(), active.deadline());
    EXPECT_TRUE(unlimited.constrained_by(seconds(2)).deadline() && !unlimited.constrained_by(std::nullopt).deadline());

    const auto wide = duration<std::uint64_t, std::milli>::max();
    const ruvia::operation_deadline wide_dl{std::optional<ruvia::operation_timeout>(wide)};
    EXPECT_FALSE(wide_dl.expired() || unlimited.constrained_by(wide).expired());
    EXPECT_GT(*wide_dl.remaining(), milliseconds::zero());

    // 3. override_operation_options & linked_operation_options.
    const auto early = clock_type::now() + seconds(1);
    const auto late = early + seconds(10);
    EXPECT_EQ(ruvia::override_operation_options({.timeout_ = seconds(5)}, {.timeout_ = seconds(1)}).timeout_, ruvia::operation_timeout(seconds(1)));
    EXPECT_EQ(ruvia::override_operation_options({.timeout_ = seconds(1)}, {.timeout_ = seconds(5)}).timeout_, ruvia::operation_timeout(seconds(1)));
    EXPECT_EQ(ruvia::override_operation_options({.timeout_ = ruvia::operation_timeout(late)}, {.timeout_ = ruvia::operation_timeout(early)}).timeout_->deadline(), early);
    EXPECT_EQ(ruvia::override_operation_options({.timeout_ = ruvia::operation_timeout(early)}, {.timeout_ = ruvia::operation_timeout(late)}).timeout_->deadline(), early);
    EXPECT_EQ(ruvia::override_operation_options({.timeout_ = hours(1)}, {.timeout_ = ruvia::operation_timeout(early)}).timeout_->deadline(), early);
    const auto tightened = ruvia::override_operation_options({.timeout_ = wide}, {.timeout_ = nanoseconds(1)});
    EXPECT_EQ(tightened.timeout_, ruvia::operation_timeout(nanoseconds(1)));
    EXPECT_EQ(ruvia::override_operation_options(tightened, {.timeout_ = wide}).timeout_, tightened.timeout_);
    const auto before = clock_type::now();
    auto merged = ruvia::override_operation_options({.timeout_ = ruvia::operation_timeout(late)}, {.timeout_ = milliseconds(5)});
    ASSERT_TRUE(merged.timeout_ && merged.timeout_->deadline());
    EXPECT_GE(*merged.timeout_->deadline(), before + milliseconds(5));
    EXPECT_LT(*merged.timeout_->deadline(), late);

    ruvia::stop_source src;
    merged = ruvia::override_operation_options({.timeout_ = seconds(1)}, {.stop_token_ = src.token()});
    EXPECT_EQ(merged.timeout_, ruvia::operation_timeout(seconds(1)));
    EXPECT_TRUE(merged.stop_token_.has_state());
    EXPECT_EQ(ruvia::override_operation_options({}, {.timeout_ = seconds(1)}).timeout_, ruvia::operation_timeout(seconds(1)));
    ruvia::stop_token retired;
    {
        ruvia::stop_source gone;
        retired = gone.token();
    }
    merged = ruvia::override_operation_options({.stop_token_ = src.token()}, {.stop_token_ = retired});
    EXPECT_TRUE(merged.stop_token_.has_state() && !merged.stop_token_.stoppable() && !merged.stop_token_.stop_requested());

    ruvia::stop_source extra, base, a, b;
    const ruvia::linked_operation_options l1({}, extra.token());
    const ruvia::linked_operation_options l2({.timeout_ = seconds(3)}, extra.token());
    const ruvia::linked_operation_options l3({.timeout_ = ruvia::operation_timeout(early)}, extra.token());
    EXPECT_TRUE(l1.options().stop_token_ == extra.token() && !l1.options().timeout_.has_value());
    EXPECT_EQ(l2.options().timeout_, ruvia::operation_timeout(seconds(3)));
    EXPECT_EQ(l3.options().timeout_->deadline(), early);
    {
        const ruvia::linked_operation_options linked({.stop_token_ = base.token()}, a.token(), b.token());
        EXPECT_NE(linked.options().stop_token_, base.token());
        b.request_stop();
        EXPECT_TRUE(linked.options().stop_token_.stop_requested());
    }
    ruvia::stop_token detached;
    {
        const ruvia::linked_operation_options linked({.stop_token_ = base.token()}, extra.token());
        detached = linked.options().stop_token_;
    }
    base.request_stop();
    extra.request_stop();
    EXPECT_FALSE(detached.stop_requested());
}

TEST(Ruvia, timer_lifecycle_cancel_off_worker_and_reschedule_across_workers) {
    // 1. Core timer lifecycle, null/empty rejection, rvalue worker_ref, registered()/cancellation() validity.
    ruvia::test::run_on_io_loop([](ruvia::worker_attachment& att, const ruvia::worker_ref& w) -> ruvia::task<void> {
        ruvia::worker_timer_registration exp_reg, can_reg, quiet_reg, rval_reg;
        EXPECT_THROW((void)exp_reg.schedule(w, clock_type::now(), nullptr), std::invalid_argument);
        EXPECT_THROW((void)exp_reg.schedule(w, clock_type::now(), {}), std::invalid_argument);
        EXPECT_FALSE(exp_reg.registered());

        bool expired = false, cancelled = false, quiet_ran = false, rval_expired = false;
        EXPECT_TRUE(exp_reg.schedule(w, clock_type::now(), [&](status_type s) noexcept {
            expired = s == status_type::expired;
        }));
        EXPECT_TRUE(rval_reg.schedule(ruvia::worker_ref(w), clock_type::now(), [&](status_type s) noexcept {
            rval_expired = s == status_type::expired;
        }));
        EXPECT_TRUE(can_reg.schedule(w, clock_type::now() + std::chrono::hours(1), [&](status_type s) noexcept {
            cancelled = s == status_type::cancelled;
        }));
        EXPECT_TRUE(quiet_reg.schedule(w, clock_type::now() + std::chrono::hours(1), [&](status_type) noexcept {
            quiet_ran = true;
        }));
        EXPECT_TRUE(exp_reg.registered() && can_reg.registered() && quiet_reg.registered());
        can_reg.cancel_and_notify();
        quiet_reg.cancel();
        (void)co_await ruvia::sleep_for(w, std::chrono::milliseconds(5));
        EXPECT_TRUE(expired && rval_expired && cancelled && !quiet_ran && !exp_reg.registered());
        att.request_stop();
    });

    // 2. Teardown invalidates handles; quiet off-worker destruction suppresses firing & queued stop.
    {
        ruvia::worker_timer_registration reg;
        ruvia::worker_timer_cancellation cancel;
        ruvia::test::post_on_io_loop([&](const ruvia::worker_ref& w) {
            ASSERT_TRUE(reg.schedule(w, clock_type::now() + std::chrono::hours(1), [](status_type) noexcept {}));
            cancel = reg.cancellation();
            EXPECT_TRUE(reg.registered() && cancel.valid());
        });
        EXPECT_FALSE(reg.registered() || cancel.valid());
        cancel.cancel();
        reg.cancel();
    }
    for (const bool queue_stop_first : {false, true}) {
        ruvia::test::handoff_worker owner(4);
        std::optional<ruvia::worker_timer_registration> reg(std::in_place);
        bool invoked = false;
        asio::post(owner.io_, [&] {
            EXPECT_TRUE(reg->schedule(owner.worker_, clock_type::now() + (queue_stop_first ? std::chrono::hours(1) : std::chrono::milliseconds(1)), [&](status_type) noexcept {
                invoked = true;
            }));
            owner.io_.stop();
        });
        owner.attachment_.run();
        if (queue_stop_first) {
            owner.attachment_.request_stop();
        }
        reg.reset();
        owner.io_.restart();
        if (queue_stop_first) {
            owner.attachment_.run();
        } else {
            {
                const ruvia::worker_runner_guard runner(owner.attachment_);
                owner.io_.run_for(std::chrono::milliseconds(15));
            }
            owner.attachment_.request_stop();
        }
        EXPECT_FALSE(invoked);
    }

    // 3. Explicit cancel_and_notify delivers after quiet dtor; token cancel then owner cancel withdraws callback & capture.
    {
        ruvia::test::handoff_worker owner(4);
        std::optional<ruvia::worker_timer_registration> notify_reg(std::in_place);
        std::optional<ruvia::worker_timer_registration> withdraw_reg(std::in_place);
        bool cancelled = false, withdrawn_ran = false;
        auto cap = std::make_shared<int>(1);
        std::weak_ptr<int> weak_cap = cap;
        asio::post(owner.io_, [&] {
            EXPECT_TRUE(notify_reg->schedule(owner.worker_, clock_type::now() + std::chrono::hours(1), [&](status_type s) noexcept {
                cancelled = s == status_type::cancelled;
            }));
            notify_reg->cancel_and_notify();
            notify_reg.reset();
            EXPECT_TRUE(withdraw_reg->schedule(owner.worker_, clock_type::now(), [&, c = std::move(cap)](status_type) noexcept {
                (void)c;
                withdrawn_ran = true;
            }));
            withdraw_reg->cancellation().cancel();
            withdraw_reg->cancel();
            withdraw_reg.reset();
            owner.attachment_.request_stop();
        });
        owner.attachment_.run();
        EXPECT_TRUE(cancelled && !withdrawn_ran && weak_cap.expired());
    }

    // 4. Expired or cancelled registration reschedules on another worker; pending one throws on another worker.
    {
        ruvia::test::handoff_worker first, second;
        ruvia::worker_timer_registration expiring, pending;
        bool first_exp = false, second_exp = false, cancelled_rearmed = false;
        const auto drive = [](ruvia::test::handoff_worker& w) {
            const ruvia::worker_runner_guard runner(w.attachment_);
            w.io_.restart();
            w.io_.run_for(std::chrono::milliseconds(20));
        };
        ASSERT_TRUE(first.worker_.post([&] {
            (void)expiring.schedule(first.worker_, clock_type::now(), [&](status_type s) noexcept {
                first_exp = s == status_type::expired;
            });
            (void)pending.schedule(first.worker_, clock_type::now() + std::chrono::hours(1), [](status_type) noexcept {});
        }).accepted());
        drive(first);
        ASSERT_TRUE(second.worker_.post([&] {
            EXPECT_THROW((void)pending.schedule(second.worker_, clock_type::now(), [](status_type) noexcept {}), std::logic_error);
            (void)expiring.schedule(second.worker_, clock_type::now(), [&](status_type s) noexcept {
                second_exp = s == status_type::expired;
            });
        }).accepted());
        drive(second);
        pending.cancel();
        drive(first);
        ASSERT_TRUE(second.worker_.post([&] {
            cancelled_rearmed = pending.schedule(second.worker_, clock_type::now() + std::chrono::hours(1), [](status_type) noexcept {});
            pending.cancel();
        }).accepted());
        drive(second);
        retire(first);
        retire(second);
        EXPECT_TRUE(first_exp && second_exp && cancelled_rearmed);
    }
}

TEST(Ruvia, timer_off_worker_cancellation_races_with_shutdown) {
    for (int attempt = 0; attempt < 64; ++attempt) {
        ruvia::test::handoff_worker owner(8);
        ruvia::worker_timer_registration reg;
        ruvia::worker_timer_cancellation cancel;
        std::barrier start(2);
        std::atomic_int completions{0};
        asio::post(owner.io_, [&] {
            EXPECT_TRUE(reg.schedule(owner.worker_, clock_type::now() + std::chrono::hours(1), [&](status_type s) noexcept {
                if (s == status_type::cancelled) {
                    completions.fetch_add(1, std::memory_order_relaxed);
                }
            }));
            cancel = reg.cancellation();
            start.arrive_and_wait();
            owner.attachment_.request_stop();
        });
        std::jthread worker_thread([&owner] {
            owner.attachment_.run();
        });
        start.arrive_and_wait();
        for (int call = 0; call < 64; ++call) {
            cancel.cancel();
        }
        worker_thread.join();
        ASSERT_EQ(completions.load(std::memory_order_relaxed), 1) << attempt;
    }
}

TEST(Ruvia, timer_self_rescheduling_yields_and_preserves_other_expirations) {
    constexpr int limit = 256;
    {
        ruvia::test::handoff_worker owner;
        ruvia::worker_timer_registration timer;
        int rounds = 0, before_handler = -1;
        ruvia::move_only_function<void(status_type) noexcept> tick;
        const auto arm = [&] {
            EXPECT_TRUE(timer.schedule(owner.worker_, clock_type::now(), [&tick](status_type s) noexcept {
                tick(s);
            }));
        };
        tick = [&](status_type s) noexcept {
            if (s != status_type::expired) {
                return;
            }
            if (++rounds == 1) {
                asio::post(owner.io_, [&] {
                    before_handler = rounds;
                    owner.io_.stop();
                });
            }
            if (rounds < limit && before_handler < 0) {
                arm();
            }
        };
        asio::post(owner.io_, arm);
        owner.attachment_.run();
        retire(owner);
        EXPECT_GE(before_handler, 1);
        EXPECT_LT(before_handler, limit);
    }
    {
        ruvia::test::handoff_worker owner;
        ruvia::worker_timer_registration repeating, other;
        const auto earlier = clock_type::now() - std::chrono::seconds(2);
        std::string order;
        int rounds = 0;
        ruvia::move_only_function<void(status_type) noexcept> tick;
        const auto arm = [&] {
            EXPECT_TRUE(repeating.schedule(owner.worker_, earlier, [&tick](status_type s) noexcept {
                tick(s);
            }));
        };
        tick = [&](status_type s) noexcept {
            if (s != status_type::expired) {
                return;
            }
            order += 'A';
            if (++rounds < 3) {
                arm();
            } else {
                owner.attachment_.request_stop();
            }
        };
        asio::post(owner.io_, [&] {
            arm();
            (void)other.schedule(owner.worker_, earlier + std::chrono::seconds(1), [&](status_type s) noexcept {
                if (s == status_type::expired) {
                    order += 'B';
                }
            });
        });
        owner.attachment_.run();
        EXPECT_EQ(order, "ABAA");
    }
}

TEST(Ruvia, timer_reentrant_callback_moves_and_cancellation) {
    struct move_hook_state final {
        ruvia::move_only_function<void()>* act_;
        int trigger_;
        int moves_{0};
        ruvia::move_only_function<void(status_type) noexcept>* call_;
    };
    struct move_hook_cb final {
        move_hook_state* state_;
        explicit move_hook_cb(move_hook_state& state) noexcept :
            state_(&state) {}
        move_hook_cb(const move_hook_cb&) = delete;
        move_hook_cb(move_hook_cb&& o) noexcept :
            state_(o.state_) {
            if (++state_->moves_ == state_->trigger_ && *state_->act_) {
                auto a = std::move(*state_->act_);
                a();
            }
        }
        void operator()(status_type s) noexcept {
            if (*state_->call_) {
                (*state_->call_)(s);
            }
        }
    };

    // 1. Stop or reentrant schedule() during callback move inside schedule().
    for (int trigger = 1; trigger <= 5; ++trigger) {
        SCOPED_TRACE(trigger);
        ruvia::test::run_on_io_loop([trigger](ruvia::worker_attachment& att, const ruvia::worker_ref& w) -> ruvia::task<void> {
            int hits = 0;
            bool stopped = false, cancelled = false;
            ruvia::move_only_function<void()> act = [&] {
                stopped = true;
                att.request_stop();
            };
            ruvia::move_only_function<void(status_type) noexcept> call = [&](status_type s) noexcept {
                ++hits;
                cancelled = s == status_type::cancelled;
            };
            move_hook_state state{&act, trigger, 0, &call};
            ruvia::worker_timer_registration reg;
            ruvia::move_only_function<void(status_type) noexcept> fn{move_hook_cb(state)};
            state.moves_ = 0;
            const bool scheduled = reg.schedule(w, clock_type::now() + std::chrono::hours(1), std::move(fn));
            if (!stopped) {
                att.request_stop();
            }
            (void)co_await ruvia::sleep_for(w, std::chrono::hours(1));
            EXPECT_FALSE(reg.schedule(w, clock_type::now(), [](status_type) noexcept {}));
            EXPECT_EQ(hits, scheduled ? 1 : 0);
            if (scheduled) {
                EXPECT_TRUE(cancelled);
            }
            reg.cancel();
        });
        ruvia::test::post_on_io_loop([trigger](const ruvia::worker_ref& w) {
            bool attempted = false, inner_ok = false, inner_err = false, outer_ok = false, outer_err = false;
            ruvia::worker_timer_registration reg;
            ruvia::move_only_function<void()> act = [&] {
                attempted = true;
                try {
                    inner_ok = reg.schedule(w, clock_type::now() + std::chrono::hours(1), [](status_type) noexcept {});
                } catch (const std::logic_error&) {
                    inner_err = true;
                }
            };
            ruvia::move_only_function<void(status_type) noexcept> noop;
            move_hook_state state{&act, trigger, 0, &noop};
            ruvia::move_only_function<void(status_type) noexcept> fn{move_hook_cb(state)};
            state.moves_ = 0;
            try {
                outer_ok = reg.schedule(w, clock_type::now() + std::chrono::hours(1), std::move(fn));
            } catch (const std::logic_error&) {
                outer_err = true;
            }
            EXPECT_TRUE(attempted ? ((inner_ok && outer_err) || (outer_ok && inner_err)) : outer_ok);
            reg.cancel();
        });
    }

    // 2. Reentrant quiet cancel preserves survivor; expiration releases registration before moving callback (rearm succeeds).
    {
        ruvia::test::handoff_worker owner;
        ruvia::worker_timer_registration first, second, survivor, rearm_reg;
        ruvia::move_only_function<void()> nested_cancel, rearm_act;
        ruvia::move_only_function<void(status_type) noexcept> fail_cb = [](status_type) noexcept {
            ADD_FAILURE() << "quiet cancel notified";
        };
        std::optional<status_type> survivor_res, rearm_first, rearm_second;
        ruvia::move_only_function<void(status_type) noexcept> rec_first = [&](status_type s) noexcept {
            rearm_first = s;
        };
        move_hook_state state1{&nested_cancel, 1, 0, &fail_cb};
        move_hook_state state2{&rearm_act, 1, 0, &rec_first};
        asio::post(owner.io_, [&] {
            const auto due = clock_type::time_point::min();
            EXPECT_TRUE(first.schedule(owner.worker_, due, move_hook_cb(state1)));
            EXPECT_TRUE(second.schedule(owner.worker_, due, [](status_type) noexcept {
                ADD_FAILURE() << "peer notified";
            }));
            state1.moves_ = 0;
            nested_cancel = [&] {
                second.cancel();
            };
            first.cancel();
            EXPECT_FALSE(second.registered());
            EXPECT_TRUE(survivor.schedule(owner.worker_, due, [&](status_type s) noexcept {
                survivor_res = s;
            }));

            EXPECT_TRUE(rearm_reg.schedule(owner.worker_, due, move_hook_cb(state2)));
            state2.moves_ = 0;
            rearm_act = [&, due] {
                EXPECT_TRUE(rearm_reg.schedule(owner.worker_, due, [&](status_type s) noexcept {
                    EXPECT_EQ(rearm_first, status_type::expired);
                    rearm_second = s;
                }));
            };
        });
        run_until(owner, [&] {
            return survivor_res && rearm_second;
        });
        EXPECT_EQ(survivor_res, status_type::expired);
        EXPECT_EQ(rearm_first, status_type::expired);
        EXPECT_EQ(rearm_second, status_type::expired);
        retire(owner);
    }
}

TEST(Ruvia, timer_destruction_rejects_rearm_from_retiring_callback) {
    ruvia::test::post_on_io_loop([](const ruvia::worker_ref& worker) {
        bool retired = false;
        {
            ruvia::worker_timer_registration timer;
            const auto rearm = [&worker, &retired](ruvia::worker_timer_registration* owner) noexcept {
                retired = true;
                const auto orphan = [](status_type) noexcept {
                    ADD_FAILURE() << "timer outlived its registration";
                };
                EXPECT_THROW((void)owner->schedule(worker, clock_type::now(), orphan), std::logic_error);
            };
            std::unique_ptr<ruvia::worker_timer_registration, decltype(rearm)> hook(&timer, rearm);
            ASSERT_TRUE(timer.schedule(worker, clock_type::now(), [hook = std::move(hook)](status_type) noexcept {
                ADD_FAILURE() << "quiet teardown notified";
            }));
        }
        EXPECT_TRUE(retired);
    });
}

TEST(Ruvia, timer_heap_ordering_and_non_root_cancellation) {
    // 1. Distinct past & future deadlines expire in order "ABCD".
    {
        ruvia::test::handoff_worker owner;
        std::string order;
        ruvia::worker_timer_registration a, b, c, d;
        const auto rec = [&](char ch, clock_type::time_point dl) {
            return [&, ch, dl](status_type s) noexcept {
                EXPECT_EQ(s, status_type::expired);
                EXPECT_TRUE(owner.worker_.is_current());
                EXPECT_GE(clock_type::now(), dl);
                order += ch;
            };
        };
        asio::post(owner.io_, [&] {
            const auto now = clock_type::now();
            ASSERT_TRUE(d.schedule(owner.worker_, now + std::chrono::milliseconds(20), rec('D', now + std::chrono::milliseconds(20))));
            ASSERT_TRUE(b.schedule(owner.worker_, now - std::chrono::seconds(1), rec('B', now - std::chrono::seconds(1))));
            ASSERT_TRUE(c.schedule(owner.worker_, now + std::chrono::milliseconds(10), rec('C', now + std::chrono::milliseconds(10))));
            ASSERT_TRUE(a.schedule(owner.worker_, now - std::chrono::seconds(2), rec('A', now - std::chrono::seconds(2))));
        });
        run_until(owner, [&] {
            return order.size() == 4;
        });
        EXPECT_EQ(order, "ABCD");
        retire(owner);
    }
    // 2. Non-root cancellation preserves heap order across deletion patterns.
    for (const std::string_view cancelled : {"B", "F", "BC", "FE"}) {
        SCOPED_TRACE(cancelled);
        ruvia::test::handoff_worker owner;
        std::array<ruvia::worker_timer_registration, 7> timers;
        std::string order;
        asio::post(owner.io_, [&] {
            const auto base = clock_type::now() - std::chrono::seconds(1);
            for (const char ch : std::string_view("AEBFGCD")) {
                ASSERT_TRUE(timers[static_cast<std::size_t>(ch - 'A')].schedule(owner.worker_, base + std::chrono::milliseconds(ch - 'A'), [&order, ch](status_type s) noexcept {
                    EXPECT_EQ(s, status_type::expired);
                    order += ch;
                }));
            }
            for (const char ch : cancelled) {
                timers[static_cast<std::size_t>(ch - 'A')].cancel();
            }
        });
        std::string expected = "ABCDEFG";
        std::erase_if(expected, [cancelled](char ch) {
            return cancelled.find(ch) != std::string_view::npos;
        });
        run_until(owner, [&] {
            return order.size() == expected.size();
        });
        EXPECT_EQ(order, expected);
        retire(owner);
    }
    // 3. Earlier deadline replaces active wait ("EL"); idle time_point::max() stays quiet until cancelled.
    {
        ruvia::test::handoff_worker owner;
        std::string order;
        bool idle_marker = false;
        ruvia::worker_timer_registration later, earlier;
        asio::post(owner.io_, [&] {
            ASSERT_TRUE(later.schedule(owner.worker_, clock_type::time_point::max(), [&](status_type s) noexcept {
                EXPECT_EQ(s, status_type::cancelled);
                EXPECT_THROW((void)later.cancellation(), std::logic_error);
                order += 'L';
            }));
            asio::post(owner.io_, [&] {
                idle_marker = true;
            });
        });
        owner.poll_as_runner();
        EXPECT_TRUE(idle_marker && order.empty());
        asio::post(owner.io_, [&] {
            ASSERT_TRUE(earlier.schedule(owner.worker_, clock_type::now(), [&](status_type s) noexcept {
                EXPECT_EQ(s, status_type::expired);
                EXPECT_THROW((void)earlier.cancellation(), std::logic_error);
                (void)later.cancellation();
                order += 'E';
            }));
        });
        run_until(owner, [&] {
            return !order.empty();
        });
        EXPECT_EQ(order, "E");
        retire(owner);
        EXPECT_EQ(order, "EL");
    }
}

TEST(Ruvia, timer_rearm_ownership_and_remote_cancellation_contracts) {
    // 1. Rescheduled deadlines keep order across rounds ("ABCDE"), stale cancellations are isolated,
    //    and cancel_and_notify does not retire replacement.
    {
        ruvia::test::handoff_worker owner;
        ruvia::worker_timer_registration trig, pending, replaced, later_r, earlier_r, notify_rearm;
        ruvia::worker_timer_cancellation stale_notify;
        std::string order;
        int orig_n = 0, repl_n = 0;
        const auto rec = [&](char ch) {
            return [&order, ch](status_type s) noexcept {
                EXPECT_EQ(s, status_type::expired);
                order += ch;
            };
        };
        asio::post(owner.io_, [&] {
            const auto dl = clock_type::time_point::min() + std::chrono::seconds(1);
            EXPECT_TRUE(trig.schedule(owner.worker_, dl, [&, dl](status_type) noexcept {
                order += 'A';
                const auto earlier = dl - std::chrono::milliseconds(2);
                EXPECT_TRUE(later_r.schedule(owner.worker_, dl - std::chrono::milliseconds(1), rec('E')));
                EXPECT_TRUE(earlier_r.schedule(owner.worker_, earlier, rec('C')));
                const auto stale = replaced.cancellation();
                replaced.cancel();
                EXPECT_TRUE(replaced.schedule(owner.worker_, earlier, rec('D')));
                stale.cancel();
            }));
            EXPECT_TRUE(replaced.schedule(owner.worker_, dl, [](status_type) noexcept {
                ADD_FAILURE() << "old completion";
            }));
            EXPECT_TRUE(pending.schedule(owner.worker_, dl, rec('B')));

            ASSERT_TRUE(notify_rearm.schedule(owner.worker_, clock_type::time_point::max(), [&](status_type s) noexcept {
                EXPECT_EQ(s, status_type::cancelled);
                ++orig_n;
                EXPECT_TRUE(notify_rearm.registered());
                stale_notify.cancel();
                notify_rearm.cancellation().cancel();
            }));
            stale_notify = notify_rearm.cancellation();
            notify_rearm.cancel_and_notify();
            EXPECT_FALSE(notify_rearm.registered());
            EXPECT_THROW((void)notify_rearm.cancellation(), std::logic_error);
            ASSERT_TRUE(notify_rearm.schedule(owner.worker_, clock_type::time_point::max(), [&](status_type s) noexcept {
                EXPECT_EQ(s, status_type::cancelled);
                ++repl_n;
                EXPECT_THROW((void)notify_rearm.cancellation(), std::logic_error);
                notify_rearm.cancel();
                EXPECT_FALSE(notify_rearm.registered());
            }));
        });
        run_until(owner, [&] {
            return order.size() == 5 && orig_n == 1;
        });
        EXPECT_EQ(order, "ABCDE");
        retire(owner);
        EXPECT_EQ(orig_n, 1);
        EXPECT_EQ(repl_n, 1);
    }

    // 2. Overdue pending timers stay pending for next round until queued stop cancels them ("AB|C").
    {
        ruvia::test::handoff_worker owner;
        std::string order;
        int later_c = 0, overdue_c = 0;
        ruvia::worker_timer_registration later, first, peer, rearmed;
        constexpr auto overdue = clock_type::time_point::min();
        constexpr auto due = overdue + std::chrono::seconds(1);
        asio::post(owner.io_, [&] {
            EXPECT_TRUE(later.schedule(owner.worker_, clock_type::time_point::max(), [&](status_type s) noexcept {
                EXPECT_EQ(s, status_type::cancelled);
                ++later_c;
            }));
            EXPECT_TRUE(first.schedule(owner.worker_, due, [&](status_type) noexcept {
                order += 'A';
                asio::post(owner.io_, [&] {
                    order += '|';
                });
                EXPECT_TRUE(rearmed.schedule(owner.worker_, overdue, [&](status_type) noexcept {
                    order += 'C';
                    EXPECT_EQ(later_c, 0);
                    EXPECT_TRUE(first.schedule(owner.worker_, overdue, [&](status_type ps) noexcept {
                        EXPECT_EQ(ps, status_type::cancelled);
                        ++overdue_c;
                    }));
                    owner.attachment_.request_stop();
                    EXPECT_EQ(overdue_c, 0);
                }));
            }));
            EXPECT_TRUE(peer.schedule(owner.worker_, due + std::chrono::seconds(1), [&](status_type) noexcept {
                order += 'B';
            }));
        });
        {
            const ruvia::worker_runner_guard runner(owner.attachment_);
            owner.io_.run_for(std::chrono::seconds(2));
        }
        EXPECT_FALSE(owner.attachment_.valid());
        EXPECT_EQ(order, "AB|C");
        EXPECT_EQ(later_c, 1);
        EXPECT_EQ(overdue_c, 1);
    }

    // 3. Completion destroying owned peer cancels it & releases capture; transferring pending peer preserves it.
    {
        ruvia::test::handoff_worker owner;
        std::weak_ptr<int> sib_cap;
        std::string order_d, order_t;
        std::unique_ptr<ruvia::worker_timer_registration> adopted;
        ruvia::worker_timer_registration d_owner, d_surv, t_first;
        asio::post(owner.io_, [&] {
            const auto due = clock_type::time_point::min();
            auto owned_sib = std::make_unique<ruvia::worker_timer_registration>();
            auto cap = std::make_shared<int>(0);
            sib_cap = cap;
            ASSERT_TRUE(owned_sib->schedule(owner.worker_, due + std::chrono::milliseconds(1), [c = std::move(cap)](status_type) noexcept {
                ADD_FAILURE() << "destroyed peer ran";
            }));
            ASSERT_TRUE(d_owner.schedule(owner.worker_, due, [&, s = std::move(owned_sib)](status_type) noexcept {
                (void)s->cancellation();
                order_d += 'A';
            }));
            ASSERT_TRUE(d_surv.schedule(owner.worker_, due + std::chrono::milliseconds(2), [&](status_type) noexcept {
                EXPECT_TRUE(sib_cap.expired());
                order_d += 'B';
            }));

            auto peer = std::make_unique<ruvia::worker_timer_registration>();
            ASSERT_TRUE(peer->schedule(owner.worker_, due + std::chrono::milliseconds(4), [&](status_type) noexcept {
                ASSERT_NE(adopted, nullptr);
                EXPECT_THROW((void)adopted->cancellation(), std::logic_error);
                adopted.reset();
                order_t += 'B';
            }));
            ASSERT_TRUE(t_first.schedule(owner.worker_, due + std::chrono::milliseconds(3), [&order_t, &adopted, p = std::move(peer)](status_type) mutable noexcept {
                EXPECT_TRUE(p->registered());
                adopted = std::move(p);
                order_t += 'A';
            }));
        });
        run_until(owner, [&] {
            return order_d.size() == 2 && order_t.size() == 2;
        });
        retire(owner);
        EXPECT_EQ(order_d, "AB");
        EXPECT_EQ(order_t, "AB");
    }

    // 4. Remote cross-thread cancel beats same-round expiration; quiet cancel overrides queued cancel.
    {
        ruvia::test::handoff_worker owner;
        ruvia::worker_timer_registration trig, notified, withdrawn;
        std::optional<status_type> result;
        asio::post(owner.io_, [&] {
            const auto due = clock_type::time_point::min();
            ASSERT_TRUE(trig.schedule(owner.worker_, due, [&](status_type) noexcept {
                std::jthread([tok = notified.cancellation(), &withdrawn] {
                    tok.cancel();
                    tok.cancel();
                    const auto stale = withdrawn.cancellation();
                    stale.cancel();
                    withdrawn.cancel();
                    stale.cancel();
                }).join();
                EXPECT_FALSE(result);
            }));
            ASSERT_TRUE(notified.schedule(owner.worker_, due, [&](status_type s) noexcept {
                EXPECT_TRUE(owner.worker_.is_current() && !result);
                result = s;
            }));
            ASSERT_TRUE(withdrawn.schedule(owner.worker_, due, [](status_type) noexcept {
                ADD_FAILURE() << "quiet cancel ignored";
            }));
        });
        run_until(owner, [&] {
            return result.has_value();
        }, std::chrono::seconds(5));
        EXPECT_EQ(result, status_type::cancelled);
        retire(owner);
    }
}

TEST(Ruvia, timer_burst_shrink_shutdown_peer_cancel_and_reattach) {
    // 1. Burst drain shrinks slots without ABA collision with stale cancellation.
    ruvia::test::run_on_io_loop([](const ruvia::worker_ref& worker) -> ruvia::task<void> {
        constexpr std::size_t n = 64;
        std::vector<ruvia::worker_timer_registration> first(n), second(n);
        std::size_t first_can = 0, second_exp = 0, second_can = 0;
        for (std::size_t i = 0; i < n; ++i) {
            EXPECT_TRUE(first[i].schedule(worker, clock_type::now() + std::chrono::hours(1), [&](status_type s) noexcept {
                first_can += s == status_type::cancelled ? 1U : 0U;
            }));
        }
        auto stale = first.back().cancellation();
        for (auto& r : first) {
            r.cancel_and_notify();
        }
        (void)co_await ruvia::sleep_for(worker, std::chrono::milliseconds(1));
        for (std::size_t i = 0; i < n; ++i) {
            EXPECT_TRUE(second[i].schedule(worker, clock_type::now() + std::chrono::milliseconds(2), [&](status_type s) noexcept {
                (s == status_type::expired ? second_exp : second_can) += 1U;
            }));
        }
        stale.cancel();
        (void)co_await ruvia::sleep_for(worker, std::chrono::milliseconds(15));
        EXPECT_EQ(first_can, n);
        EXPECT_EQ(second_can, 0U);
        EXPECT_EQ(second_exp, n);
    }, 4);

    // 2. Shutdown retires 2048-timer burst with peer quiet cancellation & cancel_and_notify, then reattach works.
    {
        constexpr std::size_t n = 2048;
        decltype(auto) io = ruvia::test::new_test_io_context();
        ruvia::worker_attachment att(io, {.queue_capacity_ = 4, .blocking_pool_ = nullptr});
        const auto worker = att.worker();
        std::vector<ruvia::worker_timer_registration> regs(n);
        std::vector<unsigned> hits(n);
        ruvia::worker_timer_cancellation stale;
        std::weak_ptr<int> tail_cap;
        asio::post(io, [&] {
            const auto dl = clock_type::now() + std::chrono::hours(1);
            for (std::size_t i = 0; i < n; ++i) {
                auto cap = (i + 1 == n) ? std::make_shared<int>(0) : std::shared_ptr<int>{};
                if (cap) {
                    tail_cap = cap;
                }
                EXPECT_TRUE(regs[i].schedule(worker, dl, [&regs, &hits, &tail_cap, i, cap = std::move(cap)](status_type s) noexcept {
                    (void)cap;
                    EXPECT_EQ(s, status_type::cancelled);
                    ++hits[i];
                    if (i == 0) {
                        regs.back().cancel();
                        EXPECT_TRUE(tail_cap.expired());
                    }
                }));
            }
            stale = regs[0].cancellation();
            regs[1].cancel_and_notify();
            att.request_stop();
        });
        {
            const ruvia::worker_runner_guard runner(att);
            io.run_for(std::chrono::seconds(5));
        }
        ASSERT_FALSE(worker.valid());
        for (std::size_t i = 0; i < n; ++i) {
            EXPECT_FALSE(regs[i].registered());
            EXPECT_EQ(hits[i], i + 1 != n ? 1U : 0U);
        }

        io.restart();
        ruvia::worker_attachment repl(io, {.blocking_pool_ = nullptr});
        const auto repl_worker = repl.worker();
        std::optional<status_type> repl_s;
        asio::post(io, [&] {
            ASSERT_TRUE(regs[0].schedule(repl_worker, clock_type::time_point::min(), [&](status_type s) noexcept {
                repl_s = s;
                repl.request_stop();
            }));
            stale.cancel();
        });
        {
            const ruvia::worker_runner_guard runner(repl);
            io.run_for(std::chrono::seconds(5));
        }
        EXPECT_EQ(repl_s, status_type::expired);
        repl.request_stop();
        io.restart();
        if (repl.valid()) {
            repl.run();
        }
    }
}

TEST(Ruvia, timer_sleep_stoppable_submillisecond_and_shutdown_contracts) {
    using namespace std::chrono;

    ruvia::test::run_on_io_loop([](const ruvia::worker_ref& worker) -> ruvia::task<void> {
        ruvia::stop_source idle, stopped, inflight, unbounded, xthread, late;
        EXPECT_EQ(co_await ruvia::sleep_for(worker, milliseconds(1), idle.token()), ruvia::sleep_status::elapsed);
        EXPECT_EQ(co_await ruvia::sleep_until(worker, clock_type::now() + milliseconds(1), idle.token()), ruvia::sleep_status::elapsed);

        stopped.request_stop();
        const auto t0 = clock_type::now();
        EXPECT_EQ(co_await ruvia::sleep_for(worker, seconds(30), stopped.token()), ruvia::sleep_status::cancelled);
        EXPECT_LE(clock_type::now() - t0, seconds(5));

        const auto cancel_turn_ended = std::make_shared<bool>(false);
        (void)worker.post([&worker, &inflight, cancel_turn_ended] {
            inflight.request_stop();
            EXPECT_TRUE(worker.defer_completion([cancel_turn_ended] {
                *cancel_turn_ended = true;
            }));
        });
        EXPECT_EQ(co_await ruvia::sleep_for(worker, seconds(30), inflight.token()), ruvia::sleep_status::cancelled);
        EXPECT_TRUE(*cancel_turn_ended);

        (void)worker.post([&unbounded] {
            unbounded.request_stop();
        });
        EXPECT_EQ(co_await ruvia::sleep_for(worker, hours::max(), unbounded.token()), ruvia::sleep_status::cancelled);

        std::jthread stopper([&xthread] {
            std::this_thread::sleep_for(milliseconds(5));
            xthread.request_stop();
        });
        const auto xres = co_await ruvia::sleep_for(worker, seconds(30), xthread.token());
        stopper.join();
        EXPECT_EQ(xres, ruvia::sleep_status::cancelled);

        EXPECT_EQ(co_await ruvia::sleep_for(worker, milliseconds(1), late.token()), ruvia::sleep_status::elapsed);
        late.request_stop();
        (void)co_await ruvia::sleep_for(worker, milliseconds(5));

        constexpr auto req = microseconds(1500);
        EXPECT_EQ(ruvia::operation_timeout(req).deadline_from(clock_type::time_point{}), clock_type::time_point{} + req);
        const auto start = clock_type::now();
        EXPECT_EQ(co_await ruvia::sleep_for(worker, req), ruvia::sleep_status::elapsed);
        EXPECT_GE(clock_type::now() - start, req);

        // Wait timeouts resume via deferred completion after timer turn.
        ruvia::pool_lease_scheduler pool(1, worker);
        auto held = co_await pool.acquire();
        if (!held.has_value()) {
            ADD_FAILURE() << "could not acquire pool slot";
            co_return;
        }
        bool marker_ran = false;
        ruvia::worker_timer_registration marker;
        const auto dl = ruvia::deadline_after(milliseconds(50));
        EXPECT_TRUE(marker.schedule(worker, dl, [&](status_type s) noexcept {
            EXPECT_EQ(s, status_type::expired);
            EXPECT_TRUE(worker.defer_completion([&marker_ran] {
                marker_ran = true;
            }));
        }));
        ruvia::task_group scope(worker);
        scope.spawn([](ruvia::pool_lease_scheduler& p, ruvia::operation_options opts, const bool& ran) -> ruvia::task<void> {
            EXPECT_EQ((co_await p.acquire(opts)).status(), ruvia::wait_status::timed_out);
            EXPECT_TRUE(ran);
        }(pool, {.timeout_ = ruvia::operation_timeout(dl)}, marker_ran));
        co_await scope.join();
    });

    // Distinguishes cancelled vs worker_stopping and refuses post-stop sleep/schedule cleanly.
    ruvia::test::run_on_io_loop([](ruvia::worker_attachment& att, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        EXPECT_EQ(co_await ruvia::sleep_for(worker, milliseconds::zero()), ruvia::sleep_status::elapsed);
        ruvia::stop_source stop, idle;
        auto interrupted = ruvia::sleep_for(worker, hours(1), stop.token());
        EXPECT_FALSE(interrupted.await_ready());
        std::optional<ruvia::sleep_status> can_s, stop_s;
        {
            ruvia::task_group scope(worker);
            scope.spawn([](const ruvia::worker_ref& w, ruvia::stop_token tok, std::optional<ruvia::sleep_status>& out) -> ruvia::task<void> {
                out = co_await ruvia::sleep_for(w, hours(1), std::move(tok));
            }(worker, stop.token(), can_s));
            scope.spawn([](const ruvia::worker_ref& w, std::optional<ruvia::sleep_status>& out) -> ruvia::task<void> {
                out = co_await ruvia::sleep_for(w, hours(1));
            }(worker, stop_s));
            stop.request_stop();
            (void)co_await ruvia::sleep_for(worker, milliseconds(1));
            att.request_stop();
            co_await scope.join();
        }
        EXPECT_EQ(can_s, ruvia::sleep_status::cancelled);
        EXPECT_EQ(stop_s, ruvia::sleep_status::worker_stopping);
        EXPECT_FALSE(interrupted.await_suspend(std::noop_coroutine()));
        EXPECT_EQ(interrupted.await_resume(), ruvia::sleep_status::cancelled);
        EXPECT_EQ(co_await ruvia::sleep_for(worker, hours(1)), ruvia::sleep_status::worker_stopping);
        EXPECT_EQ(co_await ruvia::sleep_for(worker, hours(1), idle.token()), ruvia::sleep_status::worker_stopping);
        EXPECT_EQ(co_await ruvia::sleep_for(worker, milliseconds::zero()), ruvia::sleep_status::worker_stopping);
        EXPECT_EQ(co_await ruvia::sleep_until(worker, clock_type::time_point::min()), ruvia::sleep_status::worker_stopping);
        ruvia::worker_timer_registration reg;
        bool invoked = false;
        EXPECT_FALSE(reg.schedule(worker, clock_type::now() + hours(1), [&](status_type) noexcept {
            invoked = true;
        }));
        EXPECT_FALSE(reg.registered() || invoked);
    }, 16);
}

TEST(Ruvia, linked_operation_owns_starter_and_options_until_child_finishes) {
    using starter_type = ruvia::task<int> (*)(const ruvia::operation_options&);
    EXPECT_THROW((void)ruvia::start_linked_operation({}, {}, starter_type{}), std::invalid_argument);

    struct resetting_starter final {
        ruvia::operation_options& options_;
        ruvia::stop_token& host_;
        resetting_starter(ruvia::operation_options& options, ruvia::stop_token& host) noexcept :
            options_(options),
            host_(host) {}
        resetting_starter(resetting_starter&& other) noexcept :
            options_(other.options_),
            host_(other.host_) {
            options_ = {};
            host_ = {};
        }
        ruvia::task<bool> operator()(const ruvia::operation_options& linked) const {
            co_return linked.timeout_.has_value() && linked.stop_token_.stop_requested();
        }
    };

    ruvia::test::run_on_io_loop([](const ruvia::worker_ref& worker) -> ruvia::task<void> {
        ruvia::stop_source source;
        auto token = source.token();
        ruvia::operation_options original{.timeout_ = std::chrono::seconds(1)};
        auto captured = ruvia::start_linked_operation(original, token, resetting_starter(original, token));
        source.request_stop();
        EXPECT_TRUE(co_await std::move(captured));

        for (const bool with_host : {false, true}) {
            ruvia::stop_source host;
            auto value = std::make_shared<int>(42);
            const std::weak_ptr<int> lifetime = value;
            auto operation = ruvia::start_linked_operation({}, with_host ? host.token() : ruvia::stop_token{},
                [value = std::move(value), worker](const ruvia::operation_options& options) -> ruvia::task<int> {
                co_await ruvia::yield(worker);
                co_return options.stop_token_.stop_requested() ? -*value : *value;
            });
            if (lifetime.expired()) {
                ADD_FAILURE() << "cold operation lost its starter";
                co_return;
            }
            host.request_stop();
            const auto result = co_await std::move(operation);
            EXPECT_EQ(result, with_host ? -42 : 42);
            EXPECT_TRUE(lifetime.expired());
        }
    });
}

TEST(Ruvia, operation_steps_require_a_matching_cancellation_or_deadline) {
    const std::system_error aborted(asio::error::operation_aborted);
    const std::system_error timeout(std::make_error_code(std::errc::timed_out));
    const std::system_error disconnected(asio::error::connection_reset);
    ruvia::stop_source stop;
    const ruvia::operation_steps steps({.stop_token_ = stop.token()});
    EXPECT_FALSE(steps.interrupted(aborted));
    stop.request_stop();
    EXPECT_TRUE(steps.interrupted(aborted));
    EXPECT_FALSE(steps.interrupted(timeout));
    EXPECT_FALSE(steps.interrupted(disconnected));

    const ruvia::operation_steps expired({.timeout_ = ruvia::operation_timeout((std::chrono::steady_clock::time_point::min)())});
    EXPECT_TRUE(expired.interrupted(timeout));
    EXPECT_FALSE(expired.interrupted(aborted));

    ruvia::test::post_on_io_loop([&aborted, &disconnected](ruvia::worker_attachment& attachment, const ruvia::worker_ref&) {
        const ruvia::operation_steps active({});
        EXPECT_FALSE(active.interrupted(aborted));
        attachment.request_stop();
        EXPECT_TRUE(active.interrupted(aborted));
        EXPECT_FALSE(active.interrupted(disconnected));
    });
}

TEST(Ruvia, operation_abort_guard_and_linked_operation_contracts) {
    bool lane_active = true;
    EXPECT_THROW((void)ruvia::acquire_lane(lane_active, nullptr), std::logic_error);
    EXPECT_THROW(ruvia::operation_abort_guard::throw_cause(ruvia::operation_abort_cause::cancelled, nullptr), std::system_error);

    {
        ruvia::test::handoff_worker owner(4);
        ruvia::stop_source stop, stop2;
        int calls = 0;
        const auto interrupt = [&owner, &calls]() noexcept {
            EXPECT_TRUE(owner.worker_.is_current());
            ++calls;
        };
        EXPECT_THROW((void)ruvia::operation_abort_guard(owner.worker_, {.stop_token_ = stop.token()}, interrupt, "off"), std::logic_error);
        std::optional<ruvia::operation_abort_guard> running;
        {
            const ruvia::worker_runner_guard runner(owner.attachment_);
            EXPECT_THROW((void)ruvia::operation_abort_guard(owner.worker_, {}, nullptr, "no_cb"), std::invalid_argument);
            EXPECT_THROW((void)ruvia::operation_abort_guard(owner.worker_, {}, interrupt, nullptr), std::invalid_argument);
            running.emplace(owner.worker_, ruvia::operation_options{.stop_token_ = stop.token()}, interrupt, "stop");
        }
        stop.request_stop();
        EXPECT_EQ(calls, 0);
        owner.poll_as_runner();
        EXPECT_EQ(calls, 1);
        EXPECT_EQ(running->cause(), ruvia::operation_abort_cause::cancelled);

        asio::post(owner.io_, [&] {
            running.reset();
            try {
                (void)ruvia::operation_abort_guard(owner.worker_, {.timeout_ = ruvia::operation_timeout((std::chrono::steady_clock::time_point::min)()), .stop_token_ = stop.token()}, interrupt, "stopped");
                FAIL() << "pre-cancelled operation admitted";
            } catch (const std::system_error& error) {
                EXPECT_EQ(error.code(), std::errc::operation_canceled);
            }
            running.emplace(owner.worker_, ruvia::operation_options{.timeout_ = std::chrono::hours(1), .stop_token_ = stop2.token()}, interrupt, "stopping");
            owner.attachment_.request_stop();
        });
        owner.attachment_.run();
        EXPECT_EQ(calls, 2);
        EXPECT_EQ(running->cause(), ruvia::operation_abort_cause::worker_stopping);
        running.reset();

        const ruvia::operation_steps steps({.timeout_ = std::chrono::seconds(1), .stop_token_ = stop.token()});
        EXPECT_FALSE(steps.interrupted_by(ruvia::operation_abort_cause::worker_stopping));
        EXPECT_TRUE(steps.interrupted_by(ruvia::operation_abort_cause::cancelled));
    }

    // start_linked_operation cancels on either user or host stop.
    struct probe final {
        int* count_;
        void on_interrupt() noexcept {
            ++*count_;
        }
    };
    int typed_calls = 0;
    ruvia::test::run_on_io_loop([&](const ruvia::worker_ref& worker) -> ruvia::task<void> {
        const auto starter = [&worker](const ruvia::operation_options& opts) -> ruvia::task<ruvia::sleep_status> {
            return [](const ruvia::worker_ref& w, ruvia::stop_token tok) -> ruvia::task<ruvia::sleep_status> {
                co_return co_await ruvia::sleep_for(w, std::chrono::hours(1), std::move(tok));
            }(worker, opts.stop_token_);
        };
        for (const bool stop_host : {false, true}) {
            ruvia::stop_source user, host;
            ruvia::sleep_status status = ruvia::sleep_status::elapsed;
            ruvia::task_group scope(worker);
            scope.spawn([](ruvia::task<ruvia::sleep_status> op, ruvia::sleep_status& out) -> ruvia::task<void> {
                out = co_await std::move(op);
            }(ruvia::start_linked_operation({.stop_token_ = user.token()}, host.token(), starter), status));
            (stop_host ? host : user).request_stop();
            co_await scope.join();
            EXPECT_EQ(status, ruvia::sleep_status::cancelled);
            EXPECT_EQ(user.stop_requested(), !stop_host);
            EXPECT_EQ(host.stop_requested(), stop_host);
        }
        probe p{&typed_calls};
        {
            ruvia::stop_source source;
            const ruvia::operation_abort_guard guard(worker, {.timeout_ = std::chrono::hours(1), .stop_token_ = source.token()},
                ruvia::function_ref<void() noexcept>::from_member<&probe::on_interrupt>(p), "stop");
            source.request_stop();
            EXPECT_TRUE(guard.interrupted());
            EXPECT_EQ(guard.cause(), ruvia::operation_abort_cause::cancelled);
            EXPECT_THROW(guard.throw_if_interrupted(), std::system_error);
        }
        {
            ruvia::stop_source user, host;
            const ruvia::optional_operation_link linked({.stop_token_ = user.token()}, host.token());
            EXPECT_FALSE(linked.options().stop_token_.stop_requested());
            host.request_stop();
            EXPECT_TRUE(linked.options().stop_token_.stop_requested());
        }
    });
    EXPECT_EQ(typed_calls, 1);
}

template <typename result_type>
bool check_cold_frame(bool cross_thread) {
    struct frame_alloc final {
        explicit frame_alloc(ruvia::test::payload_tracker& t) :
            values_(256, 0, ruvia::test::counting_allocator<int>(t)) {}
        std::vector<int, ruvia::test::counting_allocator<int>> values_;
    };
    const auto make_task = [](frame_alloc f, bool& ran) -> ruvia::task<result_type> {
        ran = true;
        if constexpr (std::is_void_v<result_type>) {
            co_return;
        } else {
            co_return static_cast<int>(f.values_.size());
        }
    };
    ruvia::test::payload_tracker tracker;
    bool ran = false;
    std::optional<ruvia::task<result_type>> task;
    auto run_step = [cross_thread](auto&& fn) {
        if (cross_thread) {
            std::thread(fn).join();
        } else {
            fn();
        }
    };
    run_step([&] {
        task.emplace(make_task(frame_alloc(tracker), ran));
    });
    if (ran || tracker.live() == 0U) {
        return false;
    }
    run_step([&] {
        task.reset();
    });
    return !ran && tracker.live() == 0U;
}

TEST(Ruvia, cold_task_frame_allocations_same_and_cross_thread) {
    for (const bool cross : {false, true}) {
        EXPECT_TRUE(check_cold_frame<void>(cross));
        EXPECT_TRUE(check_cold_frame<int>(cross));
    }
}

TEST(RuviaDeathTest, sleep_operation_terminates_when_destroyed_before_await_resume) {
    const auto verify = [] {
        ruvia::test::handoff_worker owner(4);
        const ruvia::worker_runner_guard runner(owner.attachment_);
        ruvia::stop_source stop;
        auto sleep_op = ruvia::sleep_for(owner.worker_, std::chrono::hours(1), stop.token());
        ASSERT_FALSE(sleep_op.await_ready());
        ASSERT_TRUE(sleep_op.await_suspend(std::noop_coroutine()));
        stop.request_stop();
        while (owner.io_.poll() != 0U) {
        }
        ruvia::test::exit_success_on_terminate();
    };
    ASSERT_EXIT(
        {
            verify();
            std::_Exit(EXIT_FAILURE);
        },
        ::testing::ExitedWithCode(EXIT_SUCCESS), "");
}

}  // namespace worker_timer_tests
