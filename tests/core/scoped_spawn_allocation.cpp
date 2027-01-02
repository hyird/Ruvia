#include <array>
#include <chrono>
#include <coroutine>
#include <csignal>
#include <cstddef>
#include <cstdlib>
#include <memory>
#include <new>
#include <optional>
#include <semaphore>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>

#include <asio/bind_executor.hpp>
#include <asio/io_context.hpp>
#include <gtest/gtest.h>

#include "handoff_fixture.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/async_event.h"
#include "ruvia/async_semaphore.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/capability_scope.h"
#include "ruvia/function_ref.h"
#include "ruvia/operation_abort.h"
#include "ruvia/operation_options.h"
#include "ruvia/pool_lease.h"
#include "ruvia/process_signal.h"
#include "ruvia/stop_token.h"
#include "ruvia/task_combinators.h"
#include "ruvia/task_group.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_cancellation.h"
#include "ruvia/worker_channel.h"
#include "ruvia/worker_completion_node.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_runtime.h"
#include "ruvia/worker_timer.h"

namespace {
thread_local std::size_t new_allocation_count{};
thread_local bool fail_allocation{};
thread_local ruvia::function_ref<void()> before_allocation;
thread_local ruvia::function_ref<void()> before_deallocation;

void run_once(ruvia::function_ref<void()>& hook) {
    if (const auto callback = std::exchange(hook, nullptr)) {
        callback();
    }
}
}  // namespace

// Interpose only this executable's allocations, retaining Core's allocator.
extern "C" void* __real__Znwm(std::size_t);
extern "C" void* __wrap__Znwm(std::size_t bytes) {
    ++new_allocation_count;
    const bool fail = std::exchange(fail_allocation, false);
    run_once(before_allocation);
    if (fail) {
        throw std::bad_alloc();
    }
    return __real__Znwm(bytes);
}

extern "C" void __real__ZdlPv(void*) noexcept;
extern "C" void __wrap__ZdlPv(void* ptr) noexcept {
    run_once(before_deallocation);
    __real__ZdlPv(ptr);
}

extern "C" void __real__ZdlPvm(void*, std::size_t) noexcept;
extern "C" void __wrap__ZdlPvm(void* ptr, std::size_t bytes) noexcept {
    run_once(before_deallocation);
    __real__ZdlPvm(ptr, bytes);
}

extern "C" void __real__ZdlPvSt11align_val_t(void*, std::align_val_t) noexcept;
extern "C" void __wrap__ZdlPvSt11align_val_t(void* ptr, std::align_val_t alignment) noexcept {
    run_once(before_deallocation);
    __real__ZdlPvSt11align_val_t(ptr, alignment);
}

extern "C" void __real__ZdlPvmSt11align_val_t(void*, std::size_t, std::align_val_t) noexcept;
extern "C" void __wrap__ZdlPvmSt11align_val_t(void* ptr, std::size_t bytes, std::align_val_t alignment) noexcept {
    run_once(before_deallocation);
    __real__ZdlPvmSt11align_val_t(ptr, bytes, alignment);
}

extern "C" void* __real_aligned_alloc(std::size_t alignment, std::size_t bytes) noexcept;
extern "C" void* __wrap_aligned_alloc(std::size_t alignment, std::size_t bytes) noexcept {
    // An armed failure still targets the next scalar operator new.
    if (!fail_allocation) {
        run_once(before_allocation);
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

struct lease_timer_setup final {
    pool_lease_acquire_operation& operation_;
    stop_source& fallback_stop_;
    function_ref<void()> reenter_;
    bool fail_;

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
        auto& fallback = fallback_stop_;
        before_allocation = reenter_;
        fail_allocation = fail_;
        const bool suspended = operation_.await_suspend(continuation);
        if (suspended) {
            fail_allocation = false;
            before_allocation = nullptr;
            ADD_FAILURE() << "timer setup neither failed nor observed the returned slot";
            fallback.request_stop();
        }
        return suspended;
    }

    wait_result<pool_lease> await_resume() {
        return operation_.await_resume();
    }
};

constexpr auto pending_deadline = (std::chrono::steady_clock::time_point::max)();

task<void> verify_lease_registration_failure(const worker_ref& worker) {
    // Exercise successful registration last: it grows the timer heap.
    enum class setup { fail,
        release_and_fail,
        release };
    for (const auto scenario : {setup::fail, setup::release_and_fail, setup::release}) {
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
        const auto reenter = scenario == setup::fail ? nullptr : function_ref<void()>(release);
        try {
            const auto grant = co_await lease_timer_setup{wait, fallback_stop, reenter, scenario != setup::release};
            EXPECT_EQ(scenario, setup::release);
            EXPECT_EQ(grant.value().slot(), index);
        } catch (const std::bad_alloc&) {
            EXPECT_NE(scenario, setup::release);
        }
        EXPECT_EQ(departures, 0);
        if (scenario == setup::fail) {
            release();
        } else {
            EXPECT_FALSE(held.valid());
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

task<void> verify_blocking_registration_failure(const worker_ref& worker, blocking_pool& pool) {
    for (const bool joined : {false, true}) {
        stop_source stop;
        const operation_options options{.timeout_ = std::chrono::seconds(2), .stop_token_ = stop.token()};
        function_ref<void()> on_transfer;
        rejected_offload work(on_transfer);
        const std::weak_ptr held = work.capture_;
        auto operation = joined ? run_blocking_joined(pool, worker, std::move(work), options) : run_blocking(pool, worker, std::move(work), options);
        // Fail timer setup, not the preceding allocation of the shared state.
        const auto inject = [] {
            fail_allocation = true;
        };
        on_transfer = inject;
        bool failed = false;
        try {
            (void)co_await std::move(operation);
        } catch (const std::bad_alloc&) {
            failed = true;
        }
        fail_allocation = false;
        EXPECT_TRUE(failed);
        EXPECT_TRUE(held.expired());
        stop.request_stop();
    }
    // The sole thread is still occupied. A published but abandoned job would
    // keep the only queue slot and prevent this independent admission.
    EXPECT_EQ(pool.post([] {}), post_status::accepted);
}

task<void> verify_call_registration_failure(const worker_ref& caller, const worker_ref& target) {
    for (const bool fail_timer : {true, false}) {
        stop_source stop;
        function_ref<void()> on_transfer;
        rejected_offload work(on_transfer);
        const std::weak_ptr held = work.capture_;
        auto operation = call_on(caller, target, std::move(work), {.timeout_ = std::chrono::seconds(2), .stop_token_ = stop.token()});
        // Fail timer growth after the reply allocation, then fail the target
        // capture transfer with the timer and stop callback already armed.
        const auto fail_next = [] {
            fail_allocation = true;
        };
        const auto fail_transfer = [] {
            throw std::bad_alloc();
        };
        if (fail_timer) {
            before_allocation = fail_next;
        } else {
            on_transfer = fail_transfer;
        }
        bool failed = false;
        try {
            co_await std::move(operation);
        } catch (const std::bad_alloc&) {
            failed = true;
        }
        fail_allocation = false;
        before_allocation = nullptr;
        EXPECT_TRUE(failed);
        EXPECT_TRUE(held.expired());
        stop.request_stop();
    }
    // The target has not run a single turn. No abandoned job may occupy it.
    EXPECT_EQ(target.post([] {}), post_status::accepted);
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
    auto attachment = worker_attachment(io, {.queue_capacity_ = 1});
    const auto worker = attachment.worker();
    run_worker_tasks(attachment, with_pending_timer(worker, exercise(worker)));
}

}  // namespace ruvia::test::scoped_spawn_allocation_tests

TEST(Ruvia, task_launch_keeps_original_frame_across_reentrant_allocation) {
    ruvia::test::handoff_worker owner;
    const auto answer = [](int value) -> ruvia::task<int> {
        co_return value;
    };
    std::optional pending(answer(1));
    const auto replace = [&pending, &answer] {
        pending.emplace(answer(2));
    };

    before_allocation = replace;
    auto root = owner.worker_.submit(std::move(*pending)).take_value();
    before_allocation = nullptr;
    owner.poll_as_runner();
    EXPECT_EQ(std::move(root).take_value(), 1);
    EXPECT_TRUE(pending->valid());

    pending.emplace(answer(3));
    int delivered = 0;
    auto handler = asio::bind_executor(owner.io_.get_executor(), [&delivered](ruvia::task_completion_result<int>&& result) {
        delivered = std::get<0>(result);
    });
    before_allocation = replace;
    ruvia::async_start(std::move(*pending), std::move(handler));
    before_allocation = nullptr;
    owner.poll_as_runner();
    EXPECT_EQ(delivered, 3);
    EXPECT_TRUE(pending->valid());
    owner.stop_and_run();

    pending.emplace(answer(4));
    before_allocation = replace;
    const auto result = ruvia::sync_wait(std::move(*pending));
    before_allocation = nullptr;
    EXPECT_EQ(result, 4);
    EXPECT_TRUE(pending->valid());
}

TEST(Ruvia, task_scope_rolls_back_spawn_before_starting_child) {
    asio::io_context io;
    auto attachment = ruvia::worker_attachment(io);
    const auto worker = attachment.worker();
    ruvia::test::run_worker_tasks(attachment, ruvia::test::scoped_spawn_allocation_tests::verify_zero_alloc_spawn_and_stop_source(worker));
}

TEST(Ruvia, task_scope_join_never_reenters_retirement_on_resume_queue_pressure) {
    ruvia::test::handoff_worker owner;
    {
        const ruvia::worker_runner_guard runner(owner.attachment_);
        ruvia::task_group children(owner.worker_), observer(owner.worker_);
        bool joined = false;
        const auto observe = [&children, &joined]() -> ruvia::task<void> {
            co_await children.join();
            joined = true;
        };
        // Bracket the child's retirement with two completion nodes. Exhaust
        // resume storage and reject growth only during that retirement.
        ruvia::worker_completion_node arm{nullptr, [](auto*) {
            fail_allocation = true;
        }};
        ruvia::worker_completion_node disarm{nullptr, [](auto*) {
            fail_allocation = false;
        }};
        owner.worker_.enqueue_completion_or_terminate(arm);
        int runs = 0;
        children.spawn(ruvia::test::scoped_spawn_allocation_tests::count_run({}, runs));
        observer.spawn(observe());
        owner.worker_.enqueue_completion_or_terminate(disarm);
        for (int i = 0; i < 64; ++i) {
            owner.worker_.defer_resume(std::noop_coroutine());
        }
        owner.io_.poll_one();
        EXPECT_TRUE(children.empty());
        EXPECT_FALSE(joined);
        owner.io_.poll();
        EXPECT_TRUE(joined);
    }
    owner.stop_and_run();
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

TEST(Ruvia, worker_cancellation_withdraws_queued_delivery_before_retiring_source) {
    ruvia::test::handoff_worker owner;
    ruvia::stop_source first;
    std::optional<ruvia::stop_source> second(std::in_place);
    unsigned calls = 0;
    const auto cancel = [&calls]() noexcept {
        ++calls;
    };
    ruvia::worker_cancellation_registration registration;
    {
        const ruvia::worker_runner_guard runner(owner.attachment_);
        registration.arm(owner.worker_, first.token(), cancel);
        registration.reset();
        registration.arm(owner.worker_, second->token(), cancel);
    }
    // The second state now has a queued delivery and only the registration
    // keeps it alive. Releasing it can drive the worker before reset returns.
    second->request_stop();
    second.reset();
    {
        const ruvia::worker_runner_guard runner(owner.attachment_);
        bool polled = false;
        const auto poll = [&owner, &polled] {
            polled = owner.io_.poll() != 0;
        };
        before_deallocation = poll;
        registration.reset();
        before_deallocation = nullptr;
        EXPECT_TRUE(polled);
    }
    owner.stop_and_run();
    EXPECT_EQ(calls, 0U);
}

TEST(Ruvia, queued_admission_survives_allocation_pressure_and_rolls_back_failed_registration) {
    ruvia::test::scoped_spawn_allocation_tests::run_registration_failure_test(ruvia::test::scoped_spawn_allocation_tests::verify_fifo_registration_failure);
}

TEST(Ruvia, semaphore_handoff_preserves_reentrant_permit_replacement) {
    ruvia::test::run_on_io_loop([](const ruvia::worker_ref& worker) -> ruvia::task<void> {
        ruvia::async_semaphore first(1), second(1), third(1);
        auto held = first.try_acquire().value();
        auto replacement = second.try_acquire().value();
        auto nested = third.try_acquire().value();
        ruvia::task_group queued(worker);
        queued.spawn(ruvia::test::scoped_spawn_allocation_tests::require_permit(first.acquire(worker)));

        // Posting the waiting task's completion can run an allocation hook.
        const auto replace = [&held, &nested] {
            held = std::move(nested);
        };
        before_allocation = replace;
        held = std::move(replacement);
        before_allocation = nullptr;
        EXPECT_FALSE(nested.valid());
        EXPECT_EQ(second.available(), 1U);
        EXPECT_EQ(third.available(), 0U);
        held.release();
        co_await queued.join();
        EXPECT_EQ(first.available(), 1U);
        EXPECT_EQ(third.available(), 1U);
    });
}

TEST(Ruvia, pool_lease_does_not_publish_before_timer_registration_succeeds) {
    ruvia::test::scoped_spawn_allocation_tests::run_registration_failure_test(ruvia::test::scoped_spawn_allocation_tests::verify_lease_registration_failure);
}

TEST(Ruvia, pool_lease_close_commits_all_waiters_before_timer_reclamation) {
    using namespace ruvia::test::scoped_spawn_allocation_tests;
    ruvia::test::run_on_io_loop([](const ruvia::worker_ref& worker) -> ruvia::task<void> {
        ruvia::pool_lease_scheduler scheduler(1, worker);
        auto held = scheduler.try_acquire().value();
        ruvia::stop_source peer;
        ruvia::task_group queued(worker);
        const auto expect_closed = [](ruvia::pool_lease_acquire_operation wait) -> ruvia::task<void> {
            EXPECT_EQ((co_await std::move(wait)).status(), ruvia::wait_status::closed);
        };
        // Grow the timer heap, then leave only the head waiter's timer armed.
        ruvia::worker_timer_registration extra;
        EXPECT_TRUE(extra.schedule(worker, pending_deadline, [](ruvia::worker_timer_status) noexcept {}));
        queued.spawn(expect_closed(scheduler.acquire({.timeout_ = ruvia::operation_timeout(pending_deadline)})));
        queued.spawn(expect_closed(scheduler.acquire({.stop_token_ = peer.token()})));
        extra.cancel();
        const auto cancel_peer = [&peer] {
            peer.request_stop();
        };
        before_allocation = cancel_peer;
        const bool closed = scheduler.close();
        before_allocation = nullptr;
        EXPECT_TRUE(closed && peer.stop_requested());
        held.release();
        co_await queued.join();
        EXPECT_EQ(scheduler.leased_count(), 0U);
    }, 1);
}

TEST(Ruvia, channel_receivers_keep_their_original_worker_during_allocation) {
    ruvia::test::handoff_worker owner, other;
    auto endpoint = owner.worker_;
    const auto replace = [&endpoint, &other] {
        endpoint = other.worker_;
    };
    before_allocation = replace;
    const ruvia::worker_channel<int> channel(endpoint, 1);
    before_allocation = nullptr;
    EXPECT_EQ(endpoint.id(), other.worker_.id());
    EXPECT_EQ(channel.worker().id(), owner.worker_.id());

    endpoint = owner.worker_;
    before_allocation = replace;
    const auto reply = ruvia::make_worker_oneshot<void>(endpoint);
    before_allocation = nullptr;
    EXPECT_EQ(endpoint.id(), other.worker_.id());
    EXPECT_EQ(reply.first.worker().id(), owner.worker_.id());
    owner.stop_and_run();
    other.stop_and_run();
}

TEST(Ruvia, process_signal_watcher_keeps_original_worker_and_signals_during_allocation) {
    ruvia::test::handoff_worker owner;
    auto endpoint = owner.worker_;
    auto capture = std::make_shared<int>();
    const std::weak_ptr<int> lifetime = capture;
    {
        const ruvia::worker_runner_guard runner(owner.attachment_);
        std::array signals{SIGINT, SIGTERM};
        const auto release = [&endpoint, &signals] {
            endpoint = {};
            signals.fill(-1);
        };
        before_allocation = release;
        ruvia::process_signal_watcher watcher(endpoint, signals, [held = std::move(capture)](int) {});
        before_allocation = nullptr;
        EXPECT_FALSE(endpoint.valid());
        EXPECT_EQ(signals.front(), -1);
        EXPECT_FALSE(lifetime.expired());
        watcher.cancel();
        EXPECT_TRUE(lifetime.expired());
    }
    owner.stop_and_run();
}

TEST(RuviaDeathTest, process_signal_cancellation_can_reenter_during_native_teardown) {
    const auto verify = [] {
        ruvia::test::arm_death_watchdog();
        ruvia::test::post_on_io_loop([](const ruvia::worker_ref& worker) {
            auto capture = std::make_shared<int>();
            const std::weak_ptr<int> lifetime = capture;
            ruvia::process_signal_watcher watcher(worker, [held = std::move(capture)](int) {});
            bool reentered = false;
            const auto cancel_again = [&watcher, &reentered]() noexcept {
                reentered = true;
                watcher.cancel();
            };
            before_deallocation = cancel_again;
            watcher.cancel();
            before_deallocation = nullptr;
            EXPECT_TRUE(reentered);
            EXPECT_TRUE(lifetime.expired());
        });
        std::_Exit(::testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
    };
    ASSERT_EXIT(verify(), ::testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(Ruvia, attached_worker_allows_nested_stop_registration_during_growth) {
    ruvia::test::handoff_worker owner;
    ruvia::worker_stop_registration nested;
    int calls = 0;
    const auto cleanup = [&calls]() -> ruvia::task<void> {
        ++calls;
        co_return;
    };
    const auto register_nested = [&owner, &nested, &cleanup] {
        nested = owner.worker_.on_stop(cleanup);
    };
    // The first allocation owns the listener; the next grows the registry.
    const auto arm_nested = [&register_nested] {
        before_allocation = register_nested;
    };
    before_allocation = arm_nested;
    auto outer = owner.worker_.on_stop(cleanup);
    before_allocation = nullptr;
    EXPECT_TRUE(outer.registered() && nested.registered());
    owner.stop_and_run();
    EXPECT_EQ(calls, 2);
    EXPECT_FALSE(outer.registered() || nested.registered());
}

TEST(RuviaDeathTest, attached_worker_allows_nested_stop_registration_during_listener_retirement) {
    const auto verify = [] {
        ruvia::test::arm_death_watchdog();
        ruvia::test::handoff_worker owner;
        ruvia::worker_stop_registration nested;
        int calls = 0;
        const auto cleanup = [&calls]() -> ruvia::task<void> {
            ++calls;
            co_return;
        };
        owner.worker_.on_stop(cleanup).reset();
        const auto register_nested = [&owner, &nested, &cleanup] {
            nested = owner.worker_.on_stop(cleanup);
        };
        before_deallocation = register_nested;
        auto outer = owner.worker_.on_stop(cleanup);
        before_deallocation = nullptr;
        EXPECT_TRUE(outer.registered() && nested.registered());
        owner.stop_and_run();
        EXPECT_EQ(calls, 2);
        std::_Exit(::testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
    };
    ASSERT_EXIT(verify(), ::testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(Ruvia, stop_registration_rebind_during_displaced_source_release_takes_precedence) {
    ruvia::stop_source original, replacement, nested;
    ruvia::stop_registration registration;
    original.token().register_callback(registration, []() noexcept {});
    {
        // Only the first source stays pinned as the invocation anchor.
        ruvia::stop_source displaced;
        displaced.token().register_callback(registration, []() noexcept {});
    }

    int calls = 0;
    const auto rebind = [&registration, token = nested.token(), &calls] {
        token.register_callback(registration, [&calls]() noexcept {
            ++calls;
        });
    };
    const auto token = replacement.token();
    before_deallocation = rebind;
    token.register_callback(registration, []() noexcept {
        ADD_FAILURE() << "nested rebind must replace the outer callback";
    });
    before_deallocation = nullptr;
    EXPECT_TRUE(registration.registered());
    replacement.request_stop();
    EXPECT_EQ(calls, 0);
    nested.request_stop();
    EXPECT_EQ(calls, 1);
}

TEST(Ruvia, stop_registration_destruction_rejects_rebind_during_anchor_release) {
    ruvia::stop_source replacement;
    std::optional<ruvia::stop_registration> registration(std::in_place);
    {
        ruvia::stop_source original;
        original.token().register_callback(*registration, []() noexcept {});
        registration->reset();
    }

    bool reentered = false;
    bool linked = false;
    const auto rebind = [&slot = *registration, token = replacement.token(), &reentered, &linked] {
        reentered = true;
        slot.reset();
        token.register_callback(slot, []() noexcept {
            ADD_FAILURE() << "retiring registration accepted a replacement";
        });
        linked = slot.registered();
    };
    before_deallocation = rebind;
    registration.reset();
    before_deallocation = nullptr;
    EXPECT_TRUE(reentered);
    EXPECT_FALSE(linked);
}

TEST(RuviaDeathTest, rebound_stop_callback_can_request_stop_during_state_retirement) {
    const auto verify = [] {
        ruvia::test::arm_death_watchdog();
        std::optional<ruvia::stop_registration> registration(std::in_place);
        {
            ruvia::stop_source original;
            original.token().register_callback(*registration, []() noexcept {});
        }
        ruvia::stop_source current;
        bool repeated = false;
        const auto request_again = [&current, &repeated] {
            repeated = !current.request_stop();
        };
        current.token().register_callback(*registration, [&registration, &request_again]() noexcept {
            registration.reset();
            before_deallocation = request_again;
        });
        const bool stopped = current.request_stop();
        before_deallocation = nullptr;
        EXPECT_TRUE(stopped && repeated && !registration);
        std::_Exit(::testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
    };
    ASSERT_EXIT(verify(), ::testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(Ruvia, async_join_launch_failure_releases_waiters_for_retry) {
    ruvia::worker_runtime target;
    ruvia::test::run_on_io_loop([&target](const ruvia::worker_ref& worker) -> ruvia::task<void> {
        auto joining = target.async_join(worker);
        bool failed = false;
        fail_allocation = true;
        try {
            co_await std::move(joining);
        } catch (const std::bad_alloc&) {
            failed = true;
        }
        fail_allocation = false;
        EXPECT_TRUE(failed);
        EXPECT_TRUE(worker.is_current() && target.worker().accepting());
        co_await target.async_join(worker);
        EXPECT_TRUE(worker.is_current());
        EXPECT_EQ(target.state(), ruvia::worker_runtime_state::stopped);
    });
}

TEST(RuviaDeathTest, foreign_wakeup_rejects_worker_join_during_publication) {
    const auto verify = [] {
        ruvia::test::arm_death_watchdog();
        struct completion final : ruvia::worker_completion_node {
            bool ran_{false};
        } node{{nullptr, [](ruvia::worker_completion_node* raw) {
            static_cast<completion*>(raw)->ran_ = true;
        }}};
        ruvia::worker_timer_registration timer;
        bool cancelled = false;
        ruvia::worker_runtime runtime;
        runtime.configure({.startup_ = [&runtime, &timer, &cancelled] {
            EXPECT_TRUE(timer.schedule(runtime.worker(), ruvia::test::scoped_spawn_allocation_tests::pending_deadline, [&cancelled](ruvia::worker_timer_status status) noexcept {
                cancelled = status == ruvia::worker_timer_status::cancelled;
            }));
            runtime.mark_ready();
        }});
        ASSERT_TRUE(runtime.start());
        ASSERT_TRUE(runtime.wait_until_ready());
        const auto cancellation = timer.cancellation();
        int rejected = 0;
        const auto join = [&runtime, &rejected] {
            try {
                runtime.join();
            } catch (const std::logic_error&) {
                ++rejected;
            }
        };
        before_allocation = join;
        runtime.worker().enqueue_completion_or_terminate(node);
        before_allocation = join;
        cancellation.cancel();
        before_allocation = nullptr;
        EXPECT_EQ(rejected, 2);
        EXPECT_TRUE(runtime.worker().accepting());
        runtime.join();
        EXPECT_TRUE(node.ran_ && cancelled);
        std::_Exit(::testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
    };
    ASSERT_EXIT(verify(), ::testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(RuviaDeathTest, foreign_resume_growth_rejects_reentrant_join) {
    const auto verify = [] {
        ruvia::test::arm_death_watchdog();
        ruvia::worker_runtime runtime({.queue_capacity_ = 1});
        const auto worker = runtime.worker();
        // Keep the first wake pending so the next allocation grows the ring.
        worker.defer_resume(std::noop_coroutine());
        int rejected = 0;
        const auto join = [&runtime, &rejected] {
            try {
                runtime.join();
            } catch (const std::logic_error&) {
                ++rejected;
            }
        };
        before_allocation = join;
        for (int i = 0; i < 128 && before_allocation; ++i) {
            worker.defer_resume(std::noop_coroutine());
        }
        before_allocation = nullptr;
        EXPECT_EQ(rejected, 1);
        EXPECT_TRUE(worker.accepting());
        runtime.join();
        std::_Exit(::testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
    };
    ASSERT_EXIT(verify(), ::testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(RuviaDeathTest, event_publication_rejects_join_of_a_later_waiting_worker) {
    const auto verify = [] {
        ruvia::test::arm_death_watchdog();
        ruvia::async_event event;
        ruvia::test::handoff_worker first;
        ruvia::worker_runtime second;
        ruvia::worker_group group;
        group.add(second);
        group.launch();
        const auto wait = [&event](ruvia::worker_ref worker) -> ruvia::task<void> {
            EXPECT_EQ(co_await event.wait(worker), ruvia::wait_status::value);
            EXPECT_TRUE(worker.is_current());
        };
        auto first_result = first.worker_.submit(wait(first.worker_)).take_value();
        first.poll_as_runner();
        auto second_result = second.worker().submit(wait(second.worker())).take_value();
        // A later turn proves the second root is already waiting.
        std::binary_semaphore queued(0);
        const auto marker = second.worker().post([&queued] {
            queued.release();
        });
        ASSERT_TRUE(marker.ok());
        queued.acquire();

        int rejected = 0;
        const auto join = [&second, &group, &rejected] {
            try {
                second.join();
            } catch (const std::logic_error&) {
                ++rejected;
            }
            try {
                (void)group.join();
            } catch (const std::logic_error&) {
                ++rejected;
            }
        };
        before_allocation = join;
        event.set();
        before_allocation = nullptr;
        EXPECT_EQ(rejected, 2);
        EXPECT_TRUE(second.worker().accepting());
        first.stop_and_run();
        EXPECT_EQ(group.join(), nullptr);
        std::move(first_result).take_value();
        std::move(second_result).take_value();
        std::_Exit(::testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
    };
    ASSERT_EXIT(verify(), ::testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(Ruvia, worker_group_stop_during_membership_growth_rejects_uncommitted_member) {
    ruvia::worker_runtime member;
    ruvia::worker_group group;
    const auto stop = [&group] {
        group.request_stop();
    };
    before_allocation = stop;
    bool rejected = false;
    try {
        group.add(member);
    } catch (const std::logic_error&) {
        rejected = true;
    }
    before_allocation = nullptr;
    EXPECT_TRUE(rejected);
    EXPECT_TRUE(group.stop_requested());
    EXPECT_EQ(group.join(), nullptr);
    EXPECT_TRUE(member.worker().accepting());
    ruvia::worker_group other;
    other.add(member);
    EXPECT_EQ(other.join(), nullptr);
}

TEST(Ruvia, stop_source_first_token_preserves_stop_during_allocation) {
    ruvia::stop_source source;
    const auto stop = [&source] {
        source.request_stop();
    };
    before_allocation = stop;
    const auto token = source.token();
    before_allocation = nullptr;
    EXPECT_TRUE(token.stop_requested());
    EXPECT_EQ(token, source.token());
    EXPECT_FALSE(source.request_stop());
}

TEST(Ruvia, stop_source_first_token_survives_reentrant_source_retirement) {
    std::optional<ruvia::stop_source> source(std::in_place);
    const auto retire = [&source] {
        source.reset();
    };
    const auto publish = [&source, &retire] {
        (void)source->token();
        source->request_stop();
        before_deallocation = retire;
    };
    before_allocation = publish;
    const auto token = source->token();
    before_allocation = nullptr;
    before_deallocation = nullptr;
    EXPECT_FALSE(source);
    EXPECT_TRUE(token.stop_requested());
    int calls = 0;
    auto registration = token.register_callback([&calls]() noexcept {
        ++calls;
    });
    EXPECT_EQ(calls, 1);
    EXPECT_FALSE(registration.registered());
}

TEST(Ruvia, stop_group_keeps_selected_parents_during_allocation) {
    const auto check = []<std::size_t count>() {
        std::array<ruvia::stop_source, count> sources;
        std::array<ruvia::stop_token, count> parents;
        for (std::size_t i = 0; i < count; ++i) {
            parents[i] = sources[i].token();
        }
        ruvia::stop_source replacement;
        const auto other = replacement.token();
        const auto replace = [&parents, &other] {
            parents.fill(other);
        };
        before_allocation = replace;
        const ruvia::stop_group group(parents);
        before_allocation = nullptr;
        ASSERT_EQ(parents.front(), other);
        replacement.request_stop();
        EXPECT_FALSE(group.token().stop_requested());
        sources.back().request_stop();
        EXPECT_TRUE(group.token().stop_requested());
    };
    check.operator()<2>();
    check.operator()<9>();
    check.operator()<10>();
    check.operator()<160>();
}

TEST(Ruvia, linked_options_keep_original_parents_and_deadline_during_allocation) {
    const auto check = []<typename link_type>() {
        ruvia::stop_source user, host, replacement;
        const auto other = replacement.token();
        ruvia::operation_options options{.timeout_ = std::chrono::seconds(1), .stop_token_ = user.token()};
        auto host_stop = host.token();
        const auto replace = [&options, &host_stop, &other] {
            options = {.stop_token_ = other};
            host_stop = other;
        };
        before_allocation = replace;
        const link_type link(options, host_stop);
        before_allocation = nullptr;
        ASSERT_EQ(host_stop, other);
        EXPECT_TRUE(link.options().timeout_.has_value());
        replacement.request_stop();
        EXPECT_FALSE(link.options().stop_token_.stop_requested());
        host.request_stop();
        EXPECT_TRUE(link.options().stop_token_.stop_requested());
    };
    check.operator()<ruvia::linked_operation_options>();
    check.operator()<ruvia::optional_operation_link>();
}

TEST(Ruvia, linked_options_publish_replacement_before_retiring_old_group) {
    ruvia::stop_source user, host, replacement;
    ruvia::optional_operation_link link({.stop_token_ = user.token()}, host.token());
    const auto incoming = user.token();
    const auto last = replacement.token();
    bool saw_incoming = false;
    const auto replace = [&link, &incoming, &last, &saw_incoming] {
        saw_incoming = link.options().stop_token_ == incoming;
        link = ruvia::optional_operation_link({}, last);
    };
    before_deallocation = replace;
    link = ruvia::optional_operation_link({}, incoming);
    before_deallocation = nullptr;
    EXPECT_TRUE(saw_incoming);
    EXPECT_EQ(link.options().stop_token_, last);
    replacement.request_stop();
    EXPECT_TRUE(link.options().stop_token_.stop_requested());
}

TEST(Ruvia, sleep_cancelled_during_timer_growth_completes_before_handoff) {
    using namespace ruvia::test::scoped_spawn_allocation_tests;
    ruvia::test::handoff_worker owner(1);
    {
        const ruvia::worker_runner_guard runner(owner.attachment_);
        ruvia::worker_timer_registration pending;
        ASSERT_TRUE(pending.schedule(owner.worker_, pending_deadline, [](ruvia::worker_timer_status) noexcept {}));
        ruvia::stop_source source;
        auto sleep = ruvia::sleep_until(owner.worker_, pending_deadline, source.token());
        ASSERT_FALSE(sleep.await_ready());
        const auto cancel = [&source] {
            source.request_stop();
        };
        before_allocation = cancel;
        const bool suspended = sleep.await_suspend(std::noop_coroutine());
        before_allocation = nullptr;
        EXPECT_FALSE(suspended);
        if (suspended) {
            owner.io_.poll();
        }
        EXPECT_EQ(sleep.await_resume(), ruvia::sleep_status::cancelled);
        EXPECT_TRUE(pending.registered());
    }
    owner.stop_and_run();
}

TEST(Ruvia, operation_abort_guard_keeps_original_stop_during_timer_growth) {
    using namespace ruvia::test::scoped_spawn_allocation_tests;
    ruvia::test::post_on_io_loop([](const ruvia::worker_ref& worker) {
        ruvia::worker_timer_registration pending;
        ASSERT_TRUE(pending.schedule(worker, pending_deadline, [](ruvia::worker_timer_status) noexcept {}));
        auto endpoint = worker;
        ruvia::stop_source source;
        ruvia::operation_options options{.timeout_ = ruvia::operation_timeout(pending_deadline), .stop_token_ = source.token()};
        const auto cancel = [&endpoint, &options, &source] {
            endpoint = {};
            options = {};
            source.request_stop();
        };
        unsigned calls = 0;
        const auto interrupt = [&calls]() noexcept {
            ++calls;
        };
        before_allocation = cancel;
        std::error_code rejection;
        try {
            const ruvia::operation_abort_guard guard(endpoint, options, interrupt, "timer growth");
        } catch (const std::system_error& error) {
            rejection = error.code();
        }
        before_allocation = nullptr;
        EXPECT_EQ(rejection, std::errc::operation_canceled);
        EXPECT_EQ(calls, 0U);
    }, 1);
}

TEST(Ruvia, operation_abort_guard_rejects_deadline_crossed_during_timer_growth) {
    using namespace ruvia::test::scoped_spawn_allocation_tests;
    ruvia::test::post_on_io_loop([](const ruvia::worker_ref& worker) {
        ruvia::worker_timer_registration pending;
        ASSERT_TRUE(pending.schedule(worker, pending_deadline, [](ruvia::worker_timer_status) noexcept {}));
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(5);
        const auto delay = [deadline] {
            std::this_thread::sleep_until(deadline);
        };
        const auto interrupt = []() noexcept {
            ADD_FAILURE() << "operation was never admitted";
        };
        before_allocation = delay;
        std::error_code rejection;
        try {
            const ruvia::operation_abort_guard guard(worker, {.timeout_ = ruvia::operation_timeout(deadline)}, interrupt, "timer growth");
        } catch (const std::system_error& error) {
            rejection = error.code();
        }
        before_allocation = nullptr;
        EXPECT_EQ(rejection, std::errc::timed_out);
        EXPECT_TRUE(pending.registered());
    }, 1);
}

TEST(Ruvia, timer_reuse_survives_reentry_during_retired_worker_release) {
    using namespace ruvia::test::scoped_spawn_allocation_tests;
    for (const bool replacing : {false, true}) {
        ruvia::worker_timer_registration timer;
        {
            ruvia::test::handoff_worker old;
            {
                const ruvia::worker_runner_guard runner(old.attachment_);
                ASSERT_TRUE(timer.schedule(old.worker_, pending_deadline, [](ruvia::worker_timer_status) noexcept {}));
            }
            old.stop_and_run();
        }
        ruvia::test::handoff_worker owner;
        {
            const ruvia::worker_runner_guard runner(owner.attachment_);
            const auto schedule = [&timer, &owner] {
                return timer.schedule(owner.worker_, pending_deadline, [](ruvia::worker_timer_status) noexcept {
                    ADD_FAILURE() << "withdrawn timer delivered";
                });
            };
            const auto reenter = [&timer, &schedule, replacing] {
                if (replacing) {
                    timer.cancel();
                } else {
                    EXPECT_TRUE(schedule());
                }
            };
            before_deallocation = reenter;
            if (replacing) {
                EXPECT_FALSE(schedule());
            } else {
                timer.cancel();
            }
            before_deallocation = nullptr;
            EXPECT_EQ(timer.registered(), !replacing);
            timer.cancel();
        }
        owner.stop_and_run();
    }
}

TEST(Ruvia, timer_withdrawal_before_publication_preserves_peer_deadlines) {
    using namespace ruvia::test::scoped_spawn_allocation_tests;
    for (const bool native_rearm : {false, true}) {
        ruvia::test::post_on_io_loop([native_rearm](const ruvia::worker_ref& worker) {
            enum class withdrawal { destroy,
                cancel,
                notify };
            for (const auto action : {withdrawal::destroy, withdrawal::cancel, withdrawal::notify}) {
                ruvia::worker_timer_registration pending;
                ASSERT_TRUE(pending.schedule(worker, pending_deadline, [](ruvia::worker_timer_status) noexcept {}));
                auto timer = std::make_unique<ruvia::worker_timer_registration>();
                const auto cancel = [&timer, action] {
                    switch (action) {
                        case withdrawal::destroy:
                            timer.reset();
                            break;
                        case withdrawal::cancel:
                            timer->cancel();
                            break;
                        case withdrawal::notify:
                            timer->cancel_and_notify();
                            break;
                    }
                };
                // With a spare heap entry only the earlier native wait allocates.
                const auto deadline = native_rearm ? (std::chrono::steady_clock::time_point::min)() : pending_deadline;
                before_allocation = cancel;
                const bool scheduled = timer->schedule(worker, deadline, [](ruvia::worker_timer_status) noexcept {
                    ADD_FAILURE() << "unpublished timer received a completion";
                });
                before_allocation = nullptr;
                EXPECT_FALSE(scheduled);
                EXPECT_TRUE(pending.registered());
                ASSERT_EQ(timer == nullptr, action == withdrawal::destroy);
                if (timer) {
                    ASSERT_FALSE(timer->registered());
                    EXPECT_TRUE(timer->schedule(worker, pending_deadline, [](ruvia::worker_timer_status) noexcept {}));
                }
            }
        }, native_rearm ? 2 : 1);
    }
}

TEST(Ruvia, timer_withdrawal_during_old_heap_release_prevents_publication) {
    using namespace ruvia::test::scoped_spawn_allocation_tests;
    ruvia::test::post_on_io_loop([](const ruvia::worker_ref& worker) {
        ruvia::worker_timer_registration peer, timer;
        const auto quiet = [](ruvia::worker_timer_status) noexcept {
            ADD_FAILURE() << "quietly retired timer fired";
        };
        ASSERT_TRUE(peer.schedule(worker, pending_deadline, quiet));
        // Same deadline: growing the heap retires its old buffer without
        // replacing the native wait.
        const auto withdraw = [&timer]() noexcept {
            timer.cancel();
        };
        before_deallocation = withdraw;
        const bool scheduled = timer.schedule(worker, pending_deadline, quiet);
        before_deallocation = nullptr;
        EXPECT_FALSE(scheduled);
        EXPECT_FALSE(timer.registered());
        EXPECT_TRUE(peer.registered());
        EXPECT_TRUE(timer.schedule(worker, pending_deadline, quiet));
    }, 1);
}

TEST(Ruvia, timer_shutdown_during_native_rearm_rejects_unpublished_callback) {
    using namespace ruvia::test::scoped_spawn_allocation_tests;
    ruvia::test::run_on_io_loop([](asio::io_context& io, ruvia::worker_attachment& attachment, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        ruvia::worker_timer_registration peer, timer;
        bool cancelled = false;
        EXPECT_TRUE(peer.schedule(worker, pending_deadline, [&cancelled](ruvia::worker_timer_status status) noexcept {
            cancelled = status == ruvia::worker_timer_status::cancelled;
        }));
        // The root keeps the endpoint attached while the nested turn stops
        // timers during allocation of the earlier Asio wait.
        const auto stop = [&attachment, &io] {
            attachment.request_stop();
            io.poll();
        };
        before_allocation = stop;
        const bool scheduled = timer.schedule(worker, pending_deadline - std::chrono::seconds(1), [](ruvia::worker_timer_status) noexcept {
            ADD_FAILURE() << "unpublished timer received a completion";
        });
        before_allocation = nullptr;
        EXPECT_FALSE(scheduled);
        EXPECT_FALSE(timer.registered());
        EXPECT_TRUE(cancelled);
        co_return;
    }, 2);
}

TEST(Ruvia, timer_native_rearm_honors_earlier_nested_deadline) {
    using namespace ruvia::test::scoped_spawn_allocation_tests;
    ruvia::test::handoff_worker owner(3);
    ruvia::worker_timer_registration peer, timer, nested;
    bool expired = false;
    {
        const ruvia::worker_runner_guard runner(owner.attachment_);
        ASSERT_TRUE(peer.schedule(owner.worker_, pending_deadline, [](ruvia::worker_timer_status) noexcept {}));
        const auto insert = [&owner, &nested, &expired] {
            EXPECT_TRUE(nested.schedule(owner.worker_, std::chrono::steady_clock::time_point::min(), [&expired](ruvia::worker_timer_status status) noexcept {
                expired = status == ruvia::worker_timer_status::expired;
            }));
        };
        before_allocation = insert;
        const bool scheduled = timer.schedule(owner.worker_, pending_deadline - std::chrono::seconds(1), [](ruvia::worker_timer_status) noexcept {});
        before_allocation = nullptr;
        EXPECT_TRUE(scheduled);
        owner.io_.poll();
        EXPECT_TRUE(expired);
        EXPECT_TRUE(timer.registered() && peer.registered());
    }
    owner.stop_and_run();
}

TEST(Ruvia, timer_growth_preserves_deadlines_added_during_storage_release) {
    using namespace ruvia::test::scoped_spawn_allocation_tests;
    ruvia::test::post_on_io_loop([](const ruvia::worker_ref& worker) {
        std::array<ruvia::worker_timer_registration, 64> timers, peers;
        const auto quiet = [](ruvia::worker_timer_status) noexcept {
            ADD_FAILURE() << "quietly cancelled timer fired";
        };
        ASSERT_TRUE(timers.front().schedule(worker, pending_deadline, quiet));
        const auto fill = [&worker, &peers, &quiet] {
            for (auto& peer : peers) {
                ASSERT_TRUE(peer.schedule(worker, pending_deadline, quiet));
            }
        };
        // Keep the native deadline unchanged while a nested burst consumes
        // newly available storage before the interrupted schedule returns.
        before_deallocation = fill;
        for (std::size_t i = 1; i < timers.size(); ++i) {
            EXPECT_TRUE(timers[i].schedule(worker, pending_deadline, quiet));
        }
        before_deallocation = nullptr;
        for (const auto& timer : timers) {
            EXPECT_TRUE(timer.registered());
        }
        for (const auto& peer : peers) {
            EXPECT_TRUE(peer.registered());
        }
    }, 128);
}

TEST(Ruvia, timer_growth_allows_reentrant_peer_cancellation) {
    using namespace ruvia::test::scoped_spawn_allocation_tests;
    ruvia::test::post_on_io_loop([](const ruvia::worker_ref& worker) {
        std::array<ruvia::worker_timer_registration, 128> timers;
        const auto quiet = [](ruvia::worker_timer_status) noexcept {
            ADD_FAILURE() << "quietly cancelled timer fired";
        };
        ASSERT_TRUE(timers.front().schedule(worker, pending_deadline, quiet));
        bool cancelled = false;
        const auto cancel = [&timers, &cancelled] {
            timers.front().cancel();
            cancelled = true;
        };
        for (std::size_t i = 1; i < timers.size(); ++i) {
            before_allocation = cancel;
            const bool scheduled = timers[i].schedule(worker, pending_deadline, quiet);
            before_allocation = nullptr;
            ASSERT_TRUE(scheduled);
            ASSERT_TRUE(timers[i].registered());
        }
        EXPECT_TRUE(cancelled);
        EXPECT_FALSE(timers.front().registered());
        for (std::size_t i = 1; i < timers.size(); ++i) {
            EXPECT_TRUE(timers[i].registered());
        }
    }, 64);
}

TEST(Ruvia, timer_cancellation_does_not_call_a_retired_owner_during_heap_reclamation) {
    using namespace ruvia::test::scoped_spawn_allocation_tests;
    ruvia::test::handoff_worker owner(1);
    auto timer = std::make_unique<ruvia::worker_timer_registration>();
    bool called_after_retirement = false;
    {
        const ruvia::worker_runner_guard runner(owner.attachment_);
        ruvia::worker_timer_registration extra;
        ASSERT_TRUE(extra.schedule(owner.worker_, pending_deadline, [](ruvia::worker_timer_status) noexcept {}));
        ASSERT_TRUE(timer->schedule(owner.worker_, pending_deadline, [&timer, &called_after_retirement](ruvia::worker_timer_status) noexcept {
            called_after_retirement = !timer;
        }));
        extra.cancel();
        timer->cancellation().cancel();
        const auto retire = [&timer] {
            timer.reset();
        };
        before_allocation = retire;
        owner.io_.poll();
        before_allocation = nullptr;
    }
    owner.stop_and_run();
    EXPECT_FALSE(timer);
    EXPECT_FALSE(called_after_retirement);
}

TEST(Ruvia, timer_heap_reclamation_preserves_reentrant_deadline) {
    using namespace ruvia::test::scoped_spawn_allocation_tests;
    ruvia::test::handoff_worker owner(1);
    ruvia::worker_timer_registration first, second, next;
    bool expired = false;
    {
        const ruvia::worker_runner_guard runner(owner.attachment_);
        ASSERT_TRUE(first.schedule(owner.worker_, pending_deadline, [](ruvia::worker_timer_status) noexcept {}));
        ASSERT_TRUE(second.schedule(owner.worker_, pending_deadline, [](ruvia::worker_timer_status) noexcept {}));
        first.cancel();
        const auto rearm = [&owner, &next, &expired] {
            EXPECT_TRUE(next.schedule(owner.worker_, std::chrono::steady_clock::time_point::min(), [&expired](ruvia::worker_timer_status status) noexcept {
                expired = status == ruvia::worker_timer_status::expired;
            }));
        };
        before_allocation = rearm;
        second.cancel();
        before_allocation = nullptr;
    }
    owner.poll_as_runner();
    EXPECT_TRUE(expired);
    owner.stop_and_run();
}

TEST(Ruvia, worker_call_rolls_back_failed_wait_and_job_preparation_before_publication) {
    using namespace ruvia::test::scoped_spawn_allocation_tests;
    ruvia::test::handoff_worker target(1);
    ruvia::test::run_on_io_loop([&target](const ruvia::worker_ref& worker) {
        return with_pending_timer(worker, verify_call_registration_failure(worker, target.worker_));
    }, 1);
    target.stop_and_run();
}

TEST(Ruvia, blocking_pool_releases_reservation_before_propagating_timer_failure) {
    using namespace ruvia::test::scoped_spawn_allocation_tests;
    std::binary_semaphore started{0}, release{0};
    ruvia::blocking_pool pool({.thread_count_ = 1, .queue_capacity_ = 1});
    ASSERT_EQ(pool.post([&started, &release] {
        started.release();
        EXPECT_TRUE(release.try_acquire_for(std::chrono::seconds(10)));
    }),
        ruvia::post_status::accepted);
    ASSERT_TRUE(started.try_acquire_for(std::chrono::seconds(5)));
    ruvia::test::run_on_io_loop([&pool](const ruvia::worker_ref& worker) {
        return with_pending_timer(worker, verify_blocking_registration_failure(worker, pool));
    }, 1);
    release.release();
    pool.join();
}
