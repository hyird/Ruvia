#include "ruvia/task_group.h"

#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#ifndef _WIN32
#include <unistd.h>
#endif

#include <asio/io_context.hpp>
#include <gtest/gtest.h>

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

ruvia::task<void> increment(ruvia::worker_ref worker_value, int& value) {
    static_cast<void>(co_await ruvia::sleep_for(worker_value, std::chrono::milliseconds(1)));
    ++value;
    co_return;
}

ruvia::task<void> fail() {
    throw std::runtime_error("child failed");
    co_return;
}

ruvia::task<void> no_op() {
    co_return;
}

struct child_failure final {
    std::shared_ptr<int> payload_;
};

ruvia::task<void> fail_with_payload(std::shared_ptr<int> payload) {
    throw child_failure{std::move(payload)};
    co_return;
}

ruvia::task<void> join_failed_child(const ruvia::worker_ref& worker, std::shared_ptr<int> payload) {
    ruvia::task_group children(worker);
    children.spawn(fail_with_payload(std::move(payload)));
    co_await children.join();
}

ruvia::task<void> abandon_settled_result(ruvia::worker_ref worker, ruvia::root_task<void> settled) {
    EXPECT_FALSE(worker.accepting());
    const auto abandoned = std::move(settled);
    co_return;
}

ruvia::task<void> verify_join_releases_observed_failure(ruvia::worker_ref worker_value) {
    ruvia::task_group scope(worker_value);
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
}

ruvia::task<void> observe_join(ruvia::task_group::join_operation join, bool& completed) {
    co_await std::move(join);
    completed = true;
}

ruvia::task<void> join_and_destroy_on_failure(std::optional<ruvia::task_group>& primary, const bool& deferred_turn, bool& completed_after_node_release, ruvia::worker_signal& done) {
    bool caught = false;
    try {
        co_await primary->join();
    } catch (const std::runtime_error& error) {
        caught = std::string_view(error.what()) == "child failed";
    }
    completed_after_node_release = caught && primary->size() == 0 && deferred_turn;
    primary.reset();
    done.notify();
}

ruvia::task<void> verify_stop_callback_reentrant_join_waits_for_finish(ruvia::worker_ref worker_value, bool& success) {
    std::optional<ruvia::task_group> primary(std::in_place, worker_value);
    ruvia::task_group observer(worker_value);
    ruvia::worker_signal done(worker_value);
    bool active_during_stop_callback = false;
    bool deferred_turn = false;
    bool completed_after_node_release = false;
    ruvia::stop_registration registration;
    primary->token().register_callback(registration, [&]() noexcept {
        active_during_stop_callback = primary.has_value() && primary->size() == 1;
        observer.spawn(join_and_destroy_on_failure(primary, deferred_turn, completed_after_node_release, done));
        // Work deferred before the join becomes ready must run before it resumes.
        EXPECT_TRUE(worker_value.defer_completion([&deferred_turn] {
            deferred_turn = true;
        }));
    });
    primary->spawn(fail());
    co_await done.wait();
    co_await observer.join();
    success = active_during_stop_callback && completed_after_node_release && !primary.has_value();
}

ruvia::task<void> wait_for_stop(ruvia::worker_ref worker_value, ruvia::stop_token token, bool& stopped) {
    stopped = co_await ruvia::sleep_for(worker_value, std::chrono::hours(1), std::move(token)) == ruvia::sleep_status::cancelled;
}

ruvia::task<std::unique_ptr<int>> return_after_wake(ruvia::worker_signal& gate, std::unique_ptr<int> value) {
    co_await gate.wait();
    co_return value;
}

ruvia::task<void> consume_child_result(ruvia::task<std::unique_ptr<int>> child, std::unique_ptr<int>& result) {
    result = co_await std::move(child);
}

ruvia::task<ruvia::wait_status> wait_for_deadline_after_wake(ruvia::worker_signal& gate, ruvia::pool_lease_scheduler& pool, ruvia::stop_token stop) {
    co_await gate.wait();
    const auto outcome = co_await pool.acquire({.timeout_ = ruvia::operation_timeout(std::chrono::steady_clock::time_point::min()), .stop_token_ = std::move(stop)});
    co_return outcome.status();
}

ruvia::task<void> observe_deadline_join(ruvia::task_group& children, const std::optional<ruvia::wait_status>& result, bool& joined) {
    co_await children.join();
    EXPECT_EQ(result, ruvia::wait_status::timed_out);
    joined = true;
}

ruvia::task<void> verify_join_waits_for_deadline_result(ruvia::worker_ref worker) {
    ruvia::pool_lease_scheduler pool(1, worker);
    const auto held = pool.try_acquire();
    EXPECT_TRUE(held.has_value());
    ruvia::worker_signal gate(worker);
    std::optional<ruvia::wait_status> result;
    bool joined = false;
    ruvia::task_group children(worker);
    ruvia::task_group observer(worker);
    auto consume = [](ruvia::task<ruvia::wait_status> pending, std::optional<ruvia::wait_status>& outcome) -> ruvia::task<void> {
        outcome = co_await std::move(pending);
    };
    children.spawn(consume(wait_for_deadline_after_wake(gate, pool, children.token()), result));
    observer.spawn(observe_deadline_join(children, result, joined));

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
}

struct release_sibling_on_retirement final {
    ruvia::worker_signal& gate_;

    ~release_sibling_on_retirement() {
        gate_.notify();
    }
};

ruvia::task<std::unique_ptr<int>> first_scoped_result(ruvia::worker_signal& gate, bool fail_first) {
    co_await gate.wait();
    if (fail_first) {
        throw std::runtime_error("first scoped result failed");
    }
    co_return std::make_unique<int>(17);
}

ruvia::task<void> await_first_scoped_result(ruvia::worker_signal& gate, bool fail_first, std::unique_ptr<int>& result, std::unique_ptr<release_sibling_on_retirement> retirement) {
    // Keep the notification in a frame parameter so it runs on retirement,
    // not when the waiter returns or unwinds from the result.
    static_cast<void>(retirement);
    result = co_await first_scoped_result(gate, fail_first);
}

ruvia::task<void> await_second_scoped_result(ruvia::worker_signal& gate, const ruvia::task_group& children, bool fail_first, std::unique_ptr<int>& result) {
    result = co_await return_after_wake(gate, std::make_unique<int>(29));
    EXPECT_EQ(children.size(), 1U);
    EXPECT_EQ(children.stop_requested(), fail_first);
}

ruvia::task<void> verify_scoped_result_retirement_order(ruvia::worker_ref worker, bool fail_first) {
    ruvia::worker_signal first_gate(worker);
    ruvia::worker_signal second_gate(worker);
    std::unique_ptr<int> first_result;
    std::unique_ptr<int> second_result;
    ruvia::task_group children(worker);
    children.spawn(await_first_scoped_result(first_gate, fail_first, first_result, std::make_unique<release_sibling_on_retirement>(second_gate)));
    children.spawn(await_second_scoped_result(second_gate, children, fail_first, second_result));
    EXPECT_EQ(children.size(), 2U);

    first_gate.notify();
    try {
        co_await children.join();
        EXPECT_FALSE(fail_first) << "join did not report the first result's exception";
    } catch (const std::runtime_error& error) {
        EXPECT_TRUE(fail_first);
        EXPECT_STREQ(error.what(), "first scoped result failed");
    }
    EXPECT_TRUE(children.empty());
    EXPECT_EQ(children.stop_requested(), fail_first);
    EXPECT_EQ(first_result ? *first_result : 0, fail_first ? 0 : 17);
    EXPECT_EQ(second_result ? *second_result : 0, 29);
    try {
        co_await children.join();
        ADD_FAILURE() << "a completed join allowed a second join";
    } catch (const std::logic_error&) {
    }
}

ruvia::task<void> verify_same_wake_completion_and_reuse(ruvia::worker_ref worker) {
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
    EXPECT_EQ(children.size(), 1U);
    gate.notify();
    co_await children.join();
    EXPECT_TRUE(children.empty());
    EXPECT_FALSE(children.stop_requested());
    EXPECT_EQ(first_result ? *first_result : 0, 17);
    EXPECT_EQ(second_result ? *second_result : 0, 29);
    EXPECT_EQ(reused_result ? *reused_result : 0, 41);
}

ruvia::task<void> fail_after_wake(ruvia::worker_signal& gate) {
    co_await gate.wait();
    throw std::runtime_error("gated child failed");
}

ruvia::task<void> verify_failure_cancels_sibling(ruvia::worker_ref worker) {
    ruvia::task_group children(worker);
    ruvia::worker_signal gate(worker);
    bool stopped = false;
    children.spawn(wait_for_stop(worker, children.token(), stopped));
    children.spawn(fail_after_wake(gate));
    gate.notify();
    try {
        co_await children.join();
        ADD_FAILURE() << "join did not propagate the child failure";
    } catch (const std::runtime_error& error) {
        EXPECT_STREQ(error.what(), "gated child failed");
    }
    EXPECT_TRUE(stopped);
    EXPECT_TRUE(children.empty());
    EXPECT_TRUE(children.stop_requested());
}

ruvia::task<void> verify_task_and_operation_joins_with_mixed_siblings(ruvia::worker_ref worker) {
    ruvia::worker_signal failure_gate(worker);
    ruvia::worker_signal failure_seen(worker);
    ruvia::worker_signal success_gate(worker);
    ruvia::capability_scope operations(worker);
    ruvia::task_group children(worker);
    int operation_joins = 0;
    int failure_observations = 0;
    int result_deliveries = 0;
    std::unique_ptr<int> result;
    const auto consume_success = [](ruvia::task<std::unique_ptr<int>> pending, std::unique_ptr<int>& destination, int& deliveries) -> ruvia::task<void> {
        destination = co_await std::move(pending);
        ++deliveries;
    };
    const auto join_operations = [](ruvia::capability_scope& scope, int& joins, const int& deliveries) -> ruvia::task<void> {
        co_await scope.close_and_join();
        ++joins;
        EXPECT_FALSE(scope.has_pending_operations());
        EXPECT_EQ(deliveries, 1);
    };
    const auto join_children = [](ruvia::task_group& scope, int& failures, const int& deliveries) -> ruvia::task<void> {
        try {
            co_await scope.join();
        } catch (const std::runtime_error& error) {
            EXPECT_STREQ(error.what(), "gated child failed");
            ++failures;
        }
        EXPECT_TRUE(scope.empty());
        EXPECT_EQ(deliveries, 1);
    };

    auto registration = children.token().register_callback([&failure_seen]() noexcept {
        failure_seen.notify();
    });
    children.spawn(operations.attach(fail_after_wake(failure_gate)));
    children.spawn(operations.attach(consume_success(operations.attach(return_after_wake(success_gate, std::make_unique<int>(29))), result, result_deliveries)));
    ruvia::task_group observers(worker);
    observers.spawn(join_operations(operations, operation_joins, result_deliveries));
    observers.spawn(join_children(children, failure_observations, result_deliveries));
    EXPECT_FALSE(operations.active());

    // Retire the failing child while the successful sibling is still suspended.
    failure_gate.notify();
    co_await failure_seen.wait();
    EXPECT_TRUE(operations.has_pending_operations());
    EXPECT_EQ(operation_joins, 0);
    EXPECT_EQ(failure_observations, 0);
    EXPECT_EQ(result_deliveries, 0);

    success_gate.notify();
    co_await observers.join();
    EXPECT_EQ(operation_joins, 1);
    EXPECT_EQ(failure_observations, 1);
    EXPECT_EQ(result_deliveries, 1);
    EXPECT_EQ(result ? *result : 0, 29);
}

ruvia::task<void> verify_stop_callback_starts_child(ruvia::worker_ref worker) {
    ruvia::task_group children(worker);
    ruvia::worker_signal wake(worker);
    bool suspended_child_saw_stop = false;
    bool immediate_child_saw_stop = false;
    auto wait_for_callback = [](ruvia::worker_signal& signal, ruvia::stop_token token, bool& saw_stop) -> ruvia::task<void> {
        co_await signal.wait();
        saw_stop = token.stop_requested();
    };
    auto fail_immediately = [](ruvia::stop_token token, bool& saw_stop) -> ruvia::task<void> {
        saw_stop = token.stop_requested();
        co_await fail();
    };
    children.spawn(wait_for_callback(wake, children.token(), suspended_child_saw_stop));
    auto registration = children.token().register_callback([&]() noexcept {
        wake.notify();
        children.spawn(fail_immediately(children.token(), immediate_child_saw_stop));
    });

    children.request_stop();
    EXPECT_TRUE(immediate_child_saw_stop);
    EXPECT_FALSE(suspended_child_saw_stop);
    EXPECT_EQ(children.size(), 2U);
    try {
        co_await children.join();
        ADD_FAILURE() << "join did not propagate the child failure";
    } catch (const std::runtime_error& error) {
        EXPECT_STREQ(error.what(), "child failed");
    }
    EXPECT_TRUE(suspended_child_saw_stop);
    EXPECT_TRUE(children.empty());
}

struct unjoined_scope_holder final {
    explicit unjoined_scope_holder(const ruvia::worker_ref& worker, bool& clean) :
        clean_(clean),
        scope_(worker) {}
    ~unjoined_scope_holder() {
        if (!scope_.empty()) {
            clean_ = false;
        }
    }
    bool& clean_;
    ruvia::task_group scope_;
};

ruvia::task<void> child_with_holder(ruvia::worker_ref worker, std::shared_ptr<unjoined_scope_holder> owned, int delay_ms) {
    if (delay_ms > 0) {
        static_cast<void>(co_await ruvia::sleep_for(worker, std::chrono::milliseconds(delay_ms)));
    }
    static_cast<void>(owned);
}

ruvia::task<void> exercise(ruvia::worker_ref worker_value, bool& success) {
    {
        ruvia::task_group empty_scope(worker_value);
        if (!empty_scope.empty()) {
            co_return;
        }
        {
            auto discarded_cold_join = empty_scope.join();
            static_cast<void>(discarded_cold_join);
        }
        co_await empty_scope.join();
        bool second_join_rejected = false;
        try {
            co_await empty_scope.join();
        } catch (const std::logic_error&) {
            second_join_rejected = true;
        }
        bool spawn_after_join_rejected = false;
        try {
            empty_scope.spawn(no_op());
        } catch (const std::logic_error&) {
            spawn_after_join_rejected = true;
        }
        if (!second_join_rejected || !spawn_after_join_rejected) {
            co_return;
        }
    }

    {
        ruvia::task_group empty_task_scope(worker_value);
        auto moved_from = no_op();
        auto retained = std::move(moved_from);
        static_cast<void>(retained);
        bool empty_task_rejected = false;
        try {
            empty_task_scope.spawn(std::move(moved_from));
        } catch (const std::logic_error&) {
            empty_task_rejected = true;
        }
        co_await empty_task_scope.join();
        if (!empty_task_rejected || empty_task_scope.size() != 0) {
            co_return;
        }
    }

    {
        int completed = 0;
        ruvia::task_group cold_join_scope(worker_value);
        auto cold_child = increment(worker_value, completed);
        auto moved_child = std::move(cold_child);
        EXPECT_EQ(completed, 0);
        EXPECT_TRUE(cold_join_scope.empty());
        cold_join_scope.spawn(std::move(moved_child));
        EXPECT_EQ(cold_join_scope.size(), 1U);
        auto cold_join = cold_join_scope.join();
        auto first_join = std::move(cold_join);
        std::optional<ruvia::task_group::join_operation> second_join;
        bool spawn_before_join_started = false;
        try {
            second_join.emplace(cold_join_scope.join());
        } catch (const std::logic_error&) {
        }
        try {
            cold_join_scope.spawn(increment(worker_value, completed));
            spawn_before_join_started = true;
        } catch (const std::logic_error&) {
        }
        EXPECT_EQ(cold_join_scope.size(), 2U);
        co_await std::move(first_join);
        EXPECT_TRUE(cold_join_scope.empty());
        bool repeated_start_rejected = false;
        if (second_join) {
            try {
                co_await std::move(*second_join);
            } catch (const std::logic_error&) {
                repeated_start_rejected = true;
            }
        }
        if (!spawn_before_join_started || !repeated_start_rejected || completed != 2) {
            co_return;
        }
    }

    {
        int completed = 0;
        ruvia::task_group running_scope(worker_value);
        auto first_join = running_scope.join();
        auto competing_join = running_scope.join();
        running_scope.spawn(increment(worker_value, completed));
        bool join_completed = false;
        ruvia::task_group observer(worker_value);
        observer.spawn(observe_join(std::move(first_join), join_completed));
        bool competing_join_rejected = false;
        try {
            co_await std::move(competing_join);
        } catch (const std::logic_error&) {
            competing_join_rejected = true;
        }
        bool spawn_during_join_rejected = false;
        try {
            running_scope.spawn(no_op());
        } catch (const std::logic_error&) {
            spawn_during_join_rejected = true;
        }
        co_await observer.join();
        if (!join_completed || !competing_join_rejected || !spawn_during_join_rejected || completed != 1) {
            co_return;
        }
    }

    {
        ruvia::stop_token retained;
        int notifications = 0;
        {
            ruvia::task_group scope(worker_value);
            const auto& observed = scope;
            retained = observed.token();
            ruvia::stop_registration registration;
            retained.register_callback(registration, [&]() noexcept {
                ++notifications;
            });
            scope.request_stop();
            scope.request_stop();
            if (observed.token() != retained || !observed.stop_requested() || !retained.stop_requested() || notifications != 1) {
                co_return;
            }
        }
        if (!retained.stop_requested() || notifications != 1) {
            co_return;
        }
    }

    {
        ruvia::task_group cancelled_scope(worker_value);
        {
            auto discarded_join = cancelled_scope.join();
            static_cast<void>(discarded_join);
        }
        bool first_stopped = false;
        bool second_stopped = false;
        cancelled_scope.spawn(wait_for_stop(worker_value, cancelled_scope.token(), first_stopped));
        cancelled_scope.spawn(wait_for_stop(worker_value, cancelled_scope.token(), second_stopped));
        auto join = cancelled_scope.join();
        EXPECT_TRUE(worker_value.defer_completion([&cancelled_scope] {
            cancelled_scope.request_stop();
        }));
        co_await std::move(join);
        if (!first_stopped || !second_stopped || !cancelled_scope.stop_requested() || !cancelled_scope.empty()) {
            co_return;
        }
    }

    {
        // A scope whose children all completed may be destroyed without a
        // join; an unobserved failure is reported instead of lost.
        int completed = 0;
        {
            ruvia::task_group unjoined_scope(worker_value);
            unjoined_scope.spawn(increment(worker_value, completed));
            unjoined_scope.spawn(fail());
            // Completion is delivered after the timer pass that resumed the
            // child, so wait until every child has been retired.
            while (unjoined_scope.size() != 0) {
                static_cast<void>(co_await ruvia::sleep_for(worker_value, std::chrono::milliseconds(1)));
            }
            if (!unjoined_scope.stop_requested()) {
                co_return;
            }
        }
        if (completed != 1) {
            co_return;
        }
    }
    {
        bool scope_clean_on_retire = true;
        auto holder = std::make_shared<unjoined_scope_holder>(worker_value, scope_clean_on_retire);
        for (int index = 0; index < 16; ++index) {
            holder->scope_.spawn(child_with_holder(worker_value, holder, index % 3));
        }
        std::weak_ptr<unjoined_scope_holder> weak_holder = holder;
        holder.reset();
        while (!weak_holder.expired()) {
            static_cast<void>(co_await ruvia::sleep_for(worker_value, std::chrono::milliseconds(1)));
        }
        if (!scope_clean_on_retire) {
            co_return;
        }
    }

    {
        ruvia::task_group completed_failure_scope(worker_value);
        completed_failure_scope.spawn(fail());
        static_cast<void>(co_await ruvia::sleep_for(worker_value, std::chrono::milliseconds(1)));
        bool completed_failure_observed = false;
        try {
            co_await completed_failure_scope.join();
        } catch (const std::runtime_error& error) {
            completed_failure_observed = std::string_view(error.what()) == "child failed";
        }
        if (!completed_failure_observed) {
            co_return;
        }
    }

    int calls = 0;
    ruvia::task_group scope(worker_value);
    scope.spawn(increment(worker_value, calls));
    scope.spawn(fail());
    try {
        co_await scope.join();
    } catch (const std::runtime_error& error) {
        success = calls == 1 && scope.size() == 0 && scope.stop_requested() && std::string_view(error.what()) == "child failed";
    }
}

#ifndef _WIN32
ruvia::task<void> fail_distinct() {
    throw std::logic_error("second child failed\r\n\t\x1b[0m");
    co_return;
}

ruvia::task<void> join_distinct_failures(ruvia::worker_ref worker_value, bool& first_rethrown) {
    ruvia::task_group scope(worker_value);
    scope.spawn(fail());
    scope.spawn(fail());
    scope.spawn(fail_distinct());
    try {
        co_await scope.join();
    } catch (const std::runtime_error& error) {
        first_rethrown = std::string_view(error.what()) == "child failed";
    }
}

// Redirects stderr, where the unhandled-failure diagnostic writes, into a
// file under the test temp root for the guard's lifetime.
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

    // Restores stderr and returns everything written while redirected.
    [[nodiscard]] std::string finish() {
        restore();
        std::string text;
        if (sink_ == nullptr) {
            return text;
        }
        std::rewind(sink_);
        char chunk[256];
        std::size_t read_bytes = 0;
        while ((read_bytes = std::fread(chunk, 1, sizeof(chunk), sink_)) != 0) {
            text.append(chunk, read_bytes);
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

// join rethrows the first child failure; a later, distinct one must still reach
// the unhandled-failure diagnostic, and one equivalent to the first must not
// be reported again.
bool verify_additional_child_failures_are_reported() {
    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8});
    bool first_rethrown = false;
    stderr_capture capture;
    const auto loop = attachment.loop();
    ruvia::test::run_worker_tasks(attachment, join_distinct_failures(loop.worker(), first_rethrown));
    const auto text = capture.finish();
    return first_rethrown && text.find("ruvia: additional task scope child failed: second child failed\\x0d\\x0a\\x09\\x1b[0m\n") != std::string_view::npos && text.find("additional task scope child failed: child failed") == std::string_view::npos;
}
#endif

}  // namespace ruvia::test::task_scope_tests

TEST(Ruvia, task_scope_lifecycle) {
    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8});
    const auto loop_for_worker_value = attachment.loop();
    const auto worker_value = loop_for_worker_value.worker();
    bool success = false;
    bool reentrant_stop_join_safe = false;
    ruvia::test::run_worker_tasks(attachment, ruvia::test::task_scope_tests::exercise(worker_value, success), ruvia::test::task_scope_tests::verify_stop_callback_reentrant_join_waits_for_finish(worker_value, reentrant_stop_join_safe));
    bool additional_failures_reported = true;
#ifndef _WIN32
    additional_failures_reported = ruvia::test::task_scope_tests::verify_additional_child_failures_are_reported();
#endif
    EXPECT_TRUE(success);
    EXPECT_TRUE(reentrant_stop_join_safe);
    EXPECT_TRUE(additional_failures_reported);
}

TEST(Ruvia, task_scope_join_releases_observed_failure) {
    decltype(auto) context = ruvia::test::new_test_io_context();
    ruvia::event_loop_attachment attachment(context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    ruvia::test::run_worker_tasks(attachment, ruvia::test::task_scope_tests::verify_join_releases_observed_failure(loop.worker()));
}

TEST(Ruvia, task_scope_joins_same_wake_children_and_can_spawn_again_before_join) {
    decltype(auto) context = ruvia::test::new_test_io_context();
    ruvia::event_loop_attachment attachment(context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    ruvia::test::run_worker_tasks(attachment, ruvia::test::task_scope_tests::verify_same_wake_completion_and_reuse(loop.worker()));
}

TEST(Ruvia, task_scope_failure_cancels_and_joins_suspended_sibling) {
    decltype(auto) context = ruvia::test::new_test_io_context();
    ruvia::event_loop_attachment attachment(context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    ruvia::test::run_worker_tasks(attachment, ruvia::test::task_scope_tests::verify_failure_cancels_sibling(loop.worker()));
}

TEST(Ruvia, task_scope_and_operation_scope_join_mixed_siblings) {
    decltype(auto) context = ruvia::test::new_test_io_context();
    ruvia::event_loop_attachment attachment(context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    ruvia::test::run_worker_tasks(attachment, ruvia::test::task_scope_tests::verify_task_and_operation_joins_with_mixed_siblings(loop.worker()));
}

TEST(Ruvia, task_scope_spawn_rejects_live_scoped_task_before_cross_worker_handoff) {
    asio::io_context owner_io;
    asio::io_context other_io;
    ruvia::event_loop_attachment owner(owner_io, {.blocking_pool_ = nullptr});
    ruvia::event_loop_attachment other(other_io, {.blocking_pool_ = nullptr});
    const auto owner_loop = owner.loop();
    const auto other_loop = other.loop();
    ruvia::capability_scope operations(owner_loop.worker());
    ruvia::task_group owner_children(owner_loop.worker());
    ruvia::task_group other_children(other_loop.worker());
    std::optional<ruvia::task<void>> child;
    auto payload = std::make_shared<int>(27);
    const std::weak_ptr<int> observed = payload;
    int result = 0;
    const auto run_child = [](std::shared_ptr<int> owned, int& consumed) -> ruvia::task<void> {
        consumed = *owned;
        co_return;
    };
    {
        const ruvia::event_loop_runner_guard runner(owner);
        child.emplace(operations.attach(run_child(std::move(payload), result)));
        EXPECT_THROW(other_children.spawn(std::move(*child)), std::logic_error);
        EXPECT_TRUE(child->valid());
    }
    {
        const ruvia::event_loop_runner_guard runner(other);
        EXPECT_THROW(other_children.spawn(std::move(*child)), std::logic_error);
        EXPECT_TRUE(other_children.empty());
        EXPECT_TRUE(child->valid());
        EXPECT_FALSE(observed.expired());
        EXPECT_EQ(result, 0);
    }
    {
        const ruvia::event_loop_runner_guard runner(owner);
        owner_children.spawn(std::move(*child));
    }
    const auto join_owned = [](ruvia::task_group& children, ruvia::capability_scope& scope) -> ruvia::task<void> {
        co_await children.join();
        EXPECT_FALSE(scope.has_pending_operations());
    };
    ruvia::test::run_worker_tasks(owner, join_owned(owner_children, operations));
    EXPECT_EQ(result, 27);
    EXPECT_TRUE(observed.expired());
    other.request_stop();
    other.run();
}

TEST(Ruvia, task_scope_wrong_worker_await_consumes_only_that_join_operation) {
    using namespace ruvia::test::task_scope_tests;
    asio::io_context owner_io;
    asio::io_context other_io;
    ruvia::event_loop_attachment owner(owner_io, {.blocking_pool_ = nullptr});
    ruvia::event_loop_attachment other(other_io, {.blocking_pool_ = nullptr});
    const auto owner_loop = owner.loop();
    ruvia::task_group children(owner_loop.worker());
    std::optional<ruvia::task_group::join_operation> failed_join;
    std::optional<ruvia::task_group::join_operation> independent_join;
    {
        const ruvia::event_loop_runner_guard runner(owner);
        failed_join.emplace(children.join());
        independent_join.emplace(children.join());
    }
    {
        const ruvia::event_loop_runner_guard runner(other);
        EXPECT_THROW((void)failed_join->await_ready(), std::logic_error);
    }
    {
        const ruvia::event_loop_runner_guard runner(owner);
        children.spawn(no_op());
        ASSERT_EQ(children.size(), 1U);
        EXPECT_THROW((void)failed_join->await_ready(), std::logic_error);
    }
    bool joined = false;
    ruvia::test::run_worker_tasks(owner, observe_join(std::move(*independent_join), joined));
    EXPECT_TRUE(joined);
    EXPECT_TRUE(children.empty());
    other.request_stop();
    other.run();
}

TEST(Ruvia, task_scope_stop_callback_can_start_an_immediately_failing_child) {
    decltype(auto) context = ruvia::test::new_test_io_context();
    ruvia::event_loop_attachment attachment(context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    ruvia::test::run_worker_tasks(attachment, ruvia::test::task_scope_tests::verify_stop_callback_starts_child(loop.worker()));
}

TEST(Ruvia, task_scope_retires_first_result_and_delivers_second_before_join) {
    decltype(auto) context = ruvia::test::new_test_io_context();
    ruvia::event_loop_attachment attachment(context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    ruvia::test::run_worker_tasks(attachment, ruvia::test::task_scope_tests::verify_scoped_result_retirement_order(loop.worker(), false));
}

TEST(Ruvia, task_scope_reports_first_result_failure_and_delivers_second_before_join) {
    decltype(auto) context = ruvia::test::new_test_io_context();
    ruvia::event_loop_attachment attachment(context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    ruvia::test::run_worker_tasks(attachment, ruvia::test::task_scope_tests::verify_scoped_result_retirement_order(loop.worker(), true));
}

TEST(Ruvia, task_scope_join_waits_for_deadline_result) {
    decltype(auto) context = ruvia::test::new_test_io_context();
    ruvia::event_loop_attachment attachment(context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    ruvia::test::run_worker_tasks(attachment, ruvia::test::task_scope_tests::verify_join_waits_for_deadline_result(loop.worker()));
}

TEST(Ruvia, task_scope_settled_failure_reaches_pool_join_during_stop) {
    ruvia::worker_pool pool({.loop_count_ = 1, .queue_capacity_ = 1, .blocking_pool_ = nullptr});
    const auto loop = pool.loop(0);
    const auto payload = std::make_shared<int>(27);
    auto submitted = loop.submit(ruvia::test::task_scope_tests::join_failed_child(loop.worker(), payload));
    ASSERT_TRUE(submitted.accepted());
    auto root = std::move(submitted).take_value();
    pool.start();
    ASSERT_TRUE(root.wait_for(std::chrono::seconds(5)));
    ASSERT_TRUE(loop.worker().accepting());

    // Keep the settled exception owned until join has closed admission.
    const auto abandon_on_stop = loop.on_stop([worker = loop.worker(), settled = std::move(root)]() mutable {
        return ruvia::test::task_scope_tests::abandon_settled_result(worker, std::move(settled));
    });
    ASSERT_TRUE(abandon_on_stop.registered());
    try {
        pool.join();
        ADD_FAILURE() << "pool join did not rethrow the settled task's failure";
    } catch (const ruvia::test::task_scope_tests::child_failure& failure) {
        EXPECT_EQ(failure.payload_, payload);
    }
    EXPECT_FALSE(loop.valid());
}

TEST(RuviaDeathTest, task_scope_join_terminates_when_destroyed_before_await_resume) {
    const auto destroy_join_after_wake_before_resume = [] {
        asio::io_context io_context;
        ruvia::event_loop_attachment attachment(io_context, {.queue_capacity_ = 8});
        const auto loop = attachment.loop();
        const auto worker = loop.worker();
        const ruvia::event_loop_runner_guard runner(attachment);
        ruvia::task_group scope(worker);
        ruvia::stop_source stop;
        scope.spawn([](const ruvia::worker_ref& w, ruvia::stop_token tok) -> ruvia::task<void> {
            (void)co_await ruvia::sleep_for(w, std::chrono::hours(1), std::move(tok));
        }(worker, stop.token()));

        auto join_op = scope.join();
        ASSERT_FALSE(join_op.await_ready());
        join_op.await_suspend(std::noop_coroutine());
        // Complete the child so resume_join_if_idle clears continuation_ and defers resume,
        // then destroy join_op without calling await_resume().
        stop.request_stop();
        while (io_context.poll() != 0U) {
        }
        std::set_terminate([] {
            std::_Exit(EXIT_SUCCESS);
        });
    };
    ASSERT_EXIT(
        {
            destroy_join_after_wake_before_resume();
            std::_Exit(EXIT_FAILURE);
        },
        ::testing::ExitedWithCode(EXIT_SUCCESS), "");
}
