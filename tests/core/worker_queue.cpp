#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <asio/co_spawn.hpp>
#include <asio/io_context.hpp>
#include <asio/post.hpp>
#include <gtest/gtest.h>

#include "handoff_fixture.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/failure_report.h"
#include "ruvia/function_ref.h"
#include "ruvia/lane_lease.h"
#include "ruvia/move_only_function.h"
#include "ruvia/operation_abort.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/task_combinators.h"
#include "ruvia/worker_cancellation.h"
#include "ruvia/worker_pool.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_runtime.h"
#include "ruvia/worker_timer.h"
#include "ruvia/worker_wait.h"

namespace ruvia::test::worker_queue_tests {

struct queued_resume final {
    struct promise_type {
        queued_resume get_return_object() noexcept {
            return queued_resume(std::coroutine_handle<promise_type>::from_promise(*this));
        }
        std::suspend_always initial_suspend() noexcept {
            return {};
        }
        std::suspend_always final_suspend() noexcept {
            return {};
        }
        void return_void() noexcept {}
        void unhandled_exception() {
            throw;
        }
    };
    explicit queued_resume(std::coroutine_handle<promise_type> h) noexcept :
        handle_(h) {}
    queued_resume(const queued_resume&) = delete;
    ~queued_resume() {
        handle_.destroy();
    }
    std::coroutine_handle<promise_type> handle_;
};

queued_resume record_resume(bool& ran, const worker_ref& worker, bool fail = false) {
    ran = worker.is_current();
    if (fail) {
        throw std::range_error("resume failed");
    }
    co_return;
}

struct move_counted final {
    int value_{0};
    int moves_{0};
    explicit move_counted(int value) noexcept :
        value_(value) {}
    move_counted(const move_counted&) = delete;
    move_counted(move_counted&& o) noexcept :
        value_(o.value_),
        moves_(o.moves_ + 1) {}
};

struct throwing_move_result final {
    int value_{0};
    explicit throwing_move_result(int value) noexcept :
        value_(value) {}
    throwing_move_result(const throwing_move_result&) = delete;
    throwing_move_result(throwing_move_result&& o) noexcept(false) :
        value_(o.value_) {}
};

[[nodiscard]] int double_value(int v) noexcept {
    return v * 2;
}
[[nodiscard]] int& identity_ref(int& v) noexcept {
    return v;
}

struct member_probe final {
    int field_{0};
    [[nodiscard]] int read() const noexcept {
        return field_;
    }
    int& add(int value) noexcept {
        field_ += value;
        return field_;
    }
    void checked_add(int value) {
        if (value < 0) {
            throw std::invalid_argument("negative increment");
        }
        field_ += value;
    }
};

template <typename ref_type, auto fn>
concept supports_from_function = requires { ref_type::template from_function<fn>(); };

template <typename ref_type, auto member, typename target_type>
concept supports_from_member = requires(target_type&& target) {
    ref_type::template from_member<member>(std::forward<target_type>(target));
};

template <template <typename> class wrapper_template>
struct accepts_single_type_template final {
    static constexpr bool value = std::is_object_v<wrapper_template<void()>>;
};
static_assert(accepts_single_type_template<function_ref>::value && accepts_single_type_template<move_only_function>::value);

template <typename signature_type>
concept owning_callable_signature = requires { sizeof(move_only_function<signature_type>); };
static_assert(owning_callable_signature<int&()> && owning_callable_signature<int&() const> && owning_callable_signature<int&() noexcept> && owning_callable_signature<int&() const noexcept>);
static_assert(!owning_callable_signature<int&() &> && !owning_callable_signature<int&() const&> && !owning_callable_signature<int&() &&> && !owning_callable_signature<int&() const&&>);
static_assert(compatible_function_signature<int&() const, int&() const>);
static_assert(compatible_function_signature<int&() const noexcept, int&()>);
static_assert(!compatible_function_signature<int&(), int&() const> && !compatible_function_signature<int&(), int&() noexcept>);
static_assert(!compatible_function_signature<int&() const, int&() &&> && !compatible_function_signature<int&(), int()>);

struct captured_failure_record final {
    std::string context_;
    std::string detail_;
};

std::mutex& captured_failures_mutex() noexcept {
    static std::mutex m;
    return m;
}
std::vector<captured_failure_record>& captured_failures() noexcept {
    static std::vector<captured_failure_record> records;
    return records;
}
void record_unhandled_failure(std::string_view context, std::string_view detail) noexcept {
    try {
        const std::lock_guard lock(captured_failures_mutex());
        captured_failures().push_back({std::string(context), std::string(detail)});
    } catch (...) {
    }
}

struct scoped_failure_sink final {
    unhandled_failure_sink previous_;
    explicit scoped_failure_sink(unhandled_failure_sink repl) noexcept :
        previous_(set_unhandled_failure_sink(repl)) {}
    ~scoped_failure_sink() {
        set_unhandled_failure_sink(previous_);
    }
    scoped_failure_sink(const scoped_failure_sink&) = delete;
};

}  // namespace ruvia::test::worker_queue_tests

TEST(Ruvia, worker_queue_payload_rejects_null_wrapper_and_invokes_member_on_owned_value) {
    struct payload final {
        int& received_;
        ruvia::move_only_function<void()> wrap() && {
            return [&received = received_] {
                received = 17;
            };
        }
    };
    int received = 0;
    ruvia::test::handoff_worker owner(1);
    using wrapper = decltype(&payload::wrap);
    EXPECT_THROW((void)owner.worker_.post_payload(payload{received}, wrapper{}), std::invalid_argument);
    ASSERT_TRUE(owner.worker_.post_payload(payload{received}, &payload::wrap).accepted());
    owner.stop_and_run();
    EXPECT_EQ(received, 17);
}

TEST(Ruvia, worker_queue_fairness_factory_admission_and_asio_interop) {
    // 1. Reposting yields to io_context between batches.
    {
        struct reposting final {
            const ruvia::worker_ref* w_;
            ruvia::worker_attachment* a_;
            const bool* foreign_;
            unsigned* runs_;
            void operator()() const {
                if (++*runs_ < 1000 && !*foreign_) {
                    (void)w_->post(*this);
                } else {
                    a_->request_stop();
                }
            }
        };
        ruvia::test::handoff_worker owner(1);
        bool foreign = false;
        unsigned runs = 0;
        ASSERT_TRUE(owner.worker_.post(reposting{&owner.worker_, &owner.attachment_, &foreign, &runs}).accepted());
        asio::post(owner.io_, [&foreign] {
            foreign = true;
        });
        owner.attachment_.run();
        EXPECT_TRUE(foreign);
        EXPECT_EQ(runs, 2U);
    }

    // 2. post_factory charges admission and reuses slot for retained post_payload.
    {
        ruvia::test::handoff_worker owner(1);
        unsigned wraps = 0;
        int received = 0;
        std::unique_ptr<int> retained;
        const auto wrap = [&](std::unique_ptr<int>&& p) -> ruvia::move_only_function<void()> {
            ++wraps;
            return [&received, p = std::move(p)] {
                received = *p;
            };
        };
        ASSERT_EQ(owner.worker_.post_factory([&]() -> ruvia::move_only_function<void()> {
            auto refused = owner.worker_.post_payload(std::make_unique<int>(17), wrap);
            EXPECT_EQ(refused.status(), ruvia::post_status::queue_full);
            retained = std::move(refused).take_rejected();
            return [] {};
        }),
            ruvia::post_status::accepted);
        EXPECT_EQ(wraps, 0U);
        owner.poll_as_runner();
        owner.io_.restart();
        ASSERT_EQ(owner.worker_.post_payload(std::move(retained), wrap), ruvia::post_status::accepted);
        owner.poll_as_runner();
        EXPECT_TRUE(wraps == 1U && received == 17);
        owner.stop_and_run();
    }

    // 3. Bounded drain yields to asio::post across 300 FIFO items & asio_context/executor throw on empty/retired loop.
    {
        ruvia::worker_ref empty;
        EXPECT_THROW((void)ruvia::asio_context(empty), std::logic_error);
        EXPECT_THROW((void)ruvia::asio_executor(empty), std::logic_error);
        ruvia::worker_pool loops({.worker_count_ = 1, .queue_capacity_ = 512, .blocking_pool_ = nullptr});
        const auto worker = loops.worker(0);
        EXPECT_EQ(&ruvia::asio_context(worker), &ruvia::asio_executor(worker).context());
        constexpr std::size_t total = 300;
        std::atomic<std::size_t> completed{0}, at_interleave{0};
        std::atomic_bool fifo{true};
        std::promise<void> done;
        for (std::size_t i = 0; i < total; ++i) {
            ASSERT_EQ(worker.post([i, &completed, &fifo, &done] {
                const auto prev = completed.fetch_add(1, std::memory_order_acq_rel);
                if (prev != i) {
                    fifo.store(false);
                }
                if (prev + 1 == total) {
                    done.set_value();
                }
            }),
                ruvia::post_status::accepted);
        }
        asio::post(ruvia::asio_context(worker), [&] {
            at_interleave.store(completed.load(std::memory_order_acquire));
        });
        loops.start();
        ASSERT_EQ(done.get_future().wait_for(std::chrono::seconds(10)), std::future_status::ready);
        loops.join();
        EXPECT_TRUE(fifo.load() && at_interleave.load() > 0U && at_interleave.load() < total);
        EXPECT_THROW((void)ruvia::asio_context(worker), std::logic_error);
    }
}

TEST(Ruvia, nested_completion_failure_retires_unstarted_batch_tail) {
    std::exception_ptr failure;
    ruvia::test::handoff_worker owner({.blocking_pool_ = nullptr, .failure_ = [&failure](std::exception_ptr error) noexcept {
        failure = std::move(error);
    }});
    bool ran = false;
    auto payload = std::make_shared<int>(1);
    const std::weak_ptr lifetime = payload;
    ASSERT_TRUE(owner.worker_.post([&owner, &failure] {
        owner.io_.poll();
        EXPECT_NE(failure, nullptr);
    }).accepted());
    ASSERT_TRUE(owner.worker_.post([&ran, held = std::move(payload)] {
        (void)held;
        ran = true;
    }).accepted());
    ASSERT_TRUE(owner.worker_.defer_completion([] {
        throw std::range_error("nested completion failed");
    }));
    owner.attachment_.run();
    ASSERT_NE(failure, nullptr);
    EXPECT_THROW(std::rethrow_exception(failure), std::range_error);
    EXPECT_FALSE(ran);
    EXPECT_TRUE(lifetime.expired());
}

TEST(Ruvia, worker_completion_lane_resume_and_failure_drain) {
    using namespace ruvia::test::worker_queue_tests;

    // 1. Completion lane interleaves batches, bypasses full queue, and drains post-stop completions.
    {
        ruvia::test::handoff_worker inter(2);
        std::vector<std::string_view> log;
        ASSERT_TRUE(inter.worker_.post([&] {
            log.push_back("first");
            EXPECT_TRUE(inter.worker_.post([&] {
                log.push_back("reentrant");
                EXPECT_TRUE(inter.worker_.post([&] {
                    log.push_back("drained");
                    EXPECT_TRUE(inter.worker_.defer_completion([&] {
                        log.push_back("post-stop-comp");
                    }));
                }).accepted());
                EXPECT_TRUE(inter.worker_.defer_completion([&] {
                    log.push_back("stop");
                    inter.attachment_.request_stop();
                }));
            }).accepted());
            EXPECT_TRUE(inter.worker_.post([&] {
                log.push_back("reentrant2");
            }).accepted());
            EXPECT_EQ(inter.worker_.post([] {}), ruvia::post_status::queue_full);
            EXPECT_TRUE(inter.worker_.defer_completion([&] {
                log.push_back("comp-full");
            }));
        }).accepted());
        ASSERT_TRUE(inter.worker_.post([&] {
            log.push_back("sibling");
        }).accepted());
        inter.poll_as_runner();
        EXPECT_FALSE(inter.worker_.valid());
        EXPECT_EQ(log, (std::vector<std::string_view>{"first", "sibling", "comp-full", "reentrant", "reentrant2", "stop", "drained", "post-stop-comp"}));
    }

    // 2. Queued resume progresses while completions re-enqueue; retirement drains all completions/resumes (before & after seal).
    {
        ruvia::test::handoff_worker owner;
        bool resumed = false;
        const auto res = record_resume(resumed, owner.worker_);
        struct repeating final : ruvia::worker_completion_node {
            const ruvia::worker_ref& w_;
            const bool& res_;
            unsigned calls_{0};
        } comp{{}, owner.worker_, resumed};
        comp.run_ = [](ruvia::worker_completion_node* n) noexcept {
            auto& r = *static_cast<repeating*>(n);
            if (++r.calls_ < 1024 && !r.res_) {
                EXPECT_TRUE(r.w_.enqueue_completion(r));
            }
        };
        asio::post(owner.io_, [&] {
            EXPECT_TRUE(owner.worker_.enqueue_completion(comp));
            owner.worker_.defer_resume(res.handle_);
            owner.attachment_.request_stop();
        });
        owner.attachment_.run();
        EXPECT_TRUE(resumed && comp.calls_ < 1024U);

        for (const bool after_seal : {false, true}) {
            ruvia::test::handoff_worker ret;
            struct node_t final : ruvia::worker_completion_node {
                unsigned calls_{0};
            };
            std::array<node_t, 64> nodes{};
            bool got_resume = false;
            const auto r = record_resume(got_resume, ret.worker_);
            ret.attachment_.request_stop();
            if (after_seal) {
                const ruvia::worker_runner_guard g(ret.attachment_);
                ASSERT_EQ(ret.io_.poll_one(), 1U);
            }
            for (auto& n : nodes) {
                n.run_ = [](ruvia::worker_completion_node* raw) noexcept {
                    ++static_cast<node_t*>(raw)->calls_;
                };
                ASSERT_TRUE(ret.worker_.enqueue_completion(n));
            }
            ret.worker_.defer_resume(r.handle_);
            ret.attachment_.run();
            EXPECT_TRUE(got_resume && std::ranges::all_of(nodes, [](const node_t& n) {
                return n.calls_ == 1;
            }));
            EXPECT_FALSE(ret.worker_.enqueue_completion(nodes.front()));
        }
    }

    // 3. Failing resume & completion node route errors without terminating and preserve trailing wakes;
    //    queue & completion failures retire remaining accepted work.
    {
        for (const int mode : {0, 1, 2}) {
            std::exception_ptr err;
            ruvia::test::handoff_worker owner({.blocking_pool_ = nullptr, .failure_ = [&](std::exception_ptr e) noexcept {
                err = std::move(e);
            }});
            bool first = false, second = false;
            struct node_t final : ruvia::worker_completion_node {
                bool* ran_;
                bool fail_;
                static void run(ruvia::worker_completion_node* r) {
                    auto& n = *static_cast<node_t*>(r);
                    *n.ran_ = true;
                    if (n.fail_) {
                        throw std::range_error("node threw");
                    }
                }
            } n1{{nullptr, &node_t::run}, &first, true}, n2{{nullptr, &node_t::run}, &second, false};
            const auto failing = record_resume(first, owner.worker_, true);
            const auto following = record_resume(second, owner.worker_);
            if (mode == 2) {
                ASSERT_TRUE(owner.worker_.enqueue_completion(n1) && owner.worker_.enqueue_completion(n2));
            } else {
                auto pub = [&] {
                    owner.worker_.defer_resume(failing.handle_);
                    owner.worker_.defer_resume(following.handle_);
                };
                if (mode == 1) {
                    asio::post(owner.io_, pub);
                } else {
                    pub();
                }
            }
            owner.attachment_.run();
            EXPECT_TRUE(first && second);
            EXPECT_THROW(std::rethrow_exception(err), std::range_error);
        }

        for (const bool fail_comp : {false, true}) {
            std::exception_ptr reported;
            unsigned reports = 0;
            ruvia::test::handoff_worker fw({.queue_capacity_ = 3, .blocking_pool_ = nullptr, .failure_ = [&](std::exception_ptr e) noexcept {
                reported = std::move(e);
                ++reports;
            }});
            auto owned = std::make_shared<int>(1);
            const std::weak_ptr weak = owned;
            bool skipped = false, unrelated = false;
            struct retry_on_exit final {
                ruvia::worker_ref worker_;
                ruvia::post_status& result_;
                ~retry_on_exit() {
                    result_ = worker_.post([] {}).status();
                }
            };
            auto retry_status = ruvia::post_status::accepted;
            ASSERT_TRUE(fw.worker_.post([&, retry = std::make_unique<retry_on_exit>(fw.worker_, retry_status)]() mutable {
                if (fail_comp) {
                    EXPECT_TRUE(fw.worker_.post([&, o = std::move(owned)] {
                        (void)o;
                        skipped = true;
                    }).accepted());
                    EXPECT_TRUE(fw.worker_.defer_completion([retry = std::move(retry)] {
                        (void)retry;
                        throw std::range_error("comp failed");
                    }));
                } else {
                    throw std::range_error("queue failed");
                }
            }).accepted());
            if (!fail_comp) {
                ASSERT_TRUE(fw.worker_.post([&, o = std::move(owned)] {
                    (void)o;
                    skipped = true;
                }).accepted());
            }
            asio::post(fw.io_, [&] {
                unrelated = true;
            });
            fw.attachment_.run();
            EXPECT_EQ(retry_status, ruvia::post_status::stopping);
            EXPECT_TRUE(!skipped && unrelated && weak.expired() && reports == 1U);
            EXPECT_THROW(std::rethrow_exception(reported), std::range_error);
        }
    }

    // 4. defer_resume order (DEFAULT & UNSAFE_IO) and draining local completions without runner guard.
    {
        struct deferred_resume final {
            const ruvia::worker_ref& w_;
            std::vector<int>* order_;
            int step_;
            bool foreign_;
            [[nodiscard]] bool await_ready() const noexcept {
                return false;
            }
            void await_suspend(std::coroutine_handle<> c) const {
                if (foreign_) {
                    std::jthread([this, c] {
                        w_.defer_resume(c);
                    }).join();
                } else {
                    w_.defer_resume(c);
                }
                if (order_ != nullptr) {
                    order_->push_back(-step_);
                }
            }
            void await_resume() const noexcept {}
        };
        auto resume_twice = [](const ruvia::worker_ref& w, std::vector<int>& ord, int base, bool& ok) -> ruvia::task<void> {
            ord.push_back(base);
            co_await deferred_resume{w, &ord, base, false};
            ok = ok && w.is_current();
            ord.push_back(base + 1);
            co_await deferred_resume{w, &ord, base + 2, true};
            ok = ok && w.is_current();
            ord.push_back(base + 3);
        };
        for (const int hint : {ASIO_CONCURRENCY_HINT_DEFAULT, ASIO_CONCURRENCY_HINT_UNSAFE_IO}) {
            asio::io_context io(hint);
            ruvia::worker_attachment att(io, {.queue_capacity_ = 1, .blocking_pool_ = nullptr});
            const auto worker = att.worker();
            std::vector<int> ord;
            bool on_worker = true;
            ruvia::test::run_worker_tasks(att, resume_twice(worker, ord, 10, on_worker), resume_twice(worker, ord, 20, on_worker));
            EXPECT_TRUE(on_worker);
            EXPECT_TRUE(std::ranges::find(ord, -10) < std::ranges::find(ord, 11));
            EXPECT_TRUE(std::ranges::find(ord, -12) < std::ranges::find(ord, 13));
            EXPECT_TRUE(std::ranges::find(ord, 11) < std::ranges::find(ord, 21));
        }

        ruvia::test::handoff_worker owner(16);
        struct local_node final : ruvia::worker_completion_node {
            bool ran_{false};
            local_node() noexcept :
                worker_completion_node{nullptr, [](worker_completion_node* r) noexcept {
                                           static_cast<local_node*>(r)->ran_ = true;
                                       }} {}
        } n1;
        int resumed_cnt = 0;
        auto r1 = owner.worker_.submit([](const ruvia::worker_ref& w, int& cnt) -> ruvia::task<void> {
            co_await deferred_resume{w, nullptr, 0, false};
            ++cnt;
        }(owner.worker_, resumed_cnt))
                      .take_value();
        asio::post(owner.io_, [&] {
            ASSERT_TRUE(owner.worker_.enqueue_completion(n1));
        });
        {
            const ruvia::worker_runner_guard g(owner.attachment_);
            ASSERT_EQ(owner.io_.run_one(), 1U);
            ASSERT_EQ(owner.io_.run_one(), 1U);
        }
        EXPECT_FALSE(n1.ran_ || r1.ready());
        asio::post(owner.io_, [&] {
            asio::post(owner.io_, [&] {
                owner.io_.stop();
            });
        });
        owner.io_.run();
        owner.io_.restart();
        EXPECT_TRUE(n1.ran_ && r1.ready() && resumed_cnt == 1);
        std::move(r1).take_value();
        owner.stop_and_run();
    }
}

TEST(Ruvia, worker_cancellation_registration_contracts) {
    using registration = ruvia::worker_cancellation_registration;
    static_assert(!std::is_copy_constructible_v<registration> && !std::is_move_constructible_v<registration>);

    ruvia::test::handoff_worker owner;
    ruvia::stop_source old_stop, new_stop, precancel;
    precancel.request_stop();
    unsigned old_calls = 0, new_calls = 0;
    const auto old_callback = [&old_calls]() noexcept {
        ++old_calls;
    };
    const auto new_callback = [&new_calls]() noexcept {
        ++new_calls;
    };
    std::optional<registration> current;
    EXPECT_THROW(current.emplace(owner.worker_, old_stop.token(), old_callback), std::logic_error);
    {
        const ruvia::worker_runner_guard runner(owner.attachment_);
        auto& active = current.emplace();
        EXPECT_THROW(active.arm(owner.worker_, {}, nullptr), std::invalid_argument);
        active.arm(owner.worker_, precancel.token(), old_callback);
        EXPECT_EQ(old_calls, 1U);
        EXPECT_THROW(active.arm(owner.worker_, old_stop.token(), new_callback), std::logic_error);
        active.reset();
        active.arm(owner.worker_, old_stop.token(), old_callback);
    }

    // Reuse exactly the same address while a foreign stop is in the queue.
    old_stop.request_stop();
    {
        const ruvia::worker_runner_guard runner(owner.attachment_);
        current.emplace(owner.worker_, new_stop.token(), new_callback);
        owner.io_.poll();
        EXPECT_EQ(old_calls, 1U);
        EXPECT_EQ(new_calls, 0U);
        new_stop.request_stop();
        EXPECT_EQ(new_calls, 1U);
        current.reset();
    }
    owner.stop_and_run();
}

TEST(Ruvia, worker_cancellation_reentrant_reset_rearm_and_batch_retirement) {
    using registration = ruvia::worker_cancellation_registration;
    ruvia::test::handoff_worker owner;
    ruvia::stop_source first, peer, batch, replacement;
    std::optional<registration> current, victim;
    std::array<registration, 513> waiting;
    unsigned delivered = 0, revoked = 0, replaced = 0;
    const auto count = [&delivered, &owner]() noexcept {
        EXPECT_TRUE(owner.worker_.is_current());
        ++delivered;
    };
    const auto unexpected = [&revoked]() noexcept {
        ++revoked;
    };
    const auto retire = [&current, &replaced]() noexcept {
        ++replaced;
        current.reset();
    };
    const auto rearm = [&current, &victim, &owner, &replacement, &retire]() noexcept {
        victim.reset();
        current->reset();
        current->arm(owner.worker_, replacement.token(), retire);
    };
    {
        const ruvia::worker_runner_guard runner(owner.attachment_);
        current.emplace(owner.worker_, first.token(), rearm);
        victim.emplace(owner.worker_, peer.token(), unexpected);
        for (auto& item : waiting) {
            item.arm(owner.worker_, batch.token(), count);
        }
    }
    first.request_stop();
    peer.request_stop();
    batch.request_stop();
    EXPECT_EQ(delivered, 0U);
    owner.poll_as_runner();
    EXPECT_FALSE(victim.has_value());
    EXPECT_EQ(revoked, 0U);
    EXPECT_EQ(delivered, waiting.size());
    {
        const ruvia::worker_runner_guard runner(owner.attachment_);
        replacement.request_stop();
        EXPECT_FALSE(current.has_value());
        EXPECT_EQ(replaced, 1U);
        for (auto& item : waiting) {
            item.reset();
        }
    }
    owner.stop_and_run();
}

TEST(Ruvia, worker_cancellation_racing_reset_cannot_reach_the_next_operation) {
    ruvia::test::handoff_worker owner;
    std::array<ruvia::stop_source, 64> sources;
    ruvia::stop_source last;
    unsigned calls = 0;
    const auto callback = [&calls]() noexcept {
        ++calls;
    };
    std::barrier phase(2);
    std::jthread requester([&phase, &sources] {
        for (auto& source : sources) {
            phase.arrive_and_wait();
            source.request_stop();
        }
    });
    {
        const ruvia::worker_runner_guard runner(owner.attachment_);
        ruvia::worker_cancellation_registration current;
        for (auto& source : sources) {
            current.arm(owner.worker_, source.token(), callback);
            phase.arrive_and_wait();
            current.reset();
        }
        current.arm(owner.worker_, last.token(), callback);
        requester.join();
        owner.io_.poll();
        EXPECT_EQ(calls, 0U);
        last.request_stop();
        EXPECT_EQ(calls, 1U);
    }
    owner.stop_and_run();
}

TEST(Ruvia, move_only_function_and_function_ref_contracts) {
    using namespace ruvia::test::worker_queue_tests;
    using plain_ref = ruvia::function_ref<void()>;
    using noexcept_ref = ruvia::function_ref<void() noexcept>;
    using const_ref = ruvia::function_ref<void() const>;
    using const_noexcept_ref = ruvia::function_ref<void() const noexcept>;
    static_assert(std::is_constructible_v<plain_ref, noexcept_ref&> && std::is_constructible_v<plain_ref, const noexcept_ref&> && std::is_constructible_v<plain_ref, noexcept_ref&&> && std::is_convertible_v<noexcept_ref, plain_ref>);
    static_assert(std::is_constructible_v<plain_ref, const_ref&> && std::is_constructible_v<plain_ref, const_noexcept_ref&> && std::is_constructible_v<const_ref, const_noexcept_ref&> && std::is_constructible_v<noexcept_ref, const_noexcept_ref&>);
    static_assert(!std::is_constructible_v<noexcept_ref, plain_ref&> && !std::is_constructible_v<const_ref, plain_ref&> && !std::is_constructible_v<const_noexcept_ref, plain_ref&> && !std::is_constructible_v<const_ref, noexcept_ref&> && !std::is_constructible_v<noexcept_ref, const_ref&> && !std::is_constructible_v<plain_ref, ruvia::function_ref<int()>&>);
    static_assert(!ruvia::compatible_function_signature<int, void()> && !ruvia::mutable_function_ref_owner_signature<void() &, int> && !ruvia::const_function_ref_owner_signature<void() const&, int>);
    static_assert(!ruvia::function_ref_function_target<int, decltype(double_value)> && !ruvia::function_ref_callable_target<int, decltype([](int v) {
        return v;
    })> &&
        !ruvia::function_ref_nontype_target<int(int) volatile, &double_value>);
    static_assert(!std::is_constructible_v<ruvia::function_ref<int(const member_probe&)>, decltype(&member_probe::read)> && !std::is_constructible_v<ruvia::function_ref<int(const member_probe&)>, decltype(&member_probe::field_)>);
    static_assert(!supports_from_function<ruvia::function_ref<int(const member_probe&)>, &member_probe::read> && !supports_from_function<ruvia::function_ref<const int&(int)>, &double_value> && supports_from_function<ruvia::function_ref<const int&(int&) noexcept>, &identity_ref>);
    using read_ref = ruvia::function_ref<int() const noexcept>;
    using add_ref = ruvia::function_ref<int&(int) noexcept>;
    static_assert(!supports_from_member<read_ref, &member_probe::read, member_probe>);
    static_assert(!supports_from_member<read_ref, &member_probe::read, const member_probe>);
    static_assert(!supports_from_member<read_ref, static_cast<decltype(&member_probe::read)>(nullptr), member_probe&>);
    static_assert(!supports_from_member<add_ref, &member_probe::add, const member_probe&>);
    static_assert(!supports_from_member<ruvia::function_ref<int&(int) const>, &member_probe::add, member_probe&>);
    static_assert(!supports_from_member<ruvia::function_ref<const int&()>, &member_probe::read, member_probe&>);
    static_assert(!supports_from_member<ruvia::function_ref<void(int) noexcept>, &member_probe::checked_add, member_probe&>);
    member_probe member{7};
    const auto read = read_ref::from_member<&member_probe::read>(std::as_const(member));
    const auto add = add_ref::from_member<&member_probe::add>(member);
    EXPECT_EQ(&add(2), &member.field_);
    EXPECT_EQ(read(), 9);
    static_assert(!std::is_constructible_v<ruvia::function_ref<int()>, decltype([] {
        return 1;
    })> &&
        !std::is_constructible_v<ruvia::function_ref<int()>, ruvia::move_only_function<int()>&&>);
    static_assert(!std::is_constructible_v<ruvia::move_only_function<int() noexcept>, decltype([] {
        return 0;
    })> &&
        std::is_nothrow_invocable_r_v<int, ruvia::move_only_function<int() noexcept>&> && !std::is_invocable_v<const ruvia::move_only_function<int() noexcept>&> && std::is_nothrow_invocable_r_v<int, const ruvia::move_only_function<int() const noexcept>&>);
    static_assert(!std::is_constructible_v<ruvia::move_only_function<void()>, const ruvia::move_only_function<void() const>&> && std::is_nothrow_constructible_v<ruvia::move_only_function<int()>, ruvia::move_only_function<int() noexcept>&&>);

    auto consume = [](move_counted item) noexcept {
        return item.value_ * 10 + item.moves_;
    };
    const ruvia::function_ref<int(move_counted) noexcept> view(consume);
    EXPECT_EQ(view(move_counted(4)), 41);
    struct qualified_target final {
        int value_;
        int operator()() const volatile noexcept {
            return value_;
        }
    };
    volatile qualified_target target{42};
    const read_ref qualified_view(target);
    target.value_ = 17;
    EXPECT_EQ(qualified_view(), 17);
    static_assert(!supports_from_function<ruvia::function_ref<int(int)>, static_cast<decltype(&double_value)>(nullptr)>);
    struct mutable_target final {
        int calls_{0};
        void operator()() {
            ++calls_;
        }
    };
    static_assert(!supports_from_function<plain_ref, mutable_target{}>);
    constexpr auto fn_view = ruvia::function_ref<int(int) noexcept>::from_function<&double_value>();
    constexpr ruvia::function_ref<int(int)> relaxed_fn = fn_view;
    static_assert(static_cast<bool>(relaxed_fn));
    EXPECT_EQ(relaxed_fn(9), 18);
    int val = 42;
    EXPECT_EQ(&ruvia::function_ref<const int&(int&) noexcept>::from_function<&identity_ref>()(val), &val);
    const auto norm = ruvia::function_ref<void()>::from_raw(&val, nullptr);
    EXPECT_TRUE(norm == nullptr && norm.raw_target() == nullptr);

    std::function<ruvia::move_only_function<void()>()> factory;
    const ruvia::function_ref<ruvia::move_only_function<void()>()> empty_factory(factory);
    EXPECT_THROW((void)ruvia::worker_ref{}.post_factory(empty_factory), std::invalid_argument);
    void (*callback)() = nullptr;
    auto borrowed = std::ref(callback);
    const plain_ref empty_callback(borrowed);
    EXPECT_EQ(empty_callback, plain_ref{});
    EXPECT_THROW((void)ruvia::worker_ref{}.post(empty_callback), std::invalid_argument);

    struct heap_target final {
        std::array<int, 16> bias_;
        int operator()(move_counted i) noexcept {
            return (i.value_ + bias_[0]++) * 10 + i.moves_;
        }
        int operator()(move_counted i) const noexcept {
            return (i.value_ - bias_[0]) * 10 + i.moves_;
        }
    };
    static_assert(!ruvia::move_only_function_fits_inline<heap_target>);
    ruvia::move_only_function<int(move_counted) const noexcept> const_owner(heap_target{{3}});
    const ruvia::function_ref<int(move_counted) const noexcept> const_view(std::as_const(const_owner));
    const ruvia::function_ref<int(move_counted)> relaxed_view(const_view);
    EXPECT_EQ(relaxed_view(move_counted(4)), 11);
    const_owner = heap_target{{2}};
    EXPECT_EQ(relaxed_view(move_counted(4)), 21);

    ruvia::move_only_function<void() const noexcept> empty_cn{};
    EXPECT_EQ(ruvia::move_only_function<void()>(std::move(empty_cn)), nullptr);
    EXPECT_EQ(ruvia::move_only_function<void()>(ruvia::function_ref<void() noexcept>{}), nullptr);
    int destroyed = 0;
    ruvia::move_only_function<void()>([&destroyed]() {
        return ruvia::test::destroyed_probe(destroyed);
    })();
    EXPECT_EQ(destroyed, 1);

    struct heap_addr final {
        std::array<std::uint64_t, 16> pad_{};
        [[nodiscard]] const void* operator()() const noexcept {
            return this;
        }
    };
    ruvia::move_only_function<const void*() noexcept> strict_heap(heap_addr{});
    const void* const addr = strict_heap();
    ruvia::move_only_function<const void*()> widened_heap(std::move(strict_heap));
    EXPECT_TRUE(!strict_heap && widened_heap() == addr);
}

TEST(Ruvia, move_only_function_reentrant_assignment_and_destruction) {
    using cb_t = ruvia::move_only_function<int()>;
    struct dtor_action final {
        ruvia::move_only_function<void()> on_dtor_;
        dtor_action(std::in_place_t, ruvia::move_only_function<void()> f) noexcept :
            on_dtor_(std::move(f)) {}
        dtor_action(dtor_action&& o) noexcept :
            on_dtor_(std::move(o.on_dtor_)) {}
        ~dtor_action() {
            if (on_dtor_) {
                on_dtor_();
            }
        }
        int operator()() const noexcept {
            return 1;
        }
    };
    for (const bool heap : {false, true}) {
        SCOPED_TRACE(heap);
        auto wrap = [heap](auto fn) -> cb_t {
            if (heap) {
                return cb_t([f = std::move(fn), pad = std::array<char, 64>{}]() mutable {
                    (void)pad;
                    return f();
                });
            }
            return cb_t(std::move(fn));
        };
        // 1. Source owned by old target survives replacement.
        int destroyed = 0;
        auto nested = std::make_unique<cb_t>([p = ruvia::test::destroyed_probe(destroyed)] {
            (void)p;
            return 42;
        });
        auto* raw_src = nested.get();
        cb_t dest = wrap([o = std::move(nested)] {
            (void)o;
            return 0;
        });
        dest = std::move(*raw_src);
        EXPECT_TRUE(destroyed == 0 && dest() == 42);
        dest = nullptr;
        EXPECT_EQ(destroyed, 1);

        // 2. Reentrant rebind during move/null assignment & owner self-destruction.
        int reentries = 0;
        cb_t slot;
        slot = wrap(dtor_action(std::in_place, [&] {
            ++reentries;
            EXPECT_TRUE(static_cast<bool>(slot));
            slot = [] {
                return 3;
            };
        }));
        slot = wrap([] {
            return 2;
        });
        EXPECT_TRUE(reentries == 1 && slot() == 3);
        slot = wrap(dtor_action(std::in_place, [&] {
            ++reentries;
            EXPECT_FALSE(static_cast<bool>(slot));
            slot = [] {
                return 4;
            };
        }));
        slot = nullptr;
        EXPECT_TRUE(reentries == 2 && slot() == 4);

        auto owner = std::make_unique<cb_t>();
        *owner = wrap(dtor_action(std::in_place, [&owner] {
            owner.reset();
        }));
        *owner = wrap([] {
            return 9;
        });
        EXPECT_EQ(owner, nullptr);
    }
}

TEST(RuviaDeathTest, function_ref_borrowed_owner_terminates_when_reset) {
    EXPECT_EXIT(
        {
            ruvia::test::exit_success_on_terminate();
            ruvia::move_only_function<void()> owner([] {});
            const ruvia::function_ref<void()> view(owner);
            owner = nullptr;
            view();
            std::_Exit(EXIT_FAILURE);
        },
        ::testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(Ruvia, asio_completion_rejects_empty_initiation_and_spends_attempt) {
    using handler = ruvia::move_only_function<void(std::error_code)>;
    void (*initiate)(handler) = nullptr;
    auto operation = ruvia::async_asio(initiate);
    EXPECT_THROW((void)operation.await_suspend(std::noop_coroutine()), std::invalid_argument);
    EXPECT_THROW((void)operation.await_suspend(std::noop_coroutine()), std::logic_error);
}

TEST(Ruvia, asio_completion_binds_worker_before_moving_initiation) {
    struct release_endpoint final {
        explicit release_endpoint(ruvia::worker_ref& endpoint) noexcept :
            endpoint_(endpoint) {}
        release_endpoint(release_endpoint&& other) noexcept :
            endpoint_(other.endpoint_) {
            endpoint_ = {};
        }
        ruvia::worker_ref& endpoint_;
    };

    ruvia::test::post_on_io_loop([](const ruvia::worker_ref& worker) {
        auto endpoint = worker;
        auto operation = ruvia::async_asio<int>(endpoint, [release = release_endpoint(endpoint)](auto handler) {
            static_cast<void>(release);
            handler(std::error_code{}, 42);
        });
        EXPECT_FALSE(endpoint.valid());
        ASSERT_FALSE(operation.await_suspend(std::noop_coroutine()));
        const auto result = operation.await_resume();
        ASSERT_TRUE(result.ok());
        EXPECT_EQ(result.value(), 42);
    });
}

TEST(Ruvia, asio_completion_preserves_continuation_when_result_reuses_handler_slot) {
    struct result final {
        explicit result(ruvia::function_ref<void()> replace) {
            replace();
        }
    };

    ruvia::test::post_on_io_loop([](const ruvia::worker_ref& worker) {
        // Both operations use one driver slot. Constructing the first result
        // starts the next read before the first handler returns.
        std::shared_ptr<void> storage;
        ruvia::move_only_function<void(ruvia::function_ref<void()>)> complete;
        const auto initiate = [&storage, &complete](auto handler) {
            using slot = std::optional<decltype(handler)>;
            if (!storage) {
                auto pending = std::make_shared<slot>();
                storage = pending;
                complete = [pending](ruvia::function_ref<void()> replace) {
                    (**pending)(std::error_code{}, replace);
                };
            }
            std::static_pointer_cast<slot>(storage)->emplace(std::move(handler));
        };
        auto first = ruvia::async_asio<result>(initiate);
        auto second = ruvia::async_asio<result>(initiate);
        bool resumed = false;
        auto continuation = ruvia::test::worker_queue_tests::record_resume(resumed, worker);
        ASSERT_TRUE(first.await_suspend(continuation.handle_));
        auto replace = [&second] {
            EXPECT_TRUE(second.await_suspend(std::noop_coroutine()));
        };
        complete(replace);
        EXPECT_TRUE(resumed);
        EXPECT_TRUE(first.await_resume().ok());
        auto finish = [] {};
        complete(finish);
        EXPECT_TRUE(second.await_resume().ok());
    });
}

TEST(Ruvia, asio_completion_as_awaitable_and_abandonment_contracts) {
    using namespace ruvia::test::worker_queue_tests;
    // 1. as_awaitable reports throwing result moves inside coroutine.
    {
        struct move_fail final {
            int& rem_;
            explicit move_fail(int& r) noexcept :
                rem_(r) {}
            move_fail(move_fail&& o) :
                rem_(o.rem_) {
                if (rem_-- == 0) {
                    throw std::range_error("result move");
                }
            }
        };
        for (const int fail_at : {0, 1, 2, 3, 4, 100}) {
            int rem = fail_at;
            bool entered = false;
            asio::io_context io;
            asio::co_spawn(io, [](int& r, bool& done) -> asio::awaitable<void> {
                try {
                    const auto res = co_await ruvia::as_awaitable([](int& inner) -> ruvia::task<move_fail> {
                        co_return inner;
                    }(r));
                    EXPECT_EQ(&res.rem_, &r);
                } catch (const std::range_error&) {
                    EXPECT_EQ(r, -1);
                }
                done = true;
            }(rem, entered), [](std::exception_ptr e) {
                EXPECT_EQ(e, nullptr);
            });
            EXPECT_NO_THROW(io.run());
            EXPECT_TRUE(entered);
        }
    }

    // 2. Inline partial result, deferred move failure, and abandoned completions (inline, deferred, worker-bound).
    {
        const auto err = std::make_error_code(std::errc::operation_canceled);
        auto inline_op = ruvia::async_asio<int>([err](auto h) {
            h(err, 17);
        });
        ASSERT_FALSE(inline_op.await_suspend(std::noop_coroutine()));
        const auto r = inline_op.await_resume();
        EXPECT_TRUE(r.code() == err && r.value() == 17);

        struct transfer_err final {};
        struct throw_res final {
            throw_res() = default;
            throw_res(throw_res&&) {
                throw transfer_err{};
            }
        };
        decltype(auto) io = ruvia::test::new_test_io_context();
        auto def_op = ruvia::async_asio<throw_res>([&](auto h) {
            asio::post(io, [h = std::move(h)]() mutable {
                h(std::error_code{}, throw_res{});
            });
        });
        ASSERT_TRUE(def_op.await_suspend(std::noop_coroutine()));
        io.run();
        EXPECT_THROW((void)def_op.await_resume(), transfer_err);

        auto post_val = [](asio::io_context& target, auto h, int v) {
            asio::post(target, [h = std::move(h), v]() mutable {
                h(std::error_code{}, v);
            });
        };
        auto inline_ab = ruvia::async_asio<int>([&](auto h) {
            asio::io_context dropped;
            post_val(dropped, std::move(h), 99);
        });
        EXPECT_FALSE(inline_ab.await_suspend(std::noop_coroutine()));
        EXPECT_THROW((void)inline_ab.await_resume(), ruvia::asio_abandoned_completion);

        auto foreign = std::make_unique<asio::io_context>();
        auto def_ab = ruvia::async_asio<int>([&](auto h) {
            post_val(*foreign, std::move(h), 7);
        });
        ASSERT_TRUE(def_ab.await_suspend(std::noop_coroutine()));
        foreign.reset();
        EXPECT_THROW((void)def_ab.await_resume(), ruvia::asio_abandoned_completion);

        ruvia::test::run_on_io_loop([&](const ruvia::worker_ref& w) -> ruvia::task<void> {
            auto drop_io = std::make_unique<asio::io_context>();
            EXPECT_THROW((void)co_await ruvia::async_asio<int>(w, [&](auto h) {
                post_val(*drop_io, std::move(h), 7);
                drop_io.reset();
            }),
                ruvia::asio_abandoned_completion);
        });
    }

    // 3. Worker-bound async_asio & submit() preserve throwing-move results and worker affinity.
    {
        ruvia::worker_pool loops({.worker_count_ = 1, .queue_capacity_ = 16, .blocking_pool_ = nullptr});
        loops.start();
        const auto worker = loops.worker(0);
        EXPECT_EQ(worker.submit([]() -> ruvia::task<throwing_move_result> {
            co_return throwing_move_result(77);
        }())
                      .take_value()
                      .take_value()
                      .value_,
            77);
        std::jthread t;
        bool on_worker = false;
        auto root = worker.submit([](const ruvia::worker_ref& w, std::jthread& thr, bool& on_wrk) -> ruvia::task<throwing_move_result> {
            auto c = co_await ruvia::async_asio<throwing_move_result>(w, [&](auto h) {
                thr = std::jthread([h = std::move(h)]() mutable {
                    std::move(h)(std::error_code{}, throwing_move_result(91));
                });
            });
            on_wrk = ruvia::worker_ref::current().id() == w.id();
            co_return std::move(c).take_value();
        }(worker, t, on_worker))
                        .take_value();
        EXPECT_EQ(std::move(root).take_value().value_, 91);
        t.join();
        loops.join();
        EXPECT_TRUE(on_worker);
    }
}

TEST(RuviaDeathTest, asio_completion_terminates_on_in_flight_destroy_or_post_handoff_throw) {
    ASSERT_EXIT(
        {
            asio::io_context io;
            auto op = ruvia::async_asio([&io](auto h) {
                asio::post(io, [h = std::move(h)]() mutable {
                    h(std::error_code{});
                });
            });
            ASSERT_TRUE(op.await_suspend(std::noop_coroutine()));
            ruvia::test::exit_success_on_terminate();
        },
        ::testing::ExitedWithCode(EXIT_SUCCESS), "");

    ASSERT_EXIT(
        {
            asio::io_context io;
            ruvia::test::exit_success_on_terminate();
            try {
                auto op = ruvia::async_asio([&io](auto h) {
                    asio::post(io, [h = std::move(h)]() mutable {
                        h(std::error_code{});
                    });
                    throw std::runtime_error("thrown after handoff");
                });
                (void)op.await_suspend(std::noop_coroutine());
            } catch (const std::runtime_error&) {
            }
            std::_Exit(EXIT_FAILURE);
        },
        ::testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(Ruvia, operation_abort_guard_past_and_stopped_contracts) {
    EXPECT_FALSE(ruvia::worker_ref::current().valid());
    ruvia::test::handoff_worker owner;
    {
        const ruvia::worker_runner_guard r(owner.attachment_);
        EXPECT_EQ(ruvia::worker_ref::current().id(), owner.worker_.id());
        unsigned calls = 0;
        const auto interrupt = [&calls]() noexcept {
            ++calls;
        };
        try {
            (void)ruvia::operation_abort_guard(owner.worker_, {.timeout_ = ruvia::operation_timeout(std::chrono::steady_clock::now() - std::chrono::milliseconds(1))}, interrupt, "past");
            FAIL() << "expired operation admitted";
        } catch (const std::system_error& error) {
            EXPECT_EQ(error.code(), std::errc::timed_out);
        }
        owner.attachment_.request_stop();
        bool stopped_rejected = false;
        asio::post(owner.io_, [&] {
            try {
                (void)ruvia::operation_abort_guard(owner.worker_, {.timeout_ = ruvia::operation_timeout(std::chrono::steady_clock::now() + std::chrono::hours(1))}, interrupt, "stopped");
            } catch (const std::system_error& err) {
                stopped_rejected = err.code() == std::errc::operation_canceled;
            }
        });
        owner.io_.run();
        EXPECT_TRUE(stopped_rejected);
        EXPECT_EQ(calls, 0U);
    }
    EXPECT_FALSE(ruvia::worker_ref::current().valid());
}

TEST(Ruvia, when_any_reports_losing_failure_even_when_it_matches_the_winner) {
    using namespace ruvia::test::worker_queue_tests;
    {
        const std::lock_guard lock(captured_failures_mutex());
        captured_failures().clear();
    }
    const scoped_failure_sink guard(&record_unhandled_failure);
    ruvia::test::run_on_io_loop([](const ruvia::worker_ref& worker) -> ruvia::task<void> {
        const auto fail = [](ruvia::stop_token) -> ruvia::task<void> {
            throw std::runtime_error("independent failure");
            co_return;
        };
        EXPECT_THROW((void)co_await ruvia::when_any(worker, fail, fail), std::runtime_error);
    });
    const std::lock_guard lock(captured_failures_mutex());
    ASSERT_EQ(captured_failures().size(), 1U);
    EXPECT_EQ(captured_failures().front().detail_, "independent failure");
}

TEST(Ruvia, event_loop_distinct_and_retired_failures_are_diagnosed_once) {
    using namespace ruvia::test::worker_queue_tests;
    const scoped_failure_sink guard(&record_unhandled_failure);
    for (const bool grouped : {false, true}) {
        {
            const std::lock_guard lock(captured_failures_mutex());
            captured_failures().clear();
        }
        ruvia::worker_ref retained;
        {
            ruvia::worker_runtime runtime;
            retained = runtime.worker();
            const auto primary = std::make_exception_ptr(std::runtime_error("primary"));
            {
                ruvia::worker_group group;
                if (grouped) {
                    group.add(runtime);
                }
                retained.report_failure(primary);
                retained.report_failure(std::make_exception_ptr(std::runtime_error("primary")));
                retained.report_failure(std::make_exception_ptr(std::runtime_error("secondary")));
                if (grouped) {
                    EXPECT_EQ(group.join(), primary);
                } else {
                    runtime.join();
                }
            }
            retained.report_failure(std::make_exception_ptr(std::runtime_error("joined")));
            EXPECT_EQ(runtime.observe_failure(), primary);
        }
        retained.report_failure(std::make_exception_ptr(std::runtime_error("destroyed")));
        const std::lock_guard lock(captured_failures_mutex());
        const auto& reports = captured_failures();
        ASSERT_EQ(reports.size(), 3U);
        EXPECT_EQ(reports[0].context_, "additional worker failure");
        EXPECT_EQ(reports[0].detail_, "secondary");
        EXPECT_EQ(reports[1].context_, "worker failure after retirement");
        EXPECT_EQ(reports[1].detail_, "joined");
        EXPECT_EQ(reports[2].context_, "worker failure after retirement");
        EXPECT_EQ(reports[2].detail_, "destroyed");
    }
}

TEST(Ruvia, unhandled_failure_sink_worker_group_collapse_and_selection_hash) {
    using namespace ruvia::test::worker_queue_tests;
    using namespace std::string_view_literals;

    EXPECT_EQ(ruvia::worker_selection_hash(""sv), 0xcbf29ce484222325ULL);
    EXPECT_EQ(ruvia::worker_selection_hash("a"sv), 0xaf63dc4c8601ec8cULL);
    EXPECT_EQ(ruvia::worker_selection_hash("foobar"sv), 0x85944171f73967e8ULL);
    EXPECT_NE(ruvia::worker_selection_hash("a\0b"sv), ruvia::worker_selection_hash("a\0c"sv));

    const auto clear_records = [] {
        const std::lock_guard lock(captured_failures_mutex());
        captured_failures().clear();
    };
    clear_records();
    EXPECT_EQ(ruvia::get_unhandled_failure_sink(), nullptr);
    {
        const scoped_failure_sink guard(&record_unhandled_failure);
        EXPECT_EQ(ruvia::get_unhandled_failure_sink(), &record_unhandled_failure);
        ruvia::report_unhandled_failure("ctx-std", std::make_exception_ptr(std::runtime_error("boom")));
        ruvia::report_unhandled_failure("ctx-multi", std::make_exception_ptr(std::runtime_error("dup")), 3);
        ruvia::report_unhandled_failure("ctx-unknown", std::make_exception_ptr(42));
        ruvia::report_unhandled_failure("ctx-null", nullptr);
        ruvia::report_unhandled_failure("ctx-zero", std::make_exception_ptr(std::runtime_error("ignored")), 0);
        const std::system_error native(std::error_code(1, std::system_category()), "native");
        ruvia::report_unhandled_failure("ctx-native", std::make_exception_ptr(native));
        for (int i = 0; i < 25; ++i) {
            ruvia::report_unhandled_failure("ctx-burst", std::make_exception_ptr(std::runtime_error("burst")));
        }
        const std::lock_guard lock(captured_failures_mutex());
        ASSERT_EQ(captured_failures().size(), 29U);
        EXPECT_EQ(captured_failures()[0].detail_, "boom");
        EXPECT_EQ(captured_failures()[1].detail_, "dup (x3)");
        EXPECT_EQ(captured_failures()[2].detail_, "unknown exception");
        EXPECT_EQ(captured_failures()[3].detail_, ruvia::system_error_text(native));
    }
    EXPECT_EQ(ruvia::get_unhandled_failure_sink(), nullptr);

    clear_records();
    const scoped_failure_sink guard(&record_unhandled_failure);
    const std::string msg(256, 'x');
    const auto primary = std::make_exception_ptr(std::logic_error(msg));
    const auto unknown = std::make_exception_ptr(42);
    const std::system_error upstream(std::error_code(1, std::system_category()), "upstream");
    std::array<ruvia::worker_runtime, 7> workers;
    ruvia::worker_group group;
    for (auto& w : workers) {
        group.add(w);
    }
    ASSERT_TRUE(workers[0].fail(std::make_exception_ptr(std::logic_error(msg))));
    ASSERT_TRUE(workers[1].fail(std::make_exception_ptr(std::runtime_error(msg))));
    ASSERT_TRUE(workers[2].fail(unknown));
    ASSERT_TRUE(workers[3].fail(std::make_exception_ptr(upstream)));
    ASSERT_TRUE(workers[4].fail(std::make_exception_ptr(std::runtime_error(msg))));
    ASSERT_TRUE(workers[5].fail(unknown));
    ASSERT_TRUE(workers[6].fail(std::make_exception_ptr(upstream)));
    EXPECT_EQ(group.join(primary), primary);
    EXPECT_EQ(group.join(), primary);
    const std::lock_guard lock(captured_failures_mutex());
    const auto& reports = captured_failures();
    ASSERT_EQ(reports.size(), 3U);
    EXPECT_EQ(std::ranges::count(reports, msg + " (x2)", &captured_failure_record::detail_), 1);
    EXPECT_EQ(std::ranges::count(reports, "unknown exception (x2)", &captured_failure_record::detail_), 1);
    EXPECT_EQ(std::ranges::count(reports, ruvia::system_error_text(upstream) + " (x2)", &captured_failure_record::detail_), 1);
}
