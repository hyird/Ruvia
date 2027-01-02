#include "ruvia/blocking_pool.h"

#include <array>
#include <atomic>
#include <chrono>
#include <concepts>
#include <cstddef>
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
#include <string>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>

#include <asio/io_context.hpp>
#include <asio/post.hpp>
#include <gtest/gtest.h>

#include "handoff_fixture.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/function_ref.h"
#include "ruvia/move_only_function.h"
#include "ruvia/operation_options.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_pool.h"

namespace ruvia::test::blocking_pool_tests {

template <typename value_type>
concept separated_blocking_result_access = requires(blocking_result<value_type>& result, const blocking_result<value_type>& constant) {
    { result.value() } -> std::same_as<std::conditional_t<std::is_void_v<value_type>, void, std::add_lvalue_reference_t<const value_type>>>;
    { constant.value() } -> std::same_as<std::conditional_t<std::is_void_v<value_type>, void, std::add_lvalue_reference_t<const value_type>>>;
    { std::move(result).take_value() } -> std::same_as<value_type>;
} && (!requires(blocking_result<value_type>& r) { r.take_value(); }) && (!requires(blocking_result<value_type>& r) { std::move(r).value(); }) && (!requires(const blocking_result<value_type>& r) { std::move(r).value(); }) && (!requires(const blocking_result<value_type>& r) { std::move(r).take_value(); });

template <typename result_type>
concept borrows_as_double = requires(const result_type& result) { result.template value<double>(); };
template <typename result_type>
concept blocking_result_returns_error_by_value = requires(const result_type& result, result_type&& rvalue) {
    { result.error() } -> std::same_as<std::exception_ptr>;
    { std::move(rvalue).error() } -> std::same_as<std::exception_ptr>;
};
using stateless_fn = decltype([] {
    return 1;
});
struct lvalue_result_fn final {
    int v_{0};
    int& operator()() noexcept {
        return v_;
    }
};
struct rvalue_result_fn final {
    int v_{0};
    int&& operator()() noexcept {
        return std::move(v_);
    }
};

static_assert(separated_blocking_result_access<int> && separated_blocking_result_access<void> && separated_blocking_result_access<std::unique_ptr<int>>);
static_assert(!borrows_as_double<blocking_result<int>> && !borrows_as_double<delivery_result<int, post_status, post_status::accepted, int>>);
static_assert(blocking_result_returns_error_by_value<blocking_result<std::string>> && blocking_result_returns_error_by_value<const blocking_result<std::string>>);
static_assert(blocking_callable<stateless_fn> && !blocking_callable<stateless_fn&> && !blocking_callable<std::reference_wrapper<stateless_fn>> && !blocking_callable<const std::reference_wrapper<const stateless_fn>>);
static_assert(!blocking_callable<lvalue_result_fn> && !blocking_callable<rvalue_result_fn>);
static_assert(blocking_result_value<void> && blocking_result_value<int> && blocking_result_value<std::unique_ptr<int>> && !blocking_result_value<const int> && !blocking_result_value<int&>);
static_assert(!noexcept(std::declval<blocking_pool&>().join()));

constexpr auto offload_wait = std::chrono::seconds(5);

struct thread_gate final {
    std::binary_semaphore started_{0};
    std::binary_semaphore release_{0};

    void occupy(blocking_pool& pool) {
        ASSERT_EQ(pool.post([this] {
            started_.release();
            release_.acquire();
        }),
            post_status::accepted);
        started_.acquire();
    }
};

struct blocking_worker_fixture final {
    thread_gate gate_;
    blocking_pool pool_;
    asio::io_context io_;
    worker_attachment attachment_;
    const worker_ref worker_{attachment_.worker()};
    bool released_{false};

    explicit blocking_worker_fixture(blocking_pool_options opts = {.thread_count_ = 1, .queue_capacity_ = 4}, std::size_t worker_queue = 8) :
        pool_(opts),
        attachment_(io_, {.queue_capacity_ = worker_queue, .blocking_pool_ = &pool_}) {}

    ~blocking_worker_fixture() {
        release_pool();
        pool_.join();
        if (attachment_.valid()) {
            attachment_.request_stop();
            EXPECT_TRUE(drive_until([this] {
                return !attachment_.valid();
            }));
        }
    }

    template <typename... task_types>
    void run_and_join(task_types&&... tasks) {
        run_worker_tasks(attachment_, std::forward<task_types>(tasks)...);
        pool_.join();
    }

    [[nodiscard]] bool hold_pool_thread() {
        gate_.started_.release();
        return gate_.release_.try_acquire_for(2 * offload_wait);
    }

    void release_pool() {
        if (!std::exchange(released_, true)) {
            gate_.release_.release();
        }
    }

    void occupy_thread() {
        ASSERT_EQ(pool_.post([this] {
            EXPECT_TRUE(hold_pool_thread());
        }),
            post_status::accepted);
        ASSERT_TRUE(gate_.started_.try_acquire_for(offload_wait));
    }

    void poll() {
        if (attachment_.valid()) {
            const worker_runner_guard runner(attachment_);
            io_.poll();
            return;
        }
        io_.poll();
    }

    [[nodiscard]] bool drive_until(auto ready) {
        const auto limit = std::chrono::steady_clock::now() + offload_wait;
        std::optional<worker_runner_guard> runner;
        if (attachment_.valid()) {
            runner.emplace(attachment_);
        }
        while (!ready() && std::chrono::steady_clock::now() < limit && io_.run_one_until(limit) != 0) {
        }
        return ready();
    }
};

struct receiver_move_failure final {
    std::thread::id receiver_;
    explicit receiver_move_failure(std::thread::id r) noexcept :
        receiver_(r) {}
    receiver_move_failure(const receiver_move_failure&) = delete;
    receiver_move_failure(receiver_move_failure&& o) :
        receiver_(o.receiver_) {
        if (std::this_thread::get_id() == receiver_) {
            throw std::runtime_error("receiver move failed");
        }
    }
};

struct delivery_move_error final : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct delivery_move_failure final {
    const std::atomic_bool& armed_;
    explicit delivery_move_failure(const std::atomic_bool& a) noexcept :
        armed_(a) {}
    delivery_move_failure(delivery_move_failure&& o) :
        armed_(o.armed_) {
        if (armed_.load(std::memory_order_relaxed)) {
            throw delivery_move_error("blocking result delivery");
        }
    }
};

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

}  // namespace ruvia::test::blocking_pool_tests

TEST(Ruvia, blocking_pool_options_fifo_retry_and_isolation) {
    using namespace ruvia::test::blocking_pool_tests;
    {
        ruvia::blocking_pool pool;
        EXPECT_GE(pool.thread_count(), 2U);
        EXPECT_LE(pool.thread_count(), 8U);
        EXPECT_EQ(pool.queue_capacity(), pool.thread_count() * 64);
        pool.request_stop();
        pool.join();
    }
    constexpr auto maximum = (std::numeric_limits<std::size_t>::max)();
    EXPECT_THROW((void)ruvia::blocking_pool({.thread_count_ = maximum / 64 + 1}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::blocking_pool({.thread_count_ = maximum / 64}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::blocking_pool({.thread_count_ = maximum, .queue_capacity_ = 1}), std::invalid_argument);

    // FIFO ordering and queue capacity recovery across rounds.
    for (const std::size_t capacity : {1, 3, 8}) {
        std::size_t next = 0;
        std::array<std::size_t, 8> observed{};
        thread_gate gate;
        std::binary_semaphore completed{0};
        ruvia::blocking_pool pool({.thread_count_ = 1, .queue_capacity_ = capacity});
        EXPECT_EQ(pool.queue_capacity(), capacity);
        for (std::size_t round = 0; round != 4; ++round) {
            next = 0;
            gate.occupy(pool);
            for (std::size_t i = 0; i != capacity; ++i) {
                EXPECT_EQ(pool.post([&next, &observed, &completed, i, round, capacity] {
                    observed[next++] = round * capacity + i;
                    if (i + 1 == capacity) {
                        completed.release();
                    }
                }),
                    ruvia::post_status::accepted);
            }
            EXPECT_EQ(pool.stats().queued_, capacity);
            EXPECT_EQ(pool.post([] {}), ruvia::post_status::queue_full);
            gate.release_.release();
            completed.acquire();
            for (std::size_t i = 0; i != capacity; ++i) {
                EXPECT_EQ(observed[i], round * capacity + i);
            }
        }
        pool.join();
    }

    // Empty post validation, rejected callable retry on same/fresh pool, and stop isolation.
    {
        thread_gate gate;
        std::binary_semaphore filler_done{0};
        std::promise<int> completion, retry_promise;
        auto result = completion.get_future();
        auto retry_result = retry_promise.get_future();
        ruvia::blocking_pool pool({.thread_count_ = 1, .queue_capacity_ = 1});
        EXPECT_THROW((void)pool.post({}), std::invalid_argument);
        gate.occupy(pool);
        ASSERT_EQ(pool.post([&filler_done] {
            filler_done.release();
        }),
            ruvia::post_status::accepted);
        auto full = pool.post([owned = std::make_unique<int>(7), p = std::move(completion)]() mutable {
            p.set_value(owned ? *owned : -1);
        });
        gate.release_.release();
        ASSERT_EQ(full.status(), ruvia::post_status::queue_full);
        auto returned = std::move(full).take_rejected();
        EXPECT_EQ(full.rejected(), nullptr);
        ASSERT_TRUE(filler_done.try_acquire_for(offload_wait));
        ASSERT_EQ(pool.post(std::move(returned)), ruvia::post_status::accepted);
        EXPECT_EQ(result.get(), 7);
        pool.join();
        const auto stats = pool.stats();
        EXPECT_TRUE(stats.completed_ == 3U && stats.rejected_ == 1U && stats.discarded_ == 0U);

        auto refused = pool.post([p = std::move(retry_promise)]() mutable {
            p.set_value(42);
        });
        ASSERT_EQ(refused.status(), ruvia::post_status::stopping);
        EXPECT_EQ(pool.stats().discarded_, 1U);
        ruvia::blocking_pool fresh({.thread_count_ = 1, .queue_capacity_ = 1});
        ASSERT_EQ(fresh.post(std::move(refused).take_rejected()), ruvia::post_status::accepted);
        EXPECT_EQ(retry_result.get(), 42);
        fresh.join();
    }
}

TEST(Ruvia, blocking_pool_join_destruction_discard_cleanup_and_reentrant_moves) {
    using namespace ruvia::test::blocking_pool_tests;

    // 1. join() and destructor wait for running & idle threads.
    for (const bool by_dtor : {false, true}) {
        SCOPED_TRACE(by_dtor);
        thread_gate gate;
        std::atomic_bool finished{false};
        std::promise<void> done_p;
        auto done = done_p.get_future();
        auto pool = std::make_unique<ruvia::blocking_pool>(ruvia::blocking_pool_options{.thread_count_ = 1});
        ASSERT_EQ(pool->post([&] {
            gate.started_.release();
            gate.release_.acquire();
            finished.store(true, std::memory_order_release);
        }),
            ruvia::post_status::accepted);
        gate.started_.acquire();
        std::thread waiter([&] {
            if (by_dtor) {
                pool.reset();
            } else {
                pool->join();
            }
            done_p.set_value();
        });
        EXPECT_EQ(done.wait_for(std::chrono::milliseconds(50)), std::future_status::timeout);
        gate.release_.release();
        waiter.join();
        EXPECT_TRUE(finished.load(std::memory_order_acquire));
    }

    // 2. Stop discards queued work while join waits for discard cleanup (which reenters stats/stop/post/join).
    {
        thread_gate gate;
        std::binary_semaphore discard_started{0}, release_discard{0};
        std::atomic_bool await_discard{false};
        std::atomic_int destroyed{0}, ran{0}, rejected{0};
        ruvia::blocking_pool pool({.thread_count_ = 1, .queue_capacity_ = 2});
        gate.occupy(pool);
        auto probe = std::shared_ptr<int>(new int(17), [&](int* v) {
            (void)pool.stats();
            if (await_discard.load(std::memory_order_acquire)) {
                discard_started.release();
                release_discard.acquire();
                pool.request_stop();
                rejected.fetch_add(pool.post([] {}) == ruvia::post_status::stopping ? 1 : 0, std::memory_order_relaxed);
                pool.join();
            }
            delete v;
            destroyed.fetch_add(1, std::memory_order_relaxed);
        });
        ASSERT_EQ(pool.post([probe = std::move(probe), &ran] {
            ran.fetch_add(*probe);
        }),
            ruvia::post_status::accepted);
        await_discard.store(true, std::memory_order_release);
        std::thread stopper([&] {
            pool.request_stop();
        });
        ASSERT_TRUE(discard_started.try_acquire_for(offload_wait));
        gate.release_.release();
        std::promise<void> join_started, join_finished;
        auto joined = join_finished.get_future();
        std::thread joiner([&] {
            join_started.set_value();
            pool.join();
            join_finished.set_value();
        });
        join_started.get_future().wait();
        EXPECT_EQ(joined.wait_for(std::chrono::milliseconds(20)), std::future_status::timeout);
        release_discard.release();
        stopper.join();
        joiner.join();
        const auto s = pool.stats();
        EXPECT_TRUE(destroyed.load() == 1 && rejected.load() == 1 && ran.load() == 0);
        EXPECT_TRUE(s.queued_ == 0U && s.running_ == 0U && s.completed_ == 1U && s.discarded_ == 2U);
    }

    // 3. Canonical reentrant callable move during post (stop before publish & reentrant join rejection).
    {
        struct move_state final {
            ruvia::blocking_pool* pool_;
            bool stop_mode_;
            std::atomic<int> moves_{0};
            std::atomic<int> destroyed_{0};
            bool join_rejected_{false};
        };
        struct moving_task final {
            move_state* state_;
            bool owns_{true};
            explicit moving_task(move_state& state) noexcept :
                state_(&state) {}
            moving_task(const moving_task&) = delete;
            moving_task(moving_task&& o) noexcept :
                state_(o.state_),
                owns_(std::exchange(o.owns_, false)) {
                (void)state_->pool_->stats();
                if (state_->moves_.fetch_add(1) + 1 == 3) {
                    if (state_->stop_mode_) {
                        state_->pool_->request_stop();
                    } else {
                        try {
                            state_->pool_->join();
                        } catch (const std::logic_error&) {
                            state_->join_rejected_ = true;
                        }
                    }
                }
            }
            ~moving_task() {
                if (owns_) {
                    state_->destroyed_.fetch_add(1);
                }
            }
            void operator()() const noexcept {}
        };
        for (const bool stop_mode : {false, true}) {
            SCOPED_TRACE(stop_mode);
            thread_gate gate;
            ruvia::blocking_pool pool({.thread_count_ = 1, .queue_capacity_ = stop_mode ? 2U : 1U});
            move_state state{&pool, stop_mode};
            if (stop_mode) {
                gate.occupy(pool);
                ASSERT_EQ(pool.post([] {}), ruvia::post_status::accepted);
            }
            ruvia::move_only_function<void()> fn{moving_task(state)};
            auto outcome = pool.post(std::move(fn));
            if (stop_mode) {
                gate.release_.release();
                EXPECT_EQ(outcome.status(), ruvia::post_status::stopping);
                EXPECT_EQ(state.destroyed_.load(), 0);
                (void)std::move(outcome).take_rejected();
                pool.join();
                EXPECT_EQ(state.destroyed_.load(), 1);
                EXPECT_EQ(pool.stats().discarded_, 2U);
            } else {
                pool.join();
                EXPECT_TRUE(state.join_rejected_);
            }
        }
    }
}

TEST(Ruvia, blocking_pool_join_throws_on_forbidden_threads) {
    using namespace ruvia::test::blocking_pool_tests;
    {
        ruvia::blocking_pool pool({.thread_count_ = 1, .queue_capacity_ = 1});
        std::promise<void> done;
        ASSERT_EQ(pool.post([&] {
            EXPECT_THROW(pool.join(), std::logic_error);
            done.set_value();
        }).status(),
            ruvia::post_status::accepted);
        done.get_future().wait();
        pool.join();
    }
    {
        blocking_worker_fixture fix({.thread_count_ = 1, .queue_capacity_ = 1});
        ASSERT_TRUE(fix.worker_.post([&] {
            EXPECT_THROW(fix.pool_.join(), std::logic_error);
            fix.attachment_.request_stop();
        }).accepted());
        fix.attachment_.run();
    }
}

TEST(RuviaDeathTest, blocking_pool_joined_job_cannot_join_its_waiting_worker) {
    ASSERT_EXIT(
        {
            ruvia::test::arm_death_watchdog(std::chrono::seconds(10));
            ruvia::blocking_pool offload({.thread_count_ = 1});
            ruvia::worker_pool workers({.worker_count_ = 1, .blocking_pool_ = &offload});
            workers.start();
            const auto worker = workers.worker(0);
            auto submitted = worker.submit(ruvia::run_blocking_joined(worker, [&workers] {
                try {
                    workers.join();
                } catch (const std::logic_error&) {
                    return true;
                }
                return false;
            }));
            if (!submitted.ok()) {
                std::_Exit(EXIT_FAILURE);
            }
            auto root = std::move(submitted).take_value();
            const auto result = std::move(root).take_value();
            const bool rejected = result.value() && worker.accepting();
            workers.join();
            offload.join();
            std::_Exit(rejected ? EXIT_SUCCESS : EXIT_FAILURE);
        },
        ::testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(RuviaDeathTest, blocking_pool_discarded_joined_capture_cannot_join_its_waiting_worker) {
    ASSERT_EXIT(
        {
            ruvia::test::arm_death_watchdog(std::chrono::seconds(10));
            ruvia::blocking_pool offload({.thread_count_ = 1});
            ruvia::test::blocking_pool_tests::thread_gate gate;
            gate.occupy(offload);
            ruvia::worker_pool workers({.worker_count_ = 1, .blocking_pool_ = nullptr});
            workers.start();
            const auto worker = workers.worker(0);
            bool rejected = false;
            auto capture = std::shared_ptr<void>(nullptr, [&workers, &rejected](void*) noexcept {
                try {
                    workers.join();
                } catch (const std::logic_error&) {
                    rejected = true;
                }
            });
            auto submitted = worker.submit(ruvia::run_blocking_joined(offload, worker, [owned = std::move(capture)] {
                std::_Exit(EXIT_FAILURE);
            }));
            // The marker runs after the root has suspended on the queued job.
            std::promise<void> queued;
            const auto marker = worker.post([&queued] {
                queued.set_value();
            });
            if (!submitted.ok() || !marker.accepted()) {
                std::_Exit(EXIT_FAILURE);
            }
            queued.get_future().wait();
            offload.request_stop();
            gate.release_.release();
            auto root = std::move(submitted).take_value();
            const auto result = std::move(root).take_value();
            const bool discarded = rejected && worker.accepting() && result.status() == ruvia::blocking_status::pool_stopped;
            workers.join();
            offload.join();
            std::_Exit(discarded ? EXIT_SUCCESS : EXIT_FAILURE);
        },
        ::testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(RuviaDeathTest, blocking_pool_destroy_terminates_on_forbidden_threads) {
    ASSERT_EXIT(
        {
            ruvia::test::exit_success_on_terminate();
            ruvia::test::arm_death_watchdog(std::chrono::seconds(10));
            auto pool = std::make_unique<ruvia::blocking_pool>(ruvia::blocking_pool_options{.thread_count_ = 1, .queue_capacity_ = 1});
            std::promise<void> completed;
            if (pool->post([&pool, &completed] {
                ruvia::test::exit_success_on_terminate();
                pool.reset();
                completed.set_value();
            }) == ruvia::post_status::accepted) {
                completed.get_future().wait();
            }
            std::_Exit(EXIT_FAILURE);
        },
        ::testing::ExitedWithCode(EXIT_SUCCESS), "");

    ASSERT_EXIT(
        {
            ruvia::test::exit_success_on_terminate();
            ruvia::test::arm_death_watchdog(std::chrono::seconds(10));
            auto pool = std::make_unique<ruvia::blocking_pool>(ruvia::blocking_pool_options{.thread_count_ = 1, .queue_capacity_ = 1});
            ruvia::test::handoff_worker owner(8, pool.get());
            if (owner.worker_.post([&pool, &owner] {
                pool.reset();
                owner.attachment_.request_stop();
            }) == ruvia::post_status::accepted) {
                owner.attachment_.run();
            }
            std::_Exit(EXIT_FAILURE);
        },
        ::testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(RuviaDeathTest, blocking_pool_join_rejects_from_thread_local_destructor) {
    using namespace ruvia::test::blocking_pool_tests;
    ASSERT_EXIT(
        {
            ruvia::blocking_pool pool({.thread_count_ = 1, .queue_capacity_ = 1});
            std::atomic<bool> rejected{false};
            std::promise<void> init;
            if (pool.post([&pool, &rejected, &init] {
                thread_local blocking_pool_tls_join_probe probe;
                probe.pool_ = &pool;
                probe.rejected_ = &rejected;
                init.set_value();
            }) != ruvia::post_status::accepted) {
                std::_Exit(EXIT_FAILURE);
            }
            init.get_future().wait();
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

TEST(Ruvia, blocking_pool_results_progress_move_failures_and_result_api) {
    using namespace ruvia::test::blocking_pool_tests;

    // 1. blocking_result value/error/status/move-from/validation contracts.
    {
        std::string raw(200, 'b');
        const char* const ptr = raw.data();
        auto outcome = ruvia::blocking_result<std::string>::from_value(std::move(raw));
        EXPECT_EQ(outcome.value().data(), ptr);
        EXPECT_EQ(std::move(outcome).take_value().data(), ptr);
        ruvia::blocking_result<void>::from_value().take_value();

        auto err_val = std::make_exception_ptr(std::runtime_error("payload"));
        auto ptr_res = ruvia::blocking_result<std::exception_ptr>::from_value(err_val);
        EXPECT_TRUE(ptr_res.ok() && ptr_res.completed() && !ptr_res.failed() && ptr_res.error() == nullptr);
        EXPECT_EQ(std::move(ptr_res).take_value(), err_val);

        auto st_res = ruvia::blocking_result<ruvia::blocking_status>::from_value(ruvia::blocking_status::queue_full);
        EXPECT_EQ(st_res.status(), ruvia::blocking_status::completed);
        EXPECT_EQ(st_res.value(), ruvia::blocking_status::queue_full);

        auto failed = ruvia::blocking_result<int>::from_error(std::make_exception_ptr(std::runtime_error("boom")));
        auto moved(std::move(failed));
        EXPECT_TRUE(!failed.valid() && !failed.has_value() && failed.status() == ruvia::blocking_status::failed && failed.failed() && failed.error() == nullptr && moved.failed());
        EXPECT_THROW((void)failed.value(), std::logic_error);
        EXPECT_THROW((void)std::move(moved).take_value(), std::runtime_error);

        auto rejected = ruvia::blocking_result<void>::from_status(ruvia::blocking_status::queue_full);
        EXPECT_THROW(rejected.value(), ruvia::blocking_operation_rejected);
        for (const auto bad : {ruvia::blocking_status::completed, ruvia::blocking_status::failed, ruvia::blocking_status{255}}) {
            EXPECT_THROW((void)ruvia::blocking_result<int>::from_status(bad), std::invalid_argument);
        }
        EXPECT_THROW((void)ruvia::blocking_result<int>::from_error(nullptr), std::invalid_argument);
    }

    // 2. End-to-end results (value, exception, void, move-only, receiver/delivery move failure, worker progress, yielding cross-thread move).
    struct yielding_result final {
        int value_;
        explicit yielding_result(int v) noexcept :
            value_(v) {}
        yielding_result(const yielding_result&) = delete;
        yielding_result(yielding_result&& o) noexcept :
            value_(std::exchange(o.value_, -1)) {
            std::this_thread::yield();
        }
    };
    blocking_worker_fixture fix({.thread_count_ = 2});
    fix.run_and_join(
        [](ruvia::worker_ref worker) -> ruvia::task<void> {
        EXPECT_EQ(std::move(co_await ruvia::run_blocking(worker, [] {
            return 42;
        })).take_value(),
            42);
        using wide_ms = std::chrono::duration<std::uint64_t, std::milli>;
        EXPECT_EQ(std::move(co_await ruvia::run_blocking(worker, [] {
            return 17;
        }, {.timeout_ = wide_ms::max()}))
                      .take_value(),
            17);

        auto thrown = co_await ruvia::run_blocking(worker, []() -> int {
            throw std::system_error(std::make_error_code(std::errc::permission_denied));
        });
        const auto err = thrown.error();
        auto relocated = std::move(thrown);
        EXPECT_FALSE(thrown.valid());
        EXPECT_EQ(thrown.status(), ruvia::blocking_status::failed);
        EXPECT_THROW((void)std::move(thrown).take_value(), std::logic_error);
        EXPECT_TRUE(relocated.failed() && relocated.error() == err);
        EXPECT_THROW((void)std::move(relocated).take_value(), std::system_error);

        std::atomic_bool ran{false};
        auto empty = co_await ruvia::run_blocking(worker, [&ran] {
            ran.store(true);
        });
        EXPECT_TRUE(empty.completed() && ran.load());
        std::move(empty).take_value();

        auto ptr = std::move(co_await ruvia::run_blocking(worker, [] {
            return std::make_unique<int>(7);
        })).take_value();
        EXPECT_TRUE(ptr != nullptr && *ptr == 7);

        const auto rx = std::this_thread::get_id();
        auto rx_fail = co_await ruvia::run_blocking(worker, [rx] {
            return receiver_move_failure(rx);
        });
        EXPECT_EQ(rx_fail.status(), ruvia::blocking_status::failed);
        EXPECT_THROW((void)std::move(rx_fail).take_value(), std::runtime_error);

        std::atomic_bool armed{false};
        const auto arm = [](std::atomic_bool* f) noexcept {
            f->store(true, std::memory_order_relaxed);
        };
        auto tx_fail = co_await ruvia::run_blocking(worker, [t = std::unique_ptr<std::atomic_bool, decltype(arm)>(&armed, arm)] {
            return delivery_move_failure(*t);
        });
        EXPECT_EQ(tx_fail.status(), ruvia::blocking_status::failed);
        EXPECT_THROW((void)std::move(tx_fail).take_value(), delivery_move_error);

        for (int v = 0; v < 64; ++v) {
            auto res = co_await ruvia::run_blocking(worker, [v] {
                return yielding_result(v);
            });
            EXPECT_TRUE(res.completed() && std::as_const(res).value().value_ == v && std::move(res).take_value().value_ == v);
        }
    }(fix.worker_),
        [](ruvia::worker_ref worker) -> ruvia::task<void> {
        std::atomic_int order{0};
        int blocking_order = -1, free_order = -1;
        ruvia::task_group scope(worker);
        scope.spawn([](ruvia::worker_ref w, std::atomic_int& seq, int& obs) -> ruvia::task<void> {
            EXPECT_TRUE((co_await ruvia::run_blocking(w, [] {
                std::this_thread::sleep_for(std::chrono::milliseconds(30));
            })).completed());
            obs = seq.fetch_add(1);
        }(worker, order, blocking_order));
        scope.spawn([](std::atomic_int& seq, int& obs) -> ruvia::task<void> {
            obs = seq.fetch_add(1);
            co_return;
        }(order, free_order));
        co_await scope.join();
        EXPECT_EQ(free_order, 0);
        EXPECT_EQ(blocking_order, 1);
    }(fix.worker_));
    EXPECT_EQ(fix.pool_.stats().running_, 0U);
}

TEST(Ruvia, blocking_pool_timeout_full_worker_stop_nulls_and_ownership) {
    using namespace ruvia::test::blocking_pool_tests;

    // 1. Timeout abandons capture; throwing callable move frees slot & queue_full rejects; worker stop releases & refuses.
    {
        std::weak_ptr<int> abandoned;
        {
            thread_gate gate;
            blocking_worker_fixture fix({.thread_count_ = 2});
            fix.run_and_join([&](ruvia::worker_ref worker) -> ruvia::task<void> {
                auto owned = std::make_shared<int>(1);
                abandoned = owned;
                auto timed_out = co_await ruvia::run_blocking(worker, [&gate, owned = std::move(owned)]() mutable {
                    gate.release_.acquire();
                    return std::move(owned);
                }, {.timeout_ = std::chrono::milliseconds(20)});
                EXPECT_EQ(timed_out.status(), ruvia::blocking_status::timed_out);
                EXPECT_THROW((void)std::move(timed_out).take_value(), ruvia::blocking_operation_rejected);
                gate.release_.release();
                EXPECT_EQ(std::move(co_await ruvia::run_blocking(worker, [] {
                    return 9;
                }, {.timeout_ = std::chrono::seconds(30)}))
                              .take_value(),
                    9);
            }(fix.worker_));
        }
        EXPECT_TRUE(abandoned.expired());
    }
    {
        blocking_worker_fixture fix({.thread_count_ = 1, .queue_capacity_ = 1});
        fix.occupy_thread();
        fix.run_and_join([&fix](ruvia::worker_ref worker) -> ruvia::task<void> {
            ruvia::function_ref<void()> on_transfer;
            auto throwing = ruvia::run_blocking(worker, ruvia::test::rejected_offload(on_transfer));
            auto full = ruvia::run_blocking(worker, ruvia::test::rejected_offload(on_transfer));
            const auto fail = [&fix] {
                EXPECT_EQ(fix.pool_.stats().queued_, fix.pool_.queue_capacity());
                EXPECT_EQ(fix.pool_.post([] {}), ruvia::post_status::queue_full);
                throw std::logic_error("moving offload failed");
            };
            on_transfer = fail;
            EXPECT_THROW((void)co_await std::move(throwing), std::logic_error);
            EXPECT_EQ(fix.pool_.stats().queued_, 0U);
            EXPECT_EQ(fix.pool_.post([] {}), ruvia::post_status::accepted);
            EXPECT_EQ((co_await std::move(full)).status(), ruvia::blocking_status::queue_full);
            fix.release_pool();
            EXPECT_EQ(fix.pool_.stats().rejected_, 2U);
            EXPECT_EQ(fix.pool_.stats().discarded_, 0U);
        }(fix.worker_));
    }
    {
        blocking_worker_fixture fix({.thread_count_ = 1});
        std::atomic_bool ran_after{false};
        fix.run_and_join([&](ruvia::worker_ref worker) -> ruvia::task<void> {
            asio::post(ruvia::asio_executor(fix.worker_), [&] {
                fix.attachment_.request_stop();
            });
            EXPECT_EQ((co_await ruvia::run_blocking(worker, [&fix] {
                EXPECT_TRUE(fix.hold_pool_thread());
                return 5;
            })).status(),
                ruvia::blocking_status::worker_stopping);
            EXPECT_EQ((co_await ruvia::run_blocking(worker, [&ran_after] {
                ran_after.store(true);
                return 1;
            })).status(),
                ruvia::blocking_status::worker_stopping);
            fix.release_pool();
        }(fix.worker_));
        EXPECT_FALSE(ran_after.load());
    }

    // 2. Pre-submission checks (settled stop/deadline, bad timeout, wrong worker, null callables) & explicit pool isolation.
    {
        blocking_worker_fixture fix({.thread_count_ = 1});
        ruvia::test::handoff_worker other;
        EXPECT_TRUE(fix.worker_.blocking_pool() == &fix.pool_ && other.worker_.blocking_pool() == nullptr && ruvia::worker_ref{}.blocking_pool() == nullptr);
        std::atomic_bool ran{false};
        fix.run_and_join([&](ruvia::worker_ref worker) -> ruvia::task<void> {
            ruvia::stop_source stopped;
            stopped.request_stop();
            auto mark = [&ran] {
                ran.store(true);
            };
            EXPECT_EQ((co_await ruvia::run_blocking(worker, mark, {.stop_token_ = stopped.token()})).status(), ruvia::blocking_status::cancelled);
            EXPECT_EQ((co_await ruvia::run_blocking(worker, mark, {.timeout_ = ruvia::operation_timeout(std::chrono::steady_clock::time_point{})})).status(), ruvia::blocking_status::timed_out);
            EXPECT_THROW((void)ruvia::run_blocking(worker, mark, {.timeout_ = std::chrono::milliseconds(0)}), std::invalid_argument);
            EXPECT_THROW((void)co_await ruvia::run_blocking(other.worker_, mark), std::logic_error);
        }(fix.worker_));
        EXPECT_TRUE(!ran.load() && fix.pool_.stats().completed_ == 0U);

        ruvia::blocking_pool explicit_pool({.thread_count_ = 1, .queue_capacity_ = 8});
        const auto check_nulls = [&](auto fn) {
            EXPECT_THROW((void)ruvia::run_blocking(other.worker_, std::move(fn)), std::invalid_argument);
        };
        const auto check_nulls_j = [&](auto fn) {
            EXPECT_THROW((void)ruvia::run_blocking_joined(other.worker_, std::move(fn)), std::invalid_argument);
        };
        void (*null_ptr)() = nullptr;
        check_nulls(null_ptr);
        check_nulls(std::function<void()>{});
        check_nulls(ruvia::function_ref<void()>{});
        check_nulls(ruvia::move_only_function<void()>{});
        check_nulls(ruvia::move_only_function<void() noexcept>{});
        check_nulls_j(null_ptr);
        check_nulls_j(std::function<void()>{});
        check_nulls_j(ruvia::function_ref<void()>{});
        check_nulls_j(ruvia::move_only_function<void() noexcept>{});
        EXPECT_THROW((void)ruvia::run_blocking(explicit_pool, other.worker_, null_ptr), std::invalid_argument);
        EXPECT_THROW((void)ruvia::run_blocking_joined(explicit_pool, other.worker_, null_ptr), std::invalid_argument);
        EXPECT_THROW((void)ruvia::run_blocking_joined(explicit_pool, other.worker_, ruvia::move_only_function<void()>{}), std::invalid_argument);

        ruvia::test::run_worker_tasks(other.attachment_, [&]() -> ruvia::task<void> {
            auto no_def = co_await ruvia::run_blocking(other.worker_, [&] {
                ran.store(true);
            });
            EXPECT_EQ(no_def.status(), ruvia::blocking_status::unavailable);
            EXPECT_THROW(std::move(no_def).take_value(), ruvia::blocking_operation_rejected);
            EXPECT_EQ((co_await ruvia::run_blocking_joined(other.worker_, [] {
                return 2;
            })).status(),
                ruvia::blocking_status::unavailable);
            EXPECT_EQ(std::move(co_await ruvia::run_blocking(explicit_pool, other.worker_, [] {
                return 31;
            })).take_value(),
                31);
            EXPECT_EQ(std::move(co_await ruvia::run_blocking_joined(explicit_pool, other.worker_, [] {
                return 42;
            })).take_value(),
                42);
        }());
        explicit_pool.join();
        EXPECT_FALSE(ran.load());
    }

    // 3. Default owned blocking pool lifecycle (attachment & worker_pool::join waits for owned, ignores borrowed).
    {
        asio::io_context io;
        ruvia::worker_attachment att(io);
        const auto worker = att.worker();
        ASSERT_NE(worker.blocking_pool(), nullptr);
        EXPECT_EQ(worker.blocking_pool()->thread_count(), 1U);
        att.request_stop();
        att.run();
        EXPECT_EQ(worker.blocking_pool(), nullptr);

        thread_gate gate;
        std::atomic_bool finished{false}, joined{false};
        ruvia::worker_pool loops({.worker_count_ = 2, .blocking_pool_ = ruvia::blocking_pool_options{.thread_count_ = 1, .queue_capacity_ = 4}});
        loops.start();
        const auto w0 = loops.worker(0);
        const auto w1 = loops.worker(1);
        auto* const owned = w0.blocking_pool();
        ASSERT_TRUE(owned != nullptr && w1.blocking_pool() == owned);
        ASSERT_EQ(owned->post([&] {
            gate.started_.release();
            ASSERT_TRUE(gate.release_.try_acquire_for(offload_wait));
            finished.store(true, std::memory_order_release);
        }),
            ruvia::post_status::accepted);
        ASSERT_TRUE(gate.started_.try_acquire_for(offload_wait));
        std::thread joiner([&] {
            loops.join();
            joined.store(true, std::memory_order_release);
        });
        const auto dl = std::chrono::steady_clock::now() + offload_wait;
        bool stopping = false;
        while (std::chrono::steady_clock::now() < dl && !(stopping = owned->post([] {}) == ruvia::post_status::stopping)) {
            std::this_thread::yield();
        }
        EXPECT_TRUE(stopping && !finished.load() && !joined.load());
        gate.release_.release();
        joiner.join();
        EXPECT_TRUE(joined.load() && finished.load() && w0.blocking_pool() == nullptr);

        ruvia::blocking_pool borrowed({.thread_count_ = 1, .queue_capacity_ = 4});
        {
            ruvia::worker_pool bp({.worker_count_ = 1, .blocking_pool_ = &borrowed});
            bp.start();
            const auto bw = bp.worker(0);
            EXPECT_EQ(bw.blocking_pool(), &borrowed);
            bp.join();
        }
        std::binary_semaphore ran{0};
        ASSERT_EQ(borrowed.post([&] {
            ran.release();
        }),
            ruvia::post_status::accepted);
        EXPECT_TRUE(ran.try_acquire_for(offload_wait));
        borrowed.join();
    }
}

TEST(Ruvia, blocking_pool_finishing_during_shutdown_commits_before_later_cancellation) {
    using namespace ruvia::test::blocking_pool_tests;
    struct observer final {
        ruvia::worker_shutdown_registration registration_;
        ruvia::stop_source stop_;
        std::binary_semaphore finished_{0};
        blocking_worker_fixture fixture_;

        void worker_stopping() noexcept {
            // Admission is closed, but the offload's own shutdown observer
            // cannot run until this earlier observer returns.
            fixture_.release_pool();
            EXPECT_TRUE(finished_.try_acquire_for(offload_wait));
            stop_.request_stop();
        }
    };
    auto owner = std::make_shared<observer>();
    auto& fix = owner->fixture_;
    ASSERT_TRUE(fix.worker_.register_shutdown(owner, &observer::registration_));
    auto root = fix.worker_.submit(ruvia::run_blocking(fix.worker_, [&fix] {
        EXPECT_TRUE(fix.hold_pool_thread());
        return 42;
    }, {.stop_token_ = owner->stop_.token()}))
                    .take_value();
    fix.poll();
    ASSERT_TRUE(fix.gate_.started_.try_acquire_for(offload_wait));
    ASSERT_EQ(fix.pool_.post([&done = owner->finished_] {
        done.release();
    }),
        ruvia::post_status::accepted);
    fix.attachment_.request_stop();
    ASSERT_TRUE(fix.drive_until([&root] {
        return root.ready();
    }));
    EXPECT_EQ(std::move(root).take_value().status(), ruvia::blocking_status::worker_stopping);
}

TEST(Ruvia, blocking_pool_stop_during_preparation_retires_work_before_resume) {
    using namespace ruvia::test::blocking_pool_tests;
    for (const bool joined : {false, true}) {
        blocking_worker_fixture fix;
        fix.run_and_join([&fix, joined](ruvia::worker_ref worker) -> ruvia::task<void> {
            ruvia::stop_source stop;
            const ruvia::operation_options options{.timeout_ = offload_wait, .stop_token_ = stop.token()};
            ruvia::function_ref<void()> on_transfer;
            ruvia::test::rejected_offload work(on_transfer);
            const std::weak_ptr held = work.capture_;
            auto operation = joined ? ruvia::run_blocking_joined(worker, std::move(work), options) : ruvia::run_blocking(worker, std::move(work), options);
            const auto stop_pool = [&fix] {
                fix.pool_.request_stop();
            };
            on_transfer = stop_pool;
            const auto result = co_await std::move(operation);
            EXPECT_EQ(result.status(), ruvia::blocking_status::pool_stopped);
            EXPECT_TRUE(held.expired());
            stop.request_stop();
        }(fix.worker_));
    }
}

TEST(Ruvia, blocking_pool_queued_cancellation_timeout_and_cold_handoff_lifetime) {
    using namespace ruvia::test::blocking_pool_tests;

    // 1. Queued cancellation & timeout beat pool claim for both detached & joined offloads.
    for (const bool joined : {false, true}) {
        for (const auto expected : {ruvia::blocking_status::cancelled, ruvia::blocking_status::timed_out}) {
            SCOPED_TRACE(ruvia::describe_blocking_status(expected));
            std::binary_semaphore sentinel{0};
            std::atomic_bool invoked{false};
            ruvia::stop_source source;
            blocking_worker_fixture fix;
            fix.occupy_thread();
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(80);
            ruvia::operation_options opts;
            if (expected == ruvia::blocking_status::timed_out) {
                opts.timeout_.emplace(deadline);
            } else {
                opts.stop_token_ = source.token();
            }
            auto call = [&invoked] {
                invoked.store(true, std::memory_order_relaxed);
            };
            auto root = fix.worker_.submit(joined ? ruvia::run_blocking_joined(fix.worker_, call, std::move(opts)) : ruvia::run_blocking(fix.worker_, call, std::move(opts))).take_value();
            ASSERT_TRUE(fix.drive_until([&] {
                return fix.pool_.stats().queued_ == 1 || root.ready();
            }));
            ASSERT_EQ(fix.pool_.post([&] {
                sentinel.release();
            }),
                ruvia::post_status::accepted);
            if (expected == ruvia::blocking_status::timed_out) {
                std::this_thread::sleep_until(deadline);
            } else {
                source.request_stop();
            }
            fix.release_pool();
            ASSERT_TRUE(sentinel.try_acquire_for(offload_wait));
            EXPECT_TRUE(fix.pool_.stats().discarded_ == 0U && !invoked.load());
            ASSERT_TRUE(fix.drive_until([&] {
                return root.ready();
            }));
            EXPECT_EQ(std::move(root).take_value().status(), expected);
        }
    }

    // 2. Cold work owns captures until submission & never follows a reused pool address (ABA safety).
    {
        blocking_worker_fixture fix({.thread_count_ = 1, .queue_capacity_ = 1});
        fix.occupy_thread();
        std::promise<int> p1, p2;
        auto f1 = p1.get_future(), f2 = p2.get_future();
        {
            auto abandoned = ruvia::run_blocking(fix.worker_, [p = std::move(p1)]() mutable {
                p.set_value(17);
            });
            EXPECT_EQ(fix.pool_.stats().queued_, 0U);
        }
        EXPECT_THROW((void)f1.get(), std::future_error);
        auto root = fix.worker_.submit(ruvia::run_blocking(fix.worker_, [p = std::move(p2)]() mutable {
            p.set_value(42);
        })).take_value();
        ASSERT_TRUE(fix.drive_until([&] {
            return fix.pool_.stats().queued_ == 1 || root.ready();
        }));
        fix.release_pool();
        ASSERT_TRUE(fix.drive_until([&] {
            return root.ready();
        }));
        EXPECT_EQ(std::move(root).take_value().status(), ruvia::blocking_status::completed);
        EXPECT_EQ(f2.get(), 42);

        ruvia::worker_pool loops({.worker_count_ = 1, .blocking_pool_ = nullptr});
        loops.start();
        const auto worker = loops.worker(0);
        const ruvia::blocking_pool_options opts{.thread_count_ = 1, .queue_capacity_ = 1};
        std::optional<ruvia::blocking_pool> pool(std::in_place, opts);
        auto detached = ruvia::run_blocking(*pool, worker, [] {
            return 1;
        });
        auto joined = ruvia::run_blocking_joined(*pool, worker, [] {
            return 2;
        });
        pool.emplace(opts);
        EXPECT_EQ(worker.submit(std::move(detached)).take_value().take_value().status(), ruvia::blocking_status::pool_stopped);
        EXPECT_EQ(worker.submit(std::move(joined)).take_value().take_value().status(), ruvia::blocking_status::pool_stopped);
        loops.join();
    }

    // 3. Queued & running cancellation clean up captures and deliver successor results.
    {
        ruvia::stop_source src_q, src_r;
        blocking_worker_fixture fix({.thread_count_ = 1, .queue_capacity_ = 2});
        auto p_run = std::make_shared<int>(12);
        auto p_q = std::make_shared<int>(17);
        const std::weak_ptr w_run = p_run, w_q = p_q;
        std::atomic_bool q_ran{false};
        auto running = fix.worker_.submit(ruvia::run_blocking(fix.worker_, [&fix, o = std::move(p_run)]() mutable {
            EXPECT_TRUE(fix.hold_pool_thread());
            return std::move(o);
        }, {.stop_token_ = src_r.token()}))
                           .take_value();
        fix.poll();
        ASSERT_TRUE(fix.gate_.started_.try_acquire_for(offload_wait));

        auto queued_c = fix.worker_.submit(ruvia::run_blocking(fix.worker_, [&q_ran, o = std::move(p_q)]() mutable {
            q_ran.store(true);
            return std::move(o);
        }, {.stop_token_ = src_q.token()}))
                            .take_value();
        auto survivor_in = std::make_unique<int>(42);
        const auto* const id = survivor_in.get();
        auto survivor = fix.worker_.submit(ruvia::run_blocking(fix.worker_, [w_run, o = std::move(survivor_in)]() mutable {
            return std::pair(w_run.expired(), std::move(o));
        })).take_value();
        ASSERT_TRUE(fix.drive_until([&] {
            return fix.pool_.stats().queued_ == 2 || survivor.ready();
        }));
        auto full = fix.worker_.submit(ruvia::run_blocking(fix.worker_, [] {})).take_value();
        ASSERT_TRUE(fix.drive_until([&] {
            return full.ready();
        }));
        EXPECT_EQ(std::move(full).take_value().status(), ruvia::blocking_status::queue_full);

        src_r.request_stop();
        src_q.request_stop();
        ASSERT_TRUE(fix.drive_until([&] {
            return running.ready() && queued_c.ready();
        }));
        auto rr = std::move(running).take_value();
        EXPECT_EQ(rr.status(), ruvia::blocking_status::cancelled);
        EXPECT_THROW((void)std::move(rr).take_value(), ruvia::blocking_operation_rejected);
        EXPECT_EQ(std::move(queued_c).take_value().status(), ruvia::blocking_status::cancelled);
        EXPECT_FALSE(w_run.expired() || survivor.ready());

        fix.release_pool();
        ASSERT_TRUE(fix.drive_until([&] {
            return survivor.ready();
        }));
        const auto [retired, val] = std::move(survivor).take_value().take_value();
        EXPECT_TRUE(retired && val.get() == id && *val == 42);
        fix.pool_.join();
        EXPECT_TRUE(!q_ran.load() && w_q.expired());
    }
}

TEST(Ruvia, blocking_pool_joined_releases_pre_cancelled_capture_before_return) {
    ruvia::test::blocking_pool_tests::blocking_worker_fixture fix;
    ruvia::stop_source stop;
    stop.request_stop();
    auto owned = std::make_shared<int>(42);
    const std::weak_ptr resource = owned;
    auto operation = ruvia::run_blocking_joined(fix.worker_, [value = std::move(owned)] {
        return *value;
    }, {.stop_token_ = stop.token()});
    const ruvia::worker_runner_guard runner(fix.attachment_);
    auto waiter = std::move(operation).operator co_await();
    ASSERT_FALSE(waiter.await_ready());
    waiter.await_suspend(std::noop_coroutine()).resume();
    EXPECT_EQ(waiter.await_resume().status(), ruvia::blocking_status::cancelled);
    EXPECT_TRUE(resource.expired());
}

TEST(Ruvia, blocking_pool_joined_retires_unclaimed_captures_without_a_free_thread) {
    using namespace ruvia::test::blocking_pool_tests;
    using status = ruvia::blocking_status;
    for (const auto expected : {status::cancelled, status::timed_out, status::worker_stopping, status::pool_stopped}) {
        SCOPED_TRACE(ruvia::describe_blocking_status(expected));
        std::atomic_bool invoked{false};
        ruvia::stop_source stop;
        blocking_worker_fixture fix;
        fix.occupy_thread();
        auto owned = std::make_shared<int>(42);
        const std::weak_ptr resource = owned;
        ruvia::operation_options options{.stop_token_ = stop.token()};
        if (expected == status::timed_out) {
            options.timeout_.emplace(std::chrono::milliseconds(50));
        }
        auto root = fix.worker_.submit(ruvia::run_blocking_joined(fix.worker_, [value = std::move(owned), &invoked] {
            invoked.store(true);
            return *value;
        }, options))
                        .take_value();
        fix.poll();
        ASSERT_EQ(fix.pool_.stats().queued_, 1U);
        ASSERT_FALSE(resource.expired());
        if (expected == status::cancelled) {
            stop.request_stop();
        } else if (expected == status::worker_stopping) {
            fix.attachment_.request_stop();
        } else if (expected == status::pool_stopped) {
            fix.pool_.request_stop();
            stop.request_stop();
        }
        ASSERT_TRUE(fix.drive_until([&root] {
            return root.ready();
        }));
        EXPECT_EQ(std::move(root).take_value().status(), expected);
        EXPECT_TRUE(resource.expired());
        fix.pool_.request_stop();
        fix.release_pool();
        fix.pool_.join();
        EXPECT_FALSE(invoked.load());
    }
}

TEST(Ruvia, blocking_pool_joined_semantics_deadline_worker_stop_and_capture_retirement) {
    using namespace ruvia::test::blocking_pool_tests;

    // 1. Joined running job delivers value/exception after cancel & pool::join() while queued job returns pool_stopped.
    for (const bool throws : {false, true}) {
        SCOPED_TRACE(throws);
        ruvia::stop_source source;
        blocking_worker_fixture fix({.thread_count_ = 1, .queue_capacity_ = 1});
        auto payload = std::make_shared<int>(99);
        const std::weak_ptr resource = payload;
        auto running = fix.worker_.submit(ruvia::run_blocking_joined(fix.worker_, [&fix, throws, o = std::move(payload)]() mutable {
            EXPECT_TRUE(fix.hold_pool_thread());
            if (throws) {
                throw std::system_error(std::make_error_code(std::errc::io_error));
            }
            return std::move(o);
        }, {.stop_token_ = source.token()}))
                           .take_value();
        fix.poll();
        ASSERT_TRUE(fix.gate_.started_.try_acquire_for(offload_wait));
        source.request_stop();
        fix.poll();
        EXPECT_FALSE(running.ready());

        auto q_cap = std::make_shared<int>(41);
        const std::weak_ptr q_weak = q_cap;
        auto queued = fix.worker_.submit(ruvia::run_blocking(fix.worker_, [o = std::move(q_cap)]() mutable {
            return std::move(o);
        })).take_value();
        ASSERT_TRUE(fix.drive_until([&] {
            return fix.pool_.stats().queued_ == 1 || queued.ready();
        }));
        std::jthread joiner([&] {
            fix.pool_.join();
        });
        const bool discarded = fix.drive_until([&] {
            return queued.ready();
        });
        const bool still_pending = !running.ready();
        fix.release_pool();
        joiner.join();
        ASSERT_TRUE(discarded && still_pending);
        auto qr = std::move(queued).take_value();
        EXPECT_EQ(qr.status(), ruvia::blocking_status::pool_stopped);
        EXPECT_THROW((void)std::move(qr).take_value(), ruvia::blocking_operation_rejected);
        EXPECT_TRUE(q_weak.expired());
        ASSERT_TRUE(fix.drive_until([&] {
            return running.ready();
        }));
        auto res = std::move(running).take_value();
        if (throws) {
            EXPECT_EQ(res.status(), ruvia::blocking_status::failed);
            EXPECT_THROW((void)std::move(res).take_value(), std::system_error);
        } else {
            EXPECT_EQ(res.status(), ruvia::blocking_status::completed);
            const auto v = std::move(res).take_value();
            EXPECT_TRUE(v == resource.lock() && *v == 99);
        }
    }

    // 2. Late result honors deadline for run_blocking, completes for run_blocking_joined; deadline race loop.
    for (const bool joined : {false, true}) {
        SCOPED_TRACE(joined);
        std::binary_semaphore sentinel{0};
        blocking_worker_fixture fix;
        const auto dl = std::chrono::steady_clock::now() + std::chrono::milliseconds(80);
        const ruvia::operation_options opts{.timeout_ = ruvia::operation_timeout(dl)};
        auto call = [&fix] {
            return fix.hold_pool_thread() ? 42 : -1;
        };
        auto root = fix.worker_.submit(joined ? ruvia::run_blocking_joined(fix.worker_, call, opts) : ruvia::run_blocking(fix.worker_, call, opts)).take_value();
        fix.poll();
        ASSERT_TRUE(fix.gate_.started_.try_acquire_for(offload_wait));
        ASSERT_EQ(fix.pool_.post([&sentinel] {
            sentinel.release();
        }),
            ruvia::post_status::accepted);
        std::this_thread::sleep_until(dl);
        fix.release_pool();
        ASSERT_TRUE(sentinel.try_acquire_for(offload_wait));
        ASSERT_TRUE(fix.drive_until([&] {
            return root.ready();
        }));
        auto res = std::move(root).take_value();
        if (joined) {
            EXPECT_EQ(res.status(), ruvia::blocking_status::completed);
            EXPECT_EQ(std::move(res).take_value(), 42);
        } else {
            EXPECT_EQ(res.status(), ruvia::blocking_status::timed_out);
        }
    }

    // 3. Callable captures retire before resuming waiter (normal & joined during worker stop), joined reports receiver move failure, and deadline claim race.
    {
        blocking_worker_fixture fix({.thread_count_ = 1, .queue_capacity_ = 16});
        auto cap = std::make_shared<int>(7);
        const std::weak_ptr weak = cap;
        bool expired_before = false;
        auto root = fix.worker_.submit([](blocking_worker_fixture& f, std::weak_ptr<int> w, bool& expired, std::shared_ptr<int> owned) -> ruvia::task<int> {
            auto res = co_await ruvia::run_blocking(f.worker_, [i = std::move(owned)] {
                return *i + 1;
            });
            expired = w.expired();
            int sum = std::move(res).take_value();
            for (int i = 0; i < 64; ++i) {
                auto r = co_await ruvia::run_blocking_joined(f.worker_, [i] {
                    return i;
                }, {.timeout_ = ruvia::operation_timeout(std::chrono::seconds(5))});
                EXPECT_TRUE(r.completed());
                sum += std::move(r).take_value();
            }
            co_return sum;
        }(fix, weak, expired_before, std::move(cap)))
                        .take_value();
        ASSERT_TRUE(fix.drive_until([&] {
            return root.ready();
        }));
        EXPECT_TRUE(expired_before);
        EXPECT_EQ(std::move(root).take_value(), 8 + 64 * 63 / 2);
    }
    for (const bool rx_throws : {false, true}) {
        SCOPED_TRACE(rx_throws);
        blocking_worker_fixture fix({.thread_count_ = 1, .queue_capacity_ = 1});
        auto cap = std::make_shared<int>(9);
        const std::weak_ptr weak = cap;
        bool expired_before = false;
        const auto rx_id = std::this_thread::get_id();
        auto root = fix.worker_.submit([](blocking_worker_fixture& f, bool throws_on_rx, std::thread::id id, std::weak_ptr<int> w, bool& expired, std::shared_ptr<int> owned) -> ruvia::task<void> {
            if (throws_on_rx) {
                auto r = co_await ruvia::run_blocking_joined(f.worker_, [&f, id] {
                    EXPECT_TRUE(f.hold_pool_thread());
                    return receiver_move_failure(id);
                });
                EXPECT_EQ(r.status(), ruvia::blocking_status::failed);
                EXPECT_THROW((void)std::move(r).take_value(), std::runtime_error);
            } else {
                auto r = co_await ruvia::run_blocking_joined(f.worker_, [&f, inner = std::move(owned)] {
                    EXPECT_TRUE(f.hold_pool_thread());
                    (void)inner;
                });
                expired = w.expired();
                EXPECT_EQ(r.status(), ruvia::blocking_status::completed);
            }
        }(fix, rx_throws, rx_id, weak, expired_before, std::move(cap)))
                        .take_value();
        fix.poll();
        ASSERT_TRUE(fix.gate_.started_.try_acquire_for(offload_wait));
        fix.attachment_.request_stop();
        fix.poll();
        EXPECT_FALSE(root.ready());
        fix.release_pool();
        ASSERT_TRUE(fix.drive_until([&] {
            return root.ready();
        }));
        std::move(root).take_value();
        if (!rx_throws) {
            EXPECT_TRUE(expired_before);
        }
    }
}
