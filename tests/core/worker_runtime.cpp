#include "ruvia/worker_runtime.h"

#include <atomic>
#include <chrono>
#include <coroutine>
#include <cstdlib>
#include <exception>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <semaphore>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#ifndef _WIN32
#include <pthread.h>
#endif

#include <asio/io_context.hpp>
#include <asio/post.hpp>
#include <asio/steady_timer.hpp>

#include "ruvia/asio_bridge.h"
#include "ruvia/event_loop.h"
#include "ruvia/failure_report.h"
#include "ruvia/move_only_function.h"
#include "ruvia/task_scope.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_signal.h"
#include "ruvia/worker_timer.h"
#include "ruvia/worker_wait.h"
#include "worker_task_fixture.h"

namespace worker_runtime_test {

using state = ruvia::worker_runtime_state;

TEST(Ruvia, worker_runtime_hook_moves_can_query_failure_during_configuration) {
    ruvia::worker_runtime runtime;
    bool armed = false;
    bool started = false;
    struct hook final {
        ruvia::worker_runtime* runtime_;
        bool* armed_;
        bool* started_;

        hook(ruvia::worker_runtime& runtime_value, bool& armed_value, bool* started_value) :
            runtime_(&runtime_value),
            armed_(&armed_value),
            started_(started_value) {}
        hook(const hook&) = delete;
        hook(hook&& other) noexcept :
            runtime_(other.runtime_),
            armed_(other.armed_),
            started_(other.started_) {
            if (*armed_) {
                (void)runtime_->observe_failure();
            }
        }
        void operator()() noexcept {
            if (started_ != nullptr) {
                *started_ = true;
                runtime_->mark_ready();
            } else {
                runtime_->finalize();
            }
        }
    };
    ruvia::worker_runtime_hooks hooks;
    hooks.startup_ = hook(runtime, armed, &started);
    hooks.stop_admission_ = hook(runtime, armed, nullptr);
    armed = true;
    runtime.configure(std::move(hooks));
    EXPECT_TRUE(runtime.start());
    EXPECT_TRUE(runtime.wait_until_ready());
    runtime.request_stop();
    runtime.join();
    EXPECT_TRUE(started);
}

TEST(Ruvia, worker_runtime_finalize_hook_move_can_reenter_finalize) {
    ruvia::worker_runtime runtime;
    bool armed = false;
    bool invoked = false;
    struct hook final {
        ruvia::worker_runtime* runtime_;
        bool* armed_;
        bool* invoked_;

        hook(ruvia::worker_runtime& owner, bool& armed_value, bool& invoked_value) :
            runtime_(&owner),
            armed_(&armed_value),
            invoked_(&invoked_value) {}
        hook(const hook&) = delete;
        hook(hook&& other) noexcept :
            runtime_(other.runtime_),
            armed_(other.armed_),
            invoked_(other.invoked_) {
            if (*armed_) {
                runtime_->finalize();
            }
        }
        ~hook() {
            if (*armed_) {
                runtime_->finalize();
            }
        }
        void operator()() noexcept {
            *invoked_ = true;
        }
    };
    runtime.configure({.finalize_ = hook(runtime, armed, invoked)});
    armed = true;
    runtime.finalize();
    runtime.join();
    EXPECT_TRUE(invoked);
}

TEST(Ruvia, worker_runtime_drains_accepted_work_before_start) {
    ruvia::worker_runtime runtime;
    const auto worker_value = runtime.worker();
    const auto caller = std::this_thread::get_id();
    bool owner_affine{};
    bool ran{};
    EXPECT_TRUE(worker_value
            .post([&] {
        owner_affine = worker_value.is_current() && std::this_thread::get_id() != caller;
        ran = true;
    }).accepted());
    runtime.join();
    EXPECT_TRUE(ran);
    EXPECT_TRUE(owner_affine);
    EXPECT_EQ(runtime.state(), state::stopped);
    EXPECT_TRUE(!worker_value.valid());
    EXPECT_TRUE(!worker_value.post([] {}).accepted());
    EXPECT_TRUE(!runtime.start());
}

// Own the suspended frame through join, even if its resumption is lost.
struct runtime_stop_continuation final {
    struct promise_type final {
        runtime_stop_continuation get_return_object() noexcept {
            return runtime_stop_continuation(std::coroutine_handle<promise_type>::from_promise(*this));
        }
        std::suspend_always initial_suspend() noexcept {
            return {};
        }
        std::suspend_always final_suspend() noexcept {
            return {};
        }
        void return_void() noexcept {}
        void unhandled_exception() noexcept {
            std::terminate();
        }
    };

    explicit runtime_stop_continuation(std::coroutine_handle<> continuation) noexcept :
        continuation_(continuation) {}
    runtime_stop_continuation(const runtime_stop_continuation&) = delete;
    runtime_stop_continuation& operator=(const runtime_stop_continuation&) = delete;
    ~runtime_stop_continuation() {
        continuation_.destroy();
    }

    const std::coroutine_handle<> continuation_;
};

runtime_stop_continuation receive_runtime_stop_result(const ruvia::worker_ref& worker, const int& settled_result, int& delivered_result) {
    co_await std::suspend_always{};
    EXPECT_TRUE(worker.is_current());
    EXPECT_FALSE(worker.accepting());
    delivered_result = settled_result;
}

TEST(Ruvia, worker_runtime_drains_accepted_work_and_settled_continuation_on_stop) {
    for (const auto policy : {ruvia::worker_io_policy::synchronized, ruvia::worker_io_policy::single_owner}) {
        SCOPED_TRACE(static_cast<int>(policy));
        int settled_result = 0;
        int delivered_result = 0;
        int work_runs = 0;
        bool shutdown_saw_drained_work = false;
        std::promise<void> release_owner;
        auto release = release_owner.get_future();
        ruvia::worker_runtime runtime({.queue_capacity_ = 1, .io_policy_ = policy});
        const auto worker = runtime.worker();
        auto stop_coro = receive_runtime_stop_result(worker, settled_result, delivered_result);
        runtime.configure({
            .startup_ =
                [&] {
            stop_coro.continuation_.resume();
            runtime.mark_ready();
            release.wait();
            worker.defer_resume(stop_coro.continuation_);
            EXPECT_EQ(delivered_result, 0);
        },
            .shutdown_ = [&]() noexcept {
            shutdown_saw_drained_work = worker.is_current() && work_runs == 1 && delivered_result == 42;
        },
        });

        ASSERT_TRUE(runtime.start());
        EXPECT_TRUE(runtime.wait_until_ready());
        // The startup turn is still held, so neither the accepted post nor the
        // operation's settled value can be delivered before stop closes admission.
        const auto accepted = worker.post([&] {
            EXPECT_TRUE(worker.is_current());
            EXPECT_FALSE(worker.accepting());
            ++work_runs;
        });
        EXPECT_EQ(accepted.status(), ruvia::post_status::accepted);
        settled_result = 42;
        runtime.request_stop();
        EXPECT_EQ(worker.post([] {}).status(), ruvia::post_status::stopping);
        release_owner.set_value();
        runtime.join();

        EXPECT_EQ(work_runs, 1);
        EXPECT_EQ(delivered_result, 42);
        EXPECT_TRUE(shutdown_saw_drained_work);
        EXPECT_EQ(runtime.observe_failure(), nullptr);
    }
}

TEST(Ruvia, worker_defer_resume_preserves_fifo_across_runner_guard) {
    asio::io_context io_context;
    ruvia::event_loop_attachment attachment(io_context, {.queue_capacity_ = 1});
    const auto loop = attachment.loop();
    const auto& worker = loop.worker();
    std::vector<int> resumed;
    const auto record = [](const ruvia::worker_ref& owner, std::vector<int>& order, int value) -> runtime_stop_continuation {
        EXPECT_TRUE(owner.is_current());
        order.push_back(value);
        co_return;
    };
    auto first = record(worker, resumed, 1);
    auto second = record(worker, resumed, 2);
    auto third = record(worker, resumed, 3);

    asio::post(io_context, [&worker, &first] {
        worker.defer_resume(first.continuation_);
    });
    {
        const ruvia::event_loop_runner_guard runner(attachment);
        EXPECT_EQ(io_context.run_one(), 1U);
    }
    worker.defer_resume(second.continuation_);
    worker.defer_resume(third.continuation_);
    EXPECT_TRUE(resumed.empty());

    attachment.request_stop();
    attachment.run();
    EXPECT_EQ(resumed, (std::vector<int>{1, 2, 3}));
}

TEST(Ruvia, worker_runtime_cold_stop_cancels_io_and_reclaims_inputs_before_shutdown) {
    ruvia::worker_runtime runtime;
    const auto worker = runtime.worker();
    asio::steady_timer timer(ruvia::asio_context(runtime));
    // 上下文分配的控制块在 worker 释放强引用，在调用线程释放最后的弱引用。
    auto payload = std::allocate_shared<int>(asio::execution_context::allocator<int>(ruvia::asio_context(runtime)), 42);
    std::weak_ptr<int> lifetime = payload;
    bool completion_on_owner = false;
    bool shutdown_after_completion = false;
    timer.expires_after(std::chrono::hours(1));
    timer.async_wait([owned = std::move(payload), &worker, &completion_on_owner](const asio::error_code& error) {
        completion_on_owner = worker.is_current() && error == asio::error::operation_aborted && *owned == 42;
    });
    runtime.configure({
        .stop_admission_ =
            [&]() noexcept {
        timer.cancel();
        runtime.finalize();
    },
        .shutdown_ = [&]() noexcept {
        shutdown_after_completion = worker.is_current() && completion_on_owner && lifetime.expired();
    },
    });
    runtime.request_stop();
    EXPECT_TRUE(!worker.accepting());
    EXPECT_TRUE(!runtime.wait_until_ready());
    EXPECT_TRUE(!runtime.wait_until_serving());
    runtime.join();
    EXPECT_TRUE(completion_on_owner);
    EXPECT_TRUE(shutdown_after_completion);
    EXPECT_TRUE(lifetime.expired());
    EXPECT_EQ(runtime.state(), state::stopped);
}

TEST(Ruvia, worker_runtime_keeps_owner_until_external_producers_quiesce) {
    ruvia::worker_runtime runtime({.io_policy_ = ruvia::worker_io_policy::single_owner});
    const auto worker_value = runtime.worker();
    std::promise<void> ready;
    std::promise<void> admission_stopped;
    std::atomic<bool> stopped_on_owner{};
    bool finalized_on_owner{};
    bool shutdown_on_owner{};
    std::vector<int> phases;
    runtime.configure({
        .startup_ =
            [&] {
        phases.push_back(1);
        ready.set_value();
    },
        .stop_admission_ =
            [&]() noexcept {
        phases.push_back(2);
        stopped_on_owner.store(worker_value.is_current());
        admission_stopped.set_value();
    },
        .finalize_ =
            [&]() noexcept {
        phases.push_back(3);
        finalized_on_owner = worker_value.is_current();
    },
        .shutdown_ = [&]() noexcept {
        phases.push_back(4);
        shutdown_on_owner = worker_value.is_current();
    },
    });
    EXPECT_TRUE(runtime.start());
    ready.get_future().get();
    runtime.request_stop();
    admission_stopped.get_future().get();
    EXPECT_TRUE(stopped_on_owner.load());
    EXPECT_EQ(runtime.state(), state::stopping);
    EXPECT_TRUE(worker_value.valid());
    EXPECT_TRUE(!worker_value.accepting());
    EXPECT_TRUE(!runtime.post_control([] {}));
    runtime.finalize();
    runtime.join();
    EXPECT_TRUE(finalized_on_owner);
    EXPECT_TRUE(shutdown_on_owner);
    EXPECT_EQ(phases, (std::vector<int>{1, 2, 3, 4}));
    EXPECT_TRUE(!worker_value.valid());
}

TEST(Ruvia, worker_runtime_failure_cancels_then_drains_io_before_shutdown) {
    ruvia::worker_runtime runtime;
    const auto worker_value = runtime.worker();
    asio::steady_timer timer(ruvia::asio_context(runtime));
    bool failure_on_owner{};
    bool completion_on_owner{};
    bool shutdown_after_completion{};
    std::exception_ptr reported;
    std::vector<int> phases;
    runtime.configure({
        .startup_ =
            [&] {
        timer.expires_after(std::chrono::hours(1));
        timer.async_wait([&](const asio::error_code& error) {
            completion_on_owner = worker_value.is_current() && error == asio::error::operation_aborted;
            phases.push_back(3);
        });
        throw std::runtime_error("owner initialization failed");
    },
        .stop_admission_ =
            [&]() noexcept {
        phases.push_back(2);
        timer.cancel();
        runtime.finalize();
    },
        .failure_ =
            [&](std::exception_ptr error) noexcept {
        phases.push_back(1);
        failure_on_owner = worker_value.is_current();
        reported = error;
    },
        .shutdown_ = [&]() noexcept {
        shutdown_after_completion = completion_on_owner && worker_value.is_current();
        phases.push_back(4);
    },
    });
    EXPECT_TRUE(runtime.start());
    runtime.join();
    EXPECT_TRUE(failure_on_owner);
    EXPECT_TRUE(shutdown_after_completion);
    EXPECT_EQ(reported, runtime.observe_failure());
    EXPECT_EQ(phases, (std::vector<int>{1, 2, 3, 4}));
    EXPECT_TRUE(runtime.observe_failure() != nullptr);
    EXPECT_TRUE(ruvia::test::throws_on([&] {
        (void)runtime.start();
    }));
}

TEST(Ruvia, worker_runtime_concurrent_stop_and_join_share_one_barrier) {
    for (int iteration = 0; iteration != 32; ++iteration) {
        ruvia::worker_runtime runtime;
        std::atomic<int> stops{};
        std::atomic<int> shutdowns{};
        runtime.configure({
            .stop_admission_ =
                [&]() noexcept {
            ++stops;
            runtime.finalize();
        },
            .shutdown_ = [&]() noexcept {
            ++shutdowns;
        },
        });
        if (iteration % 2 == 0) {
            EXPECT_TRUE(runtime.start());
        }
        std::thread first([&] {
            runtime.request_stop();
            runtime.join();
        });
        std::thread second([&] {
            runtime.request_stop();
            runtime.join();
        });
        first.join();
        second.join();
        EXPECT_EQ(stops.load(), 1);
        EXPECT_EQ(shutdowns.load(), 1);
        EXPECT_EQ(runtime.state(), state::stopped);
    }
}

TEST(Ruvia, worker_runtime_finalize_before_start_retires_on_owner) {
    ruvia::worker_runtime runtime;
    const auto worker_value = runtime.worker();
    bool startup_ran{};
    bool stop_ran{};
    bool finalizer_ran{};
    bool shutdown_ran{};
    runtime.configure({
        .startup_ =
            [&] {
        startup_ran = true;
    },
        .stop_admission_ =
            [&]() noexcept {
        stop_ran = worker_value.is_current();
    },
        .finalize_ =
            [&]() noexcept {
        finalizer_ran = worker_value.is_current();
    },
        .shutdown_ = [&]() noexcept {
        shutdown_ran = worker_value.is_current();
    },
    });
    runtime.finalize();
    runtime.join();
    EXPECT_TRUE(!startup_ran);
    EXPECT_TRUE(stop_ran);
    EXPECT_TRUE(finalizer_ran);
    EXPECT_TRUE(shutdown_ran);
}

TEST(Ruvia, worker_runtime_rejects_self_join_without_losing_cleanup) {
    ruvia::worker_runtime runtime;
    bool rejected{};
    runtime.configure({
        .startup_ = [&] {
        rejected = ruvia::test::throws_on([&] {
            runtime.join();
        });
    },
    });
    EXPECT_TRUE(runtime.start());
    runtime.join();
    EXPECT_TRUE(rejected);
    EXPECT_EQ(runtime.state(), state::stopped);
}

TEST(Ruvia, worker_runtime_rejects_waiting_for_its_own_pending_phase) {
    using namespace std::chrono_literals;
    for (const bool wait_for_serving : {false, true}) {
        SCOPED_TRACE(wait_for_serving);
        ruvia::worker_runtime runtime;
        std::promise<bool> rejected;
        auto outcome = rejected.get_future();
        runtime.configure({.startup_ = [&] {
            if (wait_for_serving) {
                runtime.mark_ready();
                EXPECT_TRUE(runtime.wait_until_ready());
            }
            try {
                (void)(wait_for_serving ? runtime.wait_until_serving() : runtime.wait_until_ready());
                rejected.set_value(false);
            } catch (const std::logic_error&) {
                rejected.set_value(true);
            }
        }});
        ASSERT_TRUE(runtime.start());
        // An external stop releases a regressed self-wait so join does not hang.
        EXPECT_EQ(outcome.wait_for(2s), std::future_status::ready);
        runtime.join();
        EXPECT_TRUE(outcome.get());
    }
}

TEST(Ruvia, worker_runtime_cold_shutdown_can_repeat_stop_and_rejects_self_join) {
    ruvia::worker_runtime runtime;
    int shutdowns = 0;
    bool self_join_rejected = false;
    bool admission_closed = false;
    runtime.configure({.shutdown_ = [&]() noexcept {
        ++shutdowns;
        runtime.request_stop();
        admission_closed = !runtime.worker().accepting();
        self_join_rejected = ruvia::test::throws_on([&] {
            runtime.join();
        });
    }});
    runtime.request_stop();
    runtime.join();
    EXPECT_EQ(shutdowns, 1);
    EXPECT_TRUE(self_join_rejected);
    EXPECT_TRUE(admission_closed);
    EXPECT_EQ(runtime.state(), state::stopped);
}

TEST(Ruvia, worker_runtime_serves_only_after_owner_published_readiness) {
    ruvia::worker_runtime runtime;
    const auto worker_value = runtime.worker();
    std::atomic<bool> served_on_owner{};
    std::atomic<int> serves{};
    runtime.configure({
        .startup_ =
            [&] {
        // Readiness may follow asynchronous startup work on the owner.
        EXPECT_TRUE(worker_value
                .post([&] {
            runtime.mark_ready();
        }).accepted());
    },
        .serve_ = [&] {
        ++serves;
        served_on_owner.store(worker_value.is_current());
    },
    });
    EXPECT_TRUE(runtime.start());
    EXPECT_TRUE(runtime.wait_until_ready());
    EXPECT_EQ(serves.load(), 0);
    runtime.request_serve();
    runtime.request_serve();
    EXPECT_TRUE(runtime.wait_until_serving());
    EXPECT_EQ(serves.load(), 1);
    EXPECT_TRUE(served_on_owner.load());
    runtime.join();
    EXPECT_TRUE(runtime.observe_failure() == nullptr);
}

TEST(Ruvia, worker_runtime_stop_before_readiness_aborts_startup) {
    ruvia::worker_runtime runtime;
    bool served{};
    runtime.configure({
        .serve_ = [&] {
        served = true;
    },
    });
    EXPECT_TRUE(runtime.start());
    runtime.request_stop();
    EXPECT_TRUE(!runtime.wait_until_ready());
    EXPECT_TRUE(!runtime.wait_until_serving());
    runtime.join();
    EXPECT_TRUE(!served);

    ruvia::worker_runtime unlaunched;
    int shutdowns = 0;
    unlaunched.configure({.shutdown_ = [&]() noexcept {
        ++shutdowns;
    }});
    unlaunched.request_stop();
    unlaunched.request_stop();
    EXPECT_TRUE(!unlaunched.wait_until_ready());
    EXPECT_TRUE(!unlaunched.wait_until_serving());
    unlaunched.join();
    EXPECT_EQ(shutdowns, 1);
}

TEST(Ruvia, worker_runtime_first_failure_wakes_waiters_and_reaches_hook_once) {
    ruvia::worker_runtime runtime;
    std::atomic<int> reports{};
    runtime.configure({
        .startup_ =
            [&] {
        (void)runtime.fail(std::make_exception_ptr(std::runtime_error("first")));
        (void)runtime.fail(std::make_exception_ptr(std::runtime_error("second")));
    },
        .failure_ = [&](std::exception_ptr) noexcept {
        ++reports;
    },
    });
    EXPECT_TRUE(runtime.start());
    std::string message;
    try {
        (void)runtime.wait_until_ready();
    } catch (const std::runtime_error& failure) {
        message = failure.what();
    }
    runtime.join();
    EXPECT_EQ(message, "first");
    EXPECT_EQ(reports.load(), 1);
    EXPECT_EQ(runtime.state(), state::stopped);
}

TEST(Ruvia, worker_runtime_failure_hook_keeps_its_capture_through_reentrant_destruction) {
    auto runtime = std::make_unique<ruvia::worker_runtime>();
    auto lifetime = std::make_shared<int>(1);
    const std::weak_ptr<int> observed = lifetime;
    bool survived = false;
    runtime->configure({.failure_ = [&runtime, &survived, &observed, owned = std::move(lifetime)](std::exception_ptr) noexcept {
        // Snapshot the observers so the check itself never depends on a retired closure.
        auto& result = survived;
        const auto& witness = observed;
        runtime.reset();
        result = !witness.expired();
    }});
    const bool first = runtime->fail(std::make_exception_ptr(std::runtime_error("external failure")));
    EXPECT_TRUE(first);
    EXPECT_TRUE(survived);
    EXPECT_TRUE(observed.expired());
}

TEST(Ruvia, worker_runtime_serve_failure_fails_the_runtime) {
    ruvia::worker_runtime runtime;
    runtime.configure({
        .startup_ =
            [&] {
        runtime.mark_ready();
    },
        .serve_ = [] {
        throw std::runtime_error("serve failed");
    },
    });
    EXPECT_TRUE(runtime.start());
    EXPECT_TRUE(runtime.wait_until_ready());
    runtime.request_serve();
    EXPECT_TRUE(ruvia::test::throws_on([&] {
        (void)runtime.wait_until_serving();
    }));
    runtime.join();
    EXPECT_TRUE(runtime.observe_failure() != nullptr);
}

TEST(Ruvia, worker_group_coordinates_startup_serving_and_retirement) {
    ruvia::worker_runtime first;
    ruvia::worker_runtime second;
    std::mutex order_mutex;
    std::vector<std::string> order;
    const auto record = [&](std::string_view event) {
        const std::lock_guard lock(order_mutex);
        order.emplace_back(event);
    };
    std::atomic<int> ready_count{};
    first.configure({
        .startup_ =
            [&] {
        ++ready_count;
        first.mark_ready();
    },
        .serve_ = [&] {
        record("serve first");
    },
    });
    second.configure({
        .startup_ =
            [&] {
        ++ready_count;
        second.mark_ready();
    },
        .serve_ = [&] {
        record("serve second");
    },
    });
    {
        ruvia::worker_group group;
        group.add(first);
        group.add(second);
        EXPECT_TRUE(group.start());
        EXPECT_EQ(ready_count.load(), 2);
        EXPECT_TRUE(group.serve());
        group.request_stop();
        EXPECT_TRUE(group.join() == nullptr);
    }
    EXPECT_EQ(order.size(), 2u);
    EXPECT_EQ(first.state(), state::stopped);
    EXPECT_EQ(second.state(), state::stopped);
}

TEST(Ruvia, worker_group_rejects_join_from_any_member_before_stopping) {
    ruvia::worker_runtime first;
    ruvia::worker_runtime second;
    std::promise<std::exception_ptr> rejected_join;
    ruvia::worker_group group;
    first.configure({.startup_ = [&] {
        first.mark_ready();
    }});
    second.configure({.startup_ = [&] {
        second.mark_ready();
    }});
    group.add(first);
    group.add(second);
    ASSERT_TRUE(group.start());
    ASSERT_TRUE(second.worker()
            .post([&] {
        rejected_join.set_value(group.join());
    }).accepted());

    const auto failure = rejected_join.get_future().get();
    EXPECT_FALSE(group.stop_requested());
    EXPECT_TRUE(first.worker().accepting());
    EXPECT_TRUE(second.worker().accepting());
    if (failure) {
        EXPECT_THROW(std::rethrow_exception(failure), std::logic_error);
    } else {
        ADD_FAILURE() << "a group member must not be able to join its group";
    }
    EXPECT_EQ(group.join(), nullptr);
    EXPECT_EQ(first.state(), state::stopped);
    EXPECT_EQ(second.state(), state::stopped);
}

struct runtime_phase_stop_observer final {
    explicit runtime_phase_stop_observer(ruvia::worker_runtime& runtime) :
        runtime_(runtime) {}

    [[nodiscard]] const ruvia::worker_ref& worker() const noexcept {
        return runtime_.worker();
    }

    void worker_stopping() noexcept {
        EXPECT_FALSE(runtime_.wait_until_ready());
        EXPECT_FALSE(runtime_.wait_until_serving());
        notified_ = true;
    }

    ruvia::worker_runtime& runtime_;
    bool notified_{false};
    ruvia::worker_shutdown_registration shutdown_registration_;
};

TEST(RuviaDeathTest, worker_runtime_aborts_pending_phases_before_stop_notifications) {
    const auto verify = [] {
        // An observer blocked on a phase cannot return to finish the stop.
        std::thread([] {
            std::this_thread::sleep_for(std::chrono::seconds(5));
            std::_Exit(2);
        }).detach();
        ruvia::worker_runtime runtime;
        const auto observer = ruvia::make_worker_wait_state<runtime_phase_stop_observer>(runtime);
        runtime.request_stop();
        EXPECT_TRUE(observer->notified_);
        runtime.join();
        std::_Exit(::testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
    };
    ASSERT_EXIT(verify(), ::testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(RuviaDeathTest, worker_runtime_rejects_join_from_concurrent_shutdown_notification) {
    const auto verify = [] {
        std::thread([] {
            std::this_thread::sleep_for(std::chrono::seconds(5));
            std::_Exit(2);
        }).detach();
        struct observer final {
            const ruvia::worker_ref& worker() const noexcept {
                return worker_;
            }
            void worker_stopping() noexcept {
                notify_();
            }

            ruvia::worker_ref worker_;
            ruvia::move_only_function<void()> notify_;
            ruvia::worker_shutdown_registration shutdown_registration_{};
        };
        ruvia::worker_runtime first, second;
        ruvia::worker_group group;
        group.add(first);
        group.add(second);
        bool notified = false;
        const auto joining = ruvia::make_worker_wait_state<observer>(second.worker(), [&] {
            notified = true;
            EXPECT_THROW(second.join(), std::logic_error);
        });
        const auto racing = ruvia::make_worker_wait_state<observer>(first.worker(), [&] {
            // The group stop hasn't reached second's dispatcher yet. This
            // caller notifies its observers, but didn't win its lifecycle stop.
            std::thread([&] {
                second.request_stop();
            }).join();
        });
        second.request_stop();
        EXPECT_TRUE(notified);
        EXPECT_EQ(group.join(), nullptr);
        std::_Exit(::testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
    };
    ASSERT_EXIT(verify(), ::testing::ExitedWithCode(EXIT_SUCCESS), "");
}

struct group_join_observer final {
    group_join_observer(ruvia::worker_group& group, ruvia::worker_ref worker) :
        group_(group),
        worker_(std::move(worker)) {}

    [[nodiscard]] const ruvia::worker_ref& worker() const noexcept {
        return worker_;
    }

    void worker_stopping() noexcept {
        failure_ = group_.join();
    }

    ruvia::worker_shutdown_registration shutdown_registration_;
    ruvia::worker_group& group_;
    ruvia::worker_ref worker_;
    std::exception_ptr failure_;
};

TEST(RuviaDeathTest, worker_group_rejects_join_from_stop_notification) {
    const auto verify = [] {
        // Bound a reentrant join that waits for its own stop dispatch.
        std::thread([] {
            std::this_thread::sleep_for(std::chrono::seconds(5));
            std::_Exit(2);
        }).detach();
        for (const bool stop_group : {false, true}) {
            ruvia::worker_runtime first;
            ruvia::worker_runtime second;
            ruvia::worker_group group;
            group.add(first);
            group.add(second);
            const auto observer = ruvia::make_worker_wait_state<group_join_observer>(group, first.worker());
            if (stop_group) {
                group.request_stop();
            } else {
                first.request_stop();
            }
            if (observer->failure_) {
                EXPECT_THROW(std::rethrow_exception(observer->failure_), std::logic_error);
            } else {
                ADD_FAILURE() << "stop notification must not join its worker group";
            }
            EXPECT_EQ(group.join(), nullptr);
            EXPECT_EQ(first.state(), state::stopped);
            EXPECT_EQ(second.state(), state::stopped);
        }
        std::_Exit(::testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
    };
    ASSERT_EXIT(verify(), ::testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(RuviaDeathTest, event_loop_pool_rejects_join_during_reserved_post_without_stopping) {
    const auto verify = [] {
        std::thread([] {
            std::this_thread::sleep_for(std::chrono::seconds(5));
            std::_Exit(2);
        }).detach();
        ruvia::event_loop_pool pool({.loop_count_ = 1, .blocking_pool_ = nullptr});
        const auto loop = pool.loop(0);
        bool ran = false;
        EXPECT_EQ(loop.worker().post_factory([&]() -> ruvia::move_only_function<void()> {
            EXPECT_THROW(pool.join(), std::logic_error);
            EXPECT_TRUE(loop.worker().accepting());
            return [&] {
                ran = true;
            };
        }),
            ruvia::post_status::accepted);
        pool.join();
        EXPECT_TRUE(ran);
        std::_Exit(::testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
    };
    ASSERT_EXIT(verify(), ::testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(Ruvia, worker_group_settled_join_refuses_a_late_first_failure) {
    ruvia::worker_runtime member;
    ruvia::worker_group group;
    group.add(member);
    ASSERT_EQ(group.join(), nullptr);
    EXPECT_FALSE(member.fail(std::make_exception_ptr(std::runtime_error("late failure"))));
    EXPECT_EQ(member.observe_failure(), nullptr);
}

TEST(Ruvia, event_loop_pool_stop_observer_cannot_consume_the_pool_failure) {
    struct observer final {
        ruvia::worker_shutdown_registration registration_;
        ruvia::event_loop_pool& pool_;
        bool rejected_{false};
        explicit observer(ruvia::event_loop_pool& pool) :
            pool_(pool) {}
        void worker_stopping() noexcept {
            try {
                pool_.join();
            } catch (const std::logic_error&) {
                rejected_ = true;
            }
        }
    };
    ruvia::event_loop_pool pool({.loop_count_ = 1, .blocking_pool_ = nullptr});
    const auto loop = pool.loop(0);
    auto listener = std::make_shared<observer>(pool);
    ASSERT_TRUE(loop.worker().register_shutdown(listener, &observer::registration_));
    loop.report_failure(std::make_exception_ptr(std::runtime_error("worker failed")));
    EXPECT_TRUE(listener->rejected_);
    EXPECT_THROW(pool.join(), std::runtime_error);
}

#ifndef _WIN32
TEST(RuviaDeathTest, worker_group_stops_many_members_on_a_bounded_stack) {
    const auto verify = [] {
        std::vector<std::unique_ptr<ruvia::worker_runtime>> members;
        ruvia::worker_group group;
        for (int index = 0; index != 512; ++index) {
            members.push_back(std::make_unique<ruvia::worker_runtime>(ruvia::worker_runtime_options{.queue_capacity_ = 2}));
            group.add(*members.back());
        }

        // Run stop on a bounded stack to catch dispatch nested once per member.
        pthread_attr_t attributes;
        if (::pthread_attr_init(&attributes) != 0) {
            std::_Exit(EXIT_FAILURE);
        }
        pthread_t thread;
        const auto stop_group = [](void* target) -> void* {
            static_cast<ruvia::worker_group*>(target)->request_stop();
            return nullptr;
        };
        if (::pthread_attr_setstacksize(&attributes, 64 * 1024) != 0 || ::pthread_create(&thread, &attributes, stop_group, &group) != 0) {
            std::_Exit(EXIT_FAILURE);
        }
        ::pthread_attr_destroy(&attributes);
        if (::pthread_join(thread, nullptr) != 0) {
            std::_Exit(EXIT_FAILURE);
        }
        for (const auto& member : members) {
            EXPECT_FALSE(member->worker().accepting());
        }
        EXPECT_EQ(group.join(), nullptr);
        std::_Exit(::testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
    };
    ASSERT_EXIT(verify(), ::testing::ExitedWithCode(EXIT_SUCCESS), "");
}
#endif

TEST(Ruvia, worker_group_stop_before_start_launches_nothing) {
    ruvia::worker_runtime member;
    std::atomic<bool> started{};
    member.configure({.startup_ = [&] {
        started.store(true);
    }});
    ruvia::worker_group group;
    group.add(member);
    group.request_stop();
    EXPECT_TRUE(group.stop_requested());
    EXPECT_TRUE(!group.start());
    EXPECT_TRUE(group.join() == nullptr);
    EXPECT_TRUE(!started.load());
}

TEST(Ruvia, worker_group_cold_shutdown_hooks_observe_and_reenter_stop) {
    ruvia::worker_runtime first;
    ruvia::worker_runtime second;
    ruvia::worker_group group;
    int shutdowns = 0;
    bool observed_stop = true;
    for (auto* member : {&first, &second}) {
        member->configure({.shutdown_ = [&]() noexcept {
            observed_stop = observed_stop && group.stop_requested();
            group.request_stop();
            ++shutdowns;
        }});
        group.add(*member);
    }
    group.request_stop();
    group.request_stop();
    EXPECT_TRUE(group.join() == nullptr);
    EXPECT_TRUE(observed_stop);
    EXPECT_EQ(shutdowns, 2);
    EXPECT_EQ(first.state(), state::stopped);
    EXPECT_EQ(second.state(), state::stopped);
}

TEST(Ruvia, worker_group_stop_during_startup_aborts_readiness_and_retires_members) {
    ruvia::worker_runtime first;
    ruvia::worker_runtime second;
    ruvia::worker_group group;
    bool second_served = false;
    bool second_retired = false;
    first.configure({.startup_ = [&] {
        group.request_stop();
        first.mark_ready();
    }});
    second.configure({
        .serve_ =
            [&] {
        second_served = true;
    },
        .shutdown_ = [&]() noexcept {
        second_retired = group.stop_requested() && second.worker().is_current();
        group.request_stop();
    },
    });
    group.add(first);
    group.add(second);
    EXPECT_TRUE(!group.start());
    EXPECT_TRUE(group.join() == nullptr);
    EXPECT_TRUE(!second_served);
    EXPECT_TRUE(second_retired);
    EXPECT_EQ(first.state(), state::stopped);
    EXPECT_EQ(second.state(), state::stopped);
}

TEST(Ruvia, worker_group_cold_retirement_waits_for_producer_shutdown) {
    ruvia::worker_runtime producer;
    ruvia::worker_runtime consumer;
    ruvia::worker_group group;
    std::binary_semaphore shutdown_started{0};
    std::binary_semaphore finish_shutdown{0};
    std::atomic<bool> shutdown_finished{};
    bool consumer_after_producer = false;
    bool admissions_closed = false;
    producer.configure({.shutdown_ = [&]() noexcept {
        group.request_stop();
        shutdown_started.release();
        finish_shutdown.acquire();
        shutdown_finished.store(true);
    }});
    consumer.configure({.shutdown_ = [&]() noexcept {
        consumer_after_producer = shutdown_finished.load() && producer.state() == state::stopped;
    }});
    group.add(producer);
    group.add(consumer);
    std::thread observer([&] {
        shutdown_started.acquire();
        group.request_stop();
        admissions_closed = !producer.worker().accepting() && !consumer.worker().accepting();
        finish_shutdown.release();
    });
    const auto failure = group.join();
    observer.join();
    EXPECT_TRUE(failure == nullptr);
    EXPECT_TRUE(admissions_closed);
    EXPECT_TRUE(consumer_after_producer);
    EXPECT_EQ(consumer.state(), state::stopped);
}

TEST(Ruvia, worker_group_external_failure_preserves_cause_while_hook_reenters_stop) {
    ruvia::worker_runtime producer;
    ruvia::worker_runtime consumer;
    ruvia::worker_group group;
    std::binary_semaphore failure_started{0};
    std::binary_semaphore finish_failure{0};
    bool stop_observed = false;
    bool accepted_work_ran = false;
    bool shutdown_on_owner = false;
    const auto error = std::make_exception_ptr(std::runtime_error("external producer failure"));
    producer.configure({
        .failure_ =
            [&](std::exception_ptr reported) noexcept {
        stop_observed = group.stop_requested() && reported == error;
        group.request_stop();
        failure_started.release();
        finish_failure.acquire();
    },
        .shutdown_ = [&]() noexcept {
        shutdown_on_owner = producer.worker().is_current();
    },
    });
    group.add(producer);
    group.add(consumer);
    EXPECT_TRUE(producer.worker()
            .post([&] {
        accepted_work_ran = true;
    }).accepted());
    std::thread reporter([&] {
        static_cast<void>(producer.fail(error));
    });
    failure_started.acquire();
    group.request_stop();
    const bool admissions_closed = !producer.worker().accepting() && !consumer.worker().accepting();
    std::string message;
    try {
        (void)group.start();
    } catch (const std::runtime_error& failure) {
        message = failure.what();
    }
    finish_failure.release();
    reporter.join();
    const auto failure = group.join();
    EXPECT_TRUE(stop_observed);
    EXPECT_TRUE(admissions_closed);
    EXPECT_EQ(message, "external producer failure");
    EXPECT_EQ(failure, error);
    EXPECT_TRUE(accepted_work_ran);
    EXPECT_TRUE(shutdown_on_owner);
    EXPECT_EQ(consumer.state(), state::stopped);
}

TEST(Ruvia, worker_group_rethrows_the_first_member_failure) {
    ruvia::worker_runtime healthy;
    ruvia::worker_runtime failing;
    healthy.configure({.startup_ = [&] {
        healthy.mark_ready();
    }});
    failing.configure({.startup_ = [] {
        throw std::runtime_error("member startup failed");
    }});
    ruvia::worker_group group;
    group.add(healthy);
    group.add(failing);
    std::string message;
    try {
        (void)group.start();
    } catch (const std::runtime_error& failure) {
        message = failure.what();
    }
    EXPECT_EQ(message, "member startup failed");
    const auto failure = group.join();
    EXPECT_TRUE(failure != nullptr);
    EXPECT_EQ(healthy.state(), state::stopped);
}

TEST(Ruvia, worker_group_join_returns_the_callers_primary_failure) {
    ruvia::worker_runtime failing;
    failing.configure({.startup_ = [] {
        throw std::runtime_error("member startup failed");
    }});
    ruvia::worker_group group;
    group.add(failing);
    bool start_threw = false;
    try {
        (void)group.start();
    } catch (const std::runtime_error&) {
        start_threw = true;
    }
    const auto primary = std::make_exception_ptr(std::logic_error("start hook failed"));
    EXPECT_TRUE(start_threw);
    EXPECT_TRUE(group.join(primary) == primary);
    EXPECT_TRUE(group.join() == primary);
    EXPECT_EQ(failing.state(), state::stopped);
}

TEST(RuviaDeathTest, worker_group_rejects_reentrant_join_during_failure_reporting) {
    const auto verify = [] {
        std::thread([] {
            std::this_thread::sleep_for(std::chrono::seconds(5));
            std::_Exit(2);
        }).detach();

        struct reentrant_failure final : std::exception {
            reentrant_failure(ruvia::worker_group& group, std::exception_ptr& rejected) noexcept :
                group_(group),
                rejected_(rejected) {}

            const char* what() const noexcept override {
                rejected_ = group_.join();
                return "additional worker test failure";
            }

            ruvia::worker_group& group_;
            std::exception_ptr& rejected_;
        };

        std::exception_ptr rejected;
        ruvia::worker_runtime member;
        ruvia::worker_group group;
        group.add(member);
        EXPECT_TRUE(member.fail(std::make_exception_ptr(reentrant_failure(group, rejected))));
        const auto primary = std::make_exception_ptr(std::runtime_error("primary failure"));
        EXPECT_EQ(group.join(primary), primary);
        ASSERT_NE(rejected, nullptr);
        EXPECT_THROW(std::rethrow_exception(rejected), std::logic_error);
        EXPECT_EQ(group.join(), primary);
        EXPECT_EQ(member.state(), state::stopped);
        std::_Exit(::testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
    };
    ASSERT_EXIT(verify(), ::testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(Ruvia, worker_group_serve_failure_closes_every_members_admission) {
    ruvia::worker_runtime producer;
    ruvia::worker_runtime consumer;
    std::atomic<int> failure_reports{};
    std::atomic<bool> consumer_served{};
    producer.configure({
        .startup_ =
            [&] {
        producer.mark_ready();
    },
        .serve_ =
            [&] {
        while (!consumer_served.load()) {
            std::this_thread::yield();
        }
        throw std::runtime_error("producer serve failed");
    },
        .failure_ = [&](std::exception_ptr) noexcept {
        ++failure_reports;
    },
    });
    consumer.configure({
        .startup_ =
            [&] {
        consumer.mark_ready();
    },
        .serve_ =
            [&] {
        consumer_served.store(true);
    },
        // The consumer stays stopping until its producer joins.
        .stop_admission_ = []() noexcept {},
    });
    ruvia::worker_group group;
    group.add(consumer);
    group.add(producer);
    const bool started = group.start();
    std::string message;
    try {
        (void)group.serve();
    } catch (const std::runtime_error& failure) {
        message = failure.what();
    }
    const bool group_stopping = group.stop_requested();
    const auto producer_state = producer.state();
    const auto consumer_state = consumer.state();
    const bool producer_accepting = producer.worker().accepting();
    const bool consumer_accepting = consumer.worker().accepting();
    const bool consumer_accepted_work = consumer.worker().post([] {}).accepted();
    consumer.finalize();
    const auto failure = group.join();

    EXPECT_TRUE(started);
    EXPECT_TRUE(consumer_served.load());
    EXPECT_EQ(message, "producer serve failed");
    EXPECT_TRUE(group_stopping);
    EXPECT_TRUE(producer_state == state::stopping || producer_state == state::stopped);
    EXPECT_EQ(consumer_state, state::stopping);
    EXPECT_TRUE(!producer_accepting && !consumer_accepting);
    EXPECT_TRUE(!consumer_accepted_work);
    EXPECT_TRUE(failure != nullptr);
    EXPECT_EQ(failure_reports.load(), 1);
    EXPECT_EQ(producer.state(), state::stopped);
    EXPECT_EQ(consumer.state(), state::stopped);
}

TEST(Ruvia, worker_group_member_exit_wakes_an_earlier_asynchronous_startup) {
    for (const bool with_failure : {false, true}) {
        ruvia::worker_runtime pending;
        ruvia::worker_runtime failing;
        asio::steady_timer startup_timer(ruvia::asio_context(pending));
        std::promise<void> startup_waiting;
        auto startup_waiting_future = startup_waiting.get_future();
        std::atomic<bool> startup_cancelled{};
        std::atomic<int> failure_reports{};
        std::weak_ptr<int> weak_payload;
        pending.configure({
            .startup_ =
                [&] {
            const auto payload = std::make_shared<int>(42);
            weak_payload = payload;
            startup_timer.expires_after(std::chrono::hours(1));
            startup_timer.async_wait([&, payload](const asio::error_code& error) {
                startup_cancelled.store(error == asio::error::operation_aborted && *payload == 42);
                if (!error) {
                    pending.mark_ready();
                }
            });
            startup_waiting.set_value();
        },
            .stop_admission_ = [&]() noexcept {
            startup_timer.cancel();
            pending.finalize();
        },
        });
        failing.configure({
            .startup_ =
                [&] {
            startup_waiting_future.wait();
            if (with_failure) {
                throw std::runtime_error("peer startup failed");
            }
            failing.request_stop();
        },
            .failure_ = [&](std::exception_ptr) noexcept {
            ++failure_reports;
        },
        });
        ruvia::worker_group group;
        group.add(pending);
        group.add(failing);
        std::promise<void> start_returned;
        auto start_returned_future = start_returned.get_future();
        std::atomic<bool> watchdog_fired{};
        std::thread watchdog([&] {
            if (start_returned_future.wait_for(std::chrono::seconds(2)) != std::future_status::ready) {
                watchdog_fired.store(true);
                group.request_stop();
            }
        });
        std::string message;
        bool started = false;
        try {
            started = group.start();
        } catch (const std::runtime_error& failure) {
            message = failure.what();
        }
        start_returned.set_value();
        watchdog.join();
        const bool group_stopping = group.stop_requested();
        const bool pending_accepting = pending.worker().accepting();
        const auto failure = group.join();

        EXPECT_TRUE(!watchdog_fired.load());
        EXPECT_TRUE(!started);
        EXPECT_EQ(message, with_failure ? "peer startup failed" : "worker stopped before the group was ready");
        EXPECT_TRUE(group_stopping);
        EXPECT_TRUE(!pending_accepting);
        EXPECT_EQ(failure != nullptr, with_failure);
        EXPECT_TRUE(startup_cancelled.load());
        EXPECT_TRUE(weak_payload.expired());
        EXPECT_EQ(failure_reports.load(), with_failure ? 1 : 0);
        EXPECT_EQ(pending.state(), state::stopped);
        EXPECT_EQ(failing.state(), state::stopped);
    }
}

TEST(Ruvia, worker_group_membership_is_exclusive_and_closes_at_launch_or_stop) {
    ruvia::worker_runtime member;
    ruvia::worker_runtime second;
    ruvia::worker_runtime third;
    member.configure({.startup_ = [&] {
        member.mark_ready();
    }});
    ruvia::worker_group group;
    group.add(member);
    const bool duplicate_rejected = ruvia::test::throws_on([&] {
        group.add(member);
    });
    bool other_group_rejected = false;
    bool stopped_group_rejected = false;
    {
        ruvia::worker_group other;
        other_group_rejected = ruvia::test::throws_on([&] {
            other.add(member);
        });
        other.add(second);
        other.request_stop();
        stopped_group_rejected = ruvia::test::throws_on([&] {
            other.add(third);
        });
        EXPECT_TRUE(other.join() == nullptr);
    }
    const bool started = group.start();
    const bool launched_group_rejected = ruvia::test::throws_on([&] {
        group.add(third);
    });
    const auto failure = group.join();
    const auto repeated_failure = group.join();
    // Rejected additions leave the new member available to its own owner.
    ruvia::worker_group third_group;
    third_group.add(third);
    EXPECT_TRUE(third_group.join() == nullptr);
    EXPECT_TRUE(duplicate_rejected);
    EXPECT_TRUE(other_group_rejected);
    EXPECT_TRUE(stopped_group_rejected);
    EXPECT_TRUE(started);
    EXPECT_TRUE(launched_group_rejected);
    EXPECT_TRUE(failure == nullptr && repeated_failure == failure);
}

TEST(Ruvia, worker_group_destruction_releases_observations_and_preserves_runtime_owners) {
    ruvia::worker_runtime member;
    ruvia::worker_runtime peer;
    std::atomic<int> failure_reports{};
    member.configure({
        .startup_ =
            [&] {
        member.mark_ready();
    },
        .failure_ = [&](std::exception_ptr) noexcept {
        ++failure_reports;
    },
    });
    peer.configure({.startup_ = [&] {
        peer.mark_ready();
    }});
    {
        ruvia::worker_group cold_owner;
        cold_owner.add(member);
    }
    {
        ruvia::worker_group group;
        group.add(member);
        group.add(peer);
        EXPECT_TRUE(group.start());
        EXPECT_TRUE(group.serve());
    }
    const bool members_still_running = member.state() == state::running && peer.state() == state::running;
    const auto error = std::make_exception_ptr(std::runtime_error("independent runtime failure"));
    const bool failure_recorded = member.fail(error);
    const bool peer_accepting = peer.worker().post([] {}).accepted();
    member.join();
    peer.join();
    EXPECT_TRUE(members_still_running);
    EXPECT_TRUE(failure_recorded);
    EXPECT_TRUE(peer_accepting);
    EXPECT_EQ(failure_reports.load(), 1);
    EXPECT_EQ(member.observe_failure(), error);
}

TEST(Ruvia, worker_group_failure_hook_can_release_completed_member_observations) {
    ruvia::worker_runtime failing;
    ruvia::worker_runtime peer;
    auto group = std::make_unique<ruvia::worker_group>();
    int failure_reports = 0;
    bool stop_observed = false;
    failing.configure({.failure_ = [&](std::exception_ptr) noexcept {
        ++failure_reports;
        stop_observed = group->stop_requested() && !peer.worker().accepting();
        // Member observations have retired before invoking the public hook.
        group.reset();
    }});
    group->add(failing);
    group->add(peer);
    const auto error = std::make_exception_ptr(std::runtime_error("externally reported failure"));
    const bool recorded = failing.fail(error);
    failing.join();
    peer.join();
    EXPECT_TRUE(recorded);
    EXPECT_TRUE(stop_observed);
    EXPECT_TRUE(group == nullptr);
    EXPECT_EQ(failure_reports, 1);
    EXPECT_EQ(failing.observe_failure(), error);
}

ruvia::task<void> hold_retirement(ruvia::worker_signal& gate_value, std::promise<void>& ready) {
    ready.set_value();
    co_await gate_value.wait();
}

struct cleanup_payload final {
    cleanup_payload(const ruvia::worker_ref& worker_value, bool& destroyed) :
        worker_(worker_value),
        destroyed_(destroyed) {}
    ~cleanup_payload() {
        destroyed_ = worker_.is_current();
    }
    const ruvia::worker_ref& worker_;
    bool& destroyed_;
};

TEST(Ruvia, event_loop_cleanup_drains_owned_inputs_after_business_admission_closes) {
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    const auto loop = pool.loop(0);
    const auto worker_value = loop.worker();
    ruvia::worker_signal gate(worker_value);
    std::promise<void> retirement_started;
    auto stop_callback_value = loop.on_stop([&] {
        return hold_retirement(gate, retirement_started);
    });
    pool.start();
    pool.request_stop();
    retirement_started.get_future().get();
    bool ran{};
    bool inputs_destroyed_on_owner{};
    EXPECT_TRUE(!loop.worker().accepting());
    EXPECT_TRUE(loop.defer_cleanup([payload = std::make_unique<cleanup_payload>(worker_value, inputs_destroyed_on_owner), &gate, &ran, &worker_value] {
        ran = worker_value.is_current();
        gate.notify();
    }));
    pool.join();
    EXPECT_TRUE(ran);
    EXPECT_TRUE(inputs_destroyed_on_owner);
    EXPECT_TRUE(!loop.defer_cleanup([] {}));
}

TEST(Ruvia, event_loop_cleanup_can_be_drained_without_starting_business_workers) {
    struct cleanup_with_throwing_move final {
        explicit cleanup_with_throwing_move(bool& moved) noexcept :
            moved_(moved) {}
        cleanup_with_throwing_move(cleanup_with_throwing_move&& other) :
            moved_(other.moved_) {
            moved_ = true;
            throw std::runtime_error("moving cleanup failed");
        }
        void operator()() const {
            ADD_FAILURE() << "unsubmitted cleanup ran";
        }
        bool& moved_;
    };

    ruvia::event_loop_pool pool({.loop_count_ = 1});
    const auto loop = pool.loop(0);
    const auto worker_value = loop.worker();
    bool moved = false;
    EXPECT_THROW((void)loop.defer_cleanup(cleanup_with_throwing_move(moved)), std::runtime_error);
    EXPECT_TRUE(moved);
    bool ran{};
    EXPECT_TRUE(loop.defer_cleanup([&] {
        ran = worker_value.is_current();
    }));
    pool.join();
    EXPECT_TRUE(ran);
    EXPECT_TRUE(!loop.worker().valid());

    moved = false;
    EXPECT_FALSE(loop.defer_cleanup(cleanup_with_throwing_move(moved)));
    EXPECT_FALSE(moved);
    EXPECT_THROW((void)loop.defer_cleanup(ruvia::move_only_function<void()>{}), std::invalid_argument);
}

TEST(Ruvia, event_loop_draining_post_can_schedule_defer_cleanup_after_stop) {
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    const auto loop = pool.loop(0);
    const auto worker_value = loop.worker();
    bool post_ran = false;
    bool cleanup_scheduled = false;
    bool cleanup_ran = false;
    EXPECT_EQ(loop.worker().post([loop, worker_value, &post_ran, &cleanup_scheduled, &cleanup_ran] {
        post_ran = worker_value.is_current();
        cleanup_scheduled = loop.defer_cleanup([worker_value, &cleanup_ran] {
            cleanup_ran = worker_value.is_current();
        });
    }),
        ruvia::post_status::accepted);
    pool.request_stop();
    pool.join();
    EXPECT_TRUE(post_ran);
    EXPECT_TRUE(cleanup_scheduled);
    EXPECT_TRUE(cleanup_ran);
}

TEST(Ruvia, worker_runtime_control_move_can_request_stop_without_losing_delivery) {
    struct control final {
        ruvia::worker_runtime& runtime_;
        int& calls_;
        control(ruvia::worker_runtime& runtime, int& calls) noexcept :
            runtime_(runtime),
            calls_(calls) {}
        control(const control&) noexcept = default;
        control(control&& other) noexcept :
            control(other) {
            runtime_.request_stop();
        }
        void operator()() const noexcept {
            ++calls_;
        }
    };

    ruvia::worker_runtime runtime;
    int calls = 0;
    const control input(runtime, calls);
    // Copy into the public argument. A refused control must not trigger stop.
    EXPECT_FALSE(runtime.post_control(input));
    ASSERT_TRUE(runtime.start());
    EXPECT_TRUE(runtime.post_control(input));
    runtime.join();
    EXPECT_EQ(calls, 1);
}

TEST(Ruvia, worker_runtime_retains_control_payload_until_owner_completion) {
    ruvia::worker_runtime runtime;
    std::promise<void> initialized;
    std::promise<void> release_owner;
    auto release = release_owner.get_future();
    runtime.configure({.startup_ = [&] {
        initialized.set_value();
        release.wait();
    }});
    EXPECT_TRUE(runtime.start());
    initialized.get_future().get();
    auto payload_value = std::make_shared<int>(7);
    std::weak_ptr<int> lifetime = payload_value;
    bool consumed{};
    EXPECT_TRUE(runtime.post_control([owned = std::move(payload_value), &consumed] {
        consumed = *owned == 7;
    }));
    EXPECT_TRUE(!lifetime.expired());
    runtime.request_stop();
    release_owner.set_value();
    runtime.join();
    EXPECT_TRUE(consumed);
    EXPECT_TRUE(lifetime.expired());
}

TEST(Ruvia, worker_runtime_and_group_reject_repeated_start_and_invalid_serve) {
    {
        ruvia::worker_runtime stopped_runtime;
        stopped_runtime.request_stop();
        EXPECT_TRUE(!stopped_runtime.start());
        EXPECT_TRUE(ruvia::test::throws_on([&] {
            (void)stopped_runtime.start();
        }));
        stopped_runtime.join();
    }
    {
        ruvia::worker_runtime member;
        member.configure({.startup_ = [&] {
            member.mark_ready();
        }});
        ruvia::worker_group group;
        group.add(member);
        EXPECT_TRUE(ruvia::test::throws_on([&] {
            (void)group.serve();
        }));
        EXPECT_TRUE(group.start());
        EXPECT_TRUE(group.serve());
        EXPECT_TRUE(ruvia::test::throws_on([&] {
            (void)group.serve();
        }));
        group.request_stop();
        EXPECT_TRUE(ruvia::test::throws_on([&] {
            (void)group.start();
        }));
        std::promise<std::exception_ptr> other_joined;
        std::thread joiner([&] {
            other_joined.set_value(group.join());
        });
        EXPECT_TRUE(group.join() == nullptr);
        EXPECT_TRUE(other_joined.get_future().get() == nullptr);
        joiner.join();
    }
}

ruvia::task<int> sleep_then_finish(ruvia::worker_ref worker_value, std::atomic_bool& finished) {
    // Worker shutdown cuts the sleep short; the root still finishes normally.
    static_cast<void>(co_await ruvia::sleep_for(worker_value, std::chrono::seconds(30)));
    finished = true;
    co_return 11;
}

TEST(Ruvia, worker_runtime_loop_gates_stop_admission_on_its_roots) {
    ruvia::worker_runtime runtime;
    std::atomic_bool root_finished{false};
    std::atomic_bool admitted_after_root{false};
    std::atomic_bool admission_ran{false};
    runtime.configure({
        .startup_ =
            [&] {
        runtime.mark_ready();
    },
        .stop_admission_ = [&]() noexcept {
        admitted_after_root = root_finished.load();
        admission_ran = true;
        runtime.finalize();
    },
    });
    const auto loop = runtime.loop();
    EXPECT_TRUE(loop.valid());
    EXPECT_EQ(loop.worker().id(), runtime.worker().id());
    const auto second_loop = runtime.loop();
    EXPECT_EQ(second_loop.worker().id(), loop.worker().id());
    ASSERT_TRUE(runtime.start());
    ASSERT_TRUE(runtime.wait_until_ready());
    auto root = loop.submit(sleep_then_finish(loop.worker(), root_finished)).take_value();
    runtime.request_stop();
    runtime.join();
    EXPECT_TRUE(admission_ran);
    EXPECT_TRUE(admitted_after_root);
    EXPECT_EQ(std::move(root).take_value(), 11);
    EXPECT_FALSE(loop.valid());
    EXPECT_EQ(runtime.observe_failure(), nullptr);
}

TEST(Ruvia, worker_runtime_loop_reports_failures_to_its_runtime) {
    ruvia::worker_runtime runtime;
    runtime.configure({.startup_ = [&] {
        runtime.mark_ready();
    }});
    const auto loop = runtime.loop();
    ASSERT_TRUE(runtime.start());
    ASSERT_TRUE(runtime.wait_until_ready());
    loop.report_failure(std::make_exception_ptr(std::runtime_error("loop failure")));
    runtime.join();
    EXPECT_NE(runtime.observe_failure(), nullptr);
    // A stopped runtime refuses new roots through its loop.
    auto refused = loop.submit([]() -> ruvia::task<void> {
        co_return;
    }());
    EXPECT_EQ(refused.status(), ruvia::post_status::stopping);
    EXPECT_NE(refused.rejected(), nullptr);
}

TEST(Ruvia, worker_ref_post_payload_returns_refused_payload) {
    ruvia::event_loop_pool loops({.loop_count_ = 1, .queue_capacity_ = 1});
    const auto loop_for_worker_value = loops.loop(0);
    const auto worker_value = loop_for_worker_value.worker();
    std::promise<int> ran;
    auto accepted = worker_value.post_payload(std::make_unique<int>(3), [&ran](std::unique_ptr<int>&& value) -> ruvia::move_only_function<void()> {
        return [value = std::move(value), &ran] {
            ran.set_value(*value);
        };
    });
    EXPECT_TRUE(accepted.accepted());
    EXPECT_EQ(accepted.rejected(), nullptr);
    bool wrapped_refused = false;
    auto refused = worker_value.post_payload(std::make_unique<int>(4), [&wrapped_refused](std::unique_ptr<int>&&) -> ruvia::move_only_function<void()> {
        wrapped_refused = true;
        return [] {};
    });
    EXPECT_EQ(refused.status(), ruvia::post_status::queue_full);
    EXPECT_FALSE(wrapped_refused);
    ASSERT_NE(refused.rejected(), nullptr);
    EXPECT_EQ(**refused.rejected(), 4);
    auto unbound = ruvia::worker_ref{}.post_payload(std::make_unique<int>(5), [](std::unique_ptr<int>&&) -> ruvia::move_only_function<void()> {
        return [] {};
    });
    EXPECT_EQ(unbound.status(), ruvia::post_status::stopping);
    EXPECT_EQ(*std::move(unbound).take_rejected(), 5);

    const auto check_empty_payload = [](ruvia::worker_ref worker, ruvia::post_status status) {
        bool wrapped = false;
        auto rejected = worker.post_payload(ruvia::move_only_function<void()>{}, [&](ruvia::move_only_function<void()>&&) -> ruvia::move_only_function<void()> {
            wrapped = true;
            return [] {};
        });
        EXPECT_EQ(rejected.status(), status);
        ASSERT_NE(rejected.rejected(), nullptr);
        EXPECT_FALSE(*rejected.rejected());
        EXPECT_FALSE(wrapped);
    };
    check_empty_payload(worker_value, ruvia::post_status::queue_full);
    check_empty_payload({}, ruvia::post_status::stopping);

    loops.start();
    auto future = ran.get_future();
    ASSERT_EQ(future.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    EXPECT_EQ(future.get(), 3);
    loops.request_stop();
    loops.join();
}

TEST(Ruvia, worker_queue_rejects_capacity_that_overflows_batch_storage) {
    constexpr auto overflow = (std::numeric_limits<std::size_t>::max)() / 2 + 1;
    EXPECT_THROW((void)ruvia::worker_runtime({.queue_capacity_ = overflow}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::event_loop_pool({.loop_count_ = 1, .queue_capacity_ = overflow}), std::invalid_argument);
    asio::io_context context;
    EXPECT_THROW((void)ruvia::event_loop_attachment(context, {.queue_capacity_ = overflow}), std::invalid_argument);
    ruvia::event_loop_attachment attachment(context, {.queue_capacity_ = 1, .blocking_pool_ = nullptr});
    const auto loop = attachment.loop();
    bool ran = false;
    const auto posted = loop.worker().post([&ran] {
        ran = true;
    });
    ASSERT_TRUE(posted.accepted());
    attachment.request_stop();
    attachment.run();
    EXPECT_TRUE(ran);
}

TEST(Ruvia, worker_io_policy_rejects_unknown_values) {
    constexpr auto unknown = static_cast<ruvia::worker_io_policy>(255);
    EXPECT_THROW((void)ruvia::worker_runtime({.io_policy_ = unknown}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::event_loop_pool({.loop_count_ = 1, .io_policy_ = unknown}), std::invalid_argument);
}

TEST(Ruvia, worker_io_policy_dispatches_tasks_with_both_concurrency_hints) {
    for (const auto policy : {ruvia::worker_io_policy::single_owner, ruvia::worker_io_policy::synchronized}) {
        ruvia::event_loop_pool loops({.loop_count_ = 1, .queue_capacity_ = 8, .io_policy_ = policy});
        loops.start();
        auto root = loops.loop(0).submit([]() -> ruvia::task<int> {
            co_return 7;
        }())
                        .take_value();
        EXPECT_EQ(std::move(root).take_value(), 7);
        loops.join();
    }
}

TEST(Ruvia, worker_runtime_failure_hook_and_retained_loop_handle_lifetime_safe) {
    // 1. Destroying worker_runtime synchronously inside failure_ hook keeps impl_type alive.
    {
        auto runtime = std::make_unique<ruvia::worker_runtime>();
        std::atomic<int> hook_calls{0};
        runtime->configure({
            .startup_ = [rt = runtime.get()]() {
            rt->mark_ready();
        },
            .failure_ = [&runtime, &hook_calls](std::exception_ptr) noexcept {
            ++hook_calls;
            runtime.reset();
        },
        });
        ASSERT_TRUE(runtime->start());
        ASSERT_TRUE(runtime->wait_until_ready());
        EXPECT_TRUE(runtime->fail(std::make_exception_ptr(std::runtime_error("hook self-destruct"))));
        EXPECT_EQ(hook_calls.load(), 1);
        EXPECT_EQ(runtime, nullptr);
    }

    // 2. A retained event_loop handle calling report_failure after worker_runtime
    // destruction routes the late failure safely via report_unhandled_failure.
    {
        static std::atomic<int> late_reports{0};
        const auto previous_sink = ruvia::set_unhandled_failure_sink([](std::string_view context, std::string_view) noexcept {
            if (context == "worker runtime") {
                ++late_reports;
            }
        });
        struct sink_restorer final {
            ruvia::unhandled_failure_sink prev_;
            ~sink_restorer() {
                ruvia::set_unhandled_failure_sink(prev_);
            }
        } restore{previous_sink};

        late_reports.store(0);
        auto runtime = std::make_unique<ruvia::worker_runtime>();
        runtime->configure({
            .startup_ = [rt = runtime.get()]() {
            rt->mark_ready();
        },
        });
        ruvia::event_loop loop = runtime->loop();
        ASSERT_TRUE(runtime->start());
        ASSERT_TRUE(runtime->wait_until_ready());
        runtime.reset();

        EXPECT_EQ(late_reports.load(), 0);
        loop.report_failure(std::make_exception_ptr(std::runtime_error("late loop failure")));
        EXPECT_EQ(late_reports.load(), 1);
    }

    // 3. Calling runtime.loop() does not create a permanent strong reference
    // cycle keeping the runtime dispatcher or hooks alive past retirement.
    {
        ruvia::worker_timer_cancellation dispatcher_probe;
        std::weak_ptr<int> hook_resource;
        std::weak_ptr<int> stop_resource;
        {
            auto hook_sentinel = std::make_shared<int>(1);
            auto stop_sentinel = std::make_shared<int>(2);
            hook_resource = hook_sentinel;
            stop_resource = stop_sentinel;
            ruvia::worker_runtime runtime;
            ruvia::worker_timer_registration timer;
            runtime.configure({
                .startup_ = [&] {
                EXPECT_TRUE(timer.schedule(runtime.worker(), std::chrono::steady_clock::now() + std::chrono::hours(1), [](ruvia::worker_timer_status) noexcept {}));
                dispatcher_probe = timer.cancellation();
                runtime.mark_ready();
            },
                .failure_ = [hook_sentinel = std::move(hook_sentinel)](std::exception_ptr) noexcept {},
            });
            auto stop_reg = runtime.loop().on_stop([stop_sentinel = std::move(stop_sentinel)]() -> ruvia::task<void> {
                co_return;
            });
            ASSERT_TRUE(runtime.start());
            ASSERT_TRUE(runtime.wait_until_ready());
            EXPECT_TRUE(dispatcher_probe.valid());
            EXPECT_FALSE(hook_resource.expired());
            EXPECT_FALSE(stop_resource.expired());
        }
        EXPECT_FALSE(dispatcher_probe.valid());
        EXPECT_TRUE(hook_resource.expired());
        EXPECT_TRUE(stop_resource.expired());
    }
}

}  // namespace worker_runtime_test
