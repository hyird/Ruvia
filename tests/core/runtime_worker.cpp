#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <condition_variable>
#include <coroutine>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include <asio/bind_executor.hpp>
#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/ip/udp.hpp>
#include <asio/post.hpp>
#include <asio/steady_timer.hpp>
#include <gtest/gtest.h>

#include "runtime_worker_fixture.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/function_ref.h"
#include "ruvia/move_only_function.h"
#include "ruvia/stop_token.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_cancellation.h"
#include "ruvia/worker_pool.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_runtime.h"
#include "ruvia/worker_signal.h"
#include "ruvia/worker_timer.h"
#include "ruvia/worker_wait.h"

namespace ruvia::test::runtime_worker_tests {

using namespace ruvia::test::runtime_worker;

static_assert(std::is_constructible_v<worker_signal, worker_ref&>);
static_assert(std::is_constructible_v<worker_signal, const worker_ref&>);
static_assert(!std::is_constructible_v<worker_signal, worker_ref&&>);
static_assert(!std::is_constructible_v<worker_signal, const worker_ref&&>);
static_assert(std::is_constructible_v<task_group, worker_ref&>);
static_assert(std::is_constructible_v<task_group, const worker_ref&>);
static_assert(!std::is_constructible_v<task_group, worker_ref&&>);
static_assert(!std::is_constructible_v<task_group, const worker_ref&&>);

struct task_result_source final {
    int constructions_{0};
    int moves_{0};
    int live_{0};
    bool fail_move_{false};
};

struct task_result_value final {
    explicit task_result_value(task_result_source& source) noexcept :
        source_(&source) {
        ++source_->constructions_;
        ++source_->live_;
    }
    task_result_value(task_result_value&& other) :
        source_(other.source_) {
        ++source_->moves_;
        if (source_->fail_move_) {
            throw std::runtime_error("task result move failed");
        }
        ++source_->live_;
    }
    task_result_value(const task_result_value&) = delete;
    task_result_value& operator=(const task_result_value&) = delete;
    task_result_value& operator=(task_result_value&&) = delete;
    ~task_result_value() {
        --source_->live_;
    }

    task_result_source* source_;
};

task<task_result_value> make_task_result(task_result_source& source) {
    co_return source;
}

struct failing_task_result_source final {
    operator int() const {
        if (fail_) {
            throw std::runtime_error("task result conversion failed");
        }
        return 0;
    }

    // Keep the success path reachable to MSVC's whole-program optimizer.
    volatile bool fail_{true};
};

task<int> make_failing_task_result() {
    co_return failing_task_result_source{};
}

task<void> observe_task_result_construction() {
    task_result_source source;
    auto cold = make_task_result(source);
    EXPECT_EQ(source.constructions_, 0);
    {
        const auto value = co_await std::move(cold);
        EXPECT_EQ(value.source_, &source);
        EXPECT_EQ(source.constructions_, 1);
        EXPECT_EQ(source.moves_, 1);
        EXPECT_EQ(source.live_, 1);
    }
    EXPECT_EQ(source.live_, 0);

    task_result_source failing_source{.fail_move_ = true};
    try {
        const auto value = co_await make_task_result(failing_source);
        ADD_FAILURE() << "task result move did not throw";
    } catch (const std::runtime_error& error) {
        EXPECT_STREQ(error.what(), "task result move failed");
    }
    EXPECT_EQ(failing_source.constructions_, 1);
    EXPECT_EQ(failing_source.moves_, 1);
    EXPECT_EQ(failing_source.live_, 0);

    try {
        static_cast<void>(co_await make_failing_task_result());
        ADD_FAILURE() << "task result conversion did not throw";
    } catch (const std::runtime_error& error) {
        EXPECT_STREQ(error.what(), "task result conversion failed");
    }
}

TEST(Ruvia, task_result_construction_and_extraction_preserve_exceptions) {
    worker_pool loops({.loop_count_ = 1, .queue_capacity_ = 8});
    const auto loop = loops.loop(0);
    auto root = loop.submit(observe_task_result_construction()).take_value();
    loops.start();
    root.wait();
    loops.request_stop();
    loops.join();
    std::move(root).take_value();
}

TEST(Ruvia, worker_root_throwing_extraction_releases_completed_result) {
    task_result_source source;
    std::exception_ptr reported;
    asio::io_context context;
    event_loop_attachment attachment(context, {.blocking_pool_ = nullptr, .failure_ = [&](std::exception_ptr failure) noexcept {
        reported = std::move(failure);
    }});
    const auto loop = attachment.loop();
    auto root = loop.submit(make_task_result(source)).take_value();
    EXPECT_FALSE(root.ready());

    {
        const event_loop_runner_guard runner(attachment);
        context.poll();
    }
    ASSERT_TRUE(root.ready());
    ASSERT_EQ(source.live_, 1);

    // Only the consumer's move throws, after the worker has delivered the result.
    source.fail_move_ = true;
    EXPECT_THROW(static_cast<void>(std::move(root).take_value()), std::runtime_error);
    EXPECT_FALSE(root.valid());
    EXPECT_EQ(source.live_, 0);
    EXPECT_TRUE(loop.worker().accepting());

    attachment.request_stop();
    attachment.run();
    EXPECT_EQ(reported, nullptr);
}

struct root_assignment_result final {
    explicit root_assignment_result(int value, ruvia::move_only_function<void()>* on_retire = nullptr, std::unique_ptr<root_task<root_assignment_result>> child = {}) noexcept :
        value_(value),
        on_retire_(on_retire),
        child_(std::move(child)) {}
    root_assignment_result(root_assignment_result&& other) noexcept :
        value_(other.value_),
        on_retire_(std::exchange(other.on_retire_, nullptr)),
        child_(std::move(other.child_)) {}
    root_assignment_result(const root_assignment_result&) = delete;
    root_assignment_result& operator=(const root_assignment_result&) = delete;
    root_assignment_result& operator=(root_assignment_result&&) = delete;
    ~root_assignment_result() {
        if (on_retire_ != nullptr && *on_retire_) {
            auto callback = std::exchange(*on_retire_, {});
            callback();
        }
    }

    int value_;
    ruvia::move_only_function<void()>* on_retire_;
    std::unique_ptr<root_task<root_assignment_result>> child_;
};

task<root_assignment_result> make_root_assignment_result(root_assignment_result value, bool fail = false) {
    if (fail) {
        throw std::runtime_error("expected root task failure");
    }
    co_return std::move(value);
}

TEST(Ruvia, worker_root_move_assignment_captures_source_before_retiring_old_result) {
    ruvia::move_only_function<void()> retirement;
    worker_pool loops({.loop_count_ = 1, .queue_capacity_ = 8});
    const auto loop = loops.loop(0);
    auto source = loop.submit(make_root_assignment_result(root_assignment_result(42))).take_value();
    auto replacement = loop.submit(make_root_assignment_result(root_assignment_result(99))).take_value();
    auto destination = loop.submit(make_root_assignment_result(root_assignment_result(7, &retirement))).take_value();
    loops.start();
    source.wait();
    replacement.wait();
    destination.wait();
    loops.request_stop();
    loops.join();

    bool retired = false;
    retirement = [&] {
        retired = true;
        source = std::move(replacement);
    };
    destination = std::move(source);
    EXPECT_TRUE(retired);
    EXPECT_EQ(std::move(destination).take_value().value_, 42);
    ASSERT_TRUE(source.valid());
    EXPECT_EQ(std::move(source).take_value().value_, 99);
}

TEST(Ruvia, worker_root_move_assignment_can_take_source_owned_by_old_result) {
    for (const bool fail : {false, true}) {
        SCOPED_TRACE(fail);
        ruvia::move_only_function<void()> retirement;
        worker_pool loops({.loop_count_ = 1, .queue_capacity_ = 8});
        const auto loop = loops.loop(0);
        auto child = std::make_unique<root_task<root_assignment_result>>(loop.submit(make_root_assignment_result(root_assignment_result(42), fail)).take_value());
        auto* const source = child.get();
        auto destination = loop.submit(make_root_assignment_result(root_assignment_result(7, &retirement, std::move(child)))).take_value();
        loops.start();
        source->wait();
        destination.wait();
        loops.request_stop();
        loops.join();

        bool retired = false;
        retirement = [&] {
            retired = true;
        };
        destination = std::move(*source);
        EXPECT_TRUE(retired);
        if (fail) {
            EXPECT_THROW(static_cast<void>(std::move(destination).take_value()), std::runtime_error);
        } else {
            EXPECT_EQ(std::move(destination).take_value().value_, 42);
        }
        EXPECT_FALSE(destination.valid());
    }
}

struct root_resumption final {
    [[nodiscard]] bool await_ready() const noexcept {
        return false;
    }
    void await_suspend(std::coroutine_handle<> continuation) {
        suspended_.set_value(continuation);
    }
    void await_resume() const noexcept {}

    std::promise<std::coroutine_handle<>>& suspended_;
};

task<int> resume_root_after_stop(const worker_ref& worker, std::promise<std::coroutine_handle<>>& suspended) {
    co_await root_resumption{suspended};
    EXPECT_TRUE(worker.is_current());
    EXPECT_FALSE(worker.accepting());
    co_return 42;
}

TEST(Ruvia, worker_runtime_stop_admission_waits_for_started_root_resumption) {
    std::promise<std::coroutine_handle<>> suspended;
    auto continuation = suspended.get_future();
    worker_runtime runtime({.queue_capacity_ = 1});
    const auto loop = runtime.loop();
    auto root = loop.submit(resume_root_after_stop(loop.worker(), suspended)).take_value();
    bool stop_admission_ran = false;
    runtime.configure({.stop_admission_ = [&]() noexcept {
        EXPECT_TRUE(root.ready());
        stop_admission_ran = true;
        runtime.finalize();
    }});
    ASSERT_TRUE(runtime.start());
    const auto resume = continuation.get();

    runtime.request_stop();
    EXPECT_FALSE(root.ready());
    loop.worker().defer_resume(resume);
    runtime.join();

    EXPECT_TRUE(stop_admission_ran);
    EXPECT_FALSE(loop.valid());
    ASSERT_TRUE(root.ready());
    EXPECT_EQ(std::move(root).take_value(), 42);
}

TEST(Ruvia, worker_pool_drains_started_root_resumption_after_admission_closes) {
    std::promise<std::coroutine_handle<>> suspended;
    auto continuation = suspended.get_future();
    worker_pool pool({.loop_count_ = 1, .queue_capacity_ = 1, .blocking_pool_ = nullptr});
    const auto loop = pool.loop(0);
    auto root = loop.submit(resume_root_after_stop(loop.worker(), suspended)).take_value();
    pool.start();
    const auto resume = continuation.get();

    pool.request_stop();
    EXPECT_FALSE(root.ready());
    EXPECT_EQ(loop.worker().post([] {}).status(), post_status::stopping);
    loop.worker().defer_resume(resume);
    pool.join();

    EXPECT_FALSE(loop.valid());
    ASSERT_TRUE(root.ready());
    EXPECT_EQ(std::move(root).take_value(), 42);
}

task<root_assignment_result> signal_root_result(worker_signal& signal, bool& started, ruvia::move_only_function<void()>& retirement) {
    started = true;
    co_await signal.wait();
    EXPECT_TRUE(signal.worker().is_current());
    EXPECT_FALSE(signal.worker().accepting());
    co_return root_assignment_result(42, &retirement);
}

TEST(Ruvia, worker_attachment_retires_abandoned_root_result_before_closing_cleanup_admission) {
    asio::io_context context;
    const auto failure = std::make_exception_ptr(std::runtime_error("abandoned result cleanup failed"));
    std::exception_ptr reported;
    int reports = 0;
    int retirements = 0;
    bool started = false;
    bool cleanup_ran = false;
    const auto receive_failure = [&](std::exception_ptr error) noexcept {
        ++reports;
        reported = std::move(error);
    };
    event_loop_attachment attachment(context, {.blocking_pool_ = nullptr, .failure_ = receive_failure});
    const auto loop = attachment.loop();
    worker_signal signal(loop.worker());
    ruvia::move_only_function<void()> retirement = [&] {
        EXPECT_TRUE(loop.worker().is_current());
        ++retirements;
        const bool scheduled = loop.defer_cleanup([&] {
            EXPECT_TRUE(loop.worker().is_current());
            cleanup_ran = true;
            loop.report_failure(failure);
        });
        EXPECT_TRUE(scheduled);
    };
    auto root = std::make_optional(loop.submit(signal_root_result(signal, started, retirement)).take_value());
    {
        const event_loop_runner_guard runner(attachment);
        context.poll();
    }
    EXPECT_TRUE(started);

    attachment.request_stop();
    {
        const event_loop_runner_guard runner(attachment);
        context.poll();
    }
    EXPECT_TRUE(attachment.valid());
    EXPECT_FALSE(loop.worker().accepting());
    EXPECT_FALSE(root->ready());
    root.reset();
    EXPECT_TRUE(loop.worker().defer_completion([&] {
        signal.notify();
        EXPECT_EQ(retirements, 0);
    }));
    attachment.run();

    EXPECT_FALSE(attachment.valid());
    EXPECT_EQ(retirements, 1);
    EXPECT_TRUE(cleanup_ran);
    EXPECT_EQ(reports, 1);
    EXPECT_EQ(reported, failure);
}

struct tracked_bytes final {
    tracked_bytes(payload_tracker& tracker, char fill) :
        tracker_(&tracker),
        bytes_(4096, fill) {
        ++tracker_->allocations_;
    }

    tracked_bytes(const tracked_bytes& other) :
        tracker_(other.tracker_),
        bytes_(other.bytes_) {
        if (tracker_) {
            ++tracker_->allocations_;
        }
    }

    tracked_bytes(tracked_bytes&& other) noexcept :
        tracker_(std::exchange(other.tracker_, nullptr)),
        bytes_(std::move(other.bytes_)) {}

    tracked_bytes& operator=(const tracked_bytes&) = delete;
    tracked_bytes& operator=(tracked_bytes&&) = delete;

    ~tracked_bytes() {
        if (tracker_) {
            ++tracker_->deallocations_;
        }
    }

    [[nodiscard]] bool intact(char fill) const noexcept {
        return bytes_.size() == 4096 && bytes_.front() == fill && bytes_.back() == fill;
    }

    payload_tracker* tracker_{nullptr};
    std::vector<char> bytes_;
};

struct post_payload final {
    explicit post_payload(payload_tracker& resource) :
        bytes_(resource, 'x') {}
    post_payload(post_payload&&) noexcept = default;
    post_payload(const post_payload&) = delete;
    tracked_bytes bytes_;
};

struct reentrant_post_state final {
    std::unique_ptr<worker_pool> pool_{std::make_unique<worker_pool>(worker_pool_options{.loop_count_ = 1, .queue_capacity_ = 1})};
    event_loop_ref loop_{pool_->loop(0)};
    std::promise<bool> completed_;

    void shut_down_loop() noexcept {
        loop_ = {};
        pool_.reset();
    }

    void retry(move_only_function<void()> task_value) {
        auto completion = completed_.get_future();
        worker_pool recovery({.loop_count_ = 1, .queue_capacity_ = 1});
        const auto loop = recovery.loop(0);
        ASSERT_EQ(loop.worker().post(std::move(task_value)).status(), post_status::accepted);
        recovery.start();
        const auto status = completion.wait_for(std::chrono::seconds(5));
        recovery.request_stop();
        recovery.join();
        ASSERT_EQ(status, std::future_status::ready);
        EXPECT_TRUE(completion.get());
    }
};

struct inline_reentrant_post_callable final {
    explicit inline_reentrant_post_callable(reentrant_post_state& state_value) noexcept :
        state_(&state_value) {
        payload_.fill('x');
    }
    inline_reentrant_post_callable(const inline_reentrant_post_callable& other) noexcept :
        state_(other.state_),
        payload_(other.payload_) {
        state_->shut_down_loop();
    }
    inline_reentrant_post_callable(inline_reentrant_post_callable&& other) noexcept :
        state_(other.state_),
        payload_(other.payload_) {
        state_->shut_down_loop();
    }
    ~inline_reentrant_post_callable() {
        payload_.fill('\0');
    }

    void operator()() {
        state_->completed_.set_value(payload_.size() == 16 && payload_.front() == 'x' && payload_.back() == 'x');
    }

    reentrant_post_state* state_;
    std::array<char, 16> payload_{};
};

struct heap_reentrant_post_callable final {
    explicit heap_reentrant_post_callable(reentrant_post_state& state_value, payload_tracker& resource) :
        state_(&state_value),
        payload_(resource, 'x') {}
    heap_reentrant_post_callable(const heap_reentrant_post_callable& other) :
        state_(other.state_),
        payload_(other.payload_) {
        state_->shut_down_loop();
    }
    heap_reentrant_post_callable(heap_reentrant_post_callable&& other) noexcept :
        state_(other.state_),
        payload_(std::move(other.payload_)) {
        state_->shut_down_loop();
    }
    ~heap_reentrant_post_callable() = default;

    void operator()() {
        state_->completed_.set_value(payload_.intact('x'));
    }

    reentrant_post_state* state_;
    tracked_bytes payload_;
};

struct reentrant_worker_post_state final {
    std::unique_ptr<worker_pool> pool_{std::make_unique<worker_pool>(worker_pool_options{.loop_count_ = 1, .queue_capacity_ = 1})};
    const event_loop_ref loop_{pool_->loop(0)};
    std::optional<worker_ref> worker_{loop_.worker()};
    bool retired_{false};
    bool payload_valid_{false};
    bool erase_on_destroy_{false};

    void retire() noexcept {
        if (retired_) {
            return;
        }
        retired_ = true;
        worker_.reset();
        pool_.reset();
    }
};

struct inline_worker_callable final {
    explicit inline_worker_callable(reentrant_worker_post_state& state_value) noexcept :
        state_(&state_value) {
        payload_.fill('i');
    }
    inline_worker_callable(const inline_worker_callable&) = delete;
    inline_worker_callable(inline_worker_callable&& other) noexcept :
        state_(other.state_),
        payload_(other.payload_) {
        state_->retire();
    }
    void operator()() {
        state_->payload_valid_ = payload_.front() == 'i' && payload_.back() == 'i';
    }
    reentrant_worker_post_state* state_;
    std::array<char, 16> payload_{};
};

struct heap_worker_callable final {
    explicit heap_worker_callable(reentrant_worker_post_state& state_value, payload_tracker& resource) :
        state_(&state_value),
        payload_(resource, 'h') {}
    heap_worker_callable(const heap_worker_callable& other) :
        state_(other.state_),
        payload_(other.payload_) {
        state_->retire();
    }
    heap_worker_callable(heap_worker_callable&&) noexcept = default;
    void operator()() {
        state_->payload_valid_ = payload_.intact('h');
    }
    reentrant_worker_post_state* state_;
    tracked_bytes payload_;
};

struct erased_worker_callable final {
    explicit erased_worker_callable(reentrant_worker_post_state& state_value) noexcept :
        state_(&state_value) {
        payload_.fill('e');
    }
    erased_worker_callable(const erased_worker_callable&) = delete;
    erased_worker_callable(erased_worker_callable&& other) noexcept :
        state_(other.state_),
        payload_(other.payload_) {}
    ~erased_worker_callable() {
        if (state_->erase_on_destroy_) {
            state_->retire();
        }
    }
    void operator()() {
        state_->payload_valid_ = payload_.front() == 'e' && payload_.back() == 'e';
    }
    reentrant_worker_post_state* state_;
    std::array<char, 16> payload_{};
};

TEST(Ruvia, worker_ref_callable_lifetime) {
    const auto run_rejected = [](post_result<> rejected) {
        ASSERT_EQ(rejected.status(), post_status::stopping);
        ASSERT_NE(rejected.rejected(), nullptr);
        auto task_value = std::move(rejected).take_rejected();
        worker_pool recovery({.loop_count_ = 1, .queue_capacity_ = 1});
        const auto loop = recovery.loop(0);
        ASSERT_EQ(loop.worker().post(std::move(task_value)).status(), post_status::accepted);
        recovery.start();
        recovery.join();
    };
    const auto check_retired = [&run_rejected](reentrant_worker_post_state& state, post_result<> rejected) {
        ASSERT_TRUE(state.retired_);
        EXPECT_FALSE(state.worker_);
        EXPECT_FALSE(state.pool_);
        run_rejected(std::move(rejected));
        EXPECT_TRUE(state.payload_valid_);
    };
    {
        reentrant_worker_post_state state;
        inline_worker_callable input(state);
        check_retired(state, state.worker_->post(std::move(input)));
    }
    payload_tracker resource;
    {
        reentrant_worker_post_state state;
        std::optional<heap_worker_callable> input(std::in_place, state, resource);
        auto rejected = state.worker_->post(*input);
        input.reset();
        check_retired(state, std::move(rejected));
        EXPECT_EQ(resource.live(), 0U);
    }
    {
        reentrant_worker_post_state state;
        move_only_function<void()> input{erased_worker_callable(state)};
        state.erase_on_destroy_ = true;
        check_retired(state, state.worker_->post(std::move(input)));
    }
    EXPECT_EQ(resource.live(), 0U);

    struct throw_on_copy final {
        explicit throw_on_copy(payload_tracker& resource_value, const std::atomic<bool>& fail) :
            bytes_(resource_value, 'c'),
            fail_(fail) {}
        throw_on_copy(const throw_on_copy& other) :
            bytes_(other.bytes_),
            fail_(other.fail_) {
            if (fail_.load(std::memory_order_relaxed)) {
                throw std::runtime_error("copy failed");
            }
        }
        throw_on_copy(throw_on_copy&&) noexcept = default;
        void operator()() const {}
        tracked_bytes bytes_;
        const std::atomic<bool>& fail_;
    };
    struct throw_on_move final {
        explicit throw_on_move(payload_tracker& resource_value, const std::atomic<bool>& fail) :
            bytes_(resource_value, 'm'),
            fail_(fail) {}
        throw_on_move(throw_on_move&& other) :
            bytes_(std::move(other.bytes_)),
            fail_(other.fail_) {
            if (fail_.load(std::memory_order_relaxed)) {
                throw std::runtime_error("move failed");
            }
        }
        void operator()() const {}
        tracked_bytes bytes_;
        const std::atomic<bool>& fail_;
    };

    asio::io_context exception_context;
    auto exception_attachment = ruvia::event_loop_attachment(exception_context, {.queue_capacity_ = 1});
    const auto exception_loop = exception_attachment.loop();
    const auto& exception_worker = exception_loop.worker();
    payload_tracker exception_resource;
    // Keep failure injection observable at runtime, including under whole-program optimization.
    std::atomic<bool> fail_construction{true};
    {
        throw_on_copy copy_input(exception_resource, fail_construction);
        throw_on_move move_input(exception_resource, fail_construction);
        EXPECT_THROW((void)exception_worker.post(copy_input), std::runtime_error);
        EXPECT_THROW((void)exception_worker.post(std::move(move_input)), std::runtime_error);
        fail_construction.store(false, std::memory_order_relaxed);
        const auto after_exception = exception_worker.post(copy_input);
        {
            const ruvia::event_loop_runner_guard runner(exception_attachment);
            exception_context.poll();
        }
        EXPECT_TRUE(exception_worker.valid());
        EXPECT_TRUE(exception_worker.accepting());
        EXPECT_EQ(after_exception.status(), post_status::accepted);
    }
    EXPECT_EQ(exception_resource.live(), 0U);

    struct worker_reentry_state final {
        std::optional<ruvia::worker_ref>* source_;
        std::optional<asio::io_context>* context_;
        ruvia::event_loop_attachment* attachment_;
        bool detach_;
        bool retired_{false};
        bool payload_valid_{false};
        payload_tracker* resource_;

        void retire() noexcept {
            if (retired_) {
                return;
            }
            retired_ = true;
            source_->reset();
            if (detach_) {
                // No root task or cleanup is outstanding, so destroying the
                // context retires and detaches the worker synchronously.
                context_->reset();
            } else {
                attachment_->request_stop();
            }
        }
    };
    struct reentrant_worker_callable final {
        explicit reentrant_worker_callable(worker_reentry_state& state_value) :
            state_(&state_value),
            payload_(*state_value.resource_, 'v') {}
        reentrant_worker_callable(const reentrant_worker_callable& other) :
            state_(other.state_),
            payload_(other.payload_) {
            state_->retire();
        }
        reentrant_worker_callable(reentrant_worker_callable&& other) noexcept :
            state_(other.state_),
            payload_(std::move(other.payload_)) {
            state_->retire();
        }
        void operator()() {
            state_->payload_valid_ = payload_.intact('v');
        }
        worker_reentry_state* state_;
        tracked_bytes payload_;
    };

    const auto exercise_reentry = [&run_rejected](bool detach, bool use_copy) {
        payload_tracker reentry_resource;
        std::optional<asio::io_context> context(std::in_place);
        auto attachment = ruvia::event_loop_attachment(*context, {.queue_capacity_ = 1});
        const auto loop = attachment.loop();
        const auto& worker_value = loop.worker();
        std::optional<worker_ref> source(worker_value);
        worker_reentry_state state_value{.source_ = &source, .context_ = &context, .attachment_ = &attachment, .detach_ = detach, .resource_ = &reentry_resource};
        std::optional<reentrant_worker_callable> input(std::in_place, state_value);
        auto rejected = use_copy ? source->post(*input) : source->post(std::move(*input));
        ASSERT_TRUE(state_value.retired_);
        EXPECT_FALSE(source);
        EXPECT_NE(worker_value.valid(), detach);
        EXPECT_FALSE(worker_value.accepting());
        run_rejected(std::move(rejected));
        input.reset();
        EXPECT_TRUE(state_value.payload_valid_);
        EXPECT_EQ(reentry_resource.live(), 0U);
    };
    exercise_reentry(false, true);
    exercise_reentry(true, false);

    struct reserved_move_state final {
        const ruvia::worker_ref* worker_;
        ruvia::event_loop_attachment* attachment_;
        payload_tracker* resource_;
        bool reservation_observed_{false};
        bool ran_{false};
    };
    struct inline_reserved_move_callable final {
        explicit inline_reserved_move_callable(reserved_move_state& state_value) :
            state_(&state_value),
            payload_(std::make_unique<char[]>(16)) {
            ++state_->resource_->allocations_;
            std::fill_n(payload_.get(), 16, 'r');
        }
        inline_reserved_move_callable(const inline_reserved_move_callable& other) :
            inline_reserved_move_callable(*other.state_) {}
        inline_reserved_move_callable(inline_reserved_move_callable&& other) noexcept :
            state_(other.state_),
            payload_(std::move(other.payload_)) {
            if (!state_->reservation_observed_) {
                state_->reservation_observed_ = state_->worker_->post([] {}) == ruvia::post_status::queue_full;
                state_->attachment_->request_stop();
            }
        }
        ~inline_reserved_move_callable() {
            if (payload_ != nullptr) {
                ++state_->resource_->deallocations_;
            }
        }
        void operator()() {
            state_->ran_ = payload_ != nullptr && payload_[0] == 'r' && payload_[15] == 'r';
        }

        reserved_move_state* state_;
        std::unique_ptr<char[]> payload_;
    };

    // Stopping inside the reserved move keeps the admitted callback. Draining
    // the context runs it; destroying the unrun context detaches the worker and
    // releases it without invoking it.
    for (const bool detach : {false, true}) {
        payload_tracker reserved_resource;
        std::optional<asio::io_context> context(std::in_place);
        auto attachment = ruvia::event_loop_attachment(*context, {.queue_capacity_ = 1});
        const auto loop = attachment.loop();
        const auto& worker_value = loop.worker();
        reserved_move_state state_value{.worker_ = &worker_value, .attachment_ = &attachment, .resource_ = &reserved_resource};
        // Copy into post's callable so its move probes admission, not argument construction.
        {
            const inline_reserved_move_callable input(state_value);
            ASSERT_EQ(worker_value.post(input).status(), post_status::accepted);
        }
        EXPECT_TRUE(state_value.reservation_observed_);
        EXPECT_EQ(reserved_resource.live(), 1U);
        if (detach) {
            context.reset();
        } else {
            context->run();
        }
        EXPECT_EQ(state_value.ran_, !detach);
        EXPECT_FALSE(worker_value.valid());
        EXPECT_EQ(reserved_resource.live(), 0U);
    }

    constexpr std::size_t repeated_posts = 64;
    payload_tracker repeated_resource;
    asio::io_context context;
    auto attachment = ruvia::event_loop_attachment(context, {.queue_capacity_ = repeated_posts + 2});
    const auto loop = attachment.loop();
    const auto& worker_value = loop.worker();
    bool accepted_payload_valid = false;
    ASSERT_TRUE(worker_value.valid());
    ASSERT_TRUE(worker_value.accepting());
    ASSERT_TRUE(worker_value.post([] {}).accepted());
    auto accepted = worker_value.post([payload = post_payload(repeated_resource), &accepted_payload_valid] {
        accepted_payload_valid = payload.bytes_.intact('x');
    });
    ASSERT_TRUE(accepted.accepted());
    for (std::size_t index = 0; index < repeated_posts; ++index) {
        auto posted = worker_value.post([payload = post_payload(repeated_resource)] {
            EXPECT_TRUE(payload.bytes_.intact('x'));
        });
        ASSERT_TRUE(posted.accepted());
    }
    // Stop drains every accepted post before the attachment retires.
    attachment.request_stop();
    attachment.run();
    EXPECT_TRUE(accepted_payload_valid);
    EXPECT_EQ(repeated_resource.live(), 0U);

    asio::io_context full_context;
    auto full_attachment = ruvia::event_loop_attachment(full_context, {.queue_capacity_ = 1});
    const auto full_loop = full_attachment.loop();
    const auto& full_worker = full_loop.worker();
    payload_tracker rejected_resource;
    bool retained_payload_valid = false;
    ASSERT_TRUE(full_worker.post([] {}).accepted());
    auto full = full_worker.post([payload = post_payload(rejected_resource), &retained_payload_valid] {
        retained_payload_valid = payload.bytes_.intact('x');
    });
    ASSERT_EQ(full.status(), post_status::queue_full);
    ASSERT_NE(full.rejected(), nullptr);
    auto retained = std::move(full).take_rejected();
    for (int attempt_value = 0; attempt_value < 3; ++attempt_value) {
        auto again = full_worker.post(std::move(retained));
        ASSERT_EQ(again.status(), post_status::queue_full);
        ASSERT_NE(again.rejected(), nullptr);
        EXPECT_NE(rejected_resource.live(), 0U);
        retained = std::move(again).take_rejected();
    }
    {
        const ruvia::event_loop_runner_guard runner(full_attachment);
        full_context.poll();
    }
    ASSERT_TRUE(full_worker.post(std::move(retained)).accepted());
    full_attachment.request_stop();
    full_attachment.run();
    EXPECT_TRUE(retained_payload_valid);
    EXPECT_EQ(rejected_resource.live(), 0U);

    asio::io_context closed_context;
    auto closed_attachment = ruvia::event_loop_attachment(closed_context, {.queue_capacity_ = 1});
    const auto closed_loop = closed_attachment.loop();
    const auto& closed_worker = closed_loop.worker();
    closed_attachment.request_stop();
    EXPECT_TRUE(closed_worker.valid());
    EXPECT_FALSE(closed_worker.accepting());
    EXPECT_EQ(closed_worker.post([] {}).status(), post_status::stopping);
    closed_attachment.run();
    EXPECT_FALSE(closed_worker.valid());
    EXPECT_FALSE(closed_worker.accepting());
    EXPECT_FALSE(closed_attachment.valid());
    worker_ref invalid;
    EXPECT_FALSE(invalid.valid());
    EXPECT_FALSE(invalid.accepting());
    EXPECT_EQ(invalid.post([] {}).status(), post_status::stopping);
    EXPECT_GT(repeated_resource.allocations_, 0U);
    EXPECT_EQ(repeated_resource.live(), 0U);
}

TEST(Ruvia, worker_post_factory_keeps_endpoint_through_owner_retirement) {
    auto context = std::make_unique<asio::io_context>();
    std::optional<ruvia::event_loop_attachment> attachment;
    attachment.emplace(ruvia::event_loop_attachment(*context, {.queue_capacity_ = 1}));
    const auto loop = attachment->loop();
    auto worker = loop.worker();
    auto payload = std::make_shared<int>(42);
    const std::weak_ptr<int> observed = payload;
    bool ran = false;
    const auto status = worker.post_factory([owned = std::move(payload), &attachment, &worker, &ran]() mutable -> ruvia::move_only_function<void()> {
        attachment.reset();
        worker = ruvia::worker_ref{};
        return [owned = std::move(owned), &ran] {
            ran = *owned == 42;
        };
    });
    // Destroying the unrun context detaches the worker, which abandons the
    // admitted callback and releases its owned inputs.
    context.reset();
    EXPECT_EQ(status, post_status::accepted);
    EXPECT_FALSE(attachment);
    EXPECT_FALSE(worker.valid());
    EXPECT_FALSE(ran);
    EXPECT_TRUE(observed.expired());
}

TEST(Ruvia, worker_post_factory_exception_releases_admission) {
    asio::io_context context;
    auto attachment = ruvia::event_loop_attachment(context, {.queue_capacity_ = 1});
    const auto loop = attachment.loop();
    const auto& worker_value = loop.worker();
    const auto expected = std::make_error_code(std::errc::argument_out_of_domain);
    try {
        (void)worker_value.post_factory([&expected]() -> move_only_function<void()> {
            throw std::system_error(expected);
        });
        ADD_FAILURE() << "post_factory swallowed the factory error";
    } catch (const std::system_error& error) {
        EXPECT_EQ(error.code(), expected);
    }
    const auto empty_task = []() -> ruvia::move_only_function<void()> {
        return {};
    };
    EXPECT_THROW((void)worker_value.post_factory(empty_task), std::invalid_argument);
    bool ran = false;
    const auto status = worker_value.post_factory([&ran]() -> ruvia::move_only_function<void()> {
        return [&ran] {
            ran = true;
        };
    });
    attachment.request_stop();
    attachment.run();
    EXPECT_EQ(status, post_status::accepted);
    EXPECT_TRUE(ran);
}

TEST(Ruvia, worker_post_factory_close_drains_admitted_callback) {
    asio::io_context context;
    auto attachment = ruvia::event_loop_attachment(context, {.queue_capacity_ = 1});
    const auto loop = attachment.loop();
    const auto& worker_value = loop.worker();
    int calls = 0;
    const auto status = worker_value.post_factory([&]() -> ruvia::move_only_function<void()> {
        attachment.request_stop();
        return [&calls] {
            ++calls;
        };
    });
    bool rejected_factory_called = false;
    const auto rejected = worker_value.post_factory([&]() -> ruvia::move_only_function<void()> {
        rejected_factory_called = true;
        return [] {};
    });
    attachment.run();
    EXPECT_EQ(status, post_status::accepted);
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(rejected, post_status::stopping);
    EXPECT_FALSE(rejected_factory_called);
}

struct cancellation_observation final {
    unsigned calls_{0};
    std::uint64_t operation_id_{0};
    bool on_worker_{false};
    bool owner_destroyed_{false};
};

struct cancellation_owner final {
    const ruvia::worker_ref& worker_;
    cancellation_observation& observed_;

    ~cancellation_owner() {
        observed_.owner_destroyed_ = true;
    }

    void cancel_operation_by_id(std::uint64_t operation_id) noexcept {
        ++observed_.calls_;
        observed_.operation_id_ = operation_id;
        observed_.on_worker_ = worker_.is_current();
    }
};

void exercise_cancellation(bool close) {
    asio::io_context context;
    auto attachment = ruvia::event_loop_attachment(context, {.queue_capacity_ = 1});
    const auto loop = attachment.loop();
    const auto& worker_value = loop.worker();
    cancellation_observation observed;
    cancellation_owner owner_value{worker_value, observed};
    auto queue = ruvia::make_worker_cancellation_target(owner_value, worker_value);
    ruvia::stop_source source;
    ruvia::stop_registration registration;
    source.token().register_callback(registration, ruvia::worker_cancellation_post(queue.get(), 7));
    unsigned normal_calls = 0;
    ASSERT_TRUE(worker_value.post([&normal_calls] {
        ++normal_calls;
    }).accepted());
    if (close) {
        attachment.request_stop();
    }
    EXPECT_EQ(worker_value.post([] {}).status(), close ? post_status::stopping : post_status::queue_full);
    source.request_stop();
    EXPECT_EQ(observed.calls_, 0U);
    // Retirement drains the queued post and the deferred cancellation first.
    attachment.request_stop();
    attachment.run();
    queue->detach(owner_value);
    EXPECT_EQ(observed.calls_, 1U);
    EXPECT_EQ(observed.operation_id_, 7U);
    EXPECT_TRUE(observed.on_worker_);
    EXPECT_EQ(normal_calls, 1U);
}

TEST(Ruvia, worker_cancellation_with_full_queue) {
    exercise_cancellation(false);
}

TEST(Ruvia, worker_cancellation_with_closed_queue) {
    exercise_cancellation(true);
}

TEST(Ruvia, worker_queued_cancellation_after_owner_retirement) {
    asio::io_context context;
    auto attachment = ruvia::event_loop_attachment(context, {.queue_capacity_ = 1});
    const auto loop = attachment.loop();
    const auto& worker_value = loop.worker();
    cancellation_observation observed;
    auto owner_value = std::make_unique<cancellation_owner>(worker_value, observed);
    auto queue = ruvia::make_worker_cancellation_target(*owner_value, worker_value);
    std::weak_ptr weak_queue(queue);
    ruvia::stop_source source;
    ruvia::stop_registration registration;
    source.token().register_callback(registration, ruvia::worker_cancellation_post(queue.get(), 9));
    source.request_stop();
    registration.reset();
    queue->detach(*owner_value);
    owner_value.reset();
    queue.reset();
    EXPECT_FALSE(weak_queue.expired());
    attachment.request_stop();
    attachment.run();
    EXPECT_TRUE(observed.owner_destroyed_);
    EXPECT_EQ(observed.calls_, 0U);
    EXPECT_TRUE(weak_queue.expired());
}

TEST(Ruvia, worker_cancellation_after_endpoint_detach) {
    asio::io_context context;
    auto attachment = ruvia::event_loop_attachment(context, {.queue_capacity_ = 1});
    const auto loop = attachment.loop();
    const auto& worker_value = loop.worker();
    cancellation_observation observed;
    auto owner_value = std::make_unique<cancellation_owner>(worker_value, observed);
    auto queue = ruvia::make_worker_cancellation_target(*owner_value, worker_value);
    ruvia::stop_source source;
    ruvia::stop_registration registration;
    source.token().register_callback(registration, ruvia::worker_cancellation_post(queue.get(), 11));
    queue->detach(*owner_value);
    owner_value.reset();
    // Retiring the attachment detaches the endpoint before the stop request.
    attachment.request_stop();
    attachment.run();
    ASSERT_FALSE(worker_value.valid());
    source.request_stop();
    context.restart();
    EXPECT_TRUE(observed.owner_destroyed_);
    EXPECT_EQ(observed.calls_, 0U);
    EXPECT_EQ(context.run(), 0U);
}

TEST(Ruvia, worker_attachment_escaped_ref_detaches_on_retirement) {
    asio::io_context context;
    worker_ref escaped_worker;
    {
        auto attachment = ruvia::event_loop_attachment(context, {.queue_capacity_ = 8});
        const auto loop = attachment.loop();
        EXPECT_EQ(&asio_context(loop), &context);
        escaped_worker = loop.worker();
        ASSERT_TRUE(escaped_worker.valid());
    }
    asio::post(context, [] {});
    context.run();
    EXPECT_FALSE(escaped_worker.valid());
}

TEST(Ruvia, worker_post_borrow_and_rejected_callable_ownership) {
    constexpr std::size_t repeated_posts = 64;
    payload_tracker resource;
    bool invalid_payload_valid = false;
    std::size_t repeated_valid = 0;
    std::promise<void> repeated_completed;
    auto repeated_completion = repeated_completed.get_future();
    ruvia::worker_pool accepting({.loop_count_ = 1, .queue_capacity_ = repeated_posts + 1});
    const auto loop = accepting.loop(0);

    const ruvia::event_loop_ref empty_loop;
    auto invalid = empty_loop.worker().post([payload = post_payload(resource), &invalid_payload_valid] {
        invalid_payload_valid = payload.bytes_.intact('x');
    });
    ASSERT_EQ(invalid.status(), post_status::stopping);
    ASSERT_NE(invalid.rejected(), nullptr);
    EXPECT_NE(resource.live(), 0U);
    auto invalid_task = std::move(invalid).take_rejected();
    EXPECT_NE(resource.live(), 0U);
    ASSERT_TRUE(loop.worker().post(std::move(invalid_task)).accepted());

    for (std::size_t i = 0; i < repeated_posts; ++i) {
        ASSERT_TRUE(loop.worker().post([payload = post_payload(resource), &repeated_valid, &repeated_completed] {
            EXPECT_TRUE(payload.bytes_.intact('x'));
            if (++repeated_valid == repeated_posts) {
                repeated_completed.set_value();
            }
        }).accepted());
    }
    accepting.start();
    repeated_completion.wait();
    accepting.join();
    EXPECT_TRUE(invalid_payload_valid);
    EXPECT_EQ(repeated_valid, repeated_posts);
    EXPECT_EQ(resource.live(), 0U);

    event_loop_ref closed;
    {
        worker_pool stopped({.loop_count_ = 1, .queue_capacity_ = 1});
        closed = stopped.loop(0);
        stopped.join();
    }
    bool closed_payload_valid = false;
    auto rejected = closed.worker().post([payload = post_payload(resource), &closed_payload_valid] {
        closed_payload_valid = payload.bytes_.intact('x');
    });
    ASSERT_EQ(rejected.status(), post_status::stopping);
    ASSERT_NE(rejected.rejected(), nullptr);
    EXPECT_NE(resource.live(), 0U);
    auto retry = std::move(rejected).take_rejected();
    EXPECT_NE(resource.live(), 0U);
    std::promise<void> recovered;
    auto recovered_future = recovered.get_future();
    ruvia::worker_pool recovery({.loop_count_ = 1, .queue_capacity_ = 1});
    const auto recovery_loop = recovery.loop(0);
    auto recovered_post = recovery_loop.worker().post([task = std::move(retry), &recovered]() mutable {
        task();
        recovered.set_value();
    });
    ASSERT_TRUE(recovered_post.accepted());
    recovery.start();
    recovered_future.wait();
    recovery.request_stop();
    recovery.join();
    EXPECT_TRUE(closed_payload_valid);
    EXPECT_EQ(resource.live(), 0U);
}

TEST(Ruvia, worker_post_protects_reentrant_inline_move) {
    reentrant_post_state state;
    std::optional<inline_reentrant_post_callable> input(std::in_place, state);
    auto rejected = state.loop_.worker().post(std::move(*input));
    ASSERT_EQ(rejected.status(), post_status::stopping);
    ASSERT_NE(rejected.rejected(), nullptr);
    EXPECT_FALSE(state.pool_);
    EXPECT_FALSE(state.loop_.worker().valid());
    auto retry = std::move(rejected).take_rejected();
    input.reset();
    state.retry(std::move(retry));
}

TEST(Ruvia, worker_post_protects_reentrant_heap_copy) {
    payload_tracker resource;
    reentrant_post_state state;
    std::optional<heap_reentrant_post_callable> input(std::in_place, state, resource);
    const auto callable_storage = resource.live();
    ASSERT_NE(callable_storage, 0U);
    auto rejected = state.loop_.worker().post(*input);
    ASSERT_EQ(rejected.status(), post_status::stopping);
    ASSERT_NE(rejected.rejected(), nullptr);
    EXPECT_FALSE(state.pool_);
    EXPECT_FALSE(state.loop_.worker().valid());
    input.reset();
    EXPECT_EQ(resource.live(), callable_storage);
    auto retry = std::move(rejected).take_rejected();
    EXPECT_EQ(resource.live(), callable_storage);
    state.retry(std::move(retry));
    EXPECT_EQ(resource.live(), 0U);
}

TEST(Ruvia, worker_post_outcome_invariants_and_empty_callbacks) {
    ruvia::worker_pool loops({.loop_count_ = 1, .queue_capacity_ = 1});
    const auto loop = loops.loop(0);
    // Results come only from real deliveries: an accepted one has nothing to return.
    auto accepted = loop.worker().post([] {});
    EXPECT_THROW((void)std::move(accepted).take_rejected(), std::logic_error);
    EXPECT_TRUE(accepted.accepted());
    auto full = loop.worker().post([] {});
    ASSERT_EQ(full.status(), post_status::queue_full);
    ASSERT_NE(full.rejected(), nullptr);
    EXPECT_TRUE(std::move(full).take_rejected());
    EXPECT_EQ(full.rejected(), nullptr);

    using null_callback_type = void (*)();
    EXPECT_THROW((void)loop.worker().post(static_cast<null_callback_type>(nullptr)), std::invalid_argument);
    EXPECT_THROW((void)loop.on_stop(move_only_function<task<void>()>{}), std::invalid_argument);
    loops.join();
}

ruvia::task<void> wait_for_signal(ruvia::worker_signal& signal, bool& resumed, std::size_t& remaining, ruvia::event_loop_attachment& attachment) {
    {
        auto discarded_cold_wait = signal.wait();
        static_cast<void>(discarded_cold_wait);
    }
    co_await signal.wait();
    resumed = true;
    if (--remaining == 0) {
        attachment.request_stop();
    }
}

TEST(Ruvia, worker_signal_is_worker_affine) {
    worker_ref invalid_worker;
    EXPECT_THROW((void)worker_signal(invalid_worker), std::invalid_argument);

    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context);
    const auto loop = attachment.loop();
    const auto& worker_ref_value = loop.worker();
    ruvia::worker_signal first_signal(worker_ref_value);
    ruvia::worker_signal second_signal(worker_ref_value);
    EXPECT_EQ(&first_signal.worker(), &worker_ref_value);
    EXPECT_THROW((void)first_signal.wait(), std::logic_error);
    // A wrong-thread notify must not leave a pending wake.
    EXPECT_THROW(first_signal.notify(), std::logic_error);
    bool first_resumed = false;
    bool second_resumed = false;
    std::size_t remaining = 2;
    asio::co_spawn(io_context, ruvia::as_awaitable(wait_for_signal(first_signal, first_resumed, remaining, attachment)), asio::detached);
    asio::co_spawn(io_context, ruvia::as_awaitable(wait_for_signal(second_signal, second_resumed, remaining, attachment)), asio::detached);
    asio::post(io_context, [&] {
        first_signal.notify();
        second_signal.notify();
    });
    attachment.run();
    EXPECT_TRUE(first_resumed);
    EXPECT_TRUE(second_resumed);
}

ruvia::task<void> wait_signal_once(ruvia::worker_signal& signal, bool& resumed) {
    co_await signal.wait();
    resumed = true;
}

ruvia::task<void> exercise_signal_pending_latch(ruvia::worker_signal& signal, ruvia::event_loop_attachment& attachment, bool& success) {
    signal.notify();
    signal.notify();
    {
        auto cold_wait = signal.wait();
        static_cast<void>(cold_wait);
    }
    auto completed_wait = signal.wait();
    co_await completed_wait;
    bool repeated_wait_rejected = false;
    try {
        co_await completed_wait;
    } catch (const std::logic_error&) {
        repeated_wait_rejected = true;
    }

    bool resumed = false;
    ruvia::task_group scope(signal.worker());
    scope.spawn(wait_signal_once(signal, resumed));
    const bool second_wait_suspended = !resumed;
    signal.notify();
    signal.notify();
    co_await scope.join();
    co_await signal.wait();
    success = second_wait_suspended && resumed && repeated_wait_rejected;
    attachment.request_stop();
}

TEST(Ruvia, worker_signal_pending_latch_survives_discard_and_wake) {
    asio::io_context context;
    auto attachment = ruvia::event_loop_attachment(context);
    const auto loop = attachment.loop();
    const auto& worker_value = loop.worker();
    ruvia::worker_signal signal(worker_value);
    bool success = false;
    asio::co_spawn(context, ruvia::as_awaitable(exercise_signal_pending_latch(signal, attachment, success)), asio::detached);
    attachment.run();
    EXPECT_TRUE(success);
}

ruvia::task<void> release_signal_after_wait(const ruvia::worker_ref& worker, ruvia::event_loop_attachment& attachment, bool& success) {
    for (const bool deferred : {false, true}) {
        auto signal = std::make_unique<ruvia::worker_signal>(worker);
        auto wait = signal->wait();
        if (deferred) {
            auto loop = attachment.loop();
            asio::post(ruvia::asio_context(loop), [&signal] {
                signal->notify();
            });
        } else {
            signal->notify();
        }
        co_await wait;
        signal.reset();
    }
    success = true;
    attachment.request_stop();
}

TEST(Ruvia, worker_completed_signal_wait_releases_owner) {
    asio::io_context context;
    auto attachment = ruvia::event_loop_attachment(context);
    const auto loop = attachment.loop();
    const auto& worker = loop.worker();
    bool success = false;
    asio::co_spawn(context, ruvia::as_awaitable(release_signal_after_wait(worker, attachment, success)), asio::detached);
    attachment.run();
    EXPECT_TRUE(success);
}

TEST(Ruvia, worker_signal_has_no_waiter_limit) {
    constexpr std::size_t waiter_count = 16;
    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context);
    const auto loop = attachment.loop();
    const auto& worker_ref_value = loop.worker();
    ruvia::worker_signal signal(worker_ref_value);
    std::array<bool, waiter_count> resumed{};
    std::size_t remaining = waiter_count;
    for (std::size_t index = 0; index < resumed.size(); ++index) {
        asio::co_spawn(io_context, ruvia::as_awaitable(wait_for_signal(signal, resumed[index], remaining, attachment)), asio::detached);
    }

    asio::post(io_context, [&] {
        signal.notify();
    });
    attachment.run();
    EXPECT_TRUE(std::ranges::all_of(resumed, std::identity{}));
}

ruvia::task<void> start_cold_signal_wait(ruvia::worker_signal::wait_operation cold_wait, bool& rejected) {
    try {
        co_await std::move(cold_wait);
    } catch (const std::logic_error&) {
        rejected = true;
    }
}

TEST(Ruvia, worker_signal_rechecks_cold_wait_affinity) {
    asio::io_context owner_context;
    asio::io_context other_context;
    auto owner_attachment = ruvia::event_loop_attachment(owner_context);
    auto other_attachment = ruvia::event_loop_attachment(other_context);
    const auto owner_loop = owner_attachment.loop();
    const auto& owner_worker = owner_loop.worker();
    ruvia::worker_signal signal(owner_worker);
    std::optional<ruvia::worker_signal::wait_operation> cold_wait;

    asio::post(owner_context, [&] {
        cold_wait.emplace(signal.wait());
        owner_attachment.request_stop();
    });
    owner_attachment.run();
    ASSERT_TRUE(cold_wait);

    bool rejected = false;
    asio::co_spawn(other_context, ruvia::as_awaitable(start_cold_signal_wait(std::move(*cold_wait), rejected)), asio::detached);
    asio::post(other_context, [&] {
        other_attachment.request_stop();
    });
    other_attachment.run();
    cold_wait.reset();
    EXPECT_TRUE(rejected);
}

TEST(Ruvia, worker_dispatch_and_affinity) {
    ruvia::worker_pool loops({.loop_count_ = 2, .queue_capacity_ = 4});
    const auto first = loops.loop(0);
    const auto second = loops.loop(1);
    ASSERT_TRUE(first.worker().valid());
    EXPECT_NE(first.worker().id(), 0U);
    EXPECT_NE(first.worker().id(), second.worker().id());
    EXPECT_FALSE(first.worker().is_current());
    constexpr std::string_view key = "device-42";
    const auto key_loop_first = loops.loop_for(key);
    const auto key_loop_second = loops.loop_for(key);
    EXPECT_EQ(key_loop_first.worker().id(), key_loop_second.worker().id());
    EXPECT_EQ(&asio_context(first), &asio_executor(first).context());
    asio::ip::tcp::socket tcp(ruvia::asio_executor(first));
    asio::ip::udp::socket udp(ruvia::asio_executor(first));
    EXPECT_EQ(&tcp.get_executor().context(), &asio_context(first));
    EXPECT_EQ(&udp.get_executor().context(), &asio_context(first));

    std::promise<bool> completed;
    auto result_value = completed.get_future();
    bool stopped_on_owner = false;
    const auto registration = watch_stop_owner(first, stopped_on_owner);
    auto move_only = std::make_unique<int>(42);
    ASSERT_TRUE(first.worker().post([loop = first, value = std::move(move_only), completed = std::move(completed)]() mutable {
        completed.set_value(loop.worker().is_current() && *value == 42);
    }).accepted());

    loops.start();
    const bool success = result_value.get();
    loops.request_stop();
    loops.join();
    EXPECT_TRUE(success);
    EXPECT_FALSE(registration.registered());
    EXPECT_TRUE(stopped_on_owner);
    EXPECT_EQ(first.worker().post([] {}).status(), post_status::stopping);
}

TEST(Ruvia, worker_bounded_queue) {
    std::atomic<int> calls{0};
    std::promise<void> completed;
    auto result_value = completed.get_future();
    std::promise<void> retried;
    auto retried_result = retried.get_future();
    worker_pool loops({.loop_count_ = 1, .queue_capacity_ = 2});
    const auto loop = loops.loop(0);
    const auto& worker_value = loop.worker();

    ASSERT_TRUE(worker_value.post([&calls] {
        ++calls;
    }).accepted());
    ASSERT_TRUE(worker_value.post([&calls, &completed] {
        ++calls;
        completed.set_value();
    }).accepted());
    auto rejected = worker_value.post([value = std::make_unique<int>(9), &calls, &retried] {
        calls.fetch_add(*value);
        retried.set_value();
    });
    ASSERT_EQ(rejected.status(), post_status::queue_full);
    ASSERT_NE(rejected.rejected(), nullptr);

    loops.start();
    result_value.get();
    ASSERT_TRUE(worker_value.post(std::move(rejected).take_rejected()).accepted());
    retried_result.get();
    loops.request_stop();
    loops.join();
    bool recovered_after_stop = false;
    auto stopped = worker_value.post([&recovered_after_stop] {
        recovered_after_stop = true;
    });
    ASSERT_EQ(stopped.status(), post_status::stopping);
    ASSERT_NE(stopped.rejected(), nullptr);
    std::move(stopped).take_rejected()();
    EXPECT_EQ(calls.load(), 11);
    EXPECT_TRUE(recovered_after_stop);
}

TEST(Ruvia, worker_external_event_loop_attachment) {
    asio::io_context io_context;
    {
        auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 4});
        const auto loop = attachment.loop();
        ASSERT_TRUE(attachment.valid());
        ASSERT_TRUE(loop.worker().valid());
        EXPECT_EQ(&asio_context(loop), &io_context);

        asio::ip::tcp::socket tcp(ruvia::asio_executor(loop));
        asio::ip::udp::socket udp(ruvia::asio_executor(loop));
        EXPECT_EQ(&tcp.get_executor().context(), &io_context);
        EXPECT_EQ(&udp.get_executor().context(), &io_context);
        EXPECT_THROW((void)event_loop_attachment(io_context), std::invalid_argument);

        std::promise<bool> completed;
        auto result_value = completed.get_future();
        bool stopped_on_owner = false;
        const auto registration = watch_stop_owner(loop, stopped_on_owner);
        ASSERT_TRUE(loop.worker().post([loop, completed = std::move(completed)]() mutable {
            completed.set_value(loop.worker().is_current());
        }).accepted());

        std::jthread external_thread([&attachment] {
            attachment.run();
        });
        result_value.wait();
        attachment.request_stop();
        external_thread.join();
        EXPECT_TRUE(result_value.get());
        EXPECT_FALSE(registration.registered());
        EXPECT_TRUE(stopped_on_owner);
        EXPECT_FALSE(loop.worker().valid());
        EXPECT_EQ(loop.worker().post([] {}).status(), post_status::stopping);
    }

    io_context.restart();
    {
        auto attachment = ruvia::event_loop_attachment(io_context);
        attachment.request_stop();
        attachment.run();
    }

    io_context.restart();
    EXPECT_THROW((void)event_loop_attachment(io_context, {.queue_capacity_ = 0}), std::invalid_argument);
}

TEST(Ruvia, worker_pool_reported_failure_stops_every_loop_and_join_rethrows) {
    ruvia::worker_pool loops({.loop_count_ = 2, .queue_capacity_ = 4});
    const auto first = loops.loop(0);
    const auto second = loops.loop(1);
    std::atomic_bool first_cleanup_finished{false};
    std::atomic_bool second_cleanup_finished{false};
    auto first_cleanup = first.on_stop([&] {
        return finish_shutdown_cleanup(first.worker(), first_cleanup_finished);
    });
    auto second_cleanup = second.on_stop([&] {
        return finish_shutdown_cleanup(second.worker(), second_cleanup_finished);
    });
    std::promise<void> reported;
    auto reported_result = reported.get_future();
    ASSERT_TRUE(first.worker().post([first, &reported] {
        first.report_failure(std::make_exception_ptr(std::runtime_error("reported runtime failure")));
        reported.set_value();
    }).accepted());
    loops.start();
    const auto reported_status = reported_result.wait_for(std::chrono::seconds(5));
    EXPECT_EQ(reported_status, std::future_status::ready);
    EXPECT_FALSE(first.worker().accepting());
    EXPECT_FALSE(second.worker().accepting());
    expect_pool_failure(loops, "reported runtime failure");
    EXPECT_FALSE(first_cleanup.registered());
    EXPECT_FALSE(second_cleanup.registered());
    EXPECT_TRUE(first_cleanup_finished.load(std::memory_order_acquire));
    EXPECT_TRUE(second_cleanup_finished.load(std::memory_order_acquire));
}

struct failure_report_gate final {
    std::mutex mutex_;
    std::condition_variable changed_;
    bool entered_{false};
    bool released_{false};
    std::atomic_size_t calls_{0};
};

class gated_failure final : public std::exception {
public:
    explicit gated_failure(failure_report_gate& gate_value) noexcept :
        gate_(gate_value) {}

    const char* what() const noexcept override {
        gate_.calls_.fetch_add(1, std::memory_order_relaxed);
        std::unique_lock lock(gate_.mutex_);
        gate_.entered_ = true;
        gate_.changed_.notify_all();
        gate_.changed_.wait(lock, [this] {
            return gate_.released_;
        });
        return "gated first pool failure";
    }

private:
    failure_report_gate& gate_;
};

class counted_failure final : public std::exception {
public:
    explicit counted_failure(std::shared_ptr<std::atomic_size_t> calls) noexcept :
        calls_(std::move(calls)) {}

    const char* what() const noexcept override {
        calls_->fetch_add(1, std::memory_order_relaxed);
        return "handed-off pool failure";
    }

private:
    std::shared_ptr<std::atomic_size_t> calls_;
};

ruvia::task<void> report_pool_root_failure(ruvia::event_loop_ref loop, failure_report_gate& gate_value) {
    loop.report_failure(std::make_exception_ptr(gated_failure(gate_value)));
    co_return;
}

TEST(Ruvia, worker_pool_failure_handoff_during_destructor_report) {
    failure_report_gate gate;
    auto second_failure_calls = std::make_shared<std::atomic_size_t>(0);
    const auto second_failure = std::make_exception_ptr(counted_failure(second_failure_calls));
    auto pool = std::make_unique<ruvia::worker_pool>(ruvia::worker_pool_options{.loop_count_ = 1, .queue_capacity_ = 1});
    const auto loop = pool->loop(0);
    auto root = loop.submit(report_pool_root_failure(loop, gate)).take_value();
    pool->start();
    root.wait();
    std::move(root).take_value();

    std::thread destroyer([&] {
        pool.reset();
    });
    bool first_report_entered = false;
    {
        std::unique_lock lock(gate.mutex_);
        first_report_entered = gate.changed_.wait_for(lock, std::chrono::seconds(5), [&] {
            return gate.entered_;
        });
    }
    if (first_report_entered) {
        std::thread reporter([&] {
            loop.report_failure(second_failure);
        });
        reporter.join();
    }
    {
        const std::lock_guard lock(gate.mutex_);
        gate.released_ = true;
    }
    gate.changed_.notify_all();
    destroyer.join();

    EXPECT_TRUE(first_report_entered);
    EXPECT_FALSE(pool);
    EXPECT_EQ(gate.calls_.load(std::memory_order_relaxed), 1U);
    EXPECT_EQ(second_failure_calls->load(std::memory_order_relaxed), 1U);
}

TEST(Ruvia, worker_pool_reports_distinct_failure_from_another_loop) {
    auto second_failure_calls = std::make_shared<std::atomic_size_t>(0);
    const auto second_failure = std::make_exception_ptr(counted_failure(second_failure_calls));
    ruvia::worker_pool loops({.loop_count_ = 2, .queue_capacity_ = 1});
    loops.loop(0).report_failure(std::make_exception_ptr(std::runtime_error("first loop failure")));
    loops.loop(1).report_failure(second_failure);
    expect_pool_failure(loops, "first loop failure");
    EXPECT_EQ(second_failure_calls->load(std::memory_order_relaxed), 1U);
}

TEST(Ruvia, worker_run_reports_failure_after_delivered_one) {
    auto second_failure_calls = std::make_shared<std::atomic_size_t>(0);
    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context);
    asio::post(io_context, [] {
        throw std::runtime_error("first handler failed");
    });
    asio::post(io_context, [second_failure_calls] {
        throw counted_failure(second_failure_calls);
    });
    try {
        attachment.run();
        FAIL() << "expected the first handler failure";
    } catch (const std::runtime_error& error) {
        EXPECT_STREQ(error.what(), "first handler failed");
    }
    EXPECT_EQ(second_failure_calls->load(std::memory_order_relaxed), 1U);
}

TEST(Ruvia, worker_pool_failure_report_works_after_queue_closure) {
    ruvia::worker_pool loops({.loop_count_ = 1, .queue_capacity_ = 1});
    const auto loop = loops.loop(0);
    std::atomic_bool queued_work_ran{false};
    ASSERT_TRUE(loop.worker().post([&] {
        queued_work_ran.store(true, std::memory_order_release);
    }).accepted());
    loops.request_stop();
    loop.report_failure(std::make_exception_ptr(std::runtime_error("late runtime failure")));
    expect_pool_failure(loops, "late runtime failure");
    EXPECT_TRUE(queued_work_ran.load(std::memory_order_acquire));
    EXPECT_FALSE(loop.worker().valid());
}

TEST(Ruvia, worker_attachment_report_failure_preserves_native_run_ownership) {
    const auto run = [](bool wrapped_run, bool receive_failure) {
        asio::io_context io_context;
        const auto expected = std::make_exception_ptr(std::runtime_error("attached report"));
        std::exception_ptr received;
        int reports = 0;
        ruvia::event_loop_attachment_options options;
        if (receive_failure) {
            options.failure_ = [&](std::exception_ptr failure) noexcept {
                received = std::move(failure);
                ++reports;
            };
        }
        auto attachment = ruvia::event_loop_attachment(io_context, std::move(options));
        const auto loop = attachment.loop();
        std::atomic_bool cleanup_finished{false};
        bool report_returned = false;
        auto cleanup = loop.on_stop([&] {
            EXPECT_TRUE(report_returned) << "stop cleanup factory reentered report_failure()";
            return finish_shutdown_cleanup(loop.worker(), cleanup_finished);
        });
        bool unrelated_work_ran = false;
        asio::post(io_context, [&] {
            loop.report_failure(expected);
            report_returned = true;
            asio::post(io_context, [&] {
                unrelated_work_ran = true;
            });
        });
        if (wrapped_run) {
            attachment.run();
        } else {
            const event_loop_runner_guard runner(attachment);
            io_context.run();
        }
        EXPECT_FALSE(cleanup.registered());
        EXPECT_TRUE(report_returned);
        EXPECT_TRUE(unrelated_work_ran);
        EXPECT_TRUE(cleanup_finished.load(std::memory_order_acquire));
        EXPECT_FALSE(loop.worker().valid());
        EXPECT_EQ(reports, receive_failure ? 1 : 0);
        EXPECT_EQ(received, receive_failure ? expected : nullptr);
    };
    for (const bool receive_failure : {false, true}) {
        run(true, receive_failure);
        run(false, receive_failure);
    }
}

void exercise_abandoned_root_failure(bool wrapped_run) {
    asio::io_context io_context;
    int root_reports = 0;
    int stop_reports = 0;
    bool reports_on_runner = true;
    const auto caller_thread = std::this_thread::get_id();
    auto attachment = ruvia::event_loop_attachment(io_context,
        {
            .failure_ = [&](std::exception_ptr failure) noexcept {
        reports_on_runner = reports_on_runner && std::this_thread::get_id() == caller_thread;
        try {
            std::rethrow_exception(failure);
        } catch (const std::runtime_error& error) {
            if (std::string_view(error.what()) == "abandoned attachment root failed") {
                ++root_reports;
            } else if (std::string_view(error.what()) == "attachment stop failed") {
                ++stop_reports;
            }
        }
    },
        });
    const auto loop = attachment.loop();
    std::atomic_bool cleanup_finished{false};
    auto cleanup = loop.on_stop([&]() -> ruvia::task<void> {
        co_await finish_shutdown_cleanup(loop.worker(), cleanup_finished);
        throw std::runtime_error("attachment stop failed");
    });
    std::atomic_bool unrelated_work_ran{false};
    asio::post(io_context, [&] {
        unrelated_work_ran.store(true, std::memory_order_release);
    });
    {
        auto root = loop.submit(failed_abandoned_attachment_root()).take_value();
    }

    if (wrapped_run) {
        attachment.run();
    } else {
        const ruvia::event_loop_runner_guard runner(attachment);
        io_context.run();
    }

    EXPECT_THROW((void)asio_context(loop), std::logic_error);
    EXPECT_TRUE(unrelated_work_ran.load(std::memory_order_acquire));
    EXPECT_FALSE(attachment.valid());
    EXPECT_FALSE(loop.worker().valid());
    EXPECT_EQ(root_reports, 1);
    EXPECT_EQ(stop_reports, 1);
    EXPECT_TRUE(reports_on_runner);
    EXPECT_FALSE(cleanup.registered());
    EXPECT_TRUE(cleanup_finished.load(std::memory_order_acquire));
}

TEST(Ruvia, worker_abandoned_attachment_failure_retires_native_run) {
    exercise_abandoned_root_failure(false);
}

TEST(Ruvia, worker_abandoned_attachment_failure_retires_attachment_run) {
    exercise_abandoned_root_failure(true);
}

TEST(Ruvia, worker_attachment_run_failure_retires_through_async_cleanup) {
    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context);
    const auto loop = attachment.loop();
    bool cleanup_ran = false;
    auto cleanup = loop.on_stop([&]() -> ruvia::task<void> {
        cleanup_ran = true;
        co_return;
    });
    asio::post(io_context, [] {
        throw std::runtime_error("attached handler failed");
    });
    try {
        attachment.run();
        FAIL() << "expected the attached handler failure";
    } catch (const std::runtime_error& error) {
        EXPECT_STREQ(error.what(), "attached handler failed");
    }
    EXPECT_FALSE(cleanup.registered());
    EXPECT_TRUE(cleanup_ran);
    EXPECT_FALSE(loop.worker().valid());
}

TEST(Ruvia, worker_external_attachment_retains_state_until_cleanup) {
    asio::io_context io_context;
    std::barrier gate(2);
    bool stop_callback_ran = false;
    event_loop_stop_registration stop_registration;
    std::jthread external_thread;

    {
        auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 4});
        stop_registration = attachment.loop().on_stop([&stop_callback_ran]() -> task<void> {
            stop_callback_ran = true;
            co_return;
        });
        asio::post(io_context, [&gate] {
            gate.arrive_and_wait();
            gate.arrive_and_wait();
        });
        external_thread = std::jthread([&io_context] {
            io_context.run();
        });
        gate.arrive_and_wait();
    }
    // The attachment is gone, but its owner cannot drain cleanup yet.
    EXPECT_THROW((void)event_loop_attachment(io_context), std::invalid_argument);
    gate.arrive_and_wait();
    external_thread.join();
    stop_registration.reset();
    EXPECT_TRUE(stop_callback_ran);

    io_context.restart();
    event_loop_attachment replacement(io_context);
    replacement.request_stop();
    replacement.run();
    EXPECT_FALSE(replacement.valid());
}

TEST(Ruvia, worker_external_attachment_handles_context_destruction) {
    auto io_context = std::make_unique<asio::io_context>();
    {
        // Register the timer service before Ruvia's external-context service;
        // shutdown must remain safe regardless of Asio service registration
        // order.
        asio::steady_timer timer(*io_context);
    }
    auto attachment = ruvia::event_loop_attachment(*io_context);
    const auto loop = attachment.loop();
    std::optional<ruvia::worker_timer_status> timer_outcome;
    ruvia::worker_timer_registration registration;
    bool scheduled = false;
    asio::post(*io_context, [&loop, &registration, &timer_outcome, &scheduled] {
        scheduled = registration.schedule(loop.worker(), std::chrono::steady_clock::now() + std::chrono::hours(1), [&timer_outcome](ruvia::worker_timer_status status) noexcept {
            timer_outcome = status;
        });
    });
    {
        const ruvia::event_loop_runner_guard runner(attachment);
        io_context->poll_one();
    }
    io_context.reset();

    EXPECT_TRUE(scheduled);
    EXPECT_EQ(timer_outcome, worker_timer_status::cancelled);
    EXPECT_THROW((void)asio_context(loop), std::logic_error);
    EXPECT_THROW((void)asio_executor(loop), std::logic_error);
    EXPECT_EQ(loop.worker().post([] {}).status(), post_status::stopping);
    attachment.request_stop();
    EXPECT_FALSE(attachment.valid());
    EXPECT_FALSE(loop.worker().valid());
}

TEST(Ruvia, worker_stopped_attachment_queued_post_handles_context_destruction) {
    auto marker = std::make_shared<int>(0);
    const std::weak_ptr<int> observed = marker;
    {
        asio::io_context io_context;
        auto attachment = ruvia::event_loop_attachment(io_context);
        // A plain post holds no retirement lease, so stop() parks its idle
        // finalization behind it; destroying the unrun context abandons both.
        const auto post_loop = attachment.loop();
        ASSERT_TRUE(post_loop.worker().post([marker = std::move(marker)] {}).accepted());
        attachment.request_stop();
    }
    EXPECT_TRUE(observed.expired());
}

}  // namespace ruvia::test::runtime_worker_tests
