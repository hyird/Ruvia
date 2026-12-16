#include "ruvia/blocking_pool.h"

#include <array>
#include <atomic>
#include <chrono>
#include <concepts>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <functional>
#include <future>
#include <limits>
#include <memory>
#include <optional>
#include <semaphore>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>

#include <asio/io_context.hpp>
#include <asio/post.hpp>
#include <gtest/gtest.h>

#include "ruvia/asio_bridge.h"
#include "ruvia/function_ref.h"
#include "ruvia/move_only_function.h"
#include "ruvia/operation_options.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_pool.h"
#include "worker_task_fixture.h"

namespace ruvia::test::blocking_pool_tests {

template <typename value_type>
concept separated_blocking_result_access = requires(blocking_result<value_type>& result, const blocking_result<value_type>& constant) {
    { result.value() } -> std::same_as<std::conditional_t<std::is_void_v<value_type>, void, std::add_lvalue_reference_t<const value_type>>>;
    { constant.value() } -> std::same_as<std::conditional_t<std::is_void_v<value_type>, void, std::add_lvalue_reference_t<const value_type>>>;
    { std::move(result).take_value() } -> std::same_as<value_type>;
} && (!requires(blocking_result<value_type>& result) { result.take_value(); }) && (!requires(blocking_result<value_type>& result) { std::move(result).value(); }) && (!requires(const blocking_result<value_type>& result) { std::move(result).value(); }) && (!requires(const blocking_result<value_type>& result) { std::move(result).take_value(); });

static_assert(separated_blocking_result_access<int>);
static_assert(separated_blocking_result_access<void>);
static_assert(separated_blocking_result_access<std::unique_ptr<int>>);

template <typename result_type>
concept borrows_as_double = requires(const result_type& result) { result.template value<double>(); };
static_assert(!borrows_as_double<blocking_result<int>>);
static_assert(!borrows_as_double<ruvia::delivery_result<int, post_status, post_status::accepted, int>>);

struct yielding_result final {
    explicit yielding_result(int value) noexcept :
        value_(value) {}

    yielding_result(const yielding_result&) = delete;
    yielding_result& operator=(const yielding_result&) = delete;
    yielding_result(yielding_result&& other) noexcept :
        value_(std::exchange(other.value_, -1)) {
        // Moving a user result may yield while completion and suspension race.
        std::this_thread::yield();
    }

    int value_;
};

struct receiver_move_failure final {
    explicit receiver_move_failure(std::thread::id receiver) noexcept :
        receiver_(receiver) {}
    receiver_move_failure(const receiver_move_failure&) = delete;
    receiver_move_failure(receiver_move_failure&& other) :
        receiver_(other.receiver_) {
        if (std::this_thread::get_id() == receiver_) {
            throw std::runtime_error("receiver move failed");
        }
    }
    std::thread::id receiver_;
};

task<void> exercise_receiver_move_failure(worker_ref worker, bool& success) {
    const auto receiver = std::this_thread::get_id();
    auto result = co_await run_blocking(worker, [receiver] {
        return receiver_move_failure(receiver);
    });
    if (result.status() != blocking_status::failed || !result.failed()) {
        co_return;
    }
    try {
        static_cast<void>(std::move(result).take_value());
    } catch (const std::runtime_error&) {
        success = true;
    }
}

struct delivery_move_error final : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct delivery_move_failure final {
    explicit delivery_move_failure(const std::atomic_bool& armed) noexcept :
        armed_(armed) {}

    delivery_move_failure(delivery_move_failure&& other) :
        armed_(other.armed_) {
        if (armed_.load(std::memory_order_relaxed)) {
            throw delivery_move_error("blocking result delivery");
        }
    }

private:
    const std::atomic_bool& armed_;
};

task<void> exercise_delivery_move_failure(worker_ref worker) {
    std::atomic_bool armed{false};
    const auto arm = [](std::atomic_bool* flag) noexcept {
        flag->store(true, std::memory_order_relaxed);
    };
    // The callable owns the trigger until its captured state is destroyed.
    // Producing the result succeeds; moving it during delivery does not.
    auto result = co_await run_blocking(worker, [trigger = std::unique_ptr<std::atomic_bool, decltype(arm)>(&armed, arm)] {
        return delivery_move_failure(*trigger);
    });
    EXPECT_EQ(result.status(), blocking_status::failed);
    EXPECT_THROW((void)std::move(result).take_value(), delivery_move_error);
}

task<void> exercise_completion_during_suspend(worker_ref worker, bool& success) {
    for (int value = 0; value < 1024; ++value) {
        auto result = co_await run_blocking(worker, [value] {
            return yielding_result(value);
        });
        const auto& const_result = result;
        if (!result.completed() || const_result.value().value_ != value || result.value().value_ != value || std::move(result).take_value().value_ != value) {
            co_return;
        }
    }
    success = true;
}

using ruvia::blocking_pool;
using ruvia::blocking_pool_options;
// The destructor runs after blocking_pool::impl_type::run() returns, while
// the native thread is still the pool thread for join-rejection purposes.
struct blocking_pool_tls_join_probe final {
    blocking_pool* pool_{nullptr};
    std::atomic<bool>* rejected_{nullptr};

    ~blocking_pool_tls_join_probe() noexcept {
        try {
            pool_->join();
        } catch (const std::logic_error&) {
            rejected_->store(true, std::memory_order_release);
        }
    }
};

[[nodiscard]] bool blocking_pool_defaults_are_bounded_by_cpu_policy() {
    blocking_pool pool;
    const bool valid = pool.thread_count() >= 2 && pool.thread_count() <= 8 && pool.queue_capacity() == pool.thread_count() * 64;
    pool.request_stop();
    pool.join();
    return valid;
}
using ruvia::blocking_status;
using ruvia::post_status;
using ruvia::task;
using ruvia::worker_ref;

// A task the pool runs on its own thread: it reports that it started, then
// holds its thread until the test releases it.
struct thread_gate final {
    std::binary_semaphore started_{0};
    std::binary_semaphore release_{0};

    void occupy(blocking_pool& pool) {
        const auto submitted = pool.post([this] {
            started_.release();
            release_.acquire();
        });
        if (submitted != post_status::accepted) {
            std::terminate();
        }
        started_.acquire();
    }
};

struct reentrant_discard_state final {
    blocking_pool* pool_{nullptr};
    std::atomic_int destroyed_{0};
    std::atomic_int ran_{0};
    std::atomic_int rejected_{0};
};

struct reentrant_discarded_task final {
    reentrant_discard_state* state_{nullptr};

    explicit reentrant_discarded_task(reentrant_discard_state& state_value) :
        state_(&state_value) {}
    reentrant_discarded_task(const reentrant_discarded_task&) = delete;
    reentrant_discarded_task& operator=(const reentrant_discarded_task&) = delete;
    reentrant_discarded_task(reentrant_discarded_task&& other) noexcept :
        state_(std::exchange(other.state_, nullptr)) {}

    ~reentrant_discarded_task() {
        if (state_ == nullptr) {
            return;
        }
        state_->destroyed_.fetch_add(1, std::memory_order_relaxed);
        static_cast<void>(state_->pool_->stats());
        state_->pool_->request_stop();
        if (state_->pool_->post([] {}) == post_status::stopping) {
            state_->rejected_.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void operator()() const noexcept {
        state_->ran_.fetch_add(1, std::memory_order_relaxed);
    }
};

enum class move_action : std::uint8_t { stop_after_run,
    post,
    stop,
    join,
    stop_then_join };

struct reentrant_move_state final {
    blocking_pool* pool_{};
    move_action action_{};
    std::atomic<int> moves_{};
    std::atomic<int> destroyed_{};
    std::atomic<int> ran_{};
    std::binary_semaphore retired_{0};
    post_status nested_status_{post_status::accepted};
    bool join_rejected_{false};
};

struct reentrant_moving_task final {
    explicit reentrant_moving_task(reentrant_move_state& state) :
        state_(&state) {}
    reentrant_moving_task(const reentrant_moving_task&) = delete;
    reentrant_moving_task& operator=(const reentrant_moving_task&) = delete;
    reentrant_moving_task(reentrant_moving_task&& other) noexcept :
        state_(other.state_),
        owns_(std::exchange(other.owns_, false)) {
        const auto move = state_->moves_.fetch_add(1) + 1;
        static_cast<void>(state_->pool_->stats());
        if (state_->action_ == move_action::stop_after_run && state_->ran_.load() != 0) {
            state_->pool_->request_stop();
        }
        if (move == 3) {
            if (state_->action_ == move_action::post) {
                state_->nested_status_ = state_->pool_->post([] {}).status();
            } else if (state_->action_ == move_action::stop || state_->action_ == move_action::stop_then_join) {
                state_->pool_->request_stop();
            }
        }
        if ((move == 3 && state_->action_ == move_action::join) || (move == 4 && state_->action_ == move_action::stop_then_join)) {
            try {
                state_->pool_->join();
            } catch (const std::logic_error&) {
                state_->join_rejected_ = true;
            }
        }
    }
    ~reentrant_moving_task() {
        static_cast<void>(state_->pool_->stats());
        if (owns_) {
            state_->destroyed_.fetch_add(1);
            state_->retired_.release();
        }
    }
    void operator()() const noexcept {
        state_->ran_.fetch_add(1);
    }

    reentrant_move_state* state_;
    bool owns_{true};
};

bool test_callable_moves_and_destruction_can_query_pool() {
    for (const auto action : {move_action::stop_after_run, move_action::post}) {
        thread_gate gate;
        reentrant_move_state state;
        blocking_pool pool({.thread_count_ = 1, .queue_capacity_ = 1});
        state.pool_ = &pool;
        state.action_ = action;
        gate.occupy(pool);
        ruvia::move_only_function<void()> task_value{reentrant_moving_task(state)};
        const auto status = pool.post(std::move(task_value));
        const auto queued = pool.stats();
        gate.release_.release();
        if (status != post_status::accepted) {
            pool.join();
            return false;
        }
        state.retired_.acquire();
        if (action == move_action::stop_after_run && !pool.post([] {}).accepted()) {
            return false;
        }
        pool.join();
        const auto finished = pool.stats();
        if (queued.queued_ != 1 || finished.running_ != 0 || state.ran_.load() != 1 || state.destroyed_.load() != 1) {
            return false;
        }
        if (action == move_action::post && (state.nested_status_ != post_status::queue_full || finished.rejected_ != 1 || finished.completed_ != 2)) {
            return false;
        }
    }
    return true;
}

bool test_callable_move_can_stop_pool_before_publication() {
    thread_gate gate;
    reentrant_move_state state;
    blocking_pool pool({.thread_count_ = 1, .queue_capacity_ = 2});
    state.pool_ = &pool;
    state.action_ = move_action::stop;
    gate.occupy(pool);
    std::atomic<bool> queued_ran{};
    const auto queued = pool.post([&] {
        queued_ran.store(true);
    });
    ruvia::move_only_function<void()> task_value{reentrant_moving_task(state)};
    auto status = pool.post(std::move(task_value));
    gate.release_.release();
    pool.join();
    const auto stopped = pool.stats();
    // The callable that lost the race to stop() comes back to the caller untouched.
    const bool returned = status == post_status::stopping && status.rejected() != nullptr && state.destroyed_.load() == 0;
    static_cast<void>(std::move(status).take_rejected());
    return returned && queued == post_status::accepted && stopped.queued_ == 0 && stopped.running_ == 0 && stopped.discarded_ == 2 && stopped.completed_ == 1 && !queued_ran.load() && state.ran_.load() == 0 && state.destroyed_.load() == 1;
}

task<void> exercise_results(worker_ref worker_value, bool& success) {
    auto value = co_await ruvia::run_blocking(worker_value, [] {
        return 42;
    });
    if (!value.completed() || std::move(value).take_value() != 42) {
        co_return;
    }

    auto thrown = co_await ruvia::run_blocking(worker_value, []() -> int {
        throw std::system_error(std::make_error_code(std::errc::permission_denied));
    });
    const auto failure = thrown.error();
    auto relocated = std::move(thrown);
    if (thrown.valid() || thrown.status() != blocking_status::moved_from || thrown.failed() || thrown.completed() || thrown.error() != nullptr) {
        co_return;
    }
    bool moved_from_rejected = false;
    try {
        static_cast<void>(std::move(thrown).take_value());
    } catch (const std::logic_error&) {
        moved_from_rejected = true;
    }
    if (!moved_from_rejected) {
        co_return;
    }
    if (!relocated.valid() || relocated.status() != blocking_status::failed || !relocated.failed() || relocated.completed() || relocated.error() != failure) {
        co_return;
    }
    bool rethrown = false;
    try {
        static_cast<void>(std::move(relocated).take_value());
    } catch (const std::system_error& error) {
        rethrown = error.code() == std::errc::permission_denied;
    }
    if (!rethrown) {
        co_return;
    }

    std::atomic_bool ran{false};
    auto empty = co_await ruvia::run_blocking(worker_value, [flag = &ran] {
        flag->store(true);
    });
    if (!empty.completed() || !ran.load()) {
        co_return;
    }
    static_cast<void>(std::move(empty).take_value());

    // A moved-only result travels back by move, not by copy.
    auto owned = co_await ruvia::run_blocking(worker_value, [] {
        return std::make_unique<int>(7);
    });
    if (!owned.completed()) {
        co_return;
    }
    const auto pointer = std::move(owned).take_value();
    if (pointer == nullptr || *pointer != 7) {
        co_return;
    }

    success = true;
}

// A wedged callable must not pin its caller forever: the wait has a deadline,
// even though the pool thread stays occupied until the callable returns.
task<void> exercise_timeout(worker_ref worker_value, thread_gate& gate_value, std::weak_ptr<int>& abandoned_resource, bool& success) {
    auto owned_resource = std::make_shared<int>(1);
    abandoned_resource = owned_resource;
    auto timed_out = co_await ruvia::run_blocking(worker_value, [&gate_value, owned_resource = std::move(owned_resource)]() mutable {
        gate_value.release_.acquire();
        return std::move(owned_resource);
    }, {.timeout_ = std::chrono::milliseconds(20)});
    if (timed_out.status() != blocking_status::timed_out || timed_out.completed()) {
        co_return;
    }
    bool rejected = false;
    try {
        static_cast<void>(std::move(timed_out).take_value());
    } catch (const ruvia::blocking_operation_rejected& error) {
        rejected = error.status() == blocking_status::timed_out;
    }
    gate_value.release_.release();

    // A deadline that is not reached behaves exactly like the untimed wait.
    auto in_time = co_await ruvia::run_blocking(worker_value, [] {
        return 9;
    }, {.timeout_ = std::chrono::seconds(30)});
    success = rejected && in_time.completed() && std::move(in_time).take_value() == 9;
}

task<void> exercise_saturating_timeout(blocking_pool& pool, worker_ref worker_value, thread_gate& gate_value, bool& success) {
    // Keep the pool occupied so a wrapped timeout cannot hide behind a task
    // that happens to finish before the receiver arms its deadline.
    std::atomic_bool completed{false};
    std::thread releaser([&pool, &gate_value, &completed] {
        while (pool.stats().queued_ == 0 && !completed.load(std::memory_order_relaxed)) {
            std::this_thread::yield();
        }
        gate_value.release_.release();
    });

    using wide_milliseconds = std::chrono::duration<std::uint64_t, std::milli>;
    auto result_value = co_await ruvia::run_blocking(worker_value, [] {
        return 17;
    }, {.timeout_ = wide_milliseconds(std::numeric_limits<std::uint64_t>::max())});
    completed.store(true, std::memory_order_relaxed);
    releaser.join();
    success = result_value.completed() && std::move(result_value).take_value() == 17;
}

task<void> count_on_worker(std::atomic_int& order, int& observed_value) {
    observed_value = order.fetch_add(1);
    co_return;
}

task<void> block_then_count(worker_ref worker_value, std::atomic_int& order, int& observed_value, bool& completed) {
    auto result_value = co_await ruvia::run_blocking(worker_value, [] {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    });
    completed = result_value.completed();
    observed_value = order.fetch_add(1);
}

// The point of the pool: while one handler waits on blocking work, the worker
// keeps running other coroutines instead of sitting inside the blocking call.
task<void> exercise_worker_stays_free(worker_ref worker_value, bool& success) {
    std::atomic_int order{0};
    int blocking_order = -1;
    int free_order = -1;
    bool blocking_completed = false;

    ruvia::task_group scope(worker_value);
    scope.spawn(block_then_count(worker_value, order, blocking_order, blocking_completed));
    scope.spawn(count_on_worker(order, free_order));
    co_await scope.join();

    success = blocking_completed && free_order == 0 && blocking_order == 1;
}

// A pool that stops must not leave a suspended handler waiting forever: tasks
// discarded from the queue still answer their waiter.
task<void> exercise_stopped_pool(blocking_pool& pool, worker_ref worker_value, thread_gate& gate_value, std::weak_ptr<int>& discarded_resource, bool& success) {
    std::thread stopper([&pool] {
        while (pool.stats().queued_ == 0) {
            std::this_thread::yield();
        }
        pool.request_stop();
    });

    auto owned_resource = std::make_shared<int>(1);
    discarded_resource = owned_resource;
    auto result_value = co_await ruvia::run_blocking(worker_value, [owned_resource = std::move(owned_resource)]() mutable {
        return std::move(owned_resource);
    });
    stopper.join();
    gate_value.release_.release();

    if (result_value.status() != blocking_status::pool_stopped || result_value.completed()) {
        co_return;
    }
    bool rejected = false;
    try {
        static_cast<void>(std::move(result_value).take_value());
    } catch (const ruvia::blocking_operation_rejected& error) {
        rejected = error.status() == blocking_status::pool_stopped;
    }
    // A stopped pool refuses new work rather than queueing it forever.
    auto refused = co_await ruvia::run_blocking(worker_value, [] {
        return 2;
    });
    // A stopping pool is shutdown accounting, never the overload signal an
    // operator sizes the pool from.
    const auto stats = pool.stats();
    success = rejected && refused.status() == blocking_status::pool_stopped && stats.rejected_ == 0 && stats.discarded_ >= 2;
}

task<void> exercise_queue_full(blocking_pool& pool, worker_ref worker_value, thread_gate& gate_value, bool& success) {
    struct reject_move final {
        const bool& armed_;

        explicit reject_move(const bool& armed) noexcept :
            armed_(armed) {}
        reject_move(reject_move&& other) :
            armed_(other.armed_) {
            if (armed_) {
                throw std::logic_error("moving the offload callable failed");
            }
        }
        int operator()() const noexcept {
            return 1;
        }
    };
    bool armed = false;
    auto throwing = ruvia::run_blocking(worker_value, reject_move(armed));
    auto full = ruvia::run_blocking(worker_value, reject_move(armed));
    armed = true;

    // A failed move into the admitted slot must leave room for a later post.
    EXPECT_THROW(static_cast<void>(co_await std::move(throwing)), std::logic_error);
    const auto queued = pool.post([] {});
    // The only thread is occupied and the single queue slot is now taken.
    bool refused = false;
    try {
        auto result = co_await std::move(full);
        refused = result.status() == blocking_status::queue_full;
    } catch (const std::exception& error) {
        ADD_FAILURE() << error.what();
    }
    gate_value.release_.release();
    const auto stats = pool.stats();
    success = queued == post_status::accepted && refused && stats.rejected_ == 1 && stats.discarded_ == 0;
}

task<void> exercise_worker_stopping(ruvia::event_loop_attachment& attachment, worker_ref worker_value, thread_gate& gate_value, bool& success) {
    asio::post(ruvia::asio_executor(attachment.loop()), [&attachment] {
        attachment.request_stop();
    });
    auto result_value = co_await ruvia::run_blocking(worker_value, [&gate_value] {
        gate_value.release_.acquire();
        return 5;
    });
    success = result_value.status() == blocking_status::worker_stopping && !result_value.completed() && !result_value.failed();
}

// Offloading from a worker that has ALREADY stopped is the same shutdown
// outcome, not an exception the caller never asked for.
task<void> exercise_stopped_worker(ruvia::event_loop_attachment& attachment, worker_ref worker_value, std::atomic_bool& ran, bool& success) {
    attachment.request_stop();
    auto result_value = co_await ruvia::run_blocking(worker_value, [flag = &ran] {
        flag->store(true);
        return 1;
    });
    success = result_value.status() == blocking_status::worker_stopping;
}

// Outcomes the wait would decide without the callable are decided before
// submission, so the callable never occupies a pool thread for them.
task<void> exercise_settled_before_submit(worker_ref worker_value, worker_ref other_worker, std::atomic_bool& ran, bool& success) {
    ruvia::stop_source stopped;
    stopped.request_stop();
    auto cancelled = co_await ruvia::run_blocking(worker_value, [flag = &ran] {
        flag->store(true);
    }, {.stop_token_ = stopped.token()});
    auto expired = co_await ruvia::run_blocking(worker_value, [flag = &ran] {
        flag->store(true);
    }, {.timeout_ = ruvia::operation_timeout(std::chrono::steady_clock::time_point{})});
    bool nonpositive_rejected = false;
    try {
        static_cast<void>(ruvia::run_blocking(worker_value, [flag = &ran] {
            flag->store(true);
        }, {.timeout_ = std::chrono::milliseconds(0)}));
    } catch (const std::invalid_argument&) {
        nonpositive_rejected = true;
    }
    bool misplaced = false;
    try {
        static_cast<void>(co_await ruvia::run_blocking(other_worker, [flag = &ran] {
            flag->store(true);
        }));
    } catch (const std::logic_error&) {
        misplaced = true;
    }
    success = cancelled.status() == blocking_status::cancelled && expired.status() == blocking_status::timed_out && nonpositive_rejected && misplaced;
}

// A worker whose event loop was given no pool reports that state; the callable
// runs nowhere else.
task<void> exercise_worker_without_pool(worker_ref worker_value, std::atomic_bool& ran, bool& success) {
    auto result_value = co_await ruvia::run_blocking(worker_value, [flag = &ran] {
        flag->store(true);
    });
    if (result_value.status() != blocking_status::unavailable || result_value.completed() || result_value.failed()) {
        co_return;
    }
    try {
        static_cast<void>(std::move(result_value).take_value());
    } catch (const ruvia::blocking_operation_rejected& error) {
        success = error.status() == blocking_status::unavailable;
    }
}

bool test_destruction_joins_running_callable() {
    auto started_promise = std::make_shared<std::promise<void>>();
    auto started = started_promise->get_future();
    auto finished_promise = std::make_shared<std::promise<void>>();
    auto finished = finished_promise->get_future();
    std::promise<void> release_promise;
    auto release = release_promise.get_future().share();
    std::promise<void> destroyed_promise;
    auto destroyed = destroyed_promise.get_future();

    auto pool = std::make_unique<blocking_pool>(blocking_pool_options{.thread_count_ = 2});
    if (pool->post([started = std::move(started_promise), finished = std::move(finished_promise), release] {
        started->set_value();
        release.wait();
        finished->set_value();
    }) != post_status::accepted) {
        return false;
    }
    started.wait();

    std::thread destroyer([pool = std::move(pool), &destroyed_promise]() mutable {
        pool.reset();
        destroyed_promise.set_value();
    });
    const bool waited_before_release = destroyed.wait_for(std::chrono::milliseconds(100)) == std::future_status::timeout;

    release_promise.set_value();
    destroyer.join();
    const bool destroyed_after_release = destroyed.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready;
    const bool callable_finished = finished.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready;
    return waited_before_release && destroyed_after_release && callable_finished;
}

// Thread-local destructors run as the pool thread that used this exits.
struct pool_thread_exit_flag final {
    std::atomic<bool>* exited_{nullptr};
    ~pool_thread_exit_flag() {
        if (exited_ != nullptr) {
            exited_->store(true);
        }
    }
};

bool test_destruction_joins_idle_threads() {
    std::atomic<bool> thread_exited{false};
    auto pool = std::make_unique<blocking_pool>(blocking_pool_options{.thread_count_ = 1});
    if (pool->post([&thread_exited] {
        thread_local pool_thread_exit_flag flag;
        flag.exited_ = &thread_exited;
    }) != post_status::accepted) {
        return false;
    }
    // The thread is idle again once the pool has counted its callable.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (pool->stats().completed_ != 1) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::yield();
    }
    pool.reset();
    return thread_exited.load();
}

bool test_join_stops_and_waits_for_running_callable() {
    auto started_promise = std::make_shared<std::promise<void>>();
    auto started = started_promise->get_future();
    std::promise<void> release_promise;
    auto release = release_promise.get_future().share();
    std::promise<void> joined_promise;
    auto joined = joined_promise.get_future();

    blocking_pool pool(blocking_pool_options{.thread_count_ = 1});
    if (pool.post([started = std::move(started_promise), release] {
        started->set_value();
        release.wait();
    }) != post_status::accepted) {
        return false;
    }
    started.wait();

    std::thread joiner([&pool, &joined_promise] {
        pool.join();
        joined_promise.set_value();
    });
    const bool join_waited = joined.wait_for(std::chrono::milliseconds(200)) == std::future_status::timeout;

    release_promise.set_value();
    joiner.join();
    return join_waited && joined.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready;
}

bool test_stop_drains_without_running_queued_tasks() {
    constexpr int queued_task_count = 3;
    thread_gate gate;
    reentrant_discard_state state;
    blocking_pool pool(blocking_pool_options{.thread_count_ = 1, .queue_capacity_ = queued_task_count});
    state.pool_ = &pool;
    gate.occupy(pool);

    for (int i = 0; i < queued_task_count; ++i) {
        if (pool.post(reentrant_discarded_task(state)) != post_status::accepted) {
            gate.release_.release();
            pool.join();
            return false;
        }
    }

    pool.request_stop();
    const auto stopped = pool.stats();
    gate.release_.release();
    pool.join();
    const auto finished = pool.stats();
    return stopped.queued_ == 0 && stopped.running_ == 1 && stopped.discarded_ == queued_task_count * 2 && state.destroyed_.load(std::memory_order_relaxed) == queued_task_count && state.rejected_.load(std::memory_order_relaxed) == queued_task_count && state.ran_.load(std::memory_order_relaxed) == 0 && finished.running_ == 0 && finished.completed_ == 1;
}

}  // namespace ruvia::test::blocking_pool_tests

TEST(Ruvia, blocking_pool_results_and_worker_progress) {
    using namespace ruvia::test::blocking_pool_tests;
    bool results = false;
    bool worker_stays_free = false;
    {
        blocking_pool pool(blocking_pool_options{.thread_count_ = 2});
        asio::io_context io_context;
        auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8, .blocking_pool_ = &pool});
        const auto loop_for_worker_value = attachment.loop();
        const auto worker_value = loop_for_worker_value.worker();
        ruvia::test::run_worker_tasks(attachment, exercise_results(worker_value, results), exercise_worker_stays_free(worker_value, worker_stays_free));
        pool.join();
        const auto stats = pool.stats();
        EXPECT_EQ(stats.running_, 0U);
        // Four result cases (including the exception), plus the progress check.
        EXPECT_EQ(stats.completed_, 5U);
    }
    EXPECT_TRUE(results);
    EXPECT_TRUE(worker_stays_free);
}

TEST(Ruvia, blocking_pool_cross_thread_completion_preserves_results) {
    using namespace ruvia::test::blocking_pool_tests;
    bool success = false;
    blocking_pool pool({.thread_count_ = 1});
    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8, .blocking_pool_ = &pool});
    const auto loop = attachment.loop();
    ruvia::test::run_worker_tasks(attachment, ruvia::test::blocking_pool_tests::exercise_completion_during_suspend(loop.worker(), success));
    pool.join();
    EXPECT_TRUE(success);
}

TEST(Ruvia, blocking_pool_receiver_move_failure_is_reported) {
    using namespace ruvia::test::blocking_pool_tests;
    bool success = false;
    blocking_pool pool({.thread_count_ = 1});
    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8, .blocking_pool_ = &pool});
    const auto loop = attachment.loop();
    ruvia::test::run_worker_tasks(attachment, ruvia::test::blocking_pool_tests::exercise_receiver_move_failure(loop.worker(), success));
    pool.join();
    EXPECT_TRUE(success);
}

TEST(Ruvia, blocking_pool_delivery_move_failure_preserves_the_original_exception) {
    using namespace ruvia::test::blocking_pool_tests;
    blocking_pool pool({.thread_count_ = 1});
    asio::io_context io_context;
    ruvia::event_loop_attachment attachment(io_context, {.blocking_pool_ = &pool});
    const auto loop = attachment.loop();
    ruvia::test::run_worker_tasks(attachment, exercise_delivery_move_failure(loop.worker()));
    pool.join();
}

TEST(Ruvia, blocking_pool_timeout_releases_the_waiter) {
    using namespace ruvia::test::blocking_pool_tests;
    bool timeout = false;
    std::weak_ptr<int> abandoned_resource;
    {
        thread_gate gate;
        blocking_pool pool(blocking_pool_options{.thread_count_ = 2});
        asio::io_context io_context;
        auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8, .blocking_pool_ = &pool});
        const auto loop_for_worker_value = attachment.loop();
        const auto worker_value = loop_for_worker_value.worker();
        ruvia::test::run_worker_tasks(attachment, exercise_timeout(worker_value, gate, abandoned_resource, timeout));
        pool.join();
    }
    EXPECT_TRUE(timeout);
    EXPECT_TRUE(abandoned_resource.expired());
}

TEST(Ruvia, blocking_pool_timeout_saturates) {
    using namespace ruvia::test::blocking_pool_tests;
    bool saturating_timeout = false;
    {
        thread_gate gate;
        blocking_pool pool(blocking_pool_options{.thread_count_ = 1});
        gate.occupy(pool);
        asio::io_context io_context;
        auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8, .blocking_pool_ = &pool});
        const auto loop_for_worker_value = attachment.loop();
        const auto worker_value = loop_for_worker_value.worker();
        ruvia::test::run_worker_tasks(attachment, exercise_saturating_timeout(pool, worker_value, gate, saturating_timeout));
        pool.join();
    }
    EXPECT_TRUE(saturating_timeout);
}

TEST(Ruvia, blocking_pool_stop_releases_queued_waiters) {
    using namespace ruvia::test::blocking_pool_tests;
    bool stopped_pool = false;
    std::weak_ptr<int> discarded_resource;
    {
        thread_gate gate;
        blocking_pool pool(blocking_pool_options{.thread_count_ = 1});
        gate.occupy(pool);
        asio::io_context io_context;
        auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8, .blocking_pool_ = &pool});
        const auto loop_for_worker_value = attachment.loop();
        const auto worker_value = loop_for_worker_value.worker();
        ruvia::test::run_worker_tasks(attachment, exercise_stopped_pool(pool, worker_value, gate, discarded_resource, stopped_pool));
        pool.join();
    }
    EXPECT_TRUE(stopped_pool);
    EXPECT_TRUE(discarded_resource.expired());
}

TEST(Ruvia, blocking_pool_full_queue_rejects_work) {
    using namespace ruvia::test::blocking_pool_tests;
    bool queue_full = false;
    {
        thread_gate gate;
        blocking_pool pool(blocking_pool_options{.thread_count_ = 1, .queue_capacity_ = 1});
        gate.occupy(pool);
        asio::io_context io_context;
        auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8, .blocking_pool_ = &pool});
        const auto loop_for_worker_value = attachment.loop();
        const auto worker_value = loop_for_worker_value.worker();
        ruvia::test::run_worker_tasks(attachment, exercise_queue_full(pool, worker_value, gate, queue_full));
        pool.join();
    }
    EXPECT_TRUE(queue_full);
}

TEST(Ruvia, blocking_pool_preserves_fifo_and_recovers_queue_capacity) {
    using namespace ruvia::test::blocking_pool_tests;
    for (const std::size_t capacity : {1, 3, 8}) {
        std::size_t next = 0;
        std::array<std::size_t, 8> observed{};
        thread_gate gate;
        std::binary_semaphore completed{0};
        blocking_pool pool({.thread_count_ = 1, .queue_capacity_ = capacity});
        EXPECT_EQ(pool.queue_capacity(), capacity);
        for (std::size_t round = 0; round != 16; ++round) {
            next = 0;
            gate.occupy(pool);
            for (std::size_t index = 0; index != capacity; ++index) {
                EXPECT_EQ(pool.post([&next, &observed, &completed, index, round, capacity] {
                    observed[next++] = round * capacity + index;
                    if (index + 1 == capacity) {
                        completed.release();
                    }
                }),
                    post_status::accepted);
            }
            EXPECT_EQ(pool.stats().queued_, capacity);
            EXPECT_EQ(pool.post([] {}), post_status::queue_full);
            gate.release_.release();
            completed.acquire();
            for (std::size_t index = 0; index != capacity; ++index) {
                EXPECT_EQ(observed[index], round * capacity + index);
            }
        }
        pool.join();
    }
}

TEST(Ruvia, blocking_pool_worker_stop_releases_the_waiter) {
    using namespace ruvia::test::blocking_pool_tests;
    bool worker_stopping = false;
    {
        thread_gate gate;
        blocking_pool pool(blocking_pool_options{.thread_count_ = 1});
        asio::io_context io_context;
        auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8, .blocking_pool_ = &pool});
        const auto loop_for_worker_value = attachment.loop();
        const auto worker_value = loop_for_worker_value.worker();
        ruvia::test::run_worker_tasks(attachment, exercise_worker_stopping(attachment, worker_value, gate, worker_stopping));
        gate.release_.release();
        pool.join();
    }
    EXPECT_TRUE(worker_stopping);
}

TEST(Ruvia, blocking_pool_stopped_worker_rejects_work) {
    using namespace ruvia::test::blocking_pool_tests;
    bool stopped_worker = false;
    std::atomic_bool stopped_worker_task_ran{false};
    {
        blocking_pool pool(blocking_pool_options{.thread_count_ = 1});
        asio::io_context io_context;
        auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8, .blocking_pool_ = &pool});
        const auto loop_for_worker_value = attachment.loop();
        const auto worker_value = loop_for_worker_value.worker();
        ruvia::test::run_worker_tasks(attachment, exercise_stopped_worker(attachment, worker_value, stopped_worker_task_ran, stopped_worker));
        pool.join();
        stopped_worker = stopped_worker && !stopped_worker_task_ran.load() && pool.stats().completed_ == 0;
    }
    EXPECT_TRUE(stopped_worker);
}

TEST(Ruvia, blocking_pool_rejects_settled_operations_before_submission) {
    using namespace ruvia::test::blocking_pool_tests;
    bool settled_before_submit = false;
    std::atomic_bool settled_task_ran{false};
    {
        blocking_pool pool(blocking_pool_options{.thread_count_ = 1});
        asio::io_context io_context;
        auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8, .blocking_pool_ = &pool});
        asio::io_context other_context;
        auto other_attachment = ruvia::event_loop_attachment(other_context, {.queue_capacity_ = 8, .blocking_pool_ = nullptr});
        const auto loop_for_worker_value = attachment.loop();
        const auto worker_value = loop_for_worker_value.worker();
        const auto other_loop = other_attachment.loop();
        // The worker lends out the pool its loop borrows, and nothing else.
        EXPECT_EQ(worker_value.blocking_pool(), &pool);
        EXPECT_EQ(other_loop.worker().blocking_pool(), nullptr);
        EXPECT_EQ(ruvia::worker_ref{}.blocking_pool(), nullptr);
        ruvia::test::run_worker_tasks(attachment, exercise_settled_before_submit(worker_value, other_loop.worker(), settled_task_ran, settled_before_submit));
        pool.join();
        settled_before_submit = settled_before_submit && !settled_task_ran.load() && pool.stats().completed_ == 0;
    }
    EXPECT_TRUE(settled_before_submit);
}

TEST(Ruvia, blocking_pool_worker_without_pool_reports_unavailable) {
    using namespace ruvia::test::blocking_pool_tests;
    bool unavailable = false;
    std::atomic_bool ran{false};
    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8, .blocking_pool_ = nullptr});
    const auto loop = attachment.loop();
    ruvia::test::run_worker_tasks(attachment, exercise_worker_without_pool(loop.worker(), ran, unavailable));
    EXPECT_TRUE(unavailable);
    EXPECT_TRUE(!ran.load());
}

TEST(Ruvia, standalone_loops_own_a_default_blocking_pool) {
    using namespace ruvia::test::blocking_pool_tests;
    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context);
    const auto loop = attachment.loop();
    auto* const attached_pool = loop.worker().blocking_pool();
    ASSERT_NE(attached_pool, nullptr);
    EXPECT_EQ(attached_pool->thread_count(), 1U);
    attachment.request_stop();
    attachment.run();
    EXPECT_EQ(loop.worker().blocking_pool(), nullptr);

    ruvia::worker_pool loops({.loop_count_ = 2});
    const auto first_loop = loops.loop(0);
    const auto second_loop = loops.loop(1);
    auto* const shared_pool = first_loop.worker().blocking_pool();
    ASSERT_NE(shared_pool, nullptr);
    EXPECT_EQ(second_loop.worker().blocking_pool(), shared_pool);
    loops.join();
    EXPECT_EQ(first_loop.worker().blocking_pool(), nullptr);
}

TEST(Ruvia, blocking_pool_rejects_empty_tasks) {
    using namespace ruvia::test::blocking_pool_tests;
    bool rejects_empty_task = false;
    {
        blocking_pool pool(blocking_pool_options{.thread_count_ = 1});
        try {
            static_cast<void>(pool.post({}));
        } catch (const std::invalid_argument&) {
            rejects_empty_task = true;
        }
        pool.request_stop();
        pool.join();
        rejects_empty_task = rejects_empty_task && pool.post([] {}) == post_status::stopping;
    }
    EXPECT_TRUE(rejects_empty_task);
}

TEST(Ruvia, blocking_pool_default_sizing_is_bounded) {
    using namespace ruvia::test::blocking_pool_tests;
    EXPECT_TRUE(blocking_pool_defaults_are_bounded_by_cpu_policy());
}

TEST(Ruvia, blocking_pool_destruction_joins_running_work) {
    using namespace ruvia::test::blocking_pool_tests;
    EXPECT_TRUE(test_destruction_joins_running_callable());
}

TEST(Ruvia, blocking_pool_destruction_joins_idle_threads) {
    using namespace ruvia::test::blocking_pool_tests;
    EXPECT_TRUE(test_destruction_joins_idle_threads());
}

TEST(Ruvia, blocking_pool_join_waits_for_running_work) {
    using namespace ruvia::test::blocking_pool_tests;
    EXPECT_TRUE(test_join_stops_and_waits_for_running_callable());
}

TEST(Ruvia, blocking_pool_join_throws_logic_error_on_forbidden_threads) {
    using namespace ruvia::test::blocking_pool_tests;
    {
        blocking_pool pool(blocking_pool_options{.thread_count_ = 1, .queue_capacity_ = 1});
        std::promise<bool> rejected;
        auto done = rejected.get_future();
        ASSERT_EQ(pool.post([&] {
            bool threw = false;
            try {
                pool.join();
            } catch (const std::logic_error&) {
                threw = true;
            }
            rejected.set_value(threw);
        }).status(),
            post_status::accepted);
        EXPECT_TRUE(done.get());
        pool.join();
    }
    {
        blocking_pool pool(blocking_pool_options{.thread_count_ = 1, .queue_capacity_ = 1});
        asio::io_context io_context;
        ruvia::event_loop_attachment attachment(io_context, {.blocking_pool_ = &pool});
        const auto loop = attachment.loop();
        bool threw = false;
        ASSERT_EQ(loop.worker().post([&] {
            try {
                pool.join();
            } catch (const std::logic_error&) {
                threw = true;
            }
            attachment.request_stop();
        }).status(),
            post_status::accepted);
        attachment.run();
        EXPECT_TRUE(threw);
        pool.join();
    }
}

TEST(RuviaDeathTest, blocking_pool_destroy_terminates_on_forbidden_threads) {
    using namespace ruvia::test::blocking_pool_tests;
    ASSERT_EXIT(
        {
            std::set_terminate([] {
                std::_Exit(EXIT_SUCCESS);
            });
            std::thread([] {
                std::this_thread::sleep_for(std::chrono::seconds(10));
                std::_Exit(2);
            }).detach();
            auto pool = std::make_unique<blocking_pool>(blocking_pool_options{.thread_count_ = 1, .queue_capacity_ = 1});
            std::promise<void> completed;
            auto done = completed.get_future();
            if (pool->post([&pool, &completed] {
                std::set_terminate([] {
                    std::_Exit(EXIT_SUCCESS);
                });
                pool.reset();
                completed.set_value();
            }) == post_status::accepted) {
                done.wait();
            }
            std::_Exit(EXIT_FAILURE);
        },
        ::testing::ExitedWithCode(EXIT_SUCCESS), "");

    ASSERT_EXIT(
        {
            std::set_terminate([] {
                std::_Exit(EXIT_SUCCESS);
            });
            std::thread([] {
                std::this_thread::sleep_for(std::chrono::seconds(10));
                std::_Exit(2);
            }).detach();
            auto pool = std::make_unique<blocking_pool>(blocking_pool_options{.thread_count_ = 1, .queue_capacity_ = 1});
            asio::io_context io_context;
            ruvia::event_loop_attachment attachment(io_context, {.blocking_pool_ = pool.get()});
            const auto loop = attachment.loop();
            const auto status = loop.worker().post([&pool, &attachment] {
                pool.reset();
                attachment.request_stop();
            });
            if (status == post_status::accepted) {
                attachment.run();
            }
            std::_Exit(EXIT_FAILURE);
        },
        ::testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(RuviaDeathTest, blocking_pool_join_rejects_from_thread_local_destructor) {
    using namespace ruvia::test::blocking_pool_tests;
    ASSERT_EXIT(
        {
            blocking_pool pool({.thread_count_ = 1, .queue_capacity_ = 1});
            std::atomic<bool> rejected{false};
            std::promise<void> initialized_promise;
            auto initialized = initialized_promise.get_future();
            const auto posted = pool.post([&pool, &rejected, &initialized_promise] {
                thread_local blocking_pool_tls_join_probe probe;
                probe.pool_ = &pool;
                probe.rejected_ = &rejected;
                initialized_promise.set_value();
            });
            if (posted != post_status::accepted) {
                std::_Exit(EXIT_FAILURE);
            }
            initialized.wait();
            pool.request_stop();
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (!rejected.load(std::memory_order_acquire)) {
                if (std::chrono::steady_clock::now() >= deadline) {
                    std::_Exit(EXIT_FAILURE);
                }
                std::this_thread::yield();
            }
            pool.join();
            std::_Exit(EXIT_SUCCESS);
        },
        ::testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(Ruvia, blocking_pool_stop_discards_queued_work_without_running_it) {
    using namespace ruvia::test::blocking_pool_tests;
    EXPECT_TRUE(test_stop_drains_without_running_queued_tasks());
}

TEST(Ruvia, blocking_pool_callable_moves_and_destruction_allow_reentry) {
    using namespace ruvia::test::blocking_pool_tests;
    EXPECT_TRUE(test_callable_moves_and_destruction_can_query_pool());
}

TEST(Ruvia, blocking_pool_join_throws_logic_error_on_reentry_during_reserved_post) {
    using namespace ruvia::test::blocking_pool_tests;
    for (const auto action : {move_action::join, move_action::stop_then_join}) {
        SCOPED_TRACE(static_cast<int>(action));
        reentrant_move_state state;
        blocking_pool pool({.thread_count_ = 1, .queue_capacity_ = 1});
        state.pool_ = &pool;
        state.action_ = action;
        ruvia::move_only_function<void()> task_value{reentrant_moving_task(state)};
        auto outcome = pool.post(std::move(task_value));
        if (!outcome.accepted()) {
            static_cast<void>(std::move(outcome).take_rejected());
        }
        EXPECT_TRUE(state.join_rejected_);
        pool.join();
    }
}

TEST(Ruvia, blocking_pool_callable_move_can_stop_before_publication) {
    using namespace ruvia::test::blocking_pool_tests;
    EXPECT_TRUE(test_callable_move_can_stop_pool_before_publication());
}

TEST(Ruvia, blocking_pool_join_waits_for_discard_cleanup_and_allows_reentrant_join) {
    using namespace ruvia::test::blocking_pool_tests;
    thread_gate gate;
    std::binary_semaphore discard_started{0};
    std::binary_semaphore release_discard{0};
    std::atomic_bool await_discard{false};
    std::atomic_bool discarded{false};
    std::atomic_bool ran{false};
    blocking_pool pool({.thread_count_ = 1, .queue_capacity_ = 1});
    gate.occupy(pool);
    auto payload = std::shared_ptr<int>(new int(17), [&](int* value) {
        if (await_discard.load()) {
            discard_started.release();
            release_discard.acquire();
            pool.join();
        }
        delete value;
        discarded = true;
    });
    const auto status = pool.post([payload = std::move(payload), &ran] {
        ran = *payload == 17;
    });
    if (status != post_status::accepted) {
        gate.release_.release();
        pool.join();
        FAIL() << "failed to queue the discard probe";
    }
    await_discard = true;
    std::thread stopper([&] {
        pool.request_stop();
    });
    if (!discard_started.try_acquire_for(std::chrono::seconds(5))) {
        await_discard = false;
        release_discard.release();
        gate.release_.release();
        stopper.join();
        pool.join();
        FAIL() << "queued task destruction did not start";
    }
    gate.release_.release();
    std::promise<void> join_started;
    auto joining = join_started.get_future();
    std::promise<void> join_finished;
    auto joined = join_finished.get_future();
    std::thread joiner([&] {
        join_started.set_value();
        pool.join();
        join_finished.set_value();
    });
    joining.wait();
    const bool waited_for_discard = joined.wait_for(std::chrono::milliseconds(20)) == std::future_status::timeout;
    release_discard.release();
    stopper.join();
    joiner.join();
    EXPECT_TRUE(waited_for_discard);
    EXPECT_TRUE(discarded.load());
    EXPECT_FALSE(ran.load());
    const auto finished = pool.stats();
    EXPECT_EQ(finished.queued_, 0U);
    EXPECT_EQ(finished.running_, 0U);
    EXPECT_EQ(finished.completed_, 1U);
    EXPECT_EQ(finished.discarded_, 1U);
}

TEST(Ruvia, blocking_pool_rejects_overflowing_capacity_options) {
    using namespace ruvia::test::blocking_pool_tests;
    constexpr auto maximum = (std::numeric_limits<std::size_t>::max)();
    EXPECT_THROW((void)blocking_pool({.thread_count_ = maximum / 64 + 1}), std::invalid_argument);
    EXPECT_THROW((void)blocking_pool({.thread_count_ = maximum / 64}), std::invalid_argument);
    EXPECT_THROW((void)blocking_pool({.thread_count_ = maximum, .queue_capacity_ = 1}), std::invalid_argument);
}

TEST(Ruvia, blocking_pool_post_returns_rejected_callable) {
    using namespace ruvia::test::blocking_pool_tests;
    std::promise<void> started;
    auto running = started.get_future();
    std::promise<void> release;
    auto proceed = release.get_future();
    std::promise<void> filler;
    auto filler_done = filler.get_future();
    std::promise<int> completion;
    auto result = completion.get_future();
    blocking_pool pool({.thread_count_ = 1, .queue_capacity_ = 1});
    ASSERT_EQ(pool.post([started = std::move(started), proceed = std::move(proceed)]() mutable {
        started.set_value();
        proceed.wait();
    }),
        post_status::accepted);
    ASSERT_EQ(running.wait_for(std::chrono::seconds(2)), std::future_status::ready);
    running.get();
    const auto queued = pool.post([filler = std::move(filler)]() mutable {
        filler.set_value();
    });
    auto full = pool.post([owned = std::make_unique<int>(7), completion = std::move(completion)]() mutable {
        completion.set_value(owned ? *owned : -1);
    });
    release.set_value();

    ASSERT_EQ(queued.status(), post_status::accepted);
    ASSERT_EQ(full.status(), post_status::queue_full);
    auto returned = std::move(full).take_rejected();
    EXPECT_EQ(full.rejected(), nullptr);

    // The queued task has been claimed, freeing the slot for an unmodified retry.
    ASSERT_EQ(filler_done.wait_for(std::chrono::seconds(2)), std::future_status::ready);
    filler_done.get();
    ASSERT_EQ(pool.post(std::move(returned)), post_status::accepted);
    ASSERT_EQ(result.wait_for(std::chrono::seconds(2)), std::future_status::ready);
    EXPECT_EQ(result.get(), 7);
    pool.join();
    const auto stats = pool.stats();
    EXPECT_EQ(stats.completed_, 3U);
    EXPECT_EQ(stats.rejected_, 1U);
    EXPECT_EQ(stats.discarded_, 0U);
}

TEST(Ruvia, blocking_pool_idle_stop_is_permanent_only_for_that_instance) {
    using namespace ruvia::test::blocking_pool_tests;
    std::promise<int> completion;
    auto result = completion.get_future();
    blocking_pool stopped({.thread_count_ = 2, .queue_capacity_ = 1});
    stopped.request_stop();
    stopped.join();
    auto refused = stopped.post([completion = std::move(completion)]() mutable {
        completion.set_value(42);
    });
    ASSERT_EQ(refused.status(), post_status::stopping);
    stopped.request_stop();
    stopped.join();
    const auto stats = stopped.stats();
    EXPECT_EQ(stats.queued_, 0U);
    EXPECT_EQ(stats.running_, 0U);
    EXPECT_EQ(stats.completed_, 0U);
    EXPECT_EQ(stats.rejected_, 0U);
    EXPECT_EQ(stats.discarded_, 1U);

    blocking_pool fresh({.thread_count_ = 2, .queue_capacity_ = 1});
    ASSERT_EQ(fresh.post(std::move(refused).take_rejected()), post_status::accepted);
    ASSERT_EQ(result.wait_for(std::chrono::seconds(2)), std::future_status::ready);
    EXPECT_EQ(result.get(), 42);
    fresh.join();
}

namespace {
using namespace ruvia::test::blocking_pool_tests;

template <typename result_type>
concept blocking_result_returns_error_by_value = requires(const result_type& result, result_type&& rvalue) {
    { result.error() } -> std::same_as<std::exception_ptr>;
    { std::move(rvalue).error() } -> std::same_as<std::exception_ptr>;
};

}  // namespace

TEST(Ruvia, blocking_result_zero_copy_extraction_and_rvalue_borrow_guards) {
    using namespace ruvia::test::blocking_pool_tests;
    static_assert(blocking_result_returns_error_by_value<ruvia::blocking_result<std::string>>);
    static_assert(blocking_result_returns_error_by_value<const ruvia::blocking_result<std::string>>);

    std::string raw(200, 'b');
    const char* const ptr = raw.data();
    auto outcome = ruvia::blocking_result<std::string>::from_value(std::move(raw));
    EXPECT_EQ(outcome.value().data(), ptr);
    const std::string extracted = std::move(outcome).take_value();
    EXPECT_EQ(extracted.data(), ptr);
    EXPECT_EQ(extracted.size(), std::size_t{200});

    auto void_outcome = ruvia::blocking_result<void>::from_value();
    std::move(void_outcome).take_value();
}

namespace {
using namespace ruvia::test::blocking_pool_tests;

using stateless_fn = decltype([] {
    return 1;
});
static_assert(ruvia::blocking_callable<stateless_fn>);
static_assert(!ruvia::blocking_callable<stateless_fn&>);
static_assert(!ruvia::blocking_callable<std::reference_wrapper<stateless_fn>>);
static_assert(!ruvia::blocking_callable<const std::reference_wrapper<const stateless_fn>>);

struct lvalue_result_fn final {
    int value_ = 0;

    int& operator()() noexcept {
        return value_;
    }
};

struct rvalue_result_fn final {
    int value_ = 0;

    int&& operator()() noexcept {
        return std::move(value_);
    }
};

static_assert(!ruvia::blocking_callable<lvalue_result_fn>);
static_assert(!ruvia::blocking_callable<rvalue_result_fn>);

constexpr auto offload_test_wait = std::chrono::seconds(5);

struct offload_test_driver final {
    thread_gate gate_;
    blocking_pool pool_;
    asio::io_context context_;
    ruvia::event_loop_attachment attachment_{context_, {.queue_capacity_ = 8, .blocking_pool_ = &pool_}};
    ruvia::event_loop_ref loop_{attachment_.loop()};
    bool released_{false};

    explicit offload_test_driver(std::size_t queue_capacity = 4) :
        pool_({.thread_count_ = 1, .queue_capacity_ = queue_capacity}) {}

    ~offload_test_driver() {
        release_pool();
        pool_.join();
        attachment_.request_stop();
        EXPECT_TRUE(drive_until([this] {
            return !attachment_.valid();
        }));
    }

    [[nodiscard]] bool hold_pool_thread() {
        gate_.started_.release();
        return gate_.release_.try_acquire_for(2 * offload_test_wait);
    }

    void release_pool() {
        if (!std::exchange(released_, true)) {
            gate_.release_.release();
        }
    }

    void poll() {
        if (attachment_.valid()) {
            const ruvia::event_loop_runner_guard runner(attachment_);
            context_.poll();
            return;
        }
        context_.poll();
    }

    [[nodiscard]] bool drive_until(auto ready) {
        const auto limit = std::chrono::steady_clock::now() + offload_test_wait;
        std::optional<ruvia::event_loop_runner_guard> runner;
        if (attachment_.valid()) {
            runner.emplace(attachment_);
        }
        while (!ready() && std::chrono::steady_clock::now() < limit && context_.run_one_until(limit) != 0) {
        }
        return ready();
    }
};

void expect_queued_offload_to_skip(bool joined, blocking_status expected) {
    SCOPED_TRACE(ruvia::describe_blocking_status(expected));
    std::binary_semaphore sentinel{0};
    std::atomic_bool invoked{false};
    ruvia::stop_source source;
    offload_test_driver driver;
    ASSERT_EQ(driver.pool_.post([&] {
        EXPECT_TRUE(driver.hold_pool_thread());
    }),
        post_status::accepted);
    ASSERT_TRUE(driver.gate_.started_.try_acquire_for(offload_test_wait));

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
    ruvia::operation_options options;
    if (expected == blocking_status::timed_out) {
        options.timeout_.emplace(deadline);
    } else {
        options.stop_token_ = source.token();
    }
    const auto& worker = driver.loop_.worker();
    auto call = [&invoked] {
        invoked.store(true, std::memory_order_relaxed);
    };
    auto root = driver.loop_.submit(joined ? ruvia::run_blocking_joined(worker, call, std::move(options)) : ruvia::run_blocking(worker, call, std::move(options))).take_value();
    ASSERT_TRUE(driver.drive_until([&] {
        return driver.pool_.stats().queued_ == 1 || root.ready();
    }));
    ASSERT_EQ(driver.pool_.stats().queued_, 1U);
    ASSERT_FALSE(root.ready());
    ASSERT_EQ(driver.pool_.post([&] {
        sentinel.release();
    }),
        post_status::accepted);

    // Do not drive the worker again until the pool passes the offload. Neither
    // the cancellation continuation nor the deadline handler can get worker time.
    if (expected == blocking_status::timed_out) {
        std::this_thread::sleep_until(deadline);
    } else {
        source.request_stop();
    }
    driver.release_pool();
    ASSERT_TRUE(sentinel.try_acquire_for(offload_test_wait));
    EXPECT_TRUE(worker.accepting());
    EXPECT_EQ(driver.pool_.stats().discarded_, 0U);
    EXPECT_FALSE(invoked.load(std::memory_order_relaxed));

    ASSERT_TRUE(driver.drive_until([&] {
        return root.ready();
    }));
    EXPECT_EQ(std::move(root).take_value().status(), expected);
}

}  // namespace

TEST(Ruvia, blocking_pool_queued_cancellation_and_timeout_beat_claim) {
    using namespace ruvia::test::blocking_pool_tests;
    expect_queued_offload_to_skip(false, blocking_status::cancelled);
    expect_queued_offload_to_skip(false, blocking_status::timed_out);
}

TEST(Ruvia, blocking_pool_joined_queued_cancellation_and_timeout_beat_claim) {
    using namespace ruvia::test::blocking_pool_tests;
    expect_queued_offload_to_skip(true, blocking_status::cancelled);
    expect_queued_offload_to_skip(true, blocking_status::timed_out);
}

TEST(Ruvia, blocking_pool_cold_work_owns_move_only_argument_until_submission) {
    using namespace ruvia::test::blocking_pool_tests;
    offload_test_driver driver(1);
    ASSERT_EQ(driver.pool_.post([&] {
        EXPECT_TRUE(driver.hold_pool_thread());
    }),
        post_status::accepted);
    ASSERT_TRUE(driver.gate_.started_.try_acquire_for(offload_test_wait));

    const auto make_work = [&driver](int value) {
        std::promise<int> argument;
        auto delivered = argument.get_future();
        auto work = ruvia::run_blocking(driver.loop_.worker(), [argument = std::move(argument), value]() mutable {
            argument.set_value(value);
        });
        return std::pair(std::move(work), std::move(delivered));
    };

    std::future<int> abandoned_delivery;
    {
        auto [abandoned, delivered] = make_work(17);
        abandoned_delivery = std::move(delivered);
        EXPECT_EQ(abandoned_delivery.wait_for(std::chrono::seconds(0)), std::future_status::timeout);
        EXPECT_EQ(driver.pool_.stats().queued_, 0U);
    }
    ASSERT_EQ(abandoned_delivery.wait_for(std::chrono::seconds(0)), std::future_status::ready);
    try {
        static_cast<void>(abandoned_delivery.get());
        ADD_FAILURE() << "destroying an unsubmitted task ran its callable";
    } catch (const std::future_error& error) {
        EXPECT_EQ(error.code(), std::future_errc::broken_promise);
    }

    const auto submit_work = [&driver, &make_work](int value, bool held) {
        SCOPED_TRACE(value);
        auto [work, delivered] = make_work(value);
        auto submitted = driver.loop_.submit(std::move(work));
        ASSERT_EQ(submitted.status(), post_status::accepted);
        auto root = std::move(submitted).take_value();
        if (held) {
            ASSERT_TRUE(driver.drive_until([&] {
                return driver.pool_.stats().queued_ == 1 || root.ready();
            }));
            ASSERT_EQ(driver.pool_.stats().queued_, 1U);
            EXPECT_FALSE(root.ready());
            EXPECT_EQ(delivered.wait_for(std::chrono::seconds(0)), std::future_status::timeout);
            driver.release_pool();
        }
        ASSERT_TRUE(driver.drive_until([&] {
            return root.ready();
        }));
        ASSERT_EQ(std::move(root).take_value().status(), blocking_status::completed);
        ASSERT_EQ(delivered.wait_for(std::chrono::seconds(0)), std::future_status::ready);
        EXPECT_EQ(delivered.get(), value);
    };
    ASSERT_NO_FATAL_FAILURE(submit_work(42, true));
    submit_work(43, false);
}

TEST(Ruvia, blocking_pool_delivers_queued_move_only_result_after_pending_cancellation) {
    using namespace ruvia::test::blocking_pool_tests;
    std::atomic_bool cancelled_call_ran{false};
    std::atomic_bool refused_call_ran{false};
    auto cancelled_payload = std::make_shared<int>(17);
    const std::weak_ptr cancelled_resource = cancelled_payload;
    ruvia::stop_source source;
    offload_test_driver driver(2);
    ASSERT_EQ(driver.pool_.post([&] {
        EXPECT_TRUE(driver.hold_pool_thread());
    }),
        post_status::accepted);
    ASSERT_TRUE(driver.gate_.started_.try_acquire_for(offload_test_wait));

    const auto worker = driver.loop_.worker();
    auto cancelled = driver.loop_.submit(ruvia::run_blocking(worker, [&cancelled_call_ran, owned = std::move(cancelled_payload)]() mutable {
        cancelled_call_ran.store(true, std::memory_order_relaxed);
        return std::move(owned);
    }, {.stop_token_ = source.token()}))
                         .take_value();
    auto payload = std::make_unique<int>(42);
    const auto* const identity = payload.get();
    auto survivor = driver.loop_.submit(ruvia::run_blocking(worker, [owned = std::move(payload)]() mutable {
        return std::move(owned);
    })).take_value();
    ASSERT_TRUE(driver.drive_until([&] {
        return driver.pool_.stats().queued_ == 2 || cancelled.ready() || survivor.ready();
    }));
    ASSERT_EQ(driver.pool_.stats().queued_, 2U);

    auto refused = driver.loop_.submit(ruvia::run_blocking(worker, [&] {
        refused_call_ran.store(true, std::memory_order_relaxed);
    })).take_value();
    ASSERT_TRUE(driver.drive_until([&] {
        return refused.ready();
    }));
    EXPECT_EQ(std::move(refused).take_value().status(), blocking_status::queue_full);
    EXPECT_FALSE(survivor.ready());

    source.request_stop();
    ASSERT_TRUE(driver.drive_until([&] {
        return cancelled.ready();
    }));
    EXPECT_EQ(std::move(cancelled).take_value().status(), blocking_status::cancelled);

    driver.release_pool();
    ASSERT_TRUE(driver.drive_until([&] {
        return survivor.ready();
    }));
    auto result = std::move(survivor).take_value();
    ASSERT_EQ(result.status(), blocking_status::completed);
    const auto value = std::move(result).take_value();
    ASSERT_EQ(value.get(), identity);
    EXPECT_EQ(*value, 42);

    driver.pool_.request_stop();
    driver.pool_.join();
    EXPECT_FALSE(cancelled_call_ran.load(std::memory_order_relaxed));
    EXPECT_TRUE(cancelled_resource.expired());
    EXPECT_FALSE(refused_call_ran.load(std::memory_order_relaxed));
    const auto stats = driver.pool_.stats();
    EXPECT_EQ(stats.queued_, 0U);
    EXPECT_EQ(stats.running_, 0U);
    EXPECT_EQ(stats.rejected_, 1U);
    EXPECT_EQ(stats.discarded_, 0U);
}

TEST(Ruvia, blocking_pool_running_cancellation_retires_result_before_queued_handoff) {
    using namespace ruvia::test::blocking_pool_tests;
    ruvia::stop_source source;
    offload_test_driver driver(1);
    const auto worker = driver.loop_.worker();
    auto abandoned = std::make_shared<int>(12);
    const std::weak_ptr abandoned_resource = abandoned;
    auto cancelled = driver.loop_.submit(ruvia::run_blocking(worker, [&driver, owned = std::move(abandoned)]() mutable {
        EXPECT_TRUE(driver.hold_pool_thread());
        return std::move(owned);
    }, {.stop_token_ = source.token()}))
                         .take_value();
    driver.poll();
    ASSERT_TRUE(driver.gate_.started_.try_acquire_for(offload_test_wait));

    auto payload = std::make_unique<int>(42);
    const auto* const identity = payload.get();
    auto survivor = driver.loop_.submit(ruvia::run_blocking(worker, [abandoned_resource, owned = std::move(payload)]() mutable {
        return std::pair(abandoned_resource.expired(), std::move(owned));
    })).take_value();
    ASSERT_TRUE(driver.drive_until([&] {
        return driver.pool_.stats().queued_ == 1 || survivor.ready();
    }));
    ASSERT_EQ(driver.pool_.stats().queued_, 1U);
    ASSERT_FALSE(cancelled.ready());

    source.request_stop();
    ASSERT_TRUE(driver.drive_until([&] {
        return cancelled.ready();
    }));
    auto cancelled_result = std::move(cancelled).take_value();
    EXPECT_EQ(cancelled_result.status(), blocking_status::cancelled);
    EXPECT_THROW(static_cast<void>(std::move(cancelled_result).take_value()), ruvia::blocking_operation_rejected);
    // Only the waiter is released: the first callable still owns its value
    // and holds the sole pool thread, so the accepted successor cannot start.
    const auto still_busy = driver.pool_.stats();
    EXPECT_EQ(still_busy.running_, 1U);
    EXPECT_EQ(still_busy.queued_, 1U);
    EXPECT_FALSE(abandoned_resource.expired());
    EXPECT_FALSE(survivor.ready());

    driver.release_pool();
    ASSERT_TRUE(driver.drive_until([&] {
        return survivor.ready();
    }));
    auto result = std::move(survivor).take_value();
    ASSERT_EQ(result.status(), blocking_status::completed);
    const auto [abandoned_retired, value] = std::move(result).take_value();
    EXPECT_TRUE(abandoned_retired);
    ASSERT_EQ(value.get(), identity);
    EXPECT_EQ(*value, 42);
}

TEST(Ruvia, blocking_pool_join_delivers_running_value_or_exception_after_cancellation) {
    using namespace ruvia::test::blocking_pool_tests;
    for (const bool throws : {false, true}) {
        SCOPED_TRACE(throws ? "exception" : "value");
        ruvia::stop_source source;
        offload_test_driver driver(1);
        const auto worker = driver.loop_.worker();
        auto payload = std::make_shared<int>(99);
        const std::weak_ptr resource = payload;
        auto work = ruvia::run_blocking_joined(worker, [&driver, throws, owned = std::move(payload)]() mutable {
            EXPECT_TRUE(driver.hold_pool_thread());
            if (throws) {
                throw std::system_error(std::make_error_code(std::errc::io_error));
            }
            return std::move(owned);
        }, {.stop_token_ = source.token()});
        auto running = driver.loop_.submit(std::move(work)).take_value();
        driver.poll();
        ASSERT_TRUE(driver.gate_.started_.try_acquire_for(offload_test_wait));

        source.request_stop();
        driver.poll();
        EXPECT_FALSE(running.ready());

        auto queued = driver.loop_.submit(ruvia::run_blocking(worker, [] {
            return 41;
        })).take_value();
        ASSERT_TRUE(driver.drive_until([&] {
            return driver.pool_.stats().queued_ == 1 || queued.ready();
        }));
        ASSERT_EQ(driver.pool_.stats().queued_, 1U);

        std::jthread joiner([&] {
            driver.pool_.join();
        });
        // Discarding the queued offload signals that join has stopped the pool
        // while the running callable still holds its thread.
        const bool discarded = driver.drive_until([&] {
            return queued.ready();
        });
        const bool running_pending = !running.ready();
        driver.release_pool();
        joiner.join();
        EXPECT_EQ(resource.expired(), throws);

        ASSERT_TRUE(discarded);
        EXPECT_EQ(std::move(queued).take_value().status(), blocking_status::pool_stopped);
        EXPECT_TRUE(running_pending);
        EXPECT_EQ(driver.pool_.stats().completed_, 1U);
        ASSERT_TRUE(driver.drive_until([&] {
            return running.ready();
        }));
        auto result = std::move(running).take_value();
        if (throws) {
            ASSERT_EQ(result.status(), blocking_status::failed);
            try {
                static_cast<void>(std::move(result).take_value());
                ADD_FAILURE() << "the joined result lost the callable's exception";
            } catch (const std::system_error& error) {
                EXPECT_EQ(error.code(), std::errc::io_error);
            }
        } else {
            ASSERT_EQ(result.status(), blocking_status::completed);
            const auto value = std::move(result).take_value();
            ASSERT_NE(value, nullptr);
            EXPECT_EQ(value, resource.lock());
            EXPECT_EQ(*value, 99);
        }
    }
}

TEST(Ruvia, blocking_pool_late_result_honors_deadline_unless_joined) {
    using namespace ruvia::test::blocking_pool_tests;
    for (const bool joined : {false, true}) {
        SCOPED_TRACE(joined ? "run_blocking_joined" : "run_blocking");
        std::binary_semaphore sentinel{0};
        offload_test_driver driver;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
        const ruvia::operation_options options{.timeout_ = ruvia::operation_timeout(deadline)};
        auto call = [&driver] {
            return driver.hold_pool_thread() ? 42 : -1;
        };
        const auto& worker = driver.loop_.worker();
        auto root = driver.loop_.submit(joined ? ruvia::run_blocking_joined(worker, call, options) : ruvia::run_blocking(worker, call, options)).take_value();
        driver.poll();
        ASSERT_TRUE(driver.gate_.started_.try_acquire_for(offload_test_wait));
        ASSERT_FALSE(root.ready());
        ASSERT_EQ(driver.pool_.post([&sentinel] {
            sentinel.release();
        }),
            post_status::accepted);

        // Keep the worker paused until the pool has tried to publish its
        // result after the deadline, so the deadline handler cannot race it.
        std::this_thread::sleep_until(deadline);
        driver.release_pool();
        ASSERT_TRUE(sentinel.try_acquire_for(offload_test_wait));
        ASSERT_TRUE(driver.drive_until([&root] {
            return root.ready();
        }));
        auto result = std::move(root).take_value();
        if (joined) {
            ASSERT_EQ(result.status(), blocking_status::completed);
            EXPECT_EQ(std::move(result).take_value(), 42);
        } else {
            EXPECT_EQ(result.status(), blocking_status::timed_out);
        }
    }
}

TEST(Ruvia, event_loop_pool_join_joins_owned_blocking_pool_only) {
    using namespace ruvia::test::blocking_pool_tests;
    // Owned blocking pool: worker_pool::join() must wait for running pool
    // tasks to complete rather than letting ~blocking_pool() detach them.
    {
        std::binary_semaphore task_started{0};
        std::binary_semaphore release_task{0};
        std::atomic_bool task_finished{false};
        std::atomic_bool pool_joined{false};

        ruvia::worker_pool loops({
            .loop_count_ = 1,
            .blocking_pool_ = blocking_pool_options{.thread_count_ = 1, .queue_capacity_ = 4},
        });
        loops.start();
        const auto loop = loops.loop(0);
        auto* const owned_pool = loop.worker().blocking_pool();
        ASSERT_NE(owned_pool, nullptr);

        ASSERT_EQ(owned_pool->post([&] {
            task_started.release();
            ASSERT_TRUE(release_task.try_acquire_for(offload_test_wait));
            task_finished.store(true, std::memory_order_release);
        }),
            post_status::accepted);
        ASSERT_TRUE(task_started.try_acquire_for(offload_test_wait));

        std::thread joiner([&] {
            loops.join();
            pool_joined.store(true, std::memory_order_release);
        });

        // Wait until worker_pool::join() has entered owned_pool->join() and
        // closed pool admission while still blocked on the running task.
        const auto deadline = std::chrono::steady_clock::now() + offload_test_wait;
        bool pool_stopping = false;
        while (std::chrono::steady_clock::now() < deadline) {
            if (owned_pool->post([] {}) == post_status::stopping) {
                pool_stopping = true;
                break;
            }
            std::this_thread::yield();
        }
        EXPECT_TRUE(pool_stopping);
        EXPECT_FALSE(task_finished.load(std::memory_order_acquire));
        EXPECT_FALSE(pool_joined.load(std::memory_order_acquire));

        release_task.release();
        joiner.join();
        EXPECT_TRUE(pool_joined.load(std::memory_order_acquire));
        EXPECT_TRUE(task_finished.load(std::memory_order_acquire));
    }

    // Borrowed blocking pool: worker_pool::join() must not stop or join it.
    {
        blocking_pool borrowed({.thread_count_ = 1, .queue_capacity_ = 4});
        {
            ruvia::worker_pool loops({
                .loop_count_ = 1,
                .blocking_pool_ = &borrowed,
            });
            loops.start();
            const auto loop = loops.loop(0);
            EXPECT_EQ(loop.worker().blocking_pool(), &borrowed);
            loops.join();
        }
        std::binary_semaphore ran{0};
        ASSERT_EQ(borrowed.post([&] {
            ran.release();
        }),
            post_status::accepted);
        EXPECT_TRUE(ran.try_acquire_for(offload_test_wait));
        borrowed.join();
    }
}

TEST(Ruvia, blocking_result_variant_handles_special_types_and_moves_to_moved_from) {
    using namespace ruvia::test::blocking_pool_tests;
    // Result type identical to variant's other alternatives (exception_ptr, blocking_status).
    auto err_val = std::make_exception_ptr(std::runtime_error("payload"));
    auto completed_ptr = ruvia::blocking_result<std::exception_ptr>::from_value(err_val);
    EXPECT_TRUE(completed_ptr.valid());
    EXPECT_TRUE(completed_ptr.ok());
    EXPECT_TRUE(completed_ptr.completed());
    EXPECT_FALSE(completed_ptr.failed());
    EXPECT_EQ(completed_ptr.status(), blocking_status::completed);
    EXPECT_EQ(completed_ptr.error(), nullptr);
    EXPECT_EQ(completed_ptr.value(), err_val);
    EXPECT_EQ(std::move(completed_ptr).take_value(), err_val);

    auto completed_status = ruvia::blocking_result<blocking_status>::from_value(blocking_status::queue_full);
    EXPECT_TRUE(completed_status.valid());
    EXPECT_TRUE(completed_status.ok());
    EXPECT_TRUE(completed_status.completed());
    EXPECT_EQ(completed_status.status(), blocking_status::completed);
    EXPECT_EQ(completed_status.error(), nullptr);
    EXPECT_EQ(completed_status.value(), blocking_status::queue_full);

    auto failed_original = ruvia::blocking_result<int>::from_error(std::make_exception_ptr(std::runtime_error("boom")));
    auto failed_moved(std::move(failed_original));
    EXPECT_FALSE(failed_original.valid());
    EXPECT_FALSE(failed_original.ok());
    EXPECT_FALSE(failed_original.completed());
    EXPECT_FALSE(failed_original.failed());
    EXPECT_EQ(failed_original.status(), blocking_status::moved_from);
    EXPECT_EQ(failed_original.error(), nullptr);
    EXPECT_THROW((void)failed_original.value(), std::logic_error);
    EXPECT_TRUE(failed_moved.valid());
    EXPECT_FALSE(failed_moved.ok());
    EXPECT_TRUE(failed_moved.failed());
    EXPECT_NE(failed_moved.error(), nullptr);
    EXPECT_THROW((void)std::move(failed_moved).take_value(), std::runtime_error);

    auto rejected = ruvia::blocking_result<void>::from_status(blocking_status::queue_full);
    EXPECT_TRUE(rejected.valid());
    EXPECT_FALSE(rejected.ok());
    EXPECT_FALSE(rejected.completed());
    EXPECT_FALSE(rejected.failed());
    EXPECT_EQ(rejected.status(), blocking_status::queue_full);
    EXPECT_EQ(rejected.error(), nullptr);
    EXPECT_THROW(rejected.value(), ruvia::blocking_operation_rejected);
    EXPECT_THROW(static_cast<void>(ruvia::blocking_result<int>::from_status(blocking_status::completed)), std::invalid_argument);
    EXPECT_THROW(static_cast<void>(ruvia::blocking_result<int>::from_status(blocking_status::failed)), std::invalid_argument);
    EXPECT_THROW(static_cast<void>(ruvia::blocking_result<int>::from_status(blocking_status::moved_from)), std::invalid_argument);
    EXPECT_THROW(static_cast<void>(ruvia::blocking_result<int>::from_status(blocking_status{255})), std::invalid_argument);
    EXPECT_THROW(static_cast<void>(ruvia::blocking_result<int>::from_error(nullptr)), std::invalid_argument);
}

TEST(Ruvia, blocking_pool_destroys_callable_captures_before_resuming_waiter) {
    using namespace ruvia::test::blocking_pool_tests;
    offload_test_driver driver(1);
    auto capture = std::make_shared<int>(7);
    const std::weak_ptr weak_capture = capture;
    bool expired_before_resume = false;
    const auto submit_fn = [&](std::shared_ptr<int> owned) -> ruvia::task<int> {
        auto result = co_await ruvia::run_blocking(driver.loop_.worker(), [owned_inner = std::move(owned)] {
            return *owned_inner + 1;
        });
        expired_before_resume = weak_capture.expired();
        co_return std::move(result).take_value();
    };
    auto root = driver.loop_.submit(submit_fn(std::move(capture))).take_value();
    ASSERT_TRUE(driver.drive_until([&root] {
        return root.ready();
    }));
    EXPECT_TRUE(expired_before_resume);
    EXPECT_EQ(std::move(root).take_value(), 8);
}

TEST(Ruvia, blocking_pool_joined_waits_for_job_and_capture_destruction_during_worker_stop) {
    using namespace ruvia::test::blocking_pool_tests;
    offload_test_driver driver(1);
    std::binary_semaphore job_started{0};
    std::binary_semaphore allow_job_finish{0};
    std::atomic_bool captures_destroyed{false};
    struct capture_probe final {
        std::atomic_bool* destroyed_{};
        ~capture_probe() {
            if (destroyed_ != nullptr) {
                destroyed_->store(true, std::memory_order_release);
            }
        }
    };
    auto owned_probe = std::make_unique<capture_probe>();
    owned_probe->destroyed_ = &captures_destroyed;
    bool resumed_after_destruction = false;
    bool completed = false;
    const auto joined_fn = [&driver, &job_started, &allow_job_finish, &captures_destroyed, &resumed_after_destruction, &completed](std::unique_ptr<capture_probe> probe) -> ruvia::task<void> {
        auto result = co_await ruvia::run_blocking_joined(driver.loop_.worker(), [&job_started, &allow_job_finish, probe_inner = std::move(probe)] {
            job_started.release();
            EXPECT_TRUE(allow_job_finish.try_acquire_for(offload_test_wait));
        });
        resumed_after_destruction = captures_destroyed.load(std::memory_order_acquire);
        completed = true;
        EXPECT_EQ(result.status(), blocking_status::completed);
    };
    auto root = driver.loop_.submit(joined_fn(std::move(owned_probe))).take_value();

    driver.poll();
    ASSERT_TRUE(job_started.try_acquire_for(offload_test_wait));
    driver.attachment_.request_stop();
    driver.poll();
    EXPECT_FALSE(root.ready());
    EXPECT_FALSE(completed);

    allow_job_finish.release();
    ASSERT_TRUE(driver.drive_until([&root] {
        return root.ready();
    }));
    EXPECT_TRUE(completed);
    EXPECT_TRUE(resumed_after_destruction);
}

TEST(Ruvia, blocking_pool_joined_reports_receiver_move_failure_during_worker_stop) {
    using namespace ruvia::test::blocking_pool_tests;
    offload_test_driver driver;
    auto root = driver.loop_.submit(ruvia::run_blocking_joined(driver.loop_.worker(), [&driver, receiver = std::this_thread::get_id()] {
        EXPECT_TRUE(driver.hold_pool_thread());
        return receiver_move_failure(receiver);
    })).take_value();
    driver.poll();
    ASSERT_TRUE(driver.gate_.started_.try_acquire_for(offload_test_wait));
    driver.attachment_.request_stop();
    driver.poll();
    EXPECT_FALSE(root.ready());

    driver.release_pool();
    ASSERT_TRUE(driver.drive_until([&root] {
        return root.ready();
    }));
    auto result = std::move(root).take_value();
    ASSERT_EQ(result.status(), blocking_status::failed);
    EXPECT_THROW((void)std::move(result).take_value(), std::runtime_error);
}

TEST(Ruvia, blocking_pool_cold_offloads_never_follow_a_reused_pool_address) {
    ruvia::worker_pool loops({.loop_count_ = 1});
    loops.start();
    const auto loop = loops.loop(0);
    const ruvia::blocking_pool_options options{.thread_count_ = 1, .queue_capacity_ = 1};
    std::optional<ruvia::blocking_pool> pool(std::in_place, options);
    auto detached = ruvia::run_blocking(*pool, loop.worker(), [] {
        return 1;
    });
    auto joined = ruvia::run_blocking_joined(*pool, loop.worker(), [] {
        return 2;
    });
    pool.emplace(options);
    const auto first = loop.submit(std::move(detached)).take_value().take_value();
    const auto second = loop.submit(std::move(joined)).take_value().take_value();
    EXPECT_EQ(first.status(), ruvia::blocking_status::pool_stopped);
    EXPECT_EQ(second.status(), ruvia::blocking_status::pool_stopped);
    loops.join();
}

TEST(Ruvia, run_blocking_and_run_blocking_joined_reject_null_callables_and_support_explicit_pool_isolation) {
    static_assert(ruvia::blocking_result_value<void>);
    static_assert(ruvia::blocking_result_value<int>);
    static_assert(ruvia::blocking_result_value<std::unique_ptr<int>>);
    static_assert(!ruvia::blocking_result_value<const int>);
    static_assert(!ruvia::blocking_result_value<int&>);
    static_assert(!noexcept(std::declval<ruvia::blocking_pool&>().join()));

    asio::io_context io;
    // Attach without a default blocking pool to verify explicit-pool isolation.
    ruvia::event_loop_attachment attachment(io, {.queue_capacity_ = 8, .blocking_pool_ = nullptr});
    const auto loop = attachment.loop();
    const auto worker = loop.worker();
    ruvia::blocking_pool explicit_pool({.thread_count_ = 1, .queue_capacity_ = 8});

    void (*null_fn_ptr)() = nullptr;
    const std::function<void()> null_std_fn{};
    const ruvia::function_ref<void()> null_fn_ref{};
    EXPECT_THROW((void)ruvia::run_blocking(worker, null_fn_ptr), std::invalid_argument);
    EXPECT_THROW((void)ruvia::run_blocking(worker, null_std_fn), std::invalid_argument);
    EXPECT_THROW((void)ruvia::run_blocking(worker, null_fn_ref), std::invalid_argument);
    EXPECT_THROW((void)ruvia::run_blocking(worker, ruvia::move_only_function<void()>{}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::run_blocking(worker, ruvia::move_only_function<void() noexcept>{}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::run_blocking(explicit_pool, worker, null_fn_ptr), std::invalid_argument);
    EXPECT_THROW((void)ruvia::run_blocking_joined(worker, null_fn_ptr), std::invalid_argument);
    EXPECT_THROW((void)ruvia::run_blocking_joined(worker, null_std_fn), std::invalid_argument);
    EXPECT_THROW((void)ruvia::run_blocking_joined(worker, null_fn_ref), std::invalid_argument);
    EXPECT_THROW((void)ruvia::run_blocking_joined(worker, ruvia::move_only_function<void() noexcept>{}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::run_blocking_joined(explicit_pool, worker, null_fn_ptr), std::invalid_argument);
    EXPECT_THROW((void)ruvia::run_blocking_joined(explicit_pool, worker, ruvia::move_only_function<void()>{}), std::invalid_argument);

    bool isolation_verified = false;
    const auto exercise = [&]() -> ruvia::task<void> {
        const auto no_default = co_await ruvia::run_blocking(worker, [] {
            return 1;
        });
        const auto no_default_joined = co_await ruvia::run_blocking_joined(worker, [] {
            return 2;
        });
        auto explicit_unjoined = co_await ruvia::run_blocking(explicit_pool, worker, [] {
            return 31;
        });
        auto explicit_joined = co_await ruvia::run_blocking_joined(explicit_pool, worker, [] {
            return 42;
        });
        isolation_verified = no_default.status() == ruvia::blocking_status::unavailable &&
            no_default_joined.status() == ruvia::blocking_status::unavailable &&
            explicit_unjoined.completed() && std::move(explicit_unjoined).take_value() == 31 &&
            explicit_joined.completed() && std::move(explicit_joined).take_value() == 42;
        attachment.request_stop();
    };
    auto root = loop.submit(exercise()).take_value();
    attachment.run();
    std::move(root).take_value();
    explicit_pool.join();
    EXPECT_TRUE(isolation_verified);
}

TEST(Ruvia, blocking_pool_joined_deadline_races_with_pool_claim_and_completion) {
    using namespace ruvia::test::blocking_pool_tests;
    offload_test_driver driver(16);
    constexpr int iterations = 128;
    const auto exercise = [&]() -> ruvia::task<int> {
        int sum = 0;
        for (int index = 0; index < iterations; ++index) {
            const ruvia::operation_options options{.timeout_ = ruvia::operation_timeout(std::chrono::seconds(5))};
            auto result = co_await ruvia::run_blocking_joined(driver.loop_.worker(), [index] {
                return index;
            }, options);
            EXPECT_TRUE(result.completed());
            sum += std::move(result).take_value();
        }
        co_return sum;
    };
    auto root = driver.loop_.submit(exercise()).take_value();
    ASSERT_TRUE(driver.drive_until([&root] {
        return root.ready();
    }));
    EXPECT_EQ(std::move(root).take_value(), iterations * (iterations - 1) / 2);
}
