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

#include "ruvia/asio_bridge.h"
#include "ruvia/channel.h"
#include "ruvia/event_loop.h"
#include "ruvia/move_only_function.h"
#include "ruvia/one_shot.h"
#include "ruvia/operation_options.h"
#include "ruvia/pool_lease.h"
#include "ruvia/slot_pool.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/task_scope.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"
#include "worker_task_fixture.h"

namespace ruvia::test::worker_wait_tests {

// A worker-bound counting semaphore composed only from public building
// blocks: the shared state owns the wait slot and its shutdown registration,
// and each acquire owns a worker_single_wait_awaiter.
struct semaphore_state final {
    semaphore_state(worker_ref worker_value, std::size_t permits) noexcept :
        worker_(std::move(worker_value)),
        permits_(permits) {}

    [[nodiscard]] const worker_ref& worker() const noexcept {
        return worker_;
    }

    [[nodiscard]] std::unique_lock<std::mutex> lock_state() {
        return std::unique_lock(mutex_);
    }

    [[nodiscard]] worker_wait_slot<std::monostate, semaphore_state>& wait_slot() noexcept {
        return wait_slot_;
    }

    void worker_stopping() noexcept {
        worker_wait_slot<std::monostate, semaphore_state>::deferred_wake wake;
        {
            auto lock = lock_state();
            stopping_ = true;
            wake = wait_slot_.complete(wait_status::worker_stopping);
        }
        wake.wake();
    }

    worker_shutdown_registration shutdown_registration_;
    worker_ref worker_;
    std::mutex mutex_;
    std::size_t permits_;
    bool stopping_{false};
    worker_wait_slot<std::monostate, semaphore_state> wait_slot_;
};

static_assert(worker_wait_state<semaphore_state, std::monostate>);
static_assert(worker_shutdown_observer<semaphore_state>);

template <typename awaiter_type>
concept borrows_wait_state = requires(awaiter_type&& awaiter) {
    { std::forward<awaiter_type>(awaiter).state() } -> std::same_as<semaphore_state&>;
};

using semaphore_awaiter = worker_single_wait_awaiter<std::monostate, semaphore_state>;
static_assert(borrows_wait_state<semaphore_awaiter&>);
static_assert(borrows_wait_state<const semaphore_awaiter&>);
static_assert(!borrows_wait_state<semaphore_awaiter>);
static_assert(!borrows_wait_state<const semaphore_awaiter>);

// The concept names the shutdown registration member, not just the observer.
struct unregistered_state final {
    [[nodiscard]] const worker_ref& worker() const noexcept;
    [[nodiscard]] std::unique_lock<std::mutex> lock_state();
    [[nodiscard]] worker_wait_slot<std::monostate, unregistered_state>& wait_slot() noexcept;
    void worker_stopping() noexcept;
    worker_shutdown_registration registration_;
};
static_assert(!worker_wait_state<unregistered_state, std::monostate>);

class worker_semaphore final {
public:
    class acquire_operation final {
    public:
        acquire_operation(acquire_operation&&) noexcept = default;
        acquire_operation(const acquire_operation&) = delete;
        acquire_operation& operator=(const acquire_operation&) = delete;
        acquire_operation& operator=(acquire_operation&&) = delete;
        void operator&() const = delete;

        [[nodiscard]] bool await_ready() {
            wait_.start("semaphore acquire must run on its worker");
            auto& state = wait_.state();
            auto lock = state.lock_state();
            if (state.stopping_) {
                wait_.complete_ready(wait_status::worker_stopping);
                return true;
            }
            if (state.permits_ != 0) {
                --state.permits_;
                wait_.complete_ready(wait_result<std::monostate>::from_value(std::monostate{}));
                return true;
            }
            return wait_.complete_or_publish("semaphore supports one pending acquire");
        }

        [[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation) {
            return wait_.suspend(continuation);
        }

        [[nodiscard]] wait_result<std::monostate> await_resume() {
            return wait_.take_value();
        }

    private:
        friend class worker_semaphore;

        acquire_operation(std::shared_ptr<semaphore_state> state_value, operation_options options) noexcept :
            wait_(std::move(state_value), std::move(options)) {}

        worker_single_wait_awaiter<std::monostate, semaphore_state> wait_;
    };

    worker_semaphore(const worker_ref& worker_value, std::size_t permits) :
        state_(make_worker_wait_state<semaphore_state>(worker_value, permits)) {}

    [[nodiscard]] acquire_operation acquire(operation_options options = {}) {
        return acquire_operation(state_, std::move(options));
    }

    // Any thread: hands the permit to the pending acquire, or banks it.
    void release() {
        worker_wait_slot<std::monostate, semaphore_state>::deferred_wake wake;
        {
            auto lock = state_->lock_state();
            if (state_->wait_slot().occupied()) {
                wake = state_->wait_slot().complete(wait_result<std::monostate>::from_value(std::monostate{}));
            } else {
                ++state_->permits_;
            }
        }
        wake.wake();
    }

private:
    std::shared_ptr<semaphore_state> state_;
};

struct semaphore_outcomes final {
    bool permit_{false};
    bool nonpositive_rejected_{false};
    bool timed_out_{false};
    bool deadline_passed_{false};
    bool cancelled_{false};
    bool released_{false};
};

task<void> exercise_semaphore(const worker_ref& worker_value, std::binary_semaphore& released, semaphore_outcomes& outcomes) {
    worker_semaphore semaphore(worker_value, 1);
    outcomes.permit_ = (co_await semaphore.acquire()).has_value();
    try {
        static_cast<void>(semaphore.acquire({.timeout_ = std::chrono::milliseconds(0)}));
    } catch (const std::invalid_argument&) {
        outcomes.nonpositive_rejected_ = true;
    }
    outcomes.timed_out_ = (co_await semaphore.acquire({.timeout_ = std::chrono::milliseconds(5)})).status() == wait_status::timed_out;
    outcomes.deadline_passed_ = (co_await semaphore.acquire({.timeout_ = operation_timeout(std::chrono::steady_clock::time_point{})})).status() == wait_status::timed_out;

    stop_source source;
    static_cast<void>(worker_value.post([&source] {
        source.request_stop();
    }));
    outcomes.cancelled_ = (co_await semaphore.acquire({.timeout_ = std::chrono::seconds(30), .stop_token_ = source.token()})).status() == wait_status::cancelled;

    std::thread releaser([&] {
        released.acquire();
        semaphore.release();
    });
    static_cast<void>(worker_value.post([&released] {
        released.release();
    }));
    const auto handed_off = co_await semaphore.acquire({.timeout_ = std::chrono::seconds(30)});
    releaser.join();
    outcomes.released_ = handed_off.has_value();
}

task<void> wait_through_stop(event_loop_attachment& attachment, worker_semaphore& semaphore, bool& stopping) {
    asio::post(ruvia::asio_executor(attachment.loop()), [&attachment] {
        attachment.request_stop();
    });
    stopping = (co_await semaphore.acquire()).status() == wait_status::worker_stopping;
}

task<void> record_acquire(worker_semaphore& semaphore, stop_token token, std::optional<wait_status>& status) {
    status = (co_await semaphore.acquire({.stop_token_ = std::move(token)})).status();
}

task<void> exercise_slot_reuse(const worker_ref& worker) {
    worker_semaphore semaphore(worker, 0);
    stop_source first_stop;
    stop_source second_stop;
    std::optional<wait_status> first;
    std::optional<wait_status> second;
    std::optional<wait_status> third;
    task_scope first_scope(worker);
    task_scope second_scope(worker);
    task_scope third_scope(worker);

    first_scope.spawn(record_acquire(semaphore, first_stop.token(), first));
    first_stop.request_stop();
    EXPECT_FALSE(first.has_value());

    // Occupy the same slot before the cancelled awaiter resumes and is destroyed.
    second_scope.spawn(record_acquire(semaphore, second_stop.token(), second));
    co_await first_scope.join();
    EXPECT_EQ(first, wait_status::cancelled);
    EXPECT_FALSE(second.has_value());

    // The worker cannot resume the second acquire while it joins the releaser.
    std::thread releaser([&semaphore] {
        semaphore.release();
    });
    releaser.join();
    EXPECT_FALSE(second.has_value());

    // Reuse the slot before the successful awaiter resumes or unregisters its stop callback.
    third_scope.spawn(record_acquire(semaphore, third_scope.token(), third));
    second_stop.request_stop();
    co_await second_scope.join();
    EXPECT_EQ(second, wait_status::value);
    EXPECT_FALSE(third.has_value());

    semaphore.release();
    third_scope.request_stop();
    co_await third_scope.join();
    EXPECT_EQ(third, wait_status::value);

    EXPECT_EQ((co_await semaphore.acquire({.timeout_ = std::chrono::milliseconds(1)})).status(), wait_status::timed_out);
    semaphore.release();
    const auto expired = operation_timeout(std::chrono::steady_clock::time_point::min());
    EXPECT_EQ((co_await semaphore.acquire({.timeout_ = expired, .stop_token_ = second_stop.token()})).status(), wait_status::value);
    EXPECT_EQ((co_await semaphore.acquire({.timeout_ = expired})).status(), wait_status::timed_out);
}

TEST(Ruvia, public_worker_wait_blocks_compose_bound_semaphore) {
    asio::io_context io_context;
    auto attachment = event_loop_attachment(io_context, {.queue_capacity_ = 8});
    const auto loop_for_worker_value = attachment.loop();
    const auto worker_value = loop_for_worker_value.worker();
    std::binary_semaphore released{0};
    semaphore_outcomes outcomes;
    run_worker_tasks(attachment, exercise_semaphore(worker_value, released, outcomes));
    EXPECT_TRUE(outcomes.permit_);
    EXPECT_TRUE(outcomes.nonpositive_rejected_);
    EXPECT_TRUE(outcomes.timed_out_);
    EXPECT_TRUE(outcomes.deadline_passed_);
    EXPECT_TRUE(outcomes.cancelled_);
    EXPECT_TRUE(outcomes.released_);
}

TEST(Ruvia, public_worker_wait_slot_reuses_before_completed_awaiter_retires) {
    asio::io_context io_context;
    auto attachment = event_loop_attachment(io_context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    run_worker_tasks(attachment, exercise_slot_reuse(loop.worker()));
}

TEST(Ruvia, public_worker_wait_blocks_observe_worker_stopping) {
    asio::io_context io_context;
    auto attachment = event_loop_attachment(io_context, {.queue_capacity_ = 8});
    const auto loop_for_worker_value = attachment.loop();
    const auto worker_value = loop_for_worker_value.worker();
    worker_semaphore semaphore(worker_value, 0);
    bool stopping = false;
    run_worker_tasks(attachment, wait_through_stop(attachment, semaphore, stopping));
    EXPECT_TRUE(stopping);
    EXPECT_THROW(worker_semaphore(worker_value, 0), std::runtime_error);
}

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
    bool destroyed = false;
    struct destruction_flag final {
        bool* destroyed_;
        destruction_flag(const destruction_flag&) = delete;
        destruction_flag(destruction_flag&& other) noexcept :
            destroyed_(std::exchange(other.destroyed_, nullptr)) {}
        explicit destruction_flag(bool& destroyed) noexcept :
            destroyed_(&destroyed) {}
        ~destruction_flag() {
            if (destroyed_ != nullptr) {
                *destroyed_ = true;
            }
        }
    };
    EXPECT_FALSE(worker_value.defer_completion([flag = destruction_flag(destroyed)] {}));
    EXPECT_TRUE(destroyed);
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

namespace ruvia::test::one_shot_tests {

struct recursive_payload;

struct recursive_endpoints final {
    one_shot_completion<recursive_payload> completion_;
    one_shot_receiver<recursive_payload> receiver_;
};

recursive_endpoints move_forward_endpoints(recursive_endpoints endpoints) {
    return endpoints;
}

struct recursive_payload final {
    std::unique_ptr<int> value_;
    one_shot_completion<recursive_payload> completion_;
    one_shot_receiver<recursive_payload> receiver_;
};

task<void> verify_recursive_delivery(const worker_ref& worker) {
    auto [completion, receiver] = make_one_shot<recursive_payload>(worker);
    auto endpoints = move_forward_endpoints({std::move(completion), std::move(receiver)});
    auto [nested_completion, nested_receiver] = make_one_shot<recursive_payload>(worker);
    const auto sent = endpoints.completion_.complete(recursive_payload{
        std::make_unique<int>(42),
        std::move(nested_completion),
        std::move(nested_receiver),
    });
    if (!sent.accepted()) {
        ADD_FAILURE() << "recursive payload was rejected";
        co_return;
    }
    const auto received = co_await endpoints.receiver_.wait();
    EXPECT_TRUE(received.has_value() && received.value().value_ && *received.value().value_ == 42);
    if (received.has_value()) {
        EXPECT_TRUE(received.value().completion_.valid());
        EXPECT_TRUE(received.value().receiver_.valid());
    }
}

struct payload_state final {
    ruvia::move_only_function<void()> reenter_;
    int destroyed_{};
    bool query_on_move_{};
    bool throw_on_move_{};
    int moves_until_failure_{-1};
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
        if (state_ != nullptr) {
            if (state_->query_on_move_) {
                state_->reenter_();
            }
            if (state_->throw_on_move_ || state_->moves_until_failure_ == 0) {
                throw std::runtime_error("payload move failed");
            }
            if (state_->moves_until_failure_ > 0) {
                --state_->moves_until_failure_;
            }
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

task<void> exercise_payload_retirement(worker_ref worker, bool& success) {
    for (const auto consume : {false, true}) {
        payload_state state;
        auto [completion, receiver] = make_one_shot<payload>(worker);
        auto observed = one_shot_complete_status::completed;
        state.reenter_ = [&] {
            receiver.close();
            observed = completion.complete(payload{}).status();
        };
        if (!completion.complete(payload(state)).accepted()) {
            co_return;
        }
        if (consume) {
            state.query_on_move_ = true;
            {
                const auto result = co_await receiver.wait();
                if (!result.has_value() || *result.value().value_ != 42 || observed != one_shot_complete_status::already_completed) {
                    co_return;
                }
            }
        } else {
            receiver.close();
            if (observed != one_shot_complete_status::receiver_closed) {
                co_return;
            }
        }
        const auto closed = co_await receiver.wait();
        if (closed.status() != wait_status::closed || state.destroyed_ != 1) {
            co_return;
        }
    }
    {
        payload_state state;
        auto [completion, receiver] = make_one_shot<payload>(worker);
        state.reenter_ = [&] {
            receiver.close();
        };
        if (!completion.complete(payload(state)).accepted()) {
            co_return;
        }
        state.throw_on_move_ = true;
        bool failed = false;
        try {
            static_cast<void>(co_await receiver.wait());
        } catch (const std::runtime_error&) {
            failed = true;
        }
        state.throw_on_move_ = false;
        if (!failed || state.destroyed_ != 1 || (co_await receiver.wait()).status() != wait_status::closed) {
            co_return;
        }
    }
    {
        payload_state state;
        auto [completion, receiver] = make_one_shot<payload>(worker);
        state.reenter_ = [&] {
            receiver.close();
        };
        receiver.close();
        state.query_on_move_ = true;
        {
            auto rejected = completion.complete(payload(state));
            if (rejected != one_shot_complete_status::receiver_closed || rejected == one_shot_complete_status::completed || rejected.rejected() == nullptr || !rejected.rejected()->value_) {
                co_return;
            }
            auto taken = std::move(rejected).take_rejected();
            if (rejected.rejected() != nullptr || !taken.value_ || *taken.value_ != 42) {
                co_return;
            }
        }
        if (state.destroyed_ != 1) {
            co_return;
        }
    }
    success = true;
}

bool test_completion_move_can_close_receiver(bool stop_worker) {
    asio::io_context io;
    auto attachment = event_loop_attachment(io, {.queue_capacity_ = 8});
    payload_state state;
    const auto worker_loop_0 = attachment.loop();
    auto [completion, receiver] = make_one_shot<payload>(worker_loop_0.worker());
    std::binary_semaphore requested{0};
    std::binary_semaphore closed{0};
    bool observe = true;
    bool closed_during_move = false;
    const auto close = [&] {
        if (stop_worker) {
            attachment.request_stop();
        } else {
            receiver.close();
        }
    };
    state.query_on_move_ = true;
    state.reenter_ = [&] {
        if (std::exchange(observe, false)) {
            requested.release();
            closed_during_move = closed.try_acquire_for(std::chrono::milliseconds(300));
            if (closed_during_move) {
                close();
            }
        }
    };
    std::thread closer([&] {
        requested.acquire();
        close();
        closed.release();
    });
    bool rejected = false;
    {
        const auto result = completion.complete(payload(state));
        closer.join();
        rejected = result.status() == (stop_worker ? one_shot_complete_status::worker_stopping : one_shot_complete_status::receiver_closed) && result.rejected() != nullptr && result.rejected()->value_ && *result.rejected()->value_ == 42;
    }
    receiver.close();
    return rejected && closed_during_move && state.destroyed_ == 1;
}

task<void> verify_payload_value(one_shot_receiver<payload>& receiver, bool& success) {
    const auto result = co_await receiver.wait();
    success = result.has_value() && result.value().value_ && *result.value().value_ == 42;
}

task<void> exercise_direct_payload_delivery(worker_ref worker, bool& success) {
    for (const bool buffered : {false, true}) {
        payload_state state;
        state.reenter_ = [] {};
        auto [completion, receiver] = make_one_shot<payload>(worker);
        bool received = false;
        task_scope scope(worker);
        if (!buffered) {
            scope.spawn(verify_payload_value(receiver, received));
            state.moves_until_failure_ = 2;
        }
        if (!completion.complete(payload(state)).accepted()) {
            receiver.close();
            co_await scope.join();
            co_return;
        }
        if (buffered) {
            state.moves_until_failure_ = 1;
            co_await verify_payload_value(receiver, received);
        }
        co_await scope.join();
        if (!received || state.destroyed_ != 1 || (co_await receiver.wait()).status() != wait_status::closed) {
            co_return;
        }
    }
    {
        payload_state state;
        auto [completion, receiver] = make_one_shot<payload>(worker);
        state.reenter_ = [&] {
            receiver.close();
        };
        state.query_on_move_ = true;
        state.moves_until_failure_ = 2;
        {
            const auto rejected = completion.complete(payload(state));
            if (rejected.status() != one_shot_complete_status::receiver_closed || rejected.rejected() == nullptr || !rejected.rejected()->value_ || *rejected.rejected()->value_ != 42) {
                co_return;
            }
        }
        if (state.destroyed_ != 1) {
            co_return;
        }
    }
    success = true;
}

bool test_concurrent_completion_reservation(bool throw_first) {
    asio::io_context io;
    auto attachment = event_loop_attachment(io, {.queue_capacity_ = 8});
    payload_state first_state;
    payload_state retry_state;
    const auto worker_loop_1 = attachment.loop();
    auto [completion, receiver] = make_one_shot<payload>(worker_loop_1.worker());
    std::binary_semaphore entered{0};
    std::binary_semaphore proceed{0};
    std::binary_semaphore second_finished{0};
    bool observe = true;
    first_state.query_on_move_ = true;
    first_state.throw_on_move_ = throw_first;
    first_state.reenter_ = [&] {
        if (std::exchange(observe, false)) {
            entered.release();
            proceed.acquire();
        }
    };
    retry_state.reenter_ = [] {};
    bool first_completed = false;
    bool first_failed = false;
    std::thread first([&] {
        try {
            first_completed = completion.complete(payload(first_state)).accepted();
        } catch (const std::runtime_error&) {
            first_failed = true;
        }
    });
    entered.acquire();
    one_shot_complete_status second_status = one_shot_complete_status::completed;
    std::thread second([&] {
        second_status = completion.complete(payload{}).status();
        second_finished.release();
    });
    const bool concurrent = second_finished.try_acquire_for(std::chrono::milliseconds(300));
    proceed.release();
    first.join();
    second.join();
    const bool retried = !throw_first || completion.complete(payload(retry_state)).accepted();
    if ((!first_completed && !retried) || (!first_completed && !throw_first)) {
        receiver.close();
    }
    bool received = false;
    ruvia::test::run_worker_tasks(attachment, verify_payload_value(receiver, received));
    return concurrent && second_status == one_shot_complete_status::in_progress && first_completed == !throw_first && first_failed == throw_first && retried && received;
}

task<void> wait_for_cancellation(one_shot_receiver<payload>& receiver, stop_token token, bool& cancelled) {
    const auto result = co_await receiver.wait({.stop_token_ = std::move(token)});
    cancelled = result.status() == wait_status::cancelled;
}

task<void> exercise_cancellation_during_completion(worker_ref worker, bool& success) {
    payload_state state;
    auto [completion, receiver] = make_one_shot<payload>(worker);
    std::binary_semaphore entered{0};
    std::binary_semaphore proceed{0};
    std::binary_semaphore cancelled_before_release{0};
    bool observe = true;
    state.query_on_move_ = true;
    state.reenter_ = [&] {
        if (std::exchange(observe, false)) {
            entered.release();
            proceed.acquire();
        }
    };
    bool completed = false;
    std::thread producer([&] {
        completed = completion.complete(payload(state)).accepted();
    });
    entered.acquire();
    bool cancellation_won = false;
    std::thread release([&] {
        cancellation_won = cancelled_before_release.try_acquire_for(std::chrono::milliseconds(300));
        proceed.release();
    });
    stop_source source;
    bool cancelled = false;
    task_scope scope(worker);
    scope.spawn(wait_for_cancellation(receiver, source.token(), cancelled));
    source.request_stop();
    cancelled_before_release.release();
    release.join();
    producer.join();
    if (!completed) {
        receiver.close();
    }
    co_await scope.join();
    const auto result = co_await receiver.wait();
    success = cancellation_won && cancelled && completed && result.has_value() && result.value().value_ && *result.value().value_ == 42;
}

task<void> verify_completion_after_wait_deadline(const worker_ref& worker) {
    auto [completion, receiver] = make_one_shot<std::unique_ptr<int>>(worker);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
    const operation_options options{.timeout_ = operation_timeout(deadline)};
    std::optional<wait_status> first_wait;
    task_scope scope(worker);
    scope.spawn([](auto& rx, const operation_options& wait_options, auto& result) -> task<void> {
        result = (co_await rx.wait(wait_options)).status();
    }(receiver, options, first_wait));
    EXPECT_FALSE(first_wait.has_value());

    // Complete on this worker after the deadline, before it can dispatch the timer.
    std::this_thread::sleep_until(deadline);
    EXPECT_EQ(completion.complete(std::make_unique<int>(42)).status(), one_shot_complete_status::completed);
    EXPECT_FALSE(first_wait.has_value());
    co_await scope.join();

    EXPECT_EQ(first_wait, wait_status::timed_out);
    stop_source stop;
    stop.request_stop();
    const auto received = co_await receiver.wait({.timeout_ = options.timeout_, .stop_token_ = stop.token()});
    EXPECT_EQ(received.status(), wait_status::value);
    EXPECT_EQ(received.has_value() && received.value() ? *received.value() : -1, 42);
    EXPECT_EQ((co_await receiver.wait(options)).status(), wait_status::closed);
}

task<void> verify_close_preserves_ended_wait(const worker_ref& worker) {
    {
        auto [completion, receiver] = make_one_shot<int>(worker);
        stop_source stop;
        auto pending = receiver.wait({.stop_token_ = stop.token()});
        EXPECT_FALSE(pending.await_ready());

        // Publish the stop before the wait has registered its stop callback.
        stop.request_stop();
        receiver.close();
        EXPECT_FALSE(pending.await_suspend(std::noop_coroutine()));
        EXPECT_EQ(pending.await_resume().status(), wait_status::cancelled);
        EXPECT_EQ((co_await receiver.wait()).status(), wait_status::closed);
    }
    {
        auto [completion, receiver] = make_one_shot<int>(worker);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(5);
        std::optional<wait_status> outcome;
        task_scope scope(worker);
        scope.spawn([](one_shot_receiver<int>& rx, auto expiry, std::optional<wait_status>& status) -> task<void> {
            status = (co_await rx.wait({.timeout_ = operation_timeout(expiry)})).status();
        }(receiver, deadline, outcome));

        // Close on this worker after expiry, before its timer can run.
        std::this_thread::sleep_until(deadline);
        receiver.close();
        co_await scope.join();
        EXPECT_EQ(outcome, wait_status::timed_out);
        EXPECT_EQ((co_await receiver.wait()).status(), wait_status::closed);
        EXPECT_EQ(completion.complete(42).status(), one_shot_complete_status::receiver_closed);
    }
}

task<void> record_delivery(one_shot_receiver<std::unique_ptr<int>>& receiver, stop_token token, std::unique_ptr<int>& value, std::optional<wait_status>& status) {
    auto result = co_await receiver.wait({.timeout_ = operation_timeout(std::chrono::steady_clock::time_point::max()), .stop_token_ = std::move(token)});
    status = result.status();
    if (result.has_value()) {
        value = std::move(result).take_value();
    }
}

task<void> verify_committed_move_only_delivery(const worker_ref& worker) {
    auto value = std::make_unique<int>(42);
    const auto* original = value.get();
    std::unique_ptr<int> delivered;
    {
        auto [completion, receiver] = make_one_shot<std::unique_ptr<int>>(worker);
        EXPECT_EQ((co_await receiver.wait({.timeout_ = std::chrono::milliseconds(1)})).status(), wait_status::timed_out);

        stop_source stop;
        std::optional<wait_status> outcome;
        task_scope scope(worker);
        scope.spawn(record_delivery(receiver, stop.token(), delivered, outcome));
        EXPECT_EQ(completion.complete(std::move(value)).status(), one_shot_complete_status::completed);
        EXPECT_EQ(value, nullptr);
        EXPECT_FALSE(outcome.has_value());

        stop.request_stop();
        receiver.close();
        EXPECT_EQ((co_await receiver.wait()).status(), wait_status::closed);
        co_await scope.join();
        EXPECT_EQ(outcome, wait_status::value);
    }
    EXPECT_EQ(delivered.get(), original);
    EXPECT_EQ(delivered ? *delivered : -1, 42);
}

}  // namespace ruvia::test::one_shot_tests

namespace ruvia::test::worker_wait_one_shot_tests {

class throwing_move final {
public:
    explicit throwing_move(int value) noexcept :
        value_(value) {}

    throwing_move(const throwing_move&) = delete;
    throwing_move& operator=(const throwing_move&) = delete;
    // This fixture intentionally models a move that can throw.
    throwing_move(throwing_move&& other) noexcept(false) {
        if (throw_on_move_) {
            throw std::runtime_error("requested move failure");
        }
        value_ = std::exchange(other.value_, 0);
    }

    [[nodiscard]] int value() const noexcept {
        return value_;
    }

    static inline bool throw_on_move_{false};

private:
    int value_{0};
};

ruvia::task<void> wait_for_value(ruvia::one_shot_receiver<int>& receiver, int expected, bool& success) {
    const auto result_value = co_await receiver.wait({.timeout_ = std::chrono::seconds(1)});
    success = result_value.ok() && result_value.status() == ruvia::wait_status::value && result_value.has_value() && result_value.value() == expected;
}

ruvia::task<void> wait_for_worker_stopping(ruvia::event_loop_attachment& attachment, ruvia::one_shot_receiver<int>& receiver, bool& success) {
    asio::post(ruvia::asio_executor(attachment.loop()), [&attachment] {
        attachment.request_stop();
    });
    const auto result_value = co_await receiver.wait();
    success = !result_value.ok() && result_value.status() == ruvia::wait_status::worker_stopping && !result_value.has_value();
}

ruvia::task<void> settled_outcomes_survive_worker_stopping(ruvia::event_loop_attachment& attachment, ruvia::one_shot_completion<int> delivered_completion, ruvia::one_shot_receiver<int>& delivered_receiver, ruvia::one_shot_completion<int> closed_completion, ruvia::one_shot_receiver<int>& closed_receiver, bool& success) {
    const bool completed = delivered_completion.complete(1).accepted();
    const auto delivered = co_await delivered_receiver.wait();
    closed_receiver.close();
    attachment.request_stop();
    const auto duplicate = delivered_completion.complete(2);
    const auto after_consumed = co_await delivered_receiver.wait();
    const auto after_close = closed_completion.complete(3);
    success = completed && delivered.has_value() && delivered.value() == 1 && duplicate.status() == ruvia::one_shot_complete_status::already_completed && after_consumed.status() == ruvia::wait_status::closed && after_close.status() == ruvia::one_shot_complete_status::receiver_closed;
}

ruvia::task<void> wait_until_closed(ruvia::one_shot_receiver<int>& receiver, bool& success) {
    const auto result_value = co_await receiver.wait({.timeout_ = std::chrono::seconds(1)});
    success = result_value.status() == ruvia::wait_status::closed;
}

ruvia::one_shot_receiver<int>::wait_operation make_cold_wait_after_receiver_close(ruvia::worker_ref worker_value, bool timed, bool completed = false) {
    auto [completion, receiver] = ruvia::make_one_shot<int>(std::move(worker_value));
    if (completed) {
        static_cast<void>(completion.complete(7));
    }
    if (timed) {
        return receiver.wait({.timeout_ = std::chrono::seconds(1)});
    }
    return receiver.wait();
}

ruvia::task<void> verify_cold_wait_operations(ruvia::one_shot_receiver<int>::wait_operation wait, ruvia::one_shot_receiver<int>::wait_operation timed_wait, ruvia::one_shot_receiver<int>::wait_operation completed_wait, ruvia::one_shot_receiver<int>::wait_operation completed_timed_wait, bool& success) {
    const auto cold_closed = co_await std::move(wait);
    const auto timed_cold_closed = co_await std::move(timed_wait);
    const auto completed_cold_closed = co_await std::move(completed_wait);
    const auto completed_timed_cold_closed = co_await std::move(completed_timed_wait);
    success = cold_closed.status() == ruvia::wait_status::closed && timed_cold_closed.status() == ruvia::wait_status::closed && completed_cold_closed.status() == ruvia::wait_status::closed && completed_timed_cold_closed.status() == ruvia::wait_status::closed;
}

ruvia::task<void> exercise(ruvia::worker_ref worker_value, bool& success) {
    {
        auto [completion, receiver] = ruvia::make_one_shot<throwing_move>(worker_value);
        bool move_failed = false;
        throwing_move::throw_on_move_ = true;
        try {
            static_cast<void>(completion.complete(throwing_move(5)));
        } catch (const std::runtime_error&) {
            move_failed = true;
        }
        throwing_move::throw_on_move_ = false;
        if (!move_failed || !completion.complete(throwing_move(6)).accepted()) {
            co_return;
        }
        const auto result_value = co_await receiver.wait();
        if (!result_value.has_value() || result_value.value().value() != 6) {
            co_return;
        }
    }

    {
        auto [completion, receiver] = ruvia::make_one_shot<int>(worker_value);
        const auto completed = completion.complete(7);
        const auto duplicate = completion.complete(8);
        if (!completed.accepted() || duplicate.status() != ruvia::one_shot_complete_status::already_completed || duplicate.rejected() == nullptr || *duplicate.rejected() != 8) {
            co_return;
        }
        const auto result_value = co_await receiver.wait();
        if (!result_value.has_value() || result_value.value() != 7) {
            co_return;
        }
    }

    {
        auto [completion, receiver] = ruvia::make_one_shot<int>(worker_value);
        const auto timeout = co_await receiver.wait({.timeout_ = std::chrono::milliseconds(1)});
        if (timeout.status() != ruvia::wait_status::timed_out || !completion.complete(9).accepted()) {
            co_return;
        }
        const auto late = co_await receiver.wait();
        if (!late.has_value() || late.value() != 9) {
            co_return;
        }
    }

    {
        ruvia::stop_source source;
        auto [completion, receiver] = ruvia::make_one_shot<int>(worker_value);
        static_cast<void>(worker_value.post([&source] {
            source.request_stop();
        }));
        const auto cancelled = co_await receiver.wait({.timeout_ = std::chrono::seconds(1), .stop_token_ = source.token()});
        if (cancelled.status() != ruvia::wait_status::cancelled || !completion.complete(11).accepted()) {
            co_return;
        }
        const auto late = co_await receiver.wait();
        if (!late.has_value() || late.value() != 11) {
            co_return;
        }
    }

    {
        ruvia::stop_source source;
        auto [completion, receiver] = ruvia::make_one_shot<int>(worker_value);
        bool first_cancelled = false;
        ruvia::task_scope scope(worker_value);
        scope.spawn([](ruvia::one_shot_receiver<int>& rx, ruvia::stop_token token, bool& cancelled) -> ruvia::task<void> {
            const auto outcome = co_await rx.wait({.stop_token_ = std::move(token)});
            cancelled = outcome.status() == ruvia::wait_status::cancelled;
        }(receiver, source.token(), first_cancelled));
        source.request_stop();
        if (!completion.complete(88).accepted()) {
            receiver.close();
            co_await scope.join();
            co_return;
        }
        co_await scope.join();
        const auto preserved = co_await receiver.wait();
        if (!first_cancelled || !preserved.has_value() || preserved.value() != 88) {
            co_return;
        }
    }
    {
        ruvia::stop_source source;
        source.request_stop();
        auto [completion, receiver] = ruvia::make_one_shot<int>(worker_value);
        const auto cancelled = co_await receiver.wait({.timeout_ = std::chrono::seconds(1), .stop_token_ = source.token()});
        if (cancelled.status() != ruvia::wait_status::cancelled || !completion.complete(12).accepted()) {
            co_return;
        }
        const auto late = co_await receiver.wait();
        if (!late.has_value() || late.value() != 12) {
            co_return;
        }
    }

    {
        auto [completion, receiver] = ruvia::make_one_shot<int>(worker_value);
        receiver.close();
        const auto closed = co_await receiver.wait();
        const auto rejected = completion.complete(10);
        if (closed.status() != ruvia::wait_status::closed || rejected.status() != ruvia::one_shot_complete_status::receiver_closed || rejected.rejected() == nullptr || *rejected.rejected() != 10) {
            co_return;
        }
    }

    {
        auto [completion, receiver] = ruvia::make_one_shot<std::shared_ptr<int>>(worker_value);
        auto value = std::make_shared<int>(14);
        const std::weak_ptr<int> value_lifetime(value);
        auto wait = receiver.wait();
        if (!completion.complete(std::move(value)).accepted()) {
            co_return;
        }
        receiver.close();
        if (!value_lifetime.expired()) {
            co_return;
        }
        const auto closed = co_await std::move(wait);
        const auto rejected = completion.complete(std::make_shared<int>(15));
        if (closed.status() != ruvia::wait_status::closed || closed.has_value() || rejected.status() != ruvia::one_shot_complete_status::receiver_closed || rejected.rejected() == nullptr || **rejected.rejected() != 15) {
            co_return;
        }
    }

    {
        auto [completion, receiver] = ruvia::make_one_shot<int>(worker_value);
        bool pending_closed = false;
        ruvia::task_scope scope(worker_value);
        scope.spawn(wait_until_closed(receiver, pending_closed));
        bool duplicate_rejected = false;
        try {
            static_cast<void>(co_await receiver.wait());
        } catch (const std::logic_error&) {
            duplicate_rejected = true;
        }
        receiver.close();
        co_await scope.join();
        if (!pending_closed || !duplicate_rejected || completion.complete(13).status() != ruvia::one_shot_complete_status::receiver_closed) {
            co_return;
        }
    }

    auto [completion, receiver] = ruvia::make_one_shot<int>(worker_value);
    auto active_receiver = std::move(receiver);
    ruvia::one_shot_completion<int> empty_completion;
    if (empty_completion.valid() || !completion.valid() || receiver.valid() || !active_receiver.valid()) {
        co_return;
    }
    ruvia::task_scope scope(worker_value);
    scope.spawn(wait_for_value(active_receiver, 42, success));
    const bool completed = completion.complete(42).accepted();
    if (!completed) {
        active_receiver.close();
    }
    co_await scope.join();
    success = success && completed;
}

}  // namespace ruvia::test::worker_wait_one_shot_tests

TEST(Ruvia, one_shot_lifecycle) {
    using namespace ruvia::test::worker_wait_one_shot_tests;
    bool success = false;
    bool cold_wait_operations_safe = false;
    bool payload_retirement_safe = false;
    bool cancellation_during_completion = false;
    {
        asio::io_context io_context;
        auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8});
        const auto loop_for_worker_value = attachment.loop();
        const auto worker_value = loop_for_worker_value.worker();
        auto cold_wait = make_cold_wait_after_receiver_close(worker_value, false);
        auto timed_cold_wait = make_cold_wait_after_receiver_close(worker_value, true);
        auto completed_cold_wait = make_cold_wait_after_receiver_close(worker_value, false, true);
        auto completed_timed_cold_wait = make_cold_wait_after_receiver_close(worker_value, true, true);
        ruvia::test::run_worker_tasks(attachment, exercise(worker_value, success), verify_cold_wait_operations(std::move(cold_wait), std::move(timed_cold_wait), std::move(completed_cold_wait), std::move(completed_timed_cold_wait), cold_wait_operations_safe), ruvia::test::one_shot_tests::exercise_payload_retirement(worker_value, payload_retirement_safe), ruvia::test::one_shot_tests::exercise_cancellation_during_completion(worker_value, cancellation_during_completion));
    }

    bool worker_stopping = false;
    {
        asio::io_context io_context;
        auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8});
        const auto loop_for_worker_value = attachment.loop();
        const auto worker_value = loop_for_worker_value.worker();
        auto [completion, receiver] = ruvia::make_one_shot<int>(worker_value);
        ruvia::test::run_worker_tasks(attachment, wait_for_worker_stopping(attachment, receiver, worker_stopping));
    }

    bool settled_outcomes_kept = false;
    {
        asio::io_context io_context;
        auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8});
        const auto loop_for_worker_value = attachment.loop();
        const auto worker_value = loop_for_worker_value.worker();
        auto [delivered_completion, delivered_receiver] = ruvia::make_one_shot<int>(worker_value);
        auto [closed_completion, closed_receiver] = ruvia::make_one_shot<int>(worker_value);
        ruvia::test::run_worker_tasks(attachment, settled_outcomes_survive_worker_stopping(attachment, std::move(delivered_completion), delivered_receiver, std::move(closed_completion), closed_receiver, settled_outcomes_kept));
    }

    bool cross_thread_value = false;
    bool cross_thread_completed = false;
    {
        asio::io_context io_context;
        auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8});
        const auto loop_for_worker_value = attachment.loop();
        const auto worker_value = loop_for_worker_value.worker();
        auto [completion, receiver] = ruvia::make_one_shot<int>(worker_value);
        std::binary_semaphore receiver_scheduled{0};
        asio::post(io_context, [&receiver_scheduled] {
            receiver_scheduled.release();
        });
        std::thread completer([&] {
            receiver_scheduled.acquire();
            cross_thread_completed = completion.complete(77).accepted();
        });
        ruvia::test::run_worker_tasks(attachment, wait_for_value(receiver, 77, cross_thread_value));
        completer.join();
    }
    EXPECT_TRUE(success);
    EXPECT_TRUE(cold_wait_operations_safe);
    EXPECT_TRUE(payload_retirement_safe);
    EXPECT_TRUE(worker_stopping);
    EXPECT_TRUE(settled_outcomes_kept);
    EXPECT_TRUE(cross_thread_value);
    EXPECT_TRUE(cross_thread_completed);
    EXPECT_TRUE(cancellation_during_completion);
}

TEST(Ruvia, one_shot_wait_expires_before_new_completion) {
    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    ruvia::test::run_worker_tasks(attachment, ruvia::test::one_shot_tests::verify_completion_after_wait_deadline(loop.worker()));
}

TEST(Ruvia, one_shot_close_preserves_ended_wait) {
    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    ruvia::test::run_worker_tasks(attachment, ruvia::test::one_shot_tests::verify_close_preserves_ended_wait(loop.worker()));
}

TEST(Ruvia, one_shot_delivers_forward_declared_recursive_move_only_payload) {
    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    const auto worker = loop.worker();
    ruvia::test::run_worker_tasks(attachment, ruvia::test::one_shot_tests::verify_recursive_delivery(worker));
}

TEST(Ruvia, one_shot_committed_move_only_value_survives_stop_and_close_before_resume) {
    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    ruvia::test::run_worker_tasks(attachment, ruvia::test::one_shot_tests::verify_committed_move_only_delivery(loop.worker()));
}

TEST(Ruvia, one_shot_completion_pins_state_during_reentrant_rebinding) {
    static_assert(!std::is_copy_constructible_v<ruvia::one_shot_completion<int>> && !std::is_copy_assignable_v<ruvia::one_shot_completion<int>>);
    static_assert(std::is_nothrow_move_constructible_v<ruvia::one_shot_completion<int>> && std::is_nothrow_move_assignable_v<ruvia::one_shot_completion<int>>);
    using namespace ruvia::test::one_shot_tests;
    for (const bool fail_move : {false, true}) {
        SCOPED_TRACE(fail_move);
        asio::io_context io;
        auto attachment = ruvia::event_loop_attachment(io, {.queue_capacity_ = 8});
        payload_state state;
        const auto worker_loop_2 = attachment.loop();
        auto [completion, receiver] = ruvia::make_one_shot<payload>(worker_loop_2.worker());
        std::optional<ruvia::one_shot_receiver<payload>> owner(std::move(receiver));
        owner->close();
        bool first_move = true;
        bool state_pinned = false;
        state.query_on_move_ = true;
        state.throw_on_move_ = fail_move;
        state.reenter_ = [&] {
            if (std::exchange(first_move, false)) {
                owner.reset();
                completion = {};
                state_pinned = !completion.valid();
            }
        };

        if (fail_move) {
            EXPECT_THROW(static_cast<void>(completion.complete(payload(state))), std::runtime_error);
        } else {
            const auto result = completion.complete(payload(state));
            EXPECT_EQ(result.status(), ruvia::one_shot_complete_status::receiver_closed);
            ASSERT_NE(result.rejected(), nullptr);
            ASSERT_NE(result.rejected()->value_, nullptr);
            EXPECT_EQ(*result.rejected()->value_, 42);
        }
        EXPECT_TRUE(state_pinned);
        EXPECT_FALSE(completion.valid());
        EXPECT_EQ(state.destroyed_, 1);
    }
}

TEST(Ruvia, receive_keeps_claimed_payload_alive_when_move_destroys_last_awaiter) {
    using namespace ruvia::test::one_shot_tests;
    asio::io_context io;
    ruvia::event_loop_attachment attachment(io, {.blocking_pool_ = nullptr});
    const auto loop = attachment.loop();
    asio::post(io, [&loop] {
        const auto consume = [](auto& pending, payload_state& state, bool fail_move) {
            state.query_on_move_ = true;
            state.throw_on_move_ = fail_move;
            state.reenter_ = [&pending, &state] {
                if (state.destroyed_ == 0) {
                    pending.reset();
                    EXPECT_EQ(state.destroyed_, 0);
                }
            };
            if (fail_move) {
                EXPECT_THROW(static_cast<void>(pending->await_resume()), std::runtime_error);
            } else {
                const auto result = pending->await_resume();
                ASSERT_TRUE(result.has_value());
                ASSERT_NE(result.value().value_, nullptr);
                EXPECT_EQ(*result.value().value_, 42);
            }
            EXPECT_FALSE(pending.has_value());
            EXPECT_EQ(state.destroyed_, 1);
        };
        for (const bool fail_move : {false, true}) {
            SCOPED_TRACE(fail_move);
            payload_state single;
            std::optional<ruvia::one_shot_receiver<payload>::wait_operation> wait;
            {
                auto [completion, receiver] = ruvia::make_one_shot<payload>(loop.worker());
                ASSERT_TRUE(completion.complete(payload(single)).accepted());
                wait.emplace(receiver.wait());
                ASSERT_TRUE(wait->await_ready());
            }
            consume(wait, single, fail_move);

            payload_state buffered;
            std::optional<ruvia::channel_receive_operation<payload>> receive;
            {
                auto [sender, receiver] = ruvia::make_channel<payload>(loop.worker(), {.capacity_ = 1});
                ASSERT_TRUE(sender.send(payload(buffered)).accepted());
                receive.emplace(receiver.receive());
                ASSERT_TRUE(receive->await_ready());
            }
            consume(receive, buffered, fail_move);
        }
    });
    asio::post(io, [&attachment] {
        attachment.request_stop();
    });
    attachment.run();
}

TEST(Ruvia, one_shot_delivers_payload_without_intermediate_moves) {
    asio::io_context io;
    auto attachment = ruvia::event_loop_attachment(io, {.queue_capacity_ = 8});
    bool success = false;
    const auto worker_loop_3 = attachment.loop();
    ruvia::test::run_worker_tasks(attachment, ruvia::test::one_shot_tests::exercise_direct_payload_delivery(worker_loop_3.worker(), success));
    EXPECT_TRUE(success);
}

TEST(Ruvia, one_shot_completion_move_can_close_receiver) {
    EXPECT_TRUE(ruvia::test::one_shot_tests::test_completion_move_can_close_receiver(false));
}

TEST(Ruvia, one_shot_completion_move_can_stop_worker) {
    EXPECT_TRUE(ruvia::test::one_shot_tests::test_completion_move_can_close_receiver(true));
}

TEST(Ruvia, one_shot_concurrent_completion_reservation) {
    EXPECT_TRUE(ruvia::test::one_shot_tests::test_concurrent_completion_reservation(false));
}

TEST(Ruvia, one_shot_concurrent_completion_reservation_after_throw) {
    EXPECT_TRUE(ruvia::test::one_shot_tests::test_concurrent_completion_reservation(true));
}

TEST(Ruvia, worker_delivery_failed_extraction_retains_rejected_payload) {
    using namespace ruvia::test::one_shot_tests;
    payload_state state;
    state.reenter_ = [] {};
    {
        auto result = ruvia::one_shot_completion<payload>{}.complete(payload(state));
        state.throw_on_move_ = true;
        EXPECT_THROW(static_cast<void>(std::move(result).take_rejected()), std::runtime_error);
        state.throw_on_move_ = false;
        EXPECT_EQ(state.destroyed_, 0);
        EXPECT_EQ(result.status(), ruvia::one_shot_complete_status::receiver_closed);
        ASSERT_NE(result.rejected(), nullptr);
        ASSERT_NE(result.rejected()->value_, nullptr);
        EXPECT_EQ(*result.rejected()->value_, 42);
        const auto extracted = std::move(result).take_rejected();
        ASSERT_NE(extracted.value_, nullptr);
        EXPECT_EQ(*extracted.value_, 42);
        EXPECT_EQ(result.rejected(), nullptr);
        EXPECT_EQ(result.status(), ruvia::one_shot_complete_status::receiver_closed);
        EXPECT_THROW(static_cast<void>(std::move(result).take_rejected()), std::logic_error);
    }
    EXPECT_EQ(state.destroyed_, 1);
}

TEST(Ruvia, worker_delivery_extraction_during_unwind_commits_only_on_success) {
    using namespace ruvia::test::one_shot_tests;
    using result_type = ruvia::one_shot_complete_result<payload>;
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
            auto result = ruvia::one_shot_completion<payload>{}.complete(payload(state));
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
            EXPECT_EQ(result.status(), ruvia::one_shot_complete_status::receiver_closed);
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
    auto result = ruvia::one_shot_completion<non_addressable>{}.complete(non_addressable{17});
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
    ruvia::task_scope scope(worker);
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
    ruvia::task_scope scope(worker_value);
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
    task_scope scope(worker);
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
    task_scope scope(worker);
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
    task_scope scope(worker);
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
    task_scope queued(worker);
    task_scope appended(worker);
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
    task_scope scope(worker);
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
    task_scope scope(worker);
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
    ruvia::task_scope scope(worker_value);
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

TEST(Ruvia, one_shot_wait_awaiter_destroys_ready_value_when_destroyed_before_resume) {
    struct destroyed_probe final {
        int* destroyed_{nullptr};
        bool armed_{true};

        explicit destroyed_probe(int& destroyed) noexcept :
            destroyed_(&destroyed) {}
        destroyed_probe(destroyed_probe&& other) noexcept :
            destroyed_(other.destroyed_),
            armed_(std::exchange(other.armed_, false)) {}
        destroyed_probe& operator=(destroyed_probe&& other) noexcept {
            destroyed_ = other.destroyed_;
            armed_ = std::exchange(other.armed_, false);
            return *this;
        }
        ~destroyed_probe() {
            if (armed_ && destroyed_ != nullptr) {
                ++*destroyed_;
            }
        }
    };

    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    const auto worker = loop.worker();
    int destroyed = 0;
    asio::post(io_context, [&] {
        auto [completion, receiver] = ruvia::make_one_shot<destroyed_probe>(worker);
        EXPECT_TRUE(completion.complete(destroyed_probe(destroyed)).accepted());
        EXPECT_EQ(destroyed, 0);
        {
            auto op = receiver.wait();
            EXPECT_TRUE(op.await_ready());
        }
        EXPECT_EQ(destroyed, 1);
        attachment.request_stop();
    });
    attachment.run();
    EXPECT_EQ(destroyed, 1);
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
        ruvia::task_scope scope(worker);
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

namespace worker_wait_contract_checks {

struct move_only_token final {
    move_only_token() = default;
    move_only_token(move_only_token&&) = default;
    int slot_{0};
};

struct custom_copy final {
    custom_copy(const custom_copy&) noexcept {}
    custom_copy(custom_copy&&) = default;
};

struct custom_destruction final {
    custom_destruction(custom_destruction&&) = default;
    ~custom_destruction() {}
};

template <typename value_type>
concept can_store_wait_token = requires { typename ruvia::worker_wait_slot<value_type, ruvia::test::worker_wait_tests::semaphore_state>; };

template <typename value_type>
concept can_await_wait_token = requires { typename ruvia::worker_single_wait_awaiter<value_type, ruvia::test::worker_wait_tests::semaphore_state>; };

static_assert(can_store_wait_token<void> && can_await_wait_token<void>);
static_assert(can_store_wait_token<int*> && can_await_wait_token<int*>);
static_assert(can_store_wait_token<std::monostate> && can_await_wait_token<std::monostate>);
static_assert(can_store_wait_token<move_only_token> && can_await_wait_token<move_only_token>);
static_assert(!can_store_wait_token<std::string> && !can_await_wait_token<std::string>);
static_assert(!can_store_wait_token<custom_copy> && !can_await_wait_token<custom_copy>);
static_assert(!can_store_wait_token<custom_destruction> && !can_await_wait_token<custom_destruction>);
static_assert(!can_store_wait_token<const void> && !can_await_wait_token<const void>);

template <typename value_type>
concept unary_addressable = requires(value_type& value) { &value; };

}  // namespace worker_wait_contract_checks

TEST(Ruvia, one_shot_void_and_moved_receiver_worker_contract) {
    static_assert(ruvia::one_shot_payload<void>);
    static_assert(ruvia::one_shot_value<void>);
    static_assert(ruvia::one_shot_value<std::unique_ptr<int>>);
    static_assert(!ruvia::one_shot_payload<const int>);
    static_assert(!ruvia::one_shot_payload<int&>);
    static_assert(!noexcept(std::declval<const ruvia::one_shot_receiver<void>&>().worker()));
    static_assert(!noexcept(std::declval<const ruvia::one_shot_receiver<int>&>().worker()));

    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    const auto worker = loop.worker();

    // Moved-from receivers throw std::logic_error on worker().
    {
        auto [completion, receiver] = ruvia::make_one_shot<void>(worker);
        EXPECT_EQ(receiver.worker().id(), worker.id());
        auto moved = std::move(receiver);
        EXPECT_FALSE(receiver.valid());
        EXPECT_THROW((void)receiver.worker(), std::logic_error);
        moved.close();
        EXPECT_EQ(completion.complete().status(), ruvia::one_shot_complete_status::receiver_closed);
    }

    bool ready_delivered = false;
    bool async_delivered = false;
    const auto exercise = [&]() -> ruvia::task<void> {
        // Ready before wait + duplicate complete rejected.
        {
            auto [completion, receiver] = ruvia::make_one_shot<void>(worker);
            const auto first = completion.complete();
            EXPECT_TRUE(first.accepted());
            EXPECT_EQ(completion.complete().status(), ruvia::one_shot_complete_status::already_completed);
            auto waited = co_await receiver.wait();
            EXPECT_TRUE(waited.ok());
            waited.value();
            std::move(waited).take_value();
            ready_delivered = true;
        }

        // Suspended wait woken by foreign thread complete().
        {
            auto [completion, receiver] = ruvia::make_one_shot<void>(worker);
            std::jthread producer([comp = std::move(completion)] {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                EXPECT_TRUE(comp.complete().accepted());
            });
            auto waited = co_await receiver.wait();
            async_delivered = waited.ok();
        }
    };
    ruvia::test::run_worker_tasks(attachment, exercise());
    EXPECT_TRUE(ready_delivered);
    EXPECT_TRUE(async_delivered);

    // Owner worker stopping rejects one_shot<void>::complete() with worker_stopping.
    {
        asio::io_context stopping_io;
        auto stopping_attachment = ruvia::event_loop_attachment(stopping_io, {.queue_capacity_ = 4});
        const auto stopping_loop = stopping_attachment.loop();
        auto [completion, receiver] = ruvia::make_one_shot<void>(stopping_loop.worker());
        stopping_attachment.request_stop();
        stopping_attachment.run();
        EXPECT_EQ(completion.complete().status(), ruvia::one_shot_complete_status::worker_stopping);
        static_cast<void>(receiver);
    }
}

TEST(Ruvia, deferred_wake_linear_move_status_validation_and_typed_on_leave) {
    using ruvia::test::worker_wait_tests::semaphore_state;
    using slot_type = ruvia::worker_wait_slot<std::monostate, semaphore_state>;
    using wake_type = slot_type::deferred_wake;
    using awaiter_type = ruvia::worker_single_wait_awaiter<std::monostate, semaphore_state>;

    static_assert(!std::is_copy_constructible_v<wake_type>);
    static_assert(!std::is_copy_assignable_v<wake_type>);
    static_assert(std::is_nothrow_move_constructible_v<wake_type>);
    static_assert(std::is_nothrow_move_assignable_v<wake_type>);
    static_assert(!std::is_move_constructible_v<slot_type>);
    static_assert(!std::is_move_assignable_v<slot_type>);
    static_assert(!std::is_copy_constructible_v<ruvia::intrusive_waiter_fifo<ruvia::pool_lease_acquire_operation>>);
    static_assert(!std::is_move_constructible_v<ruvia::intrusive_waiter_fifo<ruvia::pool_lease_acquire_operation>>);
    static_assert(!worker_wait_contract_checks::unary_addressable<awaiter_type>);
    static_assert(!noexcept(std::declval<slot_type&>().complete(ruvia::wait_status::value)));
    static_assert(!noexcept(std::declval<awaiter_type&>().complete_ready(ruvia::wait_status::value)));

    static_assert(ruvia::suspend_race_value<void>);
    static_assert(ruvia::suspend_race_value<int>);
    static_assert(!ruvia::suspend_race_value<const int>);

    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    const auto worker = loop.worker();

    // Null affinity message off-worker throws std::logic_error cleanly without UB.
    {
        auto state = ruvia::make_worker_wait_state<semaphore_state>(worker, 0);
        awaiter_type off_worker_wait(state, {});
        EXPECT_THROW(off_worker_wait.start(nullptr), std::logic_error);
    }

    int left_count = 0;
    bool slot_preserved_on_invalid_status = false;
    ruvia::wait_status delivered_after_move = ruvia::wait_status::closed;

    struct leave_probe final {
        int* count_{};
        void on_leave() noexcept {
            ++*count_;
        }
    };

    const auto exercise = [&]() -> ruvia::task<void> {
        auto state = ruvia::make_worker_wait_state<semaphore_state>(worker, 0);

        // An invalid completion must leave a published wait available for delivery.
        {
            awaiter_type direct_wait(state, {});
            direct_wait.start(nullptr);
            EXPECT_THROW(direct_wait.complete_ready(ruvia::wait_status::value), std::invalid_argument);
            auto lock = state->lock_state();
            EXPECT_FALSE(direct_wait.complete_or_publish(nullptr));
            EXPECT_THROW((void)state->wait_slot().complete(ruvia::wait_status{255}), std::invalid_argument);
            EXPECT_TRUE(state->wait_slot().occupied());
        }

        struct custom_awaiter final {
            explicit custom_awaiter(std::shared_ptr<semaphore_state> st) noexcept :
                wait_(std::move(st), {}) {}
            [[nodiscard]] bool await_ready() {
                wait_.start(nullptr);
                auto lock = wait_.state().lock_state();
                return wait_.complete_or_publish(nullptr);
            }
            [[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation) {
                return wait_.suspend(continuation);
            }
            [[nodiscard]] ruvia::wait_result<std::monostate> await_resume() {
                return wait_.take_value();
            }
            awaiter_type wait_;
        };

        ruvia::task_scope scope(worker);
        scope.spawn([](std::shared_ptr<semaphore_state> st, ruvia::wait_status& status_out) -> ruvia::task<void> {
            const auto res = co_await custom_awaiter(std::move(st));
            status_out = res.status();
        }(state, delivered_after_move));

        // Occupied slot rejects a second complete_or_publish(nullptr) cleanly,
        // and slot.complete(wait_status::value) throws without detaching the waiter.
        {
            awaiter_type second_wait(state, {});
            second_wait.start(nullptr);
            auto lock = state->lock_state();
            EXPECT_THROW((void)second_wait.complete_or_publish(nullptr), std::logic_error);
            EXPECT_THROW((void)state->wait_slot().complete(ruvia::wait_status::value), std::invalid_argument);
            slot_preserved_on_invalid_status = state->wait_slot().occupied();
        }

        // Linear move construction, move assignment, and self-move assignment of deferred_wake.
        wake_type first_wake;
        {
            auto lock = state->lock_state();
            first_wake = state->wait_slot().complete(ruvia::wait_result<std::monostate>::from_value(std::monostate{}));
        }
        wake_type moved_constructed(std::move(first_wake));
        first_wake.wake();  // Moved-from wake is a no-op.
        wake_type assigned_wake;
        assigned_wake = std::move(moved_constructed);
        moved_constructed.wake();  // Moved-from wake is a no-op.
        auto* self_alias = &assigned_wake;
        assigned_wake = std::move(*self_alias);
        assigned_wake.wake();
        co_await scope.join();

        // Compile-time member binding set_on_leave<&leave_probe::on_leave>(probe).
        ruvia::pool_lease_scheduler scheduler(1, worker);
        EXPECT_EQ(scheduler.worker().id(), worker.id());
        const auto held = scheduler.try_acquire();
        EXPECT_TRUE(held.has_value());
        ruvia::stop_source cancel;
        leave_probe probe{&left_count};
        auto op = scheduler.acquire({.stop_token_ = cancel.token()});
        op.set_on_leave<&leave_probe::on_leave>(probe);
        ruvia::task_scope cancel_scope(worker);
        cancel_scope.spawn([](ruvia::pool_lease_acquire_operation acquire_op) -> ruvia::task<void> {
            const auto outcome = co_await std::move(acquire_op);
            EXPECT_EQ(outcome.status(), ruvia::wait_status::cancelled);
        }(std::move(op)));
        cancel.request_stop();
        co_await cancel_scope.join();
        scheduler.release(*held);
    };
    ruvia::test::run_worker_tasks(attachment, exercise());
    EXPECT_TRUE(slot_preserved_on_invalid_status);
    EXPECT_EQ(delivered_after_move, ruvia::wait_status::value);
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
        ruvia::task_scope scope(worker);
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
