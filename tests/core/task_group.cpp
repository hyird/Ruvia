#include "ruvia/task_group.h"

#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#ifndef _WIN32
#include <unistd.h>
#endif

#include <asio/io_context.hpp>
#include <gtest/gtest.h>

#include "handoff_fixture.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/capability_scope.h"
#include "ruvia/operation_options.h"
#include "ruvia/pool_lease.h"
#include "ruvia/stop_token.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_pool.h"
#include "ruvia/worker_signal.h"
#include "ruvia/worker_timer.h"
#include "worker_task_fixture.h"

namespace ruvia::test::task_scope_tests {

struct child_failure final {
    std::shared_ptr<int> payload_;
};

task<void> increment(worker_ref worker, int& value) {
    static_cast<void>(co_await sleep_for(worker, std::chrono::milliseconds(1)));
    ++value;
}

task<void> fail(const char* message = "child failed") {
    throw std::runtime_error(message);
    co_return;
}

task<void> no_op() {
    co_return;
}

task<void> fail_with_payload(std::shared_ptr<int> payload) {
    throw child_failure{std::move(payload)};
    co_return;
}

task<void> wait_for_stop(worker_ref worker, stop_token token, bool& stopped) {
    stopped = co_await sleep_for(worker, std::chrono::hours(1), std::move(token)) == sleep_status::cancelled;
}

task<std::unique_ptr<int>> return_after_wake(worker_signal& gate, std::unique_ptr<int> value) {
    co_await gate.wait();
    co_return value;
}

task<void> consume_child_result(task<std::unique_ptr<int>> child, std::unique_ptr<int>& result) {
    result = co_await std::move(child);
}

task<void> observe_join(task_group::join_operation join, bool& completed) {
    co_await std::move(join);
    completed = true;
}

task<void> fail_after_wake(worker_signal& gate) {
    co_await gate.wait();
    throw std::runtime_error("gated child failed");
}

struct unjoined_scope_holder final {
    unjoined_scope_holder(const worker_ref& worker, bool& clean) :
        clean_(clean),
        scope_(worker) {}
    ~unjoined_scope_holder() {
        if (!scope_.empty()) {
            clean_ = false;
        }
    }

    bool& clean_;
    task_group scope_;
};

task<void> child_with_holder(worker_ref worker, std::shared_ptr<unjoined_scope_holder> owned, int delay_ms) {
    if (delay_ms > 0) {
        static_cast<void>(co_await sleep_for(worker, std::chrono::milliseconds(delay_ms)));
    }
    static_cast<void>(owned);
}

#ifndef _WIN32
class stderr_capture final {
public:
    stderr_capture() :
        sink_(std::fopen((directory_.path() / "stderr").c_str(), "w+b")),
        saved_(::dup(STDERR_FILENO)) {
        std::fflush(stderr);
        if (sink_ != nullptr && saved_ >= 0) {
            redirected_ = ::dup2(::fileno(sink_), STDERR_FILENO) >= 0;
        }
    }
    stderr_capture(const stderr_capture&) = delete;
    stderr_capture& operator=(const stderr_capture&) = delete;
    ~stderr_capture() {
        restore();
        if (sink_ != nullptr) {
            std::fclose(sink_);
        }
    }

    [[nodiscard]] std::string finish() {
        restore();
        std::string text;
        if (sink_ == nullptr) {
            return text;
        }
        std::rewind(sink_);
        char chunk[256];
        for (std::size_t n = 0; (n = std::fread(chunk, 1, sizeof(chunk), sink_)) != 0;) {
            text.append(chunk, n);
        }
        return text;
    }

private:
    void restore() noexcept {
        std::fflush(stderr);
        if (redirected_) {
            static_cast<void>(::dup2(saved_, STDERR_FILENO));
            redirected_ = false;
        }
        if (saved_ >= 0) {
            ::close(saved_);
            saved_ = -1;
        }
    }

    scoped_temp_directory directory_{"ruvia-stderr-capture"};
    std::FILE* sink_;
    int saved_;
    bool redirected_{false};
};
#endif

}  // namespace ruvia::test::task_scope_tests

TEST(Ruvia, task_scope_lifecycle_join_and_cancellation) {
    using namespace ruvia::test::task_scope_tests;
    ruvia::test::run_on_io_loop([](const ruvia::worker_ref& worker) -> ruvia::task<void> {
        // Empty scope: discarded cold join, single join, reject post-join reuse.
        {
            ruvia::task_group scope(worker);
            EXPECT_TRUE(scope.empty());
            {
                auto discarded = scope.join();
                static_cast<void>(discarded);
            }
            co_await scope.join();
            EXPECT_THROW(co_await scope.join(), std::logic_error);
            EXPECT_THROW(scope.spawn(no_op()), std::logic_error);
        }

        // Moved-from empty task is rejected without leaking state.
        {
            ruvia::task_group scope(worker);
            auto moved_from = no_op();
            auto retained = std::move(moved_from);
            static_cast<void>(retained);
            EXPECT_THROW(scope.spawn(std::move(moved_from)), std::logic_error);
            co_await scope.join();
            EXPECT_TRUE(scope.empty());
        }

        // Cold join allows additional spawns before start, and rejects repeated start.
        {
            int completed = 0;
            ruvia::task_group scope(worker);
            auto child = increment(worker, completed);
            auto moved_child = std::move(child);
            EXPECT_EQ(completed, 0);
            scope.spawn(std::move(moved_child));
            auto cold_join = scope.join();
            auto first_join = std::move(cold_join);
            auto second_join = scope.join();
            scope.spawn(increment(worker, completed));
            EXPECT_EQ(scope.size(), 2U);
            co_await std::move(first_join);
            EXPECT_TRUE(scope.empty());
            EXPECT_EQ(completed, 2);
            EXPECT_THROW(co_await std::move(second_join), std::logic_error);
        }

        // Active join rejects competing join and concurrent spawn.
        {
            int completed = 0;
            ruvia::task_group scope(worker);
            auto first_join = scope.join();
            auto competing_join = scope.join();
            scope.spawn(increment(worker, completed));
            bool joined = false;
            ruvia::task_group observer(worker);
            observer.spawn(observe_join(std::move(first_join), joined));
            EXPECT_THROW(co_await std::move(competing_join), std::logic_error);
            EXPECT_THROW(scope.spawn(no_op()), std::logic_error);
            co_await observer.join();
            EXPECT_TRUE(joined);
            EXPECT_EQ(completed, 1);
        }

        // Token retention, idempotent request_stop(), and cancelling suspended children.
        {
            ruvia::stop_token retained;
            int notifications = 0;
            {
                ruvia::task_group scope(worker);
                retained = scope.token();
                auto reg = retained.register_callback([&]() noexcept {
                    ++notifications;
                });
                scope.request_stop();
                scope.request_stop();
                EXPECT_EQ(scope.token(), retained);
                EXPECT_TRUE(scope.stop_requested());
                EXPECT_EQ(notifications, 1);
            }
            EXPECT_TRUE(retained.stop_requested());

            ruvia::task_group cancelled_scope(worker);
            bool first_stopped = false;
            bool second_stopped = false;
            cancelled_scope.spawn(wait_for_stop(worker, cancelled_scope.token(), first_stopped));
            cancelled_scope.spawn(wait_for_stop(worker, cancelled_scope.token(), second_stopped));
            auto join = cancelled_scope.join();
            EXPECT_TRUE(worker.defer_completion([&cancelled_scope] {
                cancelled_scope.request_stop();
            }));
            co_await std::move(join);
            EXPECT_TRUE(first_stopped);
            EXPECT_TRUE(second_stopped);
            EXPECT_TRUE(cancelled_scope.stop_requested());
            EXPECT_TRUE(cancelled_scope.empty());
        }

        // Unjoined scope destruction after all children retire, including self-owned holder.
        {
            int completed = 0;
            {
                ruvia::task_group unjoined(worker);
                unjoined.spawn(increment(worker, completed));
                unjoined.spawn(fail());
                while (!unjoined.empty()) {
                    static_cast<void>(co_await ruvia::sleep_for(worker, std::chrono::milliseconds(1)));
                }
                EXPECT_TRUE(unjoined.stop_requested());
            }
            EXPECT_EQ(completed, 1);

            bool clean = true;
            auto holder = std::make_shared<unjoined_scope_holder>(worker, clean);
            for (int index = 0; index < 8; ++index) {
                holder->scope_.spawn(child_with_holder(worker, holder, index % 3));
            }
            const std::weak_ptr<unjoined_scope_holder> weak = holder;
            holder.reset();
            while (!weak.expired()) {
                static_cast<void>(co_await ruvia::sleep_for(worker, std::chrono::milliseconds(1)));
            }
            EXPECT_TRUE(clean);
        }

        // Failure already completed before join, failure with sibling, and failure cancelling suspended sibling.
        {
            ruvia::task_group pre_failed(worker);
            pre_failed.spawn(fail());
            static_cast<void>(co_await ruvia::sleep_for(worker, std::chrono::milliseconds(1)));
            EXPECT_THROW(co_await pre_failed.join(), std::runtime_error);

            int calls = 0;
            ruvia::task_group scope(worker);
            scope.spawn(increment(worker, calls));
            scope.spawn(fail());
            EXPECT_THROW(co_await scope.join(), std::runtime_error);
            EXPECT_EQ(calls, 1);
            EXPECT_TRUE(scope.empty());
            EXPECT_TRUE(scope.stop_requested());

            ruvia::task_group cancel_on_fail(worker);
            ruvia::worker_signal gate(worker);
            bool sibling_stopped = false;
            cancel_on_fail.spawn(wait_for_stop(worker, cancel_on_fail.token(), sibling_stopped));
            cancel_on_fail.spawn(fail_after_wake(gate));
            gate.notify();
            EXPECT_THROW(co_await cancel_on_fail.join(), std::runtime_error);
            EXPECT_TRUE(sibling_stopped);
            EXPECT_TRUE(cancel_on_fail.empty());
            EXPECT_TRUE(cancel_on_fail.stop_requested());
        }
    });
}

#ifndef _WIN32
TEST(Ruvia, task_scope_reports_additional_distinct_child_failures) {
    using namespace ruvia::test::task_scope_tests;
    bool first_rethrown = false;
    stderr_capture capture;
    ruvia::test::run_on_io_loop([&first_rethrown](const ruvia::worker_ref& worker) -> ruvia::task<void> {
        ruvia::task_group scope(worker);
        scope.spawn(fail());
        scope.spawn(fail());
        scope.spawn([]() -> ruvia::task<void> {
            throw std::logic_error("second child failed\r\n\t\x1b[0m");
            co_return;
        }());
        try {
            co_await scope.join();
        } catch (const std::runtime_error& error) {
            first_rethrown = std::string_view(error.what()) == "child failed";
        }
    });
    const auto text = capture.finish();
    EXPECT_TRUE(first_rethrown);
    EXPECT_NE(text.find("ruvia: additional task scope child failed: second child failed\\x0d\\x0a\\x09\\x1b[0m\n"), std::string_view::npos);
    EXPECT_EQ(text.find("additional task scope child failed: child failed"), std::string_view::npos);
}
#endif

TEST(Ruvia, task_scope_join_releases_observed_failure) {
    using namespace ruvia::test::task_scope_tests;
    ruvia::test::run_on_io_loop([](const ruvia::worker_ref& worker) -> ruvia::task<void> {
        ruvia::task_group scope(worker);
        auto payload = std::make_shared<int>(27);
        const std::weak_ptr<int> observed = payload;
        scope.spawn(fail_with_payload(std::move(payload)));
        try {
            co_await scope.join();
            ADD_FAILURE() << "join did not rethrow the child failure";
        } catch (const child_failure& failure) {
            EXPECT_EQ(failure.payload_, observed.lock());
            EXPECT_EQ(failure.payload_ ? *failure.payload_ : 0, 27);
        }
        EXPECT_TRUE(scope.empty());
        EXPECT_TRUE(scope.stop_requested());
        EXPECT_TRUE(observed.expired());
    });
}

TEST(Ruvia, task_scope_stop_callback_reentrant_join_and_spawn) {
    using namespace ruvia::test::task_scope_tests;
    ruvia::test::run_on_io_loop([](const ruvia::worker_ref& worker) -> ruvia::task<void> {
        // Reentrant join spawned from stop callback waits for deferred completion before destroying scope.
        {
            std::optional<ruvia::task_group> primary(std::in_place, worker);
            ruvia::task_group observer(worker);
            ruvia::worker_signal done(worker);
            bool active_during_cb = false;
            bool deferred_turn = false;
            bool completed_after_release = false;
            auto join_and_destroy = [](std::optional<ruvia::task_group>& group, const bool& deferred, bool& ok, ruvia::worker_signal& signal) -> ruvia::task<void> {
                bool caught = false;
                try {
                    co_await group->join();
                } catch (const std::runtime_error& error) {
                    caught = std::string_view(error.what()) == "child failed";
                }
                ok = caught && group->empty() && deferred;
                group.reset();
                signal.notify();
            };
            auto reg = primary->token().register_callback([&]() noexcept {
                active_during_cb = primary.has_value() && primary->size() == 1;
                observer.spawn(join_and_destroy(primary, deferred_turn, completed_after_release, done));
                EXPECT_TRUE(worker.defer_completion([&deferred_turn] {
                    deferred_turn = true;
                }));
            });
            primary->spawn(fail());
            co_await done.wait();
            co_await observer.join();
            EXPECT_TRUE(active_during_cb);
            EXPECT_TRUE(completed_after_release);
            EXPECT_FALSE(primary.has_value());
        }

        // Stop callback can start an immediately failing child alongside a suspended sibling.
        {
            ruvia::task_group children(worker);
            ruvia::worker_signal wake(worker);
            bool suspended_saw_stop = false;
            bool immediate_saw_stop = false;
            auto wait_for_cb = [](ruvia::worker_signal& signal, ruvia::stop_token token, bool& saw_stop) -> ruvia::task<void> {
                co_await signal.wait();
                saw_stop = token.stop_requested();
            };
            auto fail_now = [](ruvia::stop_token token, bool& saw_stop) -> ruvia::task<void> {
                saw_stop = token.stop_requested();
                co_await fail();
            };
            children.spawn(wait_for_cb(wake, children.token(), suspended_saw_stop));
            auto reg = children.token().register_callback([&]() noexcept {
                wake.notify();
                children.spawn(fail_now(children.token(), immediate_saw_stop));
            });
            children.request_stop();
            EXPECT_TRUE(immediate_saw_stop);
            EXPECT_FALSE(suspended_saw_stop);
            EXPECT_EQ(children.size(), 2U);
            EXPECT_THROW(co_await children.join(), std::runtime_error);
            EXPECT_TRUE(suspended_saw_stop);
            EXPECT_TRUE(children.empty());
        }
    });
}

TEST(Ruvia, task_scope_and_operation_scope_same_wake_reuse_and_mixed_siblings) {
    using namespace ruvia::test::task_scope_tests;
    ruvia::test::run_on_io_loop([](const ruvia::worker_ref& worker) -> ruvia::task<void> {
        // Same-wake children finish before reuse prior to join.
        {
            ruvia::task_group children(worker);
            ruvia::capability_scope first_wave(worker);
            ruvia::worker_signal gate(worker);
            std::unique_ptr<int> first_result;
            std::unique_ptr<int> second_result;
            children.spawn(first_wave.attach(consume_child_result(first_wave.attach(return_after_wake(gate, std::make_unique<int>(17))), first_result)));
            children.spawn(first_wave.attach(consume_child_result(first_wave.attach(return_after_wake(gate, std::make_unique<int>(29))), second_result)));
            EXPECT_EQ(children.size(), 2U);
            gate.notify();
            co_await first_wave.close_and_join();
            EXPECT_TRUE(children.empty());
            EXPECT_FALSE(first_wave.has_pending_operations());
            EXPECT_FALSE(children.stop_requested());

            std::unique_ptr<int> reused_result;
            children.spawn(consume_child_result(return_after_wake(gate, std::make_unique<int>(41)), reused_result));
            gate.notify();
            co_await children.join();
            EXPECT_EQ(first_result ? *first_result : 0, 17);
            EXPECT_EQ(second_result ? *second_result : 0, 29);
            EXPECT_EQ(reused_result ? *reused_result : 0, 41);
        }

        // Mixed failing & successful siblings joined by both capability_scope and task_group.
        {
            ruvia::worker_signal failure_gate(worker);
            ruvia::worker_signal failure_seen(worker);
            ruvia::worker_signal success_gate(worker);
            ruvia::capability_scope operations(worker);
            ruvia::task_group children(worker);
            int op_joins = 0;
            int fail_seen = 0;
            int deliveries = 0;
            std::unique_ptr<int> result;
            const auto consume_ok = [](ruvia::task<std::unique_ptr<int>> pending, std::unique_ptr<int>& dst, int& count) -> ruvia::task<void> {
                dst = co_await std::move(pending);
                ++count;
            };
            const auto join_ops = [](ruvia::capability_scope& scope, int& joins, const int& count) -> ruvia::task<void> {
                co_await scope.close_and_join();
                ++joins;
                EXPECT_FALSE(scope.has_pending_operations());
                EXPECT_EQ(count, 1);
            };
            const auto join_kids = [](ruvia::task_group& scope, int& fails, const int& count) -> ruvia::task<void> {
                try {
                    co_await scope.join();
                } catch (const std::runtime_error& error) {
                    EXPECT_STREQ(error.what(), "gated child failed");
                    ++fails;
                }
                EXPECT_TRUE(scope.empty());
                EXPECT_EQ(count, 1);
            };
            auto reg = children.token().register_callback([&failure_seen]() noexcept {
                failure_seen.notify();
            });
            children.spawn(operations.attach(fail_after_wake(failure_gate)));
            children.spawn(operations.attach(consume_ok(operations.attach(return_after_wake(success_gate, std::make_unique<int>(29))), result, deliveries)));
            ruvia::task_group observers(worker);
            observers.spawn(join_ops(operations, op_joins, deliveries));
            observers.spawn(join_kids(children, fail_seen, deliveries));
            EXPECT_FALSE(operations.active());

            failure_gate.notify();
            co_await failure_seen.wait();
            EXPECT_TRUE(operations.has_pending_operations());
            EXPECT_EQ(op_joins, 0);
            EXPECT_EQ(fail_seen, 0);
            EXPECT_EQ(deliveries, 0);

            success_gate.notify();
            co_await observers.join();
            EXPECT_EQ(op_joins, 1);
            EXPECT_EQ(fail_seen, 1);
            EXPECT_EQ(deliveries, 1);
            EXPECT_EQ(result ? *result : 0, 29);
        }
    });
}

TEST(Ruvia, task_scope_retires_first_result_and_delivers_second_before_join) {
    using namespace ruvia::test::task_scope_tests;
    struct release_on_retire final {
        ruvia::worker_signal& gate_;
        ~release_on_retire() {
            gate_.notify();
        }
    };
    for (const bool fail_first : {false, true}) {
        SCOPED_TRACE(fail_first);
        ruvia::test::run_on_io_loop([fail_first](const ruvia::worker_ref& worker) -> ruvia::task<void> {
            ruvia::worker_signal first_gate(worker);
            ruvia::worker_signal second_gate(worker);
            std::unique_ptr<int> first_result;
            std::unique_ptr<int> second_result;
            ruvia::task_group children(worker);
            const auto first_coro = [](ruvia::worker_signal& gate, bool fail_flag) -> ruvia::task<std::unique_ptr<int>> {
                co_await gate.wait();
                if (fail_flag) {
                    throw std::runtime_error("first scoped result failed");
                }
                co_return std::make_unique<int>(17);
            };
            const auto await_first = [first_coro](ruvia::worker_signal& gate, bool fail_flag, std::unique_ptr<int>& out, std::unique_ptr<release_on_retire> retire) -> ruvia::task<void> {
                static_cast<void>(retire);
                out = co_await first_coro(gate, fail_flag);
            };
            const auto await_second = [](ruvia::worker_signal& gate, const ruvia::task_group& group, bool fail_flag, std::unique_ptr<int>& out) -> ruvia::task<void> {
                out = co_await return_after_wake(gate, std::make_unique<int>(29));
                EXPECT_EQ(group.size(), 1U);
                EXPECT_EQ(group.stop_requested(), fail_flag);
            };
            children.spawn(await_first(first_gate, fail_first, first_result, std::make_unique<release_on_retire>(second_gate)));
            children.spawn(await_second(second_gate, children, fail_first, second_result));
            EXPECT_EQ(children.size(), 2U);

            first_gate.notify();
            if (fail_first) {
                EXPECT_THROW(co_await children.join(), std::runtime_error);
            } else {
                co_await children.join();
            }
            EXPECT_TRUE(children.empty());
            EXPECT_EQ(children.stop_requested(), fail_first);
            EXPECT_EQ(first_result ? *first_result : 0, fail_first ? 0 : 17);
            EXPECT_EQ(second_result ? *second_result : 0, 29);
            EXPECT_THROW(co_await children.join(), std::logic_error);
        });
    }
}

TEST(Ruvia, task_scope_join_waits_for_deadline_result) {
    ruvia::test::run_on_io_loop([](const ruvia::worker_ref& worker) -> ruvia::task<void> {
        ruvia::pool_lease_scheduler pool(1, worker);
        const auto held = pool.try_acquire();
        EXPECT_TRUE(held.has_value());
        ruvia::worker_signal gate(worker);
        std::optional<ruvia::wait_status> result;
        bool joined = false;
        ruvia::task_group children(worker);
        ruvia::task_group observer(worker);
        auto run_deadline = [](ruvia::worker_signal& sig, ruvia::pool_lease_scheduler& sched, ruvia::stop_token stop, std::optional<ruvia::wait_status>& out) -> ruvia::task<void> {
            co_await sig.wait();
            out = (co_await sched.acquire({.timeout_ = ruvia::operation_timeout(std::chrono::steady_clock::time_point::min()), .stop_token_ = std::move(stop)})).status();
        };
        auto wait_join = [](ruvia::task_group& group, const std::optional<ruvia::wait_status>& out, bool& flag) -> ruvia::task<void> {
            co_await group.join();
            EXPECT_EQ(out, ruvia::wait_status::timed_out);
            flag = true;
        };
        children.spawn(run_deadline(gate, pool, children.token(), result));
        observer.spawn(wait_join(children, result, joined));
        EXPECT_FALSE(joined);
        EXPECT_FALSE(result.has_value());
        gate.notify();
        co_await observer.join();
        if (held.has_value()) {
            pool.release(*held);
        }
        EXPECT_TRUE(joined);
        EXPECT_TRUE(children.empty());
        EXPECT_FALSE(children.stop_requested());
    });
}

TEST(Ruvia, task_scope_join_claims_admission_and_rechecks_retirement_before_handoff) {
    using namespace ruvia::test::task_scope_tests;
    ruvia::test::handoff_worker owner;
    {
        const ruvia::event_loop_runner_guard runner(owner.attachment_);
        ruvia::worker_signal gate(owner.worker_);
        ruvia::task_group children(owner.worker_);
        ruvia::capability_scope operations(owner.worker_);
        children.spawn(operations.attach(fail_after_wake(gate)));

        auto tasks = children.join();
        auto attached = operations.close_and_join();
        ASSERT_FALSE(tasks.await_ready());
        ASSERT_FALSE(attached.await_ready());
        EXPECT_THROW((void)children.join().await_ready(), std::logic_error);
        EXPECT_THROW((void)operations.close_and_join().await_ready(), std::logic_error);
        auto rejected = no_op();
        EXPECT_THROW(children.spawn(std::move(rejected)), std::logic_error);
        EXPECT_TRUE(rejected.valid());

        // A composing awaiter can drive the last child to retirement before
        // it hands either wait a continuation.
        gate.notify();
        owner.io_.poll();
        ASSERT_TRUE(children.empty());
        ASSERT_FALSE(operations.has_pending_operations());
        ASSERT_FALSE(tasks.await_suspend(std::noop_coroutine()));
        ASSERT_FALSE(attached.await_suspend(std::noop_coroutine()));
        EXPECT_THROW(tasks.await_resume(), std::runtime_error);
        attached.await_resume();
        EXPECT_THROW((void)children.join().await_ready(), std::logic_error);
        auto again = operations.close_and_join();
        ASSERT_TRUE(again.await_ready());
        again.await_resume();
    }
    owner.stop_and_run();
}

TEST(Ruvia, task_scope_join_holds_exclusivity_until_the_waiter_observes_completion) {
    ruvia::test::handoff_worker owner;
    {
        const ruvia::event_loop_runner_guard runner(owner.attachment_);
        ruvia::capability_scope operations(owner.worker_);
        ruvia::task_group driver(owner.worker_);
        driver.spawn(operations.attach(ruvia::test::task_scope_tests::no_op()));
        auto join = operations.close_and_join();
        ASSERT_FALSE(join.await_ready());
        ASSERT_TRUE(join.await_suspend(std::noop_coroutine()));
        owner.io_.poll();
        ASSERT_FALSE(operations.has_pending_operations());
        EXPECT_THROW((void)operations.close_and_join().await_ready(), std::logic_error);
        join.await_resume();
        auto observed = operations.close_and_join();
        ASSERT_TRUE(observed.await_ready());
        observed.await_resume();
    }
    owner.stop_and_run();
}

TEST(Ruvia, task_scope_cross_worker_spawn_and_join_affinity) {
    using namespace ruvia::test::task_scope_tests;
    ruvia::test::handoff_worker owner;
    ruvia::test::handoff_worker other;
    ruvia::capability_scope operations(owner.worker_);
    ruvia::task_group owner_children(owner.worker_);
    ruvia::task_group other_children(other.worker_);

    // Live scoped task rejected on cross-worker spawn without consuming it.
    std::optional<ruvia::task<void>> child;
    auto payload = std::make_shared<int>(27);
    const std::weak_ptr<int> observed = payload;
    int result = 0;
    const auto run_child = [](std::shared_ptr<int> owned, int& consumed) -> ruvia::task<void> {
        consumed = *owned;
        co_return;
    };
    {
        const ruvia::event_loop_runner_guard runner(owner.attachment_);
        child.emplace(operations.attach(run_child(std::move(payload), result)));
        EXPECT_THROW(other_children.spawn(std::move(*child)), std::logic_error);
        EXPECT_TRUE(child->valid());
    }
    {
        const ruvia::event_loop_runner_guard runner(other.attachment_);
        EXPECT_THROW(other_children.spawn(std::move(*child)), std::logic_error);
        EXPECT_TRUE(other_children.empty());
        EXPECT_TRUE(child->valid());
        EXPECT_FALSE(observed.expired());
        EXPECT_EQ(result, 0);
    }

    // Wrong-worker await_ready() consumes only that join_operation, not an independent one.
    std::optional<ruvia::task_group::join_operation> failed_join;
    std::optional<ruvia::task_group::join_operation> independent_join;
    {
        const ruvia::event_loop_runner_guard runner(owner.attachment_);
        failed_join.emplace(owner_children.join());
        independent_join.emplace(owner_children.join());
    }
    {
        const ruvia::event_loop_runner_guard runner(other.attachment_);
        EXPECT_THROW((void)failed_join->await_ready(), std::logic_error);
    }
    {
        const ruvia::event_loop_runner_guard runner(owner.attachment_);
        owner_children.spawn(std::move(*child));
        EXPECT_THROW((void)failed_join->await_ready(), std::logic_error);
    }
    bool joined = false;
    ruvia::test::run_worker_tasks(owner.attachment_, observe_join(std::move(*independent_join), joined));
    EXPECT_TRUE(joined);
    EXPECT_TRUE(owner_children.empty());
    EXPECT_FALSE(operations.has_pending_operations());
    EXPECT_EQ(result, 27);
    EXPECT_TRUE(observed.expired());
    other.stop_and_run();
}

TEST(Ruvia, task_scope_settled_failure_reaches_pool_join_during_stop) {
    using namespace ruvia::test::task_scope_tests;
    ruvia::worker_pool pool({.loop_count_ = 1, .queue_capacity_ = 1, .blocking_pool_ = nullptr});
    const auto loop = pool.loop(0);
    const auto payload = std::make_shared<int>(27);
    const auto join_failed = [](const ruvia::worker_ref& worker, std::shared_ptr<int> owned) -> ruvia::task<void> {
        ruvia::task_group children(worker);
        children.spawn(fail_with_payload(std::move(owned)));
        co_await children.join();
    };
    auto root = loop.submit(join_failed(loop.worker(), payload)).take_value();
    pool.start();
    ASSERT_TRUE(root.wait_for(std::chrono::seconds(5)));
    ASSERT_TRUE(loop.worker().accepting());

    const auto abandon_on_stop = loop.on_stop([worker = loop.worker(), settled = std::move(root)]() mutable -> ruvia::task<void> {
        EXPECT_FALSE(worker.accepting());
        const auto abandoned = std::move(settled);
        co_return;
    });
    ASSERT_TRUE(abandon_on_stop.registered());
    try {
        pool.join();
        ADD_FAILURE() << "pool join did not rethrow the settled task's failure";
    } catch (const child_failure& failure) {
        EXPECT_EQ(failure.payload_, payload);
    }
    EXPECT_FALSE(loop.valid());
}

TEST(RuviaDeathTest, task_scope_join_terminates_when_destroyed_before_await_resume) {
    ASSERT_EXIT(
        {
            ruvia::test::handoff_worker owner;
            const ruvia::event_loop_runner_guard runner(owner.attachment_);
            ruvia::task_group scope(owner.worker_);
            ruvia::stop_source stop;
            scope.spawn([](const ruvia::worker_ref& w, ruvia::stop_token tok) -> ruvia::task<void> {
                static_cast<void>(co_await ruvia::sleep_for(w, std::chrono::hours(1), std::move(tok)));
            }(owner.worker_, stop.token()));

            auto join_op = scope.join();
            ASSERT_FALSE(join_op.await_ready());
            ASSERT_TRUE(join_op.await_suspend(std::noop_coroutine()));
            stop.request_stop();
            while (owner.io_.poll() != 0U) {
            }
            ruvia::test::exit_success_on_terminate();
            // Destroying join_op here without await_resume() must terminate.
        },
        ::testing::ExitedWithCode(EXIT_SUCCESS), "");
}
