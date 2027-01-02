#include "ruvia/worker_runtime.h"

#include <atomic>
#include <chrono>
#include <coroutine>
#include <cstdlib>
#include <exception>
#include <future>
#include <initializer_list>
#include <limits>
#include <memory>
#include <optional>
#include <semaphore>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#ifndef _WIN32
#include <pthread.h>
#endif

#include <asio/io_context.hpp>
#include <asio/post.hpp>
#include <asio/steady_timer.hpp>

#include "core/handoff_fixture.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/async_event.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/capability_scope.h"
#include "ruvia/move_only_function.h"
#include "ruvia/operation_abort.h"
#include "ruvia/stop_token.h"
#include "ruvia/task_combinators.h"
#include "ruvia/worker_cancellation.h"
#include "ruvia/worker_pool.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_signal.h"
#include "ruvia/worker_timer.h"
#include "ruvia/worker_wait.h"

namespace worker_runtime_test {

using state = ruvia::worker_runtime_state;

void configure_ready(ruvia::worker_runtime& rt) {
    rt.configure({.startup_ = [&rt] {
        rt.mark_ready();
    }});
}

// Own the suspended frame through join, even if its resumption is lost.
struct owned_continuation final {
    struct promise_type final {
        owned_continuation get_return_object() noexcept {
            return owned_continuation(std::coroutine_handle<promise_type>::from_promise(*this));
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
    explicit owned_continuation(std::coroutine_handle<> h) noexcept :
        handle_(h) {}
    owned_continuation(const owned_continuation&) = delete;
    owned_continuation& operator=(const owned_continuation&) = delete;
    ~owned_continuation() {
        handle_.destroy();
    }
    const std::coroutine_handle<> handle_;
};

owned_continuation receive_stop_result(const ruvia::worker_ref& w, const int& settled, int& delivered) {
    co_await std::suspend_always{};
    EXPECT_TRUE(w.is_current() && !w.accepting());
    delivered = settled;
}

struct callback_stop_observer final {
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

TEST(Ruvia, worker_runtime_reentrant_join_cannot_run_partially_configured_hooks) {
    ruvia::worker_runtime runtime;
    struct join_on_move final {
        explicit join_on_move(ruvia::worker_runtime& runtime) noexcept :
            runtime_(runtime) {}
        join_on_move(const join_on_move&) = default;
        join_on_move(join_on_move&& other) noexcept :
            runtime_(other.runtime_) {
            runtime_.join();
        }
        void operator()() noexcept {}
        ruvia::worker_runtime& runtime_;
    };
    const join_on_move shutdown(runtime);
    bool finalized = false;
    const auto finalize = [&finalized]() noexcept {
        finalized = true;
    };
    EXPECT_THROW(runtime.configure({.finalize_ = finalize, .shutdown_ = shutdown}), std::logic_error);
    EXPECT_EQ(runtime.state(), state::stopped);
    EXPECT_FALSE(finalized);
}

TEST(Ruvia, worker_runtime_reentrant_hook_control_and_cold_drain_contracts) {
    // 1. Canonical reentrant hook move/dtor: query observe_failure() during configure() and reenter finalize().
    {
        ruvia::worker_runtime runtime;
        bool armed = false, finalized = false;
        struct reentrant_hook final {
            ruvia::worker_runtime* rt_;
            bool *armed_, *invoked_;
            bool reenter_;
            reentrant_hook(ruvia::worker_runtime& rt, bool& a, bool* i, bool r) noexcept :
                rt_(&rt),
                armed_(&a),
                invoked_(i),
                reenter_(r) {}
            reentrant_hook(const reentrant_hook&) = delete;
            reentrant_hook(reentrant_hook&& o) noexcept :
                rt_(o.rt_),
                armed_(o.armed_),
                invoked_(o.invoked_),
                reenter_(o.reenter_) {
                if (*armed_) {
                    (void)rt_->observe_failure();
                    if (reenter_) {
                        rt_->finalize();
                    }
                }
            }
            ~reentrant_hook() {
                if (*armed_ && reenter_) {
                    rt_->finalize();
                }
            }
            void operator()() noexcept {
                if (invoked_ != nullptr) {
                    *invoked_ = true;
                }
            }
        };
        ruvia::worker_runtime_hooks hooks;
        hooks.stop_admission_ = reentrant_hook(runtime, armed, nullptr, false);
        hooks.finalize_ = reentrant_hook(runtime, armed, &finalized, true);
        armed = true;
        runtime.configure(std::move(hooks));
        runtime.finalize();
        runtime.join();
        EXPECT_TRUE(finalized);
    }

    // 2. post_control refused before start; retains payload until owner completion.
    {
        ruvia::worker_runtime runtime;
        std::promise<void> init, release_p;
        auto release = release_p.get_future();
        runtime.configure({.startup_ = [&] {
            init.set_value();
            release.wait();
        }});
        EXPECT_FALSE(runtime.post_control([] {}));
        ASSERT_TRUE(runtime.start());
        init.get_future().get();
        auto payload = std::make_shared<int>(7);
        std::weak_ptr<int> lifetime = payload;
        bool consumed = false;
        EXPECT_TRUE(runtime.post_control([o = std::move(payload), &consumed] {
            consumed = *o == 7;
        }));
        EXPECT_FALSE(lifetime.expired());
        runtime.request_stop();
        release_p.set_value();
        runtime.join();
        EXPECT_TRUE(consumed && lifetime.expired());
    }

    // 3. Pre-start posted work + finalize() skips startup & runs stop/finalize/shutdown on owner.
    {
        ruvia::worker_runtime runtime;
        const auto worker = runtime.worker();
        const auto caller = std::this_thread::get_id();
        bool affine = false, startup_ran = false, stop_ran = false, fin_ran = false, shut_ran = false;
        runtime.configure({
            .startup_ = [&] {
            startup_ran = true;
        },
            .stop_admission_ = [&]() noexcept {
            stop_ran = worker.is_current();
        },
            .finalize_ = [&]() noexcept {
            fin_ran = worker.is_current();
        },
            .shutdown_ = [&]() noexcept {
            shut_ran = worker.is_current();
        },
        });
        EXPECT_TRUE(worker.post([&] {
            affine = worker.is_current() && std::this_thread::get_id() != caller;
        }).accepted());
        runtime.finalize();
        runtime.join();
        EXPECT_TRUE(affine && !startup_ran && stop_ran && fin_ran && shut_ran && runtime.state() == state::stopped);
        EXPECT_FALSE(worker.valid() || worker.post([] {}).accepted() || runtime.start());
    }

    // 4. Cold stop cancels Asio I/O, reclaims context-allocated inputs before shutdown, allows repeat stop, rejects self-join.
    {
        ruvia::worker_runtime runtime;
        const auto worker = runtime.worker();
        asio::steady_timer timer(ruvia::asio_context(runtime));
        auto payload = std::allocate_shared<int>(asio::execution_context::allocator<int>(ruvia::asio_context(runtime)), 42);
        std::weak_ptr<int> lifetime = payload;
        bool comp_ok = false, shut_ok = false, self_join_err = false;
        int shutdowns = 0;
        timer.expires_after(std::chrono::hours(1));
        timer.async_wait([o = std::move(payload), &worker, &comp_ok](const asio::error_code& ec) {
            comp_ok = worker.is_current() && ec == asio::error::operation_aborted && *o == 42;
        });
        runtime.configure({
            .stop_admission_ = [&]() noexcept {
            timer.cancel();
            runtime.finalize();
        },
            .shutdown_ = [&]() noexcept {
            ++shutdowns;
            runtime.request_stop();
            shut_ok = worker.is_current() && !worker.accepting() && comp_ok && lifetime.expired();
            try {
                runtime.join();
            } catch (const std::logic_error&) {
                self_join_err = true;
            }
        },
        });
        runtime.request_stop();
        runtime.request_stop();
        EXPECT_FALSE(worker.accepting() || runtime.wait_until_ready() || runtime.wait_until_serving());
        runtime.join();
        EXPECT_TRUE(shutdowns == 1 && comp_ok && shut_ok && self_join_err && lifetime.expired() && runtime.state() == state::stopped);
    }
}

TEST(Ruvia, worker_runtime_shutdown_ends_local_delivery_after_detach) {
    ruvia::worker_runtime runtime;
    const auto worker = runtime.worker();
    ruvia::stop_source stop;
    ruvia::worker_cancellation_registration registration;
    unsigned calls = 0;
    const auto cancel = [&calls]() noexcept {
        ++calls;
    };
    runtime.configure({
        .finalize_ = [&registration, &worker, &stop, &cancel]() noexcept {
        registration.arm(worker, stop.token(), cancel);
    },
        .shutdown_ = [&registration, &worker, &stop, &cancel]() noexcept {
        EXPECT_TRUE(worker.is_current());
        EXPECT_FALSE(worker.valid());
        stop.request_stop();
        registration.reset();
        EXPECT_THROW(registration.arm(worker, stop.token(), cancel), std::logic_error);
        EXPECT_THROW((void)ruvia::operation_abort_guard(worker, {}, cancel, "detached"), std::logic_error);
        ruvia::worker_timer_registration timer;
        EXPECT_THROW((void)timer.schedule(worker, std::chrono::steady_clock::now(), [](ruvia::worker_timer_status) noexcept {}), std::logic_error);
    },
    });
    runtime.join();
    EXPECT_TRUE(stop.stop_requested());
    EXPECT_EQ(calls, 0U);
}

TEST(Ruvia, worker_runtime_shutdown_rejects_waits_without_a_resume_queue) {
    ruvia::worker_runtime runtime;
    const auto worker = runtime.worker();
    ruvia::worker_signal signal(worker);
    ruvia::async_event event;
    bool shutdown = false;
    runtime.configure({.shutdown_ = [&worker, &signal, &event, &shutdown]() noexcept {
        shutdown = true;
        EXPECT_THROW((void)ruvia::yield(worker).await_ready(), std::logic_error);
        EXPECT_THROW((void)signal.wait().await_ready(), std::logic_error);
        EXPECT_THROW((void)event.wait_for_cleanup(worker).await_ready(), std::logic_error);
    }});
    runtime.join();
    EXPECT_TRUE(shutdown);
}

TEST(Ruvia, worker_runtime_shutdown_can_retire_but_not_start_scoped_tasks) {
    ruvia::worker_runtime runtime;
    ruvia::capability_scope scope(runtime.worker());
    std::optional<ruvia::task<void>> pending;
    auto lifetime = std::make_shared<int>(0);
    runtime.configure({
        .finalize_ = [&scope, &pending, &lifetime]() noexcept {
        pending.emplace(scope.attach([](std::shared_ptr<int> owned) -> ruvia::task<void> {
            ++*owned;
            co_return;
        }(lifetime)));
    },
        .shutdown_ = [&scope, &pending, &lifetime]() noexcept {
        EXPECT_THROW((void)std::move(*pending).operator co_await(), std::logic_error);
        EXPECT_TRUE(pending->valid());
        EXPECT_EQ(lifetime.use_count(), 2);
        scope.close();
        EXPECT_FALSE(pending->valid());
        EXPECT_EQ(lifetime.use_count(), 1);
    },
    });
    runtime.join();
    EXPECT_EQ(*lifetime, 0);
}

TEST(Ruvia, worker_runtime_shutdown_rejects_blocking_waits_after_detach) {
    ruvia::blocking_pool pool({.thread_count_ = 1});
    ruvia::worker_runtime peer;
    const auto answer = []() -> ruvia::task<int> {
        co_return 42;
    };
    auto root = peer.worker().submit(answer()).take_value();
    ruvia::worker_runtime runtime({.blocking_pool_ = &pool});
    bool shutdown = false;
    runtime.configure({.shutdown_ = [&shutdown, &root, &answer, &pool]() noexcept {
        shutdown = true;
        EXPECT_THROW(pool.join(), std::logic_error);
        EXPECT_THROW((void)root.wait_for(std::chrono::milliseconds(1)), std::logic_error);
        EXPECT_THROW((void)ruvia::sync_wait(answer()), std::logic_error);
    }});
    runtime.join();
    EXPECT_TRUE(shutdown);
    EXPECT_EQ(pool.post([] {}), ruvia::post_status::accepted);
    peer.join();
    EXPECT_EQ(std::move(root).take_value(), 42);
}

TEST(Ruvia, worker_runtime_early_finalize_waits_for_loop_retirement) {
    ruvia::worker_runtime runtime;
    const auto worker = runtime.worker();
    ruvia::worker_signal release(worker);
    auto root = worker.submit([](ruvia::worker_signal& gate) -> ruvia::task<int> {
        co_await gate.wait();
        co_return 42;
    }(release))
                    .take_value();
    auto stop = worker.on_stop([&worker, &release]() -> ruvia::task<void> {
        EXPECT_TRUE(worker.defer_cleanup([&release] {
            release.notify();
        }));
        co_return;
    });
    std::vector<int> phases;
    runtime.configure({
        .stop_admission_ = [&root, &stop, &phases]() noexcept {
        EXPECT_TRUE(root.ready() && !stop.registered());
        phases.push_back(1);
    },
        .finalize_ = [&phases]() noexcept {
        phases.push_back(2);
    },
        .shutdown_ = [&phases]() noexcept {
        phases.push_back(3);
    },
    });
    runtime.finalize();
    runtime.finalize();
    runtime.join();
    EXPECT_EQ(phases, (std::vector<int>{1, 2, 3}));
    EXPECT_EQ(std::move(root).take_value(), 42);
}

TEST(Ruvia, worker_runtime_control_move_can_request_stop_without_blocking_the_owner) {
    struct control_state final {
        ruvia::worker_runtime runtime_;
        std::binary_semaphore progressed_{0};
        bool armed_{false};
        bool ran_{false};
    } control;
    struct stop_on_move final {
        explicit stop_on_move(control_state& state_value) noexcept :
            state_(state_value) {}
        stop_on_move(stop_on_move&& other) noexcept :
            state_(other.state_) {
            if (std::exchange(state_.armed_, false)) {
                auto& runtime = state_.runtime_;
                runtime.finalize();
                EXPECT_THROW(runtime.join(), std::logic_error);
                asio::post(ruvia::asio_context(runtime), [state = &state_] {
                    state->progressed_.release();
                });
                EXPECT_TRUE(state_.progressed_.try_acquire_for(std::chrono::seconds(2)));
            }
        }
        void operator()() const {
            state_.ran_ = state_.runtime_.worker().is_current();
        }
        control_state& state_;
    };
    auto& runtime = control.runtime_;
    runtime.configure({.stop_admission_ = [&control]() noexcept {
        EXPECT_TRUE(control.ran_);
    }});
    ruvia::move_only_function<void()> command = stop_on_move(control);
    EXPECT_FALSE(runtime.post_control(std::move(command)));
    ASSERT_TRUE(command);
    ASSERT_TRUE(runtime.start());
    control.armed_ = true;
    EXPECT_TRUE(runtime.post_control(std::move(command)));
    runtime.finalize();
    runtime.join();
    EXPECT_TRUE(control.ran_);
    ruvia::move_only_function<void()> refused = [] {};
    EXPECT_FALSE(runtime.post_control(std::move(refused)));
    EXPECT_TRUE(refused);
}

TEST(Ruvia, worker_runtime_drains_accepted_work_and_defer_resume_fifo) {
    for (const auto policy : {ruvia::worker_io_policy::synchronized, ruvia::worker_io_policy::single_owner}) {
        SCOPED_TRACE(static_cast<int>(policy));
        int settled = 0, delivered = 0, work_runs = 0;
        bool shutdown_ok = false;
        std::promise<void> release_p;
        auto release = release_p.get_future();
        ruvia::worker_runtime runtime({.queue_capacity_ = 1, .io_policy_ = policy});
        const auto worker = runtime.worker();
        auto stop_coro = receive_stop_result(worker, settled, delivered);
        runtime.configure({
            .startup_ = [&] {
            stop_coro.handle_.resume();
            runtime.mark_ready();
            release.wait();
            worker.defer_resume(stop_coro.handle_);
            EXPECT_EQ(delivered, 0);
        },
            .shutdown_ = [&]() noexcept {
            shutdown_ok = worker.is_current() && work_runs == 1 && delivered == 42;
        },
        });
        ASSERT_TRUE(runtime.start() && runtime.wait_until_ready());
        EXPECT_EQ(worker.post([&] {
            EXPECT_TRUE(worker.is_current() && !worker.accepting());
            ++work_runs;
        }).status(),
            ruvia::post_status::accepted);
        settled = 42;
        runtime.request_stop();
        EXPECT_EQ(worker.post([] {}).status(), ruvia::post_status::stopping);
        release_p.set_value();
        runtime.join();
        EXPECT_TRUE(work_runs == 1 && delivered == 42 && shutdown_ok && runtime.observe_failure() == nullptr);
    }

    ruvia::test::handoff_worker owner(1);
    std::vector<int> resumed;
    const auto rec = [](const ruvia::worker_ref& w, std::vector<int>& ord, int v) -> owned_continuation {
        EXPECT_TRUE(w.is_current());
        ord.push_back(v);
        co_return;
    };
    auto f = rec(owner.worker_, resumed, 1), s = rec(owner.worker_, resumed, 2), t = rec(owner.worker_, resumed, 3);
    asio::post(owner.io_, [&] {
        owner.worker_.defer_resume(f.handle_);
    });
    {
        const ruvia::worker_runner_guard runner(owner.attachment_);
        EXPECT_EQ(owner.io_.run_one(), 1U);
    }
    owner.worker_.defer_resume(s.handle_);
    owner.worker_.defer_resume(t.handle_);
    EXPECT_TRUE(resumed.empty());
    owner.stop_and_run();
    EXPECT_EQ(resumed, (std::vector<int>{1, 2, 3}));
}

TEST(Ruvia, worker_runtime_quiescence_serve_failure_and_self_wait_contracts) {
    // 1. single_owner quiescence phases {1,2,3,4}, async mark_ready + idempotent serve, and stop before readiness.
    {
        ruvia::worker_runtime runtime({.io_policy_ = ruvia::worker_io_policy::single_owner});
        const auto worker = runtime.worker();
        std::promise<void> ready, stopped;
        std::atomic<bool> stop_on_owner{};
        bool fin_ok = false, shut_ok = false;
        std::vector<int> phases;
        runtime.configure({
            .startup_ = [&] {
            phases.push_back(1);
            ready.set_value();
        },
            .stop_admission_ = [&]() noexcept {
            phases.push_back(2);
            stop_on_owner.store(worker.is_current());
            stopped.set_value();
        },
            .finalize_ = [&]() noexcept {
            phases.push_back(3);
            fin_ok = worker.is_current();
        },
            .shutdown_ = [&]() noexcept {
            phases.push_back(4);
            shut_ok = worker.is_current();
        },
        });
        ASSERT_TRUE(runtime.start());
        ready.get_future().get();
        runtime.request_stop();
        stopped.get_future().get();
        EXPECT_TRUE(stop_on_owner.load() && runtime.state() == state::stopping && worker.valid() && !worker.accepting() && !runtime.post_control([] {}));
        runtime.finalize();
        runtime.join();
        EXPECT_TRUE(fin_ok && shut_ok && !worker.valid() && phases == (std::vector<int>{1, 2, 3, 4}));

        ruvia::worker_runtime srv;
        const auto sw = srv.worker();
        std::atomic<bool> srv_on_owner{};
        std::atomic<int> serves{};
        srv.configure({
            .startup_ = [&] {
            EXPECT_TRUE(sw.post([&] {
                srv.mark_ready();
            }).accepted());
        },
            .serve_ = [&] {
            ++serves;
            srv_on_owner.store(sw.is_current());
        },
        });
        ASSERT_TRUE(srv.start() && srv.wait_until_ready());
        EXPECT_EQ(serves.load(), 0);
        srv.request_serve();
        srv.request_serve();
        EXPECT_TRUE(srv.wait_until_serving() && serves.load() == 1 && srv_on_owner.load());
        srv.join();
        EXPECT_EQ(srv.observe_failure(), nullptr);

        ruvia::worker_runtime aborted;
        bool aborted_served = false;
        aborted.configure({.serve_ = [&] {
            aborted_served = true;
        }});
        ASSERT_TRUE(aborted.start());
        aborted.request_stop();
        EXPECT_FALSE(aborted.wait_until_ready() || aborted.wait_until_serving());
        aborted.join();
        EXPECT_FALSE(aborted_served);
    }

    // 2. Failure cancels then drains I/O before shutdown (phases 1,2,3,4); first failure wins; serve failure fails runtime.
    {
        ruvia::worker_runtime runtime;
        const auto worker = runtime.worker();
        asio::steady_timer timer(ruvia::asio_context(runtime));
        bool fail_ok = false, comp_ok = false, shut_ok = false;
        std::exception_ptr reported;
        std::vector<int> phases;
        runtime.configure({
            .startup_ = [&] {
            timer.expires_after(std::chrono::hours(1));
            timer.async_wait([&](const asio::error_code& ec) {
                comp_ok = worker.is_current() && ec == asio::error::operation_aborted;
                phases.push_back(3);
            });
            throw std::runtime_error("owner initialization failed");
        },
            .stop_admission_ = [&]() noexcept {
            phases.push_back(2);
            timer.cancel();
            runtime.finalize();
        },
            .failure_ = [&](std::exception_ptr err) noexcept {
            phases.push_back(1);
            fail_ok = worker.is_current();
            reported = err;
        },
            .shutdown_ = [&]() noexcept {
            shut_ok = comp_ok && worker.is_current();
            phases.push_back(4);
        },
        });
        ASSERT_TRUE(runtime.start());
        runtime.join();
        EXPECT_TRUE(fail_ok && shut_ok && reported != nullptr && reported == runtime.observe_failure() && phases == (std::vector<int>{1, 2, 3, 4}));
        EXPECT_THROW((void)runtime.start(), std::logic_error);

        ruvia::worker_runtime first_wins;
        std::atomic<int> reports{};
        first_wins.configure({
            .startup_ = [&] {
            EXPECT_TRUE(first_wins.fail(std::make_exception_ptr(std::runtime_error("first"))));
            EXPECT_FALSE(first_wins.fail(std::make_exception_ptr(std::runtime_error("second"))));
        },
            .failure_ = [&](std::exception_ptr) noexcept {
            ++reports;
        },
        });
        ASSERT_TRUE(first_wins.start());
        std::string msg;
        try {
            (void)first_wins.wait_until_ready();
        } catch (const std::runtime_error& e) {
            msg = e.what();
        }
        first_wins.join();
        EXPECT_TRUE(msg == "first" && reports.load() == 1 && first_wins.state() == state::stopped);

        ruvia::worker_runtime serve_fail;
        serve_fail.configure({
            .startup_ = [&] {
            serve_fail.mark_ready();
        },
            .serve_ = [] {
            throw std::runtime_error("serve failed");
        },
        });
        ASSERT_TRUE(serve_fail.start() && serve_fail.wait_until_ready());
        serve_fail.request_serve();
        EXPECT_THROW((void)serve_fail.wait_until_serving(), std::runtime_error);
        serve_fail.join();
        EXPECT_NE(serve_fail.observe_failure(), nullptr);
    }

    // 3. Owner rejects self-join and waiting on its own pending ready/serving phase.
    for (const int mode : {0, 1, 2}) {
        SCOPED_TRACE(mode);
        ruvia::worker_runtime runtime;
        std::promise<bool> rejected;
        auto outcome = rejected.get_future();
        runtime.configure({.startup_ = [&] {
            if (mode == 2) {
                runtime.mark_ready();
                EXPECT_TRUE(runtime.wait_until_ready());
            }
            try {
                if (mode == 0) {
                    runtime.join();
                } else if (mode == 1) {
                    (void)runtime.wait_until_ready();
                } else {
                    (void)runtime.wait_until_serving();
                }
                rejected.set_value(false);
            } catch (const std::logic_error&) {
                rejected.set_value(true);
            }
        }});
        ASSERT_TRUE(runtime.start());
        EXPECT_EQ(outcome.wait_for(std::chrono::seconds(2)), std::future_status::ready);
        runtime.join();
        EXPECT_TRUE(outcome.get() && runtime.state() == state::stopped);
    }
}

TEST(Ruvia, worker_runtime_concurrent_stop_and_join_share_one_barrier) {
    for (int i = 0; i != 32; ++i) {
        ruvia::worker_runtime runtime;
        std::atomic<int> stops{}, shutdowns{};
        runtime.configure({
            .stop_admission_ = [&]() noexcept {
            ++stops;
            runtime.finalize();
        },
            .shutdown_ = [&]() noexcept {
            ++shutdowns;
        },
        });
        if (i % 2 == 0) {
            EXPECT_TRUE(runtime.start());
        }
        auto stop_join = [&] {
            runtime.request_stop();
            runtime.join();
        };
        std::thread first(stop_join), second(stop_join);
        first.join();
        second.join();
        EXPECT_TRUE(stops.load() == 1 && shutdowns.load() == 1 && runtime.state() == state::stopped);
    }
}

TEST(Ruvia, worker_group_lifecycle_cold_retirement_and_failures) {
    // 1. Coordinates startup/serving/retirement; stop-before-start launches nothing; settled join refuses late failure.
    {
        ruvia::worker_runtime first, second;
        std::atomic<int> ready_count{}, served_count{};
        const auto bind = [&](ruvia::worker_runtime& rt) {
            rt.configure({
                .startup_ = [&] {
                ++ready_count;
                rt.mark_ready();
            },
                .serve_ = [&] {
                ++served_count;
            },
            });
        };
        bind(first);
        bind(second);
        {
            ruvia::worker_group group;
            group.add(first);
            group.add(second);
            EXPECT_TRUE(group.start() && ready_count.load() == 2 && group.serve());
            group.request_stop();
            EXPECT_EQ(group.join(), nullptr);
        }
        EXPECT_TRUE(served_count.load() == 2 && first.state() == state::stopped && second.state() == state::stopped);

        ruvia::worker_runtime cold;
        std::atomic<bool> started{};
        cold.configure({.startup_ = [&] {
            started.store(true);
        }});
        ruvia::worker_group cg;
        cg.add(cold);
        cg.request_stop();
        EXPECT_TRUE(cg.stop_requested() && !cg.start() && cg.join() == nullptr && !started.load());
        EXPECT_FALSE(cold.fail(std::make_exception_ptr(std::runtime_error("late"))));
        EXPECT_EQ(cold.observe_failure(), nullptr);
    }

    // 2. Cold retirement waits for producer shutdown while hooks observe & reenter stop.
    {
        ruvia::worker_runtime producer, consumer;
        ruvia::worker_group group;
        std::binary_semaphore shut_start{0}, shut_fin{0};
        std::atomic<bool> prod_done{};
        bool cons_after = false, closed = false, obs_stop = false;
        producer.configure({.shutdown_ = [&]() noexcept {
            obs_stop = group.stop_requested();
            group.request_stop();
            shut_start.release();
            shut_fin.acquire();
            prod_done.store(true);
        }});
        consumer.configure({.shutdown_ = [&]() noexcept {
            obs_stop = obs_stop && group.stop_requested();
            group.request_stop();
            cons_after = prod_done.load() && producer.state() == state::stopped;
        }});
        group.add(producer);
        group.add(consumer);
        std::thread observer([&] {
            shut_start.acquire();
            group.request_stop();
            closed = !producer.worker().accepting() && !consumer.worker().accepting();
            shut_fin.release();
        });
        EXPECT_EQ(group.join(), nullptr);
        observer.join();
        EXPECT_TRUE(obs_stop && closed && cons_after && consumer.state() == state::stopped);
    }

    // 3. join(primary) preserves primary; external failure preserves cause while hook reenters stop; serve failure closes all admissions.
    {
        ruvia::worker_runtime failing;
        failing.configure({.startup_ = [] {
            throw std::runtime_error("member startup failed");
        }});
        ruvia::worker_group group;
        group.add(failing);
        EXPECT_THROW((void)group.start(), std::runtime_error);
        const auto primary = std::make_exception_ptr(std::logic_error("primary"));
        EXPECT_TRUE(group.join(primary) == primary && group.join() == primary && failing.state() == state::stopped);
    }
    {
        ruvia::worker_runtime producer, consumer;
        ruvia::worker_group group;
        std::binary_semaphore f_start{0}, f_fin{0};
        bool stop_obs = false, work_ran = false, shut_ok = false;
        const auto err = std::make_exception_ptr(std::runtime_error("external producer failure"));
        producer.configure({
            .failure_ = [&](std::exception_ptr r) noexcept {
            stop_obs = group.stop_requested() && r == err;
            group.request_stop();
            f_start.release();
            f_fin.acquire();
        },
            .shutdown_ = [&]() noexcept {
            shut_ok = producer.worker().is_current();
        },
        });
        group.add(producer);
        group.add(consumer);
        EXPECT_TRUE(producer.worker().post([&] {
            work_ran = true;
        }).accepted());
        std::thread reporter([&] {
            (void)producer.fail(err);
        });
        f_start.acquire();
        group.request_stop();
        const bool closed = !producer.worker().accepting() && !consumer.worker().accepting();
        EXPECT_THROW((void)group.start(), std::runtime_error);
        f_fin.release();
        reporter.join();
        EXPECT_TRUE(group.join() == err && stop_obs && closed && work_ran && shut_ok && consumer.state() == state::stopped);
    }
    {
        ruvia::worker_runtime producer, consumer;
        std::atomic<int> reports{};
        std::atomic<bool> consumer_served{};
        producer.configure({
            .startup_ = [&] {
            producer.mark_ready();
        },
            .serve_ = [&] {
            while (!consumer_served.load()) {
                std::this_thread::yield();
            }
            throw std::runtime_error("producer serve failed");
        },
            .failure_ = [&](std::exception_ptr) noexcept {
            ++reports;
        },
        });
        consumer.configure({
            .startup_ = [&] {
            consumer.mark_ready();
        },
            .serve_ = [&] {
            consumer_served.store(true);
        },
            .stop_admission_ = []() noexcept {},
        });
        ruvia::worker_group group;
        group.add(consumer);
        group.add(producer);
        ASSERT_TRUE(group.start());
        EXPECT_THROW((void)group.serve(), std::runtime_error);
        EXPECT_TRUE(consumer_served.load() && group.stop_requested() && consumer.state() == state::stopping);
        EXPECT_FALSE(producer.worker().accepting() || consumer.worker().accepting() || consumer.worker().post([] {}).accepted());
        consumer.finalize();
        EXPECT_TRUE(group.join() != nullptr && reports.load() == 1 && producer.state() == state::stopped && consumer.state() == state::stopped);
    }
}

TEST(Ruvia, worker_group_member_exit_wakes_an_earlier_asynchronous_startup) {
    for (const bool with_failure : {false, true}) {
        SCOPED_TRACE(with_failure);
        ruvia::worker_runtime pending, failing;
        asio::steady_timer startup_timer(ruvia::asio_context(pending));
        std::promise<void> waiting, start_ret;
        auto wait_f = waiting.get_future(), ret_f = start_ret.get_future();
        std::atomic<bool> cancelled{}, watchdog_fired{};
        std::atomic<int> reports{};
        std::weak_ptr<int> weak_payload;
        bool served = false, retired = false;
        pending.configure({
            .startup_ = [&] {
            const auto p = std::make_shared<int>(42);
            weak_payload = p;
            startup_timer.expires_after(std::chrono::hours(1));
            startup_timer.async_wait([&, p](const asio::error_code& ec) {
                cancelled.store(ec == asio::error::operation_aborted && *p == 42);
                if (!ec) {
                    pending.mark_ready();
                }
            });
            waiting.set_value();
        },
            .serve_ = [&] {
            served = true;
        },
            .stop_admission_ = [&]() noexcept {
            startup_timer.cancel();
            pending.finalize();
        },
            .shutdown_ = [&]() noexcept {
            retired = pending.worker().is_current();
        },
        });
        failing.configure({
            .startup_ = [&] {
            wait_f.wait();
            if (with_failure) {
                throw std::runtime_error("peer startup failed");
            }
            failing.request_stop();
        },
            .failure_ = [&](std::exception_ptr) noexcept {
            ++reports;
        },
        });
        ruvia::worker_group group;
        group.add(pending);
        group.add(failing);
        std::thread watchdog([&] {
            if (ret_f.wait_for(std::chrono::seconds(2)) != std::future_status::ready) {
                watchdog_fired.store(true);
                group.request_stop();
            }
        });
        std::string msg;
        bool started = false;
        try {
            started = group.start();
        } catch (const std::runtime_error& e) {
            msg = e.what();
        }
        start_ret.set_value();
        watchdog.join();
        const bool stopping = group.stop_requested() && !pending.worker().accepting();
        const auto failure = group.join();
        EXPECT_TRUE(!watchdog_fired.load() && !started && stopping && (failure != nullptr) == with_failure);
        EXPECT_EQ(msg, with_failure ? "peer startup failed" : "worker stopped before the group was ready");
        EXPECT_TRUE(cancelled.load() && weak_payload.expired() && !served && retired && reports.load() == (with_failure ? 1 : 0));
    }
}

TEST(Ruvia, worker_group_membership_ownership_and_invalid_transitions) {
    // 1. Exclusive membership, closed on launch/stop, invalid start/serve transitions, concurrent join.
    {
        ruvia::worker_runtime first, second, third;
        configure_ready(first);
        ruvia::worker_group group;
        group.add(first);
        EXPECT_THROW(group.add(first), std::logic_error);
        {
            ruvia::worker_group other;
            EXPECT_THROW(other.add(first), std::logic_error);
            other.add(second);
            other.request_stop();
            EXPECT_THROW(other.add(third), std::logic_error);
            EXPECT_EQ(other.join(), nullptr);
        }
        EXPECT_THROW((void)group.serve(), std::logic_error);
        ASSERT_TRUE(group.start());
        EXPECT_THROW(group.add(third), std::logic_error);
        EXPECT_TRUE(group.serve());
        EXPECT_THROW((void)group.serve(), std::logic_error);
        group.request_stop();
        EXPECT_THROW((void)group.start(), std::logic_error);
        std::promise<std::exception_ptr> other_joined;
        std::thread joiner([&] {
            other_joined.set_value(group.join());
        });
        EXPECT_TRUE(group.join() == nullptr && other_joined.get_future().get() == nullptr);
        joiner.join();

        ruvia::worker_group third_group;
        third_group.add(third);
        EXPECT_EQ(third_group.join(), nullptr);

        ruvia::worker_runtime stopped_rt;
        stopped_rt.request_stop();
        EXPECT_FALSE(stopped_rt.start());
        EXPECT_THROW((void)stopped_rt.start(), std::logic_error);
        stopped_rt.join();
    }
    // 2. Group destruction preserves running owners; failure hook can destroy group; member join rejected without stopping.
    {
        ruvia::worker_runtime member, peer;
        std::atomic<int> reports{};
        member.configure({
            .startup_ = [&] {
            member.mark_ready();
        },
            .failure_ = [&](std::exception_ptr) noexcept {
            ++reports;
        },
        });
        configure_ready(peer);
        {
            ruvia::worker_group cold;
            cold.add(member);
        }
        {
            ruvia::worker_group group;
            group.add(member);
            group.add(peer);
            EXPECT_TRUE(group.start() && group.serve());
        }
        EXPECT_TRUE(member.state() == state::running && peer.state() == state::running);
        const auto err = std::make_exception_ptr(std::runtime_error("independent failure"));
        EXPECT_TRUE(member.fail(err) && peer.worker().post([] {}).accepted());
        member.join();
        peer.join();
        EXPECT_TRUE(reports.load() == 1 && member.observe_failure() == err);

        ruvia::worker_runtime failing, peer2;
        auto group = std::make_unique<ruvia::worker_group>();
        int hook_n = 0;
        bool stop_obs = false;
        failing.configure({.failure_ = [&](std::exception_ptr) noexcept {
            ++hook_n;
            stop_obs = group->stop_requested() && !peer2.worker().accepting();
            group.reset();
        }});
        group->add(failing);
        group->add(peer2);
        EXPECT_TRUE(failing.fail(err));
        failing.join();
        peer2.join();
        EXPECT_TRUE(stop_obs && group == nullptr && hook_n == 1 && failing.observe_failure() == err);

        ruvia::worker_runtime a, b;
        std::promise<std::exception_ptr> rejected_join;
        ruvia::worker_group g;
        configure_ready(a);
        configure_ready(b);
        g.add(a);
        g.add(b);
        ASSERT_TRUE(g.start());
        ASSERT_TRUE(b.worker().post([&] {
            try {
                rejected_join.set_value(g.join());
            } catch (...) {
                rejected_join.set_value(std::current_exception());
            }
        }).accepted());
        const auto fail = rejected_join.get_future().get();
        EXPECT_TRUE(!g.stop_requested() && a.worker().accepting() && b.worker().accepting() && fail != nullptr);
        EXPECT_THROW(std::rethrow_exception(fail), std::logic_error);
        EXPECT_EQ(g.join(), nullptr);
    }
}

TEST(Ruvia, event_loop_cleanup_runtime_loop_post_payload_and_options_validation) {
    // 1. defer_cleanup drains after business admission closes, pre-start, from draining post, and propagates throwing move.
    {
        struct cleanup_payload final {
            const ruvia::worker_ref& w_;
            bool& destroyed_;
            ~cleanup_payload() {
                destroyed_ = w_.is_current();
            }
        };
        ruvia::worker_pool pool({.worker_count_ = 1, .blocking_pool_ = nullptr});
        const auto worker = pool.worker(0);
        ruvia::worker_signal gate(worker);
        std::promise<void> ret_started;
        auto stop_cb = worker.on_stop([&]() -> ruvia::task<void> {
            ret_started.set_value();
            co_await gate.wait();
        });
        pool.start();
        pool.request_stop();
        ret_started.get_future().get();
        bool ran = false, destroyed = false;
        EXPECT_FALSE(worker.accepting());
        EXPECT_TRUE(worker.defer_cleanup([p = std::make_unique<cleanup_payload>(worker, destroyed), &gate, &ran, &worker] {
            ran = worker.is_current();
            gate.notify();
        }));
        pool.join();
        EXPECT_TRUE(ran && destroyed && !worker.defer_cleanup([] {}));

        struct throwing_move final {
            bool& moved_;
            explicit throwing_move(bool& m) noexcept :
                moved_(m) {}
            throwing_move(throwing_move&& o) :
                moved_(o.moved_) {
                moved_ = true;
                throw std::runtime_error("moving cleanup failed");
            }
            void operator()() const {
                ADD_FAILURE() << "unsubmitted ran";
            }
        };
        ruvia::worker_pool p2({.worker_count_ = 1, .blocking_pool_ = nullptr});
        const auto w2 = p2.worker(0);
        bool moved = false, pre_ran = false, post_ran = false, nested_ran = false;
        EXPECT_THROW((void)w2.defer_cleanup(throwing_move(moved)), std::runtime_error);
        EXPECT_TRUE(moved && w2.defer_cleanup([&] {
            pre_ran = w2.is_current();
        }));
        EXPECT_EQ(w2.post([w2, &post_ran, &nested_ran] {
            post_ran = w2.is_current();
            EXPECT_TRUE(w2.defer_cleanup([w2, &nested_ran] {
                nested_ran = w2.is_current();
            }));
        }),
            ruvia::post_status::accepted);
        p2.request_stop();
        p2.join();
        moved = false;
        EXPECT_TRUE(pre_ran && post_ran && nested_ran && !w2.valid() && !w2.defer_cleanup(throwing_move(moved)) && !moved);
        EXPECT_THROW((void)w2.defer_cleanup(ruvia::move_only_function<void()>{}), std::invalid_argument);
    }

    // 2. runtime.worker() gates stop_admission on roots, reports failure, refuses post-stop roots; stop observer cannot consume pool failure.
    {
        ruvia::worker_runtime runtime;
        std::atomic_bool root_done{false}, admitted_after{false};
        runtime.configure({
            .startup_ = [&] {
            runtime.mark_ready();
        },
            .stop_admission_ = [&]() noexcept {
            admitted_after = root_done.load();
            runtime.finalize();
        },
        });
        const auto worker = runtime.worker();
        const auto worker2 = runtime.worker();
        EXPECT_TRUE(worker.valid() && worker2.id() == worker.id());
        ASSERT_TRUE(runtime.start() && runtime.wait_until_ready());
        auto root = worker.submit([](ruvia::worker_ref w, std::atomic_bool& done) -> ruvia::task<int> {
            (void)co_await ruvia::sleep_for(w, std::chrono::seconds(30));
            done = true;
            co_return 11;
        }(worker, root_done))
                        .take_value();
        runtime.request_stop();
        runtime.join();
        EXPECT_TRUE(admitted_after && !worker.valid() && std::move(root).take_value() == 11 && runtime.observe_failure() == nullptr);

        ruvia::worker_runtime fail_rt;
        configure_ready(fail_rt);
        const auto fw = fail_rt.worker();
        ASSERT_TRUE(fail_rt.start() && fail_rt.wait_until_ready());
        fw.report_failure(std::make_exception_ptr(std::runtime_error("loop failure")));
        fail_rt.join();
        EXPECT_NE(fail_rt.observe_failure(), nullptr);
        auto refused = fw.submit([]() -> ruvia::task<void> {
            co_return;
        }());
        EXPECT_TRUE(refused.status() == ruvia::post_status::stopping && refused.rejected() != nullptr);

        struct pool_obs final {
            ruvia::worker_shutdown_registration reg_;
            ruvia::worker_pool& pool_;
            bool rejected_{false};
            explicit pool_obs(ruvia::worker_pool& p) :
                pool_(p) {}
            void worker_stopping() noexcept {
                try {
                    pool_.join();
                } catch (const std::logic_error&) {
                    rejected_ = true;
                }
            }
        };
        ruvia::worker_pool pool({.worker_count_ = 1, .blocking_pool_ = nullptr});
        const auto pw = pool.worker(0);
        auto listener = std::make_shared<pool_obs>(pool);
        ASSERT_TRUE(pw.register_shutdown(listener, &pool_obs::reg_));
        pw.report_failure(std::make_exception_ptr(std::runtime_error("worker failed")));
        EXPECT_TRUE(listener->rejected_);
        EXPECT_THROW(pool.join(), std::runtime_error);
    }

    // 3. post_payload returns refused payload on full/unbound; capacity overflow & io_policy validation.
    {
        ruvia::worker_pool loops({.worker_count_ = 1, .queue_capacity_ = 1, .blocking_pool_ = nullptr});
        const auto worker = loops.worker(0);
        std::promise<int> ran;
        auto acc = worker.post_payload(std::make_unique<int>(3), [&ran](std::unique_ptr<int>&& v) -> ruvia::move_only_function<void()> {
            return [v = std::move(v), &ran] {
                ran.set_value(*v);
            };
        });
        EXPECT_TRUE(acc.accepted() && acc.rejected() == nullptr);
        bool wrapped = false;
        auto full = worker.post_payload(std::make_unique<int>(4), [&wrapped](std::unique_ptr<int>&&) -> ruvia::move_only_function<void()> {
            wrapped = true;
            return [] {};
        });
        EXPECT_TRUE(full.status() == ruvia::post_status::queue_full && !wrapped && full.rejected() != nullptr && **full.rejected() == 4);
        auto unbound = ruvia::worker_ref{}.post_payload(std::make_unique<int>(5), [](std::unique_ptr<int>&&) -> ruvia::move_only_function<void()> {
            return [] {};
        });
        EXPECT_TRUE(unbound.status() == ruvia::post_status::stopping && *std::move(unbound).take_rejected() == 5);
        for (const auto& [target, expected] : {std::pair{worker, ruvia::post_status::queue_full}, std::pair{ruvia::worker_ref{}, ruvia::post_status::stopping}}) {
            bool ew = false;
            auto rej = target.post_payload(ruvia::move_only_function<void()>{}, [&](ruvia::move_only_function<void()>&&) -> ruvia::move_only_function<void()> {
                ew = true;
                return [] {};
            });
            EXPECT_TRUE(rej.status() == expected && rej.rejected() != nullptr && !*rej.rejected() && !ew);
        }
        loops.start();
        EXPECT_EQ(ran.get_future().get(), 3);
        loops.request_stop();
        loops.join();

        constexpr auto overflow = (std::numeric_limits<std::size_t>::max)() / 2 + 1;
        constexpr auto unknown = static_cast<ruvia::worker_io_policy>(255);
        asio::io_context ctx;
        EXPECT_THROW((void)ruvia::worker_runtime({.queue_capacity_ = overflow}), std::invalid_argument);
        EXPECT_THROW((void)ruvia::worker_pool({.worker_count_ = 1, .queue_capacity_ = overflow}), std::invalid_argument);
        EXPECT_THROW((void)ruvia::worker_attachment(ctx, {.queue_capacity_ = overflow}), std::invalid_argument);
        EXPECT_THROW((void)ruvia::worker_runtime({.io_policy_ = unknown}), std::invalid_argument);
        EXPECT_THROW((void)ruvia::worker_pool({.worker_count_ = 1, .io_policy_ = unknown}), std::invalid_argument);
        for (const auto policy : {ruvia::worker_io_policy::single_owner, ruvia::worker_io_policy::synchronized}) {
            ruvia::worker_pool p({.worker_count_ = 1, .queue_capacity_ = 8, .io_policy_ = policy, .blocking_pool_ = nullptr});
            p.start();
            EXPECT_EQ(p.worker(0).submit([]() -> ruvia::task<int> {
                co_return 7;
            }())
                          .take_value()
                          .take_value(),
                7);
            p.join();
        }
    }
}

TEST(Ruvia, worker_runtime_failure_hook_and_retained_loop_handle_lifetime_safe) {
    // 1. Destroying worker_runtime synchronously inside failure_ hook keeps capture and impl alive.
    {
        auto rt = std::make_unique<ruvia::worker_runtime>();
        auto life = std::make_shared<int>(1);
        const std::weak_ptr<int> obs = life;
        bool survived = false;
        std::atomic<int> calls{0};
        rt->configure({
            .startup_ = [r = rt.get()] {
            r->mark_ready();
        },
            .failure_ = [&rt, &calls, &survived, &obs, owned = std::move(life)](std::exception_ptr) noexcept {
            ++calls;
            auto& res = survived;
            const auto& wit = obs;
            rt.reset();
            res = !wit.expired();
        },
        });
        ASSERT_TRUE(rt->start() && rt->wait_until_ready());
        EXPECT_TRUE(rt->fail(std::make_exception_ptr(std::runtime_error("self-destruct"))));
        EXPECT_TRUE(calls.load() == 1 && rt == nullptr && survived && obs.expired());
    }
    // 2. Both owner types detach the endpoint without invalidating retained handles.
    for (const bool pooled : {false, true}) {
        ruvia::worker_ref worker;
        if (pooled) {
            ruvia::worker_pool pool({.worker_count_ = 1});
            worker = pool.worker(0);
            ASSERT_NE(worker.blocking_pool(), nullptr);
        } else {
            ruvia::worker_runtime runtime;
            worker = std::as_const(runtime).worker();
            ASSERT_TRUE(runtime.start());
        }
        EXPECT_FALSE(worker.valid() || worker.accepting());
        EXPECT_EQ(worker.id(), 0U);
        EXPECT_EQ(worker.blocking_pool(), nullptr);
        EXPECT_THROW((void)ruvia::asio_context(worker), std::logic_error);
        EXPECT_THROW((void)ruvia::asio_executor(worker), std::logic_error);
        EXPECT_THROW((void)worker.on_stop([]() -> ruvia::task<void> {
            co_return;
        }),
            std::logic_error);
        ruvia::move_only_function<void()> cleanup = [] {};
        EXPECT_FALSE(worker.defer_cleanup(std::move(cleanup)));
        EXPECT_TRUE(cleanup);
        auto refused = worker.submit([]() -> ruvia::task<int> {
            co_return 7;
        }());
        ASSERT_EQ(refused.status(), ruvia::post_status::stopping);
        ruvia::worker_runtime recovery;
        auto root = recovery.worker().submit(std::move(refused).take_rejected()).take_value();
        recovery.join();
        EXPECT_EQ(std::move(root).take_value(), 7);
    }
    // 3. runtime.worker() does not create a reference cycle past retirement.
    {
        ruvia::worker_timer_cancellation probe;
        std::weak_ptr<int> hook_res, stop_res;
        {
            auto hs = std::make_shared<int>(1), ss = std::make_shared<int>(2);
            hook_res = hs;
            stop_res = ss;
            ruvia::worker_runtime rt;
            ruvia::worker_timer_registration timer;
            rt.configure({
                .startup_ = [&] {
                EXPECT_TRUE(timer.schedule(rt.worker(), std::chrono::steady_clock::now() + std::chrono::hours(1), [](ruvia::worker_timer_status) noexcept {}));
                probe = timer.cancellation();
                rt.mark_ready();
            },
                .failure_ = [h = std::move(hs)](std::exception_ptr) noexcept {},
            });
            auto stop_reg = rt.worker().on_stop([s = std::move(ss)]() -> ruvia::task<void> {
                co_return;
            });
            ASSERT_TRUE(rt.start() && rt.wait_until_ready());
            EXPECT_TRUE(probe.valid() && !hook_res.expired() && !stop_res.expired());
        }
        EXPECT_TRUE(!probe.valid() && hook_res.expired() && stop_res.expired());
    }
}

TEST(RuviaDeathTest, worker_runtime_pool_and_group_reject_reentrant_join_without_deadlock) {
    const auto verify = [] {
        ruvia::test::arm_death_watchdog();
        // 1. Pending phases abort before stop notifications run.
        {
            ruvia::worker_runtime rt;
            bool notified = false;
            const auto obs = ruvia::make_worker_wait_state<callback_stop_observer>(rt.worker(), [&] {
                EXPECT_FALSE(rt.wait_until_ready() || rt.wait_until_serving());
                notified = true;
            });
            rt.request_stop();
            EXPECT_TRUE(notified);
            rt.join();
        }
        // A lifecycle phase entered from a synchronous stop observer must
        // close later members without waiting for its own dispatch to end.
        for (const bool ready : {false, true}) {
            ruvia::worker_runtime first, second;
            ruvia::worker_group group;
            configure_ready(first);
            configure_ready(second);
            group.add(first);
            group.add(second);
            if (ready) {
                ASSERT_TRUE(group.start());
            }
            bool notified = false;
            const auto observer = ruvia::make_worker_wait_state<callback_stop_observer>(first.worker(), [&group, &second, &notified, ready] {
                EXPECT_FALSE(second.worker().accepting());
                EXPECT_FALSE(second.wait_until_serving());
                EXPECT_FALSE(ready ? group.serve() : group.start());
                notified = true;
            });
            group.request_stop();
            EXPECT_TRUE(notified);
            EXPECT_EQ(group.join(), nullptr);
        }
        // Both the synchronous stop observer and the native shutdown hook
        // must return before the caller's async_join root can retire.
        {
            ruvia::worker_runtime caller, target;
            ruvia::worker_group group;
            group.add(caller);
            group.launch();
            int calls = 0;
            const auto check = [&caller, &group, &calls]() noexcept {
                EXPECT_THROW(caller.join(), std::logic_error);
                EXPECT_THROW((void)group.join(), std::logic_error);
                ++calls;
            };
            target.configure({.shutdown_ = check});
            const auto observer = ruvia::make_worker_wait_state<callback_stop_observer>(target.worker(), check);
            auto result = caller.worker().submit(target.async_join(caller.worker())).take_value();
            std::move(result).take_value();
            EXPECT_EQ(calls, 2);
            EXPECT_TRUE(caller.worker().accepting());
            EXPECT_EQ(group.join(), nullptr);
        }
        // A foreign lifecycle callback may already be running when the
        // caller starts async_join. It must not synchronously join that caller.
        enum class dispatch {
            stop,
            group_stop,
            earlier_member_stop,
            failure,
        };
        for (const auto mode : {dispatch::stop, dispatch::group_stop, dispatch::earlier_member_stop, dispatch::failure}) {
            ruvia::worker_runtime caller, target;
            std::optional<ruvia::worker_runtime> earlier;
            ruvia::worker_group group;
            ASSERT_TRUE(caller.start());
            std::optional<ruvia::root_task<void>> result;
            std::binary_semaphore suspended{0};
            const auto check = [&caller, &target, &result, &suspended]() noexcept {
                result.emplace(caller.worker().submit(target.async_join(caller.worker())).take_value());
                // FIFO: the next post cannot run until async_join has suspended.
                ASSERT_TRUE(caller.worker().post([&suspended] {
                    suspended.release();
                }).accepted());
                suspended.acquire();
                EXPECT_THROW(caller.join(), std::logic_error);
            };
            if (mode == dispatch::failure) {
                target.configure({.failure_ = [&check](std::exception_ptr) noexcept {
                    check();
                }});
                EXPECT_TRUE(target.fail(std::make_exception_ptr(std::runtime_error("external failure"))));
            } else {
                if (mode == dispatch::earlier_member_stop) {
                    group.add(earlier.emplace());
                }
                const auto observer = ruvia::make_worker_wait_state<callback_stop_observer>(earlier ? earlier->worker() : target.worker(), check);
                if (mode != dispatch::stop) {
                    group.add(target);
                    group.request_stop();
                } else {
                    target.request_stop();
                }
            }
            ASSERT_TRUE(result.has_value());
            std::move(*result).take_value();
            EXPECT_TRUE(caller.worker().accepting());
            if (mode == dispatch::group_stop || earlier) {
                EXPECT_EQ(group.join(), nullptr);
            }
            caller.join();
        }
        // 2. Concurrent shutdown notification rejects join() on member.
        {
            ruvia::worker_runtime first, second;
            ruvia::worker_group group;
            group.add(first);
            group.add(second);
            bool notified = false;
            const auto joining = ruvia::make_worker_wait_state<callback_stop_observer>(second.worker(), [&] {
                notified = true;
                EXPECT_THROW(second.join(), std::logic_error);
            });
            const auto racing = ruvia::make_worker_wait_state<callback_stop_observer>(first.worker(), [&] {
                std::thread([&] {
                    second.request_stop();
                }).join();
            });
            second.request_stop();
            EXPECT_TRUE(notified && group.join() == nullptr);
        }
        // 3. worker_pool rejects join() during reserved post_factory without stopping.
        {
            ruvia::worker_pool pool({.worker_count_ = 1, .blocking_pool_ = nullptr});
            const auto worker = pool.worker(0);
            bool ran = false;
            EXPECT_EQ(worker.post_factory([&]() -> ruvia::move_only_function<void()> {
                EXPECT_THROW(pool.join(), std::logic_error);
                EXPECT_TRUE(worker.accepting());
                return [&] {
                    ran = true;
                };
            }),
                ruvia::post_status::accepted);
            pool.join();
            EXPECT_TRUE(ran);
        }
        // 4. Stop notification (group or member stop) rejects group.join().
        for (const bool stop_group : {false, true}) {
            ruvia::worker_runtime first, second;
            ruvia::worker_group group;
            group.add(first);
            group.add(second);
            std::exception_ptr failure;
            const auto obs = ruvia::make_worker_wait_state<callback_stop_observer>(first.worker(), [&] {
                try {
                    (void)group.join();
                } catch (...) {
                    failure = std::current_exception();
                }
            });
            if (stop_group) {
                group.request_stop();
            } else {
                first.request_stop();
            }
            ASSERT_NE(failure, nullptr);
            EXPECT_THROW(std::rethrow_exception(failure), std::logic_error);
            EXPECT_TRUE(group.join() == nullptr && first.state() == state::stopped && second.state() == state::stopped);
        }
        // Resetting a queued stop listener retires its captures before
        // releasing the lease that both member and group joins must drain.
        {
            ruvia::worker_runtime member;
            ruvia::worker_group group;
            group.add(member);
            bool retired = false;
            const auto retire = [&member, &group, &retired](int*) noexcept {
                EXPECT_THROW(member.join(), std::logic_error);
                EXPECT_THROW((void)group.join(), std::logic_error);
                retired = true;
            };
            int marker = 0;
            auto listener = member.worker().on_stop([capture = std::unique_ptr<int, decltype(retire)>(&marker, retire)]() -> ruvia::task<void> {
                ADD_FAILURE() << "cancelled stop listener started";
                co_return;
            });
            group.request_stop();
            listener.reset();
            EXPECT_TRUE(retired);
            EXPECT_EQ(group.join(), nullptr);
        }
        // 5. Reentrant group.join() inside failure what() during join(primary) is rejected.
        {
            struct reentrant_failure final : std::exception {
                ruvia::worker_group& group_;
                std::exception_ptr& rejected_;
                reentrant_failure(ruvia::worker_group& g, std::exception_ptr& r) noexcept :
                    group_(g),
                    rejected_(r) {}
                const char* what() const noexcept override {
                    try {
                        (void)group_.join();
                    } catch (...) {
                        rejected_ = std::current_exception();
                    }
                    return "additional worker test failure";
                }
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
            EXPECT_TRUE(group.join() == primary && member.state() == state::stopped);
        }
        // The first member still accepts failure reports while the second
        // drains. A foreign reporting thread cannot join its own group barrier.
        {
            ruvia::worker_runtime first, second;
            ruvia::worker_group group;
            const auto failure = std::make_exception_ptr(std::runtime_error("late member failure"));
            std::binary_semaphore draining{0}, reporting{0};
            std::atomic_bool settled{false};
            first.configure({.failure_ = [&group, &reporting, &settled](std::exception_ptr) noexcept {
                reporting.release();
                EXPECT_THROW((void)group.join(), std::logic_error);
                settled.store(true);
            }});
            second.configure({.shutdown_ = [&draining, &reporting]() noexcept {
                draining.release();
                reporting.acquire();
            }});
            group.add(first);
            group.add(second);
            std::thread reporter([&first, &failure, &draining] {
                draining.acquire();
                EXPECT_EQ(first.state(), state::stopped);
                EXPECT_TRUE(first.fail(failure));
            });
            EXPECT_EQ(group.join(), failure);
            EXPECT_TRUE(settled.load());
            reporter.join();
        }
        // 6. Native join includes TLS teardown after the dispatcher detaches.
        for (const bool launch : {false, true}) {
            struct exit_probe final {
                ruvia::worker_runtime& runtime_;
                ruvia::worker_group& group_;
                ruvia::blocking_pool& pool_;
                bool& rejected_;

                ~exit_probe() {
                    EXPECT_THROW(runtime_.join(), std::logic_error);
                    EXPECT_THROW((void)group_.join(), std::logic_error);
                    EXPECT_THROW(pool_.join(), std::logic_error);
                    rejected_ = true;
                }
            };
            ruvia::blocking_pool pool({.thread_count_ = 1});
            ruvia::worker_runtime runtime({.blocking_pool_ = &pool});
            ruvia::worker_group group;
            group.add(runtime);
            bool rejected = false;
            ASSERT_TRUE(runtime.worker().post([&runtime, &group, &pool, &rejected] {
                thread_local exit_probe probe{runtime, group, pool, rejected};
            }).accepted());
            if (launch) {
                group.launch();
            }
            EXPECT_EQ(group.join(), nullptr);
            EXPECT_TRUE(rejected);
        }
        std::_Exit(::testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
    };
    ASSERT_EXIT(verify(), ::testing::ExitedWithCode(EXIT_SUCCESS), "");
}

#ifndef _WIN32
template <typename source_type>
void request_stop_on_bounded_stack(source_type& source) {
    pthread_attr_t attr;
    if (::pthread_attr_init(&attr) != 0) {
        std::_Exit(EXIT_FAILURE);
    }
    pthread_t thread;
    const auto stop_fn = [](void* target) -> void* {
        static_cast<source_type*>(target)->request_stop();
        return nullptr;
    };
    if (::pthread_attr_setstacksize(&attr, 64 * 1024) != 0 || ::pthread_create(&thread, &attr, stop_fn, &source) != 0) {
        std::_Exit(EXIT_FAILURE);
    }
    ::pthread_attr_destroy(&attr);
    if (::pthread_join(thread, nullptr) != 0) {
        std::_Exit(EXIT_FAILURE);
    }
}

TEST(RuviaDeathTest, nested_stop_groups_propagate_on_a_bounded_stack) {
    const auto verify = [] {
        ruvia::stop_source source;
        ruvia::stop_source alternate;
        auto token = source.token();
        int calls = 0;
        auto root = token.register_callback([&calls]() noexcept {
            ++calls;
        });
        std::vector<std::unique_ptr<ruvia::stop_group>> chain;
        for (int i = 0; i != 2048; ++i) {
            chain.push_back(std::make_unique<ruvia::stop_group>(std::initializer_list<ruvia::stop_token>{token, alternate.token()}));
            token = chain.back()->token();
        }
        auto leaf = token.register_callback([&chain, &calls]() noexcept {
            ++calls;
            chain.clear();
        });
        request_stop_on_bounded_stack(source);
        EXPECT_TRUE(token.stop_requested());
        EXPECT_TRUE(chain.empty());
        EXPECT_EQ(calls, 2);
        std::_Exit(::testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
    };
    ASSERT_EXIT(verify(), ::testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(RuviaDeathTest, worker_group_stops_many_members_on_a_bounded_stack) {
    const auto verify = [] {
        std::vector<std::unique_ptr<ruvia::worker_runtime>> members;
        ruvia::worker_group group;
        std::vector<std::shared_ptr<callback_stop_observer>> observers;
        std::size_t notifications = 0;
        for (int i = 0; i != 512; ++i) {
            members.push_back(std::make_unique<ruvia::worker_runtime>(ruvia::worker_runtime_options{.queue_capacity_ = 2}));
            group.add(*members.back());
            observers.push_back(ruvia::make_worker_wait_state<callback_stop_observer>(members.back()->worker(), [&group, &members, &notifications] {
                ++notifications;
                EXPECT_FALSE(members.back()->worker().accepting());
                group.request_stop();
            }));
        }
        request_stop_on_bounded_stack(group);
        EXPECT_EQ(notifications, members.size());
        for (const auto& m : members) {
            EXPECT_FALSE(m->worker().accepting());
        }
        EXPECT_EQ(group.join(), nullptr);
        std::_Exit(::testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
    };
    ASSERT_EXIT(verify(), ::testing::ExitedWithCode(EXIT_SUCCESS), "");
}
#endif

}  // namespace worker_runtime_test
