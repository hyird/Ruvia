#include <chrono>
#include <coroutine>
#include <cstddef>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <utility>

#include <asio/io_context.hpp>
#include <gtest/gtest.h>

#include "handoff_fixture.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/async_semaphore.h"
#include "ruvia/capability_scope.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/function_ref.h"
#include "ruvia/operation_options.h"
#include "ruvia/pool_lease.h"
#include "ruvia/stop_token.h"
#include "ruvia/task_group.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_cancellation.h"
#include "ruvia/worker_timer.h"
#include "worker_task_fixture.h"

namespace {
thread_local std::size_t new_allocation_count{};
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
struct fail_wait_registration final {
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
            ADD_FAILURE() << "wait registration did not reach the injected allocation failure";
            fallback_stop_.request_stop();
        }
        return suspended;
    }

    decltype(auto) await_resume() {
        return operation_.await_resume();
    }
};

template <typename operation_type>
task<std::optional<decltype(std::declval<operation_type&>().await_resume())>> try_failing_registration(
    operation_type& operation, stop_source& fallback_stop, function_ref<void()> publish) {
    try {
        co_return co_await fail_wait_registration{operation, fallback_stop, publish};
    } catch (const std::bad_alloc&) {
        co_return std::nullopt;
    }
}

constexpr auto pending_deadline = (std::chrono::steady_clock::time_point::max)();

task<void> verify_lease_registration_failure(const worker_ref& worker) {
    // Timer setup can reenter. A handoff already committed then takes
    // precedence over the allocation error.
    for (const bool committed : {false, true}) {
        pool_lease_scheduler scheduler(1, worker);
        auto held = scheduler.try_acquire().value();
        const auto index = held.slot();
        stop_source fallback_stop;
        int departures = 0;
        const auto leave = [&departures]() noexcept {
            ++departures;
        };
        auto wait = scheduler.acquire({.timeout_ = operation_timeout(pending_deadline), .stop_token_ = fallback_stop.token()});
        wait.set_on_leave(leave);
        const auto release = [&held] {
            held.release();
        };
        auto result = co_await try_failing_registration(wait, fallback_stop, committed ? function_ref<void()>(release) : nullptr);
        EXPECT_EQ(result.has_value(), committed);
        EXPECT_EQ(departures, committed ? 1 : 0);
        if (result) {
            EXPECT_TRUE(result->has_value());
            if (result->has_value()) {
                EXPECT_EQ(result->value().slot(), index);
                result.reset();
            }
        } else if (!committed) {
            release();
        }
        fallback_stop.request_stop();
        const auto reused = scheduler.try_acquire();
        EXPECT_EQ(reused.value().slot(), index);
    }
}

task<void> require_permit(task<wait_result<async_semaphore::permit>> request) {
    const auto grant = co_await std::move(request);
    EXPECT_TRUE(grant.ok());
}

task<void> verify_fifo_registration_failure(const worker_ref& worker) {
    async_semaphore gate(1);
    auto held = gate.try_acquire().value();
    task_group queued(worker);
    queued.spawn(require_permit(gate.acquire(worker)));

    // Once this caller is already waiting, starting another prepared
    // acquisition needs no allocation to retain a second queue entry.
    auto next = require_permit(gate.acquire(worker));
    fail_allocation = true;
    queued.spawn(std::move(next));
    fail_allocation = false;
    held.release();
    co_await queued.join();
    EXPECT_EQ(gate.available(), 1U);

    // Releasing the permit during a failing timer setup must neither grant
    // the unpublished request nor leave a stale target for a later stop.
    held = gate.try_acquire().value();
    stop_source stop;
    task_group failing(worker);
    auto timed = require_permit(gate.acquire(worker, {.timeout_ = operation_timeout(pending_deadline), .stop_token_ = stop.token()}));
    const auto release = [&held] {
        held.release();
    };
    before_allocation = release;
    fail_allocation = true;
    failing.spawn(std::move(timed));
    fail_allocation = false;
    before_allocation = nullptr;
    held.release();
    EXPECT_THROW(co_await failing.join(), std::bad_alloc);
    stop.request_stop();
    EXPECT_TRUE(gate.try_acquire());
}

task<void> with_pending_timer(const worker_ref& worker, task<void> exercise) {
    // Occupy the timer heap's one pre-reserved entry. Arming the next timed
    // wait must allocate even if Asio's native timer initiation does not.
    worker_timer_registration pending;
    EXPECT_TRUE(pending.schedule(worker, pending_deadline, [](worker_timer_status) noexcept {}));
    co_await std::move(exercise);
}

void run_registration_failure_test(task<void> (*exercise)(const worker_ref&)) {
    asio::io_context io;
    auto attachment = event_loop_attachment(io, {.queue_capacity_ = 1});
    const auto loop = attachment.loop();
    const auto worker = loop.worker();
    run_worker_tasks(attachment, with_pending_timer(worker, exercise(worker)));
}

}  // namespace ruvia::test::scoped_spawn_allocation_tests

TEST(Ruvia, task_scope_rolls_back_spawn_before_starting_child) {
    asio::io_context io;
    auto attachment = ruvia::event_loop_attachment(io);
    const auto loop_for_worker = attachment.loop();
    const auto worker = loop_for_worker.worker();
    ruvia::test::run_worker_tasks(attachment, ruvia::test::scoped_spawn_allocation_tests::verify_zero_alloc_spawn_and_stop_source(worker));
}

TEST(Ruvia, worker_cancellation_arms_and_delivers_locally_without_allocating) {
    ruvia::test::post_on_io_loop([](const ruvia::worker_ref& worker) {
        ruvia::stop_source first, second;
        const auto old_token = first.token();
        const auto new_token = second.token();
        unsigned calls = 0;
        const auto cancel = [&calls]() noexcept {
            ++calls;
        };
        new_allocation_count = 0;
        {
            ruvia::worker_cancellation_registration registration(worker, old_token, cancel);
            registration.reset();
            registration.arm(worker, new_token, cancel);
            first.request_stop();
            second.request_stop();
        }
        const auto allocations = new_allocation_count;
        EXPECT_EQ(allocations, 0U);
        EXPECT_EQ(calls, 1U);
    });
}

TEST(Ruvia, queued_admission_survives_allocation_pressure_and_rolls_back_failed_registration) {
    ruvia::test::scoped_spawn_allocation_tests::run_registration_failure_test(ruvia::test::scoped_spawn_allocation_tests::verify_fifo_registration_failure);
}

TEST(Ruvia, pool_lease_prefers_committed_handoff_over_timer_arm_failure) {
    ruvia::test::scoped_spawn_allocation_tests::run_registration_failure_test(ruvia::test::scoped_spawn_allocation_tests::verify_lease_registration_failure);
}
