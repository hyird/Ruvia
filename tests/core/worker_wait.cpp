#include "ruvia/worker_wait.h"

#include <algorithm>
#include <array>
#include <barrier>
#include <chrono>
#include <concepts>
#include <coroutine>
#include <cstddef>
#include <cstdlib>
#include <memory>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>

#include <asio/io_context.hpp>
#include <asio/post.hpp>
#include <gtest/gtest.h>

#include "handoff_fixture.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/asio_completion.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/function_ref.h"
#include "ruvia/intrusive_list.h"
#include "ruvia/move_only_function.h"
#include "ruvia/operation_options.h"
#include "ruvia/pool_lease.h"
#include "ruvia/stop_token.h"
#include "ruvia/suspend_race.h"
#include "ruvia/task.h"
#include "ruvia/task_group.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_signal.h"
#include "ruvia/worker_timer.h"

namespace ruvia::test::worker_wait_tests {

template <typename scheduler_type>
concept accepts_slot_return = requires(scheduler_type& scheduler, std::size_t slot) { scheduler.release(slot); };

template <typename lease_type>
concept detachable_slot = requires(lease_type& lease) { lease.detach_slot(); };

static_assert(!std::default_initializable<pool_lease>);
static_assert(!accepts_slot_return<pool_lease_scheduler>);
static_assert(!detachable_slot<pool_lease>);

struct queue_node final {
    intrusive_list_link<queue_node> pending_;
    intrusive_list_link<queue_node> idle_;
    void operator&() const = delete;
};

using pending_list = intrusive_list<queue_node, &queue_node::pending_>;
static_assert(!std::is_copy_constructible_v<pending_list> && !std::is_move_constructible_v<pending_list>);
static_assert(!std::is_copy_constructible_v<queue_node> && !std::is_move_constructible_v<queue_node>);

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

struct delivery_payload_state final {
    int live_{};
    int destroyed_{};
    bool throw_on_move_{};
};

struct delivery_payload final {
    explicit delivery_payload(delivery_payload_state& state) :
        value_(std::make_unique<int>(42)),
        state_(state) {
        ++state_.live_;
    }
    delivery_payload(const delivery_payload&) = delete;
    delivery_payload& operator=(const delivery_payload&) = delete;
    delivery_payload(delivery_payload&& other) :
        state_(other.state_) {
        if (state_.throw_on_move_) {
            throw std::runtime_error("payload move failed");
        }
        value_ = std::move(other.value_);
        ++state_.live_;
    }
    ~delivery_payload() {
        --state_.live_;
        if (value_) {
            ++state_.destroyed_;
        }
    }

    std::unique_ptr<int> value_;
    delivery_payload_state& state_;
};

template <typename value_type>
[[nodiscard]] auto make_rejected_delivery(value_type&& value) {
    return worker_ref{}.post_payload(std::forward<value_type>(value), [](value_type&&) -> move_only_function<void()> {
        return {};
    });
}

task<void> observe_waiter(pool_lease_scheduler& scheduler, std::optional<operation_timeout> timeout, stop_token token, std::optional<wait_status>& status) {
    status = (co_await scheduler.acquire({.timeout_ = timeout, .stop_token_ = std::move(token)})).status();
}

task<void> record_handoff(pool_lease_scheduler& scheduler, stop_token token, std::optional<wait_result<pool_lease>>& result, int* departures = nullptr) {
    const auto on_leave = [departures]() noexcept {
        ++*departures;
    };
    auto acquire = scheduler.acquire({.stop_token_ = std::move(token)});
    if (departures != nullptr) {
        acquire.set_on_leave(on_leave);
    }
    result.emplace(co_await acquire);
}

task<void> cancel_peer_on_leave(pool_lease_scheduler& scheduler, stop_source& peer, std::optional<wait_status>& status) {
    auto acquire = scheduler.acquire();
    acquire.set_on_leave(function_ref<void() noexcept>::from_member<&stop_source::request_stop>(peer));
    status = (co_await acquire).status();
}

}  // namespace ruvia::test::worker_wait_tests

TEST(Ruvia, worker_shutdown_registration_phases_retry_and_cross_worker_race) {
    using namespace ruvia::test::worker_wait_tests;
    // Both phases run once in order; duplicate throws; dropped owner unlinks; empty worker refuses.
    {
        auto observer = std::make_shared<counting_observer>();
        auto dropped = std::make_shared<counting_observer>();
        {
            ruvia::test::handoff_worker owner;
            EXPECT_TRUE(owner.worker_.register_shutdown(observer, &counting_observer::registration_));
            EXPECT_THROW(static_cast<void>(owner.worker_.register_shutdown(observer, &counting_observer::registration_)), std::logic_error);
            EXPECT_TRUE(owner.worker_.register_shutdown(dropped, &counting_observer::registration_));
            dropped.reset();
            owner.stop_and_run();
        }
        EXPECT_EQ(observer->stopping_, 1);
        EXPECT_EQ(observer->completed_, 1);
        EXPECT_TRUE(observer->complete_after_stopping_);
        EXPECT_FALSE(ruvia::worker_ref{}.register_shutdown(observer, &counting_observer::registration_));
    }

    // Retry after stopping refusal succeeds on a live worker, then duplicate throws.
    {
        ruvia::test::handoff_worker stopped;
        ruvia::test::handoff_worker live;
        const auto observer = std::make_shared<counting_observer>();
        stopped.stop_and_run();
        EXPECT_FALSE(stopped.worker_.register_shutdown(observer, &counting_observer::registration_));
        ASSERT_TRUE(live.worker_.register_shutdown(observer, &counting_observer::registration_));
        EXPECT_THROW(static_cast<void>(stopped.worker_.register_shutdown(observer, &counting_observer::registration_)), std::logic_error);
        EXPECT_EQ(observer->stopping_, 0);
        live.stop_and_run();
        EXPECT_EQ(observer->stopping_, 1);
        EXPECT_EQ(observer->completed_, 1);
        EXPECT_TRUE(observer->complete_after_stopping_);
    }

    // Concurrent registration across two workers admits strictly one winner per observer.
    {
        ruvia::test::handoff_worker first;
        ruvia::test::handoff_worker second;
        constexpr std::size_t attempts = 64;
        std::array<std::shared_ptr<counting_observer>, attempts> observers;
        for (auto& observer : observers) {
            observer = std::make_shared<counting_observer>();
        }
        enum class result_kind { refused,
            accepted,
            duplicate };
        std::array<result_kind, attempts> first_results{};
        std::array<result_kind, attempts> second_results{};
        std::barrier start{2};
        const auto register_all = [&observers, &start](const ruvia::worker_ref& worker, std::array<result_kind, attempts>& results) {
            for (std::size_t i = 0; i != observers.size(); ++i) {
                start.arrive_and_wait();
                try {
                    results[i] = worker.register_shutdown(observers[i], &counting_observer::registration_) ? result_kind::accepted : result_kind::refused;
                } catch (const std::logic_error&) {
                    results[i] = result_kind::duplicate;
                }
            }
        };
        std::jthread contender([&] {
            register_all(first.worker_, first_results);
        });
        register_all(second.worker_, second_results);
        contender.join();

        first.stop_and_run();
        for (std::size_t i = 0; i != attempts; ++i) {
            const bool first_won = first_results[i] == result_kind::accepted;
            EXPECT_EQ(first_results[i], first_won ? result_kind::accepted : result_kind::duplicate);
            EXPECT_EQ(second_results[i], first_won ? result_kind::duplicate : result_kind::accepted);
            EXPECT_EQ(observers[i]->stopping_, first_won ? 1 : 0);
            EXPECT_EQ(observers[i]->completed_, first_won ? 1 : 0);
        }
        second.stop_and_run();
        for (std::size_t i = 0; i != attempts; ++i) {
            EXPECT_EQ(observers[i]->stopping_, 1);
            EXPECT_EQ(observers[i]->completed_, 1);
            EXPECT_TRUE(observers[i]->complete_after_stopping_);
        }
    }
}

TEST(Ruvia, worker_completion_lane_bypasses_full_queue) {
    ruvia::test::handoff_worker owner(1);
    int ran = 0;
    ASSERT_TRUE(owner.worker_.post([&ran] {
        ++ran;
    }).accepted());
    ASSERT_EQ(owner.worker_.post([&ran] {
        ++ran;
    }).status(),
        ruvia::post_status::queue_full);
    EXPECT_TRUE(owner.worker_.defer_completion([&ran] {
        ran += 10;
    }));
    EXPECT_THROW(static_cast<void>(owner.worker_.defer_completion(ruvia::move_only_function<void()>{})), std::invalid_argument);
    owner.io_.run_one();
    owner.io_.poll();
    EXPECT_EQ(ran, 11);
    owner.stop_and_run();
    int destroyed = 0;
    EXPECT_FALSE(owner.worker_.defer_completion([flag = ruvia::test::destroyed_probe(destroyed)] {}));
    EXPECT_EQ(destroyed, 1);
    EXPECT_FALSE(ruvia::worker_ref{}.defer_completion([] {}));
}

TEST(Ruvia, worker_wait_result_and_suspend_race_contracts) {
    auto value = ruvia::wait_result<int>::from_value(7);
    EXPECT_TRUE(value.valid());
    EXPECT_EQ(value.status(), ruvia::wait_status::value);
    EXPECT_EQ(value.value(), 7);
    EXPECT_EQ(std::move(value).take_value(), 7);
    EXPECT_FALSE(value.valid());
    EXPECT_FALSE(value.has_value());
    EXPECT_TRUE(value.ok());
    EXPECT_EQ(value.status(), ruvia::wait_status::value);
    EXPECT_THROW((void)value.value(), std::logic_error);

    const auto timed_out = ruvia::wait_result<int>::from_status(ruvia::wait_status::timed_out);
    EXPECT_EQ(timed_out.status(), ruvia::wait_status::timed_out);
    EXPECT_FALSE(timed_out.has_value());
    EXPECT_THROW(static_cast<void>(ruvia::wait_result<int>::from_status(ruvia::wait_status::value)), std::invalid_argument);

    auto ok_void = ruvia::wait_result<void>::from_value();
    EXPECT_TRUE(ok_void.valid() && ok_void.ok());
    ok_void.value();
    std::move(ok_void).take_value();
    EXPECT_FALSE(ok_void.valid() || ok_void.has_value());
    EXPECT_TRUE(ok_void.ok());
    EXPECT_EQ(ok_void.status(), ruvia::wait_status::value);
    EXPECT_THROW(ok_void.value(), std::logic_error);
    const auto cancelled_void = ruvia::wait_result<void>::from_status(ruvia::wait_status::cancelled);
    EXPECT_FALSE(cancelled_void.has_value());
    EXPECT_THROW(cancelled_void.value(), std::logic_error);

    ruvia::suspend_race_state<void> race;
    EXPECT_FALSE(race.complete());
    EXPECT_FALSE(race.suspend(std::noop_coroutine()));
    EXPECT_TRUE(race.take_ready_before_suspend());
}

TEST(Ruvia, worker_wait_failed_completion_preserves_handoff_and_continuation) {
    using namespace ruvia::test::worker_wait_tests;
    for (const bool suspended : {false, true}) {
        delivery_payload_state state;
        ruvia::suspend_race_state<delivery_payload> result;
        const std::coroutine_handle<> continuation = std::noop_coroutine();
        if (suspended) {
            EXPECT_TRUE(result.suspend(continuation));
        }
        state.throw_on_move_ = true;
        EXPECT_THROW((void)result.complete(delivery_payload(state)), std::runtime_error);
        EXPECT_EQ(state.live_, 0);
        state.throw_on_move_ = false;
        EXPECT_EQ(result.complete(delivery_payload(state)), suspended);
        if (suspended) {
            EXPECT_EQ(result.continuation(), continuation);
        } else {
            EXPECT_FALSE(result.suspend(continuation));
        }
        const auto payload = result.take_value();
        ASSERT_NE(payload.value_, nullptr);
        EXPECT_EQ(*payload.value_, 42);
        EXPECT_EQ(state.live_, 1);
    }
}

TEST(RuviaDeathTest, worker_wait_inline_completion_rejects_second_suspension_attempt) {
    ASSERT_EXIT(
        {
            ruvia::suspend_race_state<int> result;
            ASSERT_FALSE(result.complete(42));
            ASSERT_FALSE(result.suspend(std::noop_coroutine()));
            ruvia::test::exit_success_on_terminate();
            (void)result.suspend(std::noop_coroutine());
            std::_Exit(EXIT_FAILURE);
        },
        ::testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(RuviaDeathTest, worker_wait_suspended_result_must_be_consumed_even_after_completion) {
    for (const bool complete : {false, true}) {
        ASSERT_EXIT(
            {
                {
                    ruvia::suspend_race_state<int> result;
                    ASSERT_TRUE(result.suspend(std::noop_coroutine()));
                    if (complete) {
                        ASSERT_TRUE(result.complete(42));
                    }
                    ruvia::test::exit_success_on_terminate();
                }
                std::_Exit(EXIT_FAILURE);
            },
            ::testing::ExitedWithCode(EXIT_SUCCESS), "");
    }
}

TEST(Ruvia, worker_wait_result_only_retires_a_payload_after_successful_transfer) {
    using namespace ruvia::test::worker_wait_tests;
    delivery_payload_state state;
    const auto transfer = [&state](auto& source) {
        using result_type = std::remove_reference_t<decltype(source)>;
        state.throw_on_move_ = true;
        EXPECT_THROW((void)result_type(std::move(source)), std::runtime_error);
        ASSERT_TRUE(source.has_value());
        EXPECT_THROW((void)std::move(source).take_value(), std::runtime_error);
        ASSERT_TRUE(source.has_value());
        ASSERT_NE(source.value().value_, nullptr);
        EXPECT_EQ(*source.value().value_, 42);

        state.throw_on_move_ = false;
        auto target = std::move(source);
        EXPECT_FALSE(source.has_value());
        EXPECT_EQ(state.live_, 1);
        {
            const auto value = std::move(target).take_value();
            ASSERT_NE(value.value_, nullptr);
            EXPECT_EQ(*value.value_, 42);
        }
        EXPECT_EQ(state.live_, 0);

        // Neither a moved result nor a taken result owns an object to move.
        state.throw_on_move_ = true;
        auto empty = std::move(source);
        auto taken = std::move(target);
        EXPECT_FALSE(empty.has_value() || taken.has_value());
        EXPECT_THROW((void)empty.value(), std::logic_error);
        EXPECT_THROW((void)std::move(taken).take_value(), std::logic_error);
        state.throw_on_move_ = false;
    };

    auto wait = ruvia::wait_result<delivery_payload>::from_value(state);
    transfer(wait);
    EXPECT_FALSE(wait.valid());
    EXPECT_EQ(wait.status(), ruvia::wait_status::value);

    auto blocking = ruvia::blocking_result<delivery_payload>::from_value(state);
    transfer(blocking);
    EXPECT_FALSE(blocking.valid());
    EXPECT_EQ(blocking.status(), ruvia::blocking_status::completed);

    const auto error = std::make_error_code(std::errc::io_error);
    ruvia::asio_completion<delivery_payload> partial(error, delivery_payload(state));
    transfer(partial);
    EXPECT_TRUE(partial.failed());
    EXPECT_EQ(partial.code(), error);
}

TEST(Ruvia, worker_delivery_result_exception_safety_unwind_and_non_addressable) {
    using namespace ruvia::test::worker_wait_tests;
    // Failed move extraction retains payload untouched; retry succeeds; second extraction throws.
    {
        delivery_payload_state state;
        {
            auto result = make_rejected_delivery(delivery_payload(state));
            state.throw_on_move_ = true;
            EXPECT_THROW((void)decltype(result)(std::move(result)), std::runtime_error);
            EXPECT_THROW(static_cast<void>(std::move(result).take_rejected()), std::runtime_error);
            state.throw_on_move_ = false;
            EXPECT_EQ(state.destroyed_, 0);
            ASSERT_NE(result.rejected(), nullptr);
            EXPECT_EQ(*result.rejected()->value_, 42);
            const auto extracted = std::move(result).take_rejected();
            ASSERT_NE(extracted.value_, nullptr);
            EXPECT_EQ(*extracted.value_, 42);
            EXPECT_EQ(result.rejected(), nullptr);
            EXPECT_THROW(static_cast<void>(std::move(result).take_rejected()), std::logic_error);
        }
        EXPECT_EQ(state.destroyed_, 1);
    }

    // Extraction during stack unwind commits only on success.
    using result_type = ruvia::delivery_result<delivery_payload, ruvia::post_status, ruvia::post_status::accepted>;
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
        delivery_payload_state state;
        {
            auto result = make_rejected_delivery(delivery_payload(state));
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
                EXPECT_EQ(*std::move(result).take_rejected().value_, 42);
            }
            EXPECT_EQ(result.rejected(), nullptr);
        }
        EXPECT_EQ(state.destroyed_, 1);
    }

    // rejected() bypasses deleted operator&().
    struct non_addressable final {
        int value_;
        non_addressable* operator&() = delete;
        const non_addressable* operator&() const = delete;
    };
    auto result = make_rejected_delivery(non_addressable{17});
    const auto& constant = result;
    ASSERT_NE(result.rejected(), nullptr);
    EXPECT_EQ(constant.rejected(), result.rejected());
    EXPECT_EQ(result.rejected()->value_, 17);
    EXPECT_EQ(std::move(result).take_rejected().value_, 17);
    EXPECT_EQ(result.rejected(), nullptr);
}

TEST(Ruvia, worker_wait_signal_consumes_notifications_between_probe_and_handoff_once) {
    ruvia::test::post_on_io_loop([](const ruvia::worker_ref& worker) {
        ruvia::worker_signal signal(worker);
        auto first = signal.wait();
        ASSERT_FALSE(first.await_ready());
        signal.notify();
        signal.notify();
        ASSERT_FALSE(first.await_suspend(std::noop_coroutine()));
        first.await_resume();
        auto next = signal.wait();
        EXPECT_FALSE(next.await_ready());
    });
}

TEST(RuviaDeathTest, worker_wait_signal_requires_await_resume_after_dispatch) {
    ASSERT_EXIT(
        {
            ruvia::test::handoff_worker owner;
            const ruvia::worker_runner_guard runner(owner.attachment_);
            ruvia::worker_signal signal(owner.worker_);
            {
                auto wait = signal.wait();
                ASSERT_FALSE(wait.await_ready());
                ASSERT_TRUE(wait.await_suspend(std::noop_coroutine()));
                signal.notify();
                ASSERT_NE(owner.io_.poll(), 0U);
                ruvia::test::exit_success_on_terminate();
            }
            std::_Exit(EXIT_FAILURE);
        },
        ::testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(Ruvia, worker_wait_affinity_failure_spends_the_attempt_not_the_resource) {
    ruvia::test::handoff_worker owner;
    ruvia::worker_signal signal(owner.worker_);
    ruvia::pool_lease_scheduler pool(1, owner.worker_);
    std::optional<ruvia::worker_signal::wait_operation> pending;
    {
        const ruvia::worker_runner_guard runner(owner.attachment_);
        pending.emplace(signal.wait());
        signal.notify();
    }
    auto sleep = ruvia::sleep_for(owner.worker_, std::chrono::milliseconds::zero());
    auto yield = ruvia::yield(owner.worker_);
    auto lease = pool.acquire();
    EXPECT_THROW((void)pool.try_acquire(), std::logic_error);
    bool initiated = false;
    auto asio_wait = ruvia::async_asio(owner.worker_, [&initiated](auto handler) {
        initiated = true;
        handler(std::error_code{});
    });
    const auto reject = [&] {
        EXPECT_THROW((void)pending->await_ready(), std::logic_error);
        EXPECT_THROW((void)sleep.await_ready(), std::logic_error);
        EXPECT_THROW((void)yield.await_ready(), std::logic_error);
        EXPECT_THROW((void)lease.await_ready(), std::logic_error);
        EXPECT_THROW((void)asio_wait.await_suspend(std::noop_coroutine()), std::logic_error);
    };
    reject();
    {
        const ruvia::worker_runner_guard runner(owner.attachment_);
        reject();
        EXPECT_FALSE(initiated);
        pending.reset();
        auto fresh = signal.wait();
        ASSERT_TRUE(fresh.await_ready());
        fresh.await_resume();
        const auto slot = pool.try_acquire();
        ASSERT_TRUE(slot.has_value());
        EXPECT_TRUE(slot->valid());
    }
    owner.stop_and_run();
}

TEST(Ruvia, worker_wait_bounds_move_transfers_the_bound_endpoint_and_start_attempt) {
    ruvia::test::handoff_worker owner;
    auto endpoint = owner.worker_;
    ruvia::wait_bounds source(endpoint);
    endpoint = {};
    auto bound = std::move(source);
    {
        const ruvia::worker_runner_guard runner(owner.attachment_);
        EXPECT_THROW(source.start(), std::logic_error);
        bound.start();
        EXPECT_EQ(bound.worker().id(), owner.worker_.id());
        EXPECT_THROW(bound.start(), std::logic_error);
    }
    owner.stop_and_run();
}

TEST(RuviaDeathTest, worker_wait_bounds_cannot_move_after_worker_detach) {
    ASSERT_EXIT(
        {
            ruvia::test::handoff_worker owner;
            ruvia::wait_bounds bound(owner.worker_);
            {
                const ruvia::worker_runner_guard runner(owner.attachment_);
                bound.start();
            }
            owner.stop_and_run();
            ASSERT_FALSE(bound.worker().valid());
            ruvia::test::exit_success_on_terminate();
            const auto moved = std::move(bound);
            std::_Exit(EXIT_FAILURE);
        },
        ::testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(RuviaDeathTest, pool_lease_cannot_be_returned_outside_its_worker) {
    ASSERT_EXIT(
        {
            ruvia::test::handoff_worker owner;
            ruvia::pool_lease_scheduler pool(1, owner.worker_);
            std::optional<ruvia::pool_lease> held;
            {
                const ruvia::worker_runner_guard runner(owner.attachment_);
                held = pool.try_acquire();
                ASSERT_TRUE(held.has_value());
            }
            ruvia::test::exit_success_on_terminate();
            held.reset();
            std::_Exit(EXIT_FAILURE);
        },
        ::testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(Ruvia, pool_lease_ownership_survives_reentrant_replacement_and_stale_returns) {
    static_assert(!std::copy_constructible<ruvia::pool_lease>);
    static_assert(std::is_nothrow_move_constructible_v<ruvia::pool_lease>);
    static_assert(std::is_nothrow_move_assignable_v<ruvia::pool_lease>);
    ruvia::test::run_on_io_loop([](const ruvia::worker_ref& worker) -> ruvia::task<void> {
        ruvia::pool_lease_scheduler pool(2, worker);
        auto first = pool.try_acquire().value();
        auto second = (co_await pool.acquire()).take_value();
        const auto old_slot = first.slot();
        const auto new_slot = second.slot();
        const auto observe = [&first, &second, new_slot]() noexcept {
            EXPECT_FALSE(second.valid());
            EXPECT_EQ(first.slot(), new_slot);
            first.release();
        };
        auto pending = pool.acquire();
        pending.set_on_leave(observe);
        ruvia::task_group waiters(worker);
        std::optional<ruvia::pool_lease> successor;
        waiters.spawn([](ruvia::pool_lease_acquire_operation acquire, std::optional<ruvia::pool_lease>& out) -> ruvia::task<void> {
            out.emplace((co_await acquire).take_value());
        }(std::move(pending), successor));
        first = std::move(second);
        EXPECT_FALSE(first.valid());
        EXPECT_THROW((void)second.slot(), std::logic_error);
        EXPECT_EQ(pool.leased_count(), 1U);
        co_await waiters.join();
        EXPECT_EQ(successor->slot(), old_slot);
        {
            const auto reused = pool.try_acquire().value();
            EXPECT_EQ(reused.slot(), new_slot);
            first.release();
            second.release();
            EXPECT_FALSE(pool.try_acquire());
        }
        EXPECT_EQ(pool.leased_count(), 1U);
        successor.reset();
        EXPECT_EQ(pool.leased_count(), 0U);
    });
}

TEST(Ruvia, pool_lease_scheduler_try_acquire_validation_and_lifecycle) {
    using namespace ruvia::test::worker_wait_tests;
    // Zero capacity, try_acquire saturation/reuse/close, and awaiter destruction before resume.
    ruvia::test::post_on_io_loop([](const ruvia::worker_ref& worker) {
        EXPECT_THROW((void)ruvia::pool_lease_scheduler(0, worker), std::invalid_argument);
        ruvia::pool_lease_scheduler scheduler(2, worker);
        auto first = scheduler.try_acquire();
        const auto second = scheduler.try_acquire();
        ASSERT_TRUE(first.has_value());
        ASSERT_TRUE(second.has_value());
        const auto index = first->slot();
        EXPECT_NE(index, second->slot());
        EXPECT_FALSE(scheduler.try_acquire().has_value());
        first->release();
        EXPECT_THROW((void)first->slot(), std::logic_error);
        const auto reacquired = scheduler.try_acquire();
        ASSERT_TRUE(reacquired.has_value());
        EXPECT_EQ(reacquired->slot(), index);
        first->release();
        first.reset();
        EXPECT_FALSE(scheduler.try_acquire());
        EXPECT_TRUE(scheduler.close());
        EXPECT_FALSE(scheduler.try_acquire().has_value());

        ruvia::pool_lease_scheduler pool(1, worker);
        {
            auto op = pool.acquire();
            EXPECT_TRUE(op.await_ready());
        }
        EXPECT_TRUE(pool.try_acquire().has_value());
        const auto fail_after_acquire = [&pool] {
            const auto held = pool.try_acquire().value();
            throw std::runtime_error("failed after admission");
        };
        EXPECT_THROW(fail_after_acquire(), std::runtime_error);
        EXPECT_EQ(pool.leased_count(), 0U);
    });

    // Full wait_bounds / timeout / cancellation / handoff / close matrix.
    ruvia::test::run_on_io_loop([](asio::io_context& io, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        // Basic acquire, handoff, close, and moved-from rejection.
        {
            ruvia::pool_lease_scheduler scheduler(1, worker);
            {
                auto discarded = scheduler.acquire();
                static_cast<void>(discarded);
            }
            auto first = (co_await scheduler.acquire()).take_value();
            const auto index = first.slot();
            first.release();
            auto reacquired = (co_await scheduler.acquire()).take_value();
            EXPECT_EQ(reacquired.slot(), index);

            bool released = false;
            asio::post(io, [&released, lease = std::move(reacquired)]() mutable {
                lease.release();
                released = true;
            });
            auto handed_off = (co_await scheduler.acquire()).take_value();
            EXPECT_TRUE(released);
            EXPECT_EQ(handed_off.slot(), index);

            asio::post(io, [&scheduler] {
                static_cast<void>(scheduler.close());
            });
            EXPECT_EQ((co_await scheduler.acquire()).status(), ruvia::wait_status::closed);
            EXPECT_TRUE(scheduler.closed());
            EXPECT_FALSE(scheduler.close());
            handed_off.release();
            EXPECT_EQ((co_await scheduler.acquire()).status(), ruvia::wait_status::closed);

            auto moved_acquire = scheduler.acquire();
            auto target_acquire = std::move(moved_acquire);
            static_cast<void>(target_acquire);
            EXPECT_THROW((void)co_await std::move(moved_acquire), std::logic_error);
        }

        // Timeout bounds: invalid non-positive, passed deadline, relative, absolute, saturation.
        {
            ruvia::pool_lease_scheduler scheduler(1, worker);
            auto held = scheduler.try_acquire().value();
            const auto index = held.slot();
            EXPECT_THROW(static_cast<void>(scheduler.acquire({.timeout_ = std::chrono::milliseconds(0)})), std::invalid_argument);
            EXPECT_THROW(static_cast<void>(scheduler.acquire({.timeout_ = std::chrono::milliseconds(-5)})), std::invalid_argument);
            EXPECT_EQ((co_await scheduler.acquire({.timeout_ = ruvia::operation_timeout(std::chrono::steady_clock::time_point{})})).status(), ruvia::wait_status::timed_out);
            EXPECT_EQ((co_await scheduler.acquire({.timeout_ = std::chrono::milliseconds(1)})).status(), ruvia::wait_status::timed_out);
            EXPECT_EQ((co_await scheduler.acquire({.timeout_ = ruvia::operation_timeout(std::chrono::steady_clock::now() + std::chrono::milliseconds(1))})).status(), ruvia::wait_status::timed_out);

            // Passed deadline does not steal same-turn release.
            const ruvia::operation_timeout passed(std::chrono::steady_clock::time_point{});
            const ruvia::operation_timeout now(std::chrono::steady_clock::now());
            std::optional<ruvia::wait_status> zero_status;
            std::optional<ruvia::wait_status> past_status;
            ruvia::task_group scope(worker);
            scope.spawn(observe_waiter(scheduler, now, {}, zero_status));
            scope.spawn(observe_waiter(scheduler, passed, {}, past_status));
            held.release();
            co_await scope.join();
            EXPECT_EQ(zero_status, ruvia::wait_status::timed_out);
            EXPECT_EQ(past_status, ruvia::wait_status::timed_out);
            auto reacquired = co_await scheduler.acquire({.timeout_ = passed});
            EXPECT_TRUE(reacquired.has_value());
            if (reacquired.has_value()) {
                EXPECT_EQ(reacquired.value().slot(), index);
            }

            // Saturated timeout does not wrap into the past before close.
            asio::post(io, [&scheduler] {
                static_cast<void>(scheduler.close());
            });
            EXPECT_EQ((co_await scheduler.acquire({.timeout_ = std::chrono::milliseconds::max()})).status(), ruvia::wait_status::closed);
        }

        // Cancellation commits before same-stack close.
        {
            ruvia::pool_lease_scheduler scheduler(1, worker);
            auto held = scheduler.try_acquire().value();
            ruvia::stop_source source;
            asio::post(io, [&scheduler, &source] {
                source.request_stop();
                static_cast<void>(scheduler.close());
            });
            EXPECT_EQ((co_await scheduler.acquire({.stop_token_ = source.token()})).status(), ruvia::wait_status::cancelled);
        }

        // Mixed waiters: cancel + timeout + handoff on release.
        {
            ruvia::pool_lease_scheduler scheduler(1, worker);
            auto held = scheduler.try_acquire().value();
            ruvia::stop_source cancellation;
            std::optional<ruvia::wait_status> cancelled;
            std::optional<ruvia::wait_status> timed_out;
            std::optional<ruvia::wait_status> leased;
            auto expire_then_release = [](ruvia::pool_lease_scheduler& sched, ruvia::pool_lease& lease, ruvia::stop_source& stop, std::optional<ruvia::wait_status>& out) -> ruvia::task<void> {
                out = (co_await sched.acquire({.timeout_ = std::chrono::milliseconds(1)})).status();
                stop.request_stop();
                lease.release();
            };
            ruvia::task_group scope(worker);
            scope.spawn(observe_waiter(scheduler, std::nullopt, cancellation.token(), cancelled));
            scope.spawn(expire_then_release(scheduler, held, cancellation, timed_out));
            scope.spawn(observe_waiter(scheduler, std::chrono::seconds(30), {}, leased));
            co_await scope.join();
            EXPECT_EQ(cancelled, ruvia::wait_status::cancelled);
            EXPECT_EQ(timed_out, ruvia::wait_status::timed_out);
            EXPECT_EQ(leased, ruvia::wait_status::value);
        }
    });
}

TEST(Ruvia, pool_lease_long_handoff_chain_and_committed_handoff) {
    using namespace ruvia::test::worker_wait_tests;
    ruvia::test::run_on_io_loop([](const ruvia::worker_ref& worker) -> ruvia::task<void> {
        // 512-waiter chain keeps stack depth == 1 and strict FIFO order.
        {
            constexpr std::size_t waiter_count = 512;
            ruvia::pool_lease_scheduler scheduler(1, worker);
            ruvia::task_group scope(worker);
            std::size_t depth = 0;
            std::size_t peak = 0;
            std::size_t completed = 0;
            bool ordered = true;
            auto step = [](ruvia::pool_lease_scheduler& sched, std::size_t& cur_depth, std::size_t& max_depth, std::size_t& done, bool& fifo, std::size_t idx) -> ruvia::task<void> {
                auto result = co_await sched.acquire();
                if (!result.has_value()) {
                    fifo = false;
                    co_return;
                }
                fifo = fifo && done == idx;
                ++done;
                max_depth = (std::max)(max_depth, ++cur_depth);
                std::move(result).take_value().release();
                --cur_depth;
            };
            auto held = scheduler.try_acquire().value();
            for (std::size_t i = 0; i != waiter_count; ++i) {
                scope.spawn(step(scheduler, depth, peak, completed, ordered, i));
            }
            held.release();
            co_await scope.join();
            EXPECT_EQ(peak, 1U);
            EXPECT_EQ(depth, 0U);
            EXPECT_EQ(completed, waiter_count);
            EXPECT_TRUE(ordered);
        }

        // Committed handoff is deferred and survives subsequent cancel and close.
        {
            ruvia::pool_lease_scheduler scheduler(1, worker);
            ruvia::task_group scope(worker);
            ruvia::stop_source cancellation;
            std::optional<ruvia::wait_status> handed_off;
            std::optional<ruvia::wait_status> closed;
            auto held = scheduler.try_acquire().value();
            scope.spawn(observe_waiter(scheduler, std::chrono::seconds(30), cancellation.token(), handed_off));
            scope.spawn(observe_waiter(scheduler, std::nullopt, {}, closed));
            held.release();
            EXPECT_FALSE(handed_off.has_value());
            cancellation.request_stop();
            static_cast<void>(scheduler.close());
            co_await scope.join();
            EXPECT_EQ(handed_off, ruvia::wait_status::value);
            EXPECT_EQ(closed, ruvia::wait_status::closed);
        }
    });
}

TEST(Ruvia, pool_lease_lazy_acquire_owns_options_and_worker_binding) {
    for (const bool with_stop_token : {false, true}) {
        SCOPED_TRACE(with_stop_token);
        ruvia::test::handoff_worker owner;
        ruvia::pool_lease_scheduler scheduler(1, owner.worker_);
        std::optional<ruvia::pool_lease_acquire_operation> pending;
        {
            std::optional<ruvia::timeout_duration> timeout = std::chrono::milliseconds(1);
            ruvia::stop_source unused_stop;
            pending.emplace(with_stop_token ? scheduler.acquire({.timeout_ = timeout, .stop_token_ = unused_stop.token()}) : scheduler.acquire({.timeout_ = timeout}));
            timeout.reset();
        }
        auto prepared = std::move(*pending);
        pending.reset();
        ruvia::test::run_worker_tasks(owner.attachment_, [](ruvia::pool_lease_scheduler& pool, ruvia::pool_lease_acquire_operation op) -> ruvia::task<void> {
            const auto held = pool.try_acquire().value();
            EXPECT_EQ((co_await std::move(op)).status(), ruvia::wait_status::timed_out);
        }(scheduler, std::move(prepared)));
    }

    // Retains worker binding after temporary worker_ref dies; unstarted op releases reservation cleanly.
    ruvia::test::handoff_worker owner;
    std::optional<ruvia::pool_lease_scheduler> scheduler;
    std::optional<ruvia::pool_lease_acquire_operation> pending;
    ruvia::stop_source source;
    {
        auto temporary_worker = owner.worker_;
        scheduler.emplace(1, temporary_worker);
        pending.emplace(scheduler->acquire({.stop_token_ = source.token()}));
    }
    {
        ruvia::pool_lease_scheduler temp(1, owner.worker_);
        ruvia::stop_source discarded_stop;
        auto discarded = temp.acquire({.stop_token_ = discarded_stop.token()});
        static_cast<void>(discarded);
    }
    auto prepared = std::move(*pending);
    pending.reset();
    ruvia::test::run_worker_tasks(owner.attachment_, [](ruvia::pool_lease_scheduler& pool, ruvia::pool_lease_acquire_operation op, ruvia::stop_source& stop) -> ruvia::task<void> {
        const auto held = pool.try_acquire().value();
        static_cast<void>(pool.worker().post([&stop] {
            stop.request_stop();
        }));
        EXPECT_EQ((co_await std::move(op)).status(), ruvia::wait_status::cancelled);
    }(*scheduler, std::move(prepared), source));
}

TEST(Ruvia, pool_lease_close_and_pre_suspend_admission_recheck) {
    using namespace ruvia::test::worker_wait_tests;
    ruvia::test::run_on_io_loop([](const ruvia::worker_ref& worker) -> ruvia::task<void> {
        // Close with outstanding lease rejects late acquires without inline waiter resumption.
        {
            ruvia::pool_lease_scheduler scheduler(1, worker);
            auto held = scheduler.try_acquire();
            EXPECT_TRUE(held.has_value());
            if (!held) {
                co_return;
            }
            ruvia::stop_source cancellation;
            std::optional<ruvia::wait_status> first;
            std::optional<ruvia::wait_status> second;
            ruvia::task_group scope(worker);
            scope.spawn(cancel_peer_on_leave(scheduler, cancellation, first));
            scope.spawn(observe_waiter(scheduler, std::nullopt, cancellation.token(), second));
            EXPECT_TRUE(scheduler.close());
            EXPECT_TRUE(cancellation.stop_requested());
            held.reset();
            EXPECT_TRUE(scheduler.closed());
            EXPECT_FALSE(scheduler.try_acquire().has_value());
            const auto late = co_await scheduler.acquire({.timeout_ = ruvia::operation_timeout(std::chrono::steady_clock::time_point::min()), .stop_token_ = cancellation.token()});
            EXPECT_EQ(late.status(), ruvia::wait_status::closed);
            EXPECT_FALSE(first.has_value());
            EXPECT_FALSE(second.has_value());
            co_await scope.join();
            EXPECT_EQ(first, ruvia::wait_status::closed);
            EXPECT_EQ(second, ruvia::wait_status::closed);
        }

        // Pre-suspend state changes settle before suspending without firing on_leave.
        {
            ruvia::pool_lease_scheduler scheduler(1, worker);
            int departures = 0;
            for (const auto expected : {ruvia::wait_status::value, ruvia::wait_status::cancelled, ruvia::wait_status::closed}) {
                auto held = scheduler.try_acquire().value();
                const auto index = held.slot();
                ruvia::stop_source cancellation;
                const ruvia::test::leave_probe observer{departures};
                auto pending = scheduler.acquire({.stop_token_ = cancellation.token()});
                pending.set_on_leave(ruvia::function_ref<void() noexcept>::from_member<&ruvia::test::leave_probe::notify>(observer));
                EXPECT_FALSE(pending.await_ready());
                if (expected == ruvia::wait_status::closed) {
                    EXPECT_TRUE(scheduler.close());
                }
                if (expected != ruvia::wait_status::value) {
                    cancellation.request_stop();
                }
                held.release();
                EXPECT_FALSE(pending.await_suspend(std::noop_coroutine()));
                auto result = pending.await_resume();
                EXPECT_EQ(result.status(), expected);
                if (result.has_value()) {
                    EXPECT_EQ(result.value().slot(), index);
                }
                EXPECT_EQ(departures, 0);
            }
        }
    });
}

TEST(Ruvia, pool_lease_cancellation_queue_ends_and_remote_stop) {
    using namespace ruvia::test::worker_wait_tests;
    ruvia::test::run_on_io_loop([](const ruvia::worker_ref& worker) -> ruvia::task<void> {
        // Cancelling both head & tail drains cleanly and hands off to middle & appended waiters.
        {
            ruvia::pool_lease_scheduler scheduler(1, worker);
            auto held = scheduler.try_acquire().value();
            const auto index = held.slot();
            ruvia::stop_source cancel_ends;
            ruvia::stop_source first_stop;
            ruvia::stop_source next_stop;
            std::optional<ruvia::wait_result<ruvia::pool_lease>> head;
            std::optional<ruvia::wait_result<ruvia::pool_lease>> first;
            std::optional<ruvia::wait_result<ruvia::pool_lease>> tail;
            std::optional<ruvia::wait_result<ruvia::pool_lease>> next;
            int departures = 0;
            ruvia::task_group queued(worker);
            ruvia::task_group appended(worker);
            queued.spawn(record_handoff(scheduler, cancel_ends.token(), head, &departures));
            queued.spawn(record_handoff(scheduler, first_stop.token(), first));
            queued.spawn(record_handoff(scheduler, cancel_ends.token(), tail, &departures));

            cancel_ends.request_stop();
            EXPECT_EQ(departures, 2);
            appended.spawn(record_handoff(scheduler, next_stop.token(), next));
            held.release();
            EXPECT_FALSE(scheduler.try_acquire().has_value());
            first_stop.request_stop();
            co_await queued.join();

            EXPECT_EQ(head->status(), ruvia::wait_status::cancelled);
            EXPECT_EQ(tail->status(), ruvia::wait_status::cancelled);
            EXPECT_TRUE(first->has_value());
            if (first->has_value()) {
                EXPECT_EQ(first->value().slot(), index);
                first.reset();
            }
            next_stop.request_stop();
            co_await appended.join();

            EXPECT_TRUE(next->has_value());
            if (next->has_value()) {
                EXPECT_EQ(next->value().slot(), index);
                next.reset();
            }
            const auto reused = scheduler.try_acquire();
            EXPECT_EQ(reused.value().slot(), index);
        }

        // Remote cross-thread stop only completes still-queued waiters.
        {
            ruvia::pool_lease_scheduler scheduler(1, worker);
            auto held = scheduler.try_acquire().value();
            const auto index = held.slot();
            ruvia::stop_source remote;
            std::optional<ruvia::wait_result<ruvia::pool_lease>> head;
            std::optional<ruvia::wait_result<ruvia::pool_lease>> next;
            std::optional<ruvia::wait_result<ruvia::pool_lease>> tail;
            int departures = 0;
            ruvia::task_group scope(worker);
            scope.spawn(record_handoff(scheduler, remote.token(), head, &departures));
            scope.spawn(record_handoff(scheduler, {}, next));
            scope.spawn(record_handoff(scheduler, remote.token(), tail, &departures));
            std::jthread([&remote] {
                remote.request_stop();
            }).join();
            EXPECT_EQ(departures, 0);

            held.release();
            EXPECT_EQ(departures, 1);
            co_await scope.join();
            EXPECT_EQ(departures, 2);
            EXPECT_EQ(head->status(), ruvia::wait_status::cancelled);
            EXPECT_EQ(tail->status(), ruvia::wait_status::cancelled);
            EXPECT_TRUE(next->has_value());
            if (next->has_value()) {
                EXPECT_EQ(next->value().slot(), index);
                next.reset();
            }
        }
    });
}

TEST(Ruvia, pool_lease_release_skips_expired_head_before_timer_dispatch) {
    using namespace ruvia::test::worker_wait_tests;
    ruvia::test::run_on_io_loop([](const ruvia::worker_ref& worker) -> ruvia::task<void> {
        ruvia::pool_lease_scheduler scheduler(1, worker);
        auto held = scheduler.try_acquire().value();
        const auto index = held.slot();
        std::optional<ruvia::wait_status> expired;
        std::optional<ruvia::wait_status> handed_off;
        ruvia::worker_timer_registration release_timer;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
        auto pending = scheduler.acquire({.timeout_ = ruvia::operation_timeout(deadline)});
        EXPECT_FALSE(pending.await_ready());
        EXPECT_TRUE(release_timer.schedule(worker, deadline, [&pending, &expired, &handed_off, &scheduler, &held](ruvia::worker_timer_status status) noexcept {
            EXPECT_EQ(status, ruvia::worker_timer_status::expired);
            EXPECT_FALSE(pending.await_suspend(std::noop_coroutine()));
            EXPECT_EQ(pending.await_resume().status(), ruvia::wait_status::timed_out);
            EXPECT_FALSE(expired.has_value());
            held.release();
            EXPECT_FALSE(handed_off.has_value());
            EXPECT_FALSE(scheduler.try_acquire().has_value());
        }));
        ruvia::task_group scope(worker);
        scope.spawn(observe_waiter(scheduler, ruvia::operation_timeout(deadline), {}, expired));
        scope.spawn(observe_waiter(scheduler, std::chrono::seconds(2), {}, handed_off));
        co_await scope.join();

        EXPECT_EQ(expired, ruvia::wait_status::timed_out);
        EXPECT_EQ(handed_off, ruvia::wait_status::value);
        const auto free_slot = scheduler.try_acquire();
        EXPECT_EQ(free_slot.value().slot(), index);
    });
}

TEST(Ruvia, pool_lease_release_observes_remote_shutdown_before_delivery) {
    using namespace ruvia::test::worker_wait_tests;
    ruvia::test::run_on_io_loop([](ruvia::worker_attachment& attachment, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        ruvia::pool_lease_scheduler scheduler(1, worker);
        auto held = scheduler.try_acquire().value();
        std::optional<ruvia::wait_result<ruvia::pool_lease>> first, second;
        int departures = 0;
        ruvia::task_group queued(worker);
        queued.spawn(record_handoff(scheduler, {}, first, &departures));
        queued.spawn(record_handoff(scheduler, {}, second, &departures));
        std::jthread([&attachment] {
            attachment.request_stop();
        }).join();
        EXPECT_EQ(departures, 0);
        held.release();
        EXPECT_EQ(departures, 2);
        EXPECT_FALSE(first);
        EXPECT_FALSE(second);
        EXPECT_EQ(scheduler.leased_count(), 0U);
        co_await queued.join();
        EXPECT_EQ(first->status(), ruvia::wait_status::worker_stopping);
        EXPECT_EQ(second->status(), ruvia::wait_status::worker_stopping);
    });
}

TEST(Ruvia, pool_lease_acquire_completes_with_worker_stopping) {
    using namespace ruvia::test::worker_wait_tests;
    ruvia::test::run_on_io_loop([](ruvia::worker_attachment& attachment, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        ruvia::pool_lease_scheduler scheduler(1, worker);
        auto held = scheduler.try_acquire().value();
        std::optional<ruvia::wait_status> queued;
        std::optional<ruvia::wait_status> timed;
        ruvia::stop_source cancellation;
        ruvia::task_group scope(worker);
        scope.spawn(cancel_peer_on_leave(scheduler, cancellation, queued));
        scope.spawn(observe_waiter(scheduler, std::chrono::seconds(30), cancellation.token(), timed));
        auto pending = scheduler.acquire();
        EXPECT_FALSE(pending.await_ready());
        static_cast<void>(worker.post([&attachment] {
            attachment.request_stop();
        }));
        co_await scope.join();
        EXPECT_TRUE(cancellation.stop_requested());
        EXPECT_FALSE(pending.await_suspend(std::noop_coroutine()));
        EXPECT_EQ(pending.await_resume().status(), ruvia::wait_status::worker_stopping);
        EXPECT_EQ((co_await scheduler.acquire({.timeout_ = std::chrono::seconds(30)})).status(), ruvia::wait_status::worker_stopping);
        held.release();
        const auto free_slot = co_await scheduler.acquire();
        EXPECT_EQ(queued, ruvia::wait_status::worker_stopping);
        EXPECT_EQ(timed, ruvia::wait_status::worker_stopping);
        EXPECT_TRUE(free_slot.has_value());
    });
}

TEST(Ruvia, intrusive_list_rejects_foreign_removal_and_duplicate_membership_without_reordering) {
    using namespace ruvia::test::worker_wait_tests;
    queue_node first, middle, last, other;
    pending_list pending, foreign;
    ruvia::intrusive_list<queue_node, &queue_node::idle_> idle;
    foreign.push_back(other);
    idle.push_back(middle);
    for (auto* node : {std::addressof(first), std::addressof(middle), std::addressof(last)}) {
        pending.push_back(*node);
    }
    for (auto* node : {std::addressof(first), std::addressof(middle), std::addressof(last)}) {
        EXPECT_FALSE(foreign.contains(*node));
        EXPECT_FALSE(foreign.remove(*node));
        EXPECT_THROW(foreign.push_back(*node), std::logic_error);
        EXPECT_THROW(pending.push_back(*node), std::logic_error);
        EXPECT_TRUE(pending.contains(*node));
    }
    EXPECT_EQ(pending.size(), 3U);
    EXPECT_EQ(foreign.size(), 1U);
    EXPECT_EQ(foreign.try_pop_front(), std::addressof(other));
    EXPECT_EQ(pending.front(), std::addressof(first));
    EXPECT_EQ(middle.pending_.previous(), std::addressof(first));
    EXPECT_EQ(middle.pending_.next(), std::addressof(last));
    EXPECT_TRUE(pending.remove(middle));
    EXPECT_FALSE(pending.remove(middle));
    EXPECT_EQ(first.pending_.next(), std::addressof(last));
    EXPECT_EQ(last.pending_.previous(), std::addressof(first));
    EXPECT_TRUE(idle.contains(middle));
    foreign.push_back(middle);
    EXPECT_TRUE(pending.remove(last));
    EXPECT_EQ(first.pending_.next(), nullptr);
    pending.push_back(last);
    EXPECT_EQ(pending.try_pop_front(), std::addressof(first));
    EXPECT_EQ(last.pending_.previous(), nullptr);
    EXPECT_EQ(pending.try_pop_front(), std::addressof(last));
    EXPECT_EQ(pending.try_pop_front(), nullptr);
    EXPECT_TRUE(pending.empty());
    EXPECT_EQ(foreign.try_pop_front(), std::addressof(middle));
    EXPECT_EQ(idle.try_pop_front(), std::addressof(middle));
}

TEST(Ruvia, intrusive_list_visitors_can_retire_the_current_node_and_lists_release_live_links) {
    using namespace ruvia::test::worker_wait_tests;
    std::array<std::optional<queue_node>, 3> nodes;
    queue_node survivor;
    {
        pending_list pending;
        for (auto& node : nodes) {
            pending.push_back(node.emplace());
        }
        std::size_t index = 0;
        pending.for_each([&pending, &nodes, &index](queue_node& node) {
            ASSERT_LT(index, nodes.size());
            EXPECT_EQ(std::addressof(node), std::addressof(*nodes[index]));
            ASSERT_TRUE(pending.remove(node));
            nodes[index++].reset();
        });
        EXPECT_EQ(index, nodes.size());
        EXPECT_TRUE(pending.empty());
        pending.push_back(survivor);
    }
    EXPECT_FALSE(survivor.pending_.linked());
    pending_list reused;
    reused.push_back(survivor);
    reused.clear();
    EXPECT_FALSE(survivor.pending_.linked());
    EXPECT_EQ(reused.size(), 0U);
}

TEST(RuviaDeathTest, intrusive_list_link_cannot_die_while_registered) {
    using namespace ruvia::test::worker_wait_tests;
    ASSERT_EXIT(
        {
            pending_list pending;
            {
                queue_node node;
                pending.push_back(node);
                ruvia::test::exit_success_on_terminate();
            }
            std::_Exit(EXIT_FAILURE);
        },
        ::testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(Ruvia, pool_lease_typed_on_leave_contracts) {
    static_assert(ruvia::suspend_race_value<void>);
    static_assert(ruvia::suspend_race_value<int>);
    static_assert(!ruvia::suspend_race_value<const int>);

    int left_count = 0;
    ruvia::test::run_on_io_loop([&left_count](const ruvia::worker_ref& worker) -> ruvia::task<void> {
        // Mutable leave callback on pool_lease_scheduler cancel.
        {
            ruvia::pool_lease_scheduler scheduler(1, worker);
            EXPECT_EQ(scheduler.worker().id(), worker.id());
            auto held = scheduler.try_acquire().value();
            ruvia::stop_source cancel;
            ruvia::test::leave_probe probe{left_count};
            auto op = scheduler.acquire({.stop_token_ = cancel.token()});
            op.set_on_leave(ruvia::function_ref<void() noexcept>::from_member<&ruvia::test::leave_probe::mutate>(probe));
            ruvia::task_group scope(worker);
            scope.spawn([](ruvia::pool_lease_acquire_operation acquire_op) -> ruvia::task<void> {
                EXPECT_EQ((co_await std::move(acquire_op)).status(), ruvia::wait_status::cancelled);
            }(std::move(op)));
            cancel.request_stop();
            co_await scope.join();
            EXPECT_EQ(left_count, 1);
        }
    });
}
