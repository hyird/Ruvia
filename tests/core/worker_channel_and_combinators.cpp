#include <barrier>
#include <chrono>
#include <coroutine>
#include <exception>
#include <future>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>

#include <gtest/gtest.h>

#include "handoff_fixture.h"
#include "ruvia/allocator.h"
#include "ruvia/async_event.h"
#include "ruvia/async_semaphore.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/capability_scope.h"
#include "ruvia/failure_report.h"
#include "ruvia/move_only_function.h"
#include "ruvia/operation_abort.h"
#include "ruvia/operation_options.h"
#include "ruvia/process_signal.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/task_combinators.h"
#include "ruvia/worker_channel.h"
#include "ruvia/worker_pool.h"
#include "ruvia/worker_runtime.h"
#include "ruvia/worker_signal.h"
#include "ruvia/worker_timer.h"

namespace ruvia_core_combinators_test {

using namespace std::chrono_literals;

ruvia::task<ruvia::wait_status> observe_event(const ruvia::async_event& event, ruvia::worker_ref worker, ruvia::operation_options options = {}) {
    const auto result = co_await event.wait(worker, std::move(options));
    EXPECT_TRUE(worker.is_current());
    co_return result;
}

TEST(RuviaCoreEventTest, BroadcastCommitsEachWorkerIndependentlyOfStopAndShutdown) {
    using ruvia::wait_status;
    ruvia::test::handoff_worker left;
    ruvia::test::handoff_worker right;
    ruvia::test::handoff_worker stopping;
    ruvia::async_event event;
    ruvia::stop_source before;
    ruvia::stop_source after;
    auto cancelled = left.worker_.submit(observe_event(event, left.worker_, {.stop_token_ = before.token()})).take_value();
    auto first = left.worker_.submit(observe_event(event, left.worker_)).take_value();
    auto second = right.worker_.submit(observe_event(event, right.worker_, {.stop_token_ = after.token()})).take_value();
    auto retired = stopping.worker_.submit(observe_event(event, stopping.worker_)).take_value();
    left.poll_as_runner();
    right.poll_as_runner();
    stopping.poll_as_runner();
    stopping.stop_and_run();
    EXPECT_EQ(std::move(retired).take_value(), wait_status::worker_stopping);
    EXPECT_FALSE(event.is_set());

    std::jthread publisher([&event, &before, &after] {
        before.request_stop();
        event.set();
        after.request_stop();
        event.set();
    });
    publisher.join();
    EXPECT_TRUE(event.is_set());
    EXPECT_FALSE(first.ready());
    EXPECT_FALSE(second.ready());
    left.poll_as_runner();
    EXPECT_TRUE(first.ready());
    EXPECT_FALSE(second.ready());
    auto late = left.worker_.submit(observe_event(event, left.worker_)).take_value();
    left.poll_as_runner();
    right.poll_as_runner();
    left.stop_and_run();
    right.stop_and_run();
    EXPECT_EQ(std::move(cancelled).take_value(), wait_status::cancelled);
    EXPECT_EQ(std::move(first).take_value(), wait_status::value);
    EXPECT_EQ(std::move(second).take_value(), wait_status::value);
    EXPECT_EQ(std::move(late).take_value(), wait_status::value);
}

TEST(RuviaCoreEventTest, CleanupJoinsPublicationOrDestructionEvenAfterWorkerStop) {
    using ruvia::wait_status;
    ruvia::test::handoff_worker owner;
    ruvia::async_event event;
    std::optional<ruvia::async_event> abandoned(std::in_place);
    auto join = [](const ruvia::async_event& published, const ruvia::async_event& closed, ruvia::worker_ref worker) -> ruvia::task<void> {
        auto pending = closed.wait_for_cleanup(worker);
        EXPECT_EQ(co_await published.wait_for_cleanup(worker), wait_status::value);
        EXPECT_TRUE(worker.is_current());
        EXPECT_EQ(co_await published.wait(worker), wait_status::worker_stopping);
        EXPECT_EQ(co_await published.wait_for_cleanup(worker), wait_status::value);
        EXPECT_EQ(co_await pending, wait_status::closed);
    };
    auto ordinary = owner.worker_.submit(observe_event(event, owner.worker_)).take_value();
    auto cleanup = owner.worker_.submit(join(event, *abandoned, owner.worker_)).take_value();
    owner.poll_as_runner();
    owner.attachment_.request_stop();
    owner.poll_as_runner();
    EXPECT_TRUE(ordinary.ready());
    EXPECT_FALSE(cleanup.ready());
    event.set();
    owner.poll_as_runner();
    EXPECT_FALSE(cleanup.ready());
    abandoned.reset();
    owner.stop_and_run();
    EXPECT_EQ(std::move(ordinary).take_value(), wait_status::worker_stopping);
    std::move(cleanup).take_value();
}

TEST(RuviaCoreEventTest, PublicationRechecksDeadlinesEvenBeforeTheWaitingWorkerRunsItsTimer) {
    using ruvia::wait_status;
    ruvia::test::handoff_worker paused;
    ruvia::async_event event;
    const ruvia::operation_timeout deadline(std::chrono::steady_clock::now() + 10ms);
    auto expired = paused.worker_.submit(observe_event(event, paused.worker_, {.timeout_ = deadline})).take_value();
    auto live = paused.worker_.submit(observe_event(event, paused.worker_)).take_value();
    paused.poll_as_runner();
    ruvia::sync_wait([&event, deadline](ruvia::worker_ref worker) -> ruvia::task<void> {
        EXPECT_EQ(co_await event.wait(worker, {.timeout_ = deadline}), wait_status::timed_out);
    });
    event.set();
    paused.stop_and_run();
    EXPECT_EQ(std::move(expired).take_value(), wait_status::timed_out);
    EXPECT_EQ(std::move(live).take_value(), wait_status::value);
}

TEST(RuviaCoreEventTest, ColdAndQueuedWaitsSurvivePublisherDestructionAndProbeRaces) {
    using ruvia::wait_status;
    ruvia::test::handoff_worker owner;
    std::optional<ruvia::async_event> event(std::in_place);
    auto waiting = owner.worker_.submit(observe_event(*event, owner.worker_)).take_value();
    owner.poll_as_runner();
    event.reset();
    owner.stop_and_run();
    EXPECT_EQ(std::move(waiting).take_value(), wait_status::closed);

    ruvia::test::run_on_io_loop([](const ruvia::worker_ref& worker) -> ruvia::task<void> {
        std::optional<ruvia::async_event> publisher(std::in_place);
        auto abandoned = publisher->wait(worker);
        publisher.reset();
        EXPECT_EQ(co_await abandoned, wait_status::closed);
        EXPECT_THROW((void)co_await abandoned, std::logic_error);

        publisher.emplace();
        auto racing = publisher->wait(worker);
        EXPECT_FALSE(racing.await_ready());
        publisher->set();
        EXPECT_FALSE(racing.await_suspend(std::noop_coroutine()));
        EXPECT_EQ(racing.await_resume(), wait_status::value);
        auto late = publisher->wait(worker);
        publisher.reset();
        EXPECT_EQ(co_await late, wait_status::value);
    });
}

TEST(RuviaCoreSemaphoreTest, CapacityFollowsUniquePermitsAcrossMovesAndEarlyRelease) {
    using permit = ruvia::async_semaphore::permit;
    static_assert(!std::is_copy_constructible_v<permit> && !std::is_copy_assignable_v<permit>);
    static_assert(std::is_nothrow_move_constructible_v<permit> && std::is_nothrow_move_assignable_v<permit>);

    EXPECT_THROW(ruvia::async_semaphore{0}, std::invalid_argument);
    ruvia::async_semaphore gate(2);
    auto first = gate.try_acquire();
    auto second = gate.try_acquire();
    ASSERT_TRUE(first && second);
    EXPECT_FALSE(gate.try_acquire());
    auto moved = std::move(*first);
    EXPECT_FALSE(first->valid());
    first->release();
    EXPECT_EQ(gate.available(), 0U);
    moved = std::move(*second);
    EXPECT_FALSE(second->valid());
    EXPECT_EQ(gate.available(), 1U);
    moved.release();
    moved.release();
    EXPECT_FALSE(moved.valid());
    EXPECT_EQ(gate.available(), gate.capacity());

    EXPECT_THROW([&gate] {
        auto held = gate.try_acquire();
        EXPECT_TRUE(held);
        throw std::domain_error("failed with a permit");
    }(), std::domain_error);
    EXPECT_EQ(gate.available(), 2U);
}

ruvia::task<ruvia::wait_result<ruvia::async_semaphore::permit>> acquire_on(const ruvia::async_semaphore& gate, ruvia::worker_ref worker, ruvia::operation_options options = {}) {
    auto result = co_await gate.acquire(worker, std::move(options));
    EXPECT_TRUE(worker.is_current());
    co_return result;
}

TEST(RuviaCoreSemaphoreTest, ForeignReleaseSkipsCancellationAndReservesInFifoOrderEvenOnFullWorker) {
    ruvia::blocking_pool pool({.thread_count_ = 1});
    ruvia::test::handoff_worker left(1, &pool);
    ruvia::test::handoff_worker right(1, &pool);
    ruvia::async_semaphore gate(1);
    auto held = gate.try_acquire();
    ASSERT_TRUE(held);
    ruvia::stop_source before;
    ruvia::stop_source after;
    auto cancelled = left.worker_.submit(acquire_on(gate, left.worker_, {.stop_token_ = before.token()})).take_value();
    left.poll_as_runner();
    auto first = right.worker_.submit(acquire_on(gate, right.worker_, {.stop_token_ = after.token()})).take_value();
    right.poll_as_runner();
    auto last = left.worker_.submit(acquire_on(gate, left.worker_)).take_value();
    left.poll_as_runner();
    const auto stats = pool.stats();
    EXPECT_EQ(stats.queued_ + stats.running_ + stats.completed_, 0U);
    EXPECT_TRUE(right.worker_.post([] {}).ok());
    EXPECT_EQ(right.worker_.post([] {}).status(), ruvia::post_status::queue_full);

    std::jthread release([slot = std::move(*held), &before, &after]() mutable {
        before.request_stop();
        slot.release();
        after.request_stop();
    });
    release.join();
    EXPECT_FALSE(first.ready());
    EXPECT_FALSE(gate.try_acquire());
    left.poll_as_runner();
    EXPECT_TRUE(cancelled.ready());
    EXPECT_FALSE(last.ready());
    right.poll_as_runner();
    EXPECT_TRUE(first.ready());
    if (first.ready()) {
        const auto granted = std::move(first).take_value();
        EXPECT_TRUE(granted.ok());
        EXPECT_FALSE(gate.try_acquire());
    }
    // The first result's destructor committed the second grant, not a free slot.
    EXPECT_FALSE(gate.try_acquire());
    gate.close();
    left.stop_and_run();
    right.stop_and_run();
    EXPECT_EQ(std::move(cancelled).take_value().status(), ruvia::wait_status::cancelled);
    EXPECT_TRUE(std::move(last).take_value().ok());
}

TEST(RuviaCoreSemaphoreTest, InactiveAdmissionAndTimerExpiryNeverConsumeCapacity) {
    ruvia::sync_wait([](ruvia::worker_ref worker) -> ruvia::task<void> {
        ruvia::async_semaphore gate(1);
        ruvia::stop_source stop;
        auto cold = gate.acquire(worker, {.stop_token_ = stop.token()});
        EXPECT_EQ(gate.available(), 1U);
        stop.request_stop();
        EXPECT_EQ((co_await std::move(cold)).status(), ruvia::wait_status::cancelled);
        const ruvia::operation_timeout past(std::chrono::steady_clock::time_point::min());
        EXPECT_EQ((co_await gate.acquire(worker, {.timeout_ = past})).status(), ruvia::wait_status::timed_out);
        EXPECT_THROW((void)co_await gate.acquire({}), std::logic_error);
        auto held = (co_await gate.acquire(worker)).take_value();
        EXPECT_EQ((co_await gate.acquire(worker, {.timeout_ = 5ms})).status(), ruvia::wait_status::timed_out);
        held.release();
        EXPECT_TRUE(gate.try_acquire());
        gate.close();
        EXPECT_TRUE(gate.closed());
        EXPECT_FALSE(gate.try_acquire());
        EXPECT_EQ((co_await gate.acquire(worker)).status(), ruvia::wait_status::closed);
    });
}

TEST(RuviaCoreSemaphoreTest, ReleaseSkipsExpiredHeadBeforeItsWorkerDispatchesTimers) {
    ruvia::test::handoff_worker paused;
    ruvia::async_semaphore gate(1);
    auto held = gate.try_acquire();
    ASSERT_TRUE(held);
    const ruvia::operation_timeout deadline(std::chrono::steady_clock::now() + 10ms);
    auto expired = paused.worker_.submit(gate.acquire(paused.worker_, {.timeout_ = deadline})).take_value();
    auto live = paused.worker_.submit(gate.acquire(paused.worker_)).take_value();
    paused.poll_as_runner();
    // The same deadline expires on a different worker while the first is idle.
    ruvia::sync_wait([&gate, deadline](ruvia::worker_ref worker) -> ruvia::task<void> {
        const auto result = co_await gate.acquire(worker, {.timeout_ = deadline});
        EXPECT_EQ(result.status(), ruvia::wait_status::timed_out);
    });
    held->release();
    paused.stop_and_run();
    EXPECT_EQ(std::move(expired).take_value().status(), ruvia::wait_status::timed_out);
    EXPECT_TRUE(std::move(live).take_value().ok());
    EXPECT_EQ(gate.available(), 1U);
}

TEST(RuviaCoreSemaphoreTest, WorkerShutdownRetiresOnlyItsOwnQueueEntry) {
    ruvia::test::handoff_worker stopping;
    ruvia::test::handoff_worker live;
    ruvia::async_semaphore gate(1);
    auto held = gate.try_acquire();
    ASSERT_TRUE(held);
    auto retired = stopping.worker_.submit(gate.acquire(stopping.worker_)).take_value();
    stopping.poll_as_runner();
    auto next = live.worker_.submit(gate.acquire(live.worker_)).take_value();
    live.poll_as_runner();
    stopping.stop_and_run();
    EXPECT_EQ(std::move(retired).take_value().status(), ruvia::wait_status::worker_stopping);
    EXPECT_FALSE(next.ready());
    held->release();
    live.stop_and_run();
    EXPECT_TRUE(std::move(next).take_value().ok());
    EXPECT_EQ(gate.available(), 1U);
}

TEST(RuviaCoreSemaphoreTest, CleanupSharesFifoThroughWorkerStopButNotSemaphoreClose) {
    ruvia::test::handoff_worker live;
    ruvia::test::handoff_worker stopping;
    ruvia::async_semaphore gate(1);
    auto held = gate.try_acquire();
    ASSERT_TRUE(held);
    auto first = live.worker_.submit(gate.acquire(live.worker_)).take_value();
    live.poll_as_runner();
    auto ordinary = stopping.worker_.submit(gate.acquire(stopping.worker_)).take_value();
    auto cleanup = stopping.worker_.submit(gate.acquire_for_cleanup(stopping.worker_)).take_value();
    auto last = stopping.worker_.submit(gate.acquire_for_cleanup(stopping.worker_)).take_value();
    stopping.poll_as_runner();
    stopping.attachment_.request_stop();
    stopping.poll_as_runner();
    EXPECT_TRUE(ordinary.ready());
    EXPECT_FALSE(cleanup.ready() || last.ready());

    held->release();
    live.poll_as_runner();
    EXPECT_TRUE(first.ready());
    if (first.ready()) {
        EXPECT_TRUE(std::move(first).take_value().ok());
    }
    gate.close();
    stopping.stop_and_run();
    live.stop_and_run();
    EXPECT_EQ(std::move(ordinary).take_value().status(), ruvia::wait_status::worker_stopping);
    EXPECT_TRUE(std::move(cleanup).take_value().ok());
    EXPECT_EQ(std::move(last).take_value().status(), ruvia::wait_status::closed);
}

TEST(RuviaCoreSemaphoreTest, AdmittedTaskCanBeginCleanupAfterWorkerStop) {
    ruvia::test::run_on_io_loop([](ruvia::worker_attachment& attachment, ruvia::worker_ref caller) -> ruvia::task<void> {
        ruvia::async_semaphore gate(1);
        attachment.request_stop();
        EXPECT_EQ((co_await gate.acquire(caller)).status(), ruvia::wait_status::worker_stopping);
        auto permit = co_await gate.acquire_for_cleanup(caller);
        EXPECT_TRUE(permit.ok());
        EXPECT_FALSE(gate.try_acquire());
    });
}

TEST(RuviaCoreSemaphoreTest, OwnerDestructionClosesColdAndQueuedRequestsButNotCommittedGrants) {
    ruvia::test::handoff_worker caller;
    auto gate = std::make_unique<ruvia::async_semaphore>(1);
    auto cold = gate->acquire(caller.worker_);
    auto held = gate->try_acquire();
    ASSERT_TRUE(held);
    auto granted = caller.worker_.submit(gate->acquire(caller.worker_)).take_value();
    auto queued = caller.worker_.submit(gate->acquire(caller.worker_)).take_value();
    caller.poll_as_runner();
    held->release();
    gate.reset();
    auto late = caller.worker_.submit(std::move(cold)).take_value();
    caller.poll_as_runner();
    caller.stop_and_run();
    EXPECT_EQ(std::move(queued).take_value().status(), ruvia::wait_status::closed);
    EXPECT_EQ(std::move(late).take_value().status(), ruvia::wait_status::closed);
    auto permit = std::move(granted).take_value().take_value();
    EXPECT_TRUE(permit.valid());
    permit.release();
    EXPECT_FALSE(permit.valid());
}

TEST(RuviaCoreSemaphoreTest, PermitFollowsBlockingWorkThroughCancellationAndPoolRejection) {
    ruvia::blocking_pool pool({.thread_count_ = 1});
    ruvia::sync_wait([&pool](ruvia::worker_ref worker) -> ruvia::task<void> {
        ruvia::async_semaphore gate(1);
        auto stop = std::make_shared<ruvia::stop_source>();
        std::promise<void> finish;
        auto acquired = co_await gate.acquire(worker);
        auto job = [permit = std::move(acquired).take_value(), stop, done = finish.get_future()] {
            stop->request_stop();
            (void)done.wait_for(2s);
            throw std::domain_error("late failure");
        };
        const auto result = co_await ruvia::run_blocking(pool, worker, std::move(job), {.stop_token_ = stop->token()});
        EXPECT_EQ(result.status(), ruvia::blocking_status::cancelled);
        EXPECT_FALSE(gate.try_acquire());
        finish.set_value();
        auto next = co_await gate.acquire(worker, {.timeout_ = 2s});
        EXPECT_TRUE(next.ok());

        pool.request_stop();
        auto rejected = [permit = std::move(next).take_value()] {
            return permit.valid();
        };
        const auto refused = co_await ruvia::run_blocking(pool, worker, std::move(rejected));
        EXPECT_EQ(refused.status(), ruvia::blocking_status::pool_stopped);
        EXPECT_TRUE(gate.try_acquire());
    });
}

// Move construction is the only transfer this payload supports. The hooks
// exercise arbitrary user code both before and after admission.
struct channel_message final {
    explicit channel_message(int value) :
        value_(value) {
        if (value < 0) {
            throw std::invalid_argument("invalid channel message");
        }
    }
    channel_message(const channel_message&) = delete;
    channel_message& operator=(const channel_message&) = delete;
    channel_message& operator=(channel_message&&) = delete;
    channel_message(channel_message&& other) :
        value_(other.value_) {
        if (other.on_move_) {
            other.on_move_();
        }
        on_move_ = std::move(other.on_move_);
        on_destroy_ = std::move(other.on_destroy_);
    }
    ~channel_message() {
        if (on_destroy_) {
            on_destroy_();
        }
    }

    int value_;
    ruvia::move_only_function<void()> on_move_;
    ruvia::move_only_function<void() noexcept> on_destroy_;
};

TEST(RuviaCoreChannelTest, TargetStopEndsBlockedSendsAndClosesAdmission) {
    ruvia::worker_pool target({.worker_count_ = 1});
    target.start();
    const auto worker = target.worker(0);
    ruvia::test::handoff_worker caller;
    ruvia::worker_channel<int> full(worker, 1);
    ruvia::worker_channel<int> spare(worker, 2);
    auto [receiver, reply] = ruvia::make_worker_oneshot<void>(worker);
    auto waiting = worker.submit(std::move(receiver).receive()).take_value();
    const auto sender = full.sender();
    ASSERT_EQ(sender.try_send(1), ruvia::channel_send_status::sent);
    auto first = caller.worker_.submit(sender.send(caller.worker_, 2)).take_value();
    auto second = caller.worker_.submit(sender.send(caller.worker_, 3)).take_value();
    caller.poll_as_runner();
    EXPECT_FALSE(first.ready());
    EXPECT_FALSE(second.ready());

    // No sender deadline, no stop on the caller, and the channels stay alive.
    target.join();
    caller.poll_as_runner();
    EXPECT_TRUE(first.ready());
    EXPECT_TRUE(second.ready());
    EXPECT_EQ(sender.try_send(4), ruvia::channel_send_status::worker_stopping);
    EXPECT_EQ(spare.try_send(5), ruvia::channel_send_status::worker_stopping);
    EXPECT_EQ(std::move(waiting).take_value().status(), ruvia::wait_status::worker_stopping);
    EXPECT_FALSE(std::move(reply).send());
    auto late = caller.worker_.submit(spare.sender().send(caller.worker_, 6)).take_value();
    caller.poll_as_runner();
    EXPECT_TRUE(late.ready());
    EXPECT_EQ(full.size(), 1U);
    EXPECT_EQ(spare.size(), 0U);

    // Always release any outstanding roots before checking their results.
    full.close_and_clear();
    spare.close();
    caller.stop_and_run();
    EXPECT_EQ(std::move(first).take_value(), ruvia::channel_send_status::worker_stopping);
    EXPECT_EQ(std::move(second).take_value(), ruvia::channel_send_status::worker_stopping);
    EXPECT_EQ(std::move(late).take_value(), ruvia::channel_send_status::worker_stopping);
}

TEST(RuviaCoreChannelTest, CallerStopPreservesCommittedHandoffsAndRetiresOnlyQueuedSends) {
    ruvia::test::handoff_worker target;
    ruvia::test::handoff_worker caller;
    ruvia::worker_channel<int> channel(target.worker_, 1);
    ruvia::worker_channel<int> closed(target.worker_, 1);
    ASSERT_EQ(channel.try_send(1), ruvia::channel_send_status::sent);
    ASSERT_EQ(closed.try_send(2), ruvia::channel_send_status::sent);
    auto delivered = caller.worker_.submit(channel.sender().send(caller.worker_, 3)).take_value();
    auto blocked = caller.worker_.submit(channel.sender().send(caller.worker_, 4)).take_value();
    auto rejected = caller.worker_.submit(closed.sender().send(caller.worker_, 5)).take_value();
    caller.poll_as_runner();

    auto first = target.worker_.submit(channel.receive()).take_value();
    target.poll_as_runner();
    closed.close();
    // Both committed completions are still queued on the caller. Its shutdown
    // observer can win only for the third send, which must not fill a slot.
    EXPECT_FALSE(delivered.ready());
    EXPECT_FALSE(rejected.ready());
    caller.attachment_.request_stop();
    auto second = target.worker_.submit(channel.receive()).take_value();
    target.poll_as_runner();
    caller.stop_and_run();
    EXPECT_EQ(std::move(delivered).take_value(), ruvia::channel_send_status::sent);
    EXPECT_EQ(std::move(rejected).take_value(), ruvia::channel_send_status::closed);
    EXPECT_EQ(std::move(blocked).take_value(), ruvia::channel_send_status::worker_stopping);
    EXPECT_EQ(channel.size(), 0U);
    target.stop_and_run();
    EXPECT_EQ(std::move(first).take_value().take_value(), 1);
    EXPECT_EQ(std::move(second).take_value().take_value(), 3);
}

TEST(RuviaCoreChannelTest, ConcurrentWorkerStopsRetireBothDirections) {
    ruvia::test::handoff_worker left;
    ruvia::test::handoff_worker right;
    ruvia::worker_channel<int> to_left(left.worker_, 1);
    ruvia::worker_channel<int> to_right(right.worker_, 1);
    ASSERT_EQ(to_left.try_send(1), ruvia::channel_send_status::sent);
    ASSERT_EQ(to_right.try_send(2), ruvia::channel_send_status::sent);
    auto a = left.worker_.submit(to_right.sender().send(left.worker_, 3)).take_value();
    auto b = right.worker_.submit(to_left.sender().send(right.worker_, 4)).take_value();
    left.poll_as_runner();
    right.poll_as_runner();
    std::barrier start(2);
    std::jthread stop([&right, &start] {
        start.arrive_and_wait();
        right.attachment_.request_stop();
    });
    start.arrive_and_wait();
    left.attachment_.request_stop();
    left.attachment_.run();
    stop.join();
    right.attachment_.run();
    EXPECT_EQ(std::move(a).take_value(), ruvia::channel_send_status::worker_stopping);
    EXPECT_EQ(std::move(b).take_value(), ruvia::channel_send_status::worker_stopping);
}

TEST(RuviaCoreChannelTest, CancelledSendDoesNotConsumeTheNextSlot) {
    ruvia::test::handoff_worker caller;
    ruvia::test::handoff_worker target;
    ruvia::worker_channel<channel_message> channel(target.worker_, 1);
    const auto sender = channel.sender();
    ASSERT_EQ(sender.try_send(1), ruvia::channel_send_status::sent);
    ruvia::stop_source stop;
    auto cancelled = caller.worker_.submit(sender.send(caller.worker_, 2, {.stop_token_ = stop.token()})).take_value();
    auto live = caller.worker_.submit(sender.send(caller.worker_, 3)).take_value();
    caller.poll_as_runner();
    stop.request_stop();
    auto first = target.worker_.submit(channel.receive()).take_value();
    target.poll_as_runner();
    caller.poll_as_runner();
    EXPECT_TRUE(cancelled.ready());
    EXPECT_TRUE(live.ready());
    channel.close();
    auto second = target.worker_.submit(channel.receive()).take_value();
    target.poll_as_runner();
    caller.stop_and_run();
    target.stop_and_run();
    EXPECT_EQ(std::move(cancelled).take_value(), ruvia::channel_send_status::cancelled);
    EXPECT_EQ(std::move(live).take_value(), ruvia::channel_send_status::sent);
    const auto a = std::move(first).take_value();
    const auto b = std::move(second).take_value();
    EXPECT_EQ(a.value().value_, 1);
    EXPECT_EQ(b.value().value_, 3);
}

TEST(RuviaCoreChannelTest, CancellationCannotRevokeACommittedReceiveOrHideBufferedValues) {
    ruvia::test::handoff_worker target;
    ruvia::worker_channel<int> channel(target.worker_, 1);
    ruvia::stop_source stop;
    const ruvia::operation_options options{.stop_token_ = stop.token()};
    auto direct = target.worker_.submit(channel.receive(options)).take_value();
    target.poll_as_runner();
    EXPECT_EQ(channel.try_send(1), ruvia::channel_send_status::sent);
    stop.request_stop();
    EXPECT_EQ(channel.try_send(2), ruvia::channel_send_status::sent);
    channel.close();
    auto buffered = target.worker_.submit(channel.receive(options)).take_value();
    auto drained = target.worker_.submit(channel.receive(options)).take_value();
    target.poll_as_runner();
    target.stop_and_run();
    EXPECT_EQ(std::move(direct).take_value().take_value(), 1);
    EXPECT_EQ(std::move(buffered).take_value().take_value(), 2);
    EXPECT_EQ(std::move(drained).take_value().status(), ruvia::wait_status::closed);
}

TEST(RuviaCoreChannelTest, LocalSendDeadlineRemovesTheWaiterBeforeTheNextReceive) {
    ruvia::sync_wait([](ruvia::worker_ref worker) -> ruvia::task<void> {
        ruvia::worker_channel<int> channel(worker, 1);
        EXPECT_EQ(channel.try_send(1), ruvia::channel_send_status::sent);
        const auto result = co_await channel.sender().send(worker, 2, {.timeout_ = 5ms});
        EXPECT_EQ(result, ruvia::channel_send_status::timed_out);
        EXPECT_EQ(channel.try_receive(), 1);
        EXPECT_FALSE(channel.try_receive().has_value());
    });
}

TEST(RuviaCoreChannelTest, ThrowingHandoffLeavesTheChannelUsableAndPayloadsMayReenter) {
    ruvia::test::handoff_worker owner;
    ruvia::worker_channel<channel_message> channel(owner.worker_, 1);
    auto receiver = owner.worker_.submit(channel.receive()).take_value();
    owner.poll_as_runner();
    channel_message rejected(1);
    rejected.on_move_ = [] {
        throw std::runtime_error("staging failed");
    };
    EXPECT_THROW(static_cast<void>(channel.try_send(std::move(rejected))), std::runtime_error);
    bool fail_delivery = false;
    channel_message message(2);
    message.on_move_ = [&channel, &fail_delivery] {
        EXPECT_EQ(channel.size(), 0U);
        if (fail_delivery) {
            throw std::runtime_error("delivery failed");
        }
    };
    EXPECT_EQ(channel.try_send(std::move(message)), ruvia::channel_send_status::sent);
    fail_delivery = true;
    owner.poll_as_runner();
    EXPECT_TRUE(receiver.ready());
    if (receiver.ready()) {
        EXPECT_THROW(static_cast<void>(std::move(receiver).take_value()), std::runtime_error);
    }

    fail_delivery = false;
    channel_message buffered(4);
    buffered.on_move_ = [&channel] {
        EXPECT_EQ(channel.size(), 0U);
    };
    EXPECT_EQ(channel.try_send(std::move(buffered)), ruvia::channel_send_status::sent);
    EXPECT_TRUE(owner.worker_.post([&channel] {
        const auto item = channel.try_receive();
        ASSERT_TRUE(item.has_value());
        EXPECT_EQ(item->value_, 4);
    }).ok());
    owner.poll_as_runner();

    int discarded = 0;
    channel_message next(3);
    next.on_move_ = [&channel] {
        EXPECT_EQ(channel.size(), 0U);
    };
    next.on_destroy_ = [&channel, &discarded]() noexcept {
        ++discarded;
        EXPECT_TRUE(channel.closed());
        EXPECT_EQ(channel.size(), 0U);
    };
    EXPECT_EQ(channel.try_send(std::move(next)), ruvia::channel_send_status::sent);
    channel.close_and_clear();
    EXPECT_EQ(discarded, 1);
    owner.stop_and_run();
}

TEST(RuviaCoreChannelTest, OneshotConstructionFailureClosesWaitingReceiverAndExtractionCanThrow) {
    ruvia::test::handoff_worker owner;
    auto [rx, tx] = ruvia::make_worker_oneshot<channel_message>(owner.worker_);
    auto pending = owner.worker_.submit(std::move(rx).receive()).take_value();
    owner.poll_as_runner();
    EXPECT_THROW(std::move(tx).send(-1), std::invalid_argument);
    owner.poll_as_runner();
    EXPECT_TRUE(pending.ready());
    EXPECT_FALSE(std::move(tx).send(1));

    auto [rx2, tx2] = ruvia::make_worker_oneshot<channel_message>(owner.worker_);
    channel_message value(2);
    int moves = 0;
    value.on_move_ = [&moves] {
        if (++moves == 2) {
            throw std::runtime_error("second move failed");
        }
    };
    EXPECT_TRUE(std::move(tx2).send(std::move(value)));
    auto extraction = owner.worker_.submit(std::move(rx2).receive()).take_value();
    owner.poll_as_runner();
    owner.stop_and_run();
    EXPECT_EQ(std::move(pending).take_value().status(), ruvia::wait_status::closed);
    EXPECT_THROW(static_cast<void>(std::move(extraction).take_value()), std::runtime_error);
}

TEST(RuviaCoreChannelTest, OneshotRejectsLateRepliesBeforeResumptionAndDuringConstruction) {
    ruvia::test::handoff_worker owner;
    ruvia::stop_source stop;
    auto [rx, tx] = ruvia::make_worker_oneshot<void>(owner.worker_);
    auto cancelled = owner.worker_.submit(std::move(rx).receive({.stop_token_ = stop.token()})).take_value();
    auto [ready_rx, ready_tx] = ruvia::make_worker_oneshot<void>(owner.worker_);
    auto committed = owner.worker_.submit(std::move(ready_rx).receive({.stop_token_ = stop.token()})).take_value();
    owner.poll_as_runner();
    EXPECT_TRUE(std::move(ready_tx).send());
    auto [early_rx, early_tx] = ruvia::make_worker_oneshot<int>(owner.worker_);
    EXPECT_TRUE(std::move(early_tx).send(42));
    stop.request_stop();
    EXPECT_FALSE(std::move(tx).send());
    auto early = owner.worker_.submit(std::move(early_rx).receive({.stop_token_ = stop.token()})).take_value();

    auto [rx2, tx2] = ruvia::make_worker_oneshot<int>(owner.worker_);
    auto expired = owner.worker_.submit(std::move(rx2).receive({.timeout_ = ruvia::operation_timeout(std::chrono::steady_clock::time_point::min())})).take_value();
    owner.poll_as_runner();
    EXPECT_FALSE(std::move(tx2).send(42));

    auto [rx3, tx3] = ruvia::make_worker_oneshot<channel_message>(owner.worker_);
    std::optional cold(std::move(rx3).receive());
    channel_message value(3);
    value.on_move_ = [&cold] {
        cold.reset();
    };
    EXPECT_FALSE(std::move(tx3).send(std::move(value)));
    owner.stop_and_run();
    EXPECT_EQ(std::move(cancelled).take_value().status(), ruvia::wait_status::cancelled);
    EXPECT_EQ(std::move(committed).take_value().status(), ruvia::wait_status::value);
    EXPECT_EQ(std::move(early).take_value().take_value(), 42);
    EXPECT_EQ(std::move(expired).take_value().status(), ruvia::wait_status::timed_out);
}

ruvia::task<int> delayed_value(ruvia::worker_ref worker, std::chrono::milliseconds delay, int value, ruvia::stop_token stop = {}) {
    const auto status = co_await ruvia::sleep_for(worker, ruvia::timeout_duration(delay), std::move(stop));
    if (status == ruvia::sleep_status::cancelled) {
        throw std::system_error(std::make_error_code(std::errc::operation_canceled), "delayed value cancelled");
    }
    co_return value;
}

ruvia::task<ruvia::channel_send_status> producer_send_task(ruvia::worker_channel_sender<int> sender, ruvia::worker_ref worker, int value) {
    co_return (co_await sender.send(worker, value, {.timeout_ = ruvia::timeout_duration(2s)})).status();
}

ruvia::task<int> backpressure_consumer_task(ruvia::worker_ref consumer_worker, ruvia::worker_ref producer_worker) {
    ruvia::worker_channel<int> channel(consumer_worker, 1);
    auto sender = channel.sender();
    EXPECT_EQ(sender.try_send(10), ruvia::channel_send_status::sent);
    EXPECT_EQ(sender.try_send(20), ruvia::channel_send_status::full);

    auto send_status_future = producer_worker.submit(producer_send_task(sender, producer_worker, 20));
    EXPECT_TRUE(send_status_future.ok());

    const auto first = co_await channel.receive({.timeout_ = ruvia::timeout_duration(2s)});
    EXPECT_EQ(first.status(), ruvia::wait_status::value);
    EXPECT_EQ(first.value(), 10);

    const auto second = co_await channel.receive({.timeout_ = ruvia::timeout_duration(2s)});
    EXPECT_EQ(second.status(), ruvia::wait_status::value);
    EXPECT_EQ(second.value(), 20);

    channel.close();
    const auto after_close = co_await channel.receive();
    EXPECT_EQ(after_close.status(), ruvia::wait_status::closed);

    co_return first.value() + second.value();
}

ruvia::task<void> combinators_test_task(ruvia::worker_ref w0, ruvia::worker_ref w1) {
    co_await ruvia::yield(w0);

    auto [a, b] = co_await ruvia::when_all(w0, delayed_value(w0, 5ms, 3), delayed_value(w0, 10ms, 4));
    EXPECT_EQ(a, 3);
    EXPECT_EQ(b, 4);

    auto winner = co_await ruvia::when_any(
        w0,
        [w0](ruvia::stop_token stop) {
        return delayed_value(w0, 200ms, 100, std::move(stop));
    },
        [w0](ruvia::stop_token stop) {
        return delayed_value(w0, 5ms, 7, std::move(stop));
    });
    EXPECT_EQ(winner.index(), 1U);
    EXPECT_EQ(std::get<1>(winner), 7);

    const auto remote = co_await ruvia::call_on(w0, w1, [w1]() -> ruvia::task<std::string> {
        EXPECT_TRUE(w1.is_current());
        co_await ruvia::yield(w1);
        co_return std::string("from-w1");
    });
    EXPECT_TRUE(w0.is_current());
    EXPECT_EQ(remote, "from-w1");

    bool cleanup_called = false;
    EXPECT_THROW(
        co_await ruvia::run_task_group(
            w0,
            [](ruvia::task_group&) -> ruvia::task<void> {
        throw std::runtime_error("boom");
        co_return;
    },
            [&]() {
        cleanup_called = true;
    }),
        std::runtime_error);
    EXPECT_TRUE(cleanup_called);

    ruvia::worker_signal signal(w0);
    auto waiter = signal.wait_task();
    signal.notify();
    co_await std::move(waiter);
    co_return;
}

TEST(RuviaCoreChannelTest, BoundedSendReceiveAndBackpressure) {
    ruvia::worker_pool pool({.worker_count_ = 2});
    pool.start();
    const auto consumer_worker = pool.worker(0);
    const auto producer_worker = pool.worker(1);

    auto result = consumer_worker.submit(backpressure_consumer_task(consumer_worker, producer_worker));
    ASSERT_TRUE(result.ok());
    EXPECT_EQ(std::move(result).take_value().take_value(), 30);
    pool.join();
}

TEST(RuviaCoreChannelTest, WeakSenderExpiresWithChannel) {
    ruvia::worker_channel_sender<int> dangling_sender;
    ruvia::sync_wait([&](ruvia::worker_ref worker) -> ruvia::task<void> {
        {
            ruvia::worker_channel<int> channel(worker, 2);
            dangling_sender = channel.sender();
            EXPECT_FALSE(dangling_sender.expired());
        }
        EXPECT_TRUE(dangling_sender.expired());
        EXPECT_EQ(dangling_sender.try_send(1), ruvia::channel_send_status::closed);
        co_return;
    });
}

TEST(RuviaCoreChannelTest, OneshotReplyAndSenderDrop) {
    const auto sum = ruvia::sync_wait([](ruvia::worker_ref worker) -> ruvia::task<int> {
        auto [rx1, tx1] = ruvia::make_worker_oneshot<int>(worker);
        EXPECT_TRUE(std::move(tx1).send(42));
        auto r1 = co_await std::move(rx1).receive();
        EXPECT_EQ(r1.status(), ruvia::wait_status::value);

        auto [rx2, tx2] = ruvia::make_worker_oneshot<void>(worker);
        tx2.close();
        auto r2 = co_await std::move(rx2).receive();
        EXPECT_EQ(r2.status(), ruvia::wait_status::closed);
        co_return r1.value();
    });
    EXPECT_EQ(sum, 42);
}

TEST(RuviaCoreCombinatorsTest, SyncWaitKeepsBorrowedFactoryArgumentAliveAcrossSuspension) {
    const auto on_worker = ruvia::sync_wait([](ruvia::worker_ref&& worker) -> ruvia::task<bool> {
        co_await ruvia::yield(worker);
        co_return worker.is_current();
    });
    EXPECT_TRUE(on_worker);
}

TEST(RuviaCoreCombinatorsTest, WhenAllWhenAnyYieldAndCallOn) {
    ruvia::worker_pool pool({.worker_count_ = 2});
    pool.start();
    const auto w0 = pool.worker(0);
    const auto w1 = pool.worker(1);

    auto submitted = w0.submit(combinators_test_task(w0, w1));
    ASSERT_TRUE(submitted.ok());
    std::move(submitted).take_value().take_value();
    pool.join();
}

TEST(RuviaCoreRuntimeHelpersTest, SignalWatcherMoveRetiresReplacedWaitEvenOnReentrantAssignment) {
    ruvia::test::post_on_io_loop([](const ruvia::worker_ref& worker) {
        std::optional<ruvia::process_signal_watcher> watcher;
        auto replacement = std::make_shared<int>();
        auto incoming = std::make_shared<int>();
        const std::weak_ptr<int> replacement_capture = replacement;
        const std::weak_ptr<int> incoming_capture = incoming;
        ruvia::process_signal_watcher nested(worker, [held = std::move(replacement)](int) {});
        ruvia::process_signal_watcher next(worker, [held = std::move(incoming)](int) {});
        auto rebind = [&watcher, &nested](int*) noexcept {
            *watcher = std::move(nested);
        };
        int marker = 0;
        watcher.emplace(worker, [guard = std::unique_ptr<int, decltype(rebind)>(&marker, rebind)](int) {});
        *watcher = std::move(next);
        EXPECT_TRUE(incoming_capture.expired());
        EXPECT_FALSE(replacement_capture.expired());
        watcher->cancel();
        EXPECT_TRUE(replacement_capture.expired());
    });
}

TEST(RuviaCoreRuntimeHelpersTest, ConcurrentSignalCancellationReleasesCaptureOnWorker) {
    ruvia::test::handoff_worker owner;
    std::optional<ruvia::process_signal_watcher> watcher;
    auto capture = std::make_shared<int>();
    const std::weak_ptr<int> lifetime = capture;
    {
        const ruvia::worker_runner_guard runner(owner.attachment_);
        watcher.emplace(owner.worker_, [held = std::move(capture)](int) {});
    }
    std::barrier start(2);
    auto cancel = [&start, &watcher] {
        start.arrive_and_wait();
        watcher->cancel();
    };
    std::jthread other(cancel);
    cancel();
    other.join();
    EXPECT_FALSE(lifetime.expired());
    owner.poll_as_runner();
    EXPECT_TRUE(lifetime.expired());
    owner.stop_and_run();
}

TEST(RuviaCoreRuntimeHelpersTest, SignalWatcherDisconnectClassificationAndAllocatorPurge) {
    ruvia::configure_allocator_purge({.purge_delay_ms_ = 50, .arena_purge_mult_ = 2, .page_reclaim_on_free_ = true});
    ruvia::collect_thread_heap(false);
    ruvia::collect_thread_heap(true);

    EXPECT_TRUE(ruvia::is_cancellation_error(std::make_error_code(std::errc::operation_canceled)));
    EXPECT_FALSE(ruvia::is_cancellation_error(std::make_error_code(std::errc::invalid_argument)));
    EXPECT_TRUE(ruvia::is_cancellation_error(std::make_exception_ptr(std::system_error(std::make_error_code(std::errc::operation_canceled)))));

    ruvia::sync_wait([](ruvia::worker_ref worker) -> ruvia::task<void> {
        ruvia::stop_source stop;
        ruvia::process_signal_watcher watcher(worker, [&stop](int) noexcept {
            stop.request_stop();
        });
        watcher.cancel();
        co_return;
    });

    // Off-worker construction of process_signal_watcher is rejected synchronously.
    {
        ruvia::worker_pool sig_pool({.worker_count_ = 1});
        sig_pool.start();
        ruvia::stop_source stop;
        EXPECT_THROW((void)ruvia::process_signal_watcher(sig_pool.worker(0), [&stop](int) noexcept {
            stop.request_stop();
        }),
            std::logic_error);
        sig_pool.join();
    }
}

struct throwing_winner final {
    explicit throwing_winner(int moves) noexcept :
        moves_left_(moves) {}
    throwing_winner(throwing_winner&& other) :
        moves_left_(other.moves_left_ - 1) {
        if (other.moves_left_ == 0) {
            throw std::domain_error("winner transfer failed");
        }
    }
    int moves_left_;
};

TEST(RuviaCoreCombinatorsTest, EmptyCallbacksAreRejectedBeforeWorkStarts) {
    using factory = ruvia::task<void> (*)(ruvia::worker_ref);
    EXPECT_THROW(ruvia::sync_wait(factory{}), std::invalid_argument);
    ruvia::sync_wait([](ruvia::worker_ref worker) -> ruvia::task<void> {
        bool started = false;
        auto child = [&started](ruvia::stop_token) -> ruvia::task<void> {
            started = true;
            co_return;
        };
        auto body = [&started](ruvia::task_group&) -> ruvia::task<void> {
            started = true;
            co_return;
        };
        ruvia::move_only_function<ruvia::task<void>(ruvia::stop_token)> empty;
        EXPECT_THROW((void)co_await ruvia::when_any(worker, child, std::move(empty)), std::invalid_argument);
        EXPECT_THROW(co_await ruvia::run_task_group(worker, body, ruvia::move_only_function<void()>{}), std::invalid_argument);
        EXPECT_FALSE(started);
    });
}

TEST(RuviaCoreCombinatorsTest, FailedWinnerCancelsAndJoinsBeforeRethrow) {
    ruvia::sync_wait([](ruvia::worker_ref worker) -> ruvia::task<void> {
        bool cancelled = false;
        const auto sibling = [&worker, &cancelled](ruvia::stop_token stop) -> ruvia::task<void> {
            cancelled = co_await ruvia::sleep_for(worker, 1s, std::move(stop)) == ruvia::sleep_status::cancelled;
        };
        const auto first = [](ruvia::stop_token) -> ruvia::task<throwing_winner> {
            co_return 1;
        };
        auto all = ruvia::when_all(ruvia::worker_ref::current(), delayed_value(worker, 1ms, 7));
        int body_result = 0;
        auto grouped = ruvia::run_task_group(ruvia::worker_ref::current(), [&body_result](ruvia::task_group& group) -> ruvia::task<void> {
            body_result = group.stop_requested() ? -1 : 1;
            co_return;
        });
        auto race = ruvia::when_any(ruvia::worker_ref::current(), sibling, first);
        co_await ruvia::yield(worker);
        EXPECT_EQ(std::get<0>(co_await std::move(all)), 7);
        co_await std::move(grouped);
        EXPECT_EQ(body_result, 1);
        EXPECT_THROW((void)co_await std::move(race), std::domain_error);
        EXPECT_TRUE(cancelled);
        EXPECT_THROW((void)co_await ruvia::when_any(worker, first), std::domain_error);
    });
}

ruvia::task<void> verify_call_bounds(ruvia::worker_ref other) {
    const auto self = ruvia::worker_ref::current();
    EXPECT_THROW((void)ruvia::sync_wait(delayed_value(self, 1ms, 7)), std::logic_error);
    const auto expired = ruvia::operation_timeout(std::chrono::steady_clock::now() - 1s);
    ruvia::stop_source cancelled;
    cancelled.request_stop();
    for (const auto& target : {self, other}) {
        for (const bool stopped : {false, true}) {
            const auto options = stopped ? ruvia::operation_options{.stop_token_ = cancelled.token()} : ruvia::operation_options{.timeout_ = expired};
            try {
                co_await ruvia::call_on(ruvia::worker_ref::current(), target, [] {
                    ADD_FAILURE() << "inactive call ran";
                }, options);
                ADD_FAILURE() << "inactive call succeeded";
            } catch (const std::system_error& e) {
                EXPECT_EQ(e.code(), stopped ? std::errc::operation_canceled : std::errc::timed_out);
            }
        }
        auto cold = ruvia::call_on(ruvia::worker_ref::current(), target, [] {
            return 42;
        });
        co_await ruvia::yield(self);
        EXPECT_EQ(co_await std::move(cold), 42);
        for (const int moves : {0, 1}) {
            EXPECT_THROW((void)co_await ruvia::call_on(self, target, [moves] {
                return throwing_winner(moves);
            }),
                std::domain_error);
        }
    }
    const auto error_value = std::make_exception_ptr(std::domain_error("payload"));
    const auto received = co_await ruvia::call_on(self, other, [error_value]() -> ruvia::task<std::exception_ptr> {
        co_return error_value;
    });
    EXPECT_EQ(received, error_value);

    // A bounded same-worker target can finish before the caller suspends.
    // Cancellation inside that first turn must win over its subsequent value.
    ruvia::stop_source before_return;
    try {
        (void)co_await ruvia::call_on(self, self, [&before_return]() -> ruvia::task<int> {
            before_return.request_stop();
            co_return 42;
        }, {.stop_token_ = before_return.token()});
        ADD_FAILURE() << "cancelled inline reply succeeded";
    } catch (const std::system_error& e) {
        EXPECT_EQ(e.code(), std::errc::operation_canceled);
    }
    ruvia::stop_source synchronous;
    try {
        (void)co_await ruvia::call_on(self, self, [&synchronous] {
            synchronous.request_stop();
            return 42;
        }, {.stop_token_ = synchronous.token()});
        ADD_FAILURE() << "cancelled synchronous reply succeeded";
    } catch (const std::system_error& e) {
        EXPECT_EQ(e.code(), std::errc::operation_canceled);
    }
    for (const bool cancel : {false, true}) {
        ruvia::stop_source interrupt;
        ruvia::worker_signal release(self), retired(self);
        const auto job = [&interrupt, &release, &retired, &self, cancel]() -> ruvia::task<void> {
            co_await ruvia::yield(self);
            if (cancel) {
                interrupt.request_stop();
            }
            co_await release.wait();
            retired.notify();
        };
        try {
            co_await ruvia::call_on(self, self, job, {.timeout_ = cancel ? 1s : 10ms, .stop_token_ = interrupt.token()});
            ADD_FAILURE() << "unfinished call succeeded";
        } catch (const std::system_error& e) {
            EXPECT_EQ(e.code(), cancel ? std::errc::operation_canceled : std::errc::timed_out);
        }
        release.notify();
        co_await retired.wait();
    }
}

TEST(RuviaCoreCombinatorsTest, ColdCallsRejectInactiveWorkAndBoundSameWorkerWaits) {
    ruvia::worker_pool pool({.worker_count_ = 2});
    pool.start();
    const auto target_worker = pool.worker(1);
    const auto caller_worker = pool.worker(0);
    auto submitted = caller_worker.submit(verify_call_bounds(target_worker));
    ASSERT_TRUE(submitted.ok());
    std::move(submitted).take_value().take_value();
    EXPECT_THROW((void)ruvia::call_on(caller_worker, target_worker, ruvia::move_only_function<void()>{}), std::invalid_argument);
    pool.join();
}

void expect_call_error(ruvia::root_task<void> call, std::errc code) {
    ASSERT_TRUE(call.ready());
    try {
        std::move(call).take_value();
        ADD_FAILURE() << "worker call unexpectedly succeeded";
    } catch (const std::system_error& error) {
        EXPECT_EQ(error.code(), code);
    }
}

TEST(RuviaCoreCombinatorsTest, QueueFullAndStopBeforeStartDoNotInvokeTargets) {
    ruvia::test::handoff_worker caller, target(2);
    int invoked = 0;
    const auto sync = [&invoked] {
        ++invoked;
    };
    auto first = caller.worker_.submit(ruvia::call_on(caller.worker_, target.worker_, sync)).take_value();
    auto second = caller.worker_.submit(ruvia::call_on(caller.worker_, target.worker_, [&invoked]() -> ruvia::task<void> {
        ++invoked;
        co_return;
    })).take_value();
    auto full = caller.worker_.submit(ruvia::call_on(caller.worker_, target.worker_, sync)).take_value();
    caller.poll_as_runner();
    EXPECT_FALSE(first.ready() || second.ready());
    expect_call_error(std::move(full), std::errc::resource_unavailable_try_again);

    target.attachment_.request_stop();
    try {
        (void)ruvia::make_worker_oneshot<void>(target.worker_);
        ADD_FAILURE() << "stopping worker admitted a new wait";
    } catch (const std::system_error& error) {
        EXPECT_EQ(error.code(), std::errc::operation_canceled);
    }
    target.attachment_.run();
    caller.poll_as_runner();
    expect_call_error(std::move(first), std::errc::operation_canceled);
    expect_call_error(std::move(second), std::errc::operation_canceled);
    EXPECT_EQ(invoked, 0);
    caller.stop_and_run();
}

TEST(RuviaCoreCombinatorsTest, CallerShutdownPreventsQueuedTargetsFromStarting) {
    ruvia::test::handoff_worker caller, target;
    int invoked = 0;
    auto plain = caller.worker_.submit(ruvia::call_on(caller.worker_, target.worker_, [&invoked] {
        ++invoked;
    })).take_value();
    auto async = caller.worker_.submit(ruvia::call_on(caller.worker_, target.worker_, [&invoked]() -> ruvia::task<void> {
        ++invoked;
        co_return;
    })).take_value();
    caller.poll_as_runner();
    EXPECT_FALSE(plain.ready() || async.ready());
    caller.stop_and_run();
    expect_call_error(std::move(plain), std::errc::operation_canceled);
    expect_call_error(std::move(async), std::errc::operation_canceled);

    // The target is still accepting. Only retirement of its caller prevents
    // the already queued work from running.
    target.poll_as_runner();
    EXPECT_EQ(invoked, 0);
    target.stop_and_run();
}

struct suspend_until_released final {
    std::coroutine_handle<>& continuation_;
    bool await_ready() const noexcept {
        return false;
    }
    void await_suspend(std::coroutine_handle<> continuation) const noexcept {
        continuation_ = continuation;
    }
    void await_resume() const noexcept {}
};

TEST(RuviaCoreCombinatorsTest, LinkedOperationRetiresForeignCompletionOnOwner) {
    ruvia::test::handoff_worker owner;
    ruvia::capability_scope scope(owner.worker_);
    ruvia::stop_source host;
    std::coroutine_handle<> suspended;
    const auto child = [&suspended](const ruvia::operation_options& options) -> ruvia::task<bool> {
        co_await suspend_until_released{suspended};
        co_return options.stop_token_.stop_requested();
    };
    auto operation = ruvia::start_linked_operation({}, host.token(), [&scope, &child](const ruvia::operation_options& options) {
        return scope.attach(child(options));
    });
    auto result = owner.worker_.submit(std::move(operation)).take_value();
    owner.poll_as_runner();
    ASSERT_TRUE(suspended);
    host.request_stop();
    suspended.resume();
    EXPECT_TRUE(scope.has_pending_operations());
    owner.poll_as_runner();
    EXPECT_FALSE(scope.has_pending_operations());
    EXPECT_TRUE(std::move(result).take_value());
    owner.stop_and_run();
}

TEST(RuviaCoreCombinatorsTest, SameWorkerCallReturnsToCallerAfterForeignCompletion) {
    for (const bool fail : {false, true}) {
        ruvia::test::handoff_worker owner;
        std::coroutine_handle<> suspended;
        const auto caller = [&owner, &suspended, fail]() -> ruvia::task<bool> {
            const auto target = [&suspended, fail]() -> ruvia::task<int> {
                co_await suspend_until_released{suspended};
                if (fail) {
                    throw std::domain_error("target");
                }
                co_return 42;
            };
            ruvia::capability_scope scope(owner.worker_);
            try {
                const auto value = co_await ruvia::call_on(owner.worker_, owner.worker_, [&scope, &target] {
                    return scope.attach(target());
                });
                co_return !fail && value == 42 && owner.worker_.is_current();
            } catch (const std::domain_error&) {
                co_return fail&& owner.worker_.is_current();
            }
        };
        auto result = owner.worker_.submit(caller()).take_value();
        owner.poll_as_runner();
        ASSERT_TRUE(suspended);
        suspended.resume();
        owner.poll_as_runner();
        EXPECT_TRUE(std::move(result).take_value());
        owner.stop_and_run();
    }
}

TEST(RuviaCoreCombinatorsTest, ForeignBodyCompletionReturnsToOwnerBeforeCleanupAndJoin) {
    ruvia::test::handoff_worker owner;
    std::coroutine_handle<> suspended;
    bool cleaned = false;
    const auto body = [&suspended](ruvia::task_group&) -> ruvia::task<void> {
        co_await suspend_until_released{suspended};
        throw std::domain_error("body");
    };
    ruvia::capability_scope scope(owner.worker_);
    auto result = owner.worker_.submit(ruvia::run_task_group(owner.worker_, [&scope, &body](ruvia::task_group& group) {
        return scope.attach(body(group));
    }, [&owner, &cleaned] {
        cleaned = owner.worker_.is_current();
    })).take_value();
    owner.poll_as_runner();
    ASSERT_TRUE(suspended);
    suspended.resume();
    owner.poll_as_runner();
    EXPECT_TRUE(cleaned);
    EXPECT_THROW(std::move(result).take_value(), std::domain_error);
    owner.stop_and_run();
}

TEST(RuviaCoreCombinatorsTest, WhenAllRetiresForeignCompletionOnOwner) {
    ruvia::test::handoff_worker owner;
    std::coroutine_handle<> suspended;
    const auto child = [&suspended]() -> ruvia::task<int> {
        co_await suspend_until_released{suspended};
        co_return 42;
    };
    const auto caller = [&owner, &child]() -> ruvia::task<int> {
        ruvia::capability_scope scope(owner.worker_);
        auto [value] = co_await ruvia::when_all(owner.worker_, scope.attach(child()));
        co_return value;
    };
    auto result = owner.worker_.submit(caller()).take_value();
    owner.poll_as_runner();
    ASSERT_TRUE(suspended);
    suspended.resume();
    owner.poll_as_runner();
    EXPECT_EQ(std::move(result).take_value(), 42);
    owner.stop_and_run();
}

TEST(RuviaCoreCombinatorsTest, ForeignRaceCompletionRequestsStopOnOwner) {
    for (const bool fail : {false, true}) {
        ruvia::test::handoff_worker owner;
        std::coroutine_handle<> suspended;
        ruvia::stop_registration registration;
        bool stopped_on_owner = false;
        const auto child = [&owner, &suspended, &registration, &stopped_on_owner, fail](ruvia::stop_token stop) -> ruvia::task<int> {
            stop.register_callback(registration, [&owner, &stopped_on_owner]() noexcept {
                stopped_on_owner = owner.worker_.is_current();
            });
            co_await suspend_until_released{suspended};
            if (fail) {
                throw std::domain_error("child");
            }
            co_return 42;
        };
        ruvia::capability_scope scope(owner.worker_);
        auto result = owner.worker_.submit(ruvia::when_any(owner.worker_, [&scope, &child](ruvia::stop_token stop) {
            return scope.attach(child(std::move(stop)));
        })).take_value();
        owner.poll_as_runner();
        ASSERT_TRUE(suspended);
        suspended.resume();
        EXPECT_TRUE(scope.has_pending_operations());
        owner.poll_as_runner();
        EXPECT_FALSE(scope.has_pending_operations());
        EXPECT_TRUE(stopped_on_owner);
        if (fail) {
            EXPECT_THROW((void)std::move(result).take_value(), std::domain_error);
        } else {
            EXPECT_EQ(std::get<0>(std::move(result).take_value()), 42);
        }
        owner.stop_and_run();
    }
}

struct reentrant_winner final {
    explicit reentrant_winner(std::pair<std::coroutine_handle<>, bool> trigger) noexcept :
        sibling_(trigger.first),
        defer_(trigger.second) {}
    reentrant_winner(reentrant_winner&& other) noexcept :
        sibling_(std::exchange(other.sibling_, {})) {
        if (!other.defer_ && sibling_) {
            std::exchange(sibling_, {}).resume();
        }
    }

    std::coroutine_handle<> sibling_;
    bool defer_{false};
};

TEST(RuviaCoreCombinatorsTest, WinnerMoveCannotBeDisplacedByReentrantSiblingFailure) {
    ruvia::sync_wait([](ruvia::worker_ref worker) -> ruvia::task<void> {
        std::coroutine_handle<> suspended;
        const auto sibling = [&suspended](ruvia::stop_token) -> ruvia::task<void> {
            co_await suspend_until_released{suspended};
            throw std::system_error(std::make_error_code(std::errc::operation_canceled));
        };
        // Reenter on extraction from the promise or on insertion into the variant.
        for (const bool defer : {false, true}) {
            const auto first = [&suspended, defer](ruvia::stop_token) -> ruvia::task<reentrant_winner> {
                co_return std::pair{suspended, defer};
            };
            auto result = co_await ruvia::when_any(worker, sibling, first);
            EXPECT_EQ(result.index(), 1U);
        }
    });
}

TEST(RuviaCoreCombinatorsTest, CancelledCallerCannotRetireSuspendedTarget) {
    for (const bool foreign_completion : {false, true}) {
        ruvia::test::handoff_worker caller, target;
        ruvia::stop_source stop;
        std::coroutine_handle<> suspended;
        int retired = 0;
        bool finished = false;
        ruvia::capability_scope scope(target.worker_);
        const auto child = [&suspended, &finished]() -> ruvia::task<void> {
            co_await suspend_until_released{suspended};
            finished = true;
        };
        auto call = ruvia::call_on(caller.worker_, target.worker_, [&scope, child, owner = ruvia::test::destroyed_probe(retired)] {
            return scope.attach(child());
        }, {.stop_token_ = stop.token()});
        auto result = caller.worker_.submit(std::move(call)).take_value();
        caller.poll_as_runner();
        target.poll_as_runner();
        ASSERT_TRUE(suspended);
        stop.request_stop();
        caller.poll_as_runner();
        expect_call_error(std::move(result), std::errc::operation_canceled);
        caller.stop_and_run();

        // No root, timer or queued handler keeps the target alive here.
        target.attachment_.request_stop();
        target.poll_as_runner();
        EXPECT_FALSE(target.worker_.accepting());
        ASSERT_TRUE(target.worker_.valid());
        EXPECT_EQ(retired, 0);
        if (foreign_completion) {
            suspended.resume();
            EXPECT_EQ(retired, 0);
        } else {
            target.worker_.defer_resume(suspended);
        }
        target.attachment_.run();
        EXPECT_TRUE(finished);
        EXPECT_EQ(retired, 1);
        EXPECT_FALSE(target.worker_.valid());
    }
}

}  // namespace ruvia_core_combinators_test
