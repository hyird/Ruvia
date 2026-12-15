#include "ruvia/channel.h"

#include <array>
#include <chrono>
#include <coroutine>
#include <initializer_list>
#include <memory>
#include <optional>
#include <semaphore>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <asio/io_context.hpp>
#include <asio/post.hpp>
#include <gtest/gtest.h>

#include "handoff_fixture.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/event_loop.h"
#include "ruvia/move_only_function.h"
#include "ruvia/operation_options.h"
#include "ruvia/task_scope.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_timer.h"
#include "ruvia/worker_wait.h"
#include "worker_task_fixture.h"

namespace ruvia::test::channel_tests {

struct rejection_payload final {
    explicit rejection_payload(int value, bounded_reentrant_close* move_close = nullptr, move_only_function<void()>* destroy = nullptr) :
        value_(std::make_unique<int>(value)),
        move_close_(move_close),
        destroy_(destroy) {}
    rejection_payload(rejection_payload&& other) :
        move_close_(other.move_close_),
        destroy_(other.destroy_) {
        if (move_close_) {
            move_close_->invoke();
        }
        value_ = std::move(other.value_);
    }
    ~rejection_payload() {
        if (value_ && destroy_) {
            (*destroy_)();
        }
    }

    std::unique_ptr<int> value_;
    bounded_reentrant_close* move_close_;
    move_only_function<void()>* destroy_;
};

TEST(Ruvia, channel_rejected_payload_moves_can_close_channel) {
    for (const auto expected : {channel_send_status::closed, channel_send_status::full, channel_send_status::worker_stopping}) {
        SCOPED_TRACE(static_cast<int>(expected));
        handoff_worker host;
        auto [sender, receiver] = make_channel<rejection_payload>(host.loop_.worker(), {.capacity_ = 1});
        if (expected == channel_send_status::closed) {
            sender.close();
        } else if (expected == channel_send_status::full) {
            ASSERT_TRUE(sender.send(rejection_payload(11)).accepted());
        } else {
            host.attachment_.request_stop();
        }
        int destroyed = 0;
        bounded_reentrant_close move_close([&sender] {
            sender.close();
        });
        move_only_function<void()> destroy = [&sender, &destroyed] {
            ++destroyed;
            sender.close();
        };
        {
            auto rejected = sender.send(rejection_payload(42, &move_close, &destroy));
            EXPECT_TRUE(move_close.join());
            EXPECT_EQ(rejected, expected);
            EXPECT_EQ(expected, rejected);
            EXPECT_NE(rejected, channel_send_status::sent);
            EXPECT_FALSE(rejected.accepted());
            ASSERT_NE(rejected.rejected(), nullptr);
            ASSERT_TRUE(rejected.rejected()->value_);
            EXPECT_EQ(*rejected.rejected()->value_, 42);
            EXPECT_EQ(destroyed, 0);
            auto taken = std::move(rejected).take_rejected();
            EXPECT_EQ(rejected.rejected(), nullptr);
            ASSERT_TRUE(taken.value_);
            EXPECT_EQ(*taken.value_, 42);
        }
        EXPECT_EQ(destroyed, 1);
        receiver.close();
    }
}

task<void> receive_last(channel_receiver<int>& receiver) {
    const auto value = co_await receiver.receive();
    const auto closed = co_await receiver.receive();
    EXPECT_EQ(value.has_value() ? value.value() : -1, 3);
    EXPECT_EQ(closed.status(), wait_status::closed);
}

ruvia::task<void> receive_one(ruvia::channel_receiver<int>& receiver, int& value) {
    const auto result = co_await receiver.receive();
    if (result.has_value()) {
        value = result.value();
    }
}

task<void> receive_queued_then_stopping(event_loop_attachment& attachment, channel_receiver<int>& receiver) {
    const auto value = co_await receiver.receive();
    asio::post(ruvia::asio_executor(attachment.loop()), [&attachment] {
        attachment.request_stop();
    });
    const auto stopping = co_await receiver.receive();
    EXPECT_EQ(value.has_value() ? value.value() : -1, 9);
    EXPECT_EQ(stopping.status(), wait_status::worker_stopping);
}

task<void> receive_throwing_move(channel_receiver<throwing_move>& receiver) {
    const auto result = co_await receiver.receive({.timeout_ = std::chrono::seconds(1)});
    EXPECT_EQ(result.has_value() ? result.value().value_ : -1, 6);
}

// A receive whose move out of the dequeued slot fails must still release the
// slot: the failed value is lost, later values and closure are unaffected.
task<void> receive_after_move_failure(channel_sender<throwing_move> sender, channel_receiver<throwing_move>& receiver, bool& fail) {
    fail = true;
    EXPECT_THROW(static_cast<void>(co_await receiver.receive()), std::runtime_error);
    fail = false;
    const auto next = co_await receiver.receive();
    sender.close();
    const auto closed = co_await receiver.receive();
    EXPECT_EQ(next.has_value() ? next.value().value_ : -1, 2);
    EXPECT_EQ(closed.status(), wait_status::closed);
}

task<void> receive_after_late_cancellation(channel_receiver<int>& receiver, stop_token first_token, stop_token next_token) {
    const auto first = co_await receiver.receive({.stop_token_ = std::move(first_token)});
    const auto second = co_await receiver.receive({.stop_token_ = std::move(next_token)});
    EXPECT_EQ(first.has_value() ? first.value() : -1, 1);
    EXPECT_EQ(second.has_value() ? second.value() : -1, 2);
}

task<void> record_receive(channel_receiver<int>& receiver, operation_options options, std::optional<wait_status>& status) {
    status = (co_await receiver.receive(std::move(options))).status();
}

channel_receiver<int>::receive_operation cold_receive(const worker_ref& worker, bool buffered, operation_options options = {}) {
    auto [sender, receiver] = make_channel<int>(worker, {.capacity_ = 1});
    if (buffered && !sender.send(42).accepted()) {
        throw std::logic_error("could not queue the cold receive input");
    }
    return receiver.receive(std::move(options));
}

task<void> verify_channel_side_closure(worker_ref worker_value) {
    auto [sender, receiver] = make_channel<int>(worker_value, {.capacity_ = 1});
    EXPECT_TRUE(sender.send(42).accepted());
    auto cold_receive = receiver.receive();
    sender.close();
    const auto buffered = co_await std::move(cold_receive);
    const auto drained = co_await receiver.receive();
    EXPECT_EQ(buffered.has_value() ? buffered.value() : -1, 42);
    EXPECT_EQ(drained.status(), wait_status::closed);

    auto [retired_sender, retired_receiver] = make_channel<int>(worker_value, {.capacity_ = 1});
    EXPECT_TRUE(retired_sender.send(7).accepted());
    auto receive = retired_receiver.receive();
    auto timed_receive = retired_receiver.receive({.timeout_ = std::chrono::seconds(1)});
    retired_sender.close();
    retired_receiver.close();
    retired_receiver.close();
    const auto closed = co_await std::move(receive);
    const auto timed_closed = co_await std::move(timed_receive);
    EXPECT_EQ(closed.status(), wait_status::closed);
    EXPECT_EQ(timed_closed.status(), wait_status::closed);
    EXPECT_EQ(retired_sender.send(8).status(), channel_send_status::closed);
}

task<void> verify_receiver_retirement_after_worker_stop(event_loop_attachment& attachment) {
    const auto loop = attachment.loop();
    auto [sender, receiver] = make_channel<int>(loop.worker(), {.capacity_ = 1});
    EXPECT_TRUE(sender.send(9).accepted());
    auto receive = receiver.receive();
    auto timed_receive = receiver.receive({.timeout_ = std::chrono::seconds(1)});
    receiver.close();
    attachment.request_stop();
    const auto stopping = co_await std::move(receive);
    const auto timed_stopping = co_await std::move(timed_receive);
    EXPECT_EQ(stopping.status(), wait_status::worker_stopping);
    EXPECT_EQ(timed_stopping.status(), wait_status::worker_stopping);
    EXPECT_EQ(sender.send(10).status(), channel_send_status::worker_stopping);
}

struct buffered_payload final {
    explicit buffered_payload(int& destructions) :
        bytes_(1024, 'x'),
        destructions_(&destructions) {}
    buffered_payload(const buffered_payload&) = delete;
    buffered_payload& operator=(const buffered_payload&) = delete;
    buffered_payload(buffered_payload&& other) noexcept :
        bytes_(std::move(other.bytes_)),
        destructions_(std::exchange(other.destructions_, nullptr)) {}
    ~buffered_payload() {
        if (destructions_ != nullptr) {
            ++*destructions_;
        }
    }

    std::string bytes_;
    int* destructions_;
};

task<void> verify_retired_payload_receive(channel_receiver<buffered_payload>::receive_operation receive) {
    const auto result = co_await std::move(receive);
    EXPECT_EQ(result.status(), wait_status::closed);
    EXPECT_FALSE(result.has_value());
}

TEST(Ruvia, channel_retired_receiver_storage_is_released) {
    enum class retirement { absent,
        discarded,
        completed };
    for (const auto mode : {retirement::absent, retirement::discarded, retirement::completed}) {
        SCOPED_TRACE(static_cast<int>(mode));
        handoff_worker host;
        int destructions = 0;
        std::optional<channel_receiver<buffered_payload>::receive_operation> cold;
        {
            auto [sender, receiver] = make_channel<buffered_payload>(host.loop_.worker(), {.capacity_ = 1});
            ASSERT_TRUE(sender.send(buffered_payload(destructions)).accepted());
            if (mode != retirement::absent) {
                cold.emplace(receiver.receive());
            }
            receiver.close();
            // Retirement destroys the buffered value while the sender still holds the state.
            EXPECT_EQ(destructions, 1);
        }
        if (mode == retirement::completed) {
            run_worker_tasks(host.attachment_, verify_retired_payload_receive(std::move(*cold)));
        }
        cold.reset();
        EXPECT_EQ(destructions, 1);
    }
}

struct teardown_payload;

// Endpoint owners a buffered payload can tear down from its destructor.
struct teardown_endpoints final {
    std::unique_ptr<channel_sender<teardown_payload>> sender_;
    std::unique_ptr<channel_receiver<teardown_payload>> receiver_;
    bool armed_{false};
    bool release_endpoints_{false};
    int armed_destructions_{0};
    bool destroying_{false};
    bool nested_destruction_{false};
};

// The defaulted move keeps the endpoint reference in the moved-from source, so
// every payload object a drain retires runs the teardown, moved-from or not.
struct teardown_payload final {
    explicit teardown_payload(teardown_endpoints& endpoints) noexcept :
        endpoints_(&endpoints) {}
    teardown_payload(const teardown_payload&) = delete;
    teardown_payload& operator=(const teardown_payload&) = delete;
    teardown_payload(teardown_payload&&) noexcept = default;
    teardown_payload& operator=(teardown_payload&&) noexcept = default;
    ~teardown_payload() {
        if (!endpoints_->armed_) {
            return;
        }
        ++endpoints_->armed_destructions_;
        const bool was_destroying = std::exchange(endpoints_->destroying_, true);
        endpoints_->nested_destruction_ |= was_destroying;
        if (endpoints_->sender_) {
            endpoints_->sender_->close();
        }
        if (endpoints_->release_endpoints_) {
            endpoints_->receiver_.reset();
            endpoints_->sender_.reset();
        } else {
            endpoints_->receiver_->close();
        }
        endpoints_->destroying_ = was_destroying;
    }

    teardown_endpoints* endpoints_;
};

// Receiver retirement destroys buffered payloads whose destructors reenter the
// channel: closing the sender must not deadlock on the queue lock, and dropping
// every endpoint must not free the state while the drain is still running.
TEST(Ruvia, channel_retired_payload_destructors_can_tear_down_channel) {
    for (const bool release : {false, true}) {
        SCOPED_TRACE(release);
        handoff_worker host;
        teardown_endpoints endpoints;
        endpoints.release_endpoints_ = release;
        auto [sender, receiver] = make_channel<teardown_payload>(host.loop_.worker(), {.capacity_ = 2});
        endpoints.sender_ = std::make_unique<channel_sender<teardown_payload>>(std::move(sender));
        endpoints.receiver_ = std::make_unique<channel_receiver<teardown_payload>>(std::move(receiver));
        ASSERT_TRUE(endpoints.sender_->send(teardown_payload(endpoints)).accepted());
        ASSERT_TRUE(endpoints.sender_->send(teardown_payload(endpoints)).accepted());
        endpoints.armed_ = true;
        endpoints.receiver_->close();
        EXPECT_EQ(endpoints.armed_destructions_, 2);
        EXPECT_FALSE(endpoints.nested_destruction_);
        endpoints.armed_ = false;
        if (release) {
            EXPECT_FALSE(endpoints.sender_);
            EXPECT_FALSE(endpoints.receiver_);
        } else {
            EXPECT_EQ(endpoints.sender_->send(teardown_payload(endpoints)).status(), channel_send_status::closed);
        }
    }
}

task<void> exercise(worker_ref worker_value) {
    {
        ruvia::stop_source source;
        auto [cancel_sender, cancel_receiver] = ruvia::make_channel<int>(worker_value, {.capacity_ = 1});
        std::binary_semaphore receiver_scheduled{0};
        std::thread stopper([&] {
            receiver_scheduled.acquire();
            source.request_stop();
        });
        static_cast<void>(worker_value.post([&receiver_scheduled] {
            receiver_scheduled.release();
        }));
        const auto cancelled = co_await cancel_receiver.receive({.timeout_ = std::chrono::seconds(1), .stop_token_ = source.token()});
        stopper.join();
        EXPECT_EQ(cancelled.status(), wait_status::cancelled);
        if (!cancel_sender.send(5).accepted()) {
            ADD_FAILURE() << "send after cancellation failed";
            co_return;
        }
        const auto recovered = co_await cancel_receiver.receive();
        EXPECT_EQ(recovered.has_value() ? recovered.value() : -1, 5);
    }

    {
        ruvia::stop_source source;
        source.request_stop();
        auto [cancel_sender, cancel_receiver] = ruvia::make_channel<int>(worker_value, {.capacity_ = 1});
        const auto cancelled = co_await cancel_receiver.receive({.stop_token_ = source.token()});
        EXPECT_EQ(cancelled.status(), wait_status::cancelled);
    }

    {
        ruvia::stop_source source;
        ruvia::stop_source next_source;
        auto [late_sender, late_receiver] = ruvia::make_channel<int>(worker_value, {.capacity_ = 1});
        task_scope scope(worker_value);
        scope.spawn(receive_after_late_cancellation(late_receiver, source.token(), next_source.token()));
        if (!late_sender.send(1).accepted()) {
            ADD_FAILURE() << "first send failed";
            late_receiver.close();
            co_await scope.join();
            co_return;
        }
        source.request_stop();
        static_cast<void>(worker_value.post([&late_sender] {
            if (!late_sender.send(2).accepted()) {
                std::terminate();
            }
        }));
        co_await scope.join();
    }

    {
        auto [sender, receiver] = ruvia::make_channel<int>(worker_value, {.capacity_ = 1});
        int delivered = 0;
        ruvia::task_scope scope(worker_value);
        scope.spawn(receive_one(receiver, delivered));
        const bool first_sent = sender.send(1).accepted();
        const bool second_sent = sender.send(2).accepted();
        const auto full = sender.send(3);
        sender.close();
        co_await scope.join();
        const auto buffered = co_await receiver.receive();
        EXPECT_TRUE(first_sent);
        EXPECT_TRUE(second_sent);
        EXPECT_EQ(full.status(), channel_send_status::full);
        EXPECT_EQ(delivered, 1);
        EXPECT_EQ(buffered.has_value() ? buffered.value() : -1, 2);
    }

    {
        ruvia::stop_source source;
        auto [same_stack_sender, same_stack_receiver] = ruvia::make_channel<int>(worker_value, {.capacity_ = 1});
        std::optional<wait_status> status;
        task_scope scope(worker_value);
        scope.spawn(record_receive(same_stack_receiver, {.stop_token_ = source.token()}, status));
        source.request_stop();
        if (!same_stack_sender.send(77).accepted()) {
            ADD_FAILURE() << "same-stack send failed";
            same_stack_receiver.close();
            co_await scope.join();
            co_return;
        }
        co_await scope.join();
        const auto queued = co_await same_stack_receiver.receive();
        EXPECT_EQ(status, wait_status::cancelled);
        EXPECT_EQ(queued.has_value() ? queued.value() : -1, 77);
    }
    {
        auto [close_sender, close_receiver] = ruvia::make_channel<int>(worker_value, {.capacity_ = 1});
        std::array<std::optional<wait_status>, 2> statuses;
        task_scope scope(worker_value);
        for (auto& status : statuses) {
            scope.spawn(record_receive(close_receiver, {.timeout_ = std::chrono::seconds(1)}, status));
        }
        close_receiver.close();
        co_await scope.join();
        EXPECT_EQ(statuses[0], wait_status::closed);
        EXPECT_EQ(statuses[1], wait_status::closed);
        EXPECT_EQ(close_sender.send(7).status(), channel_send_status::closed);
    }

    auto [sender, receiver] = make_channel<int>(worker_value, {.capacity_ = 2});
    auto active_receiver = std::move(receiver);
    const auto send1 = sender.send(1);
    const auto send2 = sender.send(2);
    const auto send3 = sender.send(99);
    EXPECT_EQ(send3.status(), channel_send_status::full);
    EXPECT_EQ(send3.rejected() ? *send3.rejected() : -1, 99);
    if (!send1.accepted() || !send2.accepted()) {
        ADD_FAILURE() << "failed to fill both slots";
        co_return;
    }

    const auto first = co_await active_receiver.receive();
    const auto second = co_await active_receiver.receive();
    EXPECT_EQ(first.has_value() ? first.value() : -1, 1);
    EXPECT_EQ(second.has_value() ? second.value() : -1, 2);
    EXPECT_EQ((co_await active_receiver.receive({.timeout_ = std::chrono::milliseconds(1)})).status(), wait_status::timed_out);
    EXPECT_EQ((co_await active_receiver.receive({.timeout_ = operation_timeout(std::chrono::steady_clock::time_point{})})).status(), wait_status::timed_out);
    EXPECT_EQ((co_await active_receiver.receive({.timeout_ = operation_timeout(std::chrono::steady_clock::now() + std::chrono::milliseconds(1))})).status(), wait_status::timed_out);
    EXPECT_THROW(static_cast<void>(active_receiver.receive({.timeout_ = std::chrono::milliseconds(-1)})), std::invalid_argument);

    task_scope scope(worker_value);
    scope.spawn(receive_last(active_receiver));
    EXPECT_TRUE(sender.send(3).accepted());
    sender.close();
    co_await scope.join();
    const auto closed_send = sender.send(4);
    EXPECT_EQ(closed_send.status(), channel_send_status::closed);
    EXPECT_EQ(closed_send.rejected() ? *closed_send.rejected() : -1, 4);
}

struct reentrant_payload final {
    int value_;
    ruvia::move_only_function<void()>* on_move_;
    ruvia::move_only_function<void()>* on_destroy_;

    reentrant_payload(int value, ruvia::move_only_function<void()>& on_move, ruvia::move_only_function<void()>& on_destroy) :
        value_(value),
        on_move_(&on_move),
        on_destroy_(&on_destroy) {}
    reentrant_payload(const reentrant_payload&) = delete;
    reentrant_payload(reentrant_payload&& other) :
        value_(std::exchange(other.value_, 0)),
        on_move_(other.on_move_),
        on_destroy_(other.on_destroy_) {
        if (*on_move_) {
            auto callback = std::move(*on_move_);
            *on_move_ = {};
            callback();
        }
    }
    ~reentrant_payload() {
        if (*on_destroy_) {
            auto callback = std::move(*on_destroy_);
            *on_destroy_ = {};
            callback();
        }
    }
};

task<void> verify_reentrant_receive(channel_receiver<reentrant_payload>& receiver) {
    const auto first = co_await receiver.receive();
    const auto second = co_await receiver.receive();
    const auto closed = co_await receiver.receive();
    EXPECT_EQ(first.has_value() ? first.value().value_ : -1, 1);
    EXPECT_EQ(second.has_value() ? second.value().value_ : -1, 2);
    EXPECT_EQ(closed.status(), wait_status::closed);
}

TEST(Ruvia, channel_reentrant_payload_moves_and_destruction) {
    handoff_worker host;
    {
        auto [sender, receiver] = make_channel<reentrant_payload>(host.loop_.worker(), {.capacity_ = 1});
        bounded_reentrant_close move_close([&sender] {
            sender.close();
        });
        move_only_function<void()> on_move = [&move_close] {
            move_close.invoke();
        };
        move_only_function<void()> on_destroy;
        const auto result = sender.send(reentrant_payload(42, on_move, on_destroy));
        EXPECT_EQ(result.status(), channel_send_status::closed);
        EXPECT_EQ(result.rejected() ? result.rejected()->value_ : -1, 42);
        EXPECT_TRUE(move_close.join());
        receiver.close();
    }
    {
        auto [sender, receiver] = make_channel<reentrant_payload>(host.loop_.worker(), {.capacity_ = 2});
        const auto close = [&sender] {
            sender.close();
        };
        bounded_reentrant_close move_close(close);
        bounded_reentrant_close destroy_close(close);
        move_only_function<void()> on_move;
        move_only_function<void()> on_destroy;
        EXPECT_TRUE(sender.send(reentrant_payload(1, on_move, on_destroy)).accepted());
        EXPECT_TRUE(sender.send(reentrant_payload(2, on_move, on_destroy)).accepted());
        on_move = [&move_close] {
            move_close.invoke();
        };
        on_destroy = [&destroy_close] {
            destroy_close.invoke();
        };
        run_worker_tasks(host.attachment_, verify_reentrant_receive(receiver));
        EXPECT_FALSE(on_move);
        EXPECT_FALSE(on_destroy);
        EXPECT_TRUE(move_close.join());
        EXPECT_TRUE(destroy_close.join());
    }
}

task<void> verify_commit_order(channel_receiver<reentrant_payload>& receiver) {
    const auto first = co_await receiver.receive();
    const auto second = co_await receiver.receive();
    EXPECT_EQ(first.has_value() ? first.value().value_ : -1, 2);
    EXPECT_EQ(second.has_value() ? second.value().value_ : -1, 1);
}

TEST(Ruvia, channel_send_reservation_does_not_block_other_producers) {
    handoff_worker host;
    auto [sender, receiver] = make_channel<reentrant_payload>(host.loop_.worker(), {.capacity_ = 2});
    std::binary_semaphore entered{0};
    std::binary_semaphore proceed{0};
    std::binary_semaphore second_completed{0};
    ruvia::move_only_function<void()> first_move = [&] {
        entered.release();
        proceed.acquire();
    };
    ruvia::move_only_function<void()> no_move;
    ruvia::move_only_function<void()> no_destroy;
    bool first_sent = false;
    std::thread producer([&] {
        first_sent = sender.send(reentrant_payload(1, first_move, no_destroy)).accepted();
    });
    entered.acquire();
    bool second_sent = false;
    std::thread second_producer([&] {
        second_sent = sender.send(reentrant_payload(2, no_move, no_destroy)).accepted();
        second_completed.release();
    });
    const bool concurrent = second_completed.try_acquire_for(std::chrono::milliseconds(300));
    proceed.release();
    producer.join();
    second_producer.join();
    sender.close();
    run_worker_tasks(host.attachment_, verify_commit_order(receiver));
    receiver.close();
    EXPECT_TRUE(first_sent);
    EXPECT_TRUE(second_sent);
    EXPECT_TRUE(concurrent);
}

task<void> verify_send_wait_admission(worker_ref worker) {
    auto [sender, receiver] = make_channel<int>(worker, {.capacity_ = 1});
    EXPECT_TRUE((co_await sender.send_wait(1)).accepted());
    EXPECT_EQ(sender.send(9).status(), channel_send_status::full);

    // Waiting senders take released slots in FIFO order.
    std::array<std::optional<channel_send_status>, 2> statuses;
    task_scope scope(worker);
    int value = 2;
    for (auto& status : statuses) {
        scope.spawn([](channel_sender<int> tx, int item, std::optional<channel_send_status>& out) -> task<void> {
            out = (co_await tx.send_wait(std::move(item))).status();
        }(sender, value++, status));
    }
    for (const int expected : {1, 2, 3}) {
        const auto received = co_await receiver.receive({.timeout_ = std::chrono::seconds(30)});
        EXPECT_EQ(received.has_value() ? received.value() : -1, expected);
    }
    co_await scope.join();
    EXPECT_EQ(statuses[0], channel_send_status::sent);
    EXPECT_EQ(statuses[1], channel_send_status::sent);
}

ruvia::task<void> verify_close_drains_accepted_move_only_values(ruvia::worker_ref worker_value) {
    using value_type = std::unique_ptr<int>;
    auto [sender, receiver] = ruvia::make_channel<value_type>(worker_value, {.capacity_ = 2});
    auto first = std::make_unique<int>(1);
    auto second = std::make_unique<int>(2);
    auto third = std::make_unique<int>(3);
    auto fourth = std::make_unique<int>(4);
    const auto* first_identity = first.get();
    const auto* second_identity = second.get();
    const auto* third_identity = third.get();
    const auto* fourth_identity = fourth.get();

    const ruvia::operation_options bounds{.timeout_ = std::chrono::seconds(1)};
    std::optional<ruvia::wait_result<value_type>> handed_off;
    std::optional<ruvia::channel_send_result<value_type>> rejected;
    ruvia::task_scope scope(worker_value);
    scope.spawn([](auto& rx, auto options, auto& result) -> ruvia::task<void> {
        result.emplace(co_await rx.receive(options));
    }(receiver, bounds, handed_off));

    // The first send claims the suspended receiver; the next two fill the
    // buffer before that receiver can resume. The fourth must wait for space.
    EXPECT_TRUE(sender.send(std::move(first)).accepted());
    EXPECT_TRUE(sender.send(std::move(second)).accepted());
    EXPECT_TRUE(sender.send(std::move(third)).accepted());
    scope.spawn([](const auto& tx, auto value, auto options, auto& result) -> ruvia::task<void> {
        result.emplace(co_await tx.send_wait(std::move(value), options));
    }(sender, std::move(fourth), bounds, rejected));
    EXPECT_FALSE(handed_off.has_value());
    EXPECT_FALSE(rejected.has_value());
    sender.close();
    sender = {};
    co_await scope.join();

    if (handed_off && handed_off->has_value()) {
        EXPECT_EQ(std::move(*handed_off).take_value().get(), first_identity);
    } else {
        ADD_FAILURE() << "close lost a value already assigned to the receiver";
    }
    if (rejected && rejected->status() == ruvia::channel_send_status::closed) {
        EXPECT_EQ(std::move(*rejected).take_rejected().get(), fourth_identity);
    } else {
        ADD_FAILURE() << "close did not reject the waiting send";
    }

    // Use an expired deadline so a missing value or closure cannot hang.
    // Already queued values must still take precedence and drain in FIFO order.
    const ruvia::operation_options immediate{.timeout_ = ruvia::operation_timeout(std::chrono::steady_clock::time_point{})};
    for (const auto* expected : {second_identity, third_identity}) {
        auto buffered = co_await receiver.receive(immediate);
        if (buffered.has_value()) {
            EXPECT_EQ(std::move(buffered).take_value().get(), expected);
        } else {
            ADD_FAILURE() << "close lost a buffered value";
        }
    }
    EXPECT_EQ((co_await receiver.receive(immediate)).status(), ruvia::wait_status::closed);
}

ruvia::task<void> verify_close_or_release_with_pending_receive(ruvia::worker_ref worker_value, bool explicit_close) {
    auto [sender, receiver] = ruvia::make_channel<int>(worker_value, {.capacity_ = 1});
    bool waiting = false;
    std::optional<ruvia::wait_status> status;
    ruvia::task_scope scope(worker_value);
    scope.spawn([](auto& rx, auto token, bool& is_waiting, auto& received_status) -> ruvia::task<void> {
        is_waiting = true;
        received_status = (co_await rx.receive({.timeout_ = std::chrono::seconds(1), .stop_token_ = std::move(token)})).status();
    }(receiver, scope.token(), waiting, status));
    EXPECT_TRUE(waiting);
    EXPECT_FALSE(status.has_value());

    if (explicit_close) {
        sender.close();
    }
    sender = {};
    if (!explicit_close) {
        // Dropping the final sender is not close(). Cancel and join the
        // suspended receive instead of abandoning its coroutine frame.
        scope.request_stop();
    }
    co_await scope.join();
    EXPECT_EQ(status, explicit_close ? ruvia::wait_status::closed : ruvia::wait_status::cancelled);
}

ruvia::task<void> verify_buffered_receive_and_send_wait_cancellation(ruvia::worker_ref worker) {
    using value_type = std::unique_ptr<int>;
    using ruvia::channel_send_status;
    using ruvia::wait_status;
    for (const bool stop_before_admission : {true, false}) {
        SCOPED_TRACE(stop_before_admission ? "stop before slot reservation" : "stop after slot reservation");
        auto [sender, receiver] = ruvia::make_channel<value_type>(worker, {.capacity_ = 2});
        auto first_payload = std::make_unique<int>(1);
        auto buffered_payload = std::make_unique<int>(2);
        auto stopped_payload = std::make_unique<int>(3);
        auto next_payload = std::make_unique<int>(4);
        const auto* first_identity = first_payload.get();
        const auto* buffered_identity = buffered_payload.get();
        const auto* stopped_identity = stopped_payload.get();
        const auto* next_identity = next_payload.get();
        if (!sender.send(std::move(first_payload)).accepted() || !sender.send(std::move(buffered_payload)).accepted()) {
            ADD_FAILURE() << "could not fill the channel";
            co_return;
        }
        ruvia::stop_source receive_stop;
        receive_stop.request_stop();
        ruvia::stop_source send_stop;
        const ruvia::operation_options bounds{.timeout_ = std::chrono::seconds(1)};
        std::optional<ruvia::channel_send_result<value_type>> stopped_send;
        std::optional<channel_send_status> next_send;
        int next_completions = 0;
        ruvia::task_scope scope(worker);
        scope.spawn([](const auto& tx, auto value, auto options, auto& outcome) -> ruvia::task<void> {
            outcome.emplace(co_await tx.send_wait(std::move(value), std::move(options)));
        }(sender, std::move(stopped_payload), ruvia::operation_options{.timeout_ = bounds.timeout_, .stop_token_ = send_stop.token()}, stopped_send));
        scope.spawn([](const auto& tx, auto value, auto options, auto& status, int& completions) -> ruvia::task<void> {
            status = (co_await tx.send_wait(std::move(value), options)).status();
            ++completions;
        }(sender, std::move(next_payload), bounds, next_send, next_completions));
        EXPECT_FALSE(stopped_send.has_value());
        EXPECT_FALSE(next_send.has_value());

        if (stop_before_admission) {
            send_stop.request_stop();
        }
        // A buffered value wins over an already stopped receive token. The
        // released slot admits a waiting sender, but cannot resume it inline.
        const auto first = co_await receiver.receive({.stop_token_ = receive_stop.token()});
        EXPECT_EQ(first.has_value() ? first.value().get() : nullptr, first_identity);
        EXPECT_FALSE(stopped_send.has_value());
        if (!stop_before_admission) {
            send_stop.request_stop();
        }
        const auto buffered = co_await receiver.receive({.stop_token_ = receive_stop.token()});
        EXPECT_EQ(buffered.has_value() ? buffered.value().get() : nullptr, buffered_identity);

        if (!stop_before_admission) {
            const auto admitted = co_await receiver.receive(bounds);
            EXPECT_EQ(admitted.has_value() ? admitted.value().get() : nullptr, stopped_identity);
        }
        const auto next = co_await receiver.receive(bounds);
        EXPECT_EQ(next.has_value() ? next.value().get() : nullptr, next_identity);
        co_await scope.join();

        EXPECT_TRUE(stopped_send && stopped_send->status() == (stop_before_admission ? channel_send_status::cancelled : channel_send_status::sent));
        if (stop_before_admission) {
            if (stopped_send && stopped_send->rejected()) {
                EXPECT_EQ(std::move(*stopped_send).take_rejected().get(), stopped_identity);
            } else {
                ADD_FAILURE() << "cancelled send did not return its payload";
            }
        }
        EXPECT_EQ(next_send, channel_send_status::sent);
        EXPECT_EQ(next_completions, 1);
        EXPECT_EQ((co_await receiver.receive({.stop_token_ = receive_stop.token()})).status(), wait_status::cancelled);
    }
}

ruvia::task<void> verify_send_wait_expires_before_capacity_is_released(ruvia::worker_ref worker_value) {
    using value_type = std::unique_ptr<int>;
    using ruvia::channel_send_status;
    constexpr auto timeout = std::chrono::milliseconds(50);
    auto [sender, receiver] = ruvia::make_channel<value_type>(worker_value, {.capacity_ = 1});
    if (!sender.send(std::make_unique<int>(1)).accepted()) {
        ADD_FAILURE() << "could not fill the channel";
        co_return;
    }
    std::optional<ruvia::channel_send_result<value_type>> expired;
    std::optional<channel_send_status> next_status;
    ruvia::task_scope scope(worker_value);
    scope.spawn([](ruvia::channel_sender<value_type> s, auto& result, auto delay) -> ruvia::task<void> {
        result.emplace(co_await s.send_wait(std::make_unique<int>(2), {.timeout_ = delay}));
    }(sender, expired, timeout));
    scope.spawn([](ruvia::channel_sender<value_type> s, auto& status) -> ruvia::task<void> {
        status = (co_await s.send_wait(std::make_unique<int>(3))).status();
    }(sender, next_status));
    EXPECT_FALSE(expired.has_value());
    EXPECT_FALSE(next_status.has_value());

    // Release capacity in this turn after the deadline, before the worker
    // can dispatch the expired sender's timer.
    std::this_thread::sleep_for(timeout);
    const auto first = co_await receiver.receive();
    const auto second = co_await receiver.receive({.timeout_ = std::chrono::seconds(1)});
    sender.close();
    co_await scope.join();
    const auto closed = co_await receiver.receive();

    EXPECT_EQ(first.status(), ruvia::wait_status::value);
    if (first.has_value()) {
        EXPECT_EQ(*first.value(), 1);
    }
    EXPECT_EQ(second.status(), ruvia::wait_status::value);
    if (second.has_value()) {
        EXPECT_EQ(*second.value(), 3);
    }
    EXPECT_EQ(next_status, channel_send_status::sent);
    EXPECT_EQ(closed.status(), ruvia::wait_status::closed);
    if (!expired || expired->status() != channel_send_status::timed_out) {
        ADD_FAILURE() << "pending send did not time out";
        co_return;
    }
    auto returned = std::move(*expired).take_rejected();
    EXPECT_NE(returned, nullptr);
    if (returned != nullptr) {
        EXPECT_EQ(*returned, 2);
    }
}

enum class send_wait_release_order : std::uint8_t { stop_before_release,
    deadline_before_release,
    stop_after_release };

ruvia::task<void> verify_send_wait_release_before_suspend(ruvia::worker_ref worker, send_wait_release_order order) {
    using ruvia::channel_send_status;
    using value_type = std::unique_ptr<int>;
    const bool expires = order == send_wait_release_order::deadline_before_release;
    const bool release_first = order == send_wait_release_order::stop_after_release;
    SCOPED_TRACE(expires ? "deadline before release" : release_first ? "foreign stop after release"
                                                                     : "foreign stop before release");

    auto [sender, receiver] = ruvia::make_channel<value_type>(worker, {.capacity_ = 1});
    if (!sender.send(std::make_unique<int>(1)).accepted()) {
        ADD_FAILURE() << "could not fill the channel";
        co_return;
    }
    std::optional<ruvia::stop_source> stop;
    ruvia::operation_options options;
    const auto deadline = expires ? std::chrono::steady_clock::now() + std::chrono::milliseconds(50) : std::chrono::steady_clock::time_point{};
    if (expires) {
        options.timeout_ = ruvia::operation_timeout(deadline);
    } else {
        options.stop_token_ = stop.emplace().token();
    }

    auto value = std::make_unique<int>(2);
    const auto* identity = value.get();
    auto original = sender.send_wait(std::move(value), std::move(options));
    auto pending = std::move(original);
    if (pending.await_ready()) {
        ADD_FAILURE() << "send did not have to wait for capacity";
        co_return;
    }

    // Free capacity before the sender can register a callback, arm its timer,
    // or publish a continuation. Only a bound that ends before admission wins.
    const auto request_stop = [&stop] {
        std::thread(&ruvia::stop_source::request_stop, std::addressof(*stop)).join();
    };
    if (expires) {
        std::this_thread::sleep_until(deadline);
    } else if (!release_first) {
        request_stop();
    }
    const auto buffered = co_await receiver.receive({.timeout_ = std::chrono::seconds(1)});
    EXPECT_EQ(buffered.has_value() && buffered.value() ? *buffered.value() : -1, 1);
    if (release_first) {
        request_stop();
    }

    if (pending.await_suspend(std::noop_coroutine())) {
        ADD_FAILURE() << "releasing capacity did not resolve the send";
        sender.close();
        static_cast<void>(pending.await_resume());
        co_return;
    }
    auto outcome = pending.await_resume();
    const auto expected = expires ? channel_send_status::timed_out : release_first ? channel_send_status::sent
                                                                                   : channel_send_status::cancelled;
    EXPECT_EQ(outcome.status(), expected);
    value_type returned;
    if (release_first) {
        const auto delivered = co_await receiver.receive({.timeout_ = std::chrono::seconds(1)});
        EXPECT_EQ(delivered.has_value() ? delivered.value().get() : nullptr, identity);
    } else if (const auto* rejected = outcome.rejected(); rejected != nullptr) {
        EXPECT_EQ(rejected->get(), identity);
        returned = std::move(outcome).take_rejected();
        EXPECT_EQ(returned.get(), identity);
        EXPECT_EQ(outcome.rejected(), nullptr);
    } else {
        ADD_FAILURE() << "failed send did not return its original payload";
    }

    EXPECT_TRUE(sender.send(std::make_unique<int>(3)).accepted());
    sender.close();
    const auto recovered = co_await receiver.receive();
    EXPECT_EQ(recovered.has_value() && recovered.value() ? *recovered.value() : -1, 3);
    EXPECT_EQ((co_await receiver.receive()).status(), ruvia::wait_status::closed);
}

ruvia::task<void> verify_receive_expires_before_new_publication(ruvia::worker_ref worker_value) {
    using value_type = std::unique_ptr<int>;
    auto [sender, receiver] = ruvia::make_channel<value_type>(worker_value, {.capacity_ = 1});
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
    std::optional<ruvia::wait_status> expired;
    ruvia::task_scope scope(worker_value);
    scope.spawn([](ruvia::channel_receiver<value_type>& rx, auto stop_at, auto& status) -> ruvia::task<void> {
        status = (co_await rx.receive({.timeout_ = ruvia::operation_timeout(stop_at)})).status();
    }(receiver, deadline, expired));
    EXPECT_FALSE(expired.has_value());

    // Publish on this worker after the bound, before its timer can run.
    std::this_thread::sleep_until(deadline);
    EXPECT_EQ(sender.send(std::make_unique<int>(42)).status(), ruvia::channel_send_status::sent);
    sender.close();
    co_await scope.join();

    EXPECT_EQ(expired, ruvia::wait_status::timed_out);
    const auto received = co_await receiver.receive();
    EXPECT_EQ(received.has_value() && received.value() ? *received.value() : -1, 42);
    EXPECT_EQ((co_await receiver.receive()).status(), ruvia::wait_status::closed);
}

ruvia::task<void> verify_channel_waits_expire_before_close(ruvia::worker_ref worker_value, bool retire_receiver) {
    auto [empty_sender, empty_receiver] = ruvia::make_channel<int>(worker_value, {.capacity_ = 1});
    auto [full_sender, full_receiver] = ruvia::make_channel<int>(worker_value, {.capacity_ = 1});
    if (!full_sender.send(1).accepted()) {
        ADD_FAILURE() << "could not fill the channel";
        co_return;
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
    const ruvia::operation_options options{.timeout_ = ruvia::operation_timeout(deadline)};
    std::optional<ruvia::wait_status> received;
    std::optional<ruvia::channel_send_result<int>> sent;
    ruvia::task_scope scope(worker_value);
    scope.spawn([](auto& rx, auto bounds, auto& status) -> ruvia::task<void> {
        status = (co_await rx.receive(bounds)).status();
    }(empty_receiver, options, received));
    scope.spawn([](const auto& tx, auto bounds, auto& result) -> ruvia::task<void> {
        result.emplace(co_await tx.send_wait(2, bounds));
    }(full_sender, options, sent));
    EXPECT_FALSE(received);
    EXPECT_FALSE(sent);

    // Close in the same turn, after the deadline but before either timer runs.
    std::this_thread::sleep_until(deadline);
    if (retire_receiver) {
        empty_receiver.close();
        full_receiver.close();
    } else {
        empty_sender.close();
        full_sender.close();
    }
    co_await scope.join();

    EXPECT_EQ(received, ruvia::wait_status::timed_out);
    EXPECT_EQ((co_await empty_receiver.receive()).status(), ruvia::wait_status::closed);
    EXPECT_TRUE(sent && sent->status() == ruvia::channel_send_status::timed_out);
    EXPECT_EQ(sent && sent->rejected() ? *sent->rejected() : -1, 2);
    if (!retire_receiver) {
        const auto buffered = co_await full_receiver.receive(options);
        EXPECT_EQ(buffered.has_value() ? buffered.value() : -1, 1);
    }
    EXPECT_EQ((co_await full_receiver.receive()).status(), ruvia::wait_status::closed);
}

ruvia::task<void> verify_send_wait_survives_payload_move_failure(ruvia::worker_ref worker_value) {
    bool fail = false;
    auto [sender, receiver] = make_channel<throwing_move>(worker_value, {.capacity_ = 1});
    auto operation = sender.send_wait(throwing_move(42, fail));
    fail = true;
    EXPECT_THROW(static_cast<void>(decltype(operation)(std::move(operation))), std::runtime_error);
    fail = false;

    auto transferred = std::move(operation);
    EXPECT_THROW(static_cast<void>(operation.await_ready()), std::logic_error);
    const auto sent = co_await std::move(transferred);
    EXPECT_EQ(sent.status(), ruvia::channel_send_status::sent);
    if (sent.accepted()) {
        const auto received = co_await receiver.receive({.timeout_ = std::chrono::seconds(1)});
        EXPECT_EQ(received.has_value() ? received.value().value_ : -1, 42);
    }
}

task<void> verify_send_wait_returns_undelivered_values(worker_ref worker_value) {
    using value_type = std::unique_ptr<int>;
    const auto returned = [](channel_send_result<value_type>& result, channel_send_status status, int expected) {
        SCOPED_TRACE(expected);
        EXPECT_EQ(result.status(), status);
        ASSERT_NE(result.rejected(), nullptr);
        const auto value = std::move(result).take_rejected();
        ASSERT_NE(value, nullptr);
        EXPECT_EQ(*value, expected);
    };
    auto [sender, receiver] = ruvia::make_channel<value_type>(worker_value, {.capacity_ = 1});
    ruvia::stop_source stopped;
    stopped.request_stop();
    auto cancelled_empty = co_await sender.send_wait(std::make_unique<int>(7), {.stop_token_ = stopped.token()});
    auto expired_empty = co_await sender.send_wait(std::make_unique<int>(8), {.timeout_ = ruvia::operation_timeout(std::chrono::steady_clock::time_point{})});
    returned(cancelled_empty, channel_send_status::cancelled, 7);
    returned(expired_empty, channel_send_status::timed_out, 8);
    EXPECT_TRUE(sender.send(std::make_unique<int>(0)).accepted());
    auto timed = co_await sender.send_wait(std::make_unique<int>(1), {.timeout_ = std::chrono::milliseconds(5)});
    auto passed = co_await sender.send_wait(std::make_unique<int>(2), {.timeout_ = ruvia::operation_timeout(std::chrono::steady_clock::time_point{})});
    auto already_cancelled = co_await sender.send_wait(std::make_unique<int>(3), {.stop_token_ = stopped.token()});
    ruvia::stop_source later;
    static_cast<void>(worker_value.post([&later] {
        later.request_stop();
    }));
    auto cancelled = co_await sender.send_wait(std::make_unique<int>(4), {.stop_token_ = later.token()});
    const ruvia::channel_sender<value_type> unbound_sender;
    auto unbound = co_await unbound_sender.send_wait(std::make_unique<int>(5));
    static_cast<void>(worker_value.post([&sender] {
        sender.close();
    }));
    auto closed = co_await sender.send_wait(std::make_unique<int>(6));
    // The buffered value still drains after closure.
    auto drained = co_await receiver.receive({.timeout_ = ruvia::operation_timeout(std::chrono::steady_clock::time_point{}), .stop_token_ = stopped.token()});
    returned(timed, channel_send_status::timed_out, 1);
    returned(passed, channel_send_status::timed_out, 2);
    returned(already_cancelled, channel_send_status::cancelled, 3);
    returned(cancelled, channel_send_status::cancelled, 4);
    returned(unbound, channel_send_status::closed, 5);
    returned(closed, channel_send_status::closed, 6);
    EXPECT_EQ(drained.has_value() && drained.value() ? *drained.value() : -1, 0);
}

task<void> verify_send_wait_observes_worker_stop(event_loop_attachment& attachment, worker_ref worker_value) {
    auto [sender, receiver] = make_channel<int>(worker_value, {.capacity_ = 1});
    EXPECT_TRUE(sender.send(0).accepted());
    static_cast<void>(worker_value.post([&attachment] {
        attachment.request_stop();
    }));
    auto stopping = co_await sender.send_wait(7);
    EXPECT_EQ(stopping.status(), channel_send_status::worker_stopping);
    EXPECT_EQ(stopping.rejected() ? *stopping.rejected() : -1, 7);
}

TEST(Ruvia, channel_lifecycle) {
    {
        handoff_worker host;
        const auto worker = host.loop_.worker();
        const operation_options timed{.timeout_ = std::chrono::seconds(1)};
        std::array empty{cold_receive(worker, false), cold_receive(worker, false, timed)};
        std::array buffered{cold_receive(worker, true), cold_receive(worker, true, timed)};
        run_worker_tasks(host.attachment_, exercise(worker), verify_cold_waits(std::move(empty)),
            verify_cold_waits(std::move(buffered)), verify_channel_side_closure(worker));
    }
    {
        handoff_worker host;
        run_worker_tasks(host.attachment_, verify_receiver_retirement_after_worker_stop(host.attachment_));
    }
    {
        handoff_worker host;
        const auto worker = host.loop_.worker();
        auto [sender, receiver] = make_channel<int>(worker, {.capacity_ = 1});
        channel_sender<int> empty_sender;
        ASSERT_FALSE(empty_sender.valid());
        ASSERT_TRUE(sender.valid());
        ASSERT_TRUE(receiver.valid());
        auto [cap_sender, cap_receiver] = make_channel<int>(worker, {.capacity_ = 2});
        ASSERT_TRUE(cap_sender.valid());
        ASSERT_TRUE(cap_receiver.valid());
        cap_receiver.close();
        ASSERT_TRUE(sender.send(9).accepted());
        run_worker_tasks(host.attachment_, receive_queued_then_stopping(host.attachment_, receiver));
        sender.close();
        const auto stopping = sender.send(10);
        EXPECT_EQ(stopping.status(), channel_send_status::worker_stopping);
        EXPECT_EQ(stopping.rejected() ? *stopping.rejected() : -1, 10);
    }
    {
        handoff_worker host;
        bool fail = true;
        bool move_failed = false;
        bool recovered_send = false;
        auto [sender, receiver] = make_channel<throwing_move>(host.loop_.worker(), {.capacity_ = 1});
        std::binary_semaphore receiver_scheduled{0};
        asio::post(host.io_, [&receiver_scheduled] {
            receiver_scheduled.release();
        });
        std::jthread sending_thread([&] {
            receiver_scheduled.acquire();
            try {
                static_cast<void>(sender.send(throwing_move(5, fail)));
            } catch (const std::runtime_error&) {
                move_failed = true;
            }
            fail = false;
            recovered_send = sender.send(throwing_move(6, fail)).accepted();
        });
        run_worker_tasks(host.attachment_, receive_throwing_move(receiver));
        sending_thread.join();
        sender.close();
        EXPECT_TRUE(move_failed);
        EXPECT_TRUE(recovered_send);
    }
    {
        handoff_worker host;
        bool fail = false;
        auto [sender, receiver] = make_channel<throwing_move>(host.loop_.worker(), {.capacity_ = 2});
        ASSERT_TRUE(sender.send(throwing_move(1, fail)).accepted());
        ASSERT_TRUE(sender.send(throwing_move(2, fail)).accepted());
        run_worker_tasks(host.attachment_, receive_after_move_failure(std::move(sender), receiver, fail));
    }
}

}  // namespace ruvia::test::channel_tests

TEST(Ruvia, channel_send_pins_state_during_reentrant_rebinding) {
    using namespace ruvia::test::channel_tests;
    for (const bool fail_move : {false, true}) {
        SCOPED_TRACE(fail_move);
        asio::io_context io;
        auto attachment = ruvia::event_loop_attachment(io, {.queue_capacity_ = 8});
        const auto worker_loop_8 = attachment.loop();
        auto [sender, receiver] = ruvia::make_channel<reentrant_payload>(worker_loop_8.worker(), {.capacity_ = 1});
        std::optional<ruvia::channel_receiver<reentrant_payload>> owner(std::move(receiver));
        owner->close();
        bool state_pinned = false;
        ruvia::move_only_function<void()> on_move = [&] {
            owner.reset();
            sender = {};
            state_pinned = !owner.has_value() && !sender.valid();
            if (fail_move) {
                throw std::runtime_error("requested move failure");
            }
        };
        ruvia::move_only_function<void()> on_destroy;

        if (fail_move) {
            EXPECT_THROW(static_cast<void>(sender.send(reentrant_payload(42, on_move, on_destroy))), std::runtime_error);
        } else {
            const auto result = sender.send(reentrant_payload(42, on_move, on_destroy));
            EXPECT_EQ(result.status(), ruvia::channel_send_status::closed);
            ASSERT_NE(result.rejected(), nullptr);
            EXPECT_EQ(result.rejected()->value_, 42);
        }
        EXPECT_TRUE(state_pinned);
        EXPECT_FALSE(sender.valid());
    }
}

TEST(Ruvia, channel_treats_empty_callable_as_payload) {
    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    const auto exercise = [](const ruvia::worker_ref& worker) -> ruvia::task<void> {
        using payload_type = ruvia::move_only_function<void()>;
        using ruvia::channel_send_status;
        const auto expect_rejected = [](ruvia::channel_send_result<payload_type> result, channel_send_status status) {
            EXPECT_EQ(result.status(), status);
            ASSERT_NE(result.rejected(), nullptr);
            EXPECT_FALSE(std::move(result).take_rejected());
        };

        auto [sender, receiver] = ruvia::make_channel<payload_type>(worker, {.capacity_ = 1});
        EXPECT_TRUE(sender.send(payload_type{}).accepted());
        expect_rejected(sender.send(payload_type{}), channel_send_status::full);

        ruvia::stop_source stop;
        stop.request_stop();
        expect_rejected(co_await sender.send_wait(payload_type{}, {.stop_token_ = stop.token()}), channel_send_status::cancelled);

        sender.close();
        expect_rejected(sender.send(payload_type{}), channel_send_status::closed);
        const auto buffered = co_await receiver.receive();
        EXPECT_EQ(buffered.status(), ruvia::wait_status::value);
        if (buffered.has_value()) {
            EXPECT_FALSE(buffered.value());
        }
        EXPECT_EQ((co_await receiver.receive()).status(), ruvia::wait_status::closed);
    };
    ruvia::test::run_worker_tasks(attachment, exercise(loop.worker()));
}

TEST(Ruvia, channel_send_wait_waits_for_space_and_returns_undelivered_values) {
    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 16});
    const auto loop_for_worker_value = attachment.loop();
    const auto worker_value = loop_for_worker_value.worker();
    {
        // Off a worker thread, awaiting is rejected before anything is queued.
        auto [sender, receiver] = ruvia::make_channel<int>(worker_value, {.capacity_ = 1});
        auto operation = sender.send_wait(1);
        EXPECT_THROW(static_cast<void>(operation.await_ready()), std::logic_error);
    }
    using namespace ruvia::test::channel_tests;
    ruvia::test::run_worker_tasks(attachment, verify_send_wait_admission(worker_value), verify_send_wait_returns_undelivered_values(worker_value));
}

TEST(Ruvia, channel_refills_to_capacity_after_drain) {
    using namespace ruvia;
    asio::io_context io_context;
    auto attachment = event_loop_attachment(io_context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    const auto exercise = [](worker_ref worker) -> task<void> {
        auto [sender, receiver] = make_channel<int>(worker, {.capacity_ = 2});
        // Buffered receives succeed even with an expired deadline, but an
        // unexpected empty queue fails immediately instead of suspending.
        const operation_options immediate{.timeout_ = operation_timeout(std::chrono::steady_clock::time_point{})};
        for (const int first : {1, 3}) {
            SCOPED_TRACE(first);
            EXPECT_EQ(sender.send(first).status(), channel_send_status::sent);
            EXPECT_EQ(sender.send(first + 1).status(), channel_send_status::sent);
            EXPECT_EQ(sender.send(0).status(), channel_send_status::full);

            for (const int expected : {first, first + 1}) {
                const auto received = co_await receiver.receive(immediate);
                EXPECT_EQ(received.status(), wait_status::value);
                if (received.has_value()) {
                    EXPECT_EQ(received.value(), expected);
                }
            }
            EXPECT_EQ((co_await receiver.receive(immediate)).status(), wait_status::timed_out);
        }
    };
    ruvia::test::run_worker_tasks(attachment, exercise(loop.worker()));
}

TEST(Ruvia, channel_pending_receive_survives_receiver_move_until_retirement) {
    using namespace ruvia;
    asio::io_context io_context;
    auto attachment = event_loop_attachment(io_context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    const auto exercise = [](worker_ref worker) -> task<void> {
        const auto receive_one = [](channel_receiver<int>::receive_operation operation, std::optional<wait_result<int>>& result) -> task<void> {
            result.emplace(co_await std::move(operation));
        };
        const operation_options immediate{.timeout_ = operation_timeout(std::chrono::steady_clock::time_point{})};
        const operation_options bounds{.timeout_ = std::chrono::seconds(1)};
        channel_sender<int> sender;
        std::optional<channel_receiver<int>> receiver;
        {
            std::optional<wait_result<int>> received;
            task_scope scope(worker);
            {
                auto [original_sender, original_receiver] = make_channel<int>(worker, {.capacity_ = 2});
                EXPECT_TRUE(original_sender.send(1).accepted());
                EXPECT_TRUE(original_sender.send(2).accepted());
                for (const int expected : {1, 2}) {
                    const auto buffered = co_await original_receiver.receive(immediate);
                    EXPECT_EQ(buffered.has_value() ? buffered.value() : -1, expected);
                }
                scope.spawn(receive_one(original_receiver.receive(bounds), received));
                EXPECT_FALSE(received);
                sender = original_sender;
                receiver.emplace(std::move(original_receiver));
            }
            // Destroying the moved-from receiver must leave the active wait intact.
            EXPECT_TRUE(sender.send(3).accepted());
            co_await scope.join();
            EXPECT_EQ(received && received->has_value() ? received->value() : -1, 3);
        }

        std::optional<wait_result<int>> retired;
        task_scope scope(worker);
        scope.spawn(receive_one(receiver->receive(bounds), retired));
        EXPECT_FALSE(retired);
        receiver.reset();
        co_await scope.join();
        EXPECT_TRUE(retired && retired->status() == wait_status::closed);
        const auto rejected = sender.send(4);
        EXPECT_EQ(rejected.status(), channel_send_status::closed);
        EXPECT_EQ(rejected.rejected() ? *rejected.rejected() : -1, 4);
    };
    ruvia::test::run_worker_tasks(attachment, exercise(loop.worker()));
}

TEST(Ruvia, channel_alternates_move_only_handoffs_and_backpressure) {
    using namespace ruvia;
    using value_type = std::unique_ptr<int>;
    asio::io_context io_context;
    auto attachment = event_loop_attachment(io_context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    const auto exercise = [](worker_ref worker) -> task<void> {
        auto [sender, receiver] = make_channel<value_type>(worker, {.capacity_ = 1});
        const operation_options bounds{.timeout_ = std::chrono::seconds(1)};
        const operation_options immediate{.timeout_ = operation_timeout(std::chrono::steady_clock::time_point{})};
        for (const int first : {1, 4}) {
            SCOPED_TRACE(first);
            {
                // Start the receive while empty, before publishing the value on
                // the same worker. The deadline only bounds failure.
                std::optional<wait_result<value_type>> received;
                task_scope scope(worker);
                scope.spawn([](auto& rx, auto options, auto& result) -> task<void> {
                    result.emplace(co_await rx.receive(options));
                }(receiver, bounds, received));
                EXPECT_FALSE(received.has_value());
                auto payload = std::make_unique<int>(first);
                const auto* identity = payload.get();
                EXPECT_EQ(sender.send(std::move(payload)).status(), channel_send_status::sent);
                co_await scope.join();
                EXPECT_EQ(received && received->has_value() ? received->value().get() : nullptr, identity);
            }

            auto buffered = std::make_unique<int>(first + 1);
            const auto* buffered_identity = buffered.get();
            EXPECT_EQ(sender.send(std::move(buffered)).status(), channel_send_status::sent);
            auto retry = std::make_unique<int>(first + 2);
            const auto* retry_identity = retry.get();
            auto full = sender.send(std::move(retry));
            EXPECT_EQ(full.status(), channel_send_status::full);
            if (full.rejected() == nullptr) {
                ADD_FAILURE() << "full send did not return its payload";
                co_return;
            }

            // Retry the returned payload while full, then consume the buffered
            // value to allow that send to proceed.
            std::optional<channel_send_status> sent;
            task_scope scope(worker);
            scope.spawn([](const auto& tx, auto payload, auto options, auto& status) -> task<void> {
                status = (co_await tx.send_wait(std::move(payload), options)).status();
            }(sender, std::move(full).take_rejected(), bounds, sent));
            EXPECT_FALSE(sent.has_value());
            const auto received = co_await receiver.receive(immediate);
            EXPECT_EQ(received.has_value() ? received.value().get() : nullptr, buffered_identity);
            co_await scope.join();
            EXPECT_EQ(sent, channel_send_status::sent);
            const auto retried = co_await receiver.receive(immediate);
            EXPECT_EQ(retried.has_value() ? retried.value().get() : nullptr, retry_identity);
            EXPECT_EQ((co_await receiver.receive(immediate)).status(), wait_status::timed_out);
        }
    };
    ruvia::test::run_worker_tasks(attachment, exercise(loop.worker()));
}

TEST(Ruvia, channel_close_drains_accepted_move_only_values) {
    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    ruvia::test::run_worker_tasks(attachment, ruvia::test::channel_tests::verify_close_drains_accepted_move_only_values(loop.worker()));
}

TEST(Ruvia, channel_sender_alias_cannot_refill_during_close_drain) {
    using namespace ruvia;
    asio::io_context io_context;
    auto attachment = event_loop_attachment(io_context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    const auto exercise = [](worker_ref worker) -> task<void> {
        auto [sender, receiver] = make_channel<int>(worker, {.capacity_ = 2});
        const auto closer = sender;
        EXPECT_TRUE(sender.send(1).accepted());
        EXPECT_TRUE(sender.send(2).accepted());
        auto cold_send = sender.send_wait(3, {.timeout_ = std::chrono::seconds(1)});
        closer.close();

        const operation_options immediate{.timeout_ = operation_timeout(std::chrono::steady_clock::time_point{})};
        const auto first = co_await receiver.receive(immediate);
        EXPECT_EQ(first.has_value() ? first.value() : -1, 1);

        // There is capacity now, but neither send may refill the closed buffer.
        const auto cold_result = co_await std::move(cold_send);
        EXPECT_EQ(cold_result.status(), channel_send_status::closed);
        EXPECT_EQ(cold_result.rejected() != nullptr ? *cold_result.rejected() : -1, 3);
        const auto direct_result = sender.send(4);
        EXPECT_EQ(direct_result.status(), channel_send_status::closed);
        EXPECT_EQ(direct_result.rejected() != nullptr ? *direct_result.rejected() : -1, 4);

        const auto second = co_await receiver.receive(immediate);
        EXPECT_EQ(second.has_value() ? second.value() : -1, 2);
        EXPECT_EQ((co_await receiver.receive(immediate)).status(), wait_status::closed);
    };
    ruvia::test::run_worker_tasks(attachment, exercise(loop.worker()));
}

TEST(Ruvia, channel_receiver_close_returns_every_waiting_send) {
    using namespace ruvia;
    using ruvia::test::channel_tests::buffered_payload;
    asio::io_context io_context;
    auto attachment = event_loop_attachment(io_context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    const auto exercise = [](worker_ref worker) -> task<void> {
        int buffered_destructions = 0;
        int waiting_destructions[2]{};
        auto [sender, receiver] = make_channel<buffered_payload>(worker, {.capacity_ = 1});
        if (!sender.send(buffered_payload(buffered_destructions)).accepted()) {
            ADD_FAILURE() << "could not fill the channel";
            co_return;
        }

        std::optional<channel_send_result<buffered_payload>> results[2];
        task_scope scope(worker);
        for (int i = 0; i < 2; ++i) {
            scope.spawn([](const auto& tx, int& destructions, auto& result) -> task<void> {
                result.emplace(co_await tx.send_wait(buffered_payload(destructions), {.timeout_ = std::chrono::seconds(1)}));
            }(sender, waiting_destructions[i], results[i]));
            EXPECT_FALSE(results[i]);
        }

        // Retiring the receiver discards buffered values rather than draining
        // them, but ownership of both unaccepted values returns to their senders.
        receiver.close();
        EXPECT_EQ(buffered_destructions, 1);
        co_await scope.join();
        for (int i = 0; i < 2; ++i) {
            SCOPED_TRACE(i);
            EXPECT_EQ(waiting_destructions[i], 0);
            if (!results[i] || !results[i]->rejected()) {
                ADD_FAILURE() << "receiver close lost a waiting sender's payload";
                continue;
            }
            auto moved = std::move(*results[i]);
            results[i].reset();
            EXPECT_EQ(moved.status(), channel_send_status::closed);
            {
                auto payload = std::move(moved).take_rejected();
                EXPECT_EQ(payload.destructions_, &waiting_destructions[i]);
                EXPECT_EQ(moved.rejected(), nullptr);
                EXPECT_EQ(waiting_destructions[i], 0);
            }
            EXPECT_EQ(waiting_destructions[i], 1);
        }
    };
    ruvia::test::run_worker_tasks(attachment, exercise(loop.worker()));
}

TEST(Ruvia, channel_pending_receive_distinguishes_close_from_last_sender_release) {
    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    ruvia::test::run_worker_tasks(attachment,
        ruvia::test::channel_tests::verify_close_or_release_with_pending_receive(loop.worker(), true),
        ruvia::test::channel_tests::verify_close_or_release_with_pending_receive(loop.worker(), false));
}

TEST(Ruvia, channel_buffered_receive_and_send_wait_cancellation) {
    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 16});
    const auto loop = attachment.loop();
    ruvia::test::run_worker_tasks(attachment, ruvia::test::channel_tests::verify_buffered_receive_and_send_wait_cancellation(loop.worker()));
}

TEST(Ruvia, channel_send_wait_expires_before_capacity_is_released) {
    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 16});
    const auto loop = attachment.loop();
    ruvia::test::run_worker_tasks(attachment, ruvia::test::channel_tests::verify_send_wait_expires_before_capacity_is_released(loop.worker()));
}

TEST(Ruvia, channel_send_wait_arbitrates_release_before_suspension) {
    using namespace ruvia::test::channel_tests;
    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 16});
    const auto loop = attachment.loop();
    ruvia::test::run_worker_tasks(attachment,
        verify_send_wait_release_before_suspend(loop.worker(), send_wait_release_order::stop_before_release),
        verify_send_wait_release_before_suspend(loop.worker(), send_wait_release_order::deadline_before_release),
        verify_send_wait_release_before_suspend(loop.worker(), send_wait_release_order::stop_after_release));
}

TEST(Ruvia, channel_receive_expires_before_new_publication) {
    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 16});
    const auto loop = attachment.loop();
    ruvia::test::run_worker_tasks(attachment, ruvia::test::channel_tests::verify_receive_expires_before_new_publication(loop.worker()));
}

TEST(Ruvia, channel_pending_waits_expire_before_close) {
    for (const bool retire_receiver : {false, true}) {
        SCOPED_TRACE(retire_receiver);
        asio::io_context io_context;
        auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 16});
        const auto loop = attachment.loop();
        ruvia::test::run_worker_tasks(attachment, ruvia::test::channel_tests::verify_channel_waits_expire_before_close(loop.worker(), retire_receiver));
    }
}

TEST(Ruvia, channel_send_wait_keeps_channel_after_failed_move) {
    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 16});
    const auto worker_loop_9 = attachment.loop();
    ruvia::test::run_worker_tasks(attachment, ruvia::test::channel_tests::verify_send_wait_survives_payload_move_failure(worker_loop_9.worker()));
}

TEST(Ruvia, channel_send_wait_observes_worker_stop) {
    ruvia::test::handoff_worker host(16);
    ruvia::test::run_worker_tasks(host.attachment_, ruvia::test::channel_tests::verify_send_wait_observes_worker_stop(host.attachment_, host.loop_.worker()));
}

TEST(Ruvia, channel_send_wait_rejects_when_awaiting_worker_stops) {
    using value_type = std::unique_ptr<int>;
    using ruvia::channel_send_status;
    asio::io_context receiving_context;
    asio::io_context sending_context;
    ruvia::event_loop_attachment receiving_attachment(receiving_context, {.queue_capacity_ = 8, .blocking_pool_ = nullptr});
    ruvia::event_loop_attachment sending_attachment(sending_context, {.queue_capacity_ = 8, .blocking_pool_ = nullptr});
    const auto receiving = receiving_attachment.loop();
    const auto sending = sending_attachment.loop();
    auto [sender, receiver] = ruvia::make_channel<value_type>(receiving.worker(), {.capacity_ = 1});
    ASSERT_TRUE(sender.send(std::make_unique<int>(1)).accepted());

    const auto produced_task = [](ruvia::channel_sender<value_type> tx) -> ruvia::task<void> {
        for (const int value : {2, 3}) {
            const auto outcome = co_await tx.send_wait(std::make_unique<int>(value));
            EXPECT_EQ(outcome.status(), channel_send_status::worker_stopping);
            const auto* rejected = outcome.rejected();
            EXPECT_EQ(rejected != nullptr && *rejected ? **rejected : -1, value);
        }
    };
    auto produced = sending.submit(produced_task(sender)).take_value();
    {
        const ruvia::event_loop_runner_guard runner(sending_attachment);
        sending_context.poll();
    }
    EXPECT_FALSE(produced.ready());
    sending_attachment.request_stop();

    const auto read_one = [](ruvia::channel_receiver<value_type>& rx) -> ruvia::task<ruvia::wait_result<value_type>> {
        co_return co_await rx.receive();
    };
    // Free a slot while the producer's shutdown control has not stopped its
    // timers yet. The already waiting send must not claim it, and neither may
    // the new send that starts when the producer resumes on its stopped worker.
    auto buffered = receiving.submit(read_one(receiver)).take_value();
    {
        const ruvia::event_loop_runner_guard runner(receiving_attachment);
        receiving_context.poll();
    }
    const auto first = std::move(buffered).take_value();
    EXPECT_EQ(first.has_value() && first.value() ? *first.value() : -1, 1);
    sending_attachment.run();
    std::move(produced).take_value();

    // Closing the still-live receiver's channel must not reveal a late send.
    sender.close();
    auto remaining = receiving.submit(read_one(receiver)).take_value();
    receiving_context.poll();
    EXPECT_EQ(std::move(remaining).take_value().status(), ruvia::wait_status::closed);
    receiving_attachment.request_stop();
    receiving_attachment.run();
}

TEST(Ruvia, channel_send_wait_resumes_on_the_awaiting_worker) {
    ruvia::event_loop_pool loops({.loop_count_ = 2, .queue_capacity_ = 16});
    const auto receiving = loops.loop(0);
    const auto sending = loops.loop(1);
    auto [sender, receiver] = ruvia::make_channel<int>(receiving.worker(), {.capacity_ = 1});
    loops.start();
    auto produced = sending.submit([](ruvia::channel_sender<int> s, ruvia::worker_ref self) -> ruvia::task<bool> {
        bool on_sender = true;
        bool delivered = true;
        for (int value = 1; value <= 3; ++value) {
            delivered = delivered && (co_await s.send_wait(value)).accepted();
            on_sender = on_sender && self.is_current();
        }
        const bool resumed_on_sender = delivered && on_sender;
        co_return resumed_on_sender;
    }(sender, sending.worker()))
                        .take_value();
    auto consumed = receiving.submit([](ruvia::channel_receiver<int>& r) -> ruvia::task<int> {
        int sum = 0;
        for (int i = 0; i < 3; ++i) {
            auto received = co_await r.receive({.timeout_ = std::chrono::seconds(30)});
            sum += received.has_value() ? received.value() : 100;
        }
        co_return sum;
    }(receiver))
                        .take_value();
    EXPECT_TRUE(std::move(produced).take_value());
    EXPECT_EQ(std::move(consumed).take_value(), 6);
    loops.request_stop();
    loops.join();
}

TEST(Ruvia, channel_receive_awaiter_reclaims_ready_node_when_destroyed_before_resume) {
    using ruvia::test::destroyed_probe;
    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    const auto worker = loop.worker();
    int destroyed = 0;
    asio::post(io_context, [&] {
        auto [sender, receiver] = ruvia::make_channel<destroyed_probe>(worker, {.capacity_ = 1});
        EXPECT_TRUE(sender.send(destroyed_probe(destroyed)).accepted());
        EXPECT_EQ(destroyed, 0);
        {
            auto op = receiver.receive();
            EXPECT_TRUE(op.await_ready());
        }
        EXPECT_EQ(destroyed, 1);
        attachment.request_stop();
    });
    attachment.run();
    EXPECT_EQ(destroyed, 1);
}

TEST(Ruvia, channel_concurrent_receivers_complete_in_fifo_order) {
    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 16});
    const auto loop = attachment.loop();
    const auto worker = loop.worker();
    std::vector<int> received_order;
    const auto exercise = [&]() -> ruvia::task<void> {
        auto [sender, receiver] = ruvia::make_channel<int>(worker, {.capacity_ = 2});
        const auto reader = [&](int expected) -> ruvia::task<void> {
            const auto result = co_await receiver.receive();
            EXPECT_EQ(result.has_value() ? result.value() : -1, expected);
            if (result.has_value()) {
                received_order.push_back(result.value());
            }
        };
        ruvia::task_scope scope(worker);
        for (const int value : {10, 20, 30}) {
            scope.spawn(reader(value));
        }
        for (const int value : {10, 20, 30}) {
            EXPECT_TRUE(sender.send(int{value}).accepted());
        }
        co_await scope.join();
    };
    ruvia::test::run_worker_tasks(attachment, exercise());
    EXPECT_EQ(received_order, (std::vector<int>{10, 20, 30}));
}

TEST(Ruvia, channel_receivers_resume_in_send_order_across_threads) {
    struct mixed_sends final : ruvia::worker_completion_node {
        explicit mixed_sends(ruvia::channel_sender<int>& sender) noexcept :
            worker_completion_node{nullptr, &run},
            sender_(sender) {}

        static void run(ruvia::worker_completion_node* node) noexcept {
            auto& sender = static_cast<mixed_sends*>(node)->sender_;
            bool sent_first = false;
            std::jthread producer([&sender, &sent_first] {
                sent_first = sender.send(10).accepted();
            });
            producer.join();
            EXPECT_TRUE(sent_first);
            EXPECT_TRUE(sender.send(20).accepted());
            sender.close();
        }

        ruvia::channel_sender<int>& sender_;
    };

    asio::io_context io_context;
    ruvia::event_loop_attachment attachment(io_context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    const auto& worker = loop.worker();
    std::vector<int> received;
    const auto reader = [](ruvia::channel_receiver<int>& receiver, std::vector<int>& order) -> ruvia::task<void> {
        const auto result = co_await receiver.receive();
        if (result.has_value()) {
            order.push_back(result.value());
        }
    };
    const auto exercise = [&worker, &received, &reader]() -> ruvia::task<void> {
        auto [sender, receiver] = ruvia::make_channel<int>(worker, {.capacity_ = 2});
        ruvia::task_scope scope(worker);
        scope.spawn(reader(receiver, received));
        scope.spawn(reader(receiver, received));
        // Both sends happen inside a single completion callback. The external
        // send has already returned before the worker sends the second value.
        mixed_sends sends(sender);
        worker.enqueue_completion_or_terminate(sends);
        co_await scope.join();
    };
    ruvia::test::run_worker_tasks(attachment, exercise());
    EXPECT_EQ(received, (std::vector<int>{10, 20}));
}

namespace ruvia::test::channel_tests {

TEST(Ruvia, channel_concurrent_receivers_skip_cancelled_and_timed_out_head) {
    handoff_worker host(16);
    const auto worker = host.loop_.worker();
    std::optional<wait_status> cancelled_status;
    std::optional<wait_status> timed_out_status;
    std::optional<int> live_value;
    const auto exercise = [&]() -> task<void> {
        auto [sender, receiver] = make_channel<int>(worker, {.capacity_ = 1});
        stop_source cancel_head;
        task_scope scope(worker);
        scope.spawn(record_receive(receiver, {.stop_token_ = cancel_head.token()}, cancelled_status));
        scope.spawn(record_receive(receiver, {.timeout_ = std::chrono::milliseconds(1)}, timed_out_status));
        scope.spawn([](channel_receiver<int>& rx, std::optional<int>& value) -> task<void> {
            const auto outcome = co_await rx.receive({.timeout_ = std::chrono::seconds(10)});
            if (outcome.has_value()) {
                value = outcome.value();
            }
        }(receiver, live_value));
        cancel_head.request_stop();
        static_cast<void>(co_await sleep_for(worker, std::chrono::milliseconds(10)));
        EXPECT_TRUE(sender.send(42).accepted());
        co_await scope.join();
    };
    run_worker_tasks(host.attachment_, exercise());
    EXPECT_EQ(cancelled_status, wait_status::cancelled);
    EXPECT_EQ(timed_out_status, wait_status::timed_out);
    EXPECT_EQ(live_value, 42);
}

TEST(Ruvia, channel_concurrent_receivers_all_observe_worker_stopping) {
    handoff_worker host(16);
    const auto worker = host.loop_.worker();
    std::array<std::optional<wait_status>, 2> statuses;
    const auto exercise = [&]() -> task<void> {
        auto [sender, receiver] = make_channel<int>(worker, {.capacity_ = 1});
        task_scope scope(worker);
        for (auto& status : statuses) {
            scope.spawn(record_receive(receiver, {}, status));
        }
        host.attachment_.request_stop();
        co_await scope.join();
    };
    run_worker_tasks(host.attachment_, exercise());
    EXPECT_EQ(statuses[0], wait_status::worker_stopping);
    EXPECT_EQ(statuses[1], wait_status::worker_stopping);
}

void poll_worker(handoff_worker& host) {
    const event_loop_runner_guard runner(host.attachment_);
    host.io_.poll();
}

void drain_worker(handoff_worker& host) {
    const event_loop_runner_guard runner(host.attachment_);
    while (host.io_.poll() != 0U) {
    }
}

TEST(Ruvia, channel_foreign_untimed_send_wait_observes_sender_worker_stopping) {
    handoff_worker receiving;
    handoff_worker sending;
    auto [sender, receiver] = make_channel<int>(receiving.loop_.worker(), {.capacity_ = 1});
    poll_worker(receiving);
    ASSERT_TRUE(sender.send(1).accepted());

    std::optional<channel_send_status> status;
    // Untimed send_wait must observe worker stopping without a sentinel timer.
    auto pending = sending.loop_.submit([](channel_sender<int>& tx, std::optional<channel_send_status>& out) -> task<void> {
        out = (co_await tx.send_wait(2)).status();
    }(sender, status))
                       .take_value();
    poll_worker(sending);
    sending.attachment_.request_stop();
    sending.attachment_.run();
    std::move(pending).take_value();
    EXPECT_EQ(status, channel_send_status::worker_stopping);

    receiving.attachment_.request_stop();
    receiving.attachment_.run();
}

struct send_observation final {
    std::optional<channel_send_status> status_;
    std::optional<int> rejected_;
};

[[nodiscard]] task<void> await_rejected_send_wait(channel_sender<int> tx, int payload, send_observation& out) {
    auto result = co_await tx.send_wait(payload);
    out.status_ = result.status();
    if (!result.accepted()) {
        out.rejected_ = std::move(result).take_rejected();
    }
}

[[nodiscard]] ruvia::task<int> receive_one_value(ruvia::channel_receiver<int>& rx) {
    auto result = co_await rx.receive();
    co_return std::move(result).take_value();
}

}  // namespace ruvia::test::channel_tests

TEST(Ruvia, channel_completed_foreign_send_wait_does_not_retain_retired_worker) {
    asio::io_context receiving_context;
    ruvia::event_loop_attachment receiving_attachment(receiving_context, {.queue_capacity_ = 8});
    const auto receiving = receiving_attachment.loop();
    auto [sender, receiver] = ruvia::make_channel<int>(receiving.worker(), {.capacity_ = 1});
    ASSERT_TRUE(sender.send(1).accepted());

    ruvia::worker_timer_cancellation sending_lifetime;
    {
        auto sending_context = std::make_unique<asio::io_context>();
        ruvia::event_loop_attachment sending_attachment(*sending_context, {.queue_capacity_ = 8});
        const auto sending = sending_attachment.loop();
        ruvia::worker_timer_registration sentinel;
        asio::post(*sending_context, [&sending, &sentinel, &sending_lifetime] {
            ASSERT_TRUE(sentinel.schedule(sending.worker(), std::chrono::steady_clock::now() + std::chrono::hours(1), [](ruvia::worker_timer_status) noexcept {}));
            // Unlike registered(), this observes dispatcher lifetime, not
            // whether the timer itself is still pending.
            sending_lifetime = sentinel.cancellation();
        });
        const auto send_when_ready = [](const ruvia::channel_sender<int>& tx) -> ruvia::task<ruvia::channel_send_status> {
            co_return (co_await tx.send_wait(2)).status();
        };
        auto pending = sending.submit(send_when_ready(sender)).take_value();
        {
            const ruvia::event_loop_runner_guard runner(sending_attachment);
            sending_context->poll();
        }
        ASSERT_TRUE(sending_lifetime.valid());
        EXPECT_FALSE(pending.ready());

        auto first = receiving.submit(ruvia::test::channel_tests::receive_one_value(receiver)).take_value();
        {
            const ruvia::event_loop_runner_guard runner(receiving_attachment);
            receiving_context.poll();
        }
        ASSERT_TRUE(first.ready());
        EXPECT_EQ(std::move(first).take_value(), 1);
        {
            const ruvia::event_loop_runner_guard runner(sending_attachment);
            sending_context->poll();
        }
        ASSERT_TRUE(pending.ready());
        EXPECT_EQ(std::move(pending).take_value(), ruvia::channel_send_status::sent);

        // Direct detachment skips shutdown observers. Neither the completed
        // send nor the open channel should retain this retired worker.
        sending_context.reset();
    }
    EXPECT_FALSE(sending_lifetime.valid());

    auto delivered = receiving.submit(ruvia::test::channel_tests::receive_one_value(receiver)).take_value();
    {
        const ruvia::event_loop_runner_guard runner(receiving_attachment);
        receiving_context.poll();
    }
    ASSERT_TRUE(delivered.ready());
    EXPECT_EQ(std::move(delivered).take_value(), 2);
    receiving_attachment.request_stop();
    receiving_attachment.run();
}

namespace ruvia::test::channel_tests {

TEST(Ruvia, channel_foreign_worker_watchers_clean_up_across_stopped_workers) {
    handoff_worker receiving(16);
    auto [sender, receiver] = make_channel<int>(receiving.loop_.worker(), {.capacity_ = 1});
    ASSERT_TRUE(sender.send(1).accepted());

    for (int round = 0; round < 16; ++round) {
        SCOPED_TRACE(round);
        handoff_worker sending;
        send_observation waited;
        send_observation post_stop;
        const auto stop_reg = sending.loop_.on_stop([tx = sender, &post_stop]() mutable {
            return await_rejected_send_wait(std::move(tx), 999, post_stop);
        });
        auto pending = sending.loop_.submit(await_rejected_send_wait(sender, round + 100, waited)).take_value();
        poll_worker(sending);
        EXPECT_FALSE(pending.ready());

        sending.attachment_.request_stop();
        sending.attachment_.run();
        std::move(pending).take_value();

        EXPECT_EQ(waited.status_, channel_send_status::worker_stopping);
        EXPECT_EQ(waited.rejected_, round + 100);
        EXPECT_EQ(post_stop.status_, channel_send_status::worker_stopping);
        EXPECT_EQ(post_stop.rejected_, 999);
    }

    // The channel can still drain and refill after repeated foreign worker stops.
    auto first = receiving.loop_.submit(receive_one_value(receiver)).take_value();
    drain_worker(receiving);
    EXPECT_EQ(std::move(first).take_value(), 1);
    ASSERT_TRUE(sender.send(77).accepted());
    auto second = receiving.loop_.submit(receive_one_value(receiver)).take_value();
    drain_worker(receiving);
    EXPECT_EQ(std::move(second).take_value(), 77);
    receiving.attachment_.request_stop();
    receiving.attachment_.run();
}

TEST(Ruvia, channel_close_and_owner_stop_release_foreign_worker_watchers) {
    // Close while both foreign workers are still live.
    {
        handoff_worker receiving;
        handoff_worker sending_a;
        handoff_worker sending_b;
        auto [sender, receiver] = make_channel<int>(receiving.loop_.worker(), {.capacity_ = 1});
        ASSERT_TRUE(sender.send(10).accepted());

        send_observation a;
        send_observation b;
        auto task_a = sending_a.loop_.submit(await_rejected_send_wait(sender, 11, a)).take_value();
        auto task_b = sending_b.loop_.submit(await_rejected_send_wait(sender, 12, b)).take_value();
        poll_worker(sending_a);
        poll_worker(sending_b);
        EXPECT_FALSE(task_a.ready());
        EXPECT_FALSE(task_b.ready());

        sender.close();
        drain_worker(sending_a);
        drain_worker(sending_b);
        ASSERT_TRUE(task_a.ready());
        ASSERT_TRUE(task_b.ready());
        std::move(task_a).take_value();
        std::move(task_b).take_value();
        EXPECT_EQ(a.status_, channel_send_status::closed);
        EXPECT_EQ(a.rejected_, 11);
        EXPECT_EQ(b.status_, channel_send_status::closed);
        EXPECT_EQ(b.rejected_, 12);

        sending_a.attachment_.request_stop();
        sending_a.attachment_.run();
        sending_b.attachment_.request_stop();
        sending_b.attachment_.run();
        receiver.close();
        receiving.attachment_.request_stop();
        receiving.attachment_.run();
    }

    // Stopping the channel's owner also retires the foreign worker watcher.
    {
        handoff_worker receiving;
        handoff_worker sending;
        auto [sender, receiver] = make_channel<int>(receiving.loop_.worker(), {.capacity_ = 1});
        ASSERT_TRUE(sender.send(20).accepted());

        send_observation observed;
        auto pending = sending.loop_.submit(await_rejected_send_wait(sender, 21, observed)).take_value();
        poll_worker(sending);
        EXPECT_FALSE(pending.ready());

        receiving.attachment_.request_stop();
        receiving.attachment_.run();
        drain_worker(sending);
        ASSERT_TRUE(pending.ready());
        std::move(pending).take_value();
        EXPECT_EQ(observed.status_, channel_send_status::worker_stopping);
        EXPECT_EQ(observed.rejected_, 21);
        sending.attachment_.request_stop();
        sending.attachment_.run();
    }
}

}  // namespace ruvia::test::channel_tests

TEST(Ruvia, channel_sender_moves_transfer_the_binding) {
    struct payload;
    struct sender_slot final {
        ruvia::channel_sender<payload> sender_;
    };
    struct payload final {
        int value_;
    };

    asio::io_context io_context;
    ruvia::event_loop_attachment attachment(io_context, {.queue_capacity_ = 4});
    const auto loop = attachment.loop();
    auto [sender, receiver] = ruvia::make_channel<payload>(loop.worker(), {.capacity_ = 2});
    auto moved = std::move(sender);
    EXPECT_FALSE(sender.valid());
    auto rejected_after_construction = sender.send(payload{.value_ = 11});
    ASSERT_EQ(rejected_after_construction.status(), ruvia::channel_send_status::closed);
    EXPECT_EQ(std::move(rejected_after_construction).take_rejected().value_, 11);
    EXPECT_TRUE(moved.send(payload{.value_ = 21}).accepted());

    sender_slot assigned;
    assigned.sender_ = std::move(moved);
    EXPECT_FALSE(moved.valid());
    auto rejected_after_assignment = moved.send(payload{.value_ = 12});
    ASSERT_EQ(rejected_after_assignment.status(), ruvia::channel_send_status::closed);
    EXPECT_EQ(std::move(rejected_after_assignment).take_rejected().value_, 12);
    EXPECT_TRUE(assigned.sender_.send(payload{.value_ = 22}).accepted());
    receiver.close();
    attachment.request_stop();
    attachment.run();
}

TEST(Ruvia, channel_type_constraints_worker_check_and_send_wait_noexcept) {
    static_assert(ruvia::channel_object<int>);
    static_assert(ruvia::channel_value<int>);
    static_assert(ruvia::channel_value<std::unique_ptr<int>>);
    static_assert(!ruvia::channel_object<void>);
    static_assert(!ruvia::channel_object<const int>);
    static_assert(!ruvia::channel_object<int&>);

    struct non_movable final {
        non_movable(const non_movable&) = delete;
        non_movable(non_movable&&) = delete;
    };
    static_assert(ruvia::channel_object<non_movable>);
    static_assert(!ruvia::channel_value<non_movable>);

    static_assert(noexcept(std::declval<const ruvia::channel_sender<int>&>().send_wait(std::declval<const int&>())));
    static_assert(!noexcept(std::declval<const ruvia::channel_sender<std::string>&>().send_wait(std::declval<const std::string&>())));
    static_assert(!noexcept(std::declval<const ruvia::channel_receiver<int>&>().worker()));

    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 4});
    const auto loop = attachment.loop();
    auto [sender, receiver] = ruvia::make_channel<int>(loop.worker(), {.capacity_ = 1});
    EXPECT_EQ(receiver.worker().id(), loop.worker().id());

    auto moved_receiver = std::move(receiver);
    EXPECT_FALSE(receiver.valid());
    EXPECT_THROW((void)receiver.worker(), std::logic_error);
    EXPECT_EQ(moved_receiver.worker().id(), loop.worker().id());

    sender.close();
    moved_receiver.close();
    attachment.request_stop();
    attachment.run();
}
