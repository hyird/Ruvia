#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <asio/bind_executor.hpp>
#include <asio/io_context.hpp>
#include <asio/post.hpp>
#include <gtest/gtest.h>

#include "handoff_fixture.h"
#include "runtime_worker_fixture.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/client_lifecycle.h"
#include "ruvia/move_only_function.h"
#include "ruvia/stop_token.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_pool.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_runtime.h"
#include "ruvia/worker_signal.h"
#include "ruvia/worker_timer.h"

namespace ruvia::test::runtime_worker_lifecycle_tests {

using namespace ruvia::test::runtime_worker;

template <typename runtime_type>
concept can_async_join = requires(runtime_type&& runtime, const worker_ref& worker) { std::forward<runtime_type>(runtime).async_join(worker); };
static_assert(can_async_join<worker_runtime&> && !can_async_join<worker_runtime&&>);

class lifecycle_mock_owner final : public std::enable_shared_from_this<lifecycle_mock_owner> {
public:
    static constexpr std::string_view client_name = "lifecycle_mock";
    static void throw_not_ready() {
        throw std::logic_error("lifecycle_mock client is not connected");
    }

    struct backend_type final {
        lifecycle_mock_owner& owner_;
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
        backend_{*this} {}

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

    std::atomic<int> close_now_calls_{0}, join_calls_{0}, after_operations_calls_{0};
    bool fail_join_{false};

private:
    friend class client_lifecycle<lifecycle_mock_owner>;
    event_loop_ref loop_;
    worker_signal connect_entered_, resume_connect_;
    backend_type backend_;
    std::optional<client_lifecycle<lifecycle_mock_owner>> lifecycle_;
};

static_assert(client_lifecycle_owner<lifecycle_mock_owner> && !client_lifecycle_owner<int> && !client_lifecycle_owner<void>);
static_assert(!std::is_move_constructible_v<client_lifecycle<lifecycle_mock_owner>> && !std::is_move_assignable_v<client_lifecycle<lifecycle_mock_owner>>);

enum class close_path : std::uint8_t { serial,
    connect_only,
    foreign_request,
    concurrent_shutdown };

[[nodiscard]] task<void> retain_cold_payload(std::shared_ptr<int> payload) {
    ADD_FAILURE() << "cold lifecycle operation unexpectedly ran: " << *payload;
    co_return;
}

[[nodiscard]] task<void> observe_failed_connect(lifecycle_mock_owner& owner, close_path path) {
    struct cleanup_obs final {
        lifecycle_mock_owner& owner_;
        std::weak_ptr<int> cold_payload_;
        bool expired_after_{false};
        void expire() noexcept {
            EXPECT_TRUE(owner_.worker().is_current());
            expired_after_ = owner_.join_calls_.load(std::memory_order_relaxed) == 1 && cold_payload_.expired();
        }
    };
    auto payload = std::make_shared<int>(42);
    cleanup_obs obs{owner, payload};
    auto& lifecycle = owner.lifecycle();
    capability_registration<&cleanup_obs::expire> cap(lifecycle.capability_scope(), obs);
    auto cold = cap.attach(retain_cold_payload(std::move(payload)));
    task_group control(owner.worker());
    control.spawn([](lifecycle_mock_owner& o, close_path p) -> task<void> {
        co_await o.wait_for_connect();
        o.fail_connect();
        if (p == close_path::foreign_request) {
            std::thread([&o] {
                o.lifecycle().request_stop();
            }).join();
        } else if (p == close_path::concurrent_shutdown) {
            EXPECT_THROW(co_await o.lifecycle().shutdown(), std::runtime_error);
        }
    }(owner, path));
    EXPECT_THROW(co_await lifecycle.connect(), std::runtime_error);
    EXPECT_TRUE(lifecycle.token().stop_requested() && !cold.valid() && obs.expired_after_);
    EXPECT_THROW(cap.require_active(), std::logic_error);
    if (!owner.fail_join_) {
        co_await lifecycle.shutdown();
    } else if (path == close_path::serial) {
        EXPECT_THROW(co_await lifecycle.shutdown(), std::runtime_error);
    }
    co_await control.join();
    EXPECT_TRUE(owner.close_now_calls_.load() == 1 && owner.join_calls_.load() == 1);
}

}  // namespace ruvia::test::runtime_worker_lifecycle_tests

TEST(Ruvia, worker_pool_failure_drain_and_join_contracts) {
    using namespace ruvia::test::runtime_worker_lifecycle_tests;
    // 1. Posted failure propagation (started and pre-start stop).
    for (const bool start_pool : {false, true}) {
        SCOPED_TRACE(start_pool);
        ruvia::worker_pool loops({.loop_count_ = 1, .queue_capacity_ = 1, .blocking_pool_ = nullptr});
        const auto loop = loops.loop(0);
        bool stopped_on_owner = false;
        const auto reg = watch_stop_owner(loop, stopped_on_owner);
        ASSERT_TRUE(loop.worker().post([] {
            throw std::runtime_error("posted task failed");
        }).accepted());
        if (start_pool) {
            loops.start();
        } else {
            loops.request_stop();
        }
        expect_pool_failure(loops, "posted task failed");
        EXPECT_TRUE(!reg.registered() && stopped_on_owner);
    }

    // 2. join() before start drains posts & stop callbacks on owners; escaped ref detaches; worker self-join rejected.
    {
        std::array<unsigned, 2> task_calls{}, stop_calls{};
        ruvia::worker_ref escaped;
        {
            ruvia::worker_pool loops({.loop_count_ = 2, .queue_capacity_ = 1, .blocking_pool_ = nullptr});
            std::array<ruvia::event_loop_stop_registration, 2> stops;
            const auto loop0 = loops.loop(0);
            escaped = loop0.worker();
            for (std::size_t i = 0; i < 2; ++i) {
                const auto loop = loops.loop(i);
                stops[i] = loop.on_stop([loop, i, &stop_calls]() -> ruvia::task<void> {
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
            for (std::size_t i = 0; i < 2; ++i) {
                EXPECT_TRUE(!stops[i].registered() && task_calls[i] == 1U && stop_calls[i] == 1U);
            }
        }
        EXPECT_TRUE(!escaped.valid() && !escaped.accepting() && !escaped.is_current() && escaped.id() == 0U);
        EXPECT_EQ(escaped.post([] {}).status(), ruvia::post_status::stopping);

        ruvia::worker_pool self_pool({.loop_count_ = 1, .queue_capacity_ = 1, .blocking_pool_ = nullptr});
        const auto loop = self_pool.loop(0);
        std::promise<bool> done;
        ASSERT_TRUE(loop.worker().post([&] {
            EXPECT_THROW(self_pool.join(), std::logic_error);
            done.set_value(loop.worker().is_current());
        }).accepted());
        self_pool.start();
        EXPECT_TRUE(done.get_future().get());
        self_pool.join();
    }

    // 3. Executor handler failure drains shutdown, destroys abandoned queue items, and rejects queued root.
    {
        ruvia::worker_pool loops({.loop_count_ = 2, .queue_capacity_ = 4, .blocking_pool_ = nullptr});
        const auto failed = loops.loop(0);
        const auto peer = loops.loop(1);
        std::atomic_bool failed_stop{false}, peer_stop{false}, cont_ran{false}, abandoned_ran{false};
        auto abandoned_tok = std::make_shared<int>(1);
        const std::weak_ptr weak = abandoned_tok;
        auto s1 = failed.on_stop([&]() -> ruvia::task<void> {
            failed_stop.store(failed.worker().is_current());
            asio::post(ruvia::asio_context(failed), [] {
                throw std::runtime_error("secondary shutdown failure");
            });
            asio::post(ruvia::asio_context(failed), [&] {
                cont_ran.store(failed.worker().is_current());
            });
            co_return;
        });
        auto s2 = peer.on_stop([&]() -> ruvia::task<void> {
            peer_stop.store(peer.worker().is_current());
            co_return;
        });
        asio::post(ruvia::asio_context(failed), [] {
            throw std::runtime_error("executor handler failed");
        });
        ASSERT_TRUE(failed.worker().post([o = std::move(abandoned_tok), &abandoned_ran] {
            (void)o;
            abandoned_ran.store(true);
        }).accepted());
        auto abandoned_root = failed.submit([]() -> ruvia::task<int> {
            co_return 42;
        }())
                                  .take_value();
        loops.start();
        expect_pool_failure(loops, "executor handler failed");
        EXPECT_TRUE(failed_stop.load() && peer_stop.load() && cont_ran.load() && !abandoned_ran.load() && weak.expired());
        EXPECT_THROW((void)std::move(abandoned_root).take_value(), ruvia::event_loop_submit_rejected);
    }
}

TEST(Ruvia, worker_stop_registration_contracts) {
    using namespace ruvia::test::runtime_worker_lifecycle_tests;
    // 1. Factory failure, coroutine failure, and empty-task return propagate without skipping siblings.
    for (const int mode : {0, 1, 2}) {
        SCOPED_TRACE(mode);
        ruvia::worker_pool loops({.loop_count_ = 1, .queue_capacity_ = 4, .blocking_pool_ = nullptr});
        const auto loop = loops.loop(0);
        std::atomic_bool sibling_ran{false};
        std::optional<ruvia::event_loop_stop_registration> bad;
        bad.emplace(loop.on_stop([mode, &bad]() -> ruvia::task<void> {
            if (mode == 0) {
                throw std::runtime_error("stop factory failed");
            }
            if (mode == 2) {
                bad.reset();
                auto cold = []() -> ruvia::task<void> {
                    co_return;
                }();
                auto retained = std::move(cold);
                (void)retained;
                return cold;
            }
            return []() -> ruvia::task<void> {
                throw std::runtime_error("stop callback failed");
                co_return;
            }();
        }));
        auto sibling = loop.on_stop([&]() -> ruvia::task<void> {
            sibling_ran.store(true);
            co_return;
        });
        loops.start();
        loops.request_stop();
        if (mode == 2) {
            EXPECT_THROW(loops.join(), std::logic_error);
        } else {
            expect_pool_failure(loops, mode == 0 ? "stop factory failed" : "stop callback failed");
        }
        EXPECT_TRUE(sibling_ran.load());
    }

    // 2. Unstarted deferred callback cancelled by reset/overwrite; move-assignment & reentrant replacement preserve winner.
    {
        ruvia::test::handoff_worker owner;
        int observed = 0;
        auto old_cap = std::make_shared<int>(1), new_cap = std::make_shared<int>(10);
        const std::weak_ptr old_w = old_cap, new_w = new_cap;
        auto dest = owner.loop_.on_stop([c = std::move(old_cap), &observed]() -> ruvia::task<void> {
            observed += *c;
            co_return;
        });
        auto src = owner.loop_.on_stop([c = std::move(new_cap), &observed]() -> ruvia::task<void> {
            observed += *c;
            co_return;
        });
        auto reset_me = owner.loop_.on_stop([&observed]() -> ruvia::task<void> {
            observed += 100;
            co_return;
        });
        owner.attachment_.request_stop();
        reset_me.reset();
        dest = std::move(src);
        auto& alias = dest;
        dest = std::move(alias);
        auto transferred = std::move(dest);
        EXPECT_TRUE(old_w.expired() && !new_w.expired());
        owner.attachment_.run();
        EXPECT_TRUE(observed == 10 && new_w.expired());
    }
    {
        ruvia::test::handoff_worker owner;
        int observed = 0;
        ruvia::event_loop_stop_registration dest;
        auto src = std::make_unique<ruvia::event_loop_stop_registration>(owner.loop_.on_stop([&]() -> ruvia::task<void> {
            observed += 10;
            co_return;
        }));
        auto* raw_src = src.get();
        auto repl = owner.loop_.on_stop([&]() -> ruvia::task<void> {
            observed += 100;
            co_return;
        });
        struct reenter final {
            std::unique_ptr<ruvia::event_loop_stop_registration> src_;
            ruvia::event_loop_stop_registration* dest_;
            ruvia::event_loop_stop_registration* repl_;
            reenter(std::unique_ptr<ruvia::event_loop_stop_registration> s, ruvia::event_loop_stop_registration* d, ruvia::event_loop_stop_registration* r) noexcept :
                src_(std::move(s)),
                dest_(d),
                repl_(r) {}
            reenter(reenter&&) noexcept = default;
            ~reenter() {
                if (src_) {
                    *dest_ = std::move(*repl_);
                }
            }
            ruvia::task<void> operator()() {
                co_return;
            }
        };
        dest = owner.loop_.on_stop(reenter{std::move(src), &dest, &repl});
        owner.attachment_.request_stop();
        dest = std::move(*raw_src);
        EXPECT_TRUE(dest.registered());
        owner.attachment_.run();
        EXPECT_EQ(observed, 100);
    }

    // 3. Async stop callbacks start together and stay alive (preserving failure) when registration is reset/overwritten.
    for (const bool destroy : {false, true}) {
        for (const bool fail : {false, true}) {
            ruvia::worker_pool loops({.loop_count_ = 1, .queue_capacity_ = 4, .blocking_pool_ = nullptr});
            const auto loop = loops.loop(0);
            ruvia::worker_signal resume(loop.worker());
            bool retained = false;
            int observed = 0;
            auto cap = std::make_shared<int>(42);
            const std::weak_ptr weak = cap;
            std::optional<ruvia::event_loop_stop_registration> reg;
            reg.emplace(loop.on_stop([&, cap = std::move(cap)]() -> ruvia::task<void> {
                co_await resume.wait();
                observed += *cap;
                if (fail) {
                    throw std::runtime_error("retired stop callback");
                }
            }));
            auto peer = loop.on_stop([&]() -> ruvia::task<void> {
                if (destroy) {
                    reg.reset();
                } else {
                    *reg = {};
                }
                retained = !weak.expired();
                observed += 1;
                resume.notify();
                co_return;
            });
            loops.start();
            loops.request_stop();
            if (fail) {
                expect_pool_failure(loops, "retired stop callback");
            } else {
                loops.join();
            }
            EXPECT_TRUE(retained && weak.expired() && observed == 43);
        }
    }
}

TEST(Ruvia, worker_root_task_contracts) {
    using namespace ruvia::test::runtime_worker_lifecycle_tests;
    ruvia::worker_pool loops({.loop_count_ = 2, .queue_capacity_ = 8, .blocking_pool_ = nullptr});
    const auto loop0 = loops.loop(0);
    const auto loop1 = loops.loop(1);
    loops.start();

    // Const result & sync wait/wait_for rejection on any worker (take_value allowed once ready).
    EXPECT_EQ(loop0.submit([w = loop0.worker()]() -> ruvia::task<const int> {
        co_return w.is_current() ? 17 : -1;
    }())
                  .take_value()
                  .take_value(),
        17);
    loop0.submit([&]() -> ruvia::task<void> {
        auto r0 = loop0.submit([]() -> ruvia::task<int> {
            co_return 12;
        }())
                      .take_value();
        auto r1 = loop1.submit([]() -> ruvia::task<int> {
            co_return 34;
        }())
                      .take_value();
        EXPECT_THROW(r0.wait(), std::logic_error);
        EXPECT_THROW((void)r0.wait_for(std::chrono::milliseconds(1)), std::logic_error);
        EXPECT_THROW(r1.wait(), std::logic_error);
        EXPECT_THROW((void)r1.wait_for(std::chrono::milliseconds(1)), std::logic_error);
        while (!r0.ready() || !r1.ready()) {
            (void)co_await ruvia::sleep_for(loop0.worker(), std::chrono::milliseconds(1));
        }
        EXPECT_TRUE(std::move(r0).take_value() == 12 && std::move(r1).take_value() == 34);
    }())
        .take_value()
        .take_value();

    // Heap result survives retirement, nested task_group drains on stop, abandoned root cleanup runs before join.
    auto heap_root = loop0.submit([]() -> ruvia::task<std::vector<int>> {
        co_return std::vector<int>(32, 42);
    }())
                         .take_value();
    heap_root.wait();

    std::promise<void> nested_started, abandoned_started;
    bool child_done = false;
    auto nested_root = loop0.submit([](ruvia::worker_ref w, std::promise<void>& started, bool& done_out) -> ruvia::task<void> {
        ruvia::task_group outer(w);
        outer.spawn([](const ruvia::worker_ref& worker, bool& done) -> ruvia::task<void> {
            ruvia::task_group inner(worker);
            inner.spawn([](const ruvia::worker_ref& wrk, bool& flag) -> ruvia::task<void> {
                (void)co_await ruvia::sleep_for(wrk, std::chrono::hours(1));
                flag = true;
            }(worker, done));
            co_await inner.join();
        }(w, done_out));
        started.set_value();
        co_await outer.join();
    }(loop0.worker(), nested_started, child_done))
                           .take_value();
    nested_started.get_future().get();

    struct cleanup_guard final {
        ruvia::event_loop_ref loop_;
        std::atomic<bool>* ran_;
        bool armed_{true};
        cleanup_guard(ruvia::event_loop_ref l, std::atomic<bool>& r) noexcept :
            loop_(std::move(l)),
            ran_(&r) {}
        cleanup_guard(cleanup_guard&& o) noexcept :
            loop_(std::move(o.loop_)),
            ran_(o.ran_),
            armed_(std::exchange(o.armed_, false)) {}
        ~cleanup_guard() {
            if (armed_) {
                EXPECT_TRUE(loop_.defer_cleanup([r = ran_] {
                    r->store(true, std::memory_order_release);
                }));
            }
        }
    };
    std::atomic<bool> cleanup_ran{false};
    {
        auto abandoned = loop1.submit([](ruvia::event_loop_ref l, std::atomic<bool>& ran, std::promise<void>& started) -> ruvia::task<cleanup_guard> {
            started.set_value();
            (void)co_await ruvia::sleep_for(l.worker(), std::chrono::milliseconds(10));
            co_return cleanup_guard(l, ran);
        }(loop1, cleanup_ran, abandoned_started))
                             .take_value();
        abandoned_started.get_future().get();
    }
    loops.request_stop();
    loops.join();
    std::move(nested_root).take_value();
    const auto vec = std::move(heap_root).take_value();
    EXPECT_TRUE(child_done && cleanup_ran.load(std::memory_order_acquire) && vec.size() == 32U && vec.front() == 42);
}

TEST(Ruvia, worker_queue_destructor_and_attachment_lifecycle) {
    using namespace ruvia::test::runtime_worker_lifecycle_tests;
    static_assert(!std::is_constructible_v<decltype(ruvia::event_loop_attachment_options{}.failure_), decltype([](std::exception_ptr) {
        throw std::runtime_error("noexcept");
    })>);

    // 1. Queue callable destructor across post, defer_completion, and defer_cleanup can re-post to worker.
    for (const int lane : {0, 1, 2}) {
        struct dtor_cb final {
            const ruvia::worker_ref* w_;
            ruvia::event_loop_attachment* a_;
            bool *ran_, *delivered_;
            dtor_cb(dtor_cb&& o) noexcept :
                w_(std::exchange(o.w_, nullptr)),
                a_(o.a_),
                ran_(o.ran_),
                delivered_(o.delivered_) {}
            dtor_cb(const ruvia::worker_ref& w, ruvia::event_loop_attachment& a, bool& r, bool& d) noexcept :
                w_(&w),
                a_(&a),
                ran_(&r),
                delivered_(&d) {}
            ~dtor_cb() {
                if (w_ != nullptr && *ran_) {
                    (void)w_->post([d = delivered_] {
                        *d = true;
                    });
                    a_->request_stop();
                }
            }
            void operator()() const {
                *ran_ = true;
            }
        };
        ruvia::test::handoff_worker owner;
        bool ran = false, delivered = false;
        dtor_cb cb(owner.worker_, owner.attachment_, ran, delivered);
        ASSERT_TRUE(lane == 0 ? owner.worker_.post(std::move(cb)).accepted() : (lane == 1 ? owner.worker_.defer_completion(std::move(cb)) : owner.loop_.defer_cleanup(std::move(cb))));
        owner.attachment_.run();
        EXPECT_TRUE(delivered);
    }

    // 2. Attachment only reports unconsumed root failures (on abandoning thread); receiver survives reentrant owner destruction.
    {
        int reports = 0;
        std::thread::id reporting_thread, abandoning_thread;
        ruvia::test::handoff_worker owner({.blocking_pool_ = nullptr, .failure_ = [&](std::exception_ptr) noexcept {
            ++reports;
            reporting_thread = std::this_thread::get_id();
        }});
        {
            auto consumed = owner.loop_.submit(failed_abandoned_attachment_root()).take_value();
            owner.poll_as_runner();
            EXPECT_THROW((void)std::move(consumed).take_value(), std::runtime_error);
        }
        EXPECT_EQ(reports, 0);
        auto abandoned = std::make_optional(owner.loop_.submit(failed_abandoned_attachment_root()).take_value());
        owner.poll_as_runner();
        std::thread([&] {
            abandoning_thread = std::this_thread::get_id();
            abandoned.reset();
        }).join();
        EXPECT_TRUE(reports == 1 && reporting_thread == abandoning_thread);
        owner.attachment_.run();
    }
    {
        asio::io_context io;
        std::optional<ruvia::event_loop_attachment> att;
        std::optional<ruvia::event_loop_ref> loop;
        auto life = std::make_shared<int>(42);
        const std::weak_ptr weak = life;
        const auto first = std::make_exception_ptr(std::runtime_error("first"));
        const auto nested = std::make_exception_ptr(std::runtime_error("nested"));
        int reports = 0;
        bool survived = false;
        att.emplace(io, ruvia::event_loop_attachment_options{.blocking_pool_ = nullptr, .failure_ = [&, life = std::move(life)](std::exception_ptr err) noexcept {
            ++reports;
            if (err == first) {
                loop->report_failure(nested);
                survived = !att && !loop && !weak.expired() && *life == 42;
            } else {
                att.reset();
                loop.reset();
            }
        }});
        loop.emplace(att->loop());
        asio::post(io, [&] {
            loop->report_failure(first);
        });
        att->run();
        EXPECT_TRUE(reports == 2 && survived && weak.expired());
    }

    // 3. Reattach before previous run() returns; concurrent retirement + current() lookup + nested foreign runner guard rejection.
    {
        asio::io_context io;
        ruvia::event_loop_attachment first(io, {.blocking_pool_ = nullptr});
        std::optional<ruvia::event_loop_attachment> repl;
        std::optional<ruvia::event_loop_runner_guard> nested;
        bool ok_reattach = false;
        int attempts = 0;
        const auto reattach = [&](const auto& retry) -> void {
            if (first.valid()) {
                ASSERT_LT(++attempts, 32);
                asio::post(io, [&retry] {
                    retry(retry);
                });
                return;
            }
            repl.emplace(io, ruvia::event_loop_attachment_options{.blocking_pool_ = nullptr});
            const auto rep_loop = repl->loop();
            nested.reset();
            ok_reattach = ruvia::worker_ref::current().id() == rep_loop.worker().id();
            repl->request_stop();
        };
        asio::post(io, [&] {
            nested.emplace(first);
            first.request_stop();
            reattach(reattach);
        });
        first.run();
        EXPECT_TRUE(ok_reattach);
    }
    {
        ruvia::test::handoff_worker reader, nested(4);
        const auto reader_id = reader.worker_.id();
        std::atomic<bool> done{false}, ok{true};
        std::jthread churn([&] {
            for (int i = 0; i < 32; ++i) {
                ruvia::test::handoff_worker peer(4);
                asio::post(peer.io_, [&] {
                    if (ruvia::worker_ref::current().id() != peer.worker_.id()) {
                        ok.store(false);
                    }
                    peer.attachment_.request_stop();
                });
                peer.attachment_.run();
            }
            done.store(true, std::memory_order_release);
        });
        while (!done.load(std::memory_order_acquire)) {
            asio::post(reader.io_, [&] {
                EXPECT_EQ(ruvia::worker_ref::current().id(), reader_id);
                {
                    const ruvia::event_loop_runner_guard same(reader.attachment_);
                    EXPECT_EQ(ruvia::worker_ref::current().id(), reader_id);
                }
                EXPECT_THROW((void)ruvia::event_loop_runner_guard(nested.attachment_), std::logic_error);
                EXPECT_EQ(ruvia::worker_ref::current().id(), reader_id);
            });
            const ruvia::event_loop_runner_guard g(reader.attachment_);
            reader.io_.run_one();
        }
        churn.join();
        nested.stop_and_run();
        reader.stop_and_run();
        EXPECT_TRUE(ok.load() && !ruvia::worker_ref::current().valid());
    }

    // 4. Pre-run destruction reclaims cold work; on_stop() distinguishes draining vs retired before callback check.
    {
        auto cold_cap = std::make_shared<int>(11), stop_cap = std::make_shared<int>(22);
        const std::weak_ptr weak_cold = cold_cap, weak_stop = stop_cap;
        std::optional<ruvia::event_loop_stop_registration> reg;
        {
            ruvia::test::handoff_worker owner;
            reg.emplace(owner.loop_.on_stop([o = std::move(stop_cap)]() -> ruvia::task<void> {
                (void)o;
                co_return;
            }));
            auto root = owner.loop_.submit([](std::shared_ptr<int> o) -> ruvia::task<int> {
                co_return *o;
            }(std::move(cold_cap)))
                            .take_value();
            (void)root;
        }
        EXPECT_TRUE(weak_cold.expired() && weak_stop.expired() && !reg->registered());

        ruvia::test::handoff_worker owner;
        ruvia::task<void> (*empty_cb)() = nullptr;
        const auto cb = []() -> ruvia::task<void> {
            co_return;
        };
        owner.attachment_.request_stop();
        EXPECT_THROW((void)owner.loop_.on_stop(empty_cb), std::invalid_argument);
        EXPECT_THROW((void)owner.loop_.on_stop(cb), std::runtime_error);
        owner.attachment_.run();
        EXPECT_THROW((void)owner.loop_.on_stop(cb), std::logic_error);
        EXPECT_THROW((void)owner.loop_.on_stop(empty_cb), std::logic_error);
    }
}

TEST(Ruvia, worker_runtime_async_join_and_shutdown_contracts) {
    // 1. Wrong caller, reserved post_factory, cold ABA reuse, TLS exit receipt, concurrent destruction & 4-caller race.
    {
        ruvia::worker_pool pool({.loop_count_ = 4, .blocking_pool_ = nullptr});
        pool.start();
        const auto caller = pool.loop(0);
        const auto other = pool.loop(1);

        ruvia::worker_runtime target;
        caller.submit([&]() -> ruvia::task<void> {
            EXPECT_THROW(co_await target.async_join(ruvia::worker_ref{}), std::logic_error);
            EXPECT_THROW(co_await target.async_join(other.worker()), std::logic_error);
            ruvia::worker_signal done(caller.worker());
            std::exception_ptr failure;
            EXPECT_EQ(target.worker().post_factory([&]() -> ruvia::move_only_function<void()> {
                ruvia::async_start(target.async_join(caller.worker()), asio::bind_executor(ruvia::asio_executor(caller.worker()), [&](std::exception_ptr err) {
                    failure = std::move(err);
                    done.notify();
                }));
                return [] {};
            }),
                ruvia::post_status::accepted);
            co_await done.wait();
            EXPECT_THROW(std::rethrow_exception(failure), std::logic_error);
        }())
            .take_value()
            .take_value();
        target.join();

        std::optional<ruvia::worker_runtime> reused(std::in_place);
        auto pending = reused->async_join(caller.worker());
        reused.emplace();
        caller.submit(std::move(pending)).take_value().take_value();
        EXPECT_TRUE(reused->worker().accepting());
        reused->join();

        // Native thread-local destructor can still deliver completion to caller during async_join.
        {
            struct exit_receipt final {
                const ruvia::worker_ref& caller_;
                std::promise<void>& ack_;
                std::atomic_bool& delivered_;
                ~exit_receipt() {
                    auto f = ack_.get_future();
                    if (caller_.defer_completion([&a = ack_] {
                        a.set_value();
                    })) {
                        delivered_ = f.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
                    }
                }
            };
            std::atomic_bool delivered{false};
            std::promise<void> ack;
            ruvia::worker_runtime rt;
            rt.configure({.startup_ = [&] {
                thread_local exit_receipt receipt{caller.worker(), ack, delivered};
                rt.mark_ready();
            }});
            ASSERT_TRUE(rt.start() && rt.wait_until_ready());
            caller.submit([&]() -> ruvia::task<void> {
                co_await rt.async_join(caller.worker());
                co_await rt.async_join(caller.worker());
                EXPECT_TRUE(caller.worker().is_current() && delivered.load());
            }())
                .take_value()
                .take_value();
        }

        // Races safely with concurrent sync join + destruction, and 4 concurrent callers (cold & running).
        for (int iter = 0; iter < 8; ++iter) {
            std::promise<void> in_shutdown, allow_exit;
            const auto allow_shared = allow_exit.get_future().share();
            auto rt = std::make_unique<ruvia::worker_runtime>();
            rt->configure({.startup_ = [r = rt.get()] {
                r->mark_ready();
            }, .shutdown_ = [&]() noexcept {
                in_shutdown.set_value();
                (void)allow_shared.wait_for(std::chrono::seconds(5));
            }});
            ASSERT_TRUE(rt->start() && rt->wait_until_ready());
            auto root = caller.submit([](ruvia::worker_runtime* r, const ruvia::worker_ref& w) -> ruvia::task<void> {
                co_await r->async_join(w);
            }(rt.get(), caller.worker()))
                            .take_value();
            ASSERT_EQ(in_shutdown.get_future().wait_for(std::chrono::seconds(5)), std::future_status::ready);
            EXPECT_FALSE(root.ready());
            std::jthread destroyer([owned = std::move(rt)]() mutable {
                owned->join();
                owned.reset();
            });
            allow_exit.set_value();
            destroyer.join();
            std::move(root).take_value();
        }

        for (const bool started : {false, true}) {
            ruvia::worker_runtime rt;
            rt.configure({.startup_ = [&rt] {
                rt.mark_ready();
            }});
            if (started) {
                ASSERT_TRUE(rt.start() && rt.wait_until_ready());
            }
            std::barrier<> gate(4);
            std::array<bool, 4> ok{};
            std::vector<ruvia::root_task<void>> roots;
            for (std::size_t i = 0; i < 4; ++i) {
                const auto loop = pool.loop(i);
                roots.push_back(loop.submit([](ruvia::worker_runtime& r, ruvia::worker_ref w, std::barrier<>& b, bool& res) -> ruvia::task<void> {
                    b.arrive_and_wait();
                    co_await r.async_join(w);
                    res = ruvia::worker_ref::current().id() == w.id() && r.state() == ruvia::worker_runtime_state::stopped;
                }(rt, loop.worker(), gate, ok[i]))
                        .take_value());
            }
            for (auto& root : roots) {
                std::move(root).take_value();
            }
            EXPECT_TRUE(std::ranges::all_of(ok, std::identity{}));
        }
        pool.join();
    }

    // 2. Terminal shutdown_ hook runs after completion retirement (normal & forced io.stop()) and join() waits for foreign failure_ hook.
    for (const bool force_drain : {false, true}) {
        ruvia::worker_runtime rt;
        const auto& worker = rt.worker();
        std::optional<int> state = 0;
        struct update_node final : ruvia::worker_completion_node {
            asio::io_context& io_;
            std::optional<int>& state_;
            bool stop_again_;
        } node{{}, ruvia::asio_context(rt), state, force_drain};
        node.run_ = [](ruvia::worker_completion_node* raw) noexcept {
            auto& u = *static_cast<update_node*>(raw);
            u.state_ = 1;
            asio::post(u.io_, [&u] {
                u.state_ = 42;
            });
            if (u.stop_again_) {
                u.io_.stop();
            }
        };
        bool cb_ran = false, shutdown_ran = false;
        rt.configure({.finalize_ = [&]() noexcept {
            EXPECT_TRUE(worker.enqueue_completion(node) && worker.defer_completion([&cb_ran] {
                cb_ran = true;
            }));
            if (force_drain) {
                ruvia::asio_context(rt).stop();
            }
        }, .shutdown_ = [&]() noexcept {
            EXPECT_TRUE(worker.is_current() && !worker.valid() && cb_ran && state == 42);
            state.reset();
            EXPECT_FALSE(worker.defer_completion([] {}));
            shutdown_ran = true;
        }});
        rt.join();
        EXPECT_TRUE(shutdown_ran && !state.has_value());
    }
    {
        std::atomic<int> sentinel{0x123456};
        std::promise<void> entered, release;
        auto rel_future = release.get_future();
        std::atomic_bool saw_live{false}, joined{false};
        ruvia::worker_runtime rt;
        rt.configure({.startup_ = [&rt] {
            rt.mark_ready();
        }, .failure_ = [&](std::exception_ptr) noexcept {
            entered.set_value();
            (void)rel_future.wait_for(std::chrono::seconds(5));
            saw_live.store(sentinel.load() == 0x123456);
        }});
        ASSERT_TRUE(rt.start() && rt.wait_until_ready());
        std::jthread reporter([&] {
            (void)rt.fail(std::make_exception_ptr(std::runtime_error("foreign")));
        });
        ASSERT_EQ(entered.get_future().wait_for(std::chrono::seconds(5)), std::future_status::ready);
        std::jthread joiner([&] {
            rt.join();
            joined.store(true);
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        EXPECT_FALSE(joined.load());
        release.set_value();
        joiner.join();
        sentinel.store(0);
        reporter.join();
        EXPECT_TRUE(joined.load() && saw_live.load());
    }
}

TEST(Ruvia, client_lifecycle_and_defer_cleanup_contracts) {
    using namespace ruvia::test::runtime_worker_lifecycle_tests;
    // 1. defer_cleanup null rejections & client_lifecycle invalid loop/phase checks & unrun unwind.
    {
        void (*null_ptr)() = nullptr;
        const ruvia::event_loop_ref retired{};
        ruvia::test::handoff_worker owner;
        for (const auto& check_loop : {retired, owner.loop_}) {
            EXPECT_THROW((void)check_loop.defer_cleanup(null_ptr), std::invalid_argument);
            EXPECT_THROW((void)check_loop.defer_cleanup(std::function<void()>{}), std::invalid_argument);
            EXPECT_THROW((void)check_loop.defer_cleanup(ruvia::function_ref<void()>{}), std::invalid_argument);
            EXPECT_THROW((void)check_loop.defer_cleanup(ruvia::move_only_function<void() const>{}), std::invalid_argument);
            EXPECT_THROW((void)check_loop.defer_cleanup(ruvia::move_only_function<void() noexcept>{}), std::invalid_argument);
        }
        const auto bad = std::make_shared<lifecycle_mock_owner>(owner.loop_);
        EXPECT_THROW((void)ruvia::client_lifecycle<lifecycle_mock_owner>::require_loop(retired), std::invalid_argument);
        EXPECT_THROW((void)ruvia::client_lifecycle<lifecycle_mock_owner>(*bad, retired), std::invalid_argument);
        EXPECT_THROW(bad->init_lifecycle(ruvia::client_phase::connecting), std::invalid_argument);
        EXPECT_THROW(bad->init_lifecycle(ruvia::client_phase::closing), std::invalid_argument);
        const auto fresh = lifecycle_mock_owner::create(owner.loop_);
        fresh->lifecycle().request_stop();
    }

    // 2. Foreign stop closes initially connected idle backend; bind stop failure & detached context retirement.
    {
        ruvia::test::handoff_worker owner;
        const auto connected = std::make_shared<lifecycle_mock_owner>(owner.loop_);
        connected->init_lifecycle(ruvia::client_phase::connected);
        connected->lifecycle().request_stop();
        connected->lifecycle().request_stop();
        EXPECT_EQ(connected->close_now_calls_.load(), 0);
        owner.stop_and_run();
        EXPECT_TRUE(connected->close_now_calls_.load() == 1 && connected->join_calls_.load() == 1 && connected->after_operations_calls_.load() == 1);

        for (const bool retired : {false, true}) {
            ruvia::test::handoff_worker stop_owner;
            const auto unpublished = std::make_shared<lifecycle_mock_owner>(stop_owner.loop_);
            stop_owner.attachment_.request_stop();
            if (retired) {
                stop_owner.attachment_.run();
                EXPECT_THROW(unpublished->init_lifecycle(), std::invalid_argument);
            } else {
                EXPECT_THROW(unpublished->init_lifecycle(), std::runtime_error);
                stop_owner.attachment_.run();
            }
            EXPECT_TRUE(!unpublished->has_lifecycle() && unpublished->close_now_calls_.load() == (retired ? 0 : 1));
        }

        auto detached_io = std::make_unique<asio::io_context>();
        ruvia::event_loop_attachment detached_att(*detached_io, {.blocking_pool_ = nullptr});
        auto detached_owner = lifecycle_mock_owner::create(detached_att.loop());
        detached_io.reset();
        detached_owner->lifecycle().request_stop();
        EXPECT_FALSE(detached_owner->lifecycle().capability_scope().active());
    }

    // 3. Fresh scope handoff race, connect failure + request_stop/join failure, and caller shutdown failure isolation.
    {
        ruvia::worker_pool loops({.loop_count_ = 1, .queue_capacity_ = 8, .blocking_pool_ = nullptr});
        const auto loop = loops.loop(0);
        loops.start();

        for (int i = 0; i < 16; ++i) {
            const auto owner = lifecycle_mock_owner::create(loop);
            std::barrier<> begin(2);
            auto root = loop.submit([](lifecycle_mock_owner& o, std::barrier<>& b) -> ruvia::task<void> {
                b.arrive_and_wait();
                auto payload = std::make_shared<int>(42);
                const std::weak_ptr weak = payload;
                auto cold = o.lifecycle().capability_scope().attach(retain_cold_payload(std::move(payload)));
                co_await o.lifecycle().shutdown();
                EXPECT_TRUE(!cold.valid() && weak.expired());
            }(*owner, begin))
                            .take_value();
            begin.arrive_and_wait();
            owner->lifecycle().request_stop();
            std::move(root).take_value();
            EXPECT_TRUE(owner->close_now_calls_.load() <= 1 && owner->join_calls_.load() == owner->close_now_calls_.load());
        }

        for (const auto path : {close_path::serial, close_path::foreign_request}) {
            const auto owner = lifecycle_mock_owner::create(loop);
            loop.submit(observe_failed_connect(*owner, path)).take_value().take_value();
        }
        for (const auto path : {close_path::serial, close_path::connect_only, close_path::concurrent_shutdown}) {
            auto owner = lifecycle_mock_owner::create(loop);
            owner->fail_join_ = true;
            loop.submit(observe_failed_connect(*owner, path)).take_value().take_value();
        }
        auto owner = lifecycle_mock_owner::create(loop);
        owner->fail_join_ = true;
        EXPECT_THROW(loop.submit(owner->lifecycle().shutdown()).take_value().take_value(), std::runtime_error);
        EXPECT_EQ(loop.submit([]() -> ruvia::task<int> {
            co_return 42;
        }())
                      .take_value()
                      .take_value(),
            42);
        loops.join();
    }
}
