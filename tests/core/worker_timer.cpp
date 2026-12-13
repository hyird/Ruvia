#include "ruvia/worker_timer.h"

#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <future>
#include <limits>
#include <memory>
#include <optional>
#include <ratio>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/io_context.hpp>
#include <asio/post.hpp>
#include <gtest/gtest.h>

#include "ruvia/asio_bridge.h"
#include "ruvia/channel.h"
#include "ruvia/event_loop.h"
#include "ruvia/move_only_function.h"
#include "ruvia/one_shot.h"
#include "ruvia/operation_interrupt.h"
#include "ruvia/operation_options.h"
#include "ruvia/pool_lease.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/task_scope.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_wait.h"
#include "worker_task_fixture.h"

namespace worker_timer_tests {

template <typename worker_type>
concept can_start_wait_bounds = requires(ruvia::wait_bounds& bounds, worker_type&& worker) {
    bounds.start(std::forward<worker_type>(worker), "wrong worker");
};

static_assert(can_start_wait_bounds<ruvia::worker_ref&>);
static_assert(can_start_wait_bounds<const ruvia::worker_ref&>);
static_assert(!can_start_wait_bounds<ruvia::worker_ref&&>);
static_assert(!can_start_wait_bounds<const ruvia::worker_ref&&>);

template <typename bounds_type>
concept can_borrow_wait_token = requires(bounds_type&& bounds) {
    { std::forward<bounds_type>(bounds).token() } -> std::same_as<const ruvia::stop_token&>;
};

static_assert(can_borrow_wait_token<ruvia::wait_bounds&>);
static_assert(can_borrow_wait_token<const ruvia::wait_bounds&>);
static_assert(!can_borrow_wait_token<ruvia::wait_bounds&&>);
static_assert(!can_borrow_wait_token<const ruvia::wait_bounds&&>);

template <typename worker_type, typename... token_types>
concept can_sleep_for = requires(worker_type&& worker, token_types&&... tokens) { ruvia::sleep_for(std::forward<worker_type>(worker), std::chrono::milliseconds(1), std::forward<token_types>(tokens)...); };

template <typename worker_type, typename... token_types>
concept can_sleep_until = requires(worker_type&& worker, token_types&&... tokens) { ruvia::sleep_until(std::forward<worker_type>(worker), std::chrono::steady_clock::time_point{}, std::forward<token_types>(tokens)...); };

static_assert(can_sleep_for<ruvia::worker_ref&>);
static_assert(can_sleep_for<const ruvia::worker_ref&>);
static_assert(!can_sleep_for<ruvia::worker_ref&&>);
static_assert(!can_sleep_for<const ruvia::worker_ref&&>);
static_assert(can_sleep_for<const ruvia::worker_ref&, ruvia::stop_token>);
static_assert(!can_sleep_for<const ruvia::worker_ref&&, ruvia::stop_token>);
static_assert(can_sleep_until<ruvia::worker_ref&>);
static_assert(can_sleep_until<const ruvia::worker_ref&>);
static_assert(!can_sleep_until<ruvia::worker_ref&&>);
static_assert(!can_sleep_until<const ruvia::worker_ref&&>);
static_assert(can_sleep_until<const ruvia::worker_ref&, ruvia::stop_token>);
static_assert(!can_sleep_until<const ruvia::worker_ref&&, ruvia::stop_token>);

bool timer_duration_conversions_preserve_integer_ticks_and_saturate() {
    using namespace std::chrono;
    for (const nanoseconds value : {nanoseconds(9'000'000'000'000'000'001LL), nanoseconds(-9'000'000'000'000'000'001LL), nanoseconds(1), nanoseconds(-1)}) {
        if (ruvia::saturating_duration_cast(value) != duration_cast<steady_clock::duration>(value)) {
            return false;
        }
    }
    const milliseconds coarse(9'000'000'000'001LL);
    using picoseconds_type = duration<std::int64_t, std::pico>;
    const picoseconds_type fine(9'223'000'000'000'001'000LL);
    if (ruvia::saturating_duration_cast(coarse) != duration_cast<steady_clock::duration>(coarse) || ruvia::saturating_duration_cast(fine) != duration_cast<steady_clock::duration>(fine) || ruvia::saturating_duration_cast(seconds::max()) != steady_clock::duration::max() || ruvia::saturating_duration_cast(seconds::min()) != steady_clock::duration::min() || ruvia::saturating_duration_cast(duration<std::uint64_t, std::nano>((std::numeric_limits<std::uint64_t>::max)())) != steady_clock::duration::max()) {
        return false;
    }
    return ruvia::ceil_milliseconds(duration_cast<steady_clock::duration>(nanoseconds(9'000'000'000'000'000'001LL))) == milliseconds(9'000'000'000'001LL) && ruvia::ceil_milliseconds(duration_cast<steady_clock::duration>(milliseconds(1))) == milliseconds(1) && ruvia::ceil_milliseconds(duration_cast<steady_clock::duration>(nanoseconds(1))) == milliseconds(1) && ruvia::ceil_milliseconds(steady_clock::duration::min()) == milliseconds::zero();
}

bool timer_immediate_shutdown_works() {
    asio::io_context io_context;
    for (int attempt_value = 0; attempt_value < 32; ++attempt_value) {
        io_context.restart();
        auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 2});
        const auto loop_for_worker_value = attachment.loop();
        const auto worker_value = loop_for_worker_value.worker();
        ruvia::worker_timer_registration registration;
        std::promise<void> stopped;
        auto stopped_ready = stopped.get_future();
        asio::post(io_context, [&] {
            EXPECT_TRUE(registration.schedule(worker_value, std::chrono::steady_clock::now() + std::chrono::hours(1), [](ruvia::worker_timer_status) noexcept {}));
            attachment.request_stop();
            asio::post(io_context, [&] {
                stopped.set_value();
            });
        });
        std::thread worker_thread([&] {
            attachment.run();
        });
        stopped_ready.get();
        worker_thread.join();
    }
    return true;
}

bool off_worker_cancellation_can_race_with_timer_shutdown() {
    for (int attempt_value = 0; attempt_value < 64; ++attempt_value) {
        asio::io_context io_context;
        auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8});
        const auto loop_for_worker_value = attachment.loop();
        const auto worker_value = loop_for_worker_value.worker();
        ruvia::worker_timer_registration registration;
        ruvia::worker_timer_cancellation cancellation;
        std::barrier start(2);
        std::atomic_int completions{0};

        asio::post(io_context, [&] {
            EXPECT_TRUE(registration.schedule(worker_value, std::chrono::steady_clock::now() + std::chrono::hours(1), [&](ruvia::worker_timer_status outcome) noexcept {
                if (outcome == ruvia::worker_timer_status::cancelled) {
                    completions.fetch_add(1, std::memory_order_relaxed);
                }
            }));
            cancellation = registration.cancellation();
            start.arrive_and_wait();
            attachment.request_stop();
        });

        std::thread worker_thread([&] {
            attachment.run();
        });
        std::thread cancelling_thread([&] {
            start.arrive_and_wait();
            for (int call = 0; call < 64; ++call) {
                cancellation.cancel();
            }
        });
        cancelling_thread.join();
        worker_thread.join();
        if (completions.load(std::memory_order_relaxed) != 1) {
            return false;
        }
    }
    return true;
}

bool off_worker_cancellation_after_context_stop_does_not_expire_later() {
    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 2});
    const auto loop_for_worker_value = attachment.loop();
    const auto worker_value = loop_for_worker_value.worker();
    auto registration = std::make_unique<ruvia::worker_timer_registration>();
    bool expired = false;
    bool cancelled = false;

    asio::post(io_context, [&] {
        EXPECT_TRUE(registration->schedule(worker_value, std::chrono::steady_clock::now() + std::chrono::milliseconds(1), [&](ruvia::worker_timer_status outcome) noexcept {
            expired = outcome == ruvia::worker_timer_status::expired;
            cancelled = outcome == ruvia::worker_timer_status::cancelled;
        }));
        io_context.stop();
    });
    attachment.run();

    // Destroying a registration outside the stopped context quietly cancels
    // its callback, including when the caller later restarts the context.
    registration.reset();

    io_context.restart();
    io_context.run_for(std::chrono::milliseconds(20));
    attachment.request_stop();
    return !expired && !cancelled;
}

bool off_worker_cancellation_before_queued_stop_timers_does_not_invoke_callback() {
    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 4});
    const auto loop_for_worker_value = attachment.loop();
    const auto worker_value = loop_for_worker_value.worker();
    auto registration = std::make_unique<ruvia::worker_timer_registration>();
    bool invoked = false;

    asio::post(io_context, [&] {
        EXPECT_TRUE(registration->schedule(worker_value, std::chrono::steady_clock::now() + std::chrono::hours(1), [&invoked](ruvia::worker_timer_status) noexcept {
            invoked = true;
        }));
        io_context.stop();
    });
    attachment.run();

    attachment.request_stop();
    registration.reset();

    io_context.restart();
    attachment.run();
    return !invoked;
}

bool explicit_timer_cancellation_notifies_after_quiet_destruction() {
    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 2});
    const auto loop_for_worker_value = attachment.loop();
    const auto worker_value = loop_for_worker_value.worker();
    auto registration = std::make_unique<ruvia::worker_timer_registration>();
    bool cancelled = false;

    asio::post(io_context, [&] {
        EXPECT_TRUE(registration->schedule(worker_value, std::chrono::steady_clock::now() + std::chrono::hours(1), [&cancelled](ruvia::worker_timer_status outcome) noexcept {
            cancelled = outcome == ruvia::worker_timer_status::cancelled;
        }));
        registration->cancel_and_notify();
        registration.reset();
        io_context.stop();
    });
    attachment.run();

    io_context.restart();
    while (io_context.poll() != 0) {
    }
    attachment.request_stop();
    return cancelled;
}

bool on_worker_token_cancellation_followed_by_owner_cancel_withdraws_callback() {
    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 4});
    const auto loop_for_worker_value = attachment.loop();
    const auto worker_value = loop_for_worker_value.worker();
    struct timer_owner final {
        ruvia::worker_timer_registration registration_;
    };
    auto owner = std::make_unique<timer_owner>();
    // The posted cancellation turn runs only after this handler returns, so a
    // callback that runs at all runs after the owner was destroyed.
    bool callback_ran = false;
    auto capture = std::make_shared<int>(1);
    std::weak_ptr<int> weak_capture = capture;

    asio::post(io_context, [&] {
        static_cast<void>(owner->registration_.schedule(worker_value, std::chrono::steady_clock::now(), [&callback_ran, captured = std::move(capture)](ruvia::worker_timer_status) noexcept {
            static_cast<void>(captured);
            callback_ran = true;
        }));
        auto cancellation = owner->registration_.cancellation();
        cancellation.cancel();
        owner->registration_.cancel();
        owner.reset();
        attachment.request_stop();
    });
    attachment.run();
    return !callback_ran && weak_capture.expired();
}

ruvia::task<void> mark_after_sleep(ruvia::worker_ref worker_value, bool& completed, bool& reported_elapsed) {
    reported_elapsed = co_await ruvia::sleep_for(worker_value, std::chrono::hours(1)) == ruvia::sleep_status::elapsed;
    completed = true;
}

ruvia::task<void> exercise(ruvia::event_loop_attachment& attachment, ruvia::worker_ref worker_value, bool& success) {
    const bool first_sleep_elapsed = co_await ruvia::sleep_for(worker_value, std::chrono::milliseconds(1)) == ruvia::sleep_status::elapsed;

    bool expired = false;
    bool cancelled = false;
    ruvia::worker_timer_registration expired_timer;
    const bool expired_scheduled = expired_timer.schedule(worker_value, std::chrono::steady_clock::now(), [&expired](ruvia::worker_timer_status outcome) noexcept {
        expired = outcome == ruvia::worker_timer_status::expired;
    });
    ruvia::worker_timer_registration cancelled_timer;
    const bool cancelled_scheduled = cancelled_timer.schedule(worker_value, std::chrono::steady_clock::now() + std::chrono::hours(1), [&cancelled](ruvia::worker_timer_status outcome) noexcept {
        cancelled = outcome == ruvia::worker_timer_status::cancelled;
    });
    bool quiet_invoked = false;
    ruvia::worker_timer_registration quiet_timer;
    const bool quiet_scheduled = quiet_timer.schedule(worker_value, std::chrono::steady_clock::now() + std::chrono::hours(1), [&quiet_invoked](ruvia::worker_timer_status) noexcept {
        quiet_invoked = true;
    });
    if (!expired_scheduled || !cancelled_scheduled || !quiet_scheduled || !expired_timer.registered() || !cancelled_timer.registered() || !quiet_timer.registered()) {
        co_return;
    }
    cancelled_timer.cancel_and_notify();
    // The owner-side cancel() never delivers the completion.
    quiet_timer.cancel();
    static_cast<void>(co_await ruvia::sleep_for(worker_value, std::chrono::milliseconds(1)));

    bool cancelled_sleep_resumed = false;
    bool cancelled_sleep_reported_elapsed = true;
    ruvia::task_scope scope(worker_value);
    scope.spawn(mark_after_sleep(worker_value, cancelled_sleep_resumed, cancelled_sleep_reported_elapsed));
    attachment.request_stop();
    co_await scope.join();
    // A normal sleep reports elapsed; a shutdown-cancelled sleep resumes but
    // reports not-elapsed so a periodic loop can stop instead of re-sleeping.
    success = expired && cancelled && !quiet_invoked && first_sleep_elapsed && cancelled_sleep_resumed && !cancelled_sleep_reported_elapsed;
}

// A framework-provided wait that ignores the caller's stop token is a hole in
// every deadline built on that token. These pin that sleep_for's stoppable
// overload closes it, and that stopping it does not depend on the timer having
// been long enough to notice.
ruvia::task<void> exercise_stoppable_sleep(const ruvia::worker_ref& worker_value, bool& success) {
    success = false;

    // Not stopped: the sleep runs to completion and reports elapsed.
    ruvia::stop_source idle;
    if (co_await ruvia::sleep_for(worker_value, std::chrono::milliseconds(1), idle.token()) != ruvia::sleep_status::elapsed) {
        co_return;
    }
    if (co_await ruvia::sleep_until(worker_value, std::chrono::steady_clock::now() + std::chrono::milliseconds(1), idle.token()) != ruvia::sleep_status::elapsed) {
        co_return;
    }

    // Already stopped before the call: must not suspend for the full duration.
    ruvia::stop_source stopped;
    stopped.request_stop();
    const auto before = std::chrono::steady_clock::now();
    if (co_await ruvia::sleep_for(worker_value, std::chrono::seconds(30), stopped.token()) != ruvia::sleep_status::cancelled) {
        co_return;
    }
    if (std::chrono::steady_clock::now() - before > std::chrono::seconds(5)) {
        co_return;
    }

    // Stopped while suspended: the deferred cancel has to cut a sleep that is
    // already parked on the timer queue, which is the case the whole overload
    // exists for.
    ruvia::stop_source inflight;
    const auto cancel_turn_ended = std::make_shared<bool>(false);
    static_cast<void>(worker_value.post([&worker_value, &inflight, cancel_turn_ended] {
        inflight.request_stop();
        // The cancellation handler is already queued ahead of this marker.
        EXPECT_TRUE(worker_value.defer_completion([cancel_turn_ended] {
            *cancel_turn_ended = true;
        }));
    }));
    const auto parked = std::chrono::steady_clock::now();
    if (co_await ruvia::sleep_for(worker_value, std::chrono::seconds(30), inflight.token()) != ruvia::sleep_status::cancelled) {
        co_return;
    }
    if (!*cancel_turn_ended || std::chrono::steady_clock::now() - parked > std::chrono::seconds(5)) {
        co_return;
    }

    // An unbounded delay saturates instead of overflowing into a negative
    // duration that would report elapsed without ever suspending.
    ruvia::stop_source unbounded;
    static_cast<void>(worker_value.post([&unbounded] {
        unbounded.request_stop();
    }));
    if (co_await ruvia::sleep_for(worker_value, std::chrono::hours::max(), unbounded.token()) != ruvia::sleep_status::cancelled) {
        co_return;
    }

    // Cancellation from another thread must resume the sleeping task with the
    // public cancelled outcome.
    ruvia::stop_source cross_thread;
    std::thread stopper([&cross_thread] {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        cross_thread.request_stop();
    });
    const auto cross_thread_result = co_await ruvia::sleep_for(worker_value, std::chrono::seconds(30), cross_thread.token());
    stopper.join();
    if (cross_thread_result != ruvia::sleep_status::cancelled) {
        co_return;
    }

    // A stop that arrives long after the sleep already finished must be a
    // no-op, not a use-after-free of the awaiter's timer registration.
    ruvia::stop_source late;
    if (co_await ruvia::sleep_for(worker_value, std::chrono::milliseconds(1), late.token()) != ruvia::sleep_status::elapsed) {
        co_return;
    }
    late.request_stop();
    static_cast<void>(co_await ruvia::sleep_for(worker_value, std::chrono::milliseconds(5)));

    success = true;
}

bool stoppable_sleep_works() {
    // Keep token cancellation independent of the shutdown cases above.
    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8});
    const auto loop_for_worker_value = attachment.loop();
    const auto worker_value = loop_for_worker_value.worker();
    bool success = false;
    asio::co_spawn(io_context, ruvia::as_awaitable(exercise_stoppable_sleep(worker_value, success)), [&attachment](std::exception_ptr failure) {
        attachment.request_stop();
        if (failure) {
            std::rethrow_exception(failure);
        }
    });
    attachment.run();
    attachment.request_stop();
    return success;
}

ruvia::task<void> receive_through_timer_stop(ruvia::channel_receiver<int>& receiver, ruvia::wait_status& status) {
    const auto result_value = co_await receiver.receive({.timeout_ = std::chrono::hours(1)});
    status = result_value.status();
}

ruvia::task<void> acquire_after_timer_stop(ruvia::pool_lease_scheduler& pool, std::optional<ruvia::wait_result<std::size_t>>& result) {
    result.emplace(co_await pool.acquire({.timeout_ = std::chrono::milliseconds(1)}));
}

// Once the worker stops, every timed primitive reports its shutdown result
// instead of throwing, whether it was pending or starts later.
ruvia::task<void> exercise_after_timer_stop(ruvia::event_loop_attachment& attachment, bool& success) {
    success = false;
    const auto loop = attachment.loop();
    const auto& worker_value = loop.worker();
    EXPECT_EQ(co_await ruvia::sleep_for(worker_value, std::chrono::milliseconds::zero()), ruvia::sleep_status::elapsed);
    auto [sender, receiver] = ruvia::make_channel<int>(worker_value, {.capacity_ = 1});
    auto [completion, one_shot_receiver] = ruvia::make_one_shot<int>(worker_value);

    auto pending_status = ruvia::wait_status::value;
    {
        ruvia::task_scope scope(worker_value);
        scope.spawn(receive_through_timer_stop(receiver, pending_status));
        // Let the receive park on its deadline before the worker stops.
        static_cast<void>(co_await ruvia::sleep_for(worker_value, std::chrono::milliseconds(1)));
        attachment.request_stop();
        co_await scope.join();
    }
    if (pending_status != ruvia::wait_status::worker_stopping) {
        co_return;
    }

    if (co_await ruvia::sleep_for(worker_value, std::chrono::hours(1)) != ruvia::sleep_status::worker_stopping) {
        co_return;
    }
    ruvia::stop_source idle;
    if (co_await ruvia::sleep_for(worker_value, std::chrono::hours(1), idle.token()) != ruvia::sleep_status::worker_stopping) {
        co_return;
    }
    EXPECT_EQ(co_await ruvia::sleep_for(worker_value, std::chrono::milliseconds::zero()), ruvia::sleep_status::worker_stopping);
    EXPECT_EQ(co_await ruvia::sleep_until(worker_value, std::chrono::steady_clock::time_point::min()), ruvia::sleep_status::worker_stopping);
    if ((co_await receiver.receive({.timeout_ = std::chrono::hours(1)})).status() != ruvia::wait_status::worker_stopping) {
        co_return;
    }
    if ((co_await one_shot_receiver.wait({.timeout_ = std::chrono::hours(1)})).status() != ruvia::wait_status::worker_stopping) {
        co_return;
    }

    ruvia::worker_timer_registration registration;
    bool invoked = false;
    const bool scheduled = registration.schedule(worker_value, std::chrono::steady_clock::now() + std::chrono::hours(1), [&invoked](ruvia::worker_timer_status) noexcept {
        invoked = true;
    });
    if (scheduled || registration.registered() || invoked) {
        co_return;
    }

    // A free slot is still leased; a saturated timed acquire reports the
    // shutdown like every other timed primitive.
    ruvia::pool_lease_scheduler pool(1, worker_value);
    const auto held = co_await pool.acquire();
    if (!held.has_value()) {
        co_return;
    }
    std::optional<ruvia::wait_result<std::size_t>> waiting_result;
    {
        ruvia::task_scope scope(worker_value);
        scope.spawn(acquire_after_timer_stop(pool, waiting_result));
        co_await scope.join();
    }
    pool.release(held.value());
    success = waiting_result.has_value() && waiting_result->status() == ruvia::wait_status::worker_stopping;
}

bool timed_primitives_report_timer_stop() {
    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 16});
    bool success = false;
    ruvia::test::run_worker_tasks(attachment, exercise_after_timer_stop(attachment, success));
    return success;
}

// An expired registration is released by its worker and may be rescheduled on
// another; a still-pending one is rejected until it is cancelled.
bool expired_registration_reschedules_on_another_worker() {
    asio::io_context first_context;
    asio::io_context second_context;
    auto first = ruvia::event_loop_attachment(first_context, {.queue_capacity_ = 8});
    auto second = ruvia::event_loop_attachment(second_context, {.queue_capacity_ = 8});
    const auto loop_for_first_worker = first.loop();
    const auto first_worker = loop_for_first_worker.worker();
    const auto loop_for_second_worker = second.loop();
    const auto second_worker = loop_for_second_worker.worker();
    ruvia::worker_timer_registration expiring;
    ruvia::worker_timer_registration pending;
    bool first_expired = false;
    bool second_expired = false;
    bool pending_rejected = false;
    bool cancelled_rescheduled = false;
    const auto drive = [](asio::io_context& context) {
        context.restart();
        context.run_for(std::chrono::milliseconds(20));
    };
    const auto retire = [](ruvia::event_loop_attachment& attachment, asio::io_context& context) {
        attachment.request_stop();
        context.restart();
        attachment.run();
    };

    const auto first_post = first_worker.post([&] {
        static_cast<void>(expiring.schedule(first_worker, std::chrono::steady_clock::now(), [&first_expired](ruvia::worker_timer_status outcome) noexcept {
            first_expired = outcome == ruvia::worker_timer_status::expired;
        }));
        static_cast<void>(pending.schedule(first_worker, std::chrono::steady_clock::now() + std::chrono::hours(1), [](ruvia::worker_timer_status) noexcept {}));
    });
    if (!first_post.accepted()) {
        return false;
    }
    drive(first_context);

    const auto second_post = second_worker.post([&] {
        try {
            static_cast<void>(pending.schedule(second_worker, std::chrono::steady_clock::now(), [](ruvia::worker_timer_status) noexcept {}));
        } catch (const std::logic_error&) {
            pending_rejected = true;
        }
        static_cast<void>(expiring.schedule(second_worker, std::chrono::steady_clock::now(), [&second_expired](ruvia::worker_timer_status outcome) noexcept {
            second_expired = outcome == ruvia::worker_timer_status::expired;
        }));
    });
    if (!second_post.accepted()) {
        return false;
    }
    drive(second_context);

    // Cancellation from this thread is applied on the first worker.
    pending.cancel();
    drive(first_context);
    const auto rescheduled_post = second_worker.post([&] {
        cancelled_rescheduled = pending.schedule(second_worker, std::chrono::steady_clock::now() + std::chrono::hours(1), [](ruvia::worker_timer_status) noexcept {});
        pending.cancel();
    });
    if (!rescheduled_post.accepted()) {
        return false;
    }
    drive(second_context);
    retire(first, first_context);
    retire(second, second_context);
    return first_expired && second_expired && pending_rejected && cancelled_rescheduled;
}

template <typename callback_type>
concept timer_schedulable_with = requires(ruvia::worker_timer_registration& reg, const ruvia::worker_ref& worker, std::chrono::steady_clock::time_point deadline, callback_type&& cb) {
    reg.schedule(worker, deadline, std::forward<callback_type>(cb));
};

bool timer_callback_failure_preserves_remaining_operations() {
    static_assert(!timer_schedulable_with<decltype([](ruvia::worker_timer_status) {
        throw std::runtime_error("timer completion must be noexcept");
    })>);
    static_assert(timer_schedulable_with<decltype([](ruvia::worker_timer_status) noexcept {})>);

    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8});
    const auto loop_for_worker_value = attachment.loop();
    const auto worker_value = loop_for_worker_value.worker();
    ruvia::worker_timer_registration registration;
    bool empty_rejected = false;
    try {
        static_cast<void>(registration.schedule(worker_value, std::chrono::steady_clock::now(), nullptr));
    } catch (const std::invalid_argument&) {
        empty_rejected = true;
    }
    attachment.request_stop();
    attachment.run();
    return empty_rejected && !registration.registered();
}

// A completion that re-arms an already-due deadline must not keep one timer
// pass running: other handlers, such as I/O and stop controls, run between
// rounds.
bool self_rescheduling_due_timer_yields_to_other_handlers() {
    constexpr int round_limit = 256;
    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8});
    const auto loop_for_worker_value = attachment.loop();
    const auto worker_value = loop_for_worker_value.worker();
    ruvia::worker_timer_registration timer;
    int rounds = 0;
    int rounds_before_handler = -1;
    ruvia::move_only_function<void(ruvia::worker_timer_status) noexcept> tick;
    tick = [&](ruvia::worker_timer_status outcome) noexcept {
        if (outcome != ruvia::worker_timer_status::expired) {
            return;
        }
        if (++rounds == 1) {
            asio::post(io_context, [&] {
                rounds_before_handler = rounds;
                io_context.stop();
            });
        }
        if (rounds < round_limit && rounds_before_handler < 0) {
            static_cast<void>(timer.schedule(worker_value, std::chrono::steady_clock::now(), [&tick](ruvia::worker_timer_status next) noexcept {
                tick(next);
            }));
        }
    };
    asio::post(io_context, [&] {
        static_cast<void>(timer.schedule(worker_value, std::chrono::steady_clock::now(), [&tick](ruvia::worker_timer_status next) noexcept {
            tick(next);
        }));
    });
    io_context.run();
    attachment.request_stop();
    io_context.restart();
    attachment.run();
    return rounds_before_handler >= 1 && rounds_before_handler < round_limit;
}

bool self_rescheduling_due_timer_preserves_other_expirations() {
    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8});
    const auto loop_for_worker = attachment.loop();
    const auto worker = loop_for_worker.worker();
    ruvia::worker_timer_registration repeating;
    ruvia::worker_timer_registration other;
    const auto earlier = std::chrono::steady_clock::now() - std::chrono::seconds(2);
    std::string order;
    int rounds = 0;
    ruvia::move_only_function<void(ruvia::worker_timer_status) noexcept> tick;
    tick = [&](ruvia::worker_timer_status outcome) noexcept {
        if (outcome != ruvia::worker_timer_status::expired) {
            return;
        }
        order += 'A';
        if (++rounds < 3) {
            static_cast<void>(repeating.schedule(worker, earlier, [&](ruvia::worker_timer_status next) noexcept {
                tick(next);
            }));
        } else {
            // The last expected expiration retires the loop so run() returns.
            attachment.request_stop();
        }
    };
    asio::post(io_context, [&] {
        static_cast<void>(repeating.schedule(worker, earlier, [&](ruvia::worker_timer_status next) noexcept {
            tick(next);
        }));
        static_cast<void>(other.schedule(worker, earlier + std::chrono::seconds(1), [&](ruvia::worker_timer_status outcome) noexcept {
            if (outcome == ruvia::worker_timer_status::expired) {
                order += 'B';
            }
        }));
    });
    io_context.run();
    return order == "ABAA";
}

struct stop_during_move_state final {
    ruvia::event_loop_attachment* attachment_;
    int trigger_;
    int moves_{};
    int completions_{};
    bool stopped_{};
    bool cancelled_{};
};

struct stop_during_move_callback final {
    stop_during_move_state* state_;
    explicit stop_during_move_callback(stop_during_move_state& value) noexcept :
        state_(&value) {}
    stop_during_move_callback(const stop_during_move_callback&) = delete;
    stop_during_move_callback(stop_during_move_callback&& other) noexcept :
        state_(other.state_) {
        if (++state_->moves_ == state_->trigger_) {
            state_->stopped_ = true;
            state_->attachment_->request_stop();
        }
    }
    void operator()(ruvia::worker_timer_status outcome) noexcept {
        ++state_->completions_;
        state_->cancelled_ = outcome == ruvia::worker_timer_status::cancelled;
    }
};

// stop() cancels the worker's timers on its thread after it returns, so the
// registration is inspected once a sleep proves the timer queue has stopped.
ruvia::task<void> schedule_with_stop_during_callback_move(ruvia::event_loop_attachment& attachment, stop_during_move_state& current, bool& success) {
    const auto loop = attachment.loop();
    const auto& worker = loop.worker();
    ruvia::worker_timer_registration registration;
    ruvia::move_only_function<void(ruvia::worker_timer_status) noexcept> completion{stop_during_move_callback(current)};
    current.moves_ = 0;
    const bool scheduled = registration.schedule(worker, std::chrono::steady_clock::now() + std::chrono::hours(1), std::move(completion));
    if (!current.stopped_) {
        attachment.request_stop();
    }
    static_cast<void>(co_await ruvia::sleep_for(worker, std::chrono::hours(1)));
    bool reusable = false;
    try {
        reusable = !registration.schedule(worker, std::chrono::steady_clock::now(), [](ruvia::worker_timer_status) noexcept {});
    } catch (const std::logic_error&) {
    }
    success = reusable && ((!scheduled && current.completions_ == 0) || (scheduled && current.completions_ == 1 && current.cancelled_));
    registration.cancel();
}

bool timer_registration_survives_stop_during_callback_move() {
    for (int trigger = 1; trigger <= 12; ++trigger) {
        asio::io_context io_context;
        auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8});
        stop_during_move_state current{&attachment, trigger};
        bool success = false;
        ruvia::test::run_worker_tasks(attachment, schedule_with_stop_during_callback_move(attachment, current, success));
        if (!success) {
            return false;
        }
    }
    return true;
}

bool timer_registration_rejects_reentrant_acquire() {
    struct state final {
        const ruvia::worker_ref* worker_;
        ruvia::worker_timer_registration* registration_;
        int trigger_;
        int moves_{};
        bool attempted_{};
        bool inner_accepted_{};
        bool inner_rejected_{};
    };
    struct callback final {
        state* state_;
        explicit callback(state& value) noexcept :
            state_(&value) {}
        callback(const callback&) = delete;
        callback(callback&& other) noexcept :
            state_(other.state_) {
            if (++state_->moves_ != state_->trigger_) {
                return;
            }
            state_->attempted_ = true;
            try {
                state_->inner_accepted_ = state_->registration_->schedule(*state_->worker_, std::chrono::steady_clock::now() + std::chrono::hours(1), [](ruvia::worker_timer_status) noexcept {});
            } catch (const std::logic_error&) {
                state_->inner_rejected_ = true;
            }
        }
        void operator()(ruvia::worker_timer_status) noexcept {}
    };
    for (int trigger = 1; trigger <= 12; ++trigger) {
        asio::io_context io_context;
        auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8});
        const auto loop = attachment.loop();
        const auto& worker = loop.worker();
        ruvia::worker_timer_registration registration;
        state current{&worker, &registration, trigger};
        bool success = false;
        asio::post(io_context, [&] {
            ruvia::move_only_function<void(ruvia::worker_timer_status) noexcept> completion{callback(current)};
            current.moves_ = 0;
            bool outer_accepted = false;
            bool outer_rejected = false;
            try {
                outer_accepted = registration.schedule(worker, std::chrono::steady_clock::now() + std::chrono::hours(1), std::move(completion));
            } catch (const std::logic_error&) {
                outer_rejected = true;
            }
            success = current.attempted_ ? (current.inner_accepted_ && outer_rejected) || (outer_accepted && current.inner_rejected_) : outer_accepted;
            registration.cancel();
            attachment.request_stop();
        });
        io_context.run();
        if (!success) {
            return false;
        }
    }
    return true;
}

TEST(Ruvia, timer_duration_conversions_preserve_integer_ticks_and_saturate) {
    EXPECT_TRUE(timer_duration_conversions_preserve_integer_ticks_and_saturate());
}

TEST(Ruvia, timer_fractional_duration_conversion_preserves_rounding_and_bounds) {
    using target_type = std::chrono::steady_clock::duration;
    using period_type = std::ratio_multiply<target_type::period, std::ratio<3, 5>>;
    using signed_type = std::chrono::duration<std::int64_t, period_type>;
    using unsigned_type = std::chrono::duration<std::uint64_t, period_type>;
    for (const auto& [input, expected] : {std::pair<std::int64_t, std::int64_t>{0, 0}, {1, 1}, {5, 3}, {-1, 0}, {-5, -3}, {9'000'000'000'000'000'003LL, 5'400'000'000'000'000'002LL}, {-9'000'000'000'000'000'003LL, -5'400'000'000'000'000'001LL}}) {
        SCOPED_TRACE(input);
        EXPECT_EQ(ruvia::saturating_duration_cast(signed_type(input)).count(), expected);
    }
    EXPECT_EQ(ruvia::saturating_duration_cast(unsigned_type(10'000'000'000'000'000'002ULL)).count(), 6'000'000'000'000'000'002LL);
    EXPECT_EQ(ruvia::saturating_duration_cast(unsigned_type::max()), target_type::max());
    EXPECT_EQ(ruvia::saturating_duration_cast(signed_type::min()).count(), -5'534'023'222'112'865'484LL);
}

TEST(Ruvia, timer_fractional_duration_conversion_avoids_intermediate_overflow) {
    using target_type = std::chrono::steady_clock::duration;
    using period_type = std::ratio_multiply<target_type::period, std::ratio<9'000'000'001LL, 9'000'000'000LL>>;
    using signed_type = std::chrono::duration<std::int64_t, period_type>;
    using unsigned_type = std::chrono::duration<std::uint64_t, period_type>;
    EXPECT_EQ(ruvia::saturating_duration_cast(signed_type(8'999'999'999LL)).count(), 9'000'000'000LL);
    EXPECT_EQ(ruvia::saturating_duration_cast(signed_type(-8'999'999'999LL)).count(), -8'999'999'999LL);
    EXPECT_EQ(ruvia::saturating_duration_cast(signed_type::max()), target_type::max());
    EXPECT_EQ(ruvia::saturating_duration_cast(signed_type::min()), target_type::min());
    EXPECT_EQ(ruvia::saturating_duration_cast(unsigned_type::max()), target_type::max());
}

TEST(Ruvia, timer_duration_conversion_with_oversized_ratio_numerator) {
    constexpr auto max = (std::numeric_limits<std::intmax_t>::max)();
    using input_type = std::chrono::duration<std::intmax_t, std::ratio<max, max - 2>>;
    using target_type = std::chrono::duration<std::intmax_t, std::ratio<1, 4>>;
    // At this count, 4 * max / (max - 2) yields max - 1 - 2 / (max - 2).
    constexpr auto input = (max - 3) / 4;
    static_assert(ruvia::saturating_duration_cast<target_type>(input_type{input}) == target_type{max - 1});
    static_assert(ruvia::saturating_duration_cast<target_type>(input_type{-input}) == target_type{-(max - 2)});
    EXPECT_EQ(ruvia::saturating_duration_cast<target_type>(input_type{input + 1}), (target_type::max)());
    EXPECT_EQ(ruvia::saturating_duration_cast<target_type>(input_type{-input - 1}), (target_type::min)());
}

TEST(Ruvia, timer_duration_conversion_with_oversized_ratio_denominator) {
    constexpr auto max = (std::numeric_limits<std::intmax_t>::max)();
    using input_type = std::chrono::duration<std::intmax_t, std::ratio<1, 4>>;
    using target_type = std::chrono::duration<std::intmax_t, std::ratio<max, max - 2>>;
    // (max - 1) * (max - 2) / (4 * max) is strictly above (max - 3) / 4.
    constexpr auto whole = (max - 3) / 4;
    static_assert(ruvia::saturating_duration_cast<target_type>(input_type{max - 1}) == target_type{whole + 1});
    static_assert(ruvia::saturating_duration_cast<target_type>(input_type{-(max - 1)}) == target_type{-whole});
    EXPECT_EQ(ruvia::saturating_duration_cast<target_type>(input_type{1}), target_type{1});
    EXPECT_EQ(ruvia::saturating_duration_cast<target_type>(input_type{-1}), target_type::zero());
}

TEST(Ruvia, timer_duration_conversion_with_both_ratio_products_oversized) {
    constexpr auto max = (std::numeric_limits<std::intmax_t>::max)();
    using smaller_ticks = std::chrono::duration<std::intmax_t, std::ratio<max, max - 1>>;
    using larger_ticks = std::chrono::duration<std::intmax_t, std::ratio<max - 1, max - 2>>;
    // The reduced factors are the ratio of consecutive products that differ by one.
    static_assert(ruvia::saturating_duration_cast<smaller_ticks>(larger_ticks{max - 2}) == smaller_ticks{max - 1});
    static_assert(ruvia::saturating_duration_cast<larger_ticks>((smaller_ticks::min)()) == larger_ticks{-max});
    EXPECT_EQ(ruvia::saturating_duration_cast<smaller_ticks>(larger_ticks{1}), smaller_ticks{2});
    EXPECT_EQ(ruvia::saturating_duration_cast<larger_ticks>(smaller_ticks{-1}), larger_ticks::zero());
    EXPECT_EQ(ruvia::saturating_duration_cast<smaller_ticks>((larger_ticks::max)()), (smaller_ticks::max)());
}

TEST(Ruvia, timer_whole_floating_counts_preserve_the_last_fractional_tick) {
    using clock_type = std::chrono::steady_clock;
    using ticks = clock_type::duration;
    using period = std::ratio_multiply<ticks::period, std::ratio<7, 9>>;
    constexpr std::chrono::duration<double, period> delay{0x1p63};
    // 2^63 * 7 / 9 has a remainder of 2. Rounding the quotient to the
    // nearest floating value can discard it even with a 64-bit significand.
    constexpr ticks rounded{7'173'733'806'442'603'407LL};
    static_assert(ruvia::timeout_duration(delay).value() == rounded);
    EXPECT_EQ(ruvia::operation_timeout(delay).duration(), rounded);
    EXPECT_EQ(ruvia::deadline_after(clock_type::time_point{}, delay), clock_type::time_point{rounded});

    using quarters = std::chrono::duration<double, std::ratio<1, 4>>;
    static_assert(ruvia::saturating_duration_cast<std::chrono::seconds>(quarters{0x1p64}) == std::chrono::seconds{1LL << 62});
    static_assert(ruvia::saturating_duration_cast<std::chrono::seconds>(quarters{-0x1p64}) == std::chrono::seconds{-(1LL << 62)});
}

TEST(Ruvia, timer_floating_duration_conversion_with_oversized_ratio) {
    constexpr auto max = (std::numeric_limits<std::intmax_t>::max)();
    using quarters = std::chrono::duration<std::intmax_t, std::ratio<1, 4>>;
    using floating_quarters = std::chrono::duration<long double, quarters::period>;
    using larger_ticks = std::chrono::duration<std::intmax_t, std::ratio<max, max - 2>>;
    using floating_ticks = std::chrono::duration<long double, larger_ticks::period>;
    using floating_near_seconds = std::chrono::duration<long double, std::ratio<max - 1, max - 3>>;
    using smaller = std::chrono::duration<std::intmax_t, std::ratio<max, max - 1>>;
    using larger = std::chrono::duration<std::intmax_t, std::ratio<max - 1, max - 2>>;
    // The two products in the reduced ratio differ by exactly one.
    static_assert(ruvia::saturating_duration_cast<smaller>(std::chrono::duration<double, larger::period>{1}) == smaller{2});
    static_assert(ruvia::saturating_duration_cast<larger>(std::chrono::duration<double, smaller::period>{-1}) == larger{0});
    static_assert(ruvia::saturating_duration_cast<quarters>((floating_ticks::max)()) == (quarters::max)());
    static_assert(ruvia::saturating_duration_cast<quarters>((floating_ticks::min)()) == (quarters::min)());
    static_assert(ruvia::saturating_duration_cast<larger_ticks>(floating_near_seconds{1.25L}) == larger_ticks{2});
    static_assert(ruvia::saturating_duration_cast<larger_ticks>(floating_near_seconds{std::numeric_limits<long double>::quiet_NaN()}) == larger_ticks::zero());

    const auto tiny = (std::numeric_limits<long double>::denorm_min)();
    EXPECT_EQ(ruvia::saturating_duration_cast<larger_ticks>(floating_quarters{tiny}), larger_ticks{1});
    EXPECT_EQ(ruvia::saturating_duration_cast<larger_ticks>(floating_quarters{-tiny}), larger_ticks::zero());
    const auto infinity = std::numeric_limits<long double>::infinity();
    EXPECT_EQ(ruvia::saturating_duration_cast<larger_ticks>(floating_quarters{infinity}), (larger_ticks::max)());
    EXPECT_EQ(ruvia::saturating_duration_cast<larger_ticks>(floating_quarters{-infinity}), (larger_ticks::min)());
}

TEST(Ruvia, ceil_milliseconds_rounds_and_saturates_with_oversized_ratio) {
    constexpr auto max = (std::numeric_limits<std::intmax_t>::max)();
    using input_type = std::chrono::duration<std::intmax_t, std::ratio<max, max - 1>>;
    using std::chrono::milliseconds;
    constexpr auto whole_seconds = (milliseconds::max)().count() / 1000 - 1;
    static_assert(ruvia::ceil_milliseconds(input_type{whole_seconds}) == milliseconds{whole_seconds * 1000 + 1});
    EXPECT_EQ(ruvia::ceil_milliseconds(input_type{1}), milliseconds{1001});
    EXPECT_EQ(ruvia::ceil_milliseconds((input_type::max)()), (milliseconds::max)());
    EXPECT_EQ(ruvia::ceil_milliseconds((input_type::min)()), milliseconds::zero());
}

TEST(Ruvia, timer_floating_duration_rounds_in_cxx20_constant_expressions) {
    using input_type = std::chrono::duration<double, std::milli>;
    using milliseconds = std::chrono::milliseconds;
    using narrow_ticks = std::chrono::duration<signed char, std::milli>;
    static_assert(ruvia::ceil_milliseconds(input_type{1.25}) == milliseconds{2});
    static_assert(ruvia::ceil_milliseconds(input_type{1.0}) == milliseconds{1});
    static_assert(ruvia::saturating_duration_cast<milliseconds>(input_type{-1.25}) == milliseconds{-1});
    static_assert(ruvia::saturating_duration_cast<narrow_ticks>(input_type{126.5}) == narrow_ticks{127});
    static_assert(ruvia::saturating_duration_cast<narrow_ticks>(input_type{1000.0}) == (narrow_ticks::max)());
    static_assert(ruvia::saturating_duration_cast<narrow_ticks>(input_type{-1000.0}) == (narrow_ticks::min)());

    // Multiplying before dividing can overflow even for a shrinking ratio.
    using fractional_input = std::chrono::duration<long double, std::ratio<3, 5000>>;
    static_assert(ruvia::saturating_duration_cast<milliseconds>((fractional_input::max)()) == (milliseconds::max)());
    static_assert(ruvia::saturating_duration_cast<milliseconds>((fractional_input::min)()) == (milliseconds::min)());
    static_assert(ruvia::saturating_duration_cast<milliseconds>(fractional_input{2.0L}) == milliseconds{2});
    constexpr fractional_input scaled_nan{std::numeric_limits<long double>::quiet_NaN()};
    using fine_input = std::chrono::duration<long double, std::micro>;
    constexpr fine_input fine_nan{std::numeric_limits<long double>::quiet_NaN()};
    static_assert(ruvia::saturating_duration_cast<milliseconds>(scaled_nan) == milliseconds::zero());
    static_assert(ruvia::ceil_milliseconds(fine_nan) == milliseconds::zero());

    const auto infinity = std::numeric_limits<double>::infinity();
    EXPECT_EQ(ruvia::saturating_duration_cast<milliseconds>(input_type{infinity}), (milliseconds::max)());
    EXPECT_EQ(ruvia::saturating_duration_cast<milliseconds>(input_type{-infinity}), (milliseconds::min)());
    EXPECT_EQ(ruvia::ceil_milliseconds(input_type{std::numeric_limits<double>::quiet_NaN()}), milliseconds::zero());
}

TEST(Ruvia, timer_floating_duration_underflow_keeps_positive_minimum_tick) {
    using input_type = std::chrono::duration<long double, std::micro>;
    using target_type = std::chrono::steady_clock::duration;
    using fine_type = std::chrono::duration<long double, std::ratio_divide<target_type::period, std::kilo>>;
    const auto tiny = (std::numeric_limits<long double>::denorm_min)();
    ASSERT_GT(tiny, 0.0L);
    EXPECT_EQ(ruvia::ceil_milliseconds(input_type(tiny)), std::chrono::milliseconds(1));
    EXPECT_EQ(ruvia::saturating_duration_cast<std::chrono::milliseconds>(input_type(tiny)), std::chrono::milliseconds(1));
    EXPECT_EQ(ruvia::saturating_duration_cast(fine_type(tiny)), target_type(1));
    EXPECT_EQ(ruvia::saturating_duration_cast<std::chrono::milliseconds>(input_type(-tiny)), std::chrono::milliseconds::zero());
    EXPECT_EQ(ruvia::ceil_milliseconds(input_type(-tiny)), std::chrono::milliseconds::zero());
    EXPECT_EQ(ruvia::saturating_duration_cast<std::chrono::milliseconds>(input_type::zero()), std::chrono::milliseconds::zero());
}

TEST(Ruvia, deadline_after_saturates_the_sum_not_the_positive_delay) {
    using clock_type = std::chrono::steady_clock;
    using duration = clock_type::duration;
    using wide_delay = std::chrono::duration<std::uint64_t, clock_type::period>;
    using fractional_delay = std::chrono::duration<std::uint64_t, std::ratio_multiply<clock_type::period, std::ratio<3, 2>>>;
    const auto max_ticks = static_cast<std::uint64_t>((duration::max)().count());
    const auto start = clock_type::time_point{} - duration{2};
    const auto maximum = (clock_type::time_point::max)();

    EXPECT_EQ(ruvia::deadline_after(start, wide_delay{max_ticks + 1}), maximum - duration{1});
    EXPECT_EQ(ruvia::deadline_after(start, wide_delay{max_ticks + 2}), maximum);
    EXPECT_EQ(ruvia::deadline_after(start, wide_delay{max_ticks + 3}), maximum);
    EXPECT_EQ(ruvia::deadline_after((clock_type::time_point::min)(), wide_delay{max_ticks + 1}), clock_type::time_point{});
    const auto half_range = static_cast<duration::rep>((max_ticks + 1) / 2);
    EXPECT_EQ(ruvia::deadline_after((clock_type::time_point::min)(), fractional_delay{max_ticks + 2}), clock_type::time_point(duration(half_range + 2)));
    EXPECT_EQ(ruvia::deadline_after(start, duration{-1}), start);
}

TEST(Ruvia, deadline_after_rounds_unsigned_division_and_saturates_unsigned_scaling) {
    using clock_type = std::chrono::steady_clock;
    using duration = clock_type::duration;
    using fine_delay = std::chrono::duration<std::uintmax_t, std::ratio_divide<clock_type::period, std::ratio<2>>>;
    using coarse_delay = std::chrono::duration<std::uintmax_t, std::ratio_multiply<clock_type::period, std::ratio<2>>>;
    const auto start = clock_type::time_point{};

    EXPECT_EQ(ruvia::deadline_after(start, fine_delay{3}), start + duration{2});
    EXPECT_EQ(ruvia::deadline_after(start, coarse_delay{3}), start + duration{6});
    EXPECT_EQ(ruvia::deadline_after(start, (coarse_delay::max)()), (clock_type::time_point::max)());
}

TEST(Ruvia, deadline_after_rounds_and_saturates_with_oversized_ratio) {
    constexpr auto max = (std::numeric_limits<std::intmax_t>::max)();
    using delay_type = std::chrono::duration<std::intmax_t, std::ratio<max, max - 1>>;
    using clock_type = std::chrono::steady_clock;
    using duration = clock_type::duration;
    constexpr auto second = std::chrono::duration_cast<duration>(std::chrono::seconds{1});
    constexpr auto maximum = (clock_type::time_point::max)();
    constexpr auto start = maximum - second - duration{2};

    EXPECT_EQ(ruvia::deadline_after(start, delay_type{1}), maximum - duration{1});
    EXPECT_EQ(ruvia::deadline_after(start, delay_type{2}), maximum);
    EXPECT_EQ(ruvia::deadline_after(start, delay_type{-1}), start);
}

TEST(Ruvia, timer_immediate_shutdown_works) {
    EXPECT_TRUE(timer_immediate_shutdown_works());
}
TEST(Ruvia, timer_off_worker_cancellation_can_race_with_shutdown) {
    EXPECT_TRUE(off_worker_cancellation_can_race_with_timer_shutdown());
}
TEST(Ruvia, timer_off_worker_cancellation_after_context_stop_does_not_expire_later) {
    EXPECT_TRUE(off_worker_cancellation_after_context_stop_does_not_expire_later());
}
TEST(Ruvia, timer_off_worker_cancellation_before_queued_stop_does_not_invoke_callback) {
    EXPECT_TRUE(off_worker_cancellation_before_queued_stop_timers_does_not_invoke_callback());
}
TEST(Ruvia, timer_explicit_cancellation_notifies_after_quiet_destruction) {
    EXPECT_TRUE(explicit_timer_cancellation_notifies_after_quiet_destruction());
}
TEST(Ruvia, timer_on_worker_token_cancellation_then_owner_cancel_withdraws_callback) {
    EXPECT_TRUE(on_worker_token_cancellation_followed_by_owner_cancel_withdraws_callback());
}
TEST(Ruvia, timer_stoppable_sleep_works) {
    EXPECT_TRUE(stoppable_sleep_works());
}
TEST(Ruvia, timer_timed_primitives_report_stop) {
    EXPECT_TRUE(timed_primitives_report_timer_stop());
}
TEST(Ruvia, timer_expired_registration_reschedules_on_another_worker) {
    EXPECT_TRUE(expired_registration_reschedules_on_another_worker());
}
TEST(Ruvia, timer_callback_failure_preserves_remaining_operations) {
    EXPECT_TRUE(timer_callback_failure_preserves_remaining_operations());
}
TEST(Ruvia, timer_registration_survives_stop_during_callback_move) {
    EXPECT_TRUE(timer_registration_survives_stop_during_callback_move());
}
TEST(Ruvia, timer_registration_rejects_reentrant_acquire) {
    EXPECT_TRUE(timer_registration_rejects_reentrant_acquire());
}
TEST(Ruvia, timer_callback_move_can_clear_the_supplied_worker) {
    struct callback final {
        ruvia::worker_ref& worker_;
        std::optional<ruvia::worker_timer_status>& result_;

        callback(ruvia::worker_ref& worker, std::optional<ruvia::worker_timer_status>& result) noexcept :
            worker_(worker),
            result_(result) {}
        callback(const callback&) noexcept = default;
        callback(callback&& other) noexcept :
            callback(other) {
            worker_ = {};
        }
        void operator()(ruvia::worker_timer_status status) const noexcept {
            result_ = status;
        }
    };

    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context);
    const auto loop = attachment.loop();
    auto worker = loop.worker();
    std::optional<ruvia::worker_timer_status> result;
    ruvia::worker_timer_registration timer;
    asio::post(io_context, [&worker, &timer, &result] {
        // Copy into the public parameter; only a move inside schedule can clear worker.
        const callback completion(worker, result);
        EXPECT_TRUE(timer.schedule(worker, std::chrono::steady_clock::now(), completion));
        EXPECT_FALSE(worker.valid());
    });
    while (!result) {
        if (io_context.run_one_for(std::chrono::seconds(1)) == 0) {
            break;
        }
    }
    EXPECT_EQ(result, ruvia::worker_timer_status::expired);
    attachment.request_stop();
    io_context.run();
}

TEST(Ruvia, timer_callback_move_replacing_registration_withdraws_original_schedule) {
    using registration = ruvia::worker_timer_registration;
    using status_type = ruvia::worker_timer_status;
    using clock_type = std::chrono::steady_clock;

    struct replace_on_move final {
        std::optional<registration>* timer_;
        const ruvia::worker_ref& worker_;

        replace_on_move(std::optional<registration>& timer, const ruvia::worker_ref& worker) noexcept :
            timer_(&timer),
            worker_(worker) {}
        replace_on_move(const replace_on_move&) noexcept = default;
        replace_on_move(replace_on_move&& other) noexcept :
            timer_(nullptr),
            worker_(other.worker_) {
            if (other.timer_) {
                auto& replacement = other.timer_->emplace();
                EXPECT_TRUE(replacement.schedule(worker_, clock_type::time_point::max(), [](status_type) noexcept {
                    ADD_FAILURE() << "destroyed replacement still received a notification";
                }));
            }
        }
        void operator()(status_type) const noexcept {
            ADD_FAILURE() << "withdrawn schedule delivered its completion";
        }
    };

    asio::io_context context;
    ruvia::event_loop_attachment attachment(context);
    const auto loop = attachment.loop();
    const auto& worker = loop.worker();
    asio::post(context, [&worker, &attachment] {
        std::optional<registration> timer(std::in_place);
        // Copy into the public parameter so the first move occurs inside schedule.
        const replace_on_move completion(timer, worker);
        EXPECT_FALSE(timer->schedule(worker, clock_type::time_point::max(), completion));
        EXPECT_TRUE(timer->registered());
        timer.reset();
        attachment.request_stop();
    });
    attachment.run();
}

TEST(Ruvia, timer_reentrant_cancellation_preserves_later_expiration) {
    struct cancel_on_move final {
        explicit cancel_on_move(ruvia::worker_timer_registration*& target) noexcept :
            target_(target) {}
        cancel_on_move(cancel_on_move&& other) noexcept :
            target_(other.target_) {
            if (auto* target = std::exchange(target_, nullptr)) {
                target->cancel();
            }
        }
        void operator()(ruvia::worker_timer_status) const noexcept {
            ADD_FAILURE() << "quiet cancellation invoked its completion";
        }
        ruvia::worker_timer_registration*& target_;
    };

    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context);
    const auto loop = attachment.loop();
    const auto& worker = loop.worker();
    ruvia::worker_timer_registration first;
    ruvia::worker_timer_registration second;
    ruvia::worker_timer_registration third;
    ruvia::worker_timer_registration survivor;
    ruvia::worker_timer_registration* nested_cancel = nullptr;
    std::optional<ruvia::worker_timer_status> outcome;
    asio::post(io_context, [&] {
        const auto due = std::chrono::steady_clock::now() - std::chrono::seconds(1);
        EXPECT_TRUE(first.schedule(worker, due, cancel_on_move(nested_cancel)));
        EXPECT_TRUE(second.schedule(worker, due, [](ruvia::worker_timer_status) noexcept {
            ADD_FAILURE() << "nested quiet cancellation invoked its completion";
        }));
        nested_cancel = &second;
        first.cancel();
        EXPECT_EQ(nested_cancel, nullptr);
        EXPECT_FALSE(second.registered());

        EXPECT_TRUE(third.schedule(worker, due, [](ruvia::worker_timer_status) noexcept {
            ADD_FAILURE() << "quiet cancellation invoked its completion";
        }));
        EXPECT_TRUE(survivor.schedule(worker, due, [&](ruvia::worker_timer_status result) noexcept {
            outcome = result;
        }));
        third.cancel();
    });
    while (!outcome.has_value()) {
        if (io_context.run_one_for(std::chrono::seconds(1)) == 0) {
            break;
        }
    }
    EXPECT_EQ(outcome, ruvia::worker_timer_status::expired);
    attachment.request_stop();
    attachment.run();
}

TEST(Ruvia, timer_expiration_releases_registration_before_moving_callback) {
    struct rearm_on_move final {
        ruvia::move_only_function<void()>& rearm_;
        std::optional<ruvia::worker_timer_status>& outcome_;

        rearm_on_move(ruvia::move_only_function<void()>& rearm, std::optional<ruvia::worker_timer_status>& outcome) noexcept :
            rearm_(rearm),
            outcome_(outcome) {}

        rearm_on_move(rearm_on_move&& other) noexcept :
            rearm_(other.rearm_),
            outcome_(other.outcome_) {
            if (auto rearm = std::move(rearm_)) {
                rearm();
            }
        }

        void operator()(ruvia::worker_timer_status outcome) const noexcept {
            outcome_ = outcome;
        }
    };

    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context);
    const auto loop = attachment.loop();
    const auto& worker = loop.worker();
    ruvia::move_only_function<void()> rearm;
    std::optional<ruvia::worker_timer_status> first;
    std::optional<ruvia::worker_timer_status> second;
    ruvia::worker_timer_registration registration;
    asio::post(io_context, [&] {
        const auto due = std::chrono::steady_clock::time_point::min();
        EXPECT_TRUE(registration.schedule(worker, due, rearm_on_move(rearm, first)));
        rearm = [&, due] {
            try {
                EXPECT_TRUE(registration.schedule(worker, due, [&](ruvia::worker_timer_status outcome) noexcept {
                    EXPECT_EQ(first, ruvia::worker_timer_status::expired);
                    second = outcome;
                }));
            } catch (const std::logic_error& error) {
                ADD_FAILURE() << error.what();
            }
        };
    });
    io_context.run_for(std::chrono::seconds(1));
    EXPECT_EQ(first, ruvia::worker_timer_status::expired);
    EXPECT_EQ(second, ruvia::worker_timer_status::expired);
    attachment.request_stop();
    attachment.run();
}

TEST(Ruvia, timer_self_rescheduling_yields_to_other_handlers) {
    EXPECT_TRUE(self_rescheduling_due_timer_yields_to_other_handlers());
}
TEST(Ruvia, timer_self_rescheduling_preserves_other_expirations) {
    EXPECT_TRUE(self_rescheduling_due_timer_preserves_other_expirations());
}

TEST(Ruvia, timer_rescheduled_deadlines_keep_their_order_across_timer_rounds) {
    decltype(auto) context = ruvia::test::new_test_io_context();
    ruvia::event_loop_attachment attachment(context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    const auto& worker = loop.worker();
    ruvia::worker_timer_registration triggering;
    ruvia::worker_timer_registration pending;
    ruvia::worker_timer_registration replaced;
    ruvia::worker_timer_registration rescheduled_later;
    ruvia::worker_timer_registration rescheduled_earlier;
    std::string order;
    const auto record = [&order](char value) {
        return [&order, value](ruvia::worker_timer_status status) noexcept {
            EXPECT_EQ(status, ruvia::worker_timer_status::expired);
            order += value;
        };
    };
    asio::post(context, [&] {
        const auto deadline = std::chrono::steady_clock::time_point::min() + std::chrono::seconds(1);
        EXPECT_TRUE(triggering.schedule(worker, deadline, [&, deadline](ruvia::worker_timer_status status) noexcept {
            EXPECT_EQ(status, ruvia::worker_timer_status::expired);
            order += 'A';
            const auto earlier = deadline - std::chrono::milliseconds(2);
            EXPECT_TRUE(rescheduled_later.schedule(worker, deadline - std::chrono::milliseconds(1), record('E')));
            EXPECT_TRUE(rescheduled_earlier.schedule(worker, earlier, record('C')));
            const auto stale = replaced.cancellation();
            replaced.cancel();
            EXPECT_TRUE(replaced.schedule(worker, earlier, record('D')));
            stale.cancel();
        }));
        EXPECT_TRUE(replaced.schedule(worker, deadline, [](ruvia::worker_timer_status) noexcept {
            ADD_FAILURE() << "the replaced timer delivered its old completion";
        }));
        EXPECT_TRUE(pending.schedule(worker, deadline, record('B')));
    });
    const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (order.size() < 5 && context.run_one_until(limit) != 0) {
    }
    EXPECT_EQ(order, "ABCDE");
    attachment.request_stop();
    attachment.run();
}

TEST(Ruvia, timer_expiration_follows_distinct_deadlines) {
    using clock_type = std::chrono::steady_clock;
    using status_type = ruvia::worker_timer_status;

    decltype(auto) context = ruvia::test::new_test_io_context();
    ruvia::event_loop_attachment attachment(context);
    const auto loop = attachment.loop();
    const auto& worker = loop.worker();
    std::string order;
    ruvia::worker_timer_registration first;
    ruvia::worker_timer_registration second;
    ruvia::worker_timer_registration third;
    ruvia::worker_timer_registration fourth;

    const auto record = [&](char label, clock_type::time_point deadline) {
        return [&, label, deadline](status_type status) noexcept {
            EXPECT_EQ(status, status_type::expired);
            EXPECT_TRUE(worker.is_current());
            EXPECT_GE(clock_type::now(), deadline);
            order += label;
        };
    };
    asio::post(context, [&] {
        const auto now = clock_type::now();
        const auto a = now - std::chrono::seconds(2);
        const auto b = now - std::chrono::seconds(1);
        const auto c = now + std::chrono::milliseconds(10);
        const auto d = now + std::chrono::milliseconds(20);
        ASSERT_TRUE(fourth.schedule(worker, d, record('D', d)));
        ASSERT_TRUE(second.schedule(worker, b, record('B', b)));
        ASSERT_TRUE(third.schedule(worker, c, record('C', c)));
        ASSERT_TRUE(first.schedule(worker, a, record('A', a)));
    });

    const auto watchdog = clock_type::now() + std::chrono::seconds(1);
    while (order.size() < 4 && context.run_one_until(watchdog) != 0) {
    }
    EXPECT_EQ(order, "ABCD");
    attachment.request_stop();
    context.restart();
    attachment.run();
}

TEST(Ruvia, timer_cancelling_non_root_preserves_remaining_deadline_order) {
    using clock_type = std::chrono::steady_clock;
    for (const std::string_view cancelled : {"B", "F", "BC", "FE"}) {
        SCOPED_TRACE(cancelled);
        decltype(auto) context = ruvia::test::new_test_io_context();
        ruvia::event_loop_attachment attachment(context);
        const auto loop = attachment.loop();
        const auto& worker = loop.worker();
        std::array<ruvia::worker_timer_registration, 7> timers;
        std::string order;
        asio::post(context, [&worker, &timers, &order, cancelled] {
            const auto base = clock_type::now() - std::chrono::seconds(1);
            for (const char label : std::string_view("AEBFGCD")) {
                const auto deadline = base + std::chrono::milliseconds(label - 'A');
                ASSERT_TRUE(timers[static_cast<std::size_t>(label - 'A')].schedule(worker, deadline, [&order, label](ruvia::worker_timer_status status) noexcept {
                    EXPECT_EQ(status, ruvia::worker_timer_status::expired);
                    order += label;
                }));
            }
            for (const char label : cancelled) {
                timers[static_cast<std::size_t>(label - 'A')].cancel();
            }
        });
        std::string expected = "ABCDEFG";
        std::erase_if(expected, [cancelled](char label) {
            return cancelled.find(label) != std::string_view::npos;
        });
        const auto watchdog = clock_type::now() + std::chrono::seconds(1);
        while (order.size() < expected.size() && context.run_one_until(watchdog) != 0) {
        }
        EXPECT_EQ(order, expected);
        attachment.request_stop();
        context.restart();
        attachment.run();
    }
}

TEST(Ruvia, timer_earlier_deadline_replaces_an_active_wait) {
    using clock_type = std::chrono::steady_clock;
    using status_type = ruvia::worker_timer_status;

    decltype(auto) context = ruvia::test::new_test_io_context();
    ruvia::event_loop_attachment attachment(context);
    const auto loop = attachment.loop();
    const auto& worker = loop.worker();
    std::string order;
    ruvia::worker_timer_registration later;
    ruvia::worker_timer_registration earlier;

    asio::post(context, [&] {
        ASSERT_TRUE(later.schedule(worker, clock_type::now() + std::chrono::hours(1), [&](status_type status) noexcept {
            EXPECT_EQ(status, status_type::cancelled);
            EXPECT_TRUE(worker.is_current());
            EXPECT_THROW(static_cast<void>(later.cancellation()), std::logic_error);
            order += 'L';
        }));

        // Insert the earlier deadline on a separate turn, after the wait is armed.
        asio::post(context, [&] {
            ASSERT_TRUE(later.registered());
            ASSERT_TRUE(earlier.schedule(worker, clock_type::now(), [&](status_type status) noexcept {
                EXPECT_EQ(status, status_type::expired);
                EXPECT_TRUE(worker.is_current());
                EXPECT_THROW(static_cast<void>(earlier.cancellation()), std::logic_error);
                static_cast<void>(later.cancellation());
                order += 'E';
            }));
            EXPECT_TRUE(order.empty());
        });
    });

    const auto watchdog = clock_type::now() + std::chrono::seconds(2);
    while (order.empty() && context.run_one_until(watchdog) != 0) {
    }
    EXPECT_EQ(order, "E");
    attachment.request_stop();
    context.restart();
    attachment.run();
    EXPECT_EQ(order, "EL");
}

TEST(Ruvia, timer_idle_expiration_order_and_rearm) {
    using clock_type = std::chrono::steady_clock;
    using status_type = ruvia::worker_timer_status;

    decltype(auto) context = ruvia::test::new_test_io_context();
    ruvia::event_loop_attachment attachment(context);
    const auto loop = attachment.loop();
    const auto& worker = loop.worker();
    bool idle_marker_ran = false;
    int idle_cancellations = 0;
    std::string order;
    ruvia::worker_timer_registration idle;
    ruvia::worker_timer_registration first;
    ruvia::worker_timer_registration peer;
    ruvia::worker_timer_registration reused;

    asio::post(context, [&] {
        EXPECT_TRUE(idle.schedule(worker, clock_type::time_point::max(), [&](status_type status) noexcept {
            EXPECT_EQ(status, status_type::cancelled);
            EXPECT_TRUE(worker.is_current());
            EXPECT_EQ(++idle_cancellations, 1);
        }));
        asio::post(context, [&] {
            idle_marker_ran = true;
        });
    });
    context.poll();
    EXPECT_TRUE(idle_marker_ran);
    EXPECT_EQ(idle_cancellations, 0);

    const auto record = [&](char label, clock_type::time_point deadline) {
        return [&, label, deadline](status_type status) noexcept {
            EXPECT_EQ(status, status_type::expired);
            EXPECT_GE(clock_type::now(), deadline);
            EXPECT_TRUE(worker.is_current());
            order += label;
        };
    };
    asio::post(context, [&] {
        const auto deadline = clock_type::now() + std::chrono::milliseconds(10);
        EXPECT_TRUE(first.schedule(worker, deadline, [&, expire = record('A', deadline)](status_type status) noexcept {
            expire(status);
            asio::post(context, [&] {
                order += '|';
            });
            const auto overdue = clock_type::time_point::min();
            EXPECT_TRUE(first.schedule(worker, overdue, record('D', overdue)));
        }));
        EXPECT_TRUE(reused.schedule(worker, deadline, [](status_type) noexcept {
            ADD_FAILURE() << "quiet cancellation delivered the old completion";
        }));
        const auto stale = reused.cancellation();
        EXPECT_TRUE(peer.schedule(worker, deadline, record('B', deadline)));
        reused.cancel();
        EXPECT_TRUE(reused.schedule(worker, deadline, record('C', deadline)));
        stale.cancel();
        idle.cancel_and_notify();
        EXPECT_EQ(idle_cancellations, 0);
        EXPECT_TRUE(order.empty());
    });
    const auto watchdog = clock_type::now() + std::chrono::seconds(1);
    while ((order.size() < 5 || idle_cancellations == 0) && clock_type::now() < watchdog && context.run_one_until(watchdog) != 0) {
    }
    EXPECT_EQ(idle_cancellations, 1);
    attachment.request_stop();
    context.restart();
    attachment.run();
    EXPECT_EQ(order, "ABC|D");
}

TEST(Ruvia, timer_past_deadlines_preserve_pending_timers_until_stop) {
    using clock_type = std::chrono::steady_clock;
    using status_type = ruvia::worker_timer_status;

    decltype(auto) context = ruvia::test::new_test_io_context();
    ruvia::event_loop_attachment attachment(context, {.blocking_pool_ = nullptr});
    const auto loop = attachment.loop();
    const auto& worker = loop.worker();
    std::string order;
    int later_cancellations = 0;
    int overdue_cancellations = 0;
    ruvia::worker_timer_registration later;
    ruvia::worker_timer_registration first;
    ruvia::worker_timer_registration peer;
    ruvia::worker_timer_registration rearmed;
    constexpr auto overdue = clock_type::time_point::min();
    constexpr auto due = overdue + std::chrono::seconds(1);

    asio::post(context, [&] {
        EXPECT_TRUE(later.schedule(worker, clock_type::time_point::max(), [&](status_type status) noexcept {
            EXPECT_EQ(status, status_type::cancelled);
            EXPECT_TRUE(worker.is_current());
            ++later_cancellations;
        }));
        EXPECT_TRUE(first.schedule(worker, due, [&](status_type status) noexcept {
            EXPECT_EQ(status, status_type::expired);
            order += 'A';
            asio::post(context, [&] {
                order += '|';
            });
            EXPECT_TRUE(rearmed.schedule(worker, overdue, [&](status_type rearmed_status) noexcept {
                EXPECT_EQ(rearmed_status, status_type::expired);
                order += 'C';
                EXPECT_EQ(later_cancellations, 0);
                static_cast<void>(later.cancellation());

                // This deadline has passed, but its completion is pending in
                // the next timer round when the queued stop takes effect.
                EXPECT_TRUE(first.schedule(worker, overdue, [&](status_type pending_status) noexcept {
                    EXPECT_EQ(pending_status, status_type::cancelled);
                    EXPECT_TRUE(worker.is_current());
                    ++overdue_cancellations;
                }));
                attachment.request_stop();
                EXPECT_EQ(overdue_cancellations, 0);
            }));
        }));
        EXPECT_TRUE(peer.schedule(worker, due + std::chrono::seconds(1), [&](status_type status) noexcept {
            EXPECT_EQ(status, status_type::expired);
            order += 'B';
        }));
    });

    context.run_for(std::chrono::seconds(2));
    if (attachment.valid()) {
        ADD_FAILURE() << "the worker did not retire after the second expiration round";
        attachment.request_stop();
        context.restart();
        context.run_for(std::chrono::seconds(2));
    }
    EXPECT_EQ(order, "AB|C");
    EXPECT_EQ(later_cancellations, 1);
    EXPECT_EQ(overdue_cancellations, 1);
}

TEST(Ruvia, timer_retired_handles_and_rearm_across_close) {
    using clock_type = std::chrono::steady_clock;
    using status_type = ruvia::worker_timer_status;

    decltype(auto) context = ruvia::test::new_test_io_context();
    ruvia::event_loop_attachment attachment(context);
    const auto loop = attachment.loop();
    const auto& worker = loop.worker();
    std::string order;
    ruvia::worker_timer_cancellation stale_expiry;
    ruvia::worker_timer_cancellation stale_cancel;
    ruvia::worker_timer_registration expired;
    ruvia::worker_timer_registration cancelled;
    asio::post(context, [&] {
        EXPECT_TRUE(cancelled.schedule(worker, clock_type::time_point::max(), [&](status_type status) noexcept {
            EXPECT_EQ(status, status_type::cancelled);
            EXPECT_TRUE(worker.is_current());
            order += 'C';
            EXPECT_THROW(static_cast<void>(cancelled.cancellation()), std::logic_error);
            EXPECT_TRUE(cancelled.schedule(worker, clock_type::time_point::max(), [&, label = std::make_unique<char>('S')](status_type close_status) noexcept {
                EXPECT_EQ(close_status, status_type::cancelled);
                EXPECT_TRUE(worker.is_current());
                order += *label;
                EXPECT_THROW(static_cast<void>(cancelled.cancellation()), std::logic_error);
                EXPECT_FALSE(cancelled.schedule(worker, clock_type::now(), [](status_type) noexcept {
                    ADD_FAILURE() << "a timer armed during shutdown was invoked";
                }));
                EXPECT_FALSE(cancelled.registered());
            }));
            stale_cancel.cancel();
            attachment.request_stop();
        }));
        stale_cancel = cancelled.cancellation();
        EXPECT_TRUE(expired.schedule(worker, clock_type::now(), [&](status_type status) noexcept {
            EXPECT_EQ(status, status_type::expired);
            EXPECT_TRUE(worker.is_current());
            order += 'E';
            EXPECT_THROW(static_cast<void>(expired.cancellation()), std::logic_error);
            EXPECT_TRUE(expired.schedule(worker, clock_type::now(), [&](status_type rearm_status) noexcept {
                EXPECT_EQ(rearm_status, status_type::expired);
                order += 'R';
                stale_cancel.cancel();
                EXPECT_EQ(order, "ER");
            }));
            stale_expiry.cancel();
            EXPECT_EQ(order, "E");
        }));
        stale_expiry = expired.cancellation();
    });

    context.run_for(std::chrono::seconds(1));
    attachment.request_stop();
    context.restart();
    context.run();
    EXPECT_EQ(order, "ERCS");
}

TEST(Ruvia, timer_cancel_notification_does_not_retire_replacement) {
    using clock_type = std::chrono::steady_clock;
    using status_type = ruvia::worker_timer_status;

    decltype(auto) context = ruvia::test::new_test_io_context();
    ruvia::event_loop_attachment attachment(context);
    const auto loop = attachment.loop();
    const auto& worker = loop.worker();
    int original_notifications = 0;
    int replacement_notifications = 0;
    ruvia::worker_timer_registration timer;
    ruvia::worker_timer_cancellation stale;

    asio::post(context, [&] {
        const auto deadline = clock_type::time_point::max();
        ASSERT_TRUE(timer.schedule(worker, deadline, [&](status_type status) noexcept {
            EXPECT_EQ(status, status_type::cancelled);
            EXPECT_TRUE(worker.is_current());
            EXPECT_EQ(++original_notifications, 1);
            EXPECT_TRUE(timer.registered());
            stale.cancel();
            timer.cancellation().cancel();
            EXPECT_EQ(replacement_notifications, 0);
        }));
        stale = timer.cancellation();
        timer.cancel_and_notify();
        EXPECT_FALSE(timer.registered());
        EXPECT_THROW(static_cast<void>(timer.cancellation()), std::logic_error);
        EXPECT_EQ(original_notifications, 0);

        ASSERT_TRUE(timer.schedule(worker, deadline, [&](status_type status) noexcept {
            EXPECT_EQ(status, status_type::cancelled);
            EXPECT_TRUE(worker.is_current());
            EXPECT_EQ(++replacement_notifications, 1);
            EXPECT_THROW(static_cast<void>(timer.cancellation()), std::logic_error);
            timer.cancel();
            EXPECT_FALSE(timer.registered());
        }));
    });

    const auto limit = clock_type::now() + std::chrono::seconds(1);
    while (replacement_notifications == 0 && context.run_one_until(limit) != 0) {
    }
    EXPECT_EQ(replacement_notifications, 1);
    attachment.request_stop();
    context.restart();
    context.run();
    EXPECT_EQ(original_notifications, 1);
    EXPECT_EQ(replacement_notifications, 1);
}

TEST(Ruvia, timer_expiration_rearms_retired_peer_and_notifies_due_sibling) {
    using clock_type = std::chrono::steady_clock;
    using status_type = ruvia::worker_timer_status;

    decltype(auto) context = ruvia::test::new_test_io_context();
    ruvia::event_loop_attachment attachment(context);
    const auto loop = attachment.loop();
    const auto& worker = loop.worker();
    std::string order;
    int notifications = 0;
    ruvia::worker_timer_registration peer;
    ruvia::worker_timer_registration trigger;
    ruvia::worker_timer_registration sibling;
    ruvia::worker_timer_registration survivor;
    ruvia::worker_timer_cancellation retired_peer;
    const auto due = clock_type::time_point::min();

    asio::post(context, [&] {
        ASSERT_TRUE(peer.schedule(worker, due, [&](status_type status) noexcept {
            EXPECT_EQ(status, status_type::expired);
            order += 'A';
        }));
        retired_peer = peer.cancellation();
        ASSERT_TRUE(trigger.schedule(worker, due + std::chrono::milliseconds(1), [&](status_type status) noexcept {
            EXPECT_EQ(status, status_type::expired);
            order += 'B';
            sibling.cancel_and_notify();
            ASSERT_TRUE(peer.schedule(worker, due, [&](status_type replacement_status) noexcept {
                EXPECT_EQ(replacement_status, status_type::expired);
                order += 'D';
            }));
            retired_peer.cancel();
            EXPECT_EQ(notifications, 0);
        }));
        ASSERT_TRUE(sibling.schedule(worker, due + std::chrono::milliseconds(2), [&](status_type status) noexcept {
            EXPECT_EQ(status, status_type::cancelled);
            EXPECT_TRUE(worker.is_current());
            ++notifications;
        }));
        ASSERT_TRUE(survivor.schedule(worker, due + std::chrono::milliseconds(3), [&](status_type status) noexcept {
            EXPECT_EQ(status, status_type::expired);
            order += 'C';
        }));
    });

    const auto watchdog = clock_type::now() + std::chrono::seconds(1);
    while ((order.size() < 4 || notifications == 0) && context.run_one_until(watchdog) != 0) {
    }
    attachment.request_stop();
    context.restart();
    attachment.run();
    EXPECT_EQ(order, "ABCD");
    EXPECT_EQ(notifications, 1);
}

TEST(Ruvia, timer_completion_destruction_cancels_owned_registration) {
    using clock_type = std::chrono::steady_clock;
    using status_type = ruvia::worker_timer_status;

    decltype(auto) context = ruvia::test::new_test_io_context();
    ruvia::event_loop_attachment attachment(context);
    const auto loop = attachment.loop();
    const auto& worker = loop.worker();
    std::weak_ptr<int> sibling_capture;
    std::string order;
    ruvia::worker_timer_registration owner;
    ruvia::worker_timer_registration survivor;

    asio::post(context, [&] {
        const auto due = clock_type::time_point::min();
        auto sibling = std::make_unique<ruvia::worker_timer_registration>();
        auto capture = std::make_shared<int>(0);
        sibling_capture = capture;
        ASSERT_TRUE(sibling->schedule(worker, due + std::chrono::milliseconds(1), [capture = std::move(capture)](status_type) noexcept {
            ADD_FAILURE() << "destroying a registration delivered its completion";
        }));
        ASSERT_TRUE(owner.schedule(worker, due, [&, sibling = std::move(sibling)](status_type status) noexcept {
            EXPECT_EQ(status, status_type::expired);
            static_cast<void>(sibling->cancellation());
            order += 'A';
        }));
        ASSERT_TRUE(survivor.schedule(worker, due + std::chrono::milliseconds(2), [&](status_type status) noexcept {
            EXPECT_EQ(status, status_type::expired);
            EXPECT_TRUE(sibling_capture.expired());
            order += 'B';
        }));
    });

    const auto watchdog = clock_type::now() + std::chrono::seconds(1);
    while (order.size() < 2 && context.run_one_until(watchdog) != 0) {
    }
    attachment.request_stop();
    context.restart();
    attachment.run();
    EXPECT_EQ(order, "AB");
}

TEST(Ruvia, timer_completion_transfers_ownership_of_pending_peer) {
    using clock_type = std::chrono::steady_clock;
    using status_type = ruvia::worker_timer_status;

    decltype(auto) context = ruvia::test::new_test_io_context();
    ruvia::event_loop_attachment attachment(context);
    const auto loop = attachment.loop();
    const auto& worker = loop.worker();
    std::string order;
    std::unique_ptr<ruvia::worker_timer_registration> adopted;
    ruvia::worker_timer_registration first;

    asio::post(context, [&] {
        const auto due = clock_type::time_point::min();
        auto peer = std::make_unique<ruvia::worker_timer_registration>();
        ASSERT_TRUE(peer->schedule(worker, due + std::chrono::milliseconds(1), [&](status_type status) noexcept {
            EXPECT_EQ(status, status_type::expired);
            ASSERT_NE(adopted, nullptr);
            EXPECT_THROW((void)adopted->cancellation(), std::logic_error);
            adopted.reset();
            order += 'B';
        }));
        ASSERT_TRUE(first.schedule(worker, due, [&order, &adopted, peer = std::move(peer)](status_type status) mutable noexcept {
            EXPECT_EQ(status, status_type::expired);
            ASSERT_NE(peer, nullptr);
            EXPECT_TRUE(peer->registered());
            adopted = std::move(peer);
            order += 'A';
        }));
    });

    const auto watchdog = clock_type::now() + std::chrono::seconds(1);
    while (order.size() < 2 && context.run_one_until(watchdog) != 0) {
    }
    attachment.request_stop();
    context.restart();
    attachment.run();
    EXPECT_EQ(order, "AB");
}

TEST(Ruvia, timer_remote_cancellation_precedes_claim_in_the_same_expiration_round) {
    using status_type = ruvia::worker_timer_status;
    decltype(auto) context = ruvia::test::new_test_io_context();
    ruvia::event_loop_attachment attachment(context);
    const auto loop = attachment.loop();
    const auto& worker = loop.worker();
    ruvia::worker_timer_registration trigger;
    ruvia::worker_timer_registration notified;
    ruvia::worker_timer_registration withdrawn;
    std::optional<status_type> result;
    asio::post(context, [&] {
        const auto due = std::chrono::steady_clock::time_point::min();
        ASSERT_TRUE(trigger.schedule(worker, due, [&](status_type status) noexcept {
            EXPECT_EQ(status, status_type::expired);
            // Hold the worker in this turn until both requests have returned.
            std::jthread remote([token = notified.cancellation(), &withdrawn] {
                token.cancel();
                token.cancel();
                const auto stale = withdrawn.cancellation();
                stale.cancel();
                withdrawn.cancel();
                stale.cancel();
            });
            remote.join();
            EXPECT_FALSE(result);
        }));
        ASSERT_TRUE(notified.schedule(worker, due, [&](status_type status) noexcept {
            EXPECT_TRUE(worker.is_current());
            EXPECT_FALSE(result);
            result = status;
        }));
        ASSERT_TRUE(withdrawn.schedule(worker, due, [](status_type) noexcept {
            ADD_FAILURE() << "quiet retirement must override a queued cancellation";
        }));
    });

    const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!result && context.run_one_until(limit) != 0) {
    }
    EXPECT_EQ(result, status_type::cancelled);
    attachment.request_stop();
    attachment.run();
}

TEST(Ruvia, timer_due_callback_replaces_token_cancelled_peer) {
    using clock_type = std::chrono::steady_clock;
    using status_type = ruvia::worker_timer_status;

    decltype(auto) context = ruvia::test::new_test_io_context();
    ruvia::event_loop_attachment attachment(context);
    const auto loop = attachment.loop();
    const auto& worker = loop.worker();
    std::string order;
    ruvia::worker_timer_registration trigger;
    ruvia::worker_timer_registration replaced;
    ruvia::worker_timer_registration survivor;

    asio::post(context, [&] {
        const auto due = clock_type::time_point::min() + std::chrono::seconds(1);
        ASSERT_TRUE(trigger.schedule(worker, due, [&, due](status_type status) noexcept {
            EXPECT_EQ(status, status_type::expired);
            order += 'A';
            replaced.cancellation().cancel();
            replaced.cancel();
            asio::post(context, [&] {
                order += '|';
            });
            ASSERT_TRUE(replaced.schedule(worker, due - std::chrono::seconds(1), [&](status_type replacement_status) noexcept {
                EXPECT_EQ(replacement_status, status_type::expired);
                order += 'C';
            }));
        }));
        ASSERT_TRUE(replaced.schedule(worker, due, [](status_type) noexcept {
            ADD_FAILURE() << "reset did not withdraw the queued cancellation";
        }));
        ASSERT_TRUE(survivor.schedule(worker, due, [&](status_type status) noexcept {
            EXPECT_EQ(status, status_type::expired);
            order += 'B';
        }));
    });

    const auto watchdog = clock_type::now() + std::chrono::seconds(5);
    while (order.size() < 4 && context.run_one_until(watchdog) != 0) {
    }
    attachment.request_stop();
    context.restart();
    context.run();
    EXPECT_EQ(order, "AB|C");
}

TEST(Ruvia, timer_shutdown_listener_can_quietly_retire_a_peer) {
    using clock_type = std::chrono::steady_clock;
    using status_type = ruvia::worker_timer_status;

    decltype(auto) context = ruvia::test::new_test_io_context();
    ruvia::event_loop_attachment attachment(context);
    const auto loop = attachment.loop();
    const auto worker = loop.worker();
    ruvia::worker_ref replacement_worker;
    std::optional<status_type> shutdown_status;
    std::optional<status_type> replacement_status;
    struct listener_type final {
        ruvia::worker_timer_registration timer_;
        ruvia::worker_timer_cancellation stale_;
        std::weak_ptr<int> capture_;
    };
    listener_type first;
    listener_type second;

    asio::post(context, [&] {
        const auto arm = [&](listener_type& listener, listener_type& peer) {
            auto capture = std::make_shared<int>(0);
            listener.capture_ = capture;
            ASSERT_TRUE(listener.timer_.schedule(worker, clock_type::time_point::max(), [&, capture = std::move(capture)](status_type status) noexcept {
                EXPECT_TRUE(worker.is_current());
                EXPECT_FALSE(shutdown_status.has_value());
                shutdown_status = status;
                EXPECT_FALSE(peer.capture_.expired());
                peer.timer_.cancel();
                EXPECT_TRUE(peer.capture_.expired());
            }));
            listener.stale_ = listener.timer_.cancellation();
        };
        arm(first, second);
        arm(second, first);
    });
    context.poll();
    attachment.request_stop();
    // Drive the borrowed context natively, without installing Ruvia worker identity.
    context.run_for(std::chrono::seconds(5));
    ASSERT_FALSE(worker.valid());
    EXPECT_EQ(shutdown_status, status_type::cancelled);
    EXPECT_THROW(static_cast<void>(first.timer_.cancellation()), std::logic_error);
    EXPECT_THROW(static_cast<void>(second.timer_.cancellation()), std::logic_error);

    context.restart();
    ruvia::event_loop_attachment replacement(context);
    const auto replacement_loop = replacement.loop();
    replacement_worker = replacement_loop.worker();
    asio::post(context, [&] {
        ASSERT_TRUE(first.timer_.schedule(replacement_worker, clock_type::time_point::min(), [&](status_type status) noexcept {
            replacement_status = status;
            replacement.request_stop();
        }));
        first.stale_.cancel();
        second.stale_.cancel();
    });
    context.run_for(std::chrono::seconds(5));
    EXPECT_EQ(replacement_status, status_type::expired);
    replacement.request_stop();
    context.restart();
    context.run();
}

TEST(Ruvia, operation_interrupt_rejects_rvalues_and_throws_off_worker_without_mutating_stop_source) {
    static_assert(!std::is_constructible_v<ruvia::operation_interrupt, ruvia::operation_interrupt_source&&, const ruvia::worker_ref&, const ruvia::operation_options&, void*, ruvia::operation_interrupt::interrupt_type, const char*>);
    static_assert(!std::is_constructible_v<ruvia::operation_interrupt, ruvia::operation_interrupt_source&, ruvia::worker_ref&&, const ruvia::operation_options&, void*, ruvia::operation_interrupt::interrupt_type, const char*>);
    static_assert(!std::is_constructible_v<ruvia::operation_interrupt, ruvia::operation_interrupt_source&, const ruvia::worker_ref&&, const ruvia::operation_options&, void*, ruvia::operation_interrupt::interrupt_type, const char*>);

    asio::io_context context;
    ruvia::event_loop_attachment attachment(context, {.queue_capacity_ = 4});
    const auto loop = attachment.loop();
    ruvia::operation_interrupt_source source;
    ruvia::stop_source stop;
    const ruvia::operation_options options{.stop_token_ = stop.token()};
    const ruvia::operation_interrupt::interrupt_type noop_interrupt = [](void*) noexcept {};
    EXPECT_THROW([&] {
        const ruvia::operation_interrupt interrupt(source, loop.worker(), options, nullptr, noop_interrupt, "off_worker");
        (void)interrupt;
    }(), std::logic_error);
    EXPECT_FALSE(stop.stop_requested());
    attachment.request_stop();
    context.run();
}

TEST(Ruvia, operation_interrupt_source_stays_with_its_first_worker) {
    asio::io_context owner_context;
    asio::io_context other_context;
    ruvia::event_loop_attachment owner_attachment(owner_context);
    ruvia::event_loop_attachment other_attachment(other_context);
    const auto owner_loop = owner_attachment.loop();
    const auto other_loop = other_attachment.loop();
    ruvia::operation_interrupt_source source;
    ruvia::stop_source stop;
    struct callback_state final {
        const ruvia::worker_ref& worker_;
        int calls_{};
    } called{owner_loop.worker()};
    const auto interrupt = [](void* target) noexcept {
        auto& state = *static_cast<callback_state*>(target);
        EXPECT_TRUE(state.worker_.is_current());
        ++state.calls_;
    };
    std::optional<ruvia::operation_interrupt> running;

    asio::post(owner_context, [&] {
        EXPECT_THROW((void)ruvia::operation_interrupt(source, owner_loop.worker(), {}, &called, nullptr, "missing callback"), std::invalid_argument);
        EXPECT_THROW((void)ruvia::operation_interrupt(source, owner_loop.worker(), {}, &called, interrupt, nullptr), std::invalid_argument);
        // Even an operation with no deadline or token belongs to this worker.
        const ruvia::operation_interrupt first(source, owner_loop.worker(), {}, &called, interrupt, "uncancellable");
        EXPECT_FALSE(first.interrupted());
    });
    owner_context.poll();

    asio::post(other_context, [&] {
        EXPECT_TRUE(other_loop.worker().is_current());
        EXPECT_THROW((void)ruvia::operation_interrupt(source, other_loop.worker(), {}, &called, interrupt, "wrong worker"), std::logic_error);
        EXPECT_THROW((void)ruvia::operation_interrupt(source, other_loop.worker(), {.stop_token_ = stop.token()}, &called, interrupt, "wrong stop target"), std::logic_error);
        other_attachment.request_stop();
    });
    other_context.run();

    asio::post(owner_context, [&] {
        running.emplace(source, owner_loop.worker(), ruvia::operation_options{.stop_token_ = stop.token()}, &called, interrupt, "stoppable");
        EXPECT_FALSE(running->interrupted());
    });
    owner_context.poll();
    ASSERT_TRUE(running.has_value());
    stop.request_stop();
    EXPECT_EQ(called.calls_, 0);
    owner_context.poll();
    EXPECT_EQ(called.calls_, 1);
    EXPECT_EQ(running->cause(), ruvia::operation_interrupt_cause::cancelled);
    asio::post(owner_context, [&] {
        running.reset();
        owner_attachment.request_stop();
    });
    owner_context.run();
}

ruvia::task<void> verify_sleep_preserves_submillisecond_duration(ruvia::event_loop_attachment& attachment, const ruvia::worker_ref& worker) {
    using namespace std::chrono;
    constexpr auto requested = microseconds(1500);
    ruvia::worker_timer_registration watchdog;
    const auto stop = [&attachment](ruvia::worker_timer_status) noexcept {
        attachment.request_stop();
    };
    if (!watchdog.schedule(worker, steady_clock::now() + seconds(5), stop)) {
        ADD_FAILURE() << "could not arm the sleep watchdog";
        co_return;
    }

    constexpr auto origin = steady_clock::time_point{};
    EXPECT_EQ(ruvia::operation_timeout(requested).deadline_from(origin), origin + requested);

    const auto started = steady_clock::now();
    const auto status = co_await ruvia::sleep_for(worker, requested);
    const auto elapsed = steady_clock::now() - started;
    EXPECT_EQ(status, ruvia::sleep_status::elapsed);
    EXPECT_GE(elapsed, requested);
}

ruvia::task<void> wait_for_send_timeout(ruvia::channel_sender<int>& sender, ruvia::operation_options options, const bool& marker_ran) {
    const auto result = co_await sender.send_wait(2, options);
    EXPECT_EQ(result.status(), ruvia::channel_send_status::timed_out);
    EXPECT_TRUE(marker_ran) << "channel send";
}

ruvia::task<void> wait_for_acquire_timeout(ruvia::pool_lease_scheduler& pool, ruvia::operation_options options, const bool& marker_ran) {
    const auto result = co_await pool.acquire(options);
    EXPECT_EQ(result.status(), ruvia::wait_status::timed_out);
    EXPECT_TRUE(marker_ran) << "pool acquire";
}

ruvia::task<void> verify_wait_timeouts_resume_after_timer_turn(const ruvia::worker_ref& worker) {
    auto [sender, receiver] = ruvia::make_channel<int>(worker, {.capacity_ = 1});
    ruvia::pool_lease_scheduler pool(1, worker);
    auto held = co_await pool.acquire();
    if (!sender.send(1).accepted() || !held.has_value()) {
        ADD_FAILURE() << "could not fill the channel and lease pool";
        co_return;
    }
    auto [completion, one_shot] = ruvia::make_one_shot<int>(worker);

    bool marker_ran = false;
    ruvia::worker_timer_registration marker;
    const auto deadline = ruvia::deadline_after(std::chrono::milliseconds(100));
    const ruvia::operation_options options{.timeout_ = ruvia::operation_timeout(deadline)};
    // This timer is first at the shared deadline. Inline resumption would
    // observe its posted marker before the marker had a chance to run.
    EXPECT_TRUE(marker.schedule(worker, deadline, [&](ruvia::worker_timer_status outcome) noexcept {
        EXPECT_EQ(outcome, ruvia::worker_timer_status::expired);
        EXPECT_TRUE(worker.defer_completion([&marker_ran] {
            marker_ran = true;
        }));
    }));
    ruvia::task_scope scope(worker);
    scope.spawn(wait_for_send_timeout(sender, options, marker_ran));
    scope.spawn(wait_for_acquire_timeout(pool, options, marker_ran));
    const auto result = co_await one_shot.wait(options);
    EXPECT_EQ(result.status(), ruvia::wait_status::timed_out);
    EXPECT_TRUE(marker_ran) << "one-shot receive";
    co_await scope.join();
    pool.release(held.value());
}

TEST(Ruvia, timer_sleep_preserves_submillisecond_duration) {
    decltype(auto) context = ruvia::test::new_test_io_context();
    ruvia::event_loop_attachment attachment(context);
    const auto loop = attachment.loop();
    ruvia::test::run_worker_tasks(attachment, verify_sleep_preserves_submillisecond_duration(attachment, loop.worker()));
}

TEST(Ruvia, wait_timeouts_resume_after_timer_turn) {
    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8});
    const auto loop_for_worker = attachment.loop();
    const auto worker = loop_for_worker.worker();
    ruvia::test::run_worker_tasks(attachment, verify_wait_timeouts_resume_after_timer_turn(worker));
}

TEST(Ruvia, worker_timer_lifecycle) {
    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8});
    const auto loop_for_worker_value = attachment.loop();
    const auto worker_value = loop_for_worker_value.worker();
    bool success = false;
    asio::co_spawn(io_context, ruvia::as_awaitable(exercise(attachment, worker_value, success)), asio::detached);
    attachment.run();
    attachment.request_stop();
    EXPECT_TRUE(success);
}

}  // namespace worker_timer_tests

namespace {

template <typename left_type, typename right_type>
concept timeout_orderable = requires(left_type left, right_type right) { left < right; };

template <typename left_type, typename right_type>
concept timeout_equatable = requires(left_type left, right_type right) { left == right; };

static_assert(std::totally_ordered<ruvia::timeout_duration>);
static_assert(!timeout_orderable<ruvia::timeout_duration, std::chrono::nanoseconds>);
static_assert(!timeout_orderable<std::chrono::nanoseconds, ruvia::timeout_duration>);
static_assert(!timeout_equatable<ruvia::timeout_duration, std::chrono::nanoseconds>);
static_assert(!timeout_equatable<std::chrono::nanoseconds, ruvia::timeout_duration>);

enum class deadline_kind : std::uint8_t { read,
    write };

bool deadline_lifecycle_transitions_are_exclusive() {
    using deadline_type = ruvia::deadline_lifecycle<deadline_kind>;
    deadline_type deadline;
    const auto now = deadline_type::clock_type::time_point{};
    if (deadline.kind() != nullptr || deadline.expired() || deadline.take_expired()) {
        return false;
    }

    deadline.arm(now + std::chrono::seconds(1), deadline_kind::read);
    if (deadline.kind() == nullptr || *deadline.kind() != deadline_kind::read || deadline.expire(now).has_value() || deadline.expired()) {
        return false;
    }

    const auto expired_kind = deadline.expire(now + std::chrono::seconds(1));
    if (expired_kind != deadline_kind::read || !deadline.expired() || deadline.kind() == nullptr || *deadline.kind() != deadline_kind::read || !deadline.take_expired()) {
        return false;
    }

    deadline.arm(now, deadline_kind::write);
    deadline.reset();
    if (deadline.kind() != nullptr || deadline.expired() || deadline.take_expired()) {
        return false;
    }

    ruvia::deadline_lifecycle<> unlabelled;
    if (unlabelled.kind() != nullptr || unlabelled.expired()) {
        return false;
    }
    unlabelled.arm(ruvia::deadline_lifecycle<>::clock_type::now());
    return unlabelled.kind() != nullptr && unlabelled.expire(ruvia::deadline_lifecycle<>::clock_type::now()).has_value() && unlabelled.expired() && unlabelled.take_expired();
}

bool operation_deadline_uses_one_absolute_deadline() {
    using deadline_type = ruvia::operation_deadline;
    const deadline_type unlimited;
    if (unlimited.deadline().has_value() || unlimited.remaining().has_value() || unlimited.expired() || unlimited.timeout().has_value()) {
        return false;
    }

    const deadline_type expired(deadline_type::clock_type::time_point{});
    if (!expired.deadline().has_value() || !expired.expired() || expired.remaining() != std::chrono::milliseconds::zero()) {
        return false;
    }

    const deadline_type active(std::optional<ruvia::operation_timeout>(std::chrono::seconds(1)));
    const auto deadline_value = active.deadline();
    const auto remaining = active.remaining();
    if (!deadline_value.has_value() || !remaining.has_value() || remaining->count() <= 0 || *remaining > std::chrono::seconds(1)) {
        return false;
    }
    // Nested operations receive the same absolute deadline, not a fresh relative bound.
    const auto forwarded = active.timeout();
    if (!forwarded.has_value() || forwarded->deadline() != deadline_value || forwarded->duration().has_value()) {
        return false;
    }
    return active.constrained_by(std::chrono::seconds(2)).deadline() == deadline_value && unlimited.constrained_by(std::chrono::seconds(2)).deadline().has_value() && !unlimited.constrained_by(std::nullopt).deadline().has_value();
}

}  // namespace

TEST(Ruvia, deadline_lifecycle_transitions_are_exclusive) {
    EXPECT_TRUE(deadline_lifecycle_transitions_are_exclusive());
}

TEST(Ruvia, operation_deadline_uses_one_absolute_deadline) {
    EXPECT_TRUE(operation_deadline_uses_one_absolute_deadline());
}

TEST(Ruvia, operation_deadline_at_clock_minimum_has_no_time_remaining) {
    using clock_type = ruvia::operation_deadline::clock_type;
    const ruvia::operation_deadline deadline((clock_type::time_point::min)());
    EXPECT_TRUE(deadline.expired());
    EXPECT_EQ(deadline.remaining(), std::chrono::milliseconds::zero());
}

TEST(Ruvia, operation_timeout_is_valid_by_construction) {
    using clock_type = ruvia::operation_timeout::clock_type;
    static_assert(std::is_convertible_v<std::chrono::seconds, ruvia::operation_timeout>);
    static_assert(std::is_convertible_v<ruvia::timeout_duration, ruvia::operation_timeout>);
    static_assert(!std::is_convertible_v<clock_type::time_point, ruvia::operation_timeout>);
    static_assert(std::is_constructible_v<ruvia::operation_timeout, std::chrono::duration<double>>);

    const ruvia::operation_timeout relative = std::chrono::nanoseconds(1);
    EXPECT_EQ(relative.duration(), std::chrono::nanoseconds(1));
    EXPECT_FALSE(relative.deadline().has_value());
    EXPECT_EQ(ruvia::operation_timeout(ruvia::timeout_duration(std::chrono::seconds(2))).duration(), std::chrono::seconds(2));
    EXPECT_THROW(ruvia::operation_timeout(std::chrono::milliseconds(0)), std::invalid_argument);
    EXPECT_THROW(ruvia::operation_timeout(std::chrono::nanoseconds(-1)), std::invalid_argument);
    EXPECT_THROW(ruvia::operation_timeout(ruvia::timeout_duration{}), std::invalid_argument);
    EXPECT_THROW(static_cast<void>(ruvia::operation_options{.timeout_ = std::chrono::seconds(-1)}), std::invalid_argument);

    // An absolute deadline is accepted as given, including one that has passed.
    const ruvia::operation_timeout passed(clock_type::time_point{});
    EXPECT_EQ(passed.deadline(), clock_type::time_point{});
    EXPECT_FALSE(passed.duration().has_value());
    const auto start = clock_type::now();
    EXPECT_EQ(passed.deadline_from(start), clock_type::time_point{});
    EXPECT_EQ(relative.deadline_from(start), start + std::chrono::nanoseconds(1));
    EXPECT_EQ(ruvia::operation_timeout(std::chrono::hours::max()).deadline_from(start), clock_type::time_point::max());

    EXPECT_FALSE(ruvia::operation_timeout::try_from_value(std::chrono::milliseconds(0)).has_value());
    EXPECT_FALSE(ruvia::operation_timeout::try_from_value(std::chrono::seconds(-3)).has_value());
    EXPECT_FALSE(ruvia::operation_timeout::try_from_value(ruvia::timeout_duration{}).has_value());
    EXPECT_EQ(ruvia::operation_timeout::try_from_value(std::chrono::microseconds(1500)), ruvia::operation_timeout(std::chrono::microseconds(1500)));
    EXPECT_EQ(ruvia::operation_timeout::try_from_value(ruvia::timeout_duration(std::chrono::seconds(1))), ruvia::operation_timeout(std::chrono::seconds(1)));
}

TEST(Ruvia, operation_timeout_overrides_only_tighten) {
    using clock_type = ruvia::operation_timeout::clock_type;
    // Two relative limits keep the shorter.
    auto merged = ruvia::override_operation_options({.timeout_ = std::chrono::seconds(5)}, {.timeout_ = std::chrono::seconds(1)});
    EXPECT_EQ(merged.timeout_, ruvia::operation_timeout(std::chrono::seconds(1)));
    merged = ruvia::override_operation_options({.timeout_ = std::chrono::seconds(1)}, {.timeout_ = std::chrono::seconds(5)});
    EXPECT_EQ(merged.timeout_, ruvia::operation_timeout(std::chrono::seconds(1)));
    // Two deadlines keep the earlier.
    const auto early = clock_type::now() + std::chrono::seconds(1);
    const auto late = early + std::chrono::seconds(10);
    merged = ruvia::override_operation_options({.timeout_ = ruvia::operation_timeout(late)}, {.timeout_ = ruvia::operation_timeout(early)});
    EXPECT_EQ(merged.timeout_->deadline(), early);
    merged = ruvia::override_operation_options({.timeout_ = ruvia::operation_timeout(early)}, {.timeout_ = ruvia::operation_timeout(late)});
    EXPECT_EQ(merged.timeout_->deadline(), early);
    // A mixed pair resolves the relative limit at merge time and keeps the earlier deadline.
    merged = ruvia::override_operation_options({.timeout_ = std::chrono::hours(1)}, {.timeout_ = ruvia::operation_timeout(early)});
    EXPECT_EQ(merged.timeout_->deadline(), early);
    const auto before = clock_type::now();
    merged = ruvia::override_operation_options({.timeout_ = ruvia::operation_timeout(late)}, {.timeout_ = std::chrono::milliseconds(5)});
    ASSERT_TRUE(merged.timeout_.has_value());
    ASSERT_TRUE(merged.timeout_->deadline().has_value());
    EXPECT_GE(*merged.timeout_->deadline(), before + std::chrono::milliseconds(5));
    EXPECT_LT(*merged.timeout_->deadline(), late);
    // An unspecified override inherits; a supplied token replaces.
    ruvia::stop_source source;
    merged = ruvia::override_operation_options({.timeout_ = std::chrono::seconds(1)}, {.stop_token_ = source.token()});
    EXPECT_EQ(merged.timeout_, ruvia::operation_timeout(std::chrono::seconds(1)));
    EXPECT_TRUE(merged.stop_token_.has_state());
    merged = ruvia::override_operation_options({}, {.timeout_ = std::chrono::seconds(1)});
    EXPECT_EQ(merged.timeout_, ruvia::operation_timeout(std::chrono::seconds(1)));
}

TEST(Ruvia, linked_operation_options_link_tokens_and_keep_the_timeout) {
    using clock_type = ruvia::operation_timeout::clock_type;
    ruvia::stop_source extra;
    // No base token and one extra pass the extra token through.
    {
        const ruvia::linked_operation_options linked({}, extra.token());
        EXPECT_EQ(linked.options().stop_token_, extra.token());
        EXPECT_FALSE(linked.options().timeout_.has_value());
    }
    // A relative and an absolute timeout are kept unchanged.
    {
        const ruvia::linked_operation_options linked({.timeout_ = std::chrono::seconds(3)}, extra.token());
        EXPECT_EQ(linked.options().timeout_, ruvia::operation_timeout(std::chrono::seconds(3)));
    }
    {
        const auto deadline = clock_type::now() + std::chrono::seconds(3);
        const ruvia::linked_operation_options linked({.timeout_ = ruvia::operation_timeout(deadline)}, extra.token());
        EXPECT_EQ(linked.options().timeout_->deadline(), deadline);
    }
    // Either the base token or an extra token cancels the linked token.
    {
        ruvia::stop_source base;
        ruvia::stop_source first;
        ruvia::stop_source second;
        const ruvia::linked_operation_options linked({.stop_token_ = base.token()}, first.token(), second.token());
        EXPECT_FALSE(linked.options().stop_token_.stop_requested());
        second.request_stop();
        EXPECT_TRUE(linked.options().stop_token_.stop_requested());
    }
    {
        ruvia::stop_source base;
        ruvia::stop_source other;
        const ruvia::linked_operation_options linked({.stop_token_ = base.token()}, other.token());
        EXPECT_NE(linked.options().stop_token_, base.token());
        base.request_stop();
        EXPECT_TRUE(linked.options().stop_token_.stop_requested());
    }
    // Destruction unregisters the parents: a later parent stop no longer reaches the linked token.
    ruvia::stop_source base;
    ruvia::stop_source other;
    ruvia::stop_token linked_token;
    {
        const ruvia::linked_operation_options linked({.stop_token_ = base.token()}, other.token());
        linked_token = linked.options().stop_token_;
    }
    base.request_stop();
    other.request_stop();
    EXPECT_FALSE(linked_token.stop_requested());
}

TEST(Ruvia, timeout_duration_checks_the_original_integer_domain) {
    using wide_milliseconds = std::chrono::duration<std::uint64_t, std::milli>;
    constexpr wide_milliseconds wide(std::numeric_limits<std::uint64_t>::max());
    constexpr ruvia::timeout_duration saturated(wide);
    static_assert(saturated.value() == std::chrono::steady_clock::duration::max());
    static_assert(!std::is_convertible_v<ruvia::timeout_duration, std::chrono::steady_clock::duration>);
    static_assert(!std::is_convertible_v<ruvia::timeout_duration, std::chrono::milliseconds>);
    static_assert(std::is_constructible_v<ruvia::timeout_duration, std::chrono::duration<double>>);

    ruvia::operation_options options{.timeout_ = wide};
    ASSERT_TRUE(options.timeout_.has_value());
    EXPECT_EQ(options.timeout_->duration(), std::chrono::steady_clock::duration::max());

    options.timeout_ = std::chrono::nanoseconds(1);
    EXPECT_EQ(options.timeout_->duration(), std::chrono::nanoseconds(1));

    using thirds = std::chrono::duration<std::int64_t, std::ratio<1, 3>>;
    EXPECT_EQ(ruvia::timeout_duration(thirds(7)).value(), std::chrono::ceil<std::chrono::steady_clock::duration>(thirds(7)));
    EXPECT_EQ(ruvia::timeout_duration(thirds(-7)).value(), std::chrono::ceil<std::chrono::steady_clock::duration>(thirds(-7)));
    using wide_hours = std::chrono::duration<std::int64_t, std::ratio<3600>>;
    EXPECT_EQ(ruvia::timeout_duration(wide_hours::min()).value(), std::chrono::steady_clock::duration::min());
}

TEST(Ruvia, wide_positive_timeouts_remain_active_and_can_be_tightened) {
    using wide_milliseconds = std::chrono::duration<std::uint64_t, std::milli>;
    const wide_milliseconds wide(std::numeric_limits<std::uint64_t>::max());
    const ruvia::operation_deadline timeout{std::optional<ruvia::operation_timeout>(wide)};
    EXPECT_FALSE(timeout.expired());
    ASSERT_TRUE(timeout.remaining().has_value());
    EXPECT_GT(*timeout.remaining(), std::chrono::milliseconds::zero());

    const ruvia::operation_deadline unlimited;
    EXPECT_FALSE(unlimited.constrained_by(wide).expired());
    ruvia::deadline_lifecycle<> deadline;
    deadline.arm(*timeout.deadline());
    EXPECT_FALSE(deadline.expire(std::chrono::steady_clock::now()).has_value());
    EXPECT_TRUE(deadline.expire(std::chrono::steady_clock::time_point::max()).has_value());

    const auto tightened = ruvia::override_operation_options({.timeout_ = wide}, {.timeout_ = std::chrono::nanoseconds(1)});
    ASSERT_TRUE(tightened.timeout_.has_value());
    EXPECT_EQ(tightened.timeout_->duration(), std::chrono::nanoseconds(1));
    const auto retained = ruvia::override_operation_options(tightened, {.timeout_ = wide});
    EXPECT_EQ(retained.timeout_, tightened.timeout_);
}

TEST(Ruvia, timer_conversions_do_not_narrow_before_saturation) {
    using clock_type = std::chrono::steady_clock;
    using wide_ticks = std::chrono::duration<std::uint64_t, clock_type::duration::period>;
    const wide_ticks ticks(std::numeric_limits<std::uint64_t>::max());
    EXPECT_EQ(ruvia::deadline_after(clock_type::time_point{}, ticks), clock_type::time_point::max());

    using wide_milliseconds = std::chrono::duration<std::uint64_t, std::milli>;
    const wide_milliseconds milliseconds(std::numeric_limits<std::uint64_t>::max());
    EXPECT_EQ(ruvia::ceil_milliseconds(milliseconds), std::chrono::milliseconds::max());
    EXPECT_EQ(ruvia::ceil_milliseconds(std::chrono::nanoseconds(1)), std::chrono::milliseconds(1));
}

namespace worker_timer_cold_frame_tests {

struct allocation_counts final {
    std::size_t allocations_{0};
    std::size_t deallocations_{0};
};

template <typename t_type>
class counting_allocator {
public:
    using value_type = t_type;

    explicit counting_allocator(allocation_counts& counts) noexcept :
        counts_(&counts) {}

    template <typename u_type>
    counting_allocator(const counting_allocator<u_type>& other) noexcept :
        counts_(other.counts()) {}

    [[nodiscard]] t_type* allocate(std::size_t count) {
        ++counts_->allocations_;
        return std::allocator<t_type>{}.allocate(count);
    }

    void deallocate(t_type* pointer, std::size_t count) noexcept {
        ++counts_->deallocations_;
        std::allocator<t_type>{}.deallocate(pointer, count);
    }

    [[nodiscard]] allocation_counts* counts() const noexcept {
        return counts_;
    }

    template <typename u_type>
    [[nodiscard]] bool operator==(const counting_allocator<u_type>& other) const noexcept {
        return counts_ == other.counts();
    }

private:
    allocation_counts* counts_;
};

struct frame_allocation final {
    explicit frame_allocation(allocation_counts& counts) :
        values_(256, 0, counting_allocator<int>(counts)) {}

    std::vector<int, counting_allocator<int>> values_;
};

template <typename result_type>
ruvia::task<result_type> cold_frame(frame_allocation frame, bool& ran) {
    ran = true;
    if constexpr (std::is_void_v<result_type>) {
        co_return;
    } else {
        co_return static_cast<int>(frame.values_.size());
    }
}

template <typename result_type>
bool check_cold_frame(bool cross_thread) {
    allocation_counts counts;
    bool ran = false;
    std::optional<ruvia::task<result_type>> task_value;
    auto create = [&] {
        task_value.emplace(cold_frame<result_type>(frame_allocation(counts), ran));
    };
    if (cross_thread) {
        std::thread(create).join();
    } else {
        create();
    }
    if (ran || counts.allocations_ == counts.deallocations_) {
        return false;
    }
    if (cross_thread) {
        std::thread([&] {
            task_value.reset();
        }).join();
    } else {
        task_value.reset();
    }
    return !ran && counts.allocations_ == counts.deallocations_;
}

}  // namespace worker_timer_cold_frame_tests

TEST(Ruvia, cold_task_frame_same_thread) {
    EXPECT_TRUE(worker_timer_cold_frame_tests::check_cold_frame<void>(false));
    EXPECT_TRUE(worker_timer_cold_frame_tests::check_cold_frame<int>(false));
}

TEST(Ruvia, cold_task_frame_cross_thread) {
    EXPECT_TRUE(worker_timer_cold_frame_tests::check_cold_frame<void>(true));
    EXPECT_TRUE(worker_timer_cold_frame_tests::check_cold_frame<int>(true));
}

TEST(Ruvia, timer_registration_registered_reflects_expiry_and_teardown) {
    {
        asio::io_context io_context;
        ruvia::event_loop_attachment attachment(io_context, {.queue_capacity_ = 8});
        const auto loop = attachment.loop();
        const auto worker = loop.worker();
        bool pending_before_expiry = false;
        bool pending_after_expiry = true;
        const auto exercise = [&]() -> ruvia::task<void> {
            ruvia::worker_timer_registration reg;
            bool fired = false;
            EXPECT_TRUE(reg.schedule(worker, std::chrono::steady_clock::now() + std::chrono::milliseconds(1), [&](ruvia::worker_timer_status status) noexcept {
                fired = status == ruvia::worker_timer_status::expired;
            }));
            pending_before_expiry = reg.registered();
            static_cast<void>(co_await ruvia::sleep_for(worker, std::chrono::milliseconds(10)));
            pending_after_expiry = !fired || reg.registered();
        };
        ruvia::test::run_worker_tasks(attachment, exercise());
        EXPECT_TRUE(pending_before_expiry);
        EXPECT_FALSE(pending_after_expiry);
    }

    ruvia::worker_timer_registration reg;
    ruvia::worker_timer_cancellation cancel;
    {
        asio::io_context io_context;
        ruvia::event_loop_attachment attachment(io_context, {.queue_capacity_ = 8});
        const auto loop = attachment.loop();
        const auto worker = loop.worker();
        asio::post(io_context, [&] {
            ASSERT_TRUE(reg.schedule(worker, std::chrono::steady_clock::now() + std::chrono::hours(1), [](ruvia::worker_timer_status) noexcept {}));
            cancel = reg.cancellation();
            EXPECT_TRUE(reg.registered());
            EXPECT_TRUE(cancel.valid());
            attachment.request_stop();
        });
        attachment.run();
    }
    EXPECT_FALSE(reg.registered());
    EXPECT_FALSE(cancel.valid());
    cancel.cancel();
    reg.cancel();
}

TEST(Ruvia, timer_burst_drain_shrinks_slots_without_aba_collision) {
    asio::io_context io_context;
    ruvia::event_loop_attachment attachment(io_context, {.queue_capacity_ = 4});
    const auto loop = attachment.loop();
    const auto worker = loop.worker();
    bool ok = false;
    const auto exercise = [&]() -> ruvia::task<void> {
        constexpr std::size_t burst_size = 64;
        std::vector<ruvia::worker_timer_registration> first_burst(burst_size);
        std::size_t first_cancelled = 0;
        for (std::size_t index = 0; index < burst_size; ++index) {
            EXPECT_TRUE(first_burst[index].schedule(worker, std::chrono::steady_clock::now() + std::chrono::hours(1), [&](ruvia::worker_timer_status status) noexcept {
                if (status == ruvia::worker_timer_status::cancelled) {
                    ++first_cancelled;
                }
            }));
        }
        auto stale_cancel = first_burst.back().cancellation();
        EXPECT_TRUE(stale_cancel.valid());
        for (auto& reg : first_burst) {
            reg.cancel_and_notify();
        }
        static_cast<void>(co_await ruvia::sleep_for(worker, std::chrono::milliseconds(1)));

        std::vector<ruvia::worker_timer_registration> second_burst(burst_size);
        std::size_t second_expired = 0;
        std::size_t second_cancelled = 0;
        for (std::size_t index = 0; index < burst_size; ++index) {
            EXPECT_TRUE(second_burst[index].schedule(worker, std::chrono::steady_clock::now() + std::chrono::milliseconds(2), [&](ruvia::worker_timer_status status) noexcept {
                if (status == ruvia::worker_timer_status::expired) {
                    ++second_expired;
                } else {
                    ++second_cancelled;
                }
            }));
        }
        // Stale cancellation from the pre-shrink burst must not match regrown slots.
        stale_cancel.cancel();
        static_cast<void>(co_await ruvia::sleep_for(worker, std::chrono::milliseconds(15)));
        ok = first_cancelled == burst_size && second_cancelled == 0 && second_expired == burst_size;
    };
    ruvia::test::run_worker_tasks(attachment, exercise());
    EXPECT_TRUE(ok);
}

TEST(Ruvia, timer_shutdown_retires_burst_with_peer_cancellation) {
    constexpr std::size_t burst_size = 2048;
    asio::io_context context;
    ruvia::event_loop_attachment attachment(context, {.queue_capacity_ = 4});
    const auto loop = attachment.loop();
    const auto worker = loop.worker();
    std::vector<ruvia::worker_timer_registration> registrations(burst_size);
    std::vector<unsigned> notifications(burst_size);
    asio::post(context, [&] {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::hours(1);
        for (std::size_t index = 0; index < registrations.size(); ++index) {
            EXPECT_TRUE(registrations[index].schedule(worker, deadline, [&registrations, &notifications, index](ruvia::worker_timer_status status) noexcept {
                EXPECT_EQ(status, ruvia::worker_timer_status::cancelled);
                ++notifications[index];
                if (index == 0) {
                    registrations.back().cancel();
                }
            }));
        }
        registrations[1].cancel_and_notify();
        attachment.request_stop();
    });
    attachment.run();
    for (std::size_t index = 0; index < registrations.size(); ++index) {
        EXPECT_FALSE(registrations[index].registered());
        EXPECT_EQ(notifications[index], index + 1 != registrations.size() ? 1U : 0U);
    }
}

TEST(Ruvia, sleep_distinguishes_cancelled_from_worker_stopping) {
    asio::io_context io_context;
    ruvia::event_loop_attachment attachment(io_context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    const auto worker = loop.worker();
    std::optional<ruvia::sleep_status> cancelled_status;
    std::optional<ruvia::sleep_status> stopping_status;
    const auto exercise = [&]() -> ruvia::task<void> {
        ruvia::stop_source stop;
        ruvia::task_scope scope(worker);
        auto wait_cancel = [](const ruvia::worker_ref& w, ruvia::stop_token tok, std::optional<ruvia::sleep_status>& out) -> ruvia::task<void> {
            out = co_await ruvia::sleep_for(w, std::chrono::hours(1), std::move(tok));
        };
        auto wait_stop = [](const ruvia::worker_ref& w, std::optional<ruvia::sleep_status>& out) -> ruvia::task<void> {
            out = co_await ruvia::sleep_for(w, std::chrono::hours(1));
        };
        scope.spawn(wait_cancel(worker, stop.token(), cancelled_status));
        scope.spawn(wait_stop(worker, stopping_status));
        stop.request_stop();
        static_cast<void>(co_await ruvia::sleep_for(worker, std::chrono::milliseconds(1)));
        attachment.request_stop();
        co_await scope.join();
    };
    ruvia::test::run_worker_tasks(attachment, exercise());
    EXPECT_EQ(cancelled_status, ruvia::sleep_status::cancelled);
    EXPECT_EQ(stopping_status, ruvia::sleep_status::worker_stopping);
}

TEST(Ruvia, operation_interrupt_reports_worker_stopping_and_skips_interrupted_by) {
    asio::io_context io_context;
    ruvia::event_loop_attachment attachment(io_context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    const auto worker = loop.worker();
    ruvia::operation_interrupt_source source;
    ruvia::stop_source stop;
    int interrupted_calls = 0;
    const auto interrupt_cb = [](void* target) noexcept {
        ++*static_cast<int*>(target);
    };
    std::optional<ruvia::operation_interrupt> interrupt;
    std::optional<ruvia::operation_interrupt_cause> observed_cause;
    asio::post(io_context, [&] {
        interrupt.emplace(source, worker, ruvia::operation_options{.timeout_ = std::chrono::hours(1), .stop_token_ = stop.token()}, &interrupted_calls, interrupt_cb, "stopping_test");
        attachment.request_stop();
    });
    attachment.run();
    if (interrupt.has_value()) {
        observed_cause = interrupt->cause();
        interrupt.reset();
    }
    EXPECT_EQ(interrupted_calls, 1);
    EXPECT_EQ(observed_cause, ruvia::operation_interrupt_cause::worker_stopping);

    stop.request_stop();
    const ruvia::operation_steps steps({.timeout_ = std::chrono::seconds(1), .stop_token_ = stop.token()});
    EXPECT_FALSE(steps.interrupted_by(ruvia::operation_interrupt_cause::worker_stopping));
    EXPECT_TRUE(steps.interrupted_by(ruvia::operation_interrupt_cause::cancelled));
}

namespace worker_timer_duration_checks {

template <typename duration_type>
concept supports_try_from_value = requires(duration_type value) { ruvia::operation_timeout::try_from_value(value); };

}  // namespace worker_timer_duration_checks

TEST(Ruvia, timeout_duration_and_operation_timeout_reject_bool_chars_and_support_floating_point) {
    using namespace std::chrono_literals;

    static_assert(!std::is_constructible_v<ruvia::timeout_duration, std::int64_t>);
    static_assert(!std::is_constructible_v<ruvia::timeout_duration, int>);
    static_assert(!ruvia::duration_rep<bool>);
    static_assert(!ruvia::duration_rep<char>);
    static_assert(!ruvia::duration_rep<wchar_t>);
    static_assert(!ruvia::duration_rep<char8_t>);
    static_assert(!ruvia::duration_rep<char16_t>);
    static_assert(!ruvia::duration_rep<char32_t>);
    static_assert(ruvia::duration_rep<signed char>);
    static_assert(ruvia::duration_rep<unsigned char>);
    static_assert(ruvia::duration_rep<int>);
    static_assert(ruvia::duration_rep<double>);
    static_assert(ruvia::duration_rep<float>);

    static_assert(!std::is_constructible_v<ruvia::timeout_duration, std::chrono::duration<bool>>);
    static_assert(!std::is_constructible_v<ruvia::timeout_duration, std::chrono::duration<char>>);
    static_assert(!std::is_constructible_v<ruvia::timeout_duration, std::chrono::duration<wchar_t>>);
    static_assert(!std::is_constructible_v<ruvia::timeout_duration, std::chrono::duration<char8_t>>);
    static_assert(!std::is_constructible_v<ruvia::timeout_duration, std::chrono::duration<char16_t>>);
    static_assert(!std::is_constructible_v<ruvia::timeout_duration, std::chrono::duration<char32_t>>);
    static_assert(!std::is_constructible_v<ruvia::operation_timeout, std::chrono::duration<bool>>);
    static_assert(!std::is_constructible_v<ruvia::operation_timeout, std::chrono::duration<char>>);
    static_assert(!worker_timer_duration_checks::supports_try_from_value<std::chrono::duration<bool>>);
    static_assert(!worker_timer_duration_checks::supports_try_from_value<std::chrono::duration<char>>);

    constexpr ruvia::timeout_duration one_and_half(1.5s);
    EXPECT_EQ(one_and_half.value(), std::chrono::duration_cast<ruvia::timeout_duration::duration_type>(1500ms));

    const ruvia::operation_timeout op_one_and_half(1.5s);
    EXPECT_EQ(op_one_and_half.duration(), std::chrono::duration_cast<ruvia::operation_timeout::clock_type::duration>(1500ms));

    // Positive sub-tick duration rounds up to 1 tick rather than truncating to 0.
    const std::chrono::duration<double, std::nano> sub_tick(0.2);
    const ruvia::operation_timeout rounded_up(sub_tick);
    ASSERT_TRUE(rounded_up.duration().has_value());
    EXPECT_GE(rounded_up.duration()->count(), 1);

    // Huge finite floating-point durations saturate to clock max.
    const std::chrono::duration<double> huge(1e300);
    const ruvia::operation_timeout saturated(huge);
    EXPECT_EQ(saturated.duration(), (ruvia::operation_timeout::clock_type::duration::max)());

    // Non-positive and NaN floating-point inputs are rejected by operation_timeout.
    const std::chrono::duration<double> nan_duration(std::numeric_limits<double>::quiet_NaN());
    const std::chrono::duration<double> zero_duration(0.0);
    const std::chrono::duration<double> negative_duration(-1.5);
    EXPECT_EQ(ruvia::timeout_duration(nan_duration).value(), ruvia::timeout_duration::duration_type::zero());
    EXPECT_LT(ruvia::timeout_duration(negative_duration).value().count(), 0);
    EXPECT_FALSE(ruvia::operation_timeout::try_from_value(nan_duration).has_value());
    EXPECT_FALSE(ruvia::operation_timeout::try_from_value(zero_duration).has_value());
    EXPECT_FALSE(ruvia::operation_timeout::try_from_value(negative_duration).has_value());
    EXPECT_THROW((void)ruvia::operation_timeout(nan_duration), std::invalid_argument);
    EXPECT_THROW((void)ruvia::operation_timeout(zero_duration), std::invalid_argument);
    EXPECT_THROW((void)ruvia::operation_timeout(negative_duration), std::invalid_argument);
}

TEST(Ruvia, timer_schedule_null_rejection_linked_operation_dual_tokens_and_typed_interrupt) {
    static_assert(!std::is_move_constructible_v<ruvia::operation_interrupt_source>);
    static_assert(!std::is_move_constructible_v<ruvia::operation_interrupt>);
    static_assert(!ruvia::linked_operation_starter<int>);
    static_assert(ruvia::linked_operation_starter<ruvia::task<int> (*)(const ruvia::operation_options&)>);

    bool lane_active = true;
    EXPECT_THROW((void)ruvia::acquire_operation_lane(lane_active, nullptr), std::logic_error);
    EXPECT_THROW(ruvia::operation_interrupt::throw_cause(ruvia::operation_interrupt_cause::cancelled, nullptr), std::system_error);

    asio::io_context io_context;
    ruvia::event_loop_attachment attachment(io_context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    const auto worker = loop.worker();

    bool user_cancelled_ok = false;
    bool host_cancelled_ok = false;
    int typed_interrupt_count = 0;

    struct interrupt_probe final {
        int* count_{};
        void on_interrupt() noexcept {
            ++*count_;
        }
    };

    const auto exercise = [&]() -> ruvia::task<void> {
        // schedule() rejects empty callback with std::invalid_argument and accepts rvalue worker_ref.
        ruvia::worker_timer_registration reg;
        EXPECT_THROW((void)reg.schedule(worker, std::chrono::steady_clock::now() + std::chrono::seconds(1), {}), std::invalid_argument);
        bool timer_fired = false;
        EXPECT_TRUE(reg.schedule(ruvia::worker_ref(worker), std::chrono::steady_clock::now(), [&timer_fired](ruvia::worker_timer_status status) noexcept {
            timer_fired = status == ruvia::worker_timer_status::expired;
        }));
        (void)co_await ruvia::sleep_for(worker, std::chrono::milliseconds(2));
        EXPECT_TRUE(timer_fired);

        // start_linked_operation with two distinct stoppable tokens cancels on either user or host stop.
        const auto sleep_until_stopped = [](const ruvia::worker_ref& w, ruvia::stop_token tok) -> ruvia::task<ruvia::sleep_status> {
            co_return co_await ruvia::sleep_for(w, std::chrono::hours(1), std::move(tok));
        };
        const auto wait_for_linked_stop = [&worker, sleep_until_stopped](const ruvia::operation_options& opts) -> ruvia::task<ruvia::sleep_status> {
            return sleep_until_stopped(worker, opts.stop_token_);
        };
        const auto record_sleep_status = [](ruvia::task<ruvia::sleep_status> op, ruvia::sleep_status& out) -> ruvia::task<void> {
            out = co_await std::move(op);
        };
        {
            ruvia::stop_source user_stop;
            ruvia::stop_source host_stop;
            ruvia::sleep_status status = ruvia::sleep_status::elapsed;
            ruvia::task_scope scope(worker);
            scope.spawn(record_sleep_status(ruvia::start_linked_operation({.stop_token_ = user_stop.token()}, host_stop.token(), wait_for_linked_stop), status));
            user_stop.request_stop();
            co_await scope.join();
            user_cancelled_ok = status == ruvia::sleep_status::cancelled && !host_stop.stop_requested();
        }
        {
            ruvia::stop_source user_stop;
            ruvia::stop_source host_stop;
            ruvia::sleep_status status = ruvia::sleep_status::elapsed;
            ruvia::task_scope scope(worker);
            scope.spawn(record_sleep_status(ruvia::start_linked_operation({.stop_token_ = user_stop.token()}, host_stop.token(), wait_for_linked_stop), status));
            host_stop.request_stop();
            co_await scope.join();
            host_cancelled_ok = status == ruvia::sleep_status::cancelled && !user_stop.stop_requested();
        }

        // operation_interrupt::bind<&interrupt_probe::on_interrupt> and integral_constant ctor.
        ruvia::operation_interrupt_source source;
        interrupt_probe probe{&typed_interrupt_count};
        {
            ruvia::stop_source stop_a;
            auto guard_a = ruvia::operation_interrupt::bind<&interrupt_probe::on_interrupt>(source, worker, {.stop_token_ = stop_a.token()}, probe, "typed_bind");
            stop_a.request_stop();
            EXPECT_TRUE(guard_a.interrupted());
            EXPECT_EQ(guard_a.cause(), ruvia::operation_interrupt_cause::cancelled);
        }
        {
            ruvia::stop_source stop_b;
            ruvia::operation_interrupt guard_b(source, worker, {.stop_token_ = stop_b.token()}, probe, std::integral_constant<void (interrupt_probe::*)() noexcept, &interrupt_probe::on_interrupt>{}, "typed_ctor");
            stop_b.request_stop();
            EXPECT_TRUE(guard_b.interrupted());
        }
    };
    ruvia::test::run_worker_tasks(attachment, exercise());
    EXPECT_TRUE(user_cancelled_ok);
    EXPECT_TRUE(host_cancelled_ok);
    EXPECT_EQ(typed_interrupt_count, 2);
}

TEST(RuviaDeathTest, sleep_operation_terminates_when_destroyed_before_await_resume) {
    const auto destroy_after_wake_before_resume = [] {
        asio::io_context io_context;
        ruvia::event_loop_attachment attachment(io_context, {.queue_capacity_ = 4});
        const auto loop = attachment.loop();
        const auto worker = loop.worker();
        const ruvia::event_loop_runner_guard runner(attachment);
        ruvia::stop_source stop;
        auto sleep_op = ruvia::sleep_for(worker, std::chrono::hours(1), stop.token());
        ASSERT_FALSE(sleep_op.await_ready());
        ASSERT_TRUE(sleep_op.await_suspend(std::noop_coroutine()));
        // Trigger cancellation so on_end clears continuation_ and queues defer_resume,
        // then destroy sleep_op without calling await_resume().
        stop.request_stop();
        while (io_context.poll() != 0U) {
        }
        std::set_terminate([] {
            std::_Exit(EXIT_SUCCESS);
        });
    };
    ASSERT_EXIT(
        {
            destroy_after_wake_before_resume();
            std::_Exit(EXIT_FAILURE);
        },
        ::testing::ExitedWithCode(EXIT_SUCCESS), "");
}
