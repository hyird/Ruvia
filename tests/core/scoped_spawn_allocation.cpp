#include <chrono>
#include <coroutine>
#include <cstddef>
#include <initializer_list>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#include <asio/io_context.hpp>
#include <gtest/gtest.h>

#include "ruvia/asio_bridge.h"
#include "ruvia/capability_scope.h"
#include "ruvia/channel.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/function_ref.h"
#include "ruvia/one_shot.h"
#include "ruvia/operation_options.h"
#include "ruvia/pool_lease.h"
#include "ruvia/stop_token.h"
#include "ruvia/task_group.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_timer.h"
#include "worker_task_fixture.h"

namespace {
thread_local std::size_t new_allocation_count{};
thread_local std::size_t aligned_allocation_count{};
thread_local bool fail_allocation{};
thread_local ruvia::function_ref<void()> before_allocation;

void run_before_allocation() {
    if (const auto callback = std::exchange(before_allocation, nullptr)) {
        callback();
    }
}
}  // namespace

// Interpose only this executable's allocations, retaining Core's allocator.
extern "C" void* __real__Znwm(std::size_t);
extern "C" void* __wrap__Znwm(std::size_t bytes) {
    ++new_allocation_count;
    const bool fail = std::exchange(fail_allocation, false);
    run_before_allocation();
    if (fail) {
        throw std::bad_alloc();
    }
    return __real__Znwm(bytes);
}

extern "C" void* __real_aligned_alloc(std::size_t alignment, std::size_t bytes) noexcept;
extern "C" void* __wrap_aligned_alloc(std::size_t alignment, std::size_t bytes) noexcept {
    ++aligned_allocation_count;
    // An armed failure still targets the next scalar operator new.
    if (!fail_allocation) {
        run_before_allocation();
    }
    return __real_aligned_alloc(alignment, bytes);
}

namespace ruvia::test::scoped_spawn_allocation_tests {

task<void> count_run(std::shared_ptr<int> lifetime, int& runs) {
    static_cast<void>(lifetime);
    ++runs;
    co_return;
}

task<void> verify_zero_alloc_spawn_and_stop_source(const worker_ref& worker) {
    task_group children(worker);
    capability_scope operations(worker);
    int runs = 0;
    auto lifetime = std::make_shared<int>(0);

    // Attaching and then closing the capability_scope before spawn rolls back safely.
    auto operation = operations.attach(count_run(lifetime, runs));
    operations.close();
    bool expired = false;
    try {
        children.spawn(std::move(operation));
    } catch (const std::logic_error&) {
        expired = true;
    }
    EXPECT_TRUE(expired);
    EXPECT_TRUE(children.empty());
    EXPECT_EQ(runs, 0);
    EXPECT_EQ(lifetime.use_count(), 1);

    // task_group::spawn() must perform zero ::operator new allocations.
    auto direct_child = count_run(lifetime, runs);
    new_allocation_count = 0;
    fail_allocation = true;
    children.spawn(std::move(direct_child));
    const std::size_t spawn_allocations = new_allocation_count;
    fail_allocation = false;
    EXPECT_EQ(spawn_allocations, 0U);

    co_await children.join();
    EXPECT_TRUE(children.empty());
    EXPECT_EQ(runs, 1);
    EXPECT_EQ(lifetime.use_count(), 1);

    // stop_source without token() performs zero ::operator new allocations.
    bool first_stop = false;
    bool requested = false;
    bool second_stop = true;
    new_allocation_count = 0;
    fail_allocation = true;
    {
        stop_source local_stop;
        first_stop = local_stop.request_stop();
        requested = local_stop.stop_requested();
        second_stop = local_stop.request_stop();
    }
    fail_allocation = false;
    EXPECT_EQ(new_allocation_count, 0U);
    EXPECT_TRUE(first_stop);
    EXPECT_TRUE(requested);
    EXPECT_FALSE(second_stop);
}

template <typename operation_type>
struct fail_deadline_arm final {
    operation_type& operation_;
    stop_source& fallback_stop_;
    function_ref<void()> publish_;

    [[nodiscard]] bool await_ready() {
        const bool ready = operation_.await_ready();
        EXPECT_FALSE(ready);
        return ready;
    }

    [[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation) {
        struct clear_injection final {
            ~clear_injection() {
                fail_allocation = false;
                before_allocation = nullptr;
            }
        } clear;
        before_allocation = publish_;
        fail_allocation = true;
        const bool suspended = operation_.await_suspend(continuation);
        if (std::exchange(fail_allocation, false)) {
            ADD_FAILURE() << "arming the deadline did not reach the injected allocation failure";
            fallback_stop_.request_stop();
        }
        return suspended;
    }

    decltype(auto) await_resume() {
        return operation_.await_resume();
    }
};

template <typename operation_type>
task<std::optional<decltype(std::declval<operation_type&>().await_resume())>> try_failing_deadline_arm(
    operation_type& operation, stop_source& fallback_stop, function_ref<void()> publish) {
    try {
        co_return co_await fail_deadline_arm{operation, fallback_stop, publish};
    } catch (const std::bad_alloc&) {
        co_return std::nullopt;
    }
}

constexpr auto pending_deadline = (std::chrono::steady_clock::time_point::max)();

[[nodiscard]] operation_options with_failure_fallback(const stop_source& fallback_stop) {
    return {.timeout_ = operation_timeout(pending_deadline), .stop_token_ = fallback_stop.token()};
}

void expect_value(const wait_result<int>& result, int value) {
    EXPECT_EQ(result.status(), wait_status::value);
    if (result.has_value()) {
        EXPECT_EQ(result.value(), value);
    }
}

task<void> verify_one_shot_failed_deadline_arm(const worker_ref& worker) {
    for (const bool committed : {false, true}) {
        auto [completion, receiver] = make_one_shot<int>(worker);
        stop_source fallback_stop;
        auto wait = receiver.wait(with_failure_fallback(fallback_stop));
        const auto publish = [&completion] {
            EXPECT_TRUE(completion.send(41).accepted());
        };
        const auto result = co_await try_failing_deadline_arm(wait, fallback_stop, committed ? function_ref<void()>(publish) : nullptr);
        EXPECT_EQ(result.has_value(), committed);
        if (result) {
            expect_value(*result, 41);
        }
        if (!committed) {
            // Keep the failed operation alive: the next wait, not that
            // detached operation, must get the later publication.
            publish();
            fallback_stop.request_stop();
            expect_value(co_await receiver.wait({.stop_token_ = fallback_stop.token()}), 41);
        }
    }
}

task<void> verify_channel_receive_failed_deadline_arm(const worker_ref& worker) {
    for (const bool committed : {false, true}) {
        auto [sender, receiver] = make_channel<int>(worker, {.capacity_ = 1});
        stop_source fallback_stop;
        auto wait = receiver.receive(with_failure_fallback(fallback_stop));
        const auto publish = [&sender] {
            EXPECT_TRUE(sender.send(42).accepted());
        };
        const auto result = co_await try_failing_deadline_arm(wait, fallback_stop, committed ? function_ref<void()>(publish) : nullptr);
        EXPECT_EQ(result.has_value(), committed);
        if (result) {
            expect_value(*result, 42);
        }
        if (!committed) {
            publish();
            fallback_stop.request_stop();
            expect_value(co_await receiver.receive({.stop_token_ = fallback_stop.token()}), 42);
        }
    }
}

task<void> verify_channel_send_failed_deadline_arm(const worker_ref& worker) {
    for (const bool committed : {false, true}) {
        auto [sender, receiver] = make_channel<int>(worker, {.capacity_ = 1});
        EXPECT_TRUE(sender.send(43).accepted());
        stop_source fallback_stop;
        auto wait = sender.send_wait(44, with_failure_fallback(fallback_stop));
        const auto release_capacity = [&receiver] {
            auto receive = receiver.receive();
            const bool ready = receive.await_ready();
            EXPECT_TRUE(ready);
            if (ready) {
                expect_value(receive.await_resume(), 43);
            }
        };
        const auto result = co_await try_failing_deadline_arm(wait, fallback_stop, committed ? function_ref<void()>(release_capacity) : nullptr);
        EXPECT_EQ(result.has_value(), committed);
        if (result) {
            EXPECT_EQ(result->status(), channel_send_status::sent);
        }
        if (!committed) {
            release_capacity();
            EXPECT_TRUE(sender.send(45).accepted());
        }
        fallback_stop.request_stop();
        expect_value(co_await receiver.receive({.stop_token_ = fallback_stop.token()}), committed ? 44 : 45);
    }
}

task<void> verify_lease_failed_deadline_arm(const worker_ref& worker) {
    pool_lease_scheduler scheduler(1, worker);
    for (const bool committed : {false, true}) {
        const auto held = scheduler.try_acquire().value();
        stop_source fallback_stop;
        int departures = 0;
        auto wait = scheduler.acquire(with_failure_fallback(fallback_stop));
        wait.set_on_leave([](void* count) noexcept {
            ++*static_cast<int*>(count);
        }, &departures);
        const auto release = [&scheduler, held] {
            scheduler.release(held);
        };
        const auto result = co_await try_failing_deadline_arm(wait, fallback_stop, committed ? function_ref<void()>(release) : nullptr);
        EXPECT_EQ(result.has_value(), committed);
        EXPECT_EQ(departures, committed ? 1 : 0);
        if (result) {
            EXPECT_TRUE(result->has_value());
            if (result->has_value()) {
                EXPECT_EQ(result->value(), held);
                scheduler.release(result->value());
            }
        } else if (!committed) {
            release();
        }
        fallback_stop.request_stop();
        const auto reused = scheduler.try_acquire();
        EXPECT_EQ(reused, held);
        if (reused) {
            scheduler.release(*reused);
        }
    }
}

task<void> with_pending_timer(const worker_ref& worker, task<void> exercise) {
    // Occupy the timer heap's one pre-reserved entry. Arming the next timed
    // wait must allocate even if Asio's native timer initiation does not.
    worker_timer_registration pending;
    EXPECT_TRUE(pending.schedule(worker, pending_deadline, [](worker_timer_status) noexcept {}));
    co_await std::move(exercise);
}

void run_deadline_arm_failure_test(task<void> (*exercise)(const worker_ref&)) {
    asio::io_context io;
    auto attachment = event_loop_attachment(io, {.queue_capacity_ = 1});
    const auto loop = attachment.loop();
    const auto worker = loop.worker();
    run_worker_tasks(attachment, with_pending_timer(worker, exercise(worker)));
}

struct remote_timed_wake_result final {
    std::vector<int> received_;
    std::optional<int> one_shot_value_;
    std::size_t channel_allocations_{1};
    std::size_t one_shot_allocations_{1};
    bool first_sent_{false};
    bool second_sent_{false};
    bool one_shot_sent_{false};
};

task<void> verify_remote_timed_wakes_do_not_allocate(const worker_ref& worker, remote_timed_wake_result& result) {
    auto [sender, receiver] = make_channel<int>(worker, {.capacity_ = 2});
    auto [completion, one_shot_waiter] = make_one_shot<int>(worker);
    const auto record = [](channel_receiver<int>& source, operation_options options, std::vector<int>& order) -> task<void> {
        const auto value = co_await source.receive(std::move(options));
        if (value.has_value()) {
            order.push_back(value.value());
        }
    };
    const auto record_one_shot = [](one_shot_receiver<int>& source, operation_options options, std::optional<int>& target) -> task<void> {
        const auto value = co_await source.wait(std::move(options));
        if (value.has_value()) {
            target = value.value();
        }
    };
    task_group scope(worker);
    scope.spawn(record(receiver, {.timeout_ = operation_timeout(pending_deadline)}, result.received_));
    scope.spawn(record(receiver, {}, result.received_));
    scope.spawn(record_one_shot(one_shot_waiter, {.timeout_ = operation_timeout(pending_deadline)}, result.one_shot_value_));

    {
        std::jthread producer([&sender, &completion, &result] {
            // Remote wakes must only enqueue the completion node and defer
            // deadline cancellation to the bound worker, performing zero
            // heap allocations on the waking thread.
            new_allocation_count = 0;
            aligned_allocation_count = 0;
            fail_allocation = true;
            result.first_sent_ = sender.send(10).accepted();
            fail_allocation = false;
            result.channel_allocations_ = new_allocation_count + aligned_allocation_count;
            result.second_sent_ = sender.send(20).accepted();

            new_allocation_count = 0;
            aligned_allocation_count = 0;
            fail_allocation = true;
            result.one_shot_sent_ = completion.send(41).accepted();
            fail_allocation = false;
            result.one_shot_allocations_ = new_allocation_count + aligned_allocation_count;
        });
    }
    sender.close();
    co_await scope.join();
}

}  // namespace ruvia::test::scoped_spawn_allocation_tests

TEST(Ruvia, task_scope_rolls_back_spawn_before_starting_child) {
    asio::io_context io;
    auto attachment = ruvia::event_loop_attachment(io);
    const auto loop_for_worker = attachment.loop();
    const auto worker = loop_for_worker.worker();
    ruvia::test::run_worker_tasks(attachment, ruvia::test::scoped_spawn_allocation_tests::verify_zero_alloc_spawn_and_stop_source(worker));
}

TEST(Ruvia, one_shot_wait_prefers_committed_result_over_timer_arm_failure) {
    ruvia::test::scoped_spawn_allocation_tests::run_deadline_arm_failure_test(ruvia::test::scoped_spawn_allocation_tests::verify_one_shot_failed_deadline_arm);
}

TEST(Ruvia, channel_receive_prefers_committed_result_over_timer_arm_failure) {
    ruvia::test::scoped_spawn_allocation_tests::run_deadline_arm_failure_test(ruvia::test::scoped_spawn_allocation_tests::verify_channel_receive_failed_deadline_arm);
}

TEST(Ruvia, channel_send_prefers_committed_reservation_over_timer_arm_failure) {
    ruvia::test::scoped_spawn_allocation_tests::run_deadline_arm_failure_test(ruvia::test::scoped_spawn_allocation_tests::verify_channel_send_failed_deadline_arm);
}

TEST(Ruvia, pool_lease_prefers_committed_handoff_over_timer_arm_failure) {
    ruvia::test::scoped_spawn_allocation_tests::run_deadline_arm_failure_test(ruvia::test::scoped_spawn_allocation_tests::verify_lease_failed_deadline_arm);
}

TEST(Ruvia, remote_timed_wakes_do_not_allocate_to_cancel_deadline) {
    using namespace ruvia::test::scoped_spawn_allocation_tests;
    asio::io_context io;
    ruvia::event_loop_attachment attachment(io, {.blocking_pool_ = nullptr});
    const auto loop = attachment.loop();
    remote_timed_wake_result result;
    ruvia::test::run_worker_tasks(attachment, verify_remote_timed_wakes_do_not_allocate(loop.worker(), result));
    EXPECT_TRUE(result.first_sent_);
    EXPECT_TRUE(result.second_sent_);
    EXPECT_EQ(result.channel_allocations_, 0U);
    EXPECT_EQ(result.received_, (std::vector<int>{10, 20}));
    EXPECT_TRUE(result.one_shot_sent_);
    EXPECT_EQ(result.one_shot_allocations_, 0U);
    EXPECT_EQ(result.one_shot_value_, 41);
}
