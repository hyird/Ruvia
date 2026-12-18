#include "ruvia/worker_wait.h"

#include <algorithm>
#include <array>
#include <barrier>
#include <chrono>
#include <concepts>
#include <coroutine>
#include <cstddef>
#include <exception>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <optional>
#include <semaphore>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>

#include <asio/io_context.hpp>
#include <asio/post.hpp>
#include <gtest/gtest.h>

#include "handoff_fixture.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/move_only_function.h"
#include "ruvia/operation_options.h"
#include "ruvia/pool_lease.h"
#include "ruvia/slot_pool.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/task_group.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"
#include "worker_task_fixture.h"

namespace ruvia::test::worker_wait_tests {

struct counting_observer final {
    void worker_stopping() noexcept {
        ++stopping_;
    }
    void worker_stopping_complete() noexcept {
        ++completed_;
        complete_after_stopping_ = stopping_ == 1;
    }

    worker_shutdown_registration registration_;
    int stopping_{0};
    int completed_{0};
    bool complete_after_stopping_{false};
};

TEST(Ruvia, worker_shutdown_registration_runs_both_phases_once) {
    auto observer = std::make_shared<counting_observer>();
    auto dropped = std::make_shared<counting_observer>();
    {
        asio::io_context io_context;
        auto attachment = event_loop_attachment(io_context, {.queue_capacity_ = 8});
        const auto loop_for_worker_value = attachment.loop();
        const auto worker_value = loop_for_worker_value.worker();
        EXPECT_TRUE(worker_value.register_shutdown(observer, &counting_observer::registration_));
        EXPECT_THROW(static_cast<void>(worker_value.register_shutdown(observer, &counting_observer::registration_)), std::logic_error);
        EXPECT_TRUE(worker_value.register_shutdown(dropped, &counting_observer::registration_));
        // Destroying the owner unlinks it before the worker stops.
        dropped.reset();
        attachment.request_stop();
        io_context.run();
    }
    EXPECT_EQ(observer->stopping_, 1);
    EXPECT_EQ(observer->completed_, 1);
    EXPECT_TRUE(observer->complete_after_stopping_);
    EXPECT_FALSE(worker_ref{}.register_shutdown(observer, &counting_observer::registration_));
}

TEST(Ruvia, worker_shutdown_registration_has_one_winner_across_workers) {
    decltype(auto) first_io = new_test_io_context();
    decltype(auto) second_io = new_test_io_context();
    auto first_attachment = event_loop_attachment(first_io, {.queue_capacity_ = 8});
    auto second_attachment = event_loop_attachment(second_io, {.queue_capacity_ = 8});
    const auto first_loop = first_attachment.loop();
    const auto second_loop = second_attachment.loop();
    const auto first_worker = first_loop.worker();
    const auto second_worker = second_loop.worker();

    // Race fresh members rather than retrying a member that already has a winner.
    constexpr std::size_t attempts = 64;
    std::array<std::shared_ptr<counting_observer>, attempts> observers;
    for (auto& observer : observers) {
        observer = std::make_shared<counting_observer>();
    }
    enum class registration_result { refused,
        accepted,
        duplicate };
    std::array<registration_result, attempts> first_results{};
    std::array<registration_result, attempts> second_results{};
    std::barrier start{2};
    const auto register_all = [&observers, &start](const worker_ref& worker, std::array<registration_result, attempts>& results) {
        for (std::size_t index = 0; index != observers.size(); ++index) {
            start.arrive_and_wait();
            try {
                results[index] = worker.register_shutdown(observers[index], &counting_observer::registration_) ? registration_result::accepted : registration_result::refused;
            } catch (const std::logic_error&) {
                results[index] = registration_result::duplicate;
            }
        }
    };
    std::jthread contender([&register_all, &first_worker, &first_results] {
        register_all(first_worker, first_results);
    });
    register_all(second_worker, second_results);
    contender.join();

    first_attachment.request_stop();
    first_io.run();
    for (std::size_t index = 0; index != observers.size(); ++index) {
        SCOPED_TRACE(index);
        const bool first_won = first_results[index] == registration_result::accepted;
        EXPECT_EQ(first_results[index], first_won ? registration_result::accepted : registration_result::duplicate);
        EXPECT_EQ(second_results[index], first_won ? registration_result::duplicate : registration_result::accepted);
        EXPECT_EQ(observers[index]->stopping_, first_won ? 1 : 0);
        EXPECT_EQ(observers[index]->completed_, first_won ? 1 : 0);
        EXPECT_EQ(observers[index]->complete_after_stopping_, first_won);
    }

    second_attachment.request_stop();
    second_io.run();
    for (std::size_t index = 0; index != observers.size(); ++index) {
        SCOPED_TRACE(index);
        EXPECT_EQ(observers[index]->stopping_, 1);
        EXPECT_EQ(observers[index]->completed_, 1);
        EXPECT_TRUE(observers[index]->complete_after_stopping_);
    }
}

TEST(Ruvia, worker_shutdown_registration_can_retry_after_stopping_refusal) {
    decltype(auto) stopped_io = new_test_io_context();
    decltype(auto) live_io = new_test_io_context();
    auto stopped_attachment = event_loop_attachment(stopped_io, {.queue_capacity_ = 8});
    auto live_attachment = event_loop_attachment(live_io, {.queue_capacity_ = 8});
    const auto stopped_loop = stopped_attachment.loop();
    const auto live_loop = live_attachment.loop();
    const auto stopped_worker = stopped_loop.worker();
    const auto live_worker = live_loop.worker();
    const auto observer = std::make_shared<counting_observer>();

    stopped_attachment.request_stop();
    stopped_io.run();
    EXPECT_FALSE(stopped_worker.register_shutdown(observer, &counting_observer::registration_));
    ASSERT_TRUE(live_worker.register_shutdown(observer, &counting_observer::registration_));
    EXPECT_THROW(static_cast<void>(stopped_worker.register_shutdown(observer, &counting_observer::registration_)), std::logic_error);
    EXPECT_EQ(observer->stopping_, 0);
    EXPECT_EQ(observer->completed_, 0);

    live_attachment.request_stop();
    live_io.run();
    EXPECT_EQ(observer->stopping_, 1);
    EXPECT_EQ(observer->completed_, 1);
    EXPECT_TRUE(observer->complete_after_stopping_);
}

TEST(Ruvia, worker_completion_lane_bypasses_full_queue) {
    asio::io_context io_context;
    auto attachment = event_loop_attachment(io_context, {.queue_capacity_ = 1});
    const auto loop_for_worker_value = attachment.loop();
    const auto worker_value = loop_for_worker_value.worker();
    int ran = 0;
    ASSERT_TRUE(worker_value
            .post([&ran] {
        ++ran;
    }).accepted());
    ASSERT_EQ(worker_value
                  .post([&ran] {
        ++ran;
    }).status(),
        post_status::queue_full);
    EXPECT_TRUE(worker_value.defer_completion([&ran] {
        ran += 10;
    }));
    EXPECT_THROW(static_cast<void>(worker_value.defer_completion(move_only_function<void()>{})), std::invalid_argument);
    io_context.run_one();
    io_context.poll();
    EXPECT_EQ(ran, 11);
    attachment.request_stop();
    io_context.run();
    int destroyed = 0;
    EXPECT_FALSE(worker_value.defer_completion([flag = destroyed_probe(destroyed)] {}));
    EXPECT_EQ(destroyed, 1);
    EXPECT_FALSE(worker_ref{}.defer_completion([] {}));
}

TEST(Ruvia, worker_wait_result_factories_fix_category) {
    const auto value = wait_result<int>::from_value(7);
    EXPECT_EQ(value.status(), wait_status::value);
    EXPECT_EQ(value.value(), 7);
    const auto timed_out = wait_result<int>::from_status(wait_status::timed_out);
    EXPECT_EQ(timed_out.status(), wait_status::timed_out);
    EXPECT_FALSE(timed_out.has_value());
    EXPECT_THROW(static_cast<void>(wait_result<int>::from_status(wait_status::value)), std::invalid_argument);
}

struct leave_probe final {
    int& count_;
    void notify() const noexcept {
        ++count_;
    }
    void mutate() noexcept {
        ++count_;
    }
};

struct lease_test_policy final {
    struct owner_type final {};
    enum class deadline_kind_type { acquire };

    static void throw_acquire_failure(const owner_type&, wait_status) {
        throw std::logic_error("unexpected acquire failure");
    }
    static void throw_aborted(const owner_type&, pool_slot_abort_reason) {
        throw std::logic_error("unexpected slot abort");
    }
    static void expire_slot(owner_type&, std::size_t, deadline_kind_type) noexcept {}
    static void cancel_slot(owner_type&, std::size_t) noexcept {}
};

template <typename acquire_type, auto fn, typename target_type>
concept binds_leave_callback = requires(acquire_type& acquire, target_type&& target) {
    acquire.template set_on_leave<fn>(std::forward<target_type>(target));
};

}  // namespace ruvia::test::worker_wait_tests

namespace ruvia::test::delivery_result_tests {

struct payload_state final {
    ruvia::move_only_function<void()> reenter_;
    int destroyed_{};
    bool throw_on_move_{};
};

struct payload final {
    payload() = default;
    explicit payload(payload_state& state) :
        value_(std::make_unique<int>(42)),
        state_(&state) {}
    payload(const payload&) = delete;
    payload& operator=(const payload&) = delete;
    payload(payload&& other) :
        state_(other.state_) {
        if (state_ != nullptr && state_->throw_on_move_) {
            throw std::runtime_error("payload move failed");
        }
        value_ = std::move(other.value_);
    }
    ~payload() {
        if (value_) {
            value_.reset();
            ++state_->destroyed_;
            state_->reenter_();
        }
    }

    std::unique_ptr<int> value_;
    payload_state* state_{};
};

template <typename value_type>
[[nodiscard]] auto make_rejected_delivery(value_type&& value) {
    return ruvia::worker_ref{}.post_payload(std::forward<value_type>(value), [](value_type&&) -> ruvia::move_only_function<void()> {
        return {};
    });
}

}  // namespace ruvia::test::delivery_result_tests

TEST(Ruvia, worker_delivery_failed_extraction_retains_rejected_payload) {
    using namespace ruvia::test::delivery_result_tests;
    payload_state state;
    state.reenter_ = [] {};
    {
        auto result = make_rejected_delivery(payload(state));
        state.throw_on_move_ = true;
        EXPECT_THROW(static_cast<void>(std::move(result).take_rejected()), std::runtime_error);
        state.throw_on_move_ = false;
        EXPECT_EQ(state.destroyed_, 0);
        EXPECT_EQ(result.status(), ruvia::post_status::stopping);
        ASSERT_NE(result.rejected(), nullptr);
        ASSERT_NE(result.rejected()->value_, nullptr);
        EXPECT_EQ(*result.rejected()->value_, 42);
        const auto extracted = std::move(result).take_rejected();
        ASSERT_NE(extracted.value_, nullptr);
        EXPECT_EQ(*extracted.value_, 42);
        EXPECT_EQ(result.rejected(), nullptr);
        EXPECT_EQ(result.status(), ruvia::post_status::stopping);
        EXPECT_THROW(static_cast<void>(std::move(result).take_rejected()), std::logic_error);
    }
    EXPECT_EQ(state.destroyed_, 1);
}

TEST(Ruvia, worker_delivery_extraction_during_unwind_commits_only_on_success) {
    using namespace ruvia::test::delivery_result_tests;
    using result_type = ruvia::delivery_result<payload, ruvia::post_status, ruvia::post_status::accepted>;
    struct extract_on_unwind final {
        result_type& result_;
        bool& succeeded_;
        bool& failed_;
        ~extract_on_unwind() {
            try {
                const auto value = std::move(result_).take_rejected();
                succeeded_ = value.value_ && *value.value_ == 42;
            } catch (const std::runtime_error&) {
                failed_ = true;
            }
        }
    };
    for (const bool fail_move : {false, true}) {
        SCOPED_TRACE(fail_move);
        payload_state state;
        state.reenter_ = [] {};
        {
            auto result = make_rejected_delivery(payload(state));
            state.throw_on_move_ = fail_move;
            bool succeeded = false;
            bool failed = false;
            try {
                const extract_on_unwind guard{result, succeeded, failed};
                throw std::runtime_error("outer failure");
            } catch (const std::runtime_error&) {
            }
            state.throw_on_move_ = false;
            EXPECT_EQ(succeeded, !fail_move);
            EXPECT_EQ(failed, fail_move);
            if (fail_move) {
                EXPECT_EQ(state.destroyed_, 0);
                ASSERT_NE(result.rejected(), nullptr);
                const auto retry = std::move(result).take_rejected();
                ASSERT_NE(retry.value_, nullptr);
                EXPECT_EQ(*retry.value_, 42);
            }
            EXPECT_EQ(result.rejected(), nullptr);
            EXPECT_EQ(result.status(), ruvia::post_status::stopping);
        }
        EXPECT_EQ(state.destroyed_, 1);
    }
}

TEST(Ruvia, worker_delivery_rejected_access_bypasses_payload_address_operator) {
    struct non_addressable final {
        int value_;
        non_addressable* operator&() = delete;
        const non_addressable* operator&() const = delete;
    };
    auto result = ruvia::test::delivery_result_tests::make_rejected_delivery(non_addressable{17});
    const auto& constant = result;
    ASSERT_NE(result.rejected(), nullptr);
    ASSERT_NE(constant.rejected(), nullptr);
    EXPECT_EQ(constant.rejected(), result.rejected());
    EXPECT_EQ(result.rejected()->value_, 17);
    EXPECT_EQ(constant.rejected()->value_, 17);
    const auto extracted = std::move(result).take_rejected();
    EXPECT_EQ(extracted.value_, 17);
    EXPECT_EQ(result.rejected(), nullptr);
    EXPECT_EQ(constant.rejected(), nullptr);
}

namespace ruvia::test::worker_wait_lease_tests {

ruvia::task<void> exercise_lease_and_close(ruvia::pool_lease_scheduler& scheduler, asio::io_context& io_context, bool& success) {
    {
        auto discarded_cold_acquire = scheduler.acquire();
        static_cast<void>(discarded_cold_acquire);
    }
    const auto first = co_await scheduler.acquire();
    if (!first.has_value()) {
        co_return;
    }
    const auto index = first.value();
    scheduler.release(index);

    const auto reacquired = co_await scheduler.acquire();
    if (!reacquired.has_value() || reacquired.value() != index) {
        co_return;
    }

    bool handoff_released = false;
    asio::post(io_context, [&scheduler, &handoff_released, index] {
        scheduler.release(index);
        handoff_released = true;
    });
    const auto handed_off = co_await scheduler.acquire();
    if (!handed_off.has_value() || handed_off.value() != index) {
        co_return;
    }

    asio::post(io_context, [&scheduler] {
        (void)scheduler.close();
    });
    const auto waiting_at_close = co_await scheduler.acquire();
    if (!handoff_released || waiting_at_close.status() != ruvia::wait_status::closed || !scheduler.closed() || scheduler.close()) {
        co_return;
    }
    scheduler.release(index);
    const auto after_close = co_await scheduler.acquire();
    success = after_close.status() == ruvia::wait_status::closed;
    auto moved_acquire = scheduler.acquire();
    auto target_acquire = std::move(moved_acquire);
    static_cast<void>(target_acquire);
    bool moved_from_rejected = false;
    try {
        (void)co_await std::move(moved_acquire);
    } catch (const std::logic_error&) {
        moved_from_rejected = true;
    }
    if (!moved_from_rejected) {
        success = false;
        co_return;
    }
}

ruvia::task<void> exercise_worker_bound_acquire_timeout(ruvia::pool_lease_scheduler& scheduler, bool& success) {
    bool zero_rejected = false;
    bool negative_rejected = false;
    try {
        static_cast<void>(scheduler.acquire({.timeout_ = std::chrono::milliseconds(0)}));
    } catch (const std::invalid_argument&) {
        zero_rejected = true;
    }
    try {
        static_cast<void>(scheduler.acquire({.timeout_ = std::chrono::milliseconds(-5)}));
    } catch (const std::invalid_argument&) {
        negative_rejected = true;
    }
    const auto passed_deadline = co_await scheduler.acquire({.timeout_ = ruvia::operation_timeout(std::chrono::steady_clock::time_point{})});
    const auto result_value = co_await scheduler.acquire({.timeout_ = std::chrono::milliseconds(1)});
    const auto deadline_value = co_await scheduler.acquire({.timeout_ = ruvia::operation_timeout(std::chrono::steady_clock::now() + std::chrono::milliseconds(1))});
    success = zero_rejected && negative_rejected && passed_deadline.status() == ruvia::wait_status::timed_out && result_value.status() == ruvia::wait_status::timed_out && deadline_value.status() == ruvia::wait_status::timed_out;
}

ruvia::task<void> exercise_saturated_acquire_timeout(ruvia::pool_lease_scheduler& scheduler, asio::io_context& io_context, bool& success) {
    asio::post(io_context, [&scheduler] {
        (void)scheduler.close();
    });
    const auto result_value = co_await scheduler.acquire({.timeout_ = std::chrono::milliseconds::max()});
    // A maximum positive timeout is effectively unbounded: its worker timer
    // must not wrap into the past and time out before the close notification.
    success = result_value.status() == ruvia::wait_status::closed;
}

ruvia::task<void> exercise_acquire_cancellation(ruvia::pool_lease_scheduler& scheduler, asio::io_context& io_context, const ruvia::worker_ref&, bool& success) {
    ruvia::stop_source source;
    asio::post(io_context, [&scheduler, &source] {
        source.request_stop();
        (void)scheduler.close();
    });
    const auto result_value = co_await scheduler.acquire({.stop_token_ = source.token()});
    // Cancellation is committed before request_stop() returns. A same-stack
    // close must not replace it with closed while resumption is deferred.
    success = result_value.status() == ruvia::wait_status::cancelled;
}

ruvia::task<void> observe_waiter(ruvia::pool_lease_scheduler& scheduler, std::optional<ruvia::operation_timeout> timeout, ruvia::stop_token token, std::optional<ruvia::wait_status>& status) {
    const auto result = co_await scheduler.acquire({.timeout_ = timeout, .stop_token_ = std::move(token)});
    status = result.status();
    if (result.has_value()) {
        scheduler.release(result.value());
    }
}

ruvia::task<void> expire_then_release(ruvia::pool_lease_scheduler& scheduler, std::size_t slot, ruvia::stop_source& cancellation, std::optional<ruvia::wait_status>& status) {
    const auto result = co_await scheduler.acquire({.timeout_ = std::chrono::milliseconds(1)});
    status = result.status();
    cancellation.request_stop();
    scheduler.release(slot);
}

ruvia::task<void> exercise_timeout_between_cancel_and_release(const ruvia::worker_ref& worker, bool& success) {
    ruvia::pool_lease_scheduler scheduler(1, worker);
    const auto held = co_await scheduler.acquire();
    if (!held.has_value()) {
        co_return;
    }
    ruvia::stop_source cancellation;
    std::optional<ruvia::wait_status> cancelled;
    std::optional<ruvia::wait_status> timed_out;
    std::optional<ruvia::wait_status> leased;
    ruvia::task_group scope(worker);
    scope.spawn(observe_waiter(scheduler, std::nullopt, cancellation.token(), cancelled));
    scope.spawn(expire_then_release(scheduler, held.value(), cancellation, timed_out));
    scope.spawn(observe_waiter(scheduler, std::chrono::seconds(30), {}, leased));
    co_await scope.join();
    success = cancelled == ruvia::wait_status::cancelled && timed_out == ruvia::wait_status::timed_out && leased == ruvia::wait_status::value;
}

[[nodiscard]] ruvia::task<void> acquire_expect_timeout(ruvia::pool_lease_scheduler& scheduler, ruvia::operation_timeout timeout, bool& timed_out) {
    const auto outcome = co_await scheduler.acquire({.timeout_ = timeout});
    timed_out = outcome.status() == ruvia::wait_status::timed_out;
}

ruvia::task<void> exercise_passed_deadline_does_not_steal_same_turn_release(const ruvia::worker_ref& worker_value, bool& success) {
    ruvia::pool_lease_scheduler scheduler(1, worker_value);
    const ruvia::operation_timeout passed(std::chrono::steady_clock::time_point{});
    const ruvia::operation_timeout now(std::chrono::steady_clock::now());
    const auto first = co_await scheduler.acquire({.timeout_ = passed});
    if (!first.has_value()) {
        co_return;
    }
    bool zero_timed_out = false;
    bool negative_timed_out = false;
    ruvia::task_group scope(worker_value);
    scope.spawn(acquire_expect_timeout(scheduler, now, zero_timed_out));
    scope.spawn(acquire_expect_timeout(scheduler, passed, negative_timed_out));
    scheduler.release(first.value());
    co_await scope.join();
    const auto reacquired = co_await scheduler.acquire({.timeout_ = passed});
    if (!reacquired.has_value() || reacquired.value() != first.value()) {
        co_return;
    }
    scheduler.release(reacquired.value());
    success = zero_timed_out && negative_timed_out;
}
ruvia::task<void> exercise_repeated_lifecycle(ruvia::pool_lease_scheduler& scheduler, asio::io_context& io_context, std::optional<ruvia::wait_result<std::size_t>>& retained_result, bool& success) {
    for (std::size_t i = 0; i < 32; ++i) {
        auto discarded_cold_acquire = scheduler.acquire();
        static_cast<void>(discarded_cold_acquire);
    }

    const auto held = co_await scheduler.acquire();
    if (!held.has_value()) {
        co_return;
    }
    for (std::size_t i = 0; i < 32; ++i) {
        scheduler.release(held.value());
        const auto acquired = co_await scheduler.acquire();
        if (!acquired.has_value() || acquired.value() != held.value()) {
            co_return;
        }
        retained_result.emplace(acquired);
    }

    for (std::size_t i = 0; i < 32; ++i) {
        const auto timed_out = co_await scheduler.acquire({.timeout_ = std::chrono::milliseconds(1)});
        if (timed_out.status() != ruvia::wait_status::timed_out) {
            co_return;
        }

        ruvia::stop_source source;
        asio::post(io_context, [&source] {
            source.request_stop();
        });
        const auto cancelled = co_await scheduler.acquire({.stop_token_ = source.token()});
        if (cancelled.status() != ruvia::wait_status::cancelled) {
            co_return;
        }
    }

    scheduler.release(held.value());
    success = retained_result.has_value() && retained_result->has_value() && retained_result->value() == held.value();
}

ruvia::task<void> observe_timed_out_acquire(ruvia::pool_lease_acquire_operation pending, bool& timed_out) {
    const auto result_value = co_await std::move(pending);
    timed_out = result_value.status() == ruvia::wait_status::timed_out;
}

bool test_scheduler_owns_timeout_for_lazy_acquires() {
    bool success = true;
    for (const bool with_stop_token : {false, true}) {
        asio::io_context context;
        auto attachment = ruvia::event_loop_attachment(context, {.queue_capacity_ = 8});
        {
            const auto worker_loop_4 = attachment.loop();
            ruvia::pool_lease_scheduler scheduler(1, worker_loop_4.worker());
            const auto held = scheduler.try_acquire();
            std::optional<ruvia::pool_lease_acquire_operation> pending;
            {
                std::optional<ruvia::timeout_duration> timeout = std::chrono::milliseconds(1);
                ruvia::stop_source unused_stop;
                if (with_stop_token) {
                    pending.emplace(scheduler.acquire({.timeout_ = timeout, .stop_token_ = unused_stop.token()}));
                } else {
                    pending.emplace(scheduler.acquire({.timeout_ = timeout}));
                }
                timeout.reset();
            }
            bool timed_out = false;
            auto prepared = std::move(*pending);
            pending.reset();
            ruvia::test::run_worker_tasks(attachment, observe_timed_out_acquire(std::move(prepared), timed_out));
            success = success && held.has_value() && timed_out;
            (void)scheduler.close();
            if (held.has_value()) {
                scheduler.release(*held);
            }
        }
    }
    return success;
}

ruvia::task<void> observe_worker_acquire(ruvia::pool_lease_acquire_operation pending, const ruvia::worker_ref& worker_value, ruvia::stop_source& source, bool& cancelled) {
    static_cast<void>(worker_value.post([&source] {
        source.request_stop();
    }));
    const auto result_value = co_await std::move(pending);
    cancelled = result_value.status() == ruvia::wait_status::cancelled;
}

bool test_scheduler_retains_worker_binding_for_lazy_acquires() {
    asio::io_context context;
    auto attachment = ruvia::event_loop_attachment(context, {.queue_capacity_ = 8});
    const auto loop_for_worker_value = attachment.loop();
    const auto worker_value = loop_for_worker_value.worker();
    bool success = true;
    {
        std::optional<ruvia::pool_lease_scheduler> scheduler;
        std::optional<ruvia::pool_lease_acquire_operation> pending;
        std::optional<std::size_t> held;
        ruvia::stop_source source;
        {
            auto temporary_worker = worker_value;
            scheduler.emplace(1, temporary_worker);
            held = scheduler->try_acquire();
            pending.emplace(scheduler->acquire({.stop_token_ = source.token()}));
        }
        // An unstarted operation releases its reservation before its scheduler.
        // The scheduler needs a live worker, so this runs before the loop retires.
        {
            ruvia::pool_lease_scheduler temporary_scheduler(1, worker_value);
            ruvia::stop_source discarded_stop;
            auto discarded = temporary_scheduler.acquire({.stop_token_ = discarded_stop.token()});
            static_cast<void>(discarded);
        }
        bool cancelled = false;
        auto prepared = std::move(*pending);
        pending.reset();
        ruvia::test::run_worker_tasks(attachment, observe_worker_acquire(std::move(prepared), worker_value, source, cancelled));
        if (held.has_value()) {
            scheduler->release(*held);
        }
        success = success && held.has_value() && cancelled;
    }
    return success;
}

ruvia::task<void> exercise_repeated_test(asio::io_context& io_context, const ruvia::worker_ref& worker_value, bool& success) {
    std::optional<ruvia::wait_result<std::size_t>> retained_result;
    {
        ruvia::pool_lease_scheduler scheduler(1, worker_value);
        co_await exercise_repeated_lifecycle(scheduler, io_context, retained_result, success);
    }
}

}  // namespace ruvia::test::worker_wait_lease_tests

namespace ruvia::test::lease_handoff {

using worker_wait_lease_tests::observe_waiter;

struct handoff_state final {
    std::size_t depth_{};
    std::size_t peak_{};
    std::size_t completed_{};
    bool ordered_{true};
};

task<void> release_immediately(pool_lease_scheduler& scheduler, handoff_state& state, std::size_t index) {
    const auto result = co_await scheduler.acquire();
    if (!result.has_value()) {
        state.ordered_ = false;
        co_return;
    }
    state.ordered_ = state.ordered_ && state.completed_ == index;
    ++state.completed_;
    ++state.depth_;
    state.peak_ = (std::max)(state.peak_, state.depth_);
    scheduler.release(result.value());
    --state.depth_;
}

task<void> exercise_long_chain(const worker_ref& worker, bool& success) {
    constexpr std::size_t waiter_count = 512;
    pool_lease_scheduler scheduler(1, worker);
    task_group scope(worker);
    handoff_state state;
    const auto held = co_await scheduler.acquire();
    for (std::size_t index = 0; index != waiter_count; ++index) {
        scope.spawn(release_immediately(scheduler, state, index));
    }
    scheduler.release(held.value());
    co_await scope.join();
    success = state.peak_ == 1 && state.depth_ == 0 && state.completed_ == waiter_count && state.ordered_;
}

task<void> exercise_release_at_wait_deadline(const worker_ref& worker) {
    pool_lease_scheduler scheduler(1, worker);
    const auto held = scheduler.try_acquire().value();
    std::optional<wait_status> expired;
    std::optional<wait_status> handed_off;
    worker_timer_registration release_timer;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
    auto pending = scheduler.acquire({.timeout_ = operation_timeout(deadline)});
    EXPECT_FALSE(pending.await_ready());
    // Register the release first so it runs at the shared deadline while the
    // expiring acquire's timer callback still has not run.
    EXPECT_TRUE(release_timer.schedule(worker, deadline, [&pending, &expired, &handed_off, &scheduler, held](worker_timer_status status) noexcept {
        EXPECT_EQ(status, worker_timer_status::expired);
        EXPECT_FALSE(pending.await_suspend(std::noop_coroutine()));
        EXPECT_EQ(pending.await_resume().status(), wait_status::timed_out);
        EXPECT_FALSE(expired.has_value());
        scheduler.release(held);
        EXPECT_FALSE(expired.has_value());
        EXPECT_FALSE(handed_off.has_value());
        EXPECT_FALSE(scheduler.try_acquire().has_value());
    }));
    task_group scope(worker);
    scope.spawn(observe_waiter(scheduler, operation_timeout(deadline), {}, expired));
    scope.spawn(observe_waiter(scheduler, std::chrono::seconds(2), {}, handed_off));
    EXPECT_FALSE(expired.has_value());
    EXPECT_FALSE(handed_off.has_value());
    co_await scope.join();

    EXPECT_EQ(expired, wait_status::timed_out);
    EXPECT_EQ(handed_off, wait_status::value);
    const auto free_slot = scheduler.try_acquire();
    EXPECT_EQ(free_slot, held);
    if (free_slot) {
        scheduler.release(*free_slot);
    }
}

task<void> exercise_committed_handoff(const worker_ref& worker, bool& success) {
    pool_lease_scheduler scheduler(1, worker);
    task_group scope(worker);
    stop_source cancellation;
    std::optional<wait_status> handed_off;
    std::optional<wait_status> closed;
    const auto held = co_await scheduler.acquire();
    scope.spawn(observe_waiter(scheduler, std::chrono::seconds(30), cancellation.token(), handed_off));
    scope.spawn(observe_waiter(scheduler, std::nullopt, {}, closed));
    scheduler.release(held.value());
    const bool handoff_deferred = !handed_off.has_value();
    cancellation.request_stop();
    (void)scheduler.close();
    co_await scope.join();
    success = handoff_deferred && handed_off == wait_status::value && closed == wait_status::closed;
}

task<void> record_handoff(pool_lease_scheduler& scheduler, stop_token token, std::optional<wait_result<std::size_t>>& result, int* departures = nullptr) {
    auto acquire = scheduler.acquire({.stop_token_ = std::move(token)});
    if (departures != nullptr) {
        acquire.set_on_leave([](void* context) noexcept {
            ++*static_cast<int*>(context);
        }, departures);
    }
    result.emplace(co_await acquire);
}

task<void> exercise_handoff_after_cancelling_queue_ends(const worker_ref& worker) {
    pool_lease_scheduler scheduler(1, worker);
    const auto held = scheduler.try_acquire().value();
    stop_source cancel_ends;
    stop_source first_stop;
    stop_source next_stop;
    std::optional<wait_result<std::size_t>> head;
    std::optional<wait_result<std::size_t>> first;
    std::optional<wait_result<std::size_t>> tail;
    std::optional<wait_result<std::size_t>> next;
    int departures = 0;
    task_group queued(worker);
    task_group appended(worker);
    queued.spawn(record_handoff(scheduler, cancel_ends.token(), head, &departures));
    queued.spawn(record_handoff(scheduler, first_stop.token(), first));
    queued.spawn(record_handoff(scheduler, cancel_ends.token(), tail, &departures));

    cancel_ends.request_stop();
    EXPECT_EQ(departures, 2);
    EXPECT_FALSE(head.has_value());
    EXPECT_FALSE(tail.has_value());
    // Append before either cancelled waiter resumes; neither may still block admission.
    appended.spawn(record_handoff(scheduler, next_stop.token(), next));
    scheduler.release(held);
    EXPECT_FALSE(first.has_value());
    EXPECT_FALSE(scheduler.try_acquire().has_value());
    first_stop.request_stop();
    co_await queued.join();

    EXPECT_EQ(head->status(), wait_status::cancelled);
    EXPECT_EQ(tail->status(), wait_status::cancelled);
    EXPECT_FALSE(next.has_value());
    EXPECT_EQ(first->status(), wait_status::value);
    if (first->has_value()) {
        EXPECT_EQ(first->value(), held);
        scheduler.release(first->value());
    }
    next_stop.request_stop();
    co_await appended.join();

    EXPECT_EQ(next->status(), wait_status::value);
    if (next->has_value()) {
        EXPECT_EQ(next->value(), held);
        scheduler.release(next->value());
    }
    const auto reused = scheduler.try_acquire();
    EXPECT_EQ(reused, held);
    if (reused) {
        scheduler.release(*reused);
    }
}

task<void> exercise_pre_suspend_changes(const worker_ref& worker) {
    pool_lease_scheduler scheduler(1, worker);
    int departures = 0;
    for (const auto expected : {wait_status::value, wait_status::cancelled, wait_status::closed}) {
        const auto held = scheduler.try_acquire().value();
        stop_source cancellation;
        auto pending = scheduler.acquire({.stop_token_ = cancellation.token()});
        pending.set_on_leave([](void* count) noexcept {
            ++*static_cast<int*>(count);
        }, &departures);
        EXPECT_FALSE(pending.await_ready());
        if (expected == wait_status::closed) {
            EXPECT_TRUE(scheduler.close());
        }
        if (expected != wait_status::value) {
            cancellation.request_stop();
        }
        scheduler.release(held);

        EXPECT_FALSE(pending.await_suspend(std::noop_coroutine()));
        const auto result = pending.await_resume();
        EXPECT_EQ(result.status(), expected);
        if (result.has_value()) {
            EXPECT_EQ(result.value(), held);
            scheduler.release(result.value());
        }
        EXPECT_EQ(departures, 0);
    }
    co_return;
}

task<void> exercise_remote_cancellation(const worker_ref& worker) {
    pool_lease_scheduler scheduler(1, worker);
    const auto held = scheduler.try_acquire().value();
    stop_source remote;
    std::optional<wait_result<std::size_t>> head;
    std::optional<wait_result<std::size_t>> next;
    std::optional<wait_result<std::size_t>> tail;
    int departures = 0;
    task_group scope(worker);
    scope.spawn(record_handoff(scheduler, remote.token(), head, &departures));
    scope.spawn(record_handoff(scheduler, {}, next));
    scope.spawn(record_handoff(scheduler, remote.token(), tail, &departures));
    std::jthread requester([&remote] {
        remote.request_stop();
    });
    requester.join();
    EXPECT_EQ(departures, 0);

    // The release observes the head's stop before its posted id arrives.
    // Only the tail still needs the remote notification.
    scheduler.release(held);
    EXPECT_EQ(departures, 1);
    co_await scope.join();
    EXPECT_EQ(departures, 2);
    EXPECT_EQ(head->status(), wait_status::cancelled);
    EXPECT_EQ(tail->status(), wait_status::cancelled);
    EXPECT_EQ(next->status(), wait_status::value);
    if (next->has_value()) {
        EXPECT_EQ(next->value(), held);
        scheduler.release(next->value());
    }
}

task<void> cancel_peer_on_leave(pool_lease_scheduler& scheduler, stop_source& peer, std::optional<wait_status>& status) {
    auto acquire = scheduler.acquire();
    acquire.set_on_leave<&stop_source::request_stop>(peer);
    status = (co_await acquire).status();
}

task<void> exercise_close_with_outstanding_lease(const worker_ref& worker) {
    pool_lease_scheduler scheduler(1, worker);
    const auto held = scheduler.try_acquire();
    EXPECT_TRUE(held.has_value());
    if (!held) {
        co_return;
    }

    stop_source cancellation;
    std::optional<wait_status> first;
    std::optional<wait_status> second;
    task_group scope(worker);
    scope.spawn(cancel_peer_on_leave(scheduler, cancellation, first));
    scope.spawn(observe_waiter(scheduler, std::nullopt, cancellation.token(), second));
    EXPECT_FALSE(first.has_value());
    EXPECT_FALSE(second.has_value());

    EXPECT_TRUE(scheduler.close());
    EXPECT_TRUE(cancellation.stop_requested());
    scheduler.release(*held);
    EXPECT_TRUE(scheduler.closed());
    EXPECT_FALSE(scheduler.try_acquire().has_value());
    const auto late = co_await scheduler.acquire({.timeout_ = operation_timeout(std::chrono::steady_clock::time_point::min()), .stop_token_ = cancellation.token()});
    EXPECT_EQ(late.status(), wait_status::closed);
    // Closing and returning the held slot must not resume old waiters inline.
    EXPECT_FALSE(first.has_value());
    EXPECT_FALSE(second.has_value());
    co_await scope.join();
    EXPECT_EQ(first, wait_status::closed);
    EXPECT_EQ(second, wait_status::closed);
}

}  // namespace ruvia::test::lease_handoff

namespace ruvia::test::worker_wait_lease_tests {

// Like channel and one_shot waits, a worker that stops completes queued and
// saturated acquires as worker_stopping, while a free slot is still leased.
ruvia::task<void> record_acquire_status(ruvia::pool_lease_scheduler& scheduler, ruvia::operation_options options, ruvia::wait_status& status) {
    status = (co_await scheduler.acquire(std::move(options))).status();
}

ruvia::task<void> exercise_acquire_observes_worker_stop(ruvia::event_loop_attachment& attachment, const ruvia::worker_ref& worker_value, bool& success) {
    ruvia::pool_lease_scheduler scheduler(1, worker_value);
    const auto held = co_await scheduler.acquire();
    if (!held.has_value()) {
        co_return;
    }
    std::optional<ruvia::wait_status> queued;
    auto timed = ruvia::wait_status::value;
    ruvia::stop_source cancellation;
    ruvia::task_group scope(worker_value);
    scope.spawn(lease_handoff::cancel_peer_on_leave(scheduler, cancellation, queued));
    scope.spawn(record_acquire_status(scheduler, {.timeout_ = std::chrono::seconds(30), .stop_token_ = cancellation.token()}, timed));
    auto pending = scheduler.acquire();
    EXPECT_FALSE(pending.await_ready());
    static_cast<void>(worker_value.post([&attachment] {
        attachment.request_stop();
    }));
    co_await scope.join();
    EXPECT_TRUE(cancellation.stop_requested());
    EXPECT_FALSE(pending.await_suspend(std::noop_coroutine()));
    EXPECT_EQ(pending.await_resume().status(), ruvia::wait_status::worker_stopping);
    const auto saturated = co_await scheduler.acquire({.timeout_ = std::chrono::seconds(30)});
    scheduler.release(held.value());
    const auto free_slot = co_await scheduler.acquire();
    success = queued == ruvia::wait_status::worker_stopping && timed == ruvia::wait_status::worker_stopping && saturated.status() == ruvia::wait_status::worker_stopping && free_slot.has_value();
    if (free_slot.has_value()) {
        scheduler.release(free_slot.value());
    }
}

}  // namespace ruvia::test::worker_wait_lease_tests

TEST(Ruvia, pool_lease_scheduler_lifecycle) {
    using namespace ruvia::test::worker_wait_lease_tests;
    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8});
    const auto loop_for_worker_value = attachment.loop();
    const auto worker_value = loop_for_worker_value.worker();
    ruvia::pool_lease_scheduler lease_scheduler(1, worker_value);
    ruvia::pool_lease_scheduler saturated_timeout_scheduler(1, worker_value);
    ruvia::pool_lease_scheduler worker_timeout_scheduler(1, worker_value);
    ruvia::pool_lease_scheduler cancellation_scheduler(1, worker_value);
    const auto held_saturated = saturated_timeout_scheduler.try_acquire();
    const auto held_worker_timeout = worker_timeout_scheduler.try_acquire();
    const auto held_cancel = cancellation_scheduler.try_acquire();
    ASSERT_TRUE(held_saturated.has_value());
    ASSERT_TRUE(held_worker_timeout.has_value());
    ASSERT_TRUE(held_cancel.has_value());
    bool lease_success = false;
    bool worker_timeout_success = false;
    bool nonpositive_timeout_success = false;
    bool saturated_timeout_success = false;
    bool cancellation_success = false;
    bool repeated_lifecycle_success = false;
    bool mixed_waiters_success = false;
    bool handoff_chain_success = false;
    bool committed_handoff_success = false;
    ruvia::test::run_worker_tasks(attachment, ruvia::test::lease_handoff::exercise_long_chain(worker_value, handoff_chain_success), ruvia::test::lease_handoff::exercise_committed_handoff(worker_value, committed_handoff_success), exercise_lease_and_close(lease_scheduler, io_context, lease_success), exercise_worker_bound_acquire_timeout(worker_timeout_scheduler, worker_timeout_success), exercise_passed_deadline_does_not_steal_same_turn_release(worker_value, nonpositive_timeout_success), exercise_saturated_acquire_timeout(saturated_timeout_scheduler, io_context, saturated_timeout_success), exercise_timeout_between_cancel_and_release(worker_value, mixed_waiters_success), exercise_acquire_cancellation(cancellation_scheduler, io_context, worker_value, cancellation_success), exercise_repeated_test(io_context, worker_value, repeated_lifecycle_success));
    saturated_timeout_scheduler.release(*held_saturated);
    worker_timeout_scheduler.release(*held_worker_timeout);
    cancellation_scheduler.release(*held_cancel);
    EXPECT_TRUE(lease_success);
    EXPECT_TRUE(worker_timeout_success);
    EXPECT_TRUE(nonpositive_timeout_success);
    EXPECT_TRUE(saturated_timeout_success);
    EXPECT_TRUE(cancellation_success);
    EXPECT_TRUE(repeated_lifecycle_success);
    EXPECT_TRUE(mixed_waiters_success);
    EXPECT_TRUE(handoff_chain_success);
    EXPECT_TRUE(committed_handoff_success);
}

TEST(Ruvia, pool_lease_close_rejects_acquires_after_outstanding_lease_returns) {
    asio::io_context io_context;
    ruvia::event_loop_attachment attachment(io_context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    ruvia::test::run_worker_tasks(attachment, ruvia::test::lease_handoff::exercise_close_with_outstanding_lease(loop.worker()));
}

TEST(Ruvia, scheduler_owns_timeout_for_lazy_acquires) {
    using namespace ruvia::test::worker_wait_lease_tests;
    EXPECT_TRUE(test_scheduler_owns_timeout_for_lazy_acquires());
}

TEST(Ruvia, scheduler_retains_worker_binding_for_lazy_acquires) {
    using namespace ruvia::test::worker_wait_lease_tests;
    EXPECT_TRUE(test_scheduler_retains_worker_binding_for_lazy_acquires());
}

TEST(Ruvia, pool_lease_rechecks_admission_before_suspending) {
    asio::io_context io_context;
    ruvia::event_loop_attachment attachment(io_context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    ruvia::test::run_worker_tasks(attachment, ruvia::test::lease_handoff::exercise_pre_suspend_changes(loop.worker()));
}

TEST(Ruvia, pool_lease_remote_stop_only_completes_still_queued_waiters) {
    asio::io_context io_context;
    ruvia::event_loop_attachment attachment(io_context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    ruvia::test::run_worker_tasks(attachment, ruvia::test::lease_handoff::exercise_remote_cancellation(loop.worker()));
}

TEST(Ruvia, pool_lease_handoff_drains_after_cancelling_queue_ends) {
    asio::io_context io_context;
    ruvia::event_loop_attachment attachment(io_context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    ruvia::test::run_worker_tasks(attachment, ruvia::test::lease_handoff::exercise_handoff_after_cancelling_queue_ends(loop.worker()));
}

TEST(Ruvia, pool_lease_release_skips_expired_head_before_timer_dispatch) {
    asio::io_context io_context;
    ruvia::event_loop_attachment attachment(io_context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    ruvia::test::run_worker_tasks(attachment, ruvia::test::lease_handoff::exercise_release_at_wait_deadline(loop.worker()));
}

TEST(Ruvia, pool_lease_acquire_completes_with_worker_stopping) {
    using namespace ruvia::test::worker_wait_lease_tests;
    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8});
    const auto loop_for_worker_value = attachment.loop();
    const auto worker_value = loop_for_worker_value.worker();
    bool success = false;
    ruvia::test::run_worker_tasks(attachment, exercise_acquire_observes_worker_stop(attachment, worker_value, success));
    EXPECT_TRUE(success);
}

TEST(Ruvia, pool_lease_scheduler_try_acquire) {
    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    const auto worker = loop.worker();
    bool ok = false;
    asio::post(io_context, [&] {
        ruvia::pool_lease_scheduler scheduler(2, worker);
        const auto first = scheduler.try_acquire();
        const auto second = scheduler.try_acquire();
        const auto saturated = scheduler.try_acquire();
        bool valid = first.has_value() && second.has_value() && *first != *second && !saturated.has_value();
        if (first.has_value()) {
            scheduler.release(*first);
        }
        const auto reacquired = scheduler.try_acquire();
        valid = valid && reacquired.has_value() && first.has_value() && *reacquired == *first;
        if (reacquired.has_value()) {
            scheduler.release(*reacquired);
        }
        if (second.has_value()) {
            scheduler.release(*second);
        }
        valid = valid && scheduler.close() && !scheduler.try_acquire().has_value();
        ok = valid;
        attachment.request_stop();
    });
    attachment.run();
    EXPECT_TRUE(ok);
}

TEST(Ruvia, pool_lease_acquire_awaiter_releases_slot_when_destroyed_before_resume) {
    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    const auto worker = loop.worker();
    bool released = false;
    asio::post(io_context, [&] {
        ruvia::pool_lease_scheduler pool(1, worker);
        {
            auto op = pool.acquire();
            EXPECT_TRUE(op.await_ready());
        }
        const auto slot = pool.try_acquire();
        released = slot.has_value();
        if (slot.has_value()) {
            pool.release(*slot);
        }
        attachment.request_stop();
    });
    attachment.run();
    EXPECT_TRUE(released);
}

TEST(Ruvia, pool_lease_scheduler_rejects_zero_capacity) {
    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    const auto worker = loop.worker();
    EXPECT_THROW((void)ruvia::pool_lease_scheduler(0, worker), std::invalid_argument);
    attachment.request_stop();
    attachment.run();
}

TEST(Ruvia, pool_lease_handoff_skips_cancelled_head) {
    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    const auto worker = loop.worker();
    bool verified = false;
    const auto exercise = [&]() -> ruvia::task<void> {
        ruvia::pool_lease_scheduler scheduler(1, worker);
        const auto held = co_await scheduler.acquire();
        if (!held.has_value()) {
            co_return;
        }
        ruvia::stop_source cancel_head;
        std::optional<ruvia::wait_status> head_status;
        std::optional<ruvia::wait_status> second_status;
        ruvia::task_group scope(worker);
        auto cancel_waiter = [](auto& sched, ruvia::stop_token tok, std::optional<ruvia::wait_status>& out) -> ruvia::task<void> {
            const auto result = co_await sched.acquire({.stop_token_ = std::move(tok)});
            out = result.status();
            if (result.has_value()) {
                sched.release(result.value());
            }
        };
        auto second_waiter = [](auto& sched, std::optional<ruvia::wait_status>& out) -> ruvia::task<void> {
            const auto result = co_await sched.acquire();
            out = result.status();
            if (result.has_value()) {
                sched.release(result.value());
            }
        };
        scope.spawn(cancel_waiter(scheduler, cancel_head.token(), head_status));
        scope.spawn(second_waiter(scheduler, second_status));
        cancel_head.request_stop();
        scheduler.release(held.value());
        co_await scope.join();
        verified = head_status == ruvia::wait_status::cancelled && second_status == ruvia::wait_status::value;
    };
    ruvia::test::run_worker_tasks(attachment, exercise());
    EXPECT_TRUE(verified);
}

TEST(Ruvia, intrusive_waiter_fifo_suspend_race_and_typed_on_leave) {
    static_assert(!std::is_copy_constructible_v<ruvia::intrusive_waiter_fifo<ruvia::pool_lease_acquire_operation>>);
    static_assert(!std::is_move_constructible_v<ruvia::intrusive_waiter_fifo<ruvia::pool_lease_acquire_operation>>);
    static_assert(ruvia::suspend_race_value<void>);
    static_assert(ruvia::suspend_race_value<int>);
    static_assert(!ruvia::suspend_race_value<const int>);

    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    const auto worker = loop.worker();

    int left_count = 0;
    struct leave_probe final {
        int* count_{};
        void on_leave() noexcept {
            ++*count_;
        }
    };

    const auto exercise = [&]() -> ruvia::task<void> {
        ruvia::pool_lease_scheduler scheduler(1, worker);
        EXPECT_EQ(scheduler.worker().id(), worker.id());
        const auto held = scheduler.try_acquire();
        EXPECT_TRUE(held.has_value());
        ruvia::stop_source cancel;
        leave_probe probe{&left_count};
        auto op = scheduler.acquire({.stop_token_ = cancel.token()});
        op.set_on_leave<&leave_probe::on_leave>(probe);
        ruvia::task_group cancel_scope(worker);
        cancel_scope.spawn([](ruvia::pool_lease_acquire_operation acquire_op) -> ruvia::task<void> {
            const auto outcome = co_await std::move(acquire_op);
            EXPECT_EQ(outcome.status(), ruvia::wait_status::cancelled);
        }(std::move(op)));
        cancel.request_stop();
        co_await cancel_scope.join();
        scheduler.release(*held);
    };
    ruvia::test::run_worker_tasks(attachment, exercise());
    EXPECT_EQ(left_count, 1);
}

TEST(Ruvia, slot_pool_notifies_const_leave_target_on_successful_handoff) {
    using namespace ruvia::test::worker_wait_tests;
    using pool_type = ruvia::slot_pool<lease_test_policy>;
    using acquire_type = pool_type::acquire_awaiter;
    static_assert(!binds_leave_callback<acquire_type, &leave_probe::notify, const leave_probe>);
    static_assert(!binds_leave_callback<acquire_type, &leave_probe::mutate, const leave_probe&>);
    static_assert(!binds_leave_callback<ruvia::pool_lease_acquire_operation, &leave_probe::notify, const leave_probe>);
    static_assert(!binds_leave_callback<ruvia::pool_lease_acquire_operation, &leave_probe::mutate, const leave_probe&>);

    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    const auto worker = loop.worker();
    int left_count = 0;
    std::optional<std::size_t> delivered_slot;
    const auto exercise = [&worker, &left_count, &delivered_slot]() -> ruvia::task<void> {
        lease_test_policy::owner_type owner;
        pool_type pool(owner, 1, worker);
        const auto held = pool.try_acquire();
        if (!held) {
            ADD_FAILURE() << "fresh pool had no slot to hold";
            co_return;
        }
        const leave_probe probe{left_count};
        auto acquire = pool.acquire({}, std::nullopt, {});
        acquire.set_on_leave<&leave_probe::notify>(probe);
        ruvia::task_group scope(worker);
        scope.spawn([](acquire_type operation, pool_type& awaiting_pool, std::optional<std::size_t>& slot) -> ruvia::task<void> {
            slot = co_await std::move(operation);
            awaiting_pool.release(*slot);
        }(std::move(acquire), pool, delivered_slot));
        EXPECT_EQ(left_count, 0);
        pool.release(*held);
        EXPECT_EQ(left_count, 1);
        co_await scope.join();
        EXPECT_EQ(delivered_slot, held);
    };
    ruvia::test::run_worker_tasks(attachment, exercise());
    EXPECT_EQ(left_count, 1);
}
