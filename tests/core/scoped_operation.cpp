#include <atomic>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <future>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>

#include <asio/bind_allocator.hpp>
#include <asio/bind_executor.hpp>
#include <asio/deferred.hpp>
#include <asio/io_context.hpp>
#include <asio/post.hpp>
#include <gtest/gtest.h>

#include "handoff_fixture.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/capability_scope.h"
#include "ruvia/stop_token.h"
#include "ruvia/task_combinators.h"
#include "ruvia/task_group.h"
#include "ruvia/value_or_task.h"
#include "ruvia/worker_pool.h"
#include "ruvia/worker_signal.h"
#include "ruvia/worker_timer.h"

namespace ruvia::test::scoped_operation_tests {

static_assert(!std::is_default_constructible_v<capability_scope> && std::is_constructible_v<capability_scope, const worker_ref&> && std::is_constructible_v<capability_scope, worker_ref&&>);
static_assert(sizeof(task<int>) == sizeof(void*) && sizeof(task<void>) == sizeof(void*));

struct payload_counter final {
    std::size_t allocs_{0}, bytes_{0};
    void acquire(std::size_t bytes) noexcept {
        ++allocs_;
        bytes_ += bytes;
    }
    void release(std::size_t bytes) noexcept {
        --allocs_;
        bytes_ -= bytes;
    }
};

template <typename t_type>
struct closing_allocator {
    using value_type = t_type;
    capability_scope* scope_;
    payload_counter* counter_;
    closing_allocator(capability_scope& s, payload_counter& c) noexcept :
        scope_(&s),
        counter_(&c) {}
    template <typename u_type>
    closing_allocator(const closing_allocator<u_type>& o) noexcept :
        scope_(o.scope_),
        counter_(o.counter_) {}
    t_type* allocate(std::size_t n) {
        scope_->close();
        auto* p = std::allocator<t_type>{}.allocate(n);
        counter_->acquire(n * sizeof(t_type));
        return p;
    }
    void deallocate(t_type* p, std::size_t n) noexcept {
        std::allocator<t_type>{}.deallocate(p, n);
        counter_->release(n * sizeof(t_type));
    }
};

struct tracked_payload final {
    std::string bytes_;
    payload_counter* counter_{nullptr};
    tracked_payload(std::size_t n, char fill, payload_counter* c) :
        bytes_(n, fill),
        counter_(c) {
        if (counter_ != nullptr) {
            counter_->acquire(bytes_.size());
        }
    }
    tracked_payload(const tracked_payload&) = delete;
    tracked_payload(tracked_payload&& o) noexcept :
        bytes_(std::move(o.bytes_)),
        counter_(std::exchange(o.counter_, nullptr)) {}
    ~tracked_payload() {
        if (counter_ != nullptr) {
            counter_->release(bytes_.size());
        }
    }
};

class test_capability final {
public:
    test_capability(capability_scope& s, int& exp, payload_counter* res = nullptr, std::size_t* bytes_at = nullptr, const bool* lease = nullptr, bool* lease_at = nullptr) :
        expired_(&exp),
        res_(res),
        bytes_at_(bytes_at),
        lease_(lease),
        lease_at_(lease_at),
        reg_(s, *this) {}
    test_capability(const test_capability& o) noexcept :
        expired_(o.expired_),
        res_(o.res_),
        bytes_at_(o.bytes_at_),
        lease_(o.lease_),
        lease_at_(o.lease_at_),
        reg_(o.reg_, *this) {}
    test_capability(test_capability&& o) noexcept :
        expired_(std::exchange(o.expired_, nullptr)),
        res_(o.res_),
        bytes_at_(o.bytes_at_),
        lease_(o.lease_),
        lease_at_(o.lease_at_),
        reg_(std::move(o.reg_), *this) {}
    void use() const {
        reg_.require_active();
    }
    template <typename t_type>
    task<t_type> attach(task<t_type>&& op) const {
        return reg_.attach(std::move(op));
    }

private:
    void expire() noexcept {
        ++*expired_;
        if (res_ != nullptr && bytes_at_ != nullptr) {
            *bytes_at_ = res_->bytes_;
        }
        if (lease_ != nullptr && lease_at_ != nullptr) {
            *lease_at_ = *lease_;
        }
    }
    int* expired_;
    payload_counter* res_;
    std::size_t* bytes_at_;
    const bool* lease_;
    bool* lease_at_;
    capability_registration<&test_capability::expire> reg_;
};

struct retiring_capability final {
    void expire() noexcept {
        on_expire_(reg_);
    }
    tracked_payload p_;
    move_only_function<void(capability_registration<&retiring_capability::expire>&)> on_expire_;
    capability_registration<&retiring_capability::expire> reg_;
    retiring_capability(capability_scope& s, payload_counter& c, move_only_function<void(capability_registration<&retiring_capability::expire>&)> cb) :
        p_(512, 'k', &c),
        on_expire_(std::move(cb)),
        reg_(s, *this) {}
};

struct frame_observer final {
    payload_counter res_;
    int expired_{0};
    std::size_t bytes_at_{(std::numeric_limits<std::size_t>::max)()};
    std::optional<test_capability> cap_;
    void watch(capability_scope& s, const bool* lease = nullptr, bool* lease_at = nullptr) {
        cap_.emplace(s, expired_, &res_, &bytes_at_, lease, lease_at);
    }
    void expect_released() const {
        EXPECT_TRUE(expired_ == 1 && bytes_at_ == 0U && res_.allocs_ == 0U && res_.bytes_ == 0U);
    }
};

struct frame_lease final {
    bool* active_;
    explicit frame_lease(bool& a) noexcept :
        active_(&a) {
        *active_ = true;
    }
    frame_lease(const frame_lease&) = delete;
    frame_lease(frame_lease&& o) noexcept :
        active_(std::exchange(o.active_, nullptr)) {}
    ~frame_lease() {
        if (active_ != nullptr) {
            *active_ = false;
        }
    }
};

task<void> complete_immediately() {
    co_return;
}
task<void> cold_with_payload(tracked_payload p) {
    if (p.bytes_.empty()) {
        throw std::runtime_error("empty payload");
    }
    co_return;
}
task<void> expired_task() {
    ADD_FAILURE() << "expired task ran";
    co_return;
}
template <typename t_type>
task<t_type> await_moved(task<t_type>& op) {
    co_return co_await std::move(op);
}

struct delivery_borrow final {
    std::atomic_uint* count_;
    explicit delivery_borrow(std::atomic_uint& c) noexcept :
        count_(&c) {
        count_->fetch_add(1);
    }
    delivery_borrow(const delivery_borrow&) = delete;
    delivery_borrow(delivery_borrow&& o) noexcept :
        delivery_borrow(*o.count_) {}
    ~delivery_borrow() {
        count_->fetch_sub(1);
    }
};

struct throw_on_second_move final {
    tracked_payload bytes_;
    int* moves_;
    throw_on_second_move(payload_counter& res, int& m) :
        bytes_(1024, 'm', &res),
        moves_(&m) {}
    throw_on_second_move(const throw_on_second_move&) = delete;
    throw_on_second_move(throw_on_second_move&& o) :
        bytes_(std::move(o.bytes_)),
        moves_(o.moves_) {
        if (++*moves_ == 2) {
            throw std::runtime_error("result extraction failed");
        }
    }
};

template <typename value_type>
struct suspended_runner final {
    worker_pool loops_{{.worker_count_ = 1, .blocking_pool_ = nullptr}};
    const worker_ref worker_{loops_.worker(0)};
    worker_signal signal_{worker_};
    capability_scope scope_{worker_};
    frame_observer frame_;
    std::promise<void> started_;
    std::optional<task<value_type>> op_;

    [[nodiscard]] auto start(const auto& make_task, const bool* lease = nullptr, bool* lease_at = nullptr) {
        loops_.start();
        worker_.submit([&]() -> task<void> {
            frame_.watch(scope_, lease, lease_at);
            auto src = scope_.attach(make_task());
            op_.emplace(std::move(src));
            EXPECT_TRUE(!src.valid() && op_->valid() && scope_.has_pending_operations());
            co_return;
        }())
            .take_value()
            .take_value();
        auto root = worker_.submit(await_moved(*op_)).take_value();
        started_.get_future().get();
        return root;
    }

    void join_scope(std::atomic_bool* stop_flag = nullptr) {
        auto joined = worker_.submit([](capability_scope& s, frame_observer& f) -> task<std::size_t> {
            co_await s.close_and_join();
            co_return f.res_.bytes_;
        }(scope_, frame_))
                          .take_value();
        if (stop_flag != nullptr) {
            stop_flag->store(true);
        }
        EXPECT_TRUE(worker_.post([this] {
            signal_.notify();
        }).accepted());
        EXPECT_EQ(std::move(joined).take_value(), 0U);
    }

    ~suspended_runner() {
        loops_.request_stop();
        loops_.join();
    }
};

}  // namespace ruvia::test::scoped_operation_tests

TEST(Ruvia, value_or_task_transfers_cold_ownership_and_retires_on_extraction_failure) {
    using namespace ruvia::test::scoped_operation_tests;
    ruvia::test::run_on_io_loop([](const ruvia::worker_ref& worker) -> ruvia::task<void> {
        ruvia::value_or_task<std::unique_ptr<int>> source = std::make_unique<int>(42);
        auto moved = std::move(source);
        EXPECT_FALSE(source.ready());
        EXPECT_THROW((void)co_await source, std::logic_error);
        EXPECT_TRUE(moved.ready());
        const auto value = co_await moved;
        EXPECT_EQ(*value, 42);
        EXPECT_FALSE(moved.ready());
        EXPECT_THROW((void)co_await moved, std::logic_error);

        payload_counter payload;
        int moves = 0;
        ruvia::value_or_task<throw_on_second_move> immediate = throw_on_second_move(payload, moves);
        EXPECT_THROW((void)co_await immediate, std::runtime_error);
        EXPECT_EQ(payload.allocs_, 0U);
        EXPECT_THROW((void)co_await immediate, std::logic_error);

        ruvia::capability_scope scope(worker);
        moves = 0;
        ruvia::value_or_task<throw_on_second_move> pending = scope.attach([](ruvia::worker_ref owner, tracked_payload frame, payload_counter& result, int& count) -> ruvia::task<throw_on_second_move> {
            co_await ruvia::yield(owner);
            EXPECT_EQ(frame.bytes_.front(), 'f');
            co_return throw_on_second_move(result, count);
        }(worker, tracked_payload(64, 'f', &payload), payload, moves));
        EXPECT_FALSE(pending.ready());
        EXPECT_EQ(moves, 0);
        EXPECT_THROW((void)co_await pending, std::runtime_error);
        EXPECT_EQ(payload.allocs_, 0U);
        EXPECT_THROW((void)co_await pending, std::logic_error);

        ruvia::value_or_task<void> failed = cold_with_payload(tracked_payload(0, 'e', &payload));
        EXPECT_THROW(co_await failed, std::runtime_error);
        EXPECT_EQ(payload.allocs_, 0U);

        ruvia::value_or_task<void> cold = scope.attach(expired_task());
        auto transferred = std::move(cold);
        scope.close();
        EXPECT_THROW(co_await transferred, std::logic_error);
        EXPECT_THROW(co_await transferred, std::logic_error);
        ruvia::value_or_task<void> completed;
        EXPECT_TRUE(completed.ready());
        co_await completed;
        EXPECT_THROW(co_await completed, std::logic_error);
    });
}

TEST(Ruvia, value_or_task_failed_foreign_start_keeps_scoped_frame_on_owner) {
    using namespace ruvia::test::scoped_operation_tests;
    ruvia::test::handoff_worker owner;
    ruvia::capability_scope scope(owner.worker_);
    payload_counter payload;
    std::optional<ruvia::value_or_task<void>> operation;
    {
        const ruvia::worker_runner_guard runner(owner.attachment_);
        operation.emplace(scope.attach(cold_with_payload(tracked_payload(64, 'c', &payload))));
    }
    ruvia::test::run_on_io_loop([&operation](const ruvia::worker_ref&) -> ruvia::task<void> {
        EXPECT_THROW(co_await *operation, std::logic_error);
    });
    EXPECT_EQ(payload.bytes_, 64U);
    {
        const ruvia::worker_runner_guard runner(owner.attachment_);
        EXPECT_THROW((void)operation->await_ready(), std::logic_error);
        scope.close();
        EXPECT_EQ(payload.allocs_, 0U);
    }
    owner.stop_and_run();
}

TEST(Ruvia, scoped_operation_direct_spawn_and_suspended_retirement_contracts) {
    using namespace ruvia::test::scoped_operation_tests;
    // 1. Direct spawn retires frame before join & capability expiry across immediate/suspended/failed/cancelled.
    {
        enum class kind_t : std::uint8_t { immediate,
            suspended,
            failed,
            cancelled };
        struct obs final {
            std::weak_ptr<int> payload_;
            std::exception_ptr failure_;
            int value_{0}, expirations_{0};
            bool expired_after_{false}, joined_after_{false}, cancelled_{false};
            void expire() noexcept {
                ++expirations_;
                expired_after_ = payload_.expired();
            }
        };
        auto child = [](std::shared_ptr<int> p, ruvia::worker_signal& gate, ruvia::stop_token tok, kind_t k, obs& o) -> ruvia::task<void> {
            if (k != kind_t::immediate) {
                co_await gate.wait();
            }
            o.value_ = *p;
            o.cancelled_ = tok.stop_requested();
            if (k == kind_t::failed) {
                throw std::runtime_error("scoped child failure");
            }
        };
        ruvia::worker_pool loops({.worker_count_ = 1, .blocking_pool_ = nullptr});
        const auto worker = loops.worker(0);
        loops.start();
        for (const auto k : {kind_t::immediate, kind_t::suspended, kind_t::failed, kind_t::cancelled}) {
            obs o;
            worker.submit([&, k]() -> ruvia::task<void> {
                ruvia::capability_scope ops(worker);
                ruvia::task_group children(worker), observers(worker);
                ruvia::worker_signal gate(worker);
                auto payload = std::make_shared<int>(42);
                o.payload_ = payload;
                const ruvia::capability_registration<&obs::expire> cap(ops, o);
                children.spawn(ops.attach(child(std::move(payload), gate, children.token(), k, o)));
                observers.spawn([](ruvia::capability_scope& s, obs& ob) -> ruvia::task<void> {
                    co_await s.close_and_join();
                    ob.joined_after_ = ob.expirations_ == 1 && ob.payload_.expired() && !s.has_pending_operations();
                }(ops, o));
                if (k == kind_t::cancelled) {
                    children.request_stop();
                }
                gate.notify();
                try {
                    co_await children.join();
                } catch (...) {
                    o.failure_ = std::current_exception();
                }
                co_await observers.join();
                EXPECT_THROW(cap.require_active(), std::logic_error);
            }())
                .take_value()
                .take_value();
            EXPECT_TRUE(o.value_ == 42 && o.expirations_ == 1 && o.expired_after_ && o.joined_after_ && o.cancelled_ == (k == kind_t::cancelled));
            if (k == kind_t::failed) {
                EXPECT_THROW(std::rethrow_exception(o.failure_), std::runtime_error);
            } else {
                EXPECT_EQ(o.failure_, nullptr);
            }
        }
        loops.join();
    }

    // 2. Suspended completion/failure/cancel release frame & lease before expiry; owned result & throwing result move.
    for (const int mode : {0, 1, 2}) {
        SCOPED_TRACE(mode);
        bool lease_active = false, lease_at = true;
        std::atomic_bool stop_req{false};
        suspended_runner<bool> run;
        auto root = run.start([&] {
            return [](tracked_payload p, ruvia::worker_signal& sig, std::promise<void>& started, frame_lease lease, int m, std::atomic_bool& stop) -> ruvia::task<bool> {
                (void)lease;
                started.set_value();
                co_await sig.wait();
                if (m == 1) {
                    throw std::runtime_error("operation failure");
                }
                co_return !p.bytes_.empty() && (m != 2 || stop.load());
            }(tracked_payload(1024, 'p', &run.frame_.res_), run.signal_, run.started_, frame_lease(lease_active), mode, stop_req);
        }, &lease_active, &lease_at);
        run.join_scope(mode == 2 ? &stop_req : nullptr);
        if (mode == 1) {
            EXPECT_THROW((void)std::move(root).take_value(), std::runtime_error);
        } else {
            EXPECT_TRUE(std::move(root).take_value());
        }
        run.frame_.expect_released();
        EXPECT_FALSE(lease_at || lease_active);
    }
    {
        suspended_runner<tracked_payload> run;
        payload_counter result_res;
        auto root = run.start([&] {
            return [](tracked_payload p, payload_counter& rres, ruvia::worker_signal& sig, std::promise<void>& started) -> ruvia::task<tracked_payload> {
                started.set_value();
                co_await sig.wait();
                EXPECT_FALSE(p.bytes_.empty());
                tracked_payload out(2048, 'r', &rres);
                co_return out;
            }(tracked_payload(1024, 'p', &run.frame_.res_), result_res, run.signal_, run.started_);
        });
        run.join_scope();
        {
            auto value = std::move(root).take_value();
            run.frame_.expect_released();
            EXPECT_TRUE(value.bytes_.size() == 2048U && result_res.allocs_ == 1U);
        }
        EXPECT_EQ(result_res.allocs_, 0U);
    }
    {
        suspended_runner<throw_on_second_move> run;
        payload_counter result_res;
        int moves = 0;
        auto root = run.start([&] {
            return [](tracked_payload p, payload_counter& rres, int& m, ruvia::worker_signal& sig, std::promise<void>& started) -> ruvia::task<throw_on_second_move> {
                started.set_value();
                co_await sig.wait();
                EXPECT_FALSE(p.bytes_.empty());
                throw_on_second_move out(rres, m);
                co_return out;
            }(tracked_payload(1024, 'p', &run.frame_.res_), result_res, moves, run.signal_, run.started_);
        });
        run.join_scope();
        EXPECT_THROW((void)std::move(root).take_value(), std::runtime_error);
        EXPECT_TRUE(moves == 2 && result_res.allocs_ == 0U);
        run.frame_.expect_released();
    }
}

TEST(Ruvia, scoped_operation_seal_reuse_and_consumer_isolation) {
    using namespace ruvia::test::scoped_operation_tests;
    ruvia::test::run_on_io_loop([](const ruvia::worker_ref& worker) -> ruvia::task<void> {
        // 1. seal() reclaims cold frames (even when dtor drops sibling) and expires capability after last active op finishes.
        ruvia::capability_scope scope(worker);
        int expired = 0;
        bool lease_active = false, lease_at = true;
        test_capability cap(scope, expired, nullptr, nullptr, &lease_active, &lease_at);
        ruvia::worker_signal sig(worker);
        ruvia::stop_source stop;
        ruvia::task_group first(worker), last(worker);
        payload_counter cold_res;
        auto oldest = scope.attach(cold_with_payload(tracked_payload(512, 'o', &cold_res)));
        first.spawn(scope.attach([](ruvia::worker_signal& s) -> ruvia::task<void> {
            co_await s.wait();
        }(sig)));
        auto sibling = std::make_unique<ruvia::task<void>>(scope.attach(cold_with_payload(tracked_payload(512, 's', &cold_res))));
        auto drop_guard = std::shared_ptr<int>(new int(0), [&sibling](int* p) {
            delete p;
            sibling.reset();
        });
        auto newest = scope.attach([](tracked_payload, std::shared_ptr<int>) -> ruvia::task<void> {
            co_return;
        }(tracked_payload(512, 'd', &cold_res), std::move(drop_guard)));
        auto last_status = ruvia::sleep_status::elapsed;
        last.spawn(scope.attach([](const ruvia::worker_ref& w, ruvia::stop_token tok, frame_lease l, ruvia::sleep_status& out) -> ruvia::task<void> {
            (void)l;
            out = co_await ruvia::sleep_for(w, std::chrono::hours(1), std::move(tok));
        }(worker, stop.token(), frame_lease(lease_active), last_status)));

        scope.seal();
        EXPECT_TRUE(!oldest.valid() && !newest.valid() && sibling == nullptr && cold_res.bytes_ == 0U);
        cap.use();
        sig.notify();
        co_await first.join();
        cap.use();
        stop.request_stop();
        co_await last.join();
        EXPECT_TRUE(last_status == ruvia::sleep_status::cancelled && expired == 1 && !lease_at);
        EXPECT_THROW(cap.use(), std::logic_error);
        scope.close();
        EXPECT_EQ(expired, 1);

        // 2. Reuse worker_timer_registration & worker_signal across scopes; consumer continues after close_and_join.
        ruvia::worker_signal tick(worker), rel(worker), got(worker), fin(worker);
        ruvia::worker_timer_registration timer;
        int ticks = 0;
        for (int expected : {1, 2}) {
            int exp = 0;
            ruvia::capability_scope s(worker);
            test_capability c(s, exp);
            EXPECT_EQ(co_await c.attach([](const ruvia::worker_ref& w, ruvia::worker_signal& sg, int& n, ruvia::worker_timer_registration& t) -> ruvia::task<int> {
                EXPECT_TRUE(t.schedule(w, std::chrono::steady_clock::now(), [&sg, &n](ruvia::worker_timer_status) noexcept {
                    ++n;
                    sg.notify();
                }));
                co_await sg.wait();
                co_return n;
            }(worker, tick, ticks, timer)),
                expected);
            co_await s.close_and_join();
            EXPECT_EQ(exp, 1);
        }

        std::unique_ptr<int> result;
        bool consumer_done = false;
        ruvia::task_group children(worker);
        {
            int exp = 0;
            ruvia::capability_scope ops(worker);
            test_capability c(ops, exp);
            children.spawn([](ruvia::task<std::unique_ptr<int>> p, std::unique_ptr<int>& dst, ruvia::worker_signal& g, ruvia::worker_signal& f, bool& done) -> ruvia::task<void> {
                dst = co_await std::move(p);
                g.notify();
                co_await f.wait();
                done = true;
            }(c.attach([](ruvia::worker_signal& r, test_capability& cr) -> ruvia::task<std::unique_ptr<int>> {
                co_await r.wait();
                cr.use();
                co_return std::make_unique<int>(42);
            }(rel, c)),
                                                                                                                                                                result, got, fin, consumer_done));
            ruvia::task_group closer(worker);
            closer.spawn([](ruvia::capability_scope& s) -> ruvia::task<void> {
                co_await s.close_and_join();
            }(ops));
            rel.notify();
            co_await closer.join();
            EXPECT_EQ(exp, 1);
            EXPECT_THROW(c.use(), std::logic_error);
        }
        co_await got.wait();
        EXPECT_TRUE(result != nullptr && *result == 42 && !consumer_done);
        fin.notify();
        co_await children.join();
        EXPECT_TRUE(consumer_done);
    });
}

TEST(Ruvia, scoped_operation_root_publication_swap_and_delivery_borrows) {
    using namespace ruvia::test::scoped_operation_tests;
    // 1. Publishes owned root results after close, waits for independent roots, and supports std::swap during join.
    {
        payload_counter result_res;
        auto [slot_a, slot_b] = [&] {
            ruvia::test::handoff_worker owner;
            ruvia::worker_signal rel_a(owner.worker_), rel_b(owner.worker_);
            ruvia::capability_scope ops(owner.worker_);
            int expired = 0;
            std::optional<test_capability> cap;
            const auto produce = [](ruvia::worker_signal& sig, payload_counter& rres, std::size_t sz, char ch) -> ruvia::task<tracked_payload> {
                co_await sig.wait();
                co_return tracked_payload(sz, ch, &rres);
            };
            std::optional<ruvia::root_task<tracked_payload>> a, b;
            asio::post(owner.io_, [&] {
                cap.emplace(ops, expired);
                a.emplace(owner.worker_.submit(ops.attach(produce(rel_a, result_res, 1024, 'a'))).take_value());
                b.emplace(owner.worker_.submit(ops.attach(produce(rel_b, result_res, 2048, 'b'))).take_value());
            });
            owner.poll_as_runner();
            auto joined = owner.worker_.submit([](ruvia::capability_scope& s) -> ruvia::task<void> {
                co_await s.close_and_join();
            }(ops))
                              .take_value();
            owner.poll_as_runner();
            EXPECT_FALSE(ops.active() || joined.ready() || a->ready() || b->ready());
            std::swap(*a, *b);
            EXPECT_TRUE(owner.worker_.post([&] {
                rel_a.notify();
            }).accepted());
            owner.poll_as_runner();
            EXPECT_TRUE(b->ready() && !a->ready() && !joined.ready() && expired == 0);
            EXPECT_TRUE(owner.worker_.post([&] {
                rel_b.notify();
            }).accepted());
            owner.stop_and_run();
            std::move(joined).take_value();
            EXPECT_EQ(expired, 1);
            return std::pair{std::move(*a), std::move(*b)};
        }();
        ASSERT_TRUE(slot_a.ready() && slot_b.ready() && result_res.allocs_ == 2U);
        EXPECT_EQ(std::move(slot_a).take_value().bytes_.size(), 2048U);
        EXPECT_THROW((void)std::move(slot_a).take_value(), std::logic_error);
        EXPECT_EQ(std::move(slot_b).take_value().bytes_.size(), 1024U);
        EXPECT_EQ(result_res.allocs_, 0U);
    }

    // 2. root_task publication and rejected launch retire delivery borrows before take_value() returns.
    {
        ruvia::worker_pool loops({.worker_count_ = 1, .blocking_pool_ = nullptr});
        const auto worker = loops.worker(0);
        loops.start();
        std::atomic_uint borrows{0};
        auto produce = [](std::atomic_uint& b, bool fail) -> ruvia::task<delivery_borrow> {
            if (fail) {
                throw std::runtime_error("delivery failed");
            }
            co_return delivery_borrow(b);
        };
        for (int i = 0; i < 8; ++i) {
            {
                auto val = worker.submit(produce(borrows, false)).take_value().take_value();
                EXPECT_EQ(borrows.load(), 1U);
            }
            EXPECT_EQ(borrows.load(), 0U);
            EXPECT_THROW((void)worker.submit(produce(borrows, true)).take_value().take_value(), std::runtime_error);
            EXPECT_EQ(borrows.load(), 0U);
        }
        loops.join();

        ruvia::worker_pool failing({.worker_count_ = 1, .blocking_pool_ = nullptr});
        const auto fw = failing.worker(0);
        ASSERT_TRUE(fw.post([] {
            throw std::runtime_error("stop queue");
        }).accepted());
        auto cold_root = fw.submit([](delivery_borrow b) -> ruvia::task<delivery_borrow> {
            co_return std::move(b);
        }(delivery_borrow(borrows)))
                             .take_value();
        EXPECT_EQ(borrows.load(), 1U);
        failing.start();
        EXPECT_THROW((void)std::move(cold_root).take_value(), std::exception);
        EXPECT_EQ(borrows.load(), 0U);
        EXPECT_THROW(failing.join(), std::runtime_error);
    }
}

TEST(Ruvia, scoped_operation_cold_frame_ownership_empty_and_completed_rejections) {
    using namespace ruvia::test::scoped_operation_tests;
    // Nested task creation during parameter move keeps frames independent under -fno-elide-constructors.
    ruvia::test::post_on_io_loop([](const ruvia::worker_ref& worker) {
        struct nested_input final {
            tracked_payload outer_;
            payload_counter& inner_;
            std::optional<ruvia::task<void>>& sibling_;
            nested_input(tracked_payload o, payload_counter& i, std::optional<ruvia::task<void>>& s) :
                outer_(std::move(o)),
                inner_(i),
                sibling_(s) {
                sibling_.emplace(cold_with_payload(tracked_payload(32, 'i', &inner_)));
            }
            nested_input(nested_input&& o) :
                nested_input(std::move(o.outer_), o.inner_, o.sibling_) {}
        };
        payload_counter outer, inner;
        std::optional<ruvia::task<void>> sibling;
        ruvia::capability_scope scope(worker);
        auto task = scope.attach([](nested_input in) -> ruvia::task<void> {
            (void)in;
            co_return;
        }(nested_input(tracked_payload(64, 'o', &outer), inner, sibling)));
        ASSERT_TRUE(task.valid() && outer.bytes_ == 64U);
        scope.close();
        EXPECT_TRUE(!task.valid() && outer.bytes_ == 0U && sibling && sibling->valid() && inner.bytes_ == 32U);
        sibling.reset();
        EXPECT_EQ(inner.bytes_, 0U);

        ruvia::capability_scope unwind_scope(worker);
        auto unwind_op = unwind_scope.attach(complete_immediately());
        {
            auto awaiter = std::move(unwind_op).operator co_await();
            EXPECT_FALSE(awaiter.await_ready());
        }
        EXPECT_FALSE(unwind_scope.has_pending_operations());

        // Retaining a composing awaiter must not retain frame-owned resources.
        for (const bool scoped : {false, true}) {
            for (const bool fail : {false, true}) {
                payload_counter payload;
                auto child = cold_with_payload(tracked_payload(fail ? 0 : 32, 'p', &payload));
                auto operation = scoped ? unwind_scope.attach(std::move(child)) : std::move(child);
                auto started = std::move(operation).operator co_await();
                ASSERT_FALSE(started.await_ready());
                started.await_suspend(std::noop_coroutine()).resume();
                if (fail) {
                    EXPECT_THROW(started.await_resume(), std::runtime_error);
                } else {
                    started.await_resume();
                }
                EXPECT_EQ(payload.allocs_, 0U);
                EXPECT_THROW((void)started.await_suspend(std::noop_coroutine()), std::logic_error);
            }
        }
        EXPECT_FALSE(unwind_scope.has_pending_operations());

        auto retained = unwind_scope.attach(expired_task());
        auto awaiter = std::move(retained).operator co_await();
        ASSERT_FALSE(awaiter.await_ready());
        unwind_scope.seal();
        EXPECT_THROW((void)awaiter.await_suspend(std::noop_coroutine()), std::logic_error);
        EXPECT_FALSE(unwind_scope.has_pending_operations());
    });

    // Cold close reclaims frame before expiry & rejects start; post-close/empty/completed rejections.
    ruvia::test::run_on_io_loop([](const ruvia::worker_ref& worker) -> ruvia::task<void> {
        ruvia::capability_scope scope(worker);
        frame_observer frame;
        frame.watch(scope);
        auto op = scope.attach(cold_with_payload(tracked_payload(512, 'p', &frame.res_)));
        auto moved(std::move(op));
        EXPECT_TRUE(!op.valid() && moved.valid() && frame.res_.bytes_ > 0U);
        scope.close();
        frame.expect_released();
        EXPECT_FALSE(moved.valid() || scope.has_pending_operations());
        EXPECT_THROW(co_await std::move(moved), std::logic_error);

        payload_counter post_res;
        auto late = scope.attach(cold_with_payload(tracked_payload(512, 'l', &post_res)));
        EXPECT_EQ(post_res.bytes_, 0U);
        EXPECT_THROW(co_await std::move(late), std::logic_error);

        ruvia::capability_scope scope2(worker);
        auto empty = complete_immediately();
        auto retained = std::move(empty);
        EXPECT_THROW((void)scope2.attach(std::move(empty)), std::logic_error);
        EXPECT_FALSE(scope2.has_pending_operations());
        EXPECT_THROW(co_await std::move(empty), std::logic_error);
        EXPECT_TRUE(retained.valid());

        auto once = scope2.attach(complete_immediately());
        co_await std::move(once);
        EXPECT_THROW(co_await std::move(once), std::logic_error);
        scope2.close();
    });
}

TEST(Ruvia, scoped_operation_cross_worker_affinity_and_asio_bridge) {
    using namespace ruvia::test::scoped_operation_tests;
    // 1. Off-worker capability_scope preconditions.
    {
        const ruvia::worker_ref empty;
        EXPECT_THROW((void)ruvia::capability_scope(empty), std::invalid_argument);
        ruvia::test::handoff_worker owner;
        ruvia::capability_scope scope(owner.worker_);
        int expired = 0;
        EXPECT_THROW((void)scope.attach(complete_immediately()), std::logic_error);
        EXPECT_THROW((void)test_capability(scope, expired), std::logic_error);
        auto join_op = scope.close_and_join();
        EXPECT_THROW((void)join_op.await_ready(), std::logic_error);
        std::optional<ruvia::task<void>> bound;
        ASSERT_TRUE(owner.worker_.post([&] {
            EXPECT_THROW((void)join_op.await_ready(), std::logic_error);
            EXPECT_TRUE(scope.active());
            bound.emplace(scope.attach(complete_immediately()));
        }).accepted());
        owner.poll_as_runner();
        EXPECT_THROW((void)std::move(*bound).operator co_await(), std::logic_error);
        EXPECT_THROW(ruvia::sync_wait(std::move(*bound)), std::logic_error);
        EXPECT_TRUE(bound->valid());
        ASSERT_TRUE(owner.worker_.post([&] {
            bound.reset();
            scope.close();
            owner.attachment_.request_stop();
        }).accepted());
        owner.attachment_.run();
    }

    // 2. submit & async_start/as_awaitable/deferred reject wrong-worker live scoped tasks;
    //    empty & expired tasks fail on run; allocator closing scope rolls back async_start.
    {
        ruvia::test::handoff_worker owner(1), other;
        ruvia::capability_scope scope(owner.worker_);
        payload_counter res;
        const auto work = [](tracked_payload in, const ruvia::worker_ref& w) -> ruvia::task<int> {
            EXPECT_TRUE(w.is_current());
            co_return static_cast<int>(in.bytes_.size());
        };
        std::optional<ruvia::task<int>> op_submit, op_asio;
        auto deferred = [&] {
            const ruvia::worker_runner_guard r(owner.attachment_);
            op_submit.emplace(scope.attach(work(tracked_payload(512, 's', &res), owner.worker_)));
            op_asio.emplace(scope.attach(work(tracked_payload(256, 'a', &res), owner.worker_)));
            EXPECT_THROW((void)other.worker_.submit(std::move(*op_submit)), std::logic_error);
            EXPECT_THROW((void)ruvia::when_all(other.worker_, std::move(*op_submit)), std::logic_error);
            EXPECT_TRUE(op_submit->valid());
            EXPECT_TRUE(owner.worker_.post([] {}).accepted());
            auto full = owner.worker_.submit(std::move(*op_submit));
            EXPECT_EQ(full.status(), ruvia::post_status::queue_full);
            op_submit.emplace(std::move(full).take_rejected());
            auto stopping = ruvia::worker_ref{}.submit(std::move(*op_submit));
            EXPECT_EQ(stopping.status(), ruvia::post_status::stopping);
            op_submit.emplace(std::move(stopping).take_rejected());
            return ruvia::async_start(scope.attach(work(tracked_payload(128, 'd', &res), owner.worker_)), asio::deferred);
        }();
        int delivered = 0;
        const auto make_cb = [&] {
            return asio::bind_executor(owner.io_.get_executor(), [&](ruvia::task_completion_result<int>&& r) {
                delivered += std::get<0>(r);
            });
        };
        {
            const ruvia::worker_runner_guard r(other.attachment_);
            ruvia::capability_scope destination(other.worker_);
            int expired = 0;
            test_capability capability(destination, expired);
            {
                auto local = destination.attach(expired_task());
                EXPECT_THROW((void)ruvia::when_all(other.worker_, std::move(local), std::move(*op_submit)), std::logic_error);
                EXPECT_TRUE(local.valid() && op_submit->valid());
            }
            EXPECT_THROW((void)destination.attach(std::move(*op_submit)), std::logic_error);
            EXPECT_THROW((void)capability.attach(std::move(*op_asio)), std::logic_error);
            EXPECT_TRUE(op_submit->valid() && op_asio->valid());
            EXPECT_FALSE(destination.has_pending_operations());
            EXPECT_THROW((void)owner.worker_.submit(std::move(*op_submit)), std::logic_error);
            EXPECT_THROW(ruvia::async_start(std::move(*op_asio), make_cb()), std::logic_error);
            EXPECT_THROW((void)ruvia::as_awaitable(std::move(*op_asio)), std::logic_error);
            EXPECT_THROW(std::move(deferred)(make_cb()), std::logic_error);
            EXPECT_TRUE(op_submit->valid() && op_asio->valid());
        }
        owner.poll_as_runner();
        std::optional<ruvia::root_task<int>> root;
        {
            const ruvia::worker_runner_guard r(owner.attachment_);
            root.emplace(owner.worker_.submit(std::move(*op_submit)).take_value());
            ruvia::async_start(std::move(*op_asio), make_cb());
            std::move(deferred)(make_cb());
        }
        owner.poll_as_runner();
        EXPECT_TRUE(std::move(*root).take_value() == 512 && delivered == 384 && res.allocs_ == 0U);

        std::optional<ruvia::task<void>> empty_task, expired_op;
        {
            const ruvia::worker_runner_guard r(owner.attachment_);
            ruvia::capability_scope rollback_scope(owner.worker_);
            payload_counter allocs;
            auto alloc_cb = asio::bind_allocator(closing_allocator<int>(rollback_scope, allocs), asio::bind_executor(owner.io_.get_executor(), [](std::exception_ptr) {
                ADD_FAILURE() << "rolled back";
            }));
            EXPECT_THROW(ruvia::async_start(rollback_scope.attach(expired_task()), std::move(alloc_cb)), std::logic_error);
            EXPECT_EQ(allocs.allocs_, 0U);

            auto def_exp = ruvia::async_start(scope.attach(expired_task()), asio::deferred);
            empty_task.emplace(scope.attach(expired_task()));
            expired_op.emplace(std::move(*empty_task));
            scope.close();
            EXPECT_THROW(std::move(def_exp)(asio::bind_executor(owner.io_.get_executor(), [](std::exception_ptr) {
                ADD_FAILURE() << "expired ran";
            })),
                std::logic_error);
        }
        EXPECT_THROW((void)other.worker_.submit(std::move(*empty_task)), std::logic_error);
        auto exp_root = other.worker_.submit(std::move(*expired_op)).take_value();
        other.poll_as_runner();
        EXPECT_THROW(std::move(exp_root).take_value(), std::logic_error);
        owner.stop_and_run();
        other.stop_and_run();
    }

    // 3. async_start retires foreign-thread completion on starting worker before delivering to handler executor.
    {
        ruvia::test::handoff_worker owner;
        asio::io_context handler_io;
        ruvia::capability_scope scope(owner.worker_);
        payload_counter frames;
        ruvia::move_only_function<void()> finish;
        bool delivered = false;
        asio::post(owner.io_, [&] {
            const auto produce = [](tracked_payload f, const ruvia::worker_ref& worker, ruvia::move_only_function<void()>& finish_cb) -> ruvia::task<int> {
                (void)co_await ruvia::async_asio([&finish_cb](auto h) {
                    finish_cb = [h = std::move(h)]() mutable {
                        h(std::error_code{});
                    };
                });
                EXPECT_FALSE(worker.is_current());
                co_return static_cast<int>(f.bytes_.size());
            };
            ruvia::async_start(scope.attach(produce(tracked_payload(512, 'f', &frames), owner.worker_, finish)), asio::bind_executor(handler_io.get_executor(), [&](ruvia::task_completion_result<int>&& val) {
                EXPECT_TRUE(std::get<0>(val) == 512 && frames.allocs_ == 0U && !scope.has_pending_operations());
                delivered = true;
            }));
            scope.seal();
        });
        owner.poll_as_runner();
        ASSERT_TRUE(finish);
        owner.attachment_.request_stop();
        owner.poll_as_runner();
        EXPECT_TRUE(owner.attachment_.valid());
        std::thread([&] {
            finish();
        }).join();
        EXPECT_EQ(frames.allocs_, 1U);
        owner.attachment_.run();
        EXPECT_FALSE(owner.attachment_.valid() || delivered);
        handler_io.run();
        EXPECT_TRUE(delivered);
    }
}

TEST(Ruvia, scoped_operation_seal_rejects_reentrant_sibling_start) {
    using namespace ruvia::test::scoped_operation_tests;
    ruvia::test::post_on_io_loop([](const ruvia::worker_ref& worker) {
        ruvia::capability_scope scope(worker);
        ruvia::task_group children(worker);
        frame_observer frame;
        frame.watch(scope);
        std::optional<ruvia::task<void>> first, second;
        bool rejected = false;
        // Whichever frame is destroyed first tries to start the other.
        const auto attach = [&](std::optional<ruvia::task<void>>& sibling) {
            auto on_retire = std::shared_ptr<void>(nullptr, [&children, &sibling, &rejected](void*) {
                if (sibling->valid()) {
                    try {
                        children.spawn(std::move(*sibling));
                    } catch (const std::logic_error&) {
                        rejected = sibling->valid();
                    }
                }
            });
            return scope.attach([](tracked_payload, std::shared_ptr<void>) -> ruvia::task<void> {
                ADD_FAILURE() << "sealed scope started a cold sibling";
                co_return;
            }(tracked_payload(64, 's', &frame.res_), std::move(on_retire)));
        };
        first.emplace(attach(second));
        second.emplace(attach(first));
        scope.seal();
        EXPECT_TRUE(rejected);
        EXPECT_FALSE(first->valid() || second->valid() || scope.has_pending_operations());
        frame.expect_released();
    });
}

TEST(Ruvia, scoped_capabilities_copy_move_and_reentrant_retirement) {
    using namespace ruvia::test::scoped_operation_tests;
    // 1. Copy/move/unregister capabilities without expiring siblings.
    ruvia::test::post_on_io_loop([](const ruvia::worker_ref& worker) {
        ruvia::capability_scope scope(worker);
        int expired = 0, discarded = 0;
        test_capability tail(scope, expired), source(scope, expired);
        std::optional<test_capability> drop(std::in_place, scope, discarded);
        test_capability moved(std::move(source));
        EXPECT_THROW(source.use(), std::logic_error);
        test_capability copied(moved);
        drop.reset();
        scope.close();
        EXPECT_TRUE(expired == 3 && discarded == 0);
        test_capability expired_copy(copied);
        for (const auto* c : {&source, &moved, &copied, &tail, &expired_copy}) {
            EXPECT_THROW(c->use(), std::logic_error);
        }
        scope.close();
        EXPECT_EQ(expired, 3);
    });

    // 2. Canonical reentrant cold-frame dtor & capability expire() cleanup (self/sibling destruction + close_and_join).
    ruvia::test::run_on_io_loop([](const ruvia::worker_ref& worker) -> ruvia::task<void> {
        for (const bool close_via_scope : {false, true}) {
            ruvia::task_group children(worker);
            auto owned_scope = std::make_unique<ruvia::capability_scope>(worker);
            frame_observer frame;
            frame.watch(*owned_scope);
            bool joined_clean = false;
            std::unique_ptr<ruvia::task<void>> op;
            auto on_dtor = std::shared_ptr<int>(new int(0), [&](int* p) {
                delete p;
                owned_scope->close();
                if (close_via_scope) {
                    op.reset();
                }
                EXPECT_EQ(frame.expired_, 0);
                children.spawn([](std::unique_ptr<ruvia::capability_scope>* s, frame_observer* f, bool* ok) -> ruvia::task<void> {
                    co_await (*s)->close_and_join();
                    *ok = f->expired_ == 1 && f->res_.bytes_ == 0U;
                    s->reset();
                }(&owned_scope, &frame, &joined_clean));
            });
            op = std::make_unique<ruvia::task<void>>(owned_scope->attach([](tracked_payload, std::shared_ptr<int>) -> ruvia::task<void> {
                co_return;
            }(tracked_payload(512, 'r', &frame.res_), std::move(on_dtor))));
            if (close_via_scope) {
                owned_scope->close();
            } else {
                op.reset();
            }
            co_await children.join();
            EXPECT_TRUE(joined_clean && op == nullptr && owned_scope == nullptr);
            frame.expect_released();
        }

        auto scope = std::make_unique<ruvia::capability_scope>(worker);
        ruvia::task_group children(worker);
        payload_counter res;
        int expired = 0;
        bool active = false, joined_during = true, expired_before = false;
        std::unique_ptr<retiring_capability> self, sibling;
        sibling = std::make_unique<retiring_capability>(*scope, res, [](auto&) {});
        self = std::make_unique<retiring_capability>(*scope, res, [&](auto& reg) {
            ++expired;
            active = true;
            try {
                reg.require_active();
            } catch (const std::logic_error&) {
                expired_before = true;
            }
            scope->close();
            children.spawn([](std::unique_ptr<ruvia::capability_scope>* sp, bool* act, bool* jd) -> ruvia::task<void> {
                co_await (*sp)->close_and_join();
                *jd = *act;
                sp->reset();
            }(&scope, &active, &joined_during));
            active = false;
            sibling.reset();
            self.reset();
        });
        scope->close();
        co_await children.join();
        EXPECT_TRUE(self == nullptr && sibling == nullptr && scope == nullptr && expired_before && !joined_during && expired == 1 && res.allocs_ == 0U);
    });
}

TEST(Ruvia, task_valid_concurrent_during_scope_retirement) {
    using namespace ruvia::test::scoped_operation_tests;
    ruvia::worker_pool pool({.worker_count_ = 1, .queue_capacity_ = 64, .blocking_pool_ = nullptr});
    pool.start();
    const auto worker = pool.worker(0);
    for (int iter = 0; iter < 100; ++iter) {
        std::optional<ruvia::capability_scope> scope;
        std::optional<ruvia::task<void>> attached;
        std::promise<void> ready, retired, cleaned;
        ASSERT_TRUE(worker.post([&] {
            scope.emplace(worker);
            attached.emplace(scope->attach(complete_immediately()));
            ready.set_value();
        }).accepted());
        ready.get_future().wait();
        ASSERT_TRUE(worker.post([&] {
            scope->close();
            retired.set_value();
        }).accepted());
        while (attached->valid()) {
            std::this_thread::yield();
        }
        EXPECT_FALSE(attached->valid());
        retired.get_future().wait();
        ASSERT_TRUE(worker.post([&] {
            attached.reset();
            scope.reset();
            cleaned.set_value();
        }).accepted());
        cleaned.get_future().wait();
    }
    pool.join();
}

TEST(RuviaDeathTest, operation_scope_cannot_leave_a_reentrant_join_borrowing_a_destroyed_scope) {
    using namespace ruvia::test::scoped_operation_tests;
    ASSERT_EXIT(
        {
            ruvia::test::handoff_worker owner;
            const ruvia::worker_runner_guard runner(owner.attachment_);
            std::optional<ruvia::capability_scope> scope(std::in_place, owner.worker_);
            std::optional<ruvia::capability_scope::join_operation> join;
            payload_counter counter;
            retiring_capability capability(*scope, counter, [&join, &bound = *scope](auto&) {
                join.emplace(bound.close_and_join());
                ASSERT_FALSE(join->await_ready());
                ASSERT_TRUE(join->await_suspend(std::noop_coroutine()));
                ruvia::test::exit_success_on_terminate();
            });
            scope.reset();
            std::_Exit(EXIT_FAILURE);
        },
        ::testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(RuviaDeathTest, operation_scope_join_terminates_when_destroyed_before_await_resume) {
    ASSERT_EXIT(
        {
            ruvia::test::handoff_worker owner;
            const ruvia::worker_runner_guard runner(owner.attachment_);
            ruvia::capability_scope scope(owner.worker_);
            ruvia::stop_source stop;
            ruvia::task_group driver(owner.worker_);
            driver.spawn(scope.attach([](const ruvia::worker_ref& w, ruvia::stop_token tok) -> ruvia::task<void> {
                (void)co_await ruvia::sleep_for(w, std::chrono::hours(1), std::move(tok));
            }(owner.worker_, stop.token())));
            auto join_op = scope.close_and_join();
            ASSERT_FALSE(join_op.await_ready());
            ASSERT_TRUE(join_op.await_suspend(std::noop_coroutine()));
            stop.request_stop();
            while (owner.io_.poll() != 0U) {
            }
            ruvia::test::exit_success_on_terminate();
        },
        ::testing::ExitedWithCode(EXIT_SUCCESS), "");
}
