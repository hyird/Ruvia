#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <condition_variable>
#include <coroutine>
#include <cstddef>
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
#include <utility>
#include <vector>

#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/ip/udp.hpp>
#include <asio/post.hpp>
#include <asio/steady_timer.hpp>
#include <gtest/gtest.h>

#include "handoff_fixture.h"
#include "runtime_worker_fixture.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/move_only_function.h"
#include "ruvia/stop_token.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_cancellation.h"
#include "ruvia/worker_pool.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_runtime.h"
#include "ruvia/worker_signal.h"
#include "ruvia/worker_timer.h"

namespace ruvia::test::runtime_worker_tests {

using namespace ruvia::test::runtime_worker;

static_assert(std::is_constructible_v<worker_signal, worker_ref&> && std::is_constructible_v<worker_signal, const worker_ref&> && std::is_constructible_v<worker_signal, worker_ref&&>);
static_assert(std::is_constructible_v<task_group, worker_ref&> && std::is_constructible_v<task_group, const worker_ref&> && std::is_constructible_v<task_group, worker_ref&&>);

struct task_result_source final {
    int constructions_{0}, moves_{0}, live_{0};
    bool fail_move_{false};
};

struct task_result_value final {
    task_result_source* source_;
    explicit task_result_value(task_result_source& s) noexcept :
        source_(&s) {
        ++source_->constructions_;
        ++source_->live_;
    }
    task_result_value(task_result_value&& o) :
        source_(o.source_) {
        ++source_->moves_;
        if (source_->fail_move_) {
            throw std::runtime_error("task result move failed");
        }
        ++source_->live_;
    }
    task_result_value(const task_result_value&) = delete;
    task_result_value& operator=(const task_result_value&) = delete;
    ~task_result_value() {
        --source_->live_;
    }
};

task<task_result_value> make_task_result(task_result_source& source) {
    co_return source;
}

struct root_assignment_result final {
    int value_;
    move_only_function<void()>* on_retire_;
    std::unique_ptr<root_task<root_assignment_result>> child_;
    explicit root_assignment_result(int v, move_only_function<void()>* on_retire = nullptr, std::unique_ptr<root_task<root_assignment_result>> child = {}) noexcept :
        value_(v),
        on_retire_(on_retire),
        child_(std::move(child)) {}
    root_assignment_result(root_assignment_result&& o) noexcept :
        value_(o.value_),
        on_retire_(std::exchange(o.on_retire_, nullptr)),
        child_(std::move(o.child_)) {}
    root_assignment_result(const root_assignment_result&) = delete;
    ~root_assignment_result() {
        if (on_retire_ != nullptr && *on_retire_) {
            auto cb = std::exchange(*on_retire_, {});
            cb();
        }
    }
};

task<root_assignment_result> make_root_result(root_assignment_result v, bool fail = false) {
    if (fail) {
        throw std::runtime_error("expected root task failure");
    }
    co_return std::move(v);
}

struct tracked_bytes final {
    payload_tracker* tracker_{nullptr};
    std::vector<char> bytes_;
    tracked_bytes(payload_tracker& t, char fill) :
        tracker_(&t),
        bytes_(1024, fill) {
        ++tracker_->allocations_;
    }
    tracked_bytes(const tracked_bytes& o) :
        tracker_(o.tracker_),
        bytes_(o.bytes_) {
        if (tracker_ != nullptr) {
            ++tracker_->allocations_;
        }
    }
    tracked_bytes(tracked_bytes&& o) noexcept :
        tracker_(std::exchange(o.tracker_, nullptr)),
        bytes_(std::move(o.bytes_)) {}
    tracked_bytes& operator=(const tracked_bytes&) = delete;
    ~tracked_bytes() {
        if (tracker_ != nullptr) {
            ++tracker_->deallocations_;
        }
    }
    [[nodiscard]] bool intact(char fill) const noexcept {
        return bytes_.size() == 1024 && bytes_.front() == fill && bytes_.back() == fill;
    }
};

struct failure_report_gate final {
    std::mutex mutex_;
    std::condition_variable changed_;
    bool entered_{false}, released_{false};
    std::atomic_size_t calls_{0};
};

class gated_failure final : public std::exception {
public:
    explicit gated_failure(failure_report_gate& g) noexcept :
        gate_(g) {}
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
    explicit counted_failure(std::shared_ptr<std::atomic_size_t> c) noexcept :
        calls_(std::move(c)) {}
    const char* what() const noexcept override {
        calls_->fetch_add(1, std::memory_order_relaxed);
        return "handed-off pool failure";
    }

private:
    std::shared_ptr<std::atomic_size_t> calls_;
};

struct cancellation_owner final {
    const worker_ref& worker_;
    unsigned calls_{0};
    std::uint64_t op_id_{0};
    bool on_worker_{false};
    bool* destroyed_{nullptr};
    ~cancellation_owner() {
        if (destroyed_ != nullptr) {
            *destroyed_ = true;
        }
    }
    void cancel_operation_by_id(std::uint64_t id) noexcept {
        ++calls_;
        op_id_ = id;
        on_worker_ = worker_.is_current();
    }
};

}  // namespace ruvia::test::runtime_worker_tests

TEST(Ruvia, task_result_construction_and_throwing_extraction) {
    using namespace ruvia::test::runtime_worker_tests;
    struct failing_conv final {
        volatile bool fail_{true};
        operator int() const {
            if (fail_) {
                throw std::runtime_error("task result conversion failed");
            }
            return 0;
        }
    };
    ruvia::test::run_on_io_loop([](const ruvia::worker_ref&) -> ruvia::task<void> {
        task_result_source source;
        auto cold = make_task_result(source);
        EXPECT_EQ(source.constructions_, 0);
        {
            const auto v = co_await std::move(cold);
            EXPECT_TRUE(v.source_ == &source && source.constructions_ == 1 && source.moves_ == 1 && source.live_ == 1);
        }
        EXPECT_EQ(source.live_, 0);

        task_result_source failing{.fail_move_ = true};
        EXPECT_THROW((void)co_await make_task_result(failing), std::runtime_error);
        EXPECT_EQ(failing.live_, 0);
        EXPECT_THROW((void)co_await []() -> ruvia::task<int> {
            co_return failing_conv{};
        }(), std::runtime_error);
    });

    task_result_source source;
    std::exception_ptr reported;
    ruvia::test::handoff_worker owner({.blocking_pool_ = nullptr, .failure_ = [&](std::exception_ptr e) noexcept {
        reported = std::move(e);
    }});
    auto root = owner.loop_.submit(make_task_result(source)).take_value();
    owner.poll_as_runner();
    ASSERT_TRUE(root.ready() && source.live_ == 1);
    source.fail_move_ = true;
    EXPECT_THROW((void)std::move(root).take_value(), std::runtime_error);
    EXPECT_TRUE(!root.valid() && source.live_ == 0 && owner.worker_.accepting());
    owner.stop_and_run();
    EXPECT_EQ(reported, nullptr);
}

TEST(Ruvia, worker_root_move_assignment_and_drain_on_stop) {
    using namespace ruvia::test::runtime_worker_tests;
    // 1. Move-assignment captures source before retiring old result (even when dtor mutates or owns source, value & failure).
    for (const int mode : {0, 1, 2}) {
        SCOPED_TRACE(mode);
        ruvia::move_only_function<void()> retirement;
        ruvia::worker_pool loops({.loop_count_ = 1, .queue_capacity_ = 8, .blocking_pool_ = nullptr});
        const auto loop = loops.loop(0);
        if (mode == 0) {
            auto src = loop.submit(make_root_result(root_assignment_result(42))).take_value();
            auto repl = loop.submit(make_root_result(root_assignment_result(99))).take_value();
            auto dest = loop.submit(make_root_result(root_assignment_result(7, &retirement))).take_value();
            loops.start();
            src.wait();
            repl.wait();
            dest.wait();
            loops.join();
            bool retired = false;
            retirement = [&] {
                retired = true;
                src = std::move(repl);
            };
            dest = std::move(src);
            EXPECT_TRUE(retired && std::move(dest).take_value().value_ == 42 && std::move(src).take_value().value_ == 99);
        } else {
            const bool fail = mode == 2;
            auto child = std::make_unique<ruvia::root_task<root_assignment_result>>(loop.submit(make_root_result(root_assignment_result(42), fail)).take_value());
            auto* const src = child.get();
            auto dest = loop.submit(make_root_result(root_assignment_result(7, &retirement, std::move(child)))).take_value();
            loops.start();
            src->wait();
            dest.wait();
            loops.join();
            bool retired = false;
            retirement = [&] {
                retired = true;
            };
            dest = std::move(*src);
            EXPECT_TRUE(retired);
            if (fail) {
                EXPECT_THROW((void)std::move(dest).take_value(), std::runtime_error);
            } else {
                EXPECT_EQ(std::move(dest).take_value().value_, 42);
            }
            EXPECT_FALSE(dest.valid());
        }
    }

    // 2. worker_pool drains started root resumption after admission closes.
    {
        struct root_suspend final {
            std::promise<std::coroutine_handle<>>& suspended_;
            [[nodiscard]] bool await_ready() const noexcept {
                return false;
            }
            void await_suspend(std::coroutine_handle<> c) {
                suspended_.set_value(c);
            }
            void await_resume() const noexcept {}
        };
        std::promise<std::coroutine_handle<>> suspended;
        auto cont = suspended.get_future();
        ruvia::worker_pool pool({.loop_count_ = 1, .queue_capacity_ = 1, .blocking_pool_ = nullptr});
        const auto loop = pool.loop(0);
        auto root = loop.submit([](const ruvia::worker_ref& w, std::promise<std::coroutine_handle<>>& s) -> ruvia::task<int> {
            co_await root_suspend{s};
            EXPECT_TRUE(w.is_current() && !w.accepting());
            co_return 42;
        }(loop.worker(), suspended))
                        .take_value();
        pool.start();
        const auto resume = cont.get();
        pool.request_stop();
        EXPECT_TRUE(!root.ready() && loop.worker().post([] {}).status() == ruvia::post_status::stopping);
        loop.worker().defer_resume(resume);
        pool.join();
        EXPECT_TRUE(!loop.valid() && std::move(root).take_value() == 42);
    }

    // 3. event_loop_attachment retires abandoned root result before closing cleanup admission.
    {
        const auto failure = std::make_exception_ptr(std::runtime_error("abandoned result cleanup failed"));
        std::exception_ptr reported;
        int reports = 0, retirements = 0;
        bool started = false, cleanup_ran = false;
        ruvia::test::handoff_worker owner({.blocking_pool_ = nullptr, .failure_ = [&](std::exception_ptr err) noexcept {
            ++reports;
            reported = std::move(err);
        }});
        ruvia::worker_signal signal(owner.worker_);
        ruvia::move_only_function<void()> retirement = [&] {
            EXPECT_TRUE(owner.worker_.is_current());
            ++retirements;
            EXPECT_TRUE(owner.loop_.defer_cleanup([&] {
                EXPECT_TRUE(owner.worker_.is_current());
                cleanup_ran = true;
                owner.loop_.report_failure(failure);
            }));
        };
        auto root = std::make_optional(owner.loop_.submit([](ruvia::test::handoff_worker& o, ruvia::worker_signal& sig, bool& flag, ruvia::move_only_function<void()>& ret) -> ruvia::task<root_assignment_result> {
            flag = true;
            co_await sig.wait();
            EXPECT_FALSE(o.worker_.accepting());
            co_return root_assignment_result(42, &ret);
        }(owner, signal, started, retirement))
                .take_value());
        owner.poll_as_runner();
        EXPECT_TRUE(started);
        owner.attachment_.request_stop();
        owner.poll_as_runner();
        EXPECT_TRUE(owner.attachment_.valid() && !root->ready());
        root.reset();
        EXPECT_TRUE(owner.worker_.defer_completion([&] {
            signal.notify();
            EXPECT_EQ(retirements, 0);
        }));
        owner.attachment_.run();
        EXPECT_TRUE(!owner.attachment_.valid() && retirements == 1 && cleanup_ran && reports == 1 && reported == failure);
    }
}

TEST(Ruvia, worker_post_lifetime_exception_safety_and_factory_contracts) {
    using namespace ruvia::test::runtime_worker_tests;

    // 1. Invalid/stopped/full workers return rejected callable intact; empty callbacks throw invalid_argument.
    {
        payload_tracker resource;
        bool invalid_ran = false, retried_ran = false;
        const ruvia::event_loop_ref empty_loop;
        auto invalid = empty_loop.worker().post([p = tracked_bytes(resource, 'i'), &invalid_ran] {
            invalid_ran = p.intact('i');
        });
        ASSERT_TRUE(invalid.status() == ruvia::post_status::stopping && invalid.rejected() != nullptr && resource.live() > 0U);

        ruvia::test::handoff_worker owner(1);
        ASSERT_TRUE(owner.worker_.post(std::move(invalid).take_rejected()).accepted());
        auto full = owner.worker_.post([p = tracked_bytes(resource, 'f')] {
            (void)p;
        });
        ASSERT_EQ(full.status(), ruvia::post_status::queue_full);
        auto retained = std::move(full).take_rejected();
        EXPECT_TRUE(full.rejected() == nullptr && owner.worker_.post(std::move(retained)).status() == ruvia::post_status::queue_full);
        owner.poll_as_runner();
        EXPECT_TRUE(invalid_ran);

        auto accepted = owner.worker_.post([p = tracked_bytes(resource, 'r'), &retried_ran] {
            retried_ran = p.intact('r');
        });
        ASSERT_TRUE(accepted.accepted());
        EXPECT_THROW((void)std::move(accepted).take_rejected(), std::logic_error);
        owner.stop_and_run();
        EXPECT_TRUE(retried_ran && !owner.worker_.valid() && owner.worker_.post([] {}).status() == ruvia::post_status::stopping && resource.live() == 0U);

        ruvia::worker_pool loops({.loop_count_ = 1, .queue_capacity_ = 1, .blocking_pool_ = nullptr});
        const auto loop = loops.loop(0);
        void (*null_fn)() = nullptr;
        EXPECT_THROW((void)loop.worker().post(null_fn), std::invalid_argument);
        EXPECT_THROW((void)loop.on_stop(ruvia::move_only_function<ruvia::task<void>()>{}), std::invalid_argument);
        loops.join();
    }

    // 2. Throwing copy/move leave worker healthy; reentrant shutdown during copy/move returns rejected callable intact.
    {
        struct throwing_cb final {
            tracked_bytes bytes_;
            const std::atomic<bool>& fail_;
            bool on_copy_;
            throwing_cb(payload_tracker& t, const std::atomic<bool>& f, bool c) :
                bytes_(t, 'e'),
                fail_(f),
                on_copy_(c) {}
            throwing_cb(const throwing_cb& o) :
                bytes_(o.bytes_),
                fail_(o.fail_),
                on_copy_(o.on_copy_) {
                if (on_copy_ && fail_.load(std::memory_order_relaxed)) {
                    throw std::runtime_error("copy failed");
                }
            }
            throwing_cb(throwing_cb&& o) :
                bytes_(std::move(o.bytes_)),
                fail_(o.fail_),
                on_copy_(o.on_copy_) {
                if (!on_copy_ && fail_.load(std::memory_order_relaxed)) {
                    throw std::runtime_error("move failed");
                }
            }
            void operator()() const {}
        };
        ruvia::test::handoff_worker owner(1);
        payload_tracker tracker;
        std::atomic<bool> fail{true};
        {
            throwing_cb copy_in(tracker, fail, true), move_in(tracker, fail, false);
            EXPECT_THROW((void)owner.worker_.post(copy_in), std::runtime_error);
            EXPECT_THROW((void)owner.worker_.post(std::move(move_in)), std::runtime_error);
            fail.store(false, std::memory_order_relaxed);
            EXPECT_EQ(owner.worker_.post(copy_in).status(), ruvia::post_status::accepted);
            owner.poll_as_runner();
            EXPECT_TRUE(owner.worker_.valid() && owner.worker_.accepting());
        }
        owner.stop_and_run();
        EXPECT_EQ(tracker.live(), 0U);
    }
    {
        struct reentry_state final {
            std::unique_ptr<ruvia::worker_pool> pool_{std::make_unique<ruvia::worker_pool>(ruvia::worker_pool_options{.loop_count_ = 1, .queue_capacity_ = 1, .blocking_pool_ = nullptr})};
            const ruvia::event_loop_ref loop_{pool_->loop(0)};
            std::optional<ruvia::worker_ref> worker_{loop_.worker()};
            bool retired_{false}, valid_{false};
            void retire() noexcept {
                if (!std::exchange(retired_, true)) {
                    worker_.reset();
                    pool_.reset();
                }
            }
        };
        struct reentrant_cb final {
            reentry_state* s_;
            tracked_bytes p_;
            reentrant_cb(reentry_state& s, payload_tracker& t) :
                s_(&s),
                p_(t, 'r') {}
            reentrant_cb(const reentrant_cb& o) :
                s_(o.s_),
                p_(o.p_) {
                s_->retire();
            }
            reentrant_cb(reentrant_cb&& o) noexcept :
                s_(o.s_),
                p_(std::move(o.p_)) {
                s_->retire();
            }
            void operator()() {
                s_->valid_ = p_.intact('r');
            }
        };
        for (const bool copy_mode : {false, true}) {
            payload_tracker tracker;
            reentry_state state;
            std::optional<reentrant_cb> input(std::in_place, state, tracker);
            auto rejected = copy_mode ? state.worker_->post(*input) : state.worker_->post(std::move(*input));
            input.reset();
            ASSERT_TRUE(state.retired_ && rejected.status() == ruvia::post_status::stopping);
            ruvia::worker_pool recovery({.loop_count_ = 1, .queue_capacity_ = 1, .blocking_pool_ = nullptr});
            const auto rec_loop = recovery.loop(0);
            ASSERT_TRUE(rec_loop.worker().post(std::move(rejected).take_rejected()).accepted());
            recovery.start();
            recovery.join();
            EXPECT_TRUE(state.valid_ && tracker.live() == 0U);
        }
    }

    // 3. post_factory: owner retirement abandons callback cleanly; throwing/empty release slot; stop inside factory drains.
    {
        auto io = std::make_unique<asio::io_context>();
        std::optional<ruvia::event_loop_attachment> att(std::in_place, *io, ruvia::event_loop_attachment_options{.queue_capacity_ = 1, .blocking_pool_ = nullptr});
        const auto att_loop = att->loop();
        auto worker = att_loop.worker();
        auto payload = std::make_shared<int>(42);
        const std::weak_ptr weak = payload;
        bool ran = false;
        const auto status = worker.post_factory([o = std::move(payload), &att, &worker, &ran]() mutable -> ruvia::move_only_function<void()> {
            att.reset();
            worker = {};
            return [o = std::move(o), &ran] {
                ran = *o == 42;
            };
        });
        io.reset();
        EXPECT_TRUE(status == ruvia::post_status::accepted && !ran && weak.expired());

        ruvia::test::handoff_worker owner(1);
        EXPECT_THROW((void)owner.worker_.post_factory([]() -> ruvia::move_only_function<void()> {
            throw std::system_error(std::make_error_code(std::errc::argument_out_of_domain));
        }),
            std::system_error);
        EXPECT_THROW((void)owner.worker_.post_factory([]() -> ruvia::move_only_function<void()> {
            return {};
        }),
            std::invalid_argument);
        int calls = 0;
        bool rejected_called = false;
        EXPECT_EQ(owner.worker_.post_factory([&]() -> ruvia::move_only_function<void()> {
            owner.attachment_.request_stop();
            return [&calls] {
                ++calls;
            };
        }),
            ruvia::post_status::accepted);
        EXPECT_EQ(owner.worker_.post_factory([&]() -> ruvia::move_only_function<void()> {
            rejected_called = true;
            return [] {};
        }),
            ruvia::post_status::stopping);
        owner.attachment_.run();
        EXPECT_TRUE(calls == 1 && !rejected_called);
    }
}

TEST(Ruvia, worker_cancellation_target_and_signal_contracts) {
    using namespace ruvia::test::runtime_worker_tests;
    // 1. Cancellation target bypasses full/closed queues and handles post-retirement/detach safely.
    for (const bool close : {false, true}) {
        SCOPED_TRACE(close);
        ruvia::test::handoff_worker owner(1);
        cancellation_owner target_owner{owner.worker_};
        auto queue = ruvia::make_worker_cancellation_target(target_owner, owner.worker_);
        ruvia::stop_source source;
        auto reg = source.token().register_callback(ruvia::worker_cancellation_post(queue.get(), 7));
        unsigned normal = 0;
        ASSERT_TRUE(owner.worker_.post([&normal] {
            ++normal;
        }).accepted());
        if (close) {
            owner.attachment_.request_stop();
        }
        EXPECT_EQ(owner.worker_.post([] {}).status(), close ? ruvia::post_status::stopping : ruvia::post_status::queue_full);
        source.request_stop();
        EXPECT_EQ(target_owner.calls_, 0U);
        owner.stop_and_run();
        queue->detach(target_owner);
        EXPECT_TRUE(target_owner.calls_ == 1U && target_owner.op_id_ == 7U && target_owner.on_worker_ && normal == 1U);
    }
    for (const bool detach_first : {false, true}) {
        ruvia::test::handoff_worker owner(1);
        bool destroyed = false;
        auto target_owner = std::make_unique<cancellation_owner>(owner.worker_, 0U, 0U, false, &destroyed);
        auto queue = ruvia::make_worker_cancellation_target(*target_owner, owner.worker_);
        std::weak_ptr weak_queue(queue);
        ruvia::stop_source source;
        auto reg = source.token().register_callback(ruvia::worker_cancellation_post(queue.get(), 9));
        if (!detach_first) {
            source.request_stop();
            reg.reset();
            queue->detach(*target_owner);
            target_owner.reset();
            queue.reset();
            EXPECT_FALSE(weak_queue.expired());
            owner.stop_and_run();
            EXPECT_TRUE(weak_queue.expired());
        } else {
            queue->detach(*target_owner);
            target_owner.reset();
            owner.stop_and_run();
            source.request_stop();
            owner.io_.restart();
            EXPECT_EQ(owner.io_.run(), 0U);
        }
        EXPECT_TRUE(destroyed);
    }

    // 2. worker_signal: invalid worker, off-worker rejection, latch, 16 waiters, owner release, cold cross-worker rejection.
    const ruvia::worker_ref invalid_worker;
    EXPECT_THROW((void)ruvia::worker_signal(invalid_worker), std::invalid_argument);
    {
        ruvia::test::handoff_worker owner, other;
        ruvia::worker_signal signal(owner.worker_);
        EXPECT_EQ(signal.worker().id(), owner.worker_.id());
        EXPECT_THROW((void)signal.wait(), std::logic_error);
        EXPECT_THROW(signal.notify(), std::logic_error);

        std::optional<ruvia::worker_signal::wait_operation> cold;
        ruvia::test::run_worker_tasks(owner.attachment_, [&]() -> ruvia::task<void> {
            signal.notify();
            signal.notify();
            {
                auto discarded = signal.wait();
                (void)discarded;
            }
            auto completed = signal.wait();
            co_await completed;
            EXPECT_THROW(co_await completed, std::logic_error);

            constexpr std::size_t n = 16;
            std::array<bool, n> resumed{};
            ruvia::task_group scope(owner.worker_);
            for (std::size_t i = 0; i < n; ++i) {
                scope.spawn([](ruvia::worker_signal& s, bool& f) -> ruvia::task<void> {
                    co_await s.wait();
                    f = true;
                }(signal, resumed[i]));
            }
            EXPECT_FALSE(resumed[0]);
            signal.notify();
            co_await scope.join();
            EXPECT_TRUE(std::ranges::all_of(resumed, std::identity{}));

            for (const bool deferred : {false, true}) {
                auto owned = std::make_unique<ruvia::worker_signal>(owner.worker_);
                auto w = owned->wait();
                if (deferred) {
                    asio::post(owner.io_, [&owned] {
                        owned->notify();
                    });
                } else {
                    owned->notify();
                }
                co_await w;
                owned.reset();
            }
            cold.emplace(signal.wait());
        }());
        ASSERT_TRUE(cold.has_value());
        ruvia::test::run_worker_tasks(other.attachment_, [](ruvia::worker_signal::wait_operation op) -> ruvia::task<void> {
            EXPECT_THROW(co_await std::move(op), std::logic_error);
        }(std::move(*cold)));
        cold.reset();
    }
}

TEST(Ruvia, worker_pool_dispatch_affinity_and_external_attachment) {
    using namespace ruvia::test::runtime_worker_tests;
    // 1. Dispatch, loop_for hashing, Asio socket binding, and bounded queue retry.
    {
        ruvia::worker_pool loops({.loop_count_ = 2, .queue_capacity_ = 2, .blocking_pool_ = nullptr});
        const auto first = loops.loop(0), second = loops.loop(1);
        const auto key1 = loops.loop_for("device-42"), key2 = loops.loop_for("device-42");
        EXPECT_TRUE(first.worker().id() != 0U && first.worker().id() != second.worker().id() && key1.worker().id() == key2.worker().id());
        asio::ip::tcp::socket tcp(ruvia::asio_executor(first));
        asio::ip::udp::socket udp(ruvia::asio_executor(first));
        EXPECT_TRUE(&tcp.get_executor().context() == &ruvia::asio_context(first) && &udp.get_executor().context() == &ruvia::asio_context(first));

        std::atomic<int> calls{0};
        std::promise<void> done, retried;
        bool stopped_on_owner = false;
        const auto stop_reg = watch_stop_owner(first, stopped_on_owner);
        ASSERT_TRUE(first.worker().post([&calls, first] {
            EXPECT_TRUE(first.worker().is_current());
            ++calls;
        }).accepted());
        ASSERT_TRUE(first.worker().post([&calls, &done] {
            ++calls;
            done.set_value();
        }).accepted());
        auto rejected = first.worker().post([v = std::make_unique<int>(9), &calls, &retried] {
            calls.fetch_add(*v);
            retried.set_value();
        });
        ASSERT_EQ(rejected.status(), ruvia::post_status::queue_full);
        loops.start();
        done.get_future().get();
        ASSERT_TRUE(first.worker().post(std::move(rejected).take_rejected()).accepted());
        retried.get_future().get();
        loops.request_stop();
        loops.join();
        EXPECT_TRUE(!stop_reg.registered() && stopped_on_owner && calls.load() == 11 && first.worker().post([] {}).status() == ruvia::post_status::stopping);
    }

    // 2. External attachment: exclusive attach, zero-capacity rejection, retained state until cleanup, context destruction with timer & post.
    {
        asio::io_context io;
        EXPECT_THROW((void)ruvia::event_loop_attachment(io, {.queue_capacity_ = 0}), std::invalid_argument);
        std::barrier gate(2);
        bool stop_ran = false;
        ruvia::event_loop_stop_registration reg;
        ruvia::worker_ref escaped;
        std::jthread t;
        {
            ruvia::event_loop_attachment att(io, {.queue_capacity_ = 4, .blocking_pool_ = nullptr});
            const auto loop = att.loop();
            escaped = loop.worker();
            EXPECT_THROW((void)ruvia::event_loop_attachment(io), std::invalid_argument);
            reg = loop.on_stop([&stop_ran]() -> ruvia::task<void> {
                stop_ran = true;
                co_return;
            });
            asio::post(io, [&gate] {
                gate.arrive_and_wait();
                gate.arrive_and_wait();
            });
            t = std::jthread([&io] {
                io.run();
            });
            gate.arrive_and_wait();
        }
        EXPECT_THROW((void)ruvia::event_loop_attachment(io), std::invalid_argument);
        gate.arrive_and_wait();
        t.join();
        reg.reset();
        EXPECT_TRUE(stop_ran && !escaped.valid());
    }
    for (const bool stop_first : {false, true}) {
        auto io = std::make_unique<asio::io_context>();
        {
            asio::steady_timer pre(*io);
        }
        ruvia::event_loop_attachment att(*io, {.blocking_pool_ = nullptr});
        const auto loop = att.loop();
        auto marker = std::make_shared<int>(0);
        const std::weak_ptr weak = marker;
        std::optional<ruvia::worker_timer_status> timer_outcome;
        ruvia::worker_timer_registration timer;
        auto stop = loop.on_stop([]() -> ruvia::task<void> {
            ADD_FAILURE() << "unstarted cleanup must not run during context destruction";
            co_return;
        });
        asio::post(*io, [&] {
            EXPECT_TRUE(timer.schedule(loop.worker(), std::chrono::steady_clock::now() + std::chrono::hours(1), [&timer_outcome, &att](ruvia::worker_timer_status s) noexcept {
                timer_outcome = s;
                EXPECT_FALSE(att.valid());
                att.request_stop();
            }));
            ASSERT_TRUE(loop.worker().post([m = std::move(marker)] {}).accepted());
        });
        {
            const ruvia::event_loop_runner_guard runner(att);
            io->poll_one();
        }
        if (stop_first) {
            att.request_stop();
        }
        io.reset();
        EXPECT_TRUE(timer_outcome == ruvia::worker_timer_status::cancelled && weak.expired() && !att.valid() && !stop.registered());
        EXPECT_THROW((void)ruvia::asio_context(loop), std::logic_error);
        EXPECT_THROW((void)ruvia::asio_executor(loop), std::logic_error);
    }
}

TEST(Ruvia, worker_pool_and_attachment_failure_reporting) {
    using namespace ruvia::test::runtime_worker_tests;
    // 1. Reported failure stops all loops, finishes cleanups, rethrows first, and reports distinct second & late failure.
    {
        ruvia::worker_pool loops({.loop_count_ = 2, .queue_capacity_ = 4, .blocking_pool_ = nullptr});
        const auto first = loops.loop(0), second = loops.loop(1);
        std::atomic_bool d1{false}, d2{false};
        auto c1 = first.on_stop([&] {
            return finish_shutdown_cleanup(first.worker(), d1);
        });
        auto c2 = second.on_stop([&] {
            return finish_shutdown_cleanup(second.worker(), d2);
        });
        std::promise<void> reported;
        ASSERT_TRUE(first.worker().post([first, &reported] {
            first.report_failure(std::make_exception_ptr(std::runtime_error("reported runtime failure")));
            reported.set_value();
        }).accepted());
        loops.start();
        ASSERT_EQ(reported.get_future().wait_for(std::chrono::seconds(5)), std::future_status::ready);
        EXPECT_FALSE(first.worker().accepting() || second.worker().accepting());
        expect_pool_failure(loops, "reported runtime failure");
        EXPECT_TRUE(d1.load() && d2.load());

        auto second_calls = std::make_shared<std::atomic_size_t>(0);
        ruvia::worker_pool two({.loop_count_ = 2, .queue_capacity_ = 1, .blocking_pool_ = nullptr});
        two.loop(0).report_failure(std::make_exception_ptr(std::runtime_error("first loop failure")));
        two.loop(1).report_failure(std::make_exception_ptr(counted_failure(second_calls)));
        expect_pool_failure(two, "first loop failure");
        EXPECT_EQ(second_calls->load(), 1U);

        ruvia::worker_pool closed({.loop_count_ = 1, .queue_capacity_ = 1, .blocking_pool_ = nullptr});
        const auto cl = closed.loop(0);
        std::atomic_bool ran{false};
        ASSERT_TRUE(cl.worker().post([&] {
            ran.store(true);
        }).accepted());
        closed.request_stop();
        cl.report_failure(std::make_exception_ptr(std::runtime_error("late runtime failure")));
        expect_pool_failure(closed, "late runtime failure");
        EXPECT_TRUE(ran.load());
    }

    // 2. Concurrent failure handoff during destructor report.
    {
        failure_report_gate gate;
        auto second_calls = std::make_shared<std::atomic_size_t>(0);
        const auto second_err = std::make_exception_ptr(counted_failure(second_calls));
        auto pool = std::make_unique<ruvia::worker_pool>(ruvia::worker_pool_options{.loop_count_ = 1, .queue_capacity_ = 1, .blocking_pool_ = nullptr});
        const auto loop = pool->loop(0);
        auto root = loop.submit([](ruvia::event_loop_ref l, failure_report_gate& g) -> ruvia::task<void> {
            l.report_failure(std::make_exception_ptr(gated_failure(g)));
            co_return;
        }(loop, gate))
                        .take_value();
        pool->start();
        std::move(root).take_value();
        std::thread destroyer([&] {
            pool.reset();
        });
        bool entered = false;
        {
            std::unique_lock lock(gate.mutex_);
            entered = gate.changed_.wait_for(lock, std::chrono::seconds(5), [&] {
                return gate.entered_;
            });
        }
        if (entered) {
            std::thread([&] {
                loop.report_failure(second_err);
            }).join();
        }
        {
            const std::lock_guard lock(gate.mutex_);
            gate.released_ = true;
        }
        gate.changed_.notify_all();
        destroyer.join();
        EXPECT_TRUE(entered && gate.calls_.load() == 1U && second_calls->load() == 1U);
    }

    // 3. Attachment handler exception runs cleanup & reports second; report_failure & abandoned root preserve run ownership.
    {
        auto second_calls = std::make_shared<std::atomic_size_t>(0);
        ruvia::test::handoff_worker owner;
        bool cleanup_ran = false;
        auto cleanup = owner.loop_.on_stop([&]() -> ruvia::task<void> {
            cleanup_ran = true;
            co_return;
        });
        asio::post(owner.io_, [] {
            throw std::runtime_error("first handler failed");
        });
        asio::post(owner.io_, [second_calls] {
            throw counted_failure(second_calls);
        });
        EXPECT_THROW(owner.attachment_.run(), std::runtime_error);
        EXPECT_TRUE(cleanup_ran && !cleanup.registered() && second_calls->load() == 1U);
    }
    for (const bool wrapped : {false, true}) {
        const auto expected = std::make_exception_ptr(std::runtime_error("attached report"));
        for (const bool with_rx : {false, true}) {
            std::exception_ptr rx;
            int reports = 0;
            ruvia::event_loop_attachment_options opts{.blocking_pool_ = nullptr};
            if (with_rx) {
                opts.failure_ = [&](std::exception_ptr e) noexcept {
                    rx = std::move(e);
                    ++reports;
                };
            }
            ruvia::test::handoff_worker owner(std::move(opts));
            std::atomic_bool cleanup_done{false};
            bool report_returned = false, unrelated = false;
            auto cleanup = owner.loop_.on_stop([&] {
                EXPECT_TRUE(report_returned);
                return finish_shutdown_cleanup(owner.worker_, cleanup_done);
            });
            asio::post(owner.io_, [&] {
                owner.loop_.report_failure(expected);
                report_returned = true;
                asio::post(owner.io_, [&] {
                    unrelated = true;
                });
            });
            if (wrapped) {
                owner.attachment_.run();
            } else {
                const ruvia::event_loop_runner_guard r(owner.attachment_);
                owner.io_.run();
            }
            EXPECT_TRUE(unrelated && cleanup_done.load() && !owner.worker_.valid());
            EXPECT_TRUE(reports == (with_rx ? 1 : 0) && rx == (with_rx ? expected : nullptr));
        }

        int root_r = 0, stop_r = 0;
        const auto caller = std::this_thread::get_id();
        ruvia::test::handoff_worker owner({.blocking_pool_ = nullptr, .failure_ = [&](std::exception_ptr err) noexcept {
            EXPECT_EQ(std::this_thread::get_id(), caller);
            try {
                std::rethrow_exception(err);
            } catch (const std::runtime_error& e) {
                root_r += std::string_view(e.what()) == "abandoned attachment root failed" ? 1 : 0;
                stop_r += std::string_view(e.what()) == "attachment stop failed" ? 1 : 0;
            }
        }});
        std::atomic_bool cleanup_done{false};
        auto cleanup = owner.loop_.on_stop([&]() -> ruvia::task<void> {
            co_await finish_shutdown_cleanup(owner.worker_, cleanup_done);
            throw std::runtime_error("attachment stop failed");
        });
        {
            auto root = owner.loop_.submit(failed_abandoned_attachment_root()).take_value();
            (void)root;
        }
        if (wrapped) {
            owner.attachment_.run();
        } else {
            const ruvia::event_loop_runner_guard r(owner.attachment_);
            owner.io_.run();
        }
        EXPECT_THROW((void)ruvia::asio_context(owner.loop_), std::logic_error);
        EXPECT_TRUE(root_r == 1 && stop_r == 1 && cleanup_done.load());
    }
}
