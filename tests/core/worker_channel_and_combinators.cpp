#include <barrier>
#include <chrono>
#include <exception>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>
#include <variant>

#include <gtest/gtest.h>

#include "handoff_fixture.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/failure_report.h"
#include "ruvia/move_only_function.h"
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
    ruvia::worker_pool target({.loop_count_ = 1});
    target.start();
    const auto loop = target.loop(0);
    ruvia::test::handoff_worker caller;
    ruvia::worker_channel<int> full(loop.worker(), 1);
    ruvia::worker_channel<int> spare(loop.worker(), 2);
    ruvia::worker_wakeup wakeup(loop.worker());
    auto [receiver, reply] = ruvia::make_worker_oneshot<void>(loop.worker());
    auto waiting = loop.submit(std::move(receiver).receive()).take_value();
    const auto sender = full.sender();
    ASSERT_EQ(sender.try_send(1), ruvia::channel_send_status::sent);
    auto first = caller.loop_.submit(sender.send(caller.worker_, 2)).take_value();
    auto second = caller.loop_.submit(sender.send(caller.worker_, 3)).take_value();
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
    EXPECT_FALSE(wakeup.notify());
    EXPECT_EQ(std::move(waiting).take_value().status(), ruvia::wait_status::worker_stopping);
    EXPECT_FALSE(std::move(reply).send());
    auto late = caller.loop_.submit(spare.sender().send(caller.worker_, 6)).take_value();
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
    auto delivered = caller.loop_.submit(channel.sender().send(caller.worker_, 3)).take_value();
    auto blocked = caller.loop_.submit(channel.sender().send(caller.worker_, 4)).take_value();
    auto rejected = caller.loop_.submit(closed.sender().send(caller.worker_, 5)).take_value();
    caller.poll_as_runner();

    auto first = target.loop_.submit(channel.receive()).take_value();
    target.poll_as_runner();
    closed.close();
    // Both committed completions are still queued on the caller. Its shutdown
    // observer can win only for the third send, which must not fill a slot.
    EXPECT_FALSE(delivered.ready());
    EXPECT_FALSE(rejected.ready());
    caller.attachment_.request_stop();
    auto second = target.loop_.submit(channel.receive()).take_value();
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
    auto a = left.loop_.submit(to_right.sender().send(left.worker_, 3)).take_value();
    auto b = right.loop_.submit(to_left.sender().send(right.worker_, 4)).take_value();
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
    auto cancelled = caller.loop_.submit(sender.send(caller.worker_, 2, {.stop_token_ = stop.token()})).take_value();
    auto live = caller.loop_.submit(sender.send(caller.worker_, 3)).take_value();
    caller.poll_as_runner();
    stop.request_stop();
    auto first = target.loop_.submit(channel.receive()).take_value();
    target.poll_as_runner();
    caller.poll_as_runner();
    EXPECT_TRUE(cancelled.ready());
    EXPECT_TRUE(live.ready());
    channel.close();
    auto second = target.loop_.submit(channel.receive()).take_value();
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

TEST(RuviaCoreChannelTest, LocalSendDeadlineRemovesTheWaiterBeforeTheNextReceive) {
    ruvia::sync_wait([](ruvia::event_loop_ref loop) -> ruvia::task<void> {
        ruvia::worker_channel<int> channel(loop.worker(), 1);
        EXPECT_EQ(channel.try_send(1), ruvia::channel_send_status::sent);
        const auto result = co_await channel.sender().send(loop.worker(), 2, {.timeout_ = 5ms});
        EXPECT_EQ(result, ruvia::channel_send_status::timed_out);
        EXPECT_EQ(channel.try_receive(), 1);
        EXPECT_FALSE(channel.try_receive().has_value());
    });
}

TEST(RuviaCoreChannelTest, ThrowingHandoffLeavesTheChannelUsableAndPayloadsMayReenter) {
    ruvia::test::handoff_worker owner;
    ruvia::worker_channel<channel_message> channel(owner.worker_, 1);
    auto receiver = owner.loop_.submit(channel.receive()).take_value();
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
    auto pending = owner.loop_.submit(std::move(rx).receive()).take_value();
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
    auto extraction = owner.loop_.submit(std::move(rx2).receive()).take_value();
    owner.poll_as_runner();
    owner.stop_and_run();
    EXPECT_EQ(std::move(pending).take_value().status(), ruvia::wait_status::closed);
    EXPECT_THROW(static_cast<void>(std::move(extraction).take_value()), std::runtime_error);
}

TEST(RuviaCoreChannelTest, OneshotRejectsLateRepliesBeforeResumptionAndDuringConstruction) {
    ruvia::test::handoff_worker owner;
    ruvia::stop_source stop;
    auto [rx, tx] = ruvia::make_worker_oneshot<void>(owner.worker_);
    auto cancelled = owner.loop_.submit(std::move(rx).receive({.stop_token_ = stop.token()})).take_value();
    auto [ready_rx, ready_tx] = ruvia::make_worker_oneshot<void>(owner.worker_);
    auto committed = owner.loop_.submit(std::move(ready_rx).receive({.stop_token_ = stop.token()})).take_value();
    owner.poll_as_runner();
    EXPECT_TRUE(std::move(ready_tx).send());
    stop.request_stop();
    EXPECT_FALSE(std::move(tx).send());

    auto [rx2, tx2] = ruvia::make_worker_oneshot<int>(owner.worker_);
    auto expired = owner.loop_.submit(std::move(rx2).receive({.timeout_ = ruvia::operation_timeout(std::chrono::steady_clock::time_point::min())})).take_value();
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
    EXPECT_EQ(std::move(expired).take_value().status(), ruvia::wait_status::timed_out);
}

TEST(RuviaCoreChannelTest, WakeupWaitFollowsTheOriginalStateAcrossOwnerMoveAndDestruction) {
    ruvia::sync_wait([](ruvia::event_loop_ref loop) -> ruvia::task<void> {
        auto abandoned = [&loop] {
            ruvia::worker_wakeup temporary(loop.worker());
            return temporary.wait();
        }();
        EXPECT_EQ(co_await std::move(abandoned), ruvia::wait_status::closed);

        ruvia::worker_wakeup original(loop.worker());
        auto wait = original.wait();
        auto moved = std::move(original);
        EXPECT_TRUE(moved.notify());
        EXPECT_EQ(co_await std::move(wait), ruvia::wait_status::value);
    });
}

ruvia::task<int> delayed_value(ruvia::worker_ref worker, std::chrono::milliseconds delay, int value, ruvia::stop_token stop = {}) {
    const auto status = co_await ruvia::sleep_for(worker, ruvia::timeout_duration(delay), std::move(stop));
    if (status == ruvia::sleep_status::cancelled) {
        throw std::system_error(std::make_error_code(std::errc::operation_canceled), "delayed value cancelled");
    }
    co_return value;
}

ruvia::task<ruvia::channel_send_status> producer_send_task(ruvia::worker_channel_sender<int> sender, ruvia::worker_ref worker, int value) {
    co_return co_await sender.send(worker, value, {.timeout_ = ruvia::timeout_duration(2s)});
}

ruvia::task<int> backpressure_consumer_task(ruvia::event_loop_ref consumer_loop, ruvia::event_loop_ref producer_loop) {
    ruvia::worker_channel<int> channel(consumer_loop.worker(), 1);
    auto sender = channel.sender();
    EXPECT_EQ(sender.try_send(10), ruvia::channel_send_status::sent);
    EXPECT_EQ(sender.try_send(20), ruvia::channel_send_status::full);

    auto send_status_future = producer_loop.submit(producer_send_task(sender, producer_loop.worker(), 20));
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
    ruvia::worker_pool pool({.loop_count_ = 2});
    pool.start();
    const auto consumer_loop = pool.loop(0);
    const auto producer_loop = pool.loop(1);

    auto result = consumer_loop.submit(backpressure_consumer_task(consumer_loop, producer_loop));
    ASSERT_TRUE(result.ok());
    EXPECT_EQ(std::move(result).take_value().take_value(), 30);
    pool.join();
}

TEST(RuviaCoreChannelTest, WeakSenderAndCoalescingWakeup) {
    ruvia::worker_channel_sender<int> dangling_sender;
    ruvia::sync_wait([&](ruvia::event_loop_ref loop) -> ruvia::task<void> {
        {
            ruvia::worker_channel<int> channel(loop.worker(), 2);
            dangling_sender = channel.sender();
            EXPECT_FALSE(dangling_sender.expired());
        }
        EXPECT_TRUE(dangling_sender.expired());
        EXPECT_EQ(dangling_sender.try_send(1), ruvia::channel_send_status::closed);

        ruvia::worker_wakeup wakeup(loop.worker());
        auto wake_sender = wakeup.sender();
        EXPECT_TRUE(wake_sender.notify());
        EXPECT_TRUE(wake_sender.notify());
        EXPECT_EQ(co_await wakeup.wait({.timeout_ = ruvia::timeout_duration(1s)}), ruvia::wait_status::value);
        EXPECT_EQ(co_await wakeup.wait({.timeout_ = ruvia::timeout_duration(10ms)}), ruvia::wait_status::timed_out);
        co_return;
    });
}

TEST(RuviaCoreChannelTest, OneshotReplyAndSenderDrop) {
    const auto sum = ruvia::sync_wait([](ruvia::event_loop_ref loop) -> ruvia::task<int> {
        auto [rx1, tx1] = ruvia::make_worker_oneshot<int>(loop.worker());
        EXPECT_TRUE(std::move(tx1).send(42));
        auto r1 = co_await std::move(rx1).receive();
        EXPECT_EQ(r1.status(), ruvia::wait_status::value);

        auto [rx2, tx2] = ruvia::make_worker_oneshot<void>(loop.worker());
        tx2.close();
        auto r2 = co_await std::move(rx2).receive();
        EXPECT_EQ(r2.status(), ruvia::wait_status::closed);
        co_return r1.value();
    });
    EXPECT_EQ(sum, 42);
}

TEST(RuviaCoreCombinatorsTest, WhenAllWhenAnyYieldAndCallOn) {
    ruvia::worker_pool pool({.loop_count_ = 2});
    pool.start();
    const auto loop0 = pool.loop(0);
    const auto loop1 = pool.loop(1);

    auto submitted = loop0.submit(combinators_test_task(loop0.worker(), loop1.worker()));
    ASSERT_TRUE(submitted.ok());
    std::move(submitted).take_value().take_value();
    pool.join();
}

TEST(RuviaCoreRuntimeHelpersTest, SignalWatcherDisconnectClassificationAndAllocatorPurge) {
    ruvia::configure_allocator_purge({.purge_delay_ms_ = 50, .arena_purge_mult_ = 2, .page_reclaim_on_free_ = true});
    ruvia::collect_thread_heap(false);
    ruvia::collect_thread_heap(true);

    EXPECT_TRUE(ruvia::is_peer_disconnect_error(std::make_error_code(std::errc::broken_pipe)));
    EXPECT_TRUE(ruvia::is_peer_disconnect_error(std::make_error_code(std::errc::connection_reset)));
    EXPECT_TRUE(ruvia::is_cancellation_error(std::make_error_code(std::errc::operation_canceled)));
    EXPECT_FALSE(ruvia::is_peer_disconnect_or_cancellation(std::make_error_code(std::errc::invalid_argument)));
    EXPECT_TRUE(ruvia::is_peer_disconnect_or_cancellation(std::make_exception_ptr(std::system_error(std::make_error_code(std::errc::broken_pipe)))));

    ruvia::sync_wait([](ruvia::event_loop_ref loop) -> ruvia::task<void> {
        ruvia::stop_source stop;
        ruvia::process_signal_watcher watcher(loop, stop);
        watcher.cancel();
        co_return;
    });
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

TEST(RuviaCoreCombinatorsTest, FailedWinnerCancelsAndJoinsBeforeRethrow) {
    ruvia::sync_wait([](ruvia::event_loop_ref loop) -> ruvia::task<void> {
        const auto worker = loop.worker();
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
        EXPECT_THROW((void)co_await ruvia::call_on(self, target, [] {
            return throwing_winner(1);
        }),
            std::domain_error);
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
    ruvia::worker_pool pool({.loop_count_ = 2});
    pool.start();
    const auto target_loop = pool.loop(1);
    auto submitted = pool.loop(0).submit(verify_call_bounds(target_loop.worker()));
    ASSERT_TRUE(submitted.ok());
    std::move(submitted).take_value().take_value();
    pool.join();
}

}  // namespace ruvia_core_combinators_test
