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

#include "ruvia/asio_bridge.h"
#include "ruvia/client_lifecycle.h"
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

struct payload_tracker final {
    [[nodiscard]] std::size_t live() const noexcept {
        return allocations_ - deallocations_;
    }

    std::size_t allocations_{};
    std::size_t deallocations_{};
};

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

struct queue_destructor_state final {
    const ruvia::worker_ref& worker_;
    ruvia::event_loop_attachment& attachment_;
    bool ran_{false};
    bool delivered_{false};
};

class queue_destructor_callback final {
public:
    explicit queue_destructor_callback(queue_destructor_state& state_value) noexcept :
        state_(&state_value) {}
    queue_destructor_callback(const queue_destructor_callback&) = delete;
    queue_destructor_callback(queue_destructor_callback&& other) noexcept :
        state_(std::exchange(other.state_, nullptr)) {
        if (state_->ran_) {
            state_->attachment_.request_stop();
        }
    }

    ~queue_destructor_callback() {
        if (state_ != nullptr && state_->ran_) {
            static_cast<void>(state_->worker_.post([state = state_] {
                state->delivered_ = true;
            }));
            state_->attachment_.request_stop();
        }
    }

    void operator()() const {
        state_->ran_ = true;
    }

private:
    queue_destructor_state* state_;
};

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

// The caller retains the loop and observes the result only after the owner joins.
event_loop_stop_registration watch_stop_owner(const event_loop_ref& loop, bool& on_owner) {
    return loop.on_stop([&loop, &on_owner]() -> task<void> {
        on_owner = loop.worker().is_current();
        co_return;
    });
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

ruvia::task<void> finish_shutdown_cleanup(ruvia::worker_ref worker_value, std::atomic_bool& finished) {
    static_cast<void>(co_await ruvia::sleep_for(worker_value, std::chrono::milliseconds(1)));
    finished.store(true, std::memory_order_release);
    co_return;
}

void expect_pool_failure(worker_pool& loops, std::string_view message) {
    try {
        loops.join();
        ADD_FAILURE() << "join did not report: " << message;
    } catch (const std::runtime_error& error) {
        EXPECT_EQ(std::string_view(error.what()), message);
    }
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

ruvia::task<void> failed_abandoned_attachment_root() {
    throw std::runtime_error("abandoned attachment root failed");
    co_return;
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

TEST(Ruvia, worker_failure_propagation) {
    ruvia::worker_pool loops({.loop_count_ = 1, .queue_capacity_ = 1});
    const auto loop = loops.loop(0);
    bool stopped_on_owner = false;
    const auto registration = watch_stop_owner(loop, stopped_on_owner);
    ASSERT_TRUE(loop.worker().post([] {
        throw std::runtime_error("posted task failed");
    }).accepted());
    loops.start();
    expect_pool_failure(loops, "posted task failed");
    EXPECT_FALSE(registration.registered());
    EXPECT_TRUE(stopped_on_owner);
}

TEST(Ruvia, worker_join_before_start_drains_on_owners) {
    std::array<unsigned, 2> task_calls{};
    std::array<unsigned, 2> stop_calls{};
    worker_pool loops({.loop_count_ = task_calls.size(), .queue_capacity_ = 1});
    std::array<event_loop_stop_registration, 2> stops;
    for (std::size_t i = 0; i < stops.size(); ++i) {
        const auto loop = loops.loop(i);
        stops[i] = loop.on_stop([loop, i, &stop_calls]() -> task<void> {
            EXPECT_TRUE(loop.worker().is_current());
            ++stop_calls[i];
            co_return;
        });
        ASSERT_TRUE(loop.worker().post([loop, i, &task_calls] {
            EXPECT_TRUE(loop.worker().is_current());
            ++task_calls[i];
        }).accepted());
    }

    loops.join();
    for (std::size_t i = 0; i < stops.size(); ++i) {
        const auto loop = loops.loop(i);
        EXPECT_FALSE(stops[i].registered());
        EXPECT_EQ(loop.worker().post([] {}).status(), post_status::stopping);
        EXPECT_EQ(task_calls[i], 1U);
        EXPECT_EQ(stop_calls[i], 1U);
    }
}

TEST(Ruvia, worker_stop_before_start_propagates_failure) {
    ruvia::worker_pool loops({.loop_count_ = 1, .queue_capacity_ = 1});
    const auto loop = loops.loop(0);
    bool stopped_on_owner = false;
    const auto registration = watch_stop_owner(loop, stopped_on_owner);
    ASSERT_TRUE(loop.worker().post([] {
        throw std::runtime_error("pre-start task failed");
    }).accepted());

    loops.request_stop();
    expect_pool_failure(loops, "pre-start task failed");
    EXPECT_FALSE(registration.registered());
    EXPECT_TRUE(stopped_on_owner);
}

TEST(Ruvia, worker_join_rejects_pool_worker) {
    ruvia::worker_pool loops({.loop_count_ = 1, .queue_capacity_ = 1});
    const auto loop = loops.loop(0);
    std::promise<bool> completed;
    auto result_value = completed.get_future();
    ASSERT_TRUE(loop.worker().post([&loops, &completed, loop] {
        EXPECT_THROW(loops.join(), std::logic_error);
        completed.set_value(loop.worker().is_current());
    }).accepted());
    loops.start();
    EXPECT_TRUE(result_value.get());
    loops.request_stop();
    loops.join();
}

TEST(Ruvia, worker_executor_failure_drains_shutdown_on_owners) {
    struct abandon_probe final {
        explicit abandon_probe(std::atomic_bool& destroyed) noexcept :
            destroyed_(&destroyed) {}
        ~abandon_probe() {
            destroyed_->store(true, std::memory_order_release);
        }
        std::atomic_bool* destroyed_;
    };

    ruvia::worker_pool loops({.loop_count_ = 2, .queue_capacity_ = 2});
    const auto failed_loop = loops.loop(0);
    const auto peer_loop = loops.loop(1);
    std::atomic<unsigned> failed_stop_calls{0};
    std::atomic<unsigned> peer_stop_calls{0};
    std::atomic_bool failed_stop_on_owner{false};
    std::atomic_bool peer_stop_on_owner{false};
    std::atomic_bool shutdown_continuation_drained{false};
    std::atomic_bool abandoned_queue_ran{false};
    std::atomic_bool abandoned_queue_destroyed{false};

    auto failed_stop = failed_loop.on_stop([&]() -> ruvia::task<void> {
        failed_stop_on_owner.store(failed_loop.worker().is_current(), std::memory_order_release);
        failed_stop_calls.fetch_add(1, std::memory_order_relaxed);
        asio::post(ruvia::asio_context(failed_loop), [] {
            throw std::runtime_error("secondary shutdown handler failed");
        });
        asio::post(ruvia::asio_context(failed_loop), [&] {
            shutdown_continuation_drained.store(failed_loop.worker().is_current(), std::memory_order_release);
        });
        co_return;
    });
    auto peer_stop = peer_loop.on_stop([&]() -> ruvia::task<void> {
        peer_stop_on_owner.store(peer_loop.worker().is_current(), std::memory_order_release);
        peer_stop_calls.fetch_add(1, std::memory_order_relaxed);
        co_return;
    });

    asio::post(ruvia::asio_context(failed_loop), [] {
        throw std::runtime_error("executor handler failed");
    });
    ASSERT_TRUE(failed_loop.worker().post([probe = std::make_unique<abandon_probe>(abandoned_queue_destroyed), &abandoned_queue_ran] {
        abandoned_queue_ran.store(true, std::memory_order_release);
    }).accepted());

    loops.start();
    expect_pool_failure(loops, "executor handler failed");
    EXPECT_FALSE(failed_stop.registered());
    EXPECT_FALSE(peer_stop.registered());
    EXPECT_EQ(failed_stop_calls.load(std::memory_order_relaxed), 1U);
    EXPECT_EQ(peer_stop_calls.load(std::memory_order_relaxed), 1U);
    EXPECT_TRUE(failed_stop_on_owner.load(std::memory_order_acquire));
    EXPECT_TRUE(peer_stop_on_owner.load(std::memory_order_acquire));
    EXPECT_TRUE(shutdown_continuation_drained.load(std::memory_order_acquire));
    EXPECT_FALSE(abandoned_queue_ran.load(std::memory_order_acquire));
    EXPECT_TRUE(abandoned_queue_destroyed.load(std::memory_order_acquire));
}

TEST(Ruvia, worker_escaped_ref_detaches) {
    ruvia::worker_ref worker;
    {
        ruvia::worker_pool loops({.loop_count_ = 1, .queue_capacity_ = 1});
        const auto pool_loop = loops.loop(0);
        worker = pool_loop.worker();
        ASSERT_TRUE(worker.valid());
        EXPECT_NE(worker.id(), 0U);
    }
    EXPECT_FALSE(worker.valid());
    EXPECT_FALSE(worker.accepting());
    EXPECT_FALSE(worker.is_current());
    EXPECT_EQ(worker.id(), 0U);
    EXPECT_EQ(worker.post([] {}).status(), post_status::stopping);
}

TEST(Ruvia, worker_abandoned_root_task_completes_when_queue_drain_fails) {
    ruvia::worker_pool loops({.loop_count_ = 1, .queue_capacity_ = 8});
    const auto loop = loops.loop(0);
    ASSERT_TRUE(loop.worker().post([] {
        throw std::runtime_error("boom");
    }).accepted());

    auto root = loop.submit([]() -> ruvia::task<int> {
        co_return 42;
    }())
                    .take_value();
    loops.start();

    expect_pool_failure(loops, "boom");
    try {
        (void)std::move(root).take_value();
        FAIL() << "the abandoned root returned a result";
    } catch (const event_loop_submit_rejected& error) {
        EXPECT_EQ(error.status(), post_status::stopping);
    }
}

// A stop callback runs after every caller that could have received its
// exception is gone. Dropping it would make a failed cleanup invisible, so the
// pool records it as its first failure and join() rethrows it.
TEST(Ruvia, worker_stop_callback_factory_failure_keeps_other_callbacks_running) {
    ruvia::worker_pool loops({.loop_count_ = 1, .queue_capacity_ = 4});
    const auto loop = loops.loop(0);
    std::atomic_bool coroutine_callback_ran{false};
    auto factory_failure = loop.on_stop([]() -> ruvia::task<void> {
        throw std::runtime_error("stop factory failed");
    });
    auto coroutine_callback = loop.on_stop([&]() -> ruvia::task<void> {
        coroutine_callback_ran.store(true, std::memory_order_release);
        co_return;
    });

    loops.start();
    loops.request_stop();
    expect_pool_failure(loops, "stop factory failed");
    EXPECT_TRUE(coroutine_callback_ran.load(std::memory_order_acquire));
    EXPECT_FALSE(factory_failure.registered());
    EXPECT_FALSE(coroutine_callback.registered());
}

TEST(Ruvia, worker_stop_callback_failure_reaches_join) {
    ruvia::worker_pool loops({.loop_count_ = 1, .queue_capacity_ = 2});
    const auto loop = loops.loop(0);
    std::atomic<unsigned> stop_calls{0};
    auto stop_registration_value = loop.on_stop([&]() -> ruvia::task<void> {
        stop_calls.fetch_add(1, std::memory_order_relaxed);
        throw std::runtime_error("stop callback failed");
        co_return;
    });

    loops.start();
    loops.request_stop();

    expect_pool_failure(loops, "stop callback failed");
    EXPECT_EQ(stop_calls.load(std::memory_order_relaxed), 1U);
}

TEST(Ruvia, worker_async_stop_callbacks_start_together_and_keep_captures_alive) {
    struct callback final {
        std::atomic<unsigned>* started_;
        std::atomic<unsigned>* finished_;
        ruvia::worker_signal* signal_;
        bool notifier_;
        int value_;
        int* observed_;

        ruvia::task<void> operator()() {
            started_->fetch_add(1, std::memory_order_release);
            if (notifier_) {
                signal_->notify();
            } else {
                co_await signal_->wait();
            }
            *observed_ += value_;
            finished_->fetch_add(1, std::memory_order_release);
            co_return;
        }
    };

    ruvia::worker_pool loops({.loop_count_ = 1, .queue_capacity_ = 4});
    const auto loop = loops.loop(0);
    const auto worker_value = loop.worker();
    std::atomic<unsigned> started{0};
    std::atomic<unsigned> finished{0};
    ruvia::worker_signal signal(worker_value);
    int observed_value = 0;
    auto first = loop.on_stop(callback{&started, &finished, &signal, false, 1, &observed_value});
    auto second = loop.on_stop(callback{&started, &finished, &signal, true, 2, &observed_value});
    loops.start();
    loops.request_stop();
    const auto deadline_value = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (started.load(std::memory_order_acquire) != 2 && std::chrono::steady_clock::now() < deadline_value) {
        std::this_thread::yield();
    }
    first.reset();
    second.reset();
    loops.join();
    EXPECT_EQ(started.load(std::memory_order_acquire), 2U);
    EXPECT_EQ(finished.load(std::memory_order_acquire), 2U);
    EXPECT_EQ(observed_value, 3);
}

TEST(Ruvia, worker_reset_stop_registration_cancels_deferred_unstarted_callback) {
    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context);
    bool ran = false;
    auto reg = attachment.loop().on_stop([&]() -> ruvia::task<void> {
        ran = true;
        co_return;
    });
    attachment.request_stop();
    reg.reset();
    attachment.run();
    EXPECT_FALSE(ran);
    EXPECT_FALSE(reg.registered());
}

void retire_deferred_callback(bool destroy) {
    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context);
    bool ran = false;
    auto capture = std::make_shared<int>(42);
    const std::weak_ptr<int> lifetime(capture);
    std::optional<ruvia::event_loop_stop_registration> registration;
    registration.emplace(attachment.loop().on_stop([capture = std::move(capture), &ran]() -> ruvia::task<void> {
        ran = *capture == 42;
        co_return;
    }));
    attachment.request_stop();
    if (destroy) {
        registration.reset();
    } else {
        *registration = ruvia::event_loop_stop_registration{};
    }
    EXPECT_TRUE(lifetime.expired());
    attachment.run();
    EXPECT_FALSE(ran);
    EXPECT_FALSE(registration && registration->registered());
}

TEST(Ruvia, worker_destroyed_stop_registration_cancels_deferred_callback) {
    retire_deferred_callback(true);
}

TEST(Ruvia, worker_overwritten_stop_registration_cancels_deferred_callback) {
    retire_deferred_callback(false);
}

TEST(Ruvia, worker_moved_stop_registration_preserves_incoming_callback) {
    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context);
    int observed = 0;
    auto old_capture = std::make_shared<int>(1);
    const std::weak_ptr<int> old_lifetime(old_capture);
    auto destination = attachment.loop().on_stop([capture = std::move(old_capture), &observed]() -> ruvia::task<void> {
        observed += *capture;
        co_return;
    });
    auto new_capture = std::make_shared<int>(10);
    const std::weak_ptr<int> new_lifetime(new_capture);
    auto source = attachment.loop().on_stop([capture = std::move(new_capture), &observed]() -> ruvia::task<void> {
        observed += *capture;
        co_return;
    });
    attachment.request_stop();
    destination = std::move(source);
    auto& alias = destination;
    destination = std::move(alias);
    auto transferred = std::move(destination);
    EXPECT_FALSE(source.registered());
    EXPECT_FALSE(destination.registered());
    EXPECT_TRUE(transferred.registered());
    EXPECT_TRUE(old_lifetime.expired());
    EXPECT_FALSE(new_lifetime.expired());
    attachment.run();
    EXPECT_EQ(observed, 10);
    EXPECT_TRUE(new_lifetime.expired());
}

TEST(Ruvia, worker_stop_registration_reentrant_retirement_preserves_replacement) {
    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context);
    int observed = 0;
    ruvia::event_loop_stop_registration destination;
    auto source = std::make_unique<ruvia::event_loop_stop_registration>(attachment.loop().on_stop([&]() -> ruvia::task<void> {
        observed += 10;
        co_return;
    }));
    auto* owned_source = source.get();
    auto replacement = attachment.loop().on_stop([&]() -> ruvia::task<void> {
        observed += 100;
        co_return;
    });
    struct callback final {
        std::unique_ptr<ruvia::event_loop_stop_registration> source_;
        ruvia::event_loop_stop_registration* destination_;
        ruvia::event_loop_stop_registration* replacement_;
        int* observed_;
        callback(std::unique_ptr<ruvia::event_loop_stop_registration> source, ruvia::event_loop_stop_registration& destination, ruvia::event_loop_stop_registration& replacement, int& observed) :
            source_(std::move(source)),
            destination_(&destination),
            replacement_(&replacement),
            observed_(&observed) {}
        callback(callback&&) noexcept = default;
        ~callback() {
            if (source_) {
                *destination_ = std::move(*replacement_);
            }
        }
        ruvia::task<void> operator()() {
            *observed_ += 1;
            co_return;
        }
    };
    destination = attachment.loop().on_stop(callback(std::move(source), destination, replacement, observed));
    attachment.request_stop();
    destination = std::move(*owned_source);
    EXPECT_TRUE(destination.registered());
    EXPECT_FALSE(replacement.registered());
    attachment.run();
    EXPECT_EQ(observed, 100);
}

void retire_started_callback(bool destroy, bool fail) {
    ruvia::worker_pool loops({.loop_count_ = 1, .queue_capacity_ = 4});
    const auto loop = loops.loop(0);
    ruvia::worker_signal resume(loop.worker());
    bool retained_while_suspended = false;
    bool finished = false;
    int observed = 0;
    auto capture = std::make_shared<int>(42);
    const std::weak_ptr<int> lifetime(capture);
    std::optional<ruvia::event_loop_stop_registration> registration;
    registration.emplace(loop.on_stop([&, capture = std::move(capture)]() -> ruvia::task<void> {
        asio::post(ruvia::asio_executor(loop), [&] {
            if (destroy) {
                registration.reset();
            } else {
                *registration = ruvia::event_loop_stop_registration{};
            }
            retained_while_suspended = !finished && !lifetime.expired();
            resume.notify();
        });
        co_await resume.wait();
        observed = *capture;
        finished = true;
        if (fail) {
            throw std::runtime_error("retired stop callback");
        }
    }));
    loops.start();
    loops.request_stop();
    if (fail) {
        expect_pool_failure(loops, "retired stop callback");
    } else {
        loops.join();
    }
    EXPECT_TRUE(retained_while_suspended);
    EXPECT_TRUE(finished);
    EXPECT_EQ(observed, 42);
    EXPECT_TRUE(lifetime.expired());
    EXPECT_FALSE(registration && registration->registered());
}

TEST(Ruvia, worker_destroyed_stop_registration_keeps_started_callback_alive) {
    retire_started_callback(true, false);
}

TEST(Ruvia, worker_overwritten_stop_registration_keeps_started_callback_alive) {
    retire_started_callback(false, false);
}

TEST(Ruvia, worker_destroyed_stop_registration_preserves_started_callback_failure) {
    retire_started_callback(true, true);
}

TEST(Ruvia, worker_overwritten_stop_registration_preserves_started_callback_failure) {
    retire_started_callback(false, true);
}

TEST(Ruvia, worker_stop_registration_move_can_stop_attachment) {
    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context);
    bool armed = false;
    bool ran = false;
    struct callback final {
        ruvia::event_loop_attachment* attachment_;
        bool* armed_;
        bool* ran_;
        callback(ruvia::event_loop_attachment& owner, bool& enabled, bool& invoked) :
            attachment_(&owner),
            armed_(&enabled),
            ran_(&invoked) {}
        callback(const callback&) = delete;
        callback(callback&& other) noexcept :
            attachment_(other.attachment_),
            armed_(other.armed_),
            ran_(other.ran_) {
            if (*armed_) {
                attachment_->request_stop();
            }
        }
        ~callback() {
            if (*armed_) {
                attachment_->request_stop();
            }
        }
        ruvia::task<void> operator()() {
            *ran_ = true;
            co_return;
        }
    };
    auto reg = attachment.loop().on_stop(callback(attachment, armed, ran));
    armed = true;
    reg.reset();
    attachment.run();
    EXPECT_FALSE(ran);
    EXPECT_FALSE(reg.registered());
}

ruvia::task<void> wait_for_shutdown_timer(const ruvia::worker_ref& worker_value, bool& child_done) {
    static_cast<void>(co_await ruvia::sleep_for(worker_value, std::chrono::hours(1)));
    child_done = true;
    co_return;
}

ruvia::task<void> nested_shutdown_scope(const ruvia::worker_ref& worker_value, bool& child_done, bool& middle_done) {
    ruvia::task_group scope(worker_value);
    scope.spawn(wait_for_shutdown_timer(worker_value, child_done));
    co_await scope.join();
    middle_done = true;
}

ruvia::task<void> root_shutdown_scope(const ruvia::worker_ref& worker_value, std::promise<void>& started, bool& child_done, bool& middle_done, bool& root_done) {
    ruvia::task_group scope(worker_value);
    scope.spawn(nested_shutdown_scope(worker_value, child_done, middle_done));
    started.set_value();
    co_await scope.join();
    root_done = true;
}

struct root_get_move_probe final {
    std::optional<ruvia::root_task<root_get_move_probe>>* owner_{};
    std::optional<ruvia::root_task<root_get_move_probe>>* replacement_{};
    std::atomic_bool* trigger_{};
    bool* valid_during_move_{};

    root_get_move_probe() = default;
    root_get_move_probe(std::optional<ruvia::root_task<root_get_move_probe>>* root_owner, std::optional<ruvia::root_task<root_get_move_probe>>* root_replacement, std::atomic_bool* move_trigger, bool* observed_validity) :
        owner_(root_owner),
        replacement_(root_replacement),
        trigger_(move_trigger),
        valid_during_move_(observed_validity) {}
    root_get_move_probe(root_get_move_probe&& other) noexcept :
        owner_(other.owner_),
        replacement_(other.replacement_),
        trigger_(other.trigger_),
        valid_during_move_(other.valid_during_move_) {
        if (trigger_ != nullptr && trigger_->exchange(false, std::memory_order_acq_rel)) {
            *valid_during_move_ = owner_->value().valid();
            if (replacement_ != nullptr) {
                *owner_ = std::move(*replacement_);
            }
        }
    }
    root_get_move_probe& operator=(root_get_move_probe&&) = delete;
    root_get_move_probe(const root_get_move_probe&) = delete;
    root_get_move_probe& operator=(const root_get_move_probe&) = delete;
};

ruvia::task<root_get_move_probe> return_root_get_move_probe(root_get_move_probe value) {
    co_return std::move(value);
}

struct root_heap_result final {
    explicit root_heap_result(payload_tracker* resource) :
        tracker_(resource),
        values_(32, 42),
        elements_(values_.data()) {
        if (tracker_ != nullptr) {
            ++tracker_->allocations_;
        }
    }
    root_heap_result(root_heap_result&& other) noexcept :
        tracker_(std::exchange(other.tracker_, nullptr)),
        values_(std::move(other.values_)),
        elements_(other.elements_) {}
    root_heap_result(const root_heap_result&) = delete;
    ~root_heap_result() {
        if (tracker_ != nullptr) {
            ++tracker_->deallocations_;
        }
    }
    payload_tracker* tracker_{nullptr};
    std::vector<int> values_;
    const int* elements_{nullptr};
};

ruvia::task<root_heap_result> make_root_heap_result(payload_tracker* resource) {
    co_return root_heap_result(resource);
}

TEST(Ruvia, worker_root_result_moves_are_reentrant_and_preserve_owner) {
    ruvia::worker_pool loops({.loop_count_ = 1, .queue_capacity_ = 8});
    const auto loop = loops.loop(0);
    std::optional<ruvia::root_task<root_get_move_probe>> root;
    std::optional<ruvia::root_task<root_get_move_probe>> replacement;
    std::atomic_bool trigger{false};
    bool valid_during_move = true;
    root.emplace(loop.submit(return_root_get_move_probe(root_get_move_probe{&root, &replacement, &trigger, &valid_during_move})).take_value());
    replacement.emplace(loop.submit(return_root_get_move_probe(root_get_move_probe{&root, nullptr, &trigger, &valid_during_move})).take_value());
    loops.start();
    root->wait();
    replacement->wait();
    trigger.store(true, std::memory_order_release);
    static_cast<void>(std::move(*root).take_value());
    ASSERT_TRUE(root->valid());
    (void)std::move(*root).take_value();
    loops.join();
    EXPECT_FALSE(valid_during_move);
    EXPECT_FALSE(root->valid());
}

ruvia::task<const int> immutable_root_result(const ruvia::worker_ref& worker_value) {
    co_return worker_value.is_current() ? 17 : -1;
}

TEST(Ruvia, worker_root_task_delivers_const_result) {
    ruvia::worker_pool loops({.loop_count_ = 1});
    const auto loop = loops.loop(0);
    auto root = loop.submit(immutable_root_result(loop.worker())).take_value();
    loops.start();
    const auto value = std::move(root).take_value();
    loops.request_stop();
    loops.join();
    EXPECT_EQ(value, 17);
    EXPECT_FALSE(root.valid());
}

TEST(Ruvia, worker_root_result_owns_heap_storage_past_pool_retirement) {
    ruvia::worker_pool loops({.loop_count_ = 1, .queue_capacity_ = 4});
    const auto loop = loops.loop(0);
    payload_tracker resource;
    auto root = loop.submit(make_root_heap_result(&resource)).take_value();
    loops.start();
    root.wait();
    loops.request_stop();
    loops.join();
    {
        auto result_value = std::move(root).take_value();
        EXPECT_EQ(result_value.values_.data(), result_value.elements_);
        EXPECT_EQ(result_value.values_.size(), 32U);
        EXPECT_TRUE(std::ranges::all_of(result_value.values_, [](int value) {
            return value == 42;
        }));
        EXPECT_GT(resource.live(), 0U);
    }
    EXPECT_EQ(resource.live(), 0U);
}

TEST(Ruvia, worker_root_tasks_join_nested_scopes_during_stop) {
    ruvia::worker_pool loops({.loop_count_ = 1, .queue_capacity_ = 8});
    const auto loop = loops.loop(0);
    const auto worker_value = loop.worker();
    std::promise<void> started;
    auto started_result = started.get_future();
    bool child_done = false;
    bool middle_done = false;
    bool root_done = false;
    auto root = loop.submit(root_shutdown_scope(worker_value, started, child_done, middle_done, root_done)).take_value();
    loops.start();
    EXPECT_EQ(started_result.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    loops.request_stop();
    loops.join();
    std::move(root).take_value();
    EXPECT_TRUE(child_done);
    EXPECT_TRUE(middle_done);
    EXPECT_TRUE(root_done);
}

}  // namespace ruvia::test::runtime_worker_tests

TEST(Ruvia, worker_queue_callable_destruction_can_inspect_worker) {
    using namespace ruvia::test::runtime_worker_tests;
    const auto exercise = [](auto submit) {
        asio::io_context context;
        ruvia::event_loop_attachment attachment(context, {.blocking_pool_ = nullptr});
        const auto loop = attachment.loop();
        queue_destructor_state state{loop.worker(), attachment};
        ASSERT_TRUE(submit(loop, queue_destructor_callback(state)));
        attachment.run();
        EXPECT_TRUE(state.delivered_);
    };
    exercise([](const ruvia::event_loop_ref& loop, queue_destructor_callback task) {
        return loop.worker().post(std::move(task)).accepted();
    });
    exercise([](const ruvia::event_loop_ref& loop, queue_destructor_callback task) {
        return loop.worker().defer_completion(std::move(task));
    });
    exercise([](const ruvia::event_loop_ref& loop, queue_destructor_callback task) {
        return loop.defer_cleanup(std::move(task));
    });
}
TEST(Ruvia, worker_attachment_only_reports_unconsumed_root_failures) {
    using namespace ruvia::test::runtime_worker_tests;
    asio::io_context context;
    int reports = 0;
    std::thread::id reporting_thread;
    std::exception_ptr received;
    auto attachment = ruvia::event_loop_attachment(context,
        {
            .failure_ = [&](std::exception_ptr failure) noexcept {
        ++reports;
        reporting_thread = std::this_thread::get_id();
        received = std::move(failure);
    },
        });
    const auto loop = attachment.loop();
    {
        auto consumed = loop.submit(failed_abandoned_attachment_root()).take_value();
        {
            const ruvia::event_loop_runner_guard runner(attachment);
            context.poll();
        }
        EXPECT_THROW(static_cast<void>(std::move(consumed).take_value()), std::runtime_error);
    }
    EXPECT_EQ(reports, 0);
    EXPECT_TRUE(loop.worker().accepting());

    auto abandoned = std::make_optional(loop.submit(failed_abandoned_attachment_root()).take_value());
    {
        const ruvia::event_loop_runner_guard runner(attachment);
        context.poll();
    }
    std::thread::id abandoning_thread;
    std::thread reporter([&] {
        abandoning_thread = std::this_thread::get_id();
        abandoned.reset();
    });
    reporter.join();
    EXPECT_EQ(reports, 1);
    EXPECT_EQ(reporting_thread, abandoning_thread);
    EXPECT_NE(received, nullptr);
    EXPECT_FALSE(loop.worker().accepting());
    attachment.run();
    EXPECT_FALSE(attachment.valid());
}

TEST(Ruvia, worker_attachment_failure_receiver_survives_reentrant_owner_destruction_and_throw) {
    using namespace ruvia::test::runtime_worker_tests;
    static_assert(!std::is_constructible_v<decltype(ruvia::event_loop_attachment_options{}.failure_), decltype([](std::exception_ptr) {
        throw std::runtime_error("must be noexcept");
    })>);
    asio::io_context context;
    std::optional<ruvia::event_loop_attachment> attachment;
    std::optional<ruvia::event_loop_ref> loop;
    auto lifetime = std::make_shared<int>(42);
    const std::weak_ptr<int> observed = lifetime;
    const auto first = std::make_exception_ptr(std::runtime_error("first attached failure"));
    const auto nested = std::make_exception_ptr(std::runtime_error("nested attached failure"));
    int reports = 0;
    bool target_survived = false;
    bool unrelated_work_ran = false;
    std::atomic_bool cleanup_finished{false};
    attachment.emplace(ruvia::event_loop_attachment(context,
        {
            .failure_ = [&, owned = std::make_unique<int>(42), lifetime = std::move(lifetime)](std::exception_ptr failure) noexcept {
        ++reports;
        if (failure == first) {
            loop->report_failure(nested);
            target_survived = !attachment && !loop && !observed.expired() && *owned == *lifetime;
        } else {
            EXPECT_EQ(failure, nested);
            attachment.reset();
            loop.reset();
        }
    },
        }));
    loop.emplace(attachment->loop());
    const auto worker = loop->worker();
    auto cleanup = loop->on_stop([&] {
        return finish_shutdown_cleanup(worker, cleanup_finished);
    });
    asio::post(context, [&] {
        loop->report_failure(first);
        asio::post(context, [&] {
            unrelated_work_ran = true;
        });
    });
    attachment->run();
    EXPECT_EQ(reports, 2);
    EXPECT_TRUE(target_survived);
    EXPECT_TRUE(cleanup_finished.load(std::memory_order_acquire));
    EXPECT_TRUE(unrelated_work_ran);
    EXPECT_FALSE(worker.valid());
    EXPECT_TRUE(observed.expired());
}

TEST(Ruvia, worker_attachment_can_reattach_before_previous_run_returns) {
    using namespace ruvia::test::runtime_worker_tests;
    asio::io_context context;
    ruvia::event_loop_attachment first(context, {.blocking_pool_ = nullptr});
    const auto first_loop = first.loop();
    std::optional<ruvia::event_loop_attachment> replacement;
    ruvia::worker_ref replacement_worker;
    std::optional<ruvia::event_loop_runner_guard> nested;
    ruvia::worker_timer_registration timer;
    bool timer_expired = false;
    int attempts = 0;

    const auto reattach = [&](const auto& retry) -> void {
        if (first.valid()) {
            ASSERT_LT(++attempts, 32);
            asio::post(context, [&retry] {
                retry(retry);
            });
            return;
        }
        EXPECT_FALSE(first_loop.worker().is_current());
        EXPECT_FALSE(ruvia::worker_ref::current().valid());
        replacement.emplace(context, ruvia::event_loop_attachment_options{.blocking_pool_ = nullptr});
        const auto replacement_loop = replacement->loop();
        replacement_worker = replacement_loop.worker();
        nested.reset();
        EXPECT_TRUE(replacement_worker.is_current());
        EXPECT_EQ(ruvia::worker_ref::current().id(), replacement_worker.id());

        bool scheduled = false;
        scheduled = timer.schedule(replacement_worker, std::chrono::steady_clock::now(), [&](ruvia::worker_timer_status status) noexcept {
            timer_expired = status == ruvia::worker_timer_status::expired;
            replacement->request_stop();
        });
        if (!scheduled) {
            replacement->request_stop();
        }
    };

    asio::post(context, [&] {
        nested.emplace(first);
        first.request_stop();
        reattach(reattach);
    });
    first.run();

    ASSERT_TRUE(replacement.has_value());
    EXPECT_TRUE(timer_expired);
    EXPECT_FALSE(replacement->valid());
}
TEST(Ruvia, worker_stop_callback_rejects_empty_task_without_skipping_cleanup) {
    using namespace ruvia::test::runtime_worker_tests;
    ruvia::worker_pool loops({.loop_count_ = 1, .queue_capacity_ = 4});
    const auto loop = loops.loop(0);
    bool cleaned_up = false;
    std::optional<ruvia::event_loop_stop_registration> empty;
    empty.emplace(loop.on_stop([&empty]() -> ruvia::task<void> {
        empty.reset();
        auto cold = []() -> ruvia::task<void> {
            co_return;
        }();
        auto retained = std::move(cold);
        return cold;
    }));
    const auto cleanup = loop.on_stop([&cleaned_up]() -> ruvia::task<void> {
        cleaned_up = true;
        co_return;
    });

    loops.start();
    loops.request_stop();
    EXPECT_THROW(loops.join(), std::logic_error);
    EXPECT_TRUE(cleaned_up);
}

namespace ruvia::test::runtime_worker_tests {

template <typename runtime_type>
concept can_async_join = requires(runtime_type&& runtime, const worker_ref& worker) { std::forward<runtime_type>(runtime).async_join(worker); };

static_assert(can_async_join<worker_runtime&>);
static_assert(!can_async_join<worker_runtime&&>);

}  // namespace ruvia::test::runtime_worker_tests

TEST(Ruvia, worker_runtime_async_join_rejects_wrong_caller_and_reserved_post) {
    ruvia::worker_pool pool({.loop_count_ = 2});
    pool.start();
    const auto caller = pool.loop(0);
    const auto other = pool.loop(1);
    ruvia::worker_runtime target;

    const auto invalid_coro = [](ruvia::worker_runtime& rt, const ruvia::event_loop_ref& other_loop) -> ruvia::task<void> {
        EXPECT_THROW(co_await rt.async_join(ruvia::worker_ref{}), std::logic_error);
        EXPECT_THROW(co_await rt.async_join(other_loop.worker()), std::logic_error);
    };
    auto invalid_rejected = caller.submit(invalid_coro(target, other)).take_value();
    std::move(invalid_rejected).take_value();

    std::exception_ptr failure;
    const auto reserved_coro = [](ruvia::worker_runtime& rt, const ruvia::event_loop_ref& caller_loop, std::exception_ptr& out_failure) -> ruvia::task<void> {
        ruvia::worker_signal check_done(caller_loop.worker());
        const auto status = rt.worker().post_factory([&]() -> ruvia::move_only_function<void()> {
            ruvia::async_start(rt.async_join(caller_loop.worker()), asio::bind_executor(ruvia::asio_executor(caller_loop.worker()), [&](std::exception_ptr err) {
                out_failure = std::move(err);
                check_done.notify();
            }));
            return [] {};
        });
        EXPECT_EQ(status, ruvia::post_status::accepted);
        co_await check_done.wait();
        EXPECT_TRUE(rt.worker().accepting());
    };
    auto reserved_root = caller.submit(reserved_coro(target, caller, failure)).take_value();
    std::move(reserved_root).take_value();
    ASSERT_NE(failure, nullptr);
    EXPECT_THROW(std::rethrow_exception(failure), std::logic_error);

    target.join();
    pool.join();
}

TEST(Ruvia, worker_runtime_cold_join_does_not_stop_a_replacement_at_the_same_address) {
    ruvia::worker_pool pool({.loop_count_ = 1});
    pool.start();
    const auto caller = pool.loop(0);
    std::optional<ruvia::worker_runtime> target(std::in_place);
    auto lifetime = std::make_shared<int>(1);
    const std::weak_ptr<int> observed = lifetime;
    target->configure({.startup_ = [owned = std::move(lifetime)] {}});
    auto pending = target->async_join(caller.worker());
    EXPECT_TRUE(target->worker().accepting());
    target.emplace();
    EXPECT_TRUE(observed.expired());
    caller.submit(std::move(pending)).take_value().take_value();
    EXPECT_TRUE(target->worker().accepting());
    target->join();
    pool.join();
}

TEST(Ruvia, worker_runtime_async_join_waits_for_running_and_cold_runtimes) {
    ruvia::worker_pool pool({.loop_count_ = 1});
    pool.start();
    const auto caller = pool.loop(0);
    for (const bool started : {false, true}) {
        SCOPED_TRACE(started);
        ruvia::worker_runtime runtime;
        std::promise<void> entered;
        auto entered_future = entered.get_future();
        std::promise<void> release;
        const auto released = release.get_future().share();
        struct release_shutdown final {
            std::promise<void>* release_;
            ~release_shutdown() {
                if (release_) {
                    release_->set_value();
                }
            }
        } unblock{&release};
        runtime.configure({.startup_ = [&] {
            runtime.mark_ready();
        }, .shutdown_ = [&]() noexcept {
            entered.set_value();
            (void)released.wait_for(std::chrono::seconds(10));
        }});
        if (started) {
            ASSERT_TRUE(runtime.start());
            ASSERT_TRUE(runtime.wait_until_ready());
        }

        bool resumed_on_caller = false;
        ruvia::worker_runtime_state state_after = ruvia::worker_runtime_state::ready;
        const auto join_coro = [](ruvia::worker_runtime& rt, const ruvia::event_loop_ref& caller_loop, bool& resumed_out, ruvia::worker_runtime_state& state_out) -> ruvia::task<void> {
            co_await rt.async_join(caller_loop.worker());
            resumed_out = ruvia::worker_ref::current().valid() && ruvia::worker_ref::current().id() == caller_loop.worker().id();
            state_out = rt.state();
        };
        auto join_root = caller.submit(join_coro(runtime, caller, resumed_on_caller, state_after)).take_value();

        ASSERT_EQ(entered_future.wait_for(std::chrono::seconds(5)), std::future_status::ready);
        EXPECT_FALSE(join_root.ready());
        release.set_value();
        unblock.release_ = nullptr;
        std::move(join_root).take_value();
        EXPECT_TRUE(resumed_on_caller);
        EXPECT_EQ(state_after, ruvia::worker_runtime_state::stopped);

        const auto second_join = [](ruvia::worker_runtime& rt, const ruvia::event_loop_ref& caller_loop) -> ruvia::task<void> {
            co_await rt.async_join(caller_loop.worker());
        };
        caller.submit(second_join(runtime, caller)).take_value().take_value();
    }
    pool.join();
}

TEST(Ruvia, worker_runtime_terminal_hook_runs_after_completion_retirement) {
    for (const bool force_final_drain : {false, true}) {
        SCOPED_TRACE(force_final_drain);
        ruvia::worker_runtime target;
        const auto& worker = target.worker();
        std::optional<int> state = 0;
        struct state_update final : ruvia::worker_completion_node {
            asio::io_context& context_;
            const ruvia::worker_ref& worker_;
            std::optional<int>& state_;
            bool stop_again_;
        } accepted{{}, ruvia::asio_context(target), worker, state, force_final_drain};
        accepted.run_ = [](ruvia::worker_completion_node* raw) noexcept {
            auto& update = *static_cast<state_update*>(raw);
            update.state_ = 1;
            asio::post(update.context_, [&update] {
                EXPECT_EQ(update.state_, 1);
                update.state_ = 2;
                asio::post(update.context_, [&update] {
                    EXPECT_TRUE(update.worker_.is_current());
                    EXPECT_TRUE(update.worker_.valid());
                    EXPECT_EQ(update.state_, 2);
                    update.state_ = 42;
                });
                if (update.stop_again_) {
                    update.context_.stop();
                }
            });
            if (update.stop_again_) {
                update.context_.stop();
            }
        };
        ruvia::worker_completion_node late{nullptr, [](ruvia::worker_completion_node*) noexcept {
            ADD_FAILURE() << "completion ran after terminal cleanup";
        }};
        bool callable_ran = false;
        bool shutdown_ran = false;
        target.configure({
            .finalize_ = [&target, &worker, &accepted, &callable_ran, force_final_drain]() noexcept {
            EXPECT_TRUE(worker.enqueue_completion(accepted));
            EXPECT_TRUE(worker.defer_completion([&callable_ran] {
                callable_ran = true;
            }));
            if (force_final_drain) {
                // Leave a wake admitted but outside the first Asio drain.
                ruvia::asio_context(target).stop();
            }
        },
            .shutdown_ = [&worker, &state, &late, &callable_ran, &shutdown_ran]() noexcept {
            EXPECT_TRUE(worker.is_current());
            EXPECT_FALSE(worker.valid());
            EXPECT_TRUE(callable_ran);
            EXPECT_EQ(state, 42);
            state.reset();
            EXPECT_FALSE(worker.enqueue_completion(late));
            EXPECT_FALSE(worker.defer_completion([] {}));
            shutdown_ran = true;
        },
        });
        target.join();
        EXPECT_TRUE(shutdown_ran);
        EXPECT_FALSE(state.has_value());
    }
}

TEST(Ruvia, worker_runtime_async_join_keeps_caller_runnable_through_native_thread_exit) {
    ruvia::worker_pool pool({.loop_count_ = 1});
    const auto caller = pool.loop(0);
    pool.start();
    struct exit_receipt final {
        const ruvia::worker_ref& caller_;
        std::promise<void>& ack_;
        std::atomic_bool& delivered_;
        ~exit_receipt() {
            auto acked = ack_.get_future();
            if (caller_.defer_completion([&ack = ack_] {
                ack.set_value();
            })) {
                delivered_ = acked.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
            }
        }
    };
    std::atomic_bool delivered{false};
    std::promise<void> ack;
    ruvia::worker_runtime target;
    target.configure({.startup_ = [&] {
        thread_local exit_receipt receipt{caller.worker(), ack, delivered};
        target.mark_ready();
    }});
    ASSERT_TRUE(target.start());
    ASSERT_TRUE(target.wait_until_ready());
    const auto join = [&]() -> ruvia::task<void> {
        co_await target.async_join(caller.worker());
        EXPECT_TRUE(caller.worker().is_current());
        EXPECT_TRUE(delivered.load());
    };
    caller.submit(join()).take_value().take_value();
    pool.join();
}

namespace ruvia::test::runtime_worker_lifecycle_tests {

class lifecycle_mock_owner final : public std::enable_shared_from_this<lifecycle_mock_owner> {
public:
    static constexpr std::string_view client_name = "lifecycle_mock";
    static void throw_not_ready() {
        throw std::logic_error("lifecycle_mock client is not connected");
    }

    struct backend_type final {
        explicit backend_type(lifecycle_mock_owner& owner) noexcept :
            owner_(owner) {}

        [[nodiscard]] task<void> connect(operation_options) {
            owner_.connect_entered_.notify();
            co_await owner_.resume_connect_.wait();
            throw std::runtime_error("dial failed");
        }

        [[nodiscard]] task<void> join() {
            EXPECT_TRUE(owner_.loop_.worker().is_current());
            worker_signal next_turn(owner_.loop_.worker());
            if (!owner_.loop_.defer_cleanup([&next_turn] {
                next_turn.notify();
            })) {
                throw std::logic_error("could not schedule backend join");
            }
            co_await next_turn.wait();
            ++owner_.join_calls_;
            if (owner_.fail_join_) {
                throw std::runtime_error("join failed");
            }
            co_return;
        }

        [[nodiscard]] task<void> join_after_operations() {
            EXPECT_TRUE(owner_.loop_.worker().is_current());
            ++owner_.after_operations_calls_;
            co_return;
        }

        void close_now() noexcept {
            EXPECT_TRUE(owner_.loop_.worker().is_current());
            ++owner_.close_now_calls_;
        }

        lifecycle_mock_owner& owner_;
    };

    [[nodiscard]] static std::shared_ptr<lifecycle_mock_owner> create(event_loop_ref loop) {
        auto owner = std::make_shared<lifecycle_mock_owner>(std::move(loop));
        owner->init_lifecycle();
        return owner;
    }

    explicit lifecycle_mock_owner(event_loop_ref loop) :
        loop_(std::move(loop)),
        connect_entered_(loop_.worker()),
        resume_connect_(loop_.worker()),
        backend_(*this) {}

    void init_lifecycle(client_phase initial = client_phase::fresh) {
        lifecycle_.emplace(*this, loop_, initial);
    }

    [[nodiscard]] bool has_lifecycle() const noexcept {
        return lifecycle_.has_value();
    }

    [[nodiscard]] backend_type& backend() noexcept {
        return backend_;
    }

    [[nodiscard]] client_lifecycle<lifecycle_mock_owner>& lifecycle() noexcept {
        return *lifecycle_;
    }

    [[nodiscard]] const worker_ref& worker() const noexcept {
        return loop_.worker();
    }
    [[nodiscard]] auto wait_for_connect() {
        return connect_entered_.wait();
    }
    void fail_connect() {
        resume_connect_.notify();
    }

    std::atomic<int> close_now_calls_{0};
    std::atomic<int> join_calls_{0};
    std::atomic<int> after_operations_calls_{0};
    bool fail_join_{false};

private:
    friend class client_lifecycle<lifecycle_mock_owner>;

    event_loop_ref loop_;
    worker_signal connect_entered_;
    worker_signal resume_connect_;
    backend_type backend_;
    std::optional<client_lifecycle<lifecycle_mock_owner>> lifecycle_;
};

enum class close_path : std::uint8_t { serial,
    connect_only,
    foreign_request,
    concurrent_shutdown };

[[nodiscard]] task<void> expect_join_failure(lifecycle_mock_owner& owner) {
    try {
        co_await owner.lifecycle().shutdown();
        ADD_FAILURE() << "backend join unexpectedly succeeded";
    } catch (const std::runtime_error& error) {
        EXPECT_STREQ(error.what(), "join failed");
    }
}

[[nodiscard]] task<void> release_failed_dial(lifecycle_mock_owner& owner, close_path path) {
    co_await owner.wait_for_connect();
    owner.fail_connect();
    if (path == close_path::foreign_request) {
        // The Worker resumes the dial before it processes the foreign close
        // callback, but the foreign thread has already claimed closing.
        std::thread requester([&owner] {
            owner.lifecycle().request_stop();
        });
        requester.join();
    } else if (path == close_path::concurrent_shutdown) {
        co_await expect_join_failure(owner);
    }
}

[[nodiscard]] task<void> retain_cold_payload(std::shared_ptr<int> payload) {
    ADD_FAILURE() << "cold lifecycle operation unexpectedly ran: " << *payload;
    co_return;
}

[[nodiscard]] task<void> observe_failed_connect(lifecycle_mock_owner& owner, close_path path) {
    struct cleanup_observation final {
        lifecycle_mock_owner& owner_;
        std::weak_ptr<int> cold_payload_;
        bool expired_after_backend_and_cold_frame_{false};

        void expire() noexcept {
            EXPECT_TRUE(owner_.worker().is_current());
            expired_after_backend_and_cold_frame_ = owner_.join_calls_.load(std::memory_order_relaxed) == 1 && cold_payload_.expired();
        }
    };
    auto payload = std::make_shared<int>(42);
    cleanup_observation observation{owner, payload};
    auto& lifecycle = owner.lifecycle();
    capability_registration<&cleanup_observation::expire> capability(lifecycle.capability_scope(), observation);
    auto cold = capability.attach(retain_cold_payload(std::move(payload)));
    task_group control(owner.worker());
    control.spawn(release_failed_dial(owner, path));
    try {
        co_await lifecycle.connect();
        ADD_FAILURE() << "dial unexpectedly succeeded";
    } catch (const std::runtime_error& error) {
        EXPECT_STREQ(error.what(), "dial failed");
    }
    EXPECT_TRUE(lifecycle.token().stop_requested());
    EXPECT_FALSE(cold.valid());
    EXPECT_TRUE(observation.expired_after_backend_and_cold_frame_);
    EXPECT_THROW(capability.require_active(), std::logic_error);
    if (!owner.fail_join_) {
        co_await lifecycle.shutdown();
    } else if (path == close_path::serial) {
        co_await expect_join_failure(owner);
    }
    co_await control.join();
    EXPECT_EQ(owner.close_now_calls_.load(std::memory_order_relaxed), 1);
    EXPECT_EQ(owner.join_calls_.load(std::memory_order_relaxed), 1);
}

}  // namespace ruvia::test::runtime_worker_lifecycle_tests

TEST(Ruvia, worker_attachment_concurrent_retirement_and_current_lookup) {
    asio::io_context idle_io;
    ruvia::event_loop_attachment idle_attachment(idle_io, {.queue_capacity_ = 4, .blocking_pool_ = nullptr});
    asio::io_context reader_io;
    ruvia::event_loop_attachment reader_attachment(reader_io, {.queue_capacity_ = 8, .blocking_pool_ = nullptr});
    const auto reader_loop = reader_attachment.loop();
    const auto reader_id = reader_loop.worker().id();
    asio::io_context nested_io;
    ruvia::event_loop_attachment nested_attachment(nested_io, {.queue_capacity_ = 4, .blocking_pool_ = nullptr});
    EXPECT_FALSE(ruvia::worker_ref::current().valid());
    std::atomic<bool> churn_done{false};
    std::atomic<bool> lookup_ok{true};

    std::jthread churn_thread([&churn_done, &lookup_ok] {
        for (int iteration = 0; iteration < 80; ++iteration) {
            asio::io_context peer_io;
            ruvia::event_loop_attachment peer_attachment(peer_io, {.queue_capacity_ = 4, .blocking_pool_ = nullptr});
            const auto peer_loop = peer_attachment.loop();
            const auto peer_id = peer_loop.worker().id();
            asio::post(peer_io, [&peer_attachment, peer_id, &lookup_ok] {
                const auto current = ruvia::worker_ref::current();
                if (!current.valid() || current.id() != peer_id) {
                    lookup_ok.store(false, std::memory_order_relaxed);
                }
                peer_attachment.request_stop();
            });
            peer_attachment.run();
        }
        churn_done.store(true, std::memory_order_release);
    });

    int reader_iterations = 0;
    while (!churn_done.load(std::memory_order_acquire) || reader_iterations < 16) {
        ++reader_iterations;
        asio::post(reader_io, [reader_id, &lookup_ok, &reader_attachment, &nested_attachment] {
            const auto current = ruvia::worker_ref::current();
            if (!current.valid() || current.id() != reader_id) {
                lookup_ok.store(false, std::memory_order_relaxed);
            }
            {
                const ruvia::event_loop_runner_guard same_worker(reader_attachment);
                if (ruvia::worker_ref::current().id() != reader_id) {
                    lookup_ok.store(false, std::memory_order_relaxed);
                }
            }
            bool foreign_worker_rejected = false;
            try {
                ruvia::event_loop_runner_guard nested_guard(nested_attachment);
                static_cast<void>(nested_guard);
            } catch (const std::logic_error&) {
                foreign_worker_rejected = true;
            }
            if (!foreign_worker_rejected || ruvia::worker_ref::current().id() != reader_id) {
                lookup_ok.store(false, std::memory_order_relaxed);
            }
        });
        {
            const ruvia::event_loop_runner_guard reader_guard(reader_attachment);
            reader_io.run_one();
        }
    }
    churn_thread.join();
    nested_attachment.request_stop();
    nested_attachment.run();
    reader_attachment.request_stop();
    reader_attachment.run();
    EXPECT_TRUE(lookup_ok.load(std::memory_order_acquire));
    EXPECT_FALSE(ruvia::worker_ref::current().valid());
    idle_attachment.request_stop();
    idle_attachment.run();
}

TEST(Ruvia, retired_attachment_guard_leaves_replacement_worker_current) {
    asio::io_context io;
    ruvia::event_loop_attachment original(io, {.blocking_pool_ = nullptr});
    auto original_runner = std::optional<ruvia::event_loop_runner_guard>(std::in_place, original);
    original.request_stop();
    original.run();
    ASSERT_FALSE(original.valid());

    io.restart();
    ruvia::event_loop_attachment replacement(io, {.blocking_pool_ = nullptr});
    const auto loop = replacement.loop();
    {
        const ruvia::event_loop_runner_guard runner(replacement);
        original_runner.reset();
        EXPECT_EQ(ruvia::worker_ref::current().id(), loop.worker().id());
        EXPECT_TRUE(loop.worker().is_current());
    }
    EXPECT_FALSE(ruvia::worker_ref::current().valid());
    replacement.request_stop();
    replacement.run();
}

TEST(Ruvia, client_lifecycle_foreign_stop_closes_initially_connected_idle_backend) {
    using ruvia::test::runtime_worker_lifecycle_tests::lifecycle_mock_owner;
    asio::io_context io;
    ruvia::event_loop_attachment attachment(io, {.blocking_pool_ = nullptr});
    const auto owner = std::make_shared<lifecycle_mock_owner>(attachment.loop());
    owner->init_lifecycle(ruvia::client_phase::connected);

    auto& lifecycle = owner->lifecycle();
    lifecycle.request_stop();
    lifecycle.request_stop();
    EXPECT_TRUE(lifecycle.token().stop_requested());
    EXPECT_EQ(owner->close_now_calls_.load(), 0);
    attachment.request_stop();
    attachment.run();
    EXPECT_FALSE(lifecycle.capability_scope().active());
    EXPECT_EQ(owner->close_now_calls_.load(), 1);
    EXPECT_EQ(owner->join_calls_.load(), 1);
    EXPECT_EQ(owner->after_operations_calls_.load(), 1);
}

TEST(Ruvia, client_lifecycle_fresh_scope_handoff_races_foreign_stop) {
    using ruvia::test::runtime_worker_lifecycle_tests::lifecycle_mock_owner;
    using ruvia::test::runtime_worker_lifecycle_tests::retain_cold_payload;
    ruvia::worker_pool loops({.loop_count_ = 1, .queue_capacity_ = 8, .blocking_pool_ = nullptr});
    const auto loop = loops.loop(0);
    loops.start();
    const auto exercise = [](lifecycle_mock_owner& owner, std::barrier<>& begin) -> ruvia::task<void> {
        begin.arrive_and_wait();
        auto& lifecycle = owner.lifecycle();
        auto payload = std::make_shared<int>(42);
        const std::weak_ptr<int> lifetime(payload);
        auto cold = lifecycle.capability_scope().attach(retain_cold_payload(std::move(payload)));
        co_await lifecycle.shutdown();
        EXPECT_FALSE(cold.valid());
        EXPECT_TRUE(lifetime.expired());
        EXPECT_FALSE(lifecycle.capability_scope().active());
    };
    for (int iteration = 0; iteration < 32; ++iteration) {
        const auto owner = lifecycle_mock_owner::create(loop);
        std::barrier<> begin(2);
        auto root = loop.submit(exercise(*owner, begin)).take_value();
        begin.arrive_and_wait();
        owner->lifecycle().request_stop();
        std::move(root).take_value();
        EXPECT_TRUE(owner->lifecycle().token().stop_requested());
        EXPECT_LE(owner->close_now_calls_.load(), 1);
        EXPECT_EQ(owner->join_calls_.load(), owner->close_now_calls_.load());
        EXPECT_EQ(owner->after_operations_calls_.load(), owner->close_now_calls_.load());
    }
    loops.join();
}

TEST(Ruvia, client_lifecycle_connect_failure_concurrently_with_request_stop) {
    using ruvia::test::runtime_worker_lifecycle_tests::close_path;
    using ruvia::test::runtime_worker_lifecycle_tests::lifecycle_mock_owner;
    using ruvia::test::runtime_worker_lifecycle_tests::observe_failed_connect;

    ruvia::worker_pool loops({.loop_count_ = 1, .queue_capacity_ = 8});
    const auto loop = loops.loop(0);
    loops.start();
    for (const auto path : {close_path::serial, close_path::foreign_request}) {
        SCOPED_TRACE(static_cast<int>(path));
        const auto owner = lifecycle_mock_owner::create(loop);
        loop.submit(observe_failed_connect(*owner, path)).take_value().take_value();
    }

    loops.request_stop();
    loops.join();
}

TEST(Ruvia, client_lifecycle_connect_and_shutdown_preserve_their_failures) {
    using ruvia::test::runtime_worker_lifecycle_tests::close_path;
    using ruvia::test::runtime_worker_lifecycle_tests::lifecycle_mock_owner;
    using ruvia::test::runtime_worker_lifecycle_tests::observe_failed_connect;

    ruvia::worker_pool loops({.loop_count_ = 1, .queue_capacity_ = 8});
    const auto loop = loops.loop(0);
    loops.start();

    for (const auto path : {close_path::serial, close_path::connect_only, close_path::concurrent_shutdown}) {
        SCOPED_TRACE(static_cast<int>(path));
        auto owner = lifecycle_mock_owner::create(loop);
        owner->fail_join_ = true;
        loop.submit(observe_failed_connect(*owner, path)).take_value().take_value();
        owner.reset();
        EXPECT_TRUE(loop.worker().accepting());
    }
    loops.join();
}

TEST(Ruvia, client_lifecycle_bind_stop_failure_retires_unpublished_owner) {
    using ruvia::test::runtime_worker_lifecycle_tests::lifecycle_mock_owner;
    for (const bool already_retired : {false, true}) {
        SCOPED_TRACE(already_retired);
        asio::io_context io;
        ruvia::event_loop_attachment attachment(io, {.blocking_pool_ = nullptr});
        const auto owner = std::make_shared<lifecycle_mock_owner>(attachment.loop());
        attachment.request_stop();
        if (already_retired) {
            attachment.run();
        }
        if (already_retired) {
            EXPECT_THROW(owner->init_lifecycle(), std::invalid_argument);
        } else {
            EXPECT_THROW(owner->init_lifecycle(), std::runtime_error);
        }
        EXPECT_FALSE(owner->has_lifecycle());
        if (!already_retired) {
            attachment.run();
        }
        EXPECT_EQ(owner->close_now_calls_.load(std::memory_order_relaxed), already_retired ? 0 : 1);
        EXPECT_EQ(owner->join_calls_.load(std::memory_order_relaxed), 0);
    }

    auto detached_io = std::make_unique<asio::io_context>();
    ruvia::event_loop_attachment detached_attachment(*detached_io, {.blocking_pool_ = nullptr});
    const auto detached_owner = lifecycle_mock_owner::create(detached_attachment.loop());
    detached_io.reset();
    EXPECT_FALSE(detached_attachment.valid());
    detached_owner->lifecycle().request_stop();
    EXPECT_FALSE(detached_owner->lifecycle().capability_scope().active());

    auto destroyed_fresh_io = std::make_unique<asio::io_context>();
    ruvia::event_loop_attachment destroyed_fresh_attachment(*destroyed_fresh_io, {.blocking_pool_ = nullptr});
    auto destroyed_fresh_owner = lifecycle_mock_owner::create(destroyed_fresh_attachment.loop());
    destroyed_fresh_io.reset();
    destroyed_fresh_owner.reset();
}

TEST(Ruvia, event_loop_pool_retires_abandoned_root_cleanup_before_join_returns) {
    struct deferred_cleanup_guard final {
        ruvia::event_loop_ref loop_;
        std::atomic<bool>* cleanup_ran_;
        bool armed_{true};

        deferred_cleanup_guard(ruvia::event_loop_ref loop, std::atomic<bool>& cleanup_ran) noexcept :
            loop_(std::move(loop)),
            cleanup_ran_(&cleanup_ran) {}
        deferred_cleanup_guard(deferred_cleanup_guard&& other) noexcept :
            loop_(std::move(other.loop_)),
            cleanup_ran_(other.cleanup_ran_),
            armed_(std::exchange(other.armed_, false)) {}
        deferred_cleanup_guard& operator=(deferred_cleanup_guard&&) = delete;
        ~deferred_cleanup_guard() {
            if (armed_) {
                EXPECT_TRUE(loop_.defer_cleanup([ran = cleanup_ran_] {
                    ran->store(true, std::memory_order_release);
                }));
            }
        }
    };

    const auto make_result = [](ruvia::event_loop_ref loop, std::atomic<bool>& ran, std::promise<void>& started) -> ruvia::task<deferred_cleanup_guard> {
        started.set_value();
        const auto worker = loop.worker();
        (void)co_await ruvia::sleep_for(worker, std::chrono::milliseconds(10));
        co_return deferred_cleanup_guard(std::move(loop), ran);
    };

    std::atomic<bool> cleanup_ran{false};
    std::promise<void> started;
    auto started_future = started.get_future();
    ruvia::worker_pool pool({.loop_count_ = 1, .queue_capacity_ = 8, .blocking_pool_ = nullptr});
    {
        const auto loop = pool.loop(0);
        auto abandoned = loop.submit(make_result(loop, cleanup_ran, started)).take_value();
        (void)abandoned;
        pool.start();
        started_future.get();
    }
    pool.request_stop();
    pool.join();
    EXPECT_TRUE(cleanup_ran.load(std::memory_order_acquire));
}

TEST(Ruvia, client_lifecycle_caller_shutdown_failure_does_not_stop_shared_pool) {
    using ruvia::test::runtime_worker_lifecycle_tests::lifecycle_mock_owner;

    ruvia::worker_pool loops({.loop_count_ = 1, .queue_capacity_ = 8});
    const auto loop = loops.loop(0);
    auto owner = lifecycle_mock_owner::create(loop);
    owner->fail_join_ = true;
    loops.start();

    EXPECT_THROW(loop.submit(owner->lifecycle().shutdown()).take_value().take_value(), std::runtime_error);
    owner.reset();

    const auto next_task = []() -> ruvia::task<int> {
        co_return 42;
    };
    const int next_value = loop.submit(next_task()).take_value().take_value();
    EXPECT_EQ(next_value, 42);

    loops.request_stop();
    loops.join();
}

TEST(Ruvia, event_loop_attachment_pre_run_destruction_reclaims_cold_work_without_terminating) {
    auto cold_capture = std::make_shared<int>(11);
    auto stop_capture = std::make_shared<int>(22);
    const std::weak_ptr weak_cold = cold_capture;
    const std::weak_ptr weak_stop = stop_capture;
    std::optional<ruvia::event_loop_stop_registration> stop_reg;
    {
        auto io = std::make_unique<asio::io_context>();
        ruvia::event_loop_attachment attachment(*io, {.blocking_pool_ = nullptr});
        const auto loop = attachment.loop();
        stop_reg.emplace(loop.on_stop([owned = std::move(stop_capture)]() -> ruvia::task<void> {
            static_cast<void>(owned);
            co_return;
        }));
        const auto cold_coro = [](std::shared_ptr<int> owned) -> ruvia::task<int> {
            co_return *owned;
        };
        auto cold_root = loop.submit(cold_coro(std::move(cold_capture))).take_value();
        static_cast<void>(cold_root);
    }
    EXPECT_TRUE(weak_cold.expired());
    EXPECT_TRUE(weak_stop.expired());
    EXPECT_FALSE(stop_reg->registered());
}

TEST(Ruvia, event_loop_on_stop_distinguishes_draining_from_retired_before_checking_callback) {
    asio::io_context io;
    ruvia::event_loop_attachment attachment(io, {.blocking_pool_ = nullptr});
    const auto loop = attachment.loop();
    using stop_callback_type = ruvia::task<void> (*)();
    const stop_callback_type empty_callback = nullptr;
    const auto callback = []() -> ruvia::task<void> {
        ADD_FAILURE() << "stop callback registered too late";
        co_return;
    };

    attachment.request_stop();
    ASSERT_TRUE(loop.valid());
    EXPECT_THROW((void)loop.on_stop(empty_callback), std::invalid_argument);
    EXPECT_THROW((void)loop.on_stop(callback), std::runtime_error);

    attachment.run();
    ASSERT_FALSE(loop.valid());
    EXPECT_THROW((void)loop.on_stop(callback), std::logic_error);
    try {
        (void)loop.on_stop(empty_callback);
        ADD_FAILURE() << "retired loop accepted a stop callback";
    } catch (const std::invalid_argument&) {
        ADD_FAILURE() << "retired loop checked callback validity before loop validity";
    } catch (const std::logic_error&) {
    }
}

TEST(Ruvia, root_task_await_resumes_on_caller_worker_and_rejects_sync_wait_on_workers) {
    ruvia::worker_pool loops({.loop_count_ = 2, .queue_capacity_ = 8});
    loops.start();
    const auto caller = loops.loop(0);
    const auto worker_loop = loops.loop(1);

    const auto sync_wait_coro = [](const ruvia::event_loop_ref& caller_loop, const ruvia::event_loop_ref& other_loop) -> ruvia::task<void> {
        auto same_worker_root = caller_loop.submit([]() -> ruvia::task<int> {
            co_return 12;
        }())
                                    .take_value();
        auto other_worker_root = other_loop.submit([]() -> ruvia::task<int> {
            co_return 34;
        }())
                                     .take_value();

        EXPECT_THROW(same_worker_root.wait(), std::logic_error);
        EXPECT_THROW(static_cast<void>(same_worker_root.wait_for(std::chrono::milliseconds(1))), std::logic_error);
        EXPECT_THROW(other_worker_root.wait(), std::logic_error);
        EXPECT_THROW(static_cast<void>(other_worker_root.wait_for(std::chrono::milliseconds(1))), std::logic_error);

        const int value = co_await std::move(other_worker_root).await(caller_loop.worker());
        EXPECT_EQ(value, 34);
        EXPECT_TRUE(caller_loop.worker().is_current());

        const int first_value = co_await std::move(same_worker_root).await(caller_loop.worker());
        EXPECT_EQ(first_value, 12);

        auto ready_root = caller_loop.submit([]() -> ruvia::task<int> {
            co_return 56;
        }())
                              .take_value();
        while (!ready_root.ready()) {
            static_cast<void>(co_await ruvia::sleep_for(caller_loop.worker(), std::chrono::milliseconds(1)));
        }
        EXPECT_EQ(std::move(ready_root).take_value(), 56);
    };
    auto sync_wait_rejected = caller.submit(sync_wait_coro(caller, worker_loop)).take_value();
    std::move(sync_wait_rejected).take_value();

    const auto failing_coro = [](const ruvia::event_loop_ref& caller_loop, const ruvia::event_loop_ref& other_loop) -> ruvia::task<void> {
        auto remote = other_loop.submit([]() -> ruvia::task<int> {
            throw std::runtime_error("remote failure");
            co_return 0;
        }())
                          .take_value();
        EXPECT_THROW(static_cast<void>(co_await std::move(remote).await(caller_loop.worker())), std::runtime_error);
    };
    auto failing = caller.submit(failing_coro(caller, worker_loop)).take_value();
    std::move(failing).take_value();

    loops.join();
}

TEST(Ruvia, defer_cleanup_null_callable_checks_and_client_lifecycle_unrun_attachment_unwind) {
    using ruvia::test::runtime_worker_lifecycle_tests::lifecycle_mock_owner;
    static_assert(ruvia::client_lifecycle_owner<lifecycle_mock_owner>);
    static_assert(!ruvia::client_lifecycle_owner<int>);
    static_assert(!ruvia::client_lifecycle_owner<void>);
    static_assert(!std::is_move_constructible_v<ruvia::client_lifecycle<lifecycle_mock_owner>>);
    static_assert(!std::is_move_assignable_v<ruvia::client_lifecycle<lifecycle_mock_owner>>);

    // defer_cleanup synchronously rejects all empty callable forms even on an invalid/retired event_loop_ref.
    void (*null_fn_ptr)() = nullptr;
    const std::function<void()> null_std_fn{};
    const ruvia::function_ref<void()> null_fn_ref{};
    const ruvia::event_loop_ref retired_loop{};
    EXPECT_THROW((void)retired_loop.defer_cleanup(null_fn_ptr), std::invalid_argument);
    EXPECT_THROW((void)retired_loop.defer_cleanup(null_std_fn), std::invalid_argument);
    EXPECT_THROW((void)retired_loop.defer_cleanup(null_fn_ref), std::invalid_argument);
    EXPECT_THROW((void)retired_loop.defer_cleanup(ruvia::move_only_function<void() const>{}), std::invalid_argument);
    EXPECT_THROW((void)retired_loop.defer_cleanup(ruvia::move_only_function<void() noexcept>{}), std::invalid_argument);

    {
        asio::io_context io;
        ruvia::event_loop_attachment attachment(io, {.blocking_pool_ = nullptr});
        const auto loop = attachment.loop();
        EXPECT_THROW((void)loop.defer_cleanup(null_fn_ptr), std::invalid_argument);
        EXPECT_THROW((void)loop.defer_cleanup(null_std_fn), std::invalid_argument);
        EXPECT_THROW((void)loop.defer_cleanup(null_fn_ref), std::invalid_argument);
        EXPECT_THROW((void)loop.defer_cleanup(ruvia::move_only_function<void() const>{}), std::invalid_argument);
        EXPECT_THROW((void)loop.defer_cleanup(ruvia::move_only_function<void() noexcept>{}), std::invalid_argument);

        // client_lifecycle rejects connecting/closing initial phases and invalid event_loop_ref.
        const auto bad_phase_owner = std::make_shared<lifecycle_mock_owner>(loop);
        EXPECT_THROW((void)ruvia::client_lifecycle<lifecycle_mock_owner>::require_loop(ruvia::event_loop_ref{}), std::invalid_argument);
        EXPECT_THROW((void)ruvia::client_lifecycle<lifecycle_mock_owner>(*bad_phase_owner, retired_loop), std::invalid_argument);
        EXPECT_THROW(bad_phase_owner->init_lifecycle(ruvia::client_phase::connecting), std::invalid_argument);
        EXPECT_THROW(bad_phase_owner->init_lifecycle(ruvia::client_phase::closing), std::invalid_argument);
    }

    // An unexposed fresh client needs no worker turn when setup unwinds.
    bool unwound = false;
    try {
        asio::io_context io;
        ruvia::event_loop_attachment attachment(io, {.blocking_pool_ = nullptr});
        const auto owner = lifecycle_mock_owner::create(attachment.loop());
        owner->lifecycle().request_stop();
        throw std::runtime_error("configuration failure before attachment.run()");
    } catch (const std::runtime_error&) {
        unwound = true;
    }
    EXPECT_TRUE(unwound);
}

TEST(Ruvia, worker_runtime_async_join_races_safely_with_concurrent_sync_join_and_destruction) {
    ruvia::worker_pool pool({.loop_count_ = 1});
    pool.start();
    const auto caller = pool.loop(0);

    for (int iteration = 0; iteration < 24; ++iteration) {
        std::promise<void> in_shutdown;
        auto in_shutdown_future = in_shutdown.get_future();
        std::promise<void> allow_exit;
        const auto allow_exit_shared = allow_exit.get_future().share();

        auto runtime = std::make_unique<ruvia::worker_runtime>();
        runtime->configure({
            .startup_ =
                [raw = runtime.get()] {
            raw->mark_ready();
        },
            .shutdown_ = [&]() noexcept {
            in_shutdown.set_value();
            (void)allow_exit_shared.wait_for(std::chrono::seconds(5));
        },
        });
        ASSERT_TRUE(runtime->start());
        ASSERT_TRUE(runtime->wait_until_ready());

        bool async_joined = false;
        const auto join_coro = [](ruvia::worker_runtime* rt, const ruvia::event_loop_ref& caller_loop, bool& done) -> ruvia::task<void> {
            co_await rt->async_join(caller_loop.worker());
            done = true;
        };
        auto root = caller.submit(join_coro(runtime.get(), caller, async_joined)).take_value();
        ASSERT_EQ(in_shutdown_future.wait_for(std::chrono::seconds(5)), std::future_status::ready);

        // Another thread synchronously joins and immediately destroys worker_runtime while async_join's helper finishes.
        std::jthread destroyer([owned = std::move(runtime)]() mutable {
            owned->join();
            owned.reset();
        });
        allow_exit.set_value();
        destroyer.join();
        std::move(root).take_value();
        EXPECT_TRUE(async_joined);
    }

    pool.join();
}

TEST(Ruvia, worker_runtime_join_waits_for_foreign_failure_hook) {
    struct host_state final {
        std::atomic<int> sentinel_{0x123456};
        ~host_state() {
            sentinel_.store(0, std::memory_order_release);
        }
    };
    auto host = std::make_unique<host_state>();
    std::promise<void> entered_hook;
    auto entered_future = entered_hook.get_future();
    std::promise<void> release_hook;
    auto release_future = release_hook.get_future();
    std::atomic_bool hook_saw_live_host{false};

    ruvia::worker_runtime runtime;
    runtime.configure({
        .startup_ =
            [&runtime] {
        runtime.mark_ready();
    },
        .failure_ = [raw_host = host.get(), &entered_hook, &release_future, &hook_saw_live_host](std::exception_ptr) noexcept {
        entered_hook.set_value();
        (void)release_future.wait_for(std::chrono::seconds(5));
        hook_saw_live_host.store(raw_host->sentinel_.load(std::memory_order_acquire) == 0x123456, std::memory_order_release);
    },
    });
    ASSERT_TRUE(runtime.start());
    ASSERT_TRUE(runtime.wait_until_ready());

    std::jthread reporter([&runtime] {
        (void)runtime.fail(std::make_exception_ptr(std::runtime_error("foreign failure")));
    });
    ASSERT_EQ(entered_future.wait_for(std::chrono::seconds(5)), std::future_status::ready);

    std::atomic_bool join_returned{false};
    std::jthread joiner([&runtime, &join_returned] {
        runtime.join();
        join_returned.store(true, std::memory_order_release);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_FALSE(join_returned.load(std::memory_order_acquire));

    release_hook.set_value();
    joiner.join();
    host.reset();
    reporter.join();
    EXPECT_TRUE(join_returned.load(std::memory_order_acquire));
    EXPECT_TRUE(hook_saw_live_host.load(std::memory_order_acquire));
}

TEST(Ruvia, worker_runtime_async_join_concurrent_callers_resume_on_bound_workers) {
    constexpr std::size_t caller_count = 4;
    ruvia::worker_pool pool({.loop_count_ = caller_count});
    pool.start();

    for (int iteration = 0; iteration < 16; ++iteration) {
        const bool started = (iteration % 2) == 1;
        SCOPED_TRACE(iteration);
        ruvia::worker_runtime target;
        target.configure({.startup_ = [&target] {
            target.mark_ready();
        }});
        if (started) {
            ASSERT_TRUE(target.start());
            ASSERT_TRUE(target.wait_until_ready());
        }

        std::barrier<> race_start(static_cast<std::ptrdiff_t>(caller_count));
        std::array<bool, caller_count> resumed_on_caller{};
        std::array<ruvia::worker_runtime_state, caller_count> states_after{};
        std::vector<ruvia::root_task<void>> roots;
        roots.reserve(caller_count);

        const auto join_coro = [](ruvia::worker_runtime& rt, ruvia::worker_ref caller_worker, std::barrier<>& barrier, bool& resumed_out, ruvia::worker_runtime_state& state_out) -> ruvia::task<void> {
            barrier.arrive_and_wait();
            co_await rt.async_join(caller_worker);
            resumed_out = ruvia::worker_ref::current().valid() && ruvia::worker_ref::current().id() == caller_worker.id();
            state_out = rt.state();
        };

        for (std::size_t i = 0; i < caller_count; ++i) {
            const auto caller = pool.loop(i);
            roots.push_back(caller.submit(join_coro(target, caller.worker(), race_start, resumed_on_caller[i], states_after[i])).take_value());
        }
        for (auto& root : roots) {
            std::move(root).take_value();
        }
        for (std::size_t i = 0; i < caller_count; ++i) {
            EXPECT_TRUE(resumed_on_caller[i]);
            EXPECT_EQ(states_after[i], ruvia::worker_runtime_state::stopped);
        }
    }

    pool.join();
}
