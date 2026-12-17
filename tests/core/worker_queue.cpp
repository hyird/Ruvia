#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <future>
#include <limits>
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
#include <asio/steady_timer.hpp>
#include <gtest/gtest.h>

#include "ruvia/asio_bridge.h"
#include "ruvia/channel.h"
#include "ruvia/failure_report.h"
#include "ruvia/function_ref.h"
#include "ruvia/lane_lease.h"
#include "ruvia/move_only_function.h"
#include "ruvia/operation_abort.h"
#include "ruvia/slot_pool.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/worker_cancellation.h"
#include "ruvia/worker_pool.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_runtime.h"
#include "ruvia/worker_wait.h"
#include "worker_task_fixture.h"
TEST(Ruvia, worker_queue_yields_to_io_context_between_batches) {
    struct reposting_task final {
        const ruvia::worker_ref* worker_;
        ruvia::event_loop_attachment* attachment_;
        const bool* foreign_ran_;
        unsigned* runs_;
        void operator()() const {
            ++*runs_;
            if (!*foreign_ran_ && *runs_ < 1000) {
                static_cast<void>(worker_->post(*this));
            } else {
                attachment_->request_stop();
            }
        }
    };
    asio::io_context context;
    auto attachment = ruvia::event_loop_attachment(context, {.queue_capacity_ = 1});
    const auto loop_for_worker_value = attachment.loop();
    const auto worker_value = loop_for_worker_value.worker();
    bool foreign_ran{};
    unsigned runs{};
    EXPECT_TRUE(worker_value.post(reposting_task{&worker_value, &attachment, &foreign_ran, &runs}).accepted());
    asio::post(context, [&foreign_ran] {
        foreign_ran = true;
    });
    attachment.run();
    // The repost lands behind the plain handler queued after the first batch.
    EXPECT_TRUE(foreign_ran);
    EXPECT_EQ(runs, 2u);
}

TEST(Ruvia, worker_post_factory_cannot_lose_the_last_slot_to_its_own_move) {
    struct factory final {
        const ruvia::worker_ref& worker_;
        int& delivered_;

        factory(const ruvia::worker_ref& worker, int& delivered) noexcept :
            worker_(worker),
            delivered_(delivered) {}
        factory(const factory&) noexcept = default;
        factory(factory&& other) noexcept :
            factory(other) {
            (void)worker_.post([&value = delivered_] {
                value = 2;
            });
        }
        ruvia::move_only_function<void()> operator()() const {
            return [&value = delivered_] {
                value = 1;
            };
        }
    };

    asio::io_context context;
    auto attachment = ruvia::event_loop_attachment(context, {.queue_capacity_ = 1});
    const auto loop = attachment.loop();
    int delivered = 0;
    // Copy into the public parameter so any move occurs inside post_factory.
    const factory input(loop.worker(), delivered);
    EXPECT_EQ(loop.worker().post_factory(input), ruvia::post_status::accepted);
    attachment.request_stop();
    attachment.run();
    EXPECT_EQ(delivered, 1);
}

TEST(Ruvia, worker_queue_charges_factory_admission_and_reuses_it_for_retained_payload) {
    struct owned_payload final {
        int value_;
        unsigned& destructions_;

        ~owned_payload() {
            ++destructions_;
        }
    };

    unsigned destructions = 0;
    unsigned wraps = 0;
    bool first_ran = false;
    int received = 0;
    asio::io_context context;
    auto attachment = ruvia::event_loop_attachment(context, {.queue_capacity_ = 1});
    const auto loop = attachment.loop();
    const auto worker = loop.worker();
    std::unique_ptr<owned_payload> retained;
    const auto wrap = [&](std::unique_ptr<owned_payload>&& payload) -> ruvia::move_only_function<void()> {
        ++wraps;
        return [&received, payload = std::move(payload)] {
            ASSERT_NE(payload, nullptr);
            received = payload->value_;
        };
    };

    ASSERT_EQ(worker.post_factory([&]() -> ruvia::move_only_function<void()> {
        // The only slot is charged even though the first callable is not built yet.
        auto refused = worker.post_payload(std::make_unique<owned_payload>(17, destructions), wrap);
        EXPECT_EQ(refused.status(), ruvia::post_status::queue_full);
        if (refused.rejected() != nullptr) {
            retained = std::move(refused).take_rejected();
        }
        return [&first_ran] {
            first_ran = true;
        };
    }),
        ruvia::post_status::accepted);
    ASSERT_NE(retained, nullptr);
    EXPECT_EQ(wraps, 0u);
    EXPECT_FALSE(first_ran);
    {
        const ruvia::event_loop_runner_guard runner(attachment);
        context.poll();
    }
    EXPECT_TRUE(first_ran);
    EXPECT_EQ(destructions, 0u);

    context.restart();
    ASSERT_EQ(worker.post_payload(std::move(retained), wrap), ruvia::post_status::accepted);
    {
        const ruvia::event_loop_runner_guard runner(attachment);
        context.poll();
    }
    EXPECT_EQ(wraps, 1u);
    EXPECT_EQ(received, 17);
    EXPECT_EQ(destructions, 1u);
}

TEST(Ruvia, worker_completion_move_cannot_retire_the_context_before_delivery) {
    struct state final {
        asio::io_context& context_;
        ruvia::event_loop_attachment& attachment_;
        bool stopping_{false};
        int calls_{0};
    };
    struct completion final {
        state& state_;
        explicit completion(state& value) noexcept :
            state_(value) {}
        completion(const completion&) noexcept = default;
        completion(completion&& other) noexcept :
            state_(other.state_) {
            if (!std::exchange(state_.stopping_, true)) {
                state_.attachment_.request_stop();
                state_.context_.poll();
            }
        }
        void operator()() const noexcept {
            ++state_.calls_;
        }
    };

    asio::io_context context;
    auto attachment = ruvia::event_loop_attachment(context);
    const auto loop = attachment.loop();
    state current{context, attachment};
    const completion input(current);
    EXPECT_TRUE(loop.worker().defer_completion(input));
    EXPECT_TRUE(loop.valid());
    EXPECT_EQ(current.calls_, 0);
    attachment.request_stop();
    context.run();
    EXPECT_EQ(current.calls_, 1);
    EXPECT_FALSE(loop.valid());
}

TEST(Ruvia, worker_completion_lane_interleaves_reentrant_batches_and_drains_on_stop) {
    asio::io_context context;
    auto attachment = ruvia::event_loop_attachment(context, {.queue_capacity_ = 2});
    const auto loop = attachment.loop();
    const auto worker = loop.worker();
    std::vector<std::string_view> calls;
    const auto record = [&](std::string_view call) {
        EXPECT_TRUE(worker.is_current());
        calls.push_back(call);
    };
    const auto drain_on_stop = [&] {
        record("drained after stop");
        EXPECT_FALSE(worker.accepting());
        EXPECT_TRUE(worker.defer_completion([&] {
            record("completion after stop");
        }));
    };
    const auto request_stop = [&] {
        record("stop");
        attachment.request_stop();
        EXPECT_EQ(worker.post([] {}), ruvia::post_status::stopping);
    };
    const auto reentrant = [&] {
        record("reentrant");
        EXPECT_EQ(worker.post(drain_on_stop), ruvia::post_status::accepted);
        EXPECT_TRUE(worker.defer_completion(request_stop));
    };

    ASSERT_EQ(worker.post([&] {
        record("first");
        EXPECT_EQ(worker.post(reentrant), ruvia::post_status::accepted);
        EXPECT_EQ(worker.post([&] {
            record("reentrant sibling");
        }),
            ruvia::post_status::accepted);
        EXPECT_EQ(worker.post([] {}), ruvia::post_status::queue_full);
        EXPECT_TRUE(worker.defer_completion([&] {
            record("completion while full");
        }));
    }),
        ruvia::post_status::accepted);
    ASSERT_EQ(worker.post([&] {
        record("sibling");
    }),
        ruvia::post_status::accepted);

    // Poll to quiescence without waiting if the stop callback was lost.
    {
        const ruvia::event_loop_runner_guard runner(attachment);
        context.poll();
    }
    EXPECT_FALSE(worker.valid());
    const std::vector<std::string_view> expected{
        "first", "sibling", "completion while full", "reentrant", "reentrant sibling", "stop", "drained after stop", "completion after stop"
    };
    EXPECT_EQ(calls, expected);
}

namespace {

// An independently owned, initially suspended coroutine. A thrown resume
// tests the worker boundary rather than task<T>'s exception-catching promise.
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
    explicit queued_resume(std::coroutine_handle<promise_type> handle) noexcept :
        handle_(handle) {}
    queued_resume(const queued_resume&) = delete;
    queued_resume& operator=(const queued_resume&) = delete;
    std::coroutine_handle<promise_type> handle_;
    ~queued_resume() {
        handle_.destroy();
    }
};

queued_resume record_resume(bool& ran, const ruvia::worker_ref& worker, bool fail = false) {
    ran = worker.is_current();
    if (fail) {
        throw std::range_error("resume failed");
    }
    co_return;
}

}  // namespace

TEST(Ruvia, queued_resume_progresses_while_completions_reenqueue) {
    asio::io_context io;
    ruvia::event_loop_attachment attachment(io, {.blocking_pool_ = nullptr});
    const auto loop = attachment.loop();
    const auto worker = loop.worker();
    bool resumed = false;
    const auto resume = record_resume(resumed, worker);
    struct repeating_completion final : ruvia::worker_completion_node {
        const ruvia::worker_ref& worker_;
        const bool& resumed_;
        unsigned calls_{};
    } completion{{}, worker, resumed};
    completion.run_ = [](ruvia::worker_completion_node* node) noexcept {
        auto& work = *static_cast<repeating_completion*>(node);
        if (++work.calls_ < 1024 && !work.resumed_) {
            EXPECT_TRUE(work.worker_.enqueue_completion(work));
        }
    };
    asio::post(io, [&] {
        EXPECT_TRUE(worker.enqueue_completion(completion));
        worker.defer_resume(resume.handle_);
        attachment.request_stop();
    });
    attachment.run();
    EXPECT_TRUE(resumed);
    EXPECT_LT(completion.calls_, 1024U);
}

TEST(Ruvia, worker_retirement_runs_every_accepted_completion_and_resume) {
    struct completion final : ruvia::worker_completion_node {
        const ruvia::worker_ref* worker_{};
        unsigned calls_{};
    };
    for (const bool enqueue_after_seal : {false, true}) {
        SCOPED_TRACE(enqueue_after_seal);
        asio::io_context io;
        ruvia::event_loop_attachment attachment(io, {.blocking_pool_ = nullptr});
        const auto loop = attachment.loop();
        const auto worker = loop.worker();
        std::array<completion, 1024> nodes{};
        bool resumed = false;
        const auto resume = record_resume(resumed, worker);
        attachment.request_stop();
        if (enqueue_after_seal) {
            // The finalizer has been requested after an idle observation,
            // but the worker is still accepting completion-lane work.
            const ruvia::event_loop_runner_guard guard(attachment);
            ASSERT_EQ(io.poll_one(), 1U);
        }
        for (auto& node : nodes) {
            node.worker_ = &worker;
            node.run_ = [](ruvia::worker_completion_node* raw) noexcept {
                auto& item = *static_cast<completion*>(raw);
                EXPECT_TRUE(item.worker_->is_current());
                ++item.calls_;
            };
            ASSERT_TRUE(worker.enqueue_completion(node));
        }
        worker.defer_resume(resume.handle_);
        attachment.run();
        EXPECT_FALSE(worker.valid());
        EXPECT_TRUE(resumed);
        EXPECT_TRUE(std::all_of(nodes.begin(), nodes.end(), [](const completion& node) {
            return node.calls_ == 1;
        }));
        EXPECT_FALSE(worker.enqueue_completion(nodes.front()));
    }
}

TEST(Ruvia, worker_failing_resume_preserves_other_accepted_wakes) {
    for (const bool local : {false, true}) {
        SCOPED_TRACE(local);
        asio::io_context io;
        std::exception_ptr failure;
        ruvia::event_loop_attachment attachment(io, {.blocking_pool_ = nullptr, .failure_ = [&](std::exception_ptr error) noexcept {
            failure = std::move(error);
        }});
        const auto loop = attachment.loop();
        const auto worker = loop.worker();
        bool first = false;
        bool second = false;
        const auto failing = record_resume(first, worker, true);
        const auto following = record_resume(second, worker);
        const auto publish = [&] {
            worker.defer_resume(failing.handle_);
            worker.defer_resume(following.handle_);
        };
        if (local) {
            asio::post(io, publish);
        } else {
            publish();
        }
        attachment.run();
        EXPECT_TRUE(first);
        EXPECT_TRUE(second);
        ASSERT_NE(failure, nullptr);
        EXPECT_THROW(std::rethrow_exception(failure), std::range_error);
    }
}

TEST(Ruvia, worker_failing_completion_node_routes_failure_without_terminate) {
    asio::io_context io;
    std::exception_ptr failure;
    ruvia::event_loop_attachment attachment(io, {.blocking_pool_ = nullptr, .failure_ = [&](std::exception_ptr error) noexcept {
        failure = std::move(error);
    }});
    const auto loop = attachment.loop();
    const auto worker = loop.worker();
    struct throwing_node final : ruvia::worker_completion_node {
        bool* ran_{nullptr};
        static void run(ruvia::worker_completion_node* raw) {
            *static_cast<throwing_node*>(raw)->ran_ = true;
            throw std::range_error("completion node threw");
        }
    };
    struct trailing_node final : ruvia::worker_completion_node {
        bool* ran_{nullptr};
        static void run(ruvia::worker_completion_node* raw) noexcept {
            *static_cast<trailing_node*>(raw)->ran_ = true;
        }
    };
    bool first_ran = false;
    bool second_ran = false;
    throwing_node first{{nullptr, &throwing_node::run}, &first_ran};
    trailing_node second{{nullptr, &trailing_node::run}, &second_ran};
    ASSERT_TRUE(worker.enqueue_completion(first));
    ASSERT_TRUE(worker.enqueue_completion(second));
    attachment.run();
    EXPECT_TRUE(first_ran);
    EXPECT_TRUE(second_ran);
    ASSERT_NE(failure, nullptr);
    EXPECT_THROW(std::rethrow_exception(failure), std::range_error);
}

TEST(Ruvia, worker_completion_failure_retires_accepted_work_before_next_batch) {
    for (const bool run_with_attachment : {false, true}) {
        SCOPED_TRACE(run_with_attachment);
        asio::io_context context;
        std::exception_ptr reported;
        unsigned reports = 0;
        ruvia::event_loop_attachment_options options{
            .queue_capacity_ = 1,
            .blocking_pool_ = nullptr,
            .failure_ = [&](std::exception_ptr failure) noexcept {
            reported = std::move(failure);
            ++reports;
        },
        };
        auto attachment = ruvia::event_loop_attachment(context, std::move(options));
        const auto loop = attachment.loop();
        const auto worker = loop.worker();
        std::vector<std::string_view> calls;
        auto owned = std::make_shared<std::string_view>("pending");
        const std::weak_ptr<std::string_view> retained = owned;
        ASSERT_EQ(worker.post([&] {
            EXPECT_EQ(worker.post([&, owned = std::move(owned)] {
                calls.push_back(*owned);
            }),
                ruvia::post_status::accepted);
            EXPECT_TRUE(worker.defer_completion([&] {
                calls.push_back("completion");
                throw std::range_error("completion failed");
            }));
            asio::post(context, [&] {
                calls.push_back("unrelated Asio work");
            });
        }),
            ruvia::post_status::accepted);

        if (run_with_attachment) {
            // This turn requests stop after the first callback queues accepted
            // work, so run() can return even if the completion fails to stop it.
            asio::post(context, [&attachment] {
                attachment.request_stop();
            });
            attachment.run();
        } else {
            const ruvia::event_loop_runner_guard runner(attachment);
            context.poll();
        }
        EXPECT_EQ((std::vector<std::string_view>{"completion", "unrelated Asio work"}), calls);
        EXPECT_EQ(reports, 1u);
        EXPECT_NE(reported, nullptr);
        if (reported != nullptr) {
            EXPECT_THROW(std::rethrow_exception(reported), std::range_error);
        }
        EXPECT_TRUE(retained.expired());
        EXPECT_FALSE(worker.valid());
    }
}

TEST(Ruvia, worker_queue_failure_reaches_attached_loop_and_retires_remaining_work) {
    for (const bool run_with_attachment : {false, true}) {
        SCOPED_TRACE(run_with_attachment);
        asio::io_context context;
        unsigned reports = 0;
        std::exception_ptr reported;
        ruvia::event_loop_attachment_options options{
            .queue_capacity_ = 3,
            .blocking_pool_ = nullptr,
            .failure_ = [&](std::exception_ptr failure) noexcept {
            ++reports;
            reported = std::move(failure);
        },
        };
        auto attachment = ruvia::event_loop_attachment(context, std::move(options));
        const auto loop = attachment.loop();
        const auto worker = loop.worker();
        std::array<unsigned, 4> calls{};
        auto owned = std::make_shared<unsigned>(2);
        const std::weak_ptr<unsigned> retained = owned;
        const auto first = worker.post([&] {
            ++calls[0];
        });
        EXPECT_EQ(first, ruvia::post_status::accepted);
        const auto failing = worker.post([&, owned] {
            ++calls[1];
            const auto nested = worker.post([&, owned] {
                ++calls[*owned + 1];
            });
            EXPECT_EQ(nested, ruvia::post_status::accepted);
            throw std::range_error("application callback failed");
        });
        EXPECT_EQ(failing, ruvia::post_status::accepted);
        const auto pending = worker.post([&, owned = std::move(owned)] {
            ++calls[*owned];
        });
        EXPECT_EQ(pending, ruvia::post_status::accepted);

        bool unrelated_ran = false;
        asio::post(context, [&] {
            unrelated_ran = true;
        });
        if (run_with_attachment) {
            attachment.run();
        } else {
            const ruvia::event_loop_runner_guard runner(attachment);
            context.run();
        }

        EXPECT_EQ((std::array<unsigned, 4>{1, 1, 0, 0}), calls);
        EXPECT_TRUE(retained.expired());
        EXPECT_TRUE(unrelated_ran);
        EXPECT_FALSE(worker.valid());
        EXPECT_EQ(reports, 1u);
        ASSERT_NE(reported, nullptr);
        EXPECT_THROW(std::rethrow_exception(reported), std::range_error);
    }
}

TEST(Ruvia, worker_cancellation_registration_retires_before_slot_reuse) {
    struct owner final {
        std::uint64_t identity_{};
        unsigned accepted_{};
        unsigned stale_{};
        void cancel_operation_by_id(std::uint64_t id) noexcept {
            if (id == identity_) {
                ++accepted_;
            } else {
                ++stale_;
            }
        }
    } state;
    asio::io_context context;
    auto attachment = ruvia::event_loop_attachment(context, {.queue_capacity_ = 1});
    const auto loop_for_worker_value = attachment.loop();
    const auto worker_value = loop_for_worker_value.worker();
    auto target = ruvia::make_worker_cancellation_target(state, worker_value);
    using registration = ruvia::worker_cancellation_registration<ruvia::worker_cancellation_target<owner>>;
    using target_owner = std::shared_ptr<ruvia::worker_cancellation_target<owner>>;
    static_assert(std::is_constructible_v<registration, target_owner&, std::uint64_t&>);
    static_assert(std::is_constructible_v<registration, const target_owner&, std::uint64_t&>);
    static_assert(!std::is_constructible_v<registration, target_owner&&, std::uint64_t&>);
    static_assert(!std::is_constructible_v<registration, const target_owner&&, std::uint64_t&>);
    std::optional<registration> current;
    ruvia::stop_source old_stop;
    ruvia::stop_source new_stop;
    std::uint64_t old_id{};
    bool identity_cleared{};
    EXPECT_TRUE(worker_value
            .post([&] {
        current.emplace(target, state.identity_);
        old_id = current->id();
        current->arm(old_stop.token());
        // Foreign cancellation is queued behind this owner turn.
        std::jthread requester([&] {
            old_stop.request_stop();
        });
        requester.join();
        current.reset();
        identity_cleared = state.identity_ == 0;
        current.emplace(target, state.identity_);
        current->arm(new_stop.token());
    }).accepted());
    // Drain the ready handlers, including the queued foreign cancellation,
    // while the loop stays attached for the second turn.
    {
        const ruvia::event_loop_runner_guard runner(attachment);
        context.poll();
    }
    EXPECT_TRUE(identity_cleared);
    EXPECT_TRUE(state.identity_ != 0 && state.identity_ != old_id);
    EXPECT_EQ(state.accepted_, 0u);
    EXPECT_EQ(state.stale_, 1u);
    EXPECT_TRUE(worker_value
            .post([&] {
        new_stop.request_stop();
        current.reset();
        target->detach(state);
        attachment.request_stop();
    }).accepted());
    attachment.run();
    EXPECT_EQ(state.accepted_, 1u);
    EXPECT_EQ(state.identity_, std::uint64_t{0});
}

TEST(Ruvia, worker_cancellation_registration_handles_precancel_and_exception_unwind) {
    struct owner final {
        std::uint64_t identity_{};
        unsigned cancelled_{};
        void cancel_operation_by_id(std::uint64_t id) noexcept {
            if (id == identity_) {
                ++cancelled_;
            }
        }
    } state;
    asio::io_context context;
    auto attachment = ruvia::event_loop_attachment(context, {.queue_capacity_ = 1});
    const auto loop_for_worker_value = attachment.loop();
    const auto worker_value = loop_for_worker_value.worker();
    auto target = ruvia::make_worker_cancellation_target(state, worker_value);
    ruvia::stop_source source;
    source.request_stop();
    bool unwound = false;
    EXPECT_TRUE(worker_value
            .post([&] {
        try {
            ruvia::worker_cancellation_registration registration(target, state.identity_);
            registration.arm(source.token());
            throw std::runtime_error("operation failed");
        } catch (const std::runtime_error&) {
            unwound = state.identity_ == 0;
        }
        target->detach(state);
        attachment.request_stop();
    }).accepted());
    attachment.run();
    EXPECT_TRUE(unwound);
    EXPECT_EQ(state.cancelled_, 1u);
}

namespace worker_resume_test {

// Suspends and has the worker resume the coroutine, asked from the worker
// itself or from a foreign thread. The step is recorded negated once the
// request returned, which is before the resumption when it is never inline.
struct deferred_resume final {
    const ruvia::worker_ref& worker_;
    std::vector<int>& order_;
    int step_;
    bool foreign_{false};

    [[nodiscard]] bool await_ready() const noexcept {
        return false;
    }
    void await_suspend(std::coroutine_handle<> continuation) const {
        if (foreign_) {
            std::jthread([this, continuation] {
                worker_.defer_resume(continuation);
            }).join();
        } else {
            worker_.defer_resume(continuation);
        }
        order_.push_back(-step_);
    }
    void await_resume() const noexcept {}
};

ruvia::task<void> resume_twice(const ruvia::worker_ref& worker, std::vector<int>& order, int first, bool& on_worker) {
    order.push_back(first);
    co_await deferred_resume{worker, order, first};
    on_worker = on_worker && worker.is_current();
    order.push_back(first + 1);
    co_await deferred_resume{worker, order, first + 2, true};
    on_worker = on_worker && worker.is_current();
    order.push_back(first + 3);
}

[[nodiscard]] bool before(const std::vector<int>& order, int first, int second) {
    const auto left = std::ranges::find(order, first);
    const auto right = std::ranges::find(order, second);
    return left != order.end() && right != order.end() && left < right;
}

}  // namespace worker_resume_test

// A deferred resumption runs on the worker in a later turn, never inside the
// request, whether it was asked on the worker or from another thread, and
// requests from the worker's own thread resume in request order -- under the
// default event loop and the single-owner one production workers use.
TEST(Ruvia, worker_ref_defers_resumption_to_its_worker) {
    using worker_resume_test::before;
    for (const int hint : {ASIO_CONCURRENCY_HINT_DEFAULT, ASIO_CONCURRENCY_HINT_UNSAFE_IO}) {
        asio::io_context context(hint);
        auto attachment = ruvia::event_loop_attachment(context, {.queue_capacity_ = 1});
        const auto loop_for_worker_value = attachment.loop();
        const auto worker_value = loop_for_worker_value.worker();
        std::vector<int> order;
        bool on_worker = true;
        ruvia::test::run_worker_tasks(attachment, worker_resume_test::resume_twice(worker_value, order, 10, on_worker), worker_resume_test::resume_twice(worker_value, order, 20, on_worker));
        EXPECT_TRUE(on_worker);
        EXPECT_EQ(order.size(), std::size_t{10});
        for (const int first : {10, 20}) {
            EXPECT_TRUE(before(order, -first, first + 1));
            EXPECT_TRUE(before(order, -(first + 2), first + 3));
        }
        EXPECT_TRUE(before(order, 11, 21));
    }
}

namespace {

struct counted_payload final {
    std::unique_ptr<int> value_{};
    int* destroyed_{nullptr};

    counted_payload(int value, int& destroyed) :
        value_(std::make_unique<int>(value)),
        destroyed_(&destroyed) {}
    counted_payload(const counted_payload&) = delete;
    counted_payload& operator=(const counted_payload&) = delete;
    counted_payload(counted_payload&& other) noexcept = default;
    counted_payload& operator=(counted_payload&& other) noexcept = default;
    ~counted_payload() {
        if (value_) {
            value_.reset();
            ++*destroyed_;
        }
    }

    int operator*() const noexcept {
        return *value_;
    }
};

using callback = ruvia::move_only_function<int()>;

struct reentry_state final {
    callback* destination_{nullptr};
    callback replacement_;
    int expected_current_{0};
    int reentries_{0};
};

struct replacing_target final {
    reentry_state* state_;
    counted_payload value_;

    replacing_target(reentry_state* state, int value, int& destroyed) :
        state_(state),
        value_(value, destroyed) {}

    replacing_target(replacing_target&& other) noexcept :
        state_(std::exchange(other.state_, nullptr)),
        value_(std::move(other.value_)) {}

    ~replacing_target() {
        if (state_ != nullptr) {
            auto* const state = state_;
            ++state->reentries_;
            EXPECT_TRUE(static_cast<bool>(*state->destination_));
            if (*state->destination_) {
                EXPECT_EQ((*state->destination_)(), state->expected_current_);
            }
            *state->destination_ = std::move(state->replacement_);
        }
    }

    int operator()() const noexcept {
        return *value_;
    }
};

callback make_replacing_target(int value, int& destroyed, bool heap_target, reentry_state* state = nullptr) {
    if (heap_target) {
        return callback([target = replacing_target(state, value, destroyed), padding = std::array<char, 64>{}] {
            (void)padding;
            return target();
        });
    }
    return callback(replacing_target(state, value, destroyed));
}

struct destroy_owner_payload final {
    std::unique_ptr<int> value_{};
    std::unique_ptr<callback>* owner_{nullptr};
    int* destroyed_{nullptr};

    destroy_owner_payload(int value, std::unique_ptr<callback>& owner, int& destroyed) :
        value_(std::make_unique<int>(value)),
        owner_(&owner),
        destroyed_(&destroyed) {}
    destroy_owner_payload(const destroy_owner_payload&) = delete;
    destroy_owner_payload& operator=(const destroy_owner_payload&) = delete;
    destroy_owner_payload(destroy_owner_payload&& other) noexcept = default;
    destroy_owner_payload& operator=(destroy_owner_payload&& other) noexcept = default;
    ~destroy_owner_payload() {
        if (value_) {
            auto* const owner = owner_;
            value_.reset();
            ++*destroyed_;
            owner->reset();
        }
    }

    int operator*() const noexcept {
        return *value_;
    }
};

struct callback_lifetime final {
    bool* alive_;

    explicit callback_lifetime(bool& alive) noexcept :
        alive_(&alive) {
        alive = true;
    }

    callback_lifetime(callback_lifetime&& other) noexcept :
        alive_(std::exchange(other.alive_, nullptr)) {}

    ~callback_lifetime() {
        if (alive_ != nullptr) {
            *alive_ = false;
        }
    }
};

struct clear_reentry_target final {
    callback_lifetime lifetime_;
    reentry_state* state_;

    explicit clear_reentry_target(bool& alive, reentry_state* state = nullptr) noexcept :
        lifetime_(alive),
        state_(state) {}

    clear_reentry_target(clear_reentry_target&& other) noexcept :
        lifetime_(std::move(other.lifetime_)),
        state_(std::exchange(other.state_, nullptr)) {}

    ~clear_reentry_target() {
        if (auto* const state = std::exchange(state_, nullptr)) {
            ++state->reentries_;
            EXPECT_FALSE(static_cast<bool>(*state->destination_));
            *state->destination_ = std::move(state->replacement_);
        }
    }

    int operator()() const noexcept {
        return lifetime_.alive_ != nullptr && *lifetime_.alive_;
    }
};

}  // namespace

TEST(Ruvia, move_assignment_extracts_source_owned_by_old_target) {
    using fn_type = ruvia::move_only_function<void()>;

    for (const bool heap_target : {false, true}) {
        SCOPED_TRACE(heap_target);
        int calls = 0;
        int destroyed = 0;
        auto nested = std::make_unique<fn_type>([value = counted_payload(42, destroyed), &calls] {
            calls += *value;
        });
        auto* const source = nested.get();
        fn_type destination;
        if (heap_target) {
            destination = fn_type([owned = std::move(nested), padding = std::array<char, 64>{}] {
                (void)owned;
                (void)padding;
            });
        } else {
            destination = fn_type([owned = std::move(nested)] {
                (void)owned;
            });
        }

        destination = std::move(*source);
        EXPECT_EQ(destroyed, 0);
        destination();
        EXPECT_EQ(calls, 42);
        destination = nullptr;
        EXPECT_EQ(destroyed, 1);
    }
}

TEST(Ruvia, move_assignment_reentrant_replacements_release_each_target) {
    for (const bool heap_target : {false, true}) {
        for (const int reentry_count : {1, 4}) {
            SCOPED_TRACE(heap_target);
            SCOPED_TRACE(reentry_count);
            int destroyed = 0;
            callback destination;
            std::array<reentry_state, 4> states;
            for (int index = 0; index < reentry_count; ++index) {
                states[index].destination_ = &destination;
                states[index].expected_current_ = index + 2;
                auto* const next = index + 2 < reentry_count ? &states[index + 2] : nullptr;
                states[index].replacement_ = make_replacing_target(index + 3, destroyed, heap_target, next);
            }
            destination = make_replacing_target(1, destroyed, heap_target, &states[0]);
            callback source = make_replacing_target(2, destroyed, heap_target, reentry_count > 1 ? &states[1] : nullptr);

            destination = std::move(source);

            EXPECT_FALSE(static_cast<bool>(source));
            ASSERT_TRUE(static_cast<bool>(destination));
            EXPECT_EQ(destination(), reentry_count + 2);
            EXPECT_EQ(destroyed, reentry_count + 1);
            for (int index = 0; index < reentry_count; ++index) {
                EXPECT_EQ(states[index].reentries_, 1);
                EXPECT_FALSE(static_cast<bool>(states[index].replacement_));
            }
            destination = nullptr;
            EXPECT_EQ(destroyed, reentry_count + 2);
        }
    }
}

TEST(Ruvia, move_assignment_retirement_can_destroy_destination_owner) {
    for (const bool heap_target : {false, true}) {
        SCOPED_TRACE(heap_target);
        int destroyed = 0;
        auto owner = std::make_unique<callback>();
        if (heap_target) {
            *owner = callback([value = destroy_owner_payload(1, owner, destroyed), padding = std::array<char, 64>{}] {
                (void)padding;
                return *value;
            });
        } else {
            *owner = callback([value = destroy_owner_payload(1, owner, destroyed)] {
                return *value;
            });
        }
        callback source = make_replacing_target(2, destroyed, heap_target);

        *owner = std::move(source);

        EXPECT_EQ(owner, nullptr);
        EXPECT_FALSE(static_cast<bool>(source));
        EXPECT_EQ(destroyed, 2);
    }
}

TEST(Ruvia, null_assignment_preserves_reentrant_replacement_lifetime) {
    for (const bool heap_target : {false, true}) {
        SCOPED_TRACE(heap_target);
        bool original_alive = false;
        bool replacement_alive = false;
        callback destination;
        reentry_state state;
        state.destination_ = &destination;
        state.replacement_ = callback(clear_reentry_target(replacement_alive));
        if (heap_target) {
            destination = callback([target = clear_reentry_target(original_alive, &state), padding = std::array<char, 64>{}] {
                (void)padding;
                return target();
            });
        } else {
            destination = callback(clear_reentry_target(original_alive, &state));
        }

        destination = nullptr;

        EXPECT_FALSE(original_alive);
        EXPECT_TRUE(replacement_alive);
        EXPECT_EQ(state.reentries_, 1);
        EXPECT_FALSE(static_cast<bool>(state.replacement_));
        ASSERT_TRUE(static_cast<bool>(destination));
        EXPECT_EQ(destination(), 1);
        destination = nullptr;
        EXPECT_FALSE(replacement_alive);
    }
}

TEST(Ruvia, move_only_function_qualifier_matrix_and_noexcept_forwarding) {
    using fn_type = ruvia::move_only_function<int() noexcept>;
    using const_fn_type = ruvia::move_only_function<int() const noexcept>;
    using rvalue_fn_type = ruvia::move_only_function<int() && noexcept>;
    using const_rvalue_fn_type = ruvia::move_only_function<int() const && noexcept>;

    const auto throwing = [] {
        return 0;
    };
    auto mutable_only = [count = std::make_unique<int>(4)]() mutable noexcept {
        return ++*count;
    };
    struct qualifier_probe final {
        int operator()() & noexcept {
            return 1;
        }
        int operator()() const& noexcept {
            return 2;
        }
        int operator()() && noexcept {
            return 3;
        }
        int operator()() const&& noexcept {
            return 4;
        }
    };

    static_assert(!std::is_constructible_v<fn_type, decltype(throwing)>);
    static_assert(std::is_nothrow_invocable_r_v<int, fn_type&>);
    static_assert(!std::is_invocable_v<const fn_type&>);
    static_assert(std::is_nothrow_invocable_r_v<int, const const_fn_type&>);
    static_assert(!std::is_constructible_v<const_fn_type, decltype(mutable_only)>);
    static_assert(!std::is_invocable_v<rvalue_fn_type&>);
    static_assert(std::is_nothrow_invocable_r_v<int, rvalue_fn_type&&>);
    static_assert(!std::is_invocable_v<const const_rvalue_fn_type&>);
    static_assert(std::is_nothrow_invocable_r_v<int, const const_rvalue_fn_type&&>);

    fn_type source(std::move(mutable_only));
    fn_type destination(std::move(source));
    EXPECT_FALSE(source);
    EXPECT_EQ(destination(), 5);
    EXPECT_EQ(destination(), 6);

    const const_fn_type const_owner{qualifier_probe{}};
    EXPECT_EQ(const_owner(), 2);

    rvalue_fn_type rvalue_owner{qualifier_probe{}};
    EXPECT_EQ(std::move(rvalue_owner)(), 3);
    EXPECT_FALSE(static_cast<bool>(rvalue_owner));

    const const_rvalue_fn_type const_rvalue_owner{qualifier_probe{}};
    EXPECT_EQ(std::move(const_rvalue_owner)(), 4);
    EXPECT_TRUE(static_cast<bool>(const_rvalue_owner));
}

namespace core_public_surface_test {

struct awaitable_move_result final {
    explicit awaitable_move_result(int& remaining) noexcept :
        remaining_(remaining) {}

    awaitable_move_result(awaitable_move_result&& other) :
        remaining_(other.remaining_) {
        if (remaining_-- == 0) {
            throw std::range_error("result move");
        }
    }

    int& remaining_;
};

}  // namespace core_public_surface_test

TEST(Ruvia, as_awaitable_reports_result_move_failures_inside_coroutine) {
    using core_public_surface_test::awaitable_move_result;
    const auto produce = [](int& remaining) -> ruvia::task<awaitable_move_result> {
        co_return remaining;
    };
    const auto consume = [](ruvia::task<awaitable_move_result> task, int& remaining, bool& entered) -> asio::awaitable<void> {
        try {
            const auto result = co_await ruvia::as_awaitable(std::move(task));
            EXPECT_EQ(&result.remaining_, &remaining);
            EXPECT_GE(remaining, 0);
        } catch (const std::range_error& failure) {
            EXPECT_STREQ(failure.what(), "result move");
            EXPECT_EQ(remaining, -1);
        }
        entered = true;
    };
    for (int move_to_fail : {0, 1, 2, 3, 4, 5, 6, 7, 100}) {
        SCOPED_TRACE(move_to_fail);
        int remaining = move_to_fail;
        bool entered = false;
        bool completed = false;
        asio::io_context context;
        asio::co_spawn(context, consume(produce(remaining), remaining, entered), [&](std::exception_ptr failure) {
            EXPECT_EQ(failure, nullptr);
            completed = true;
        });
        EXPECT_NO_THROW(context.run());
        EXPECT_TRUE(entered);
        EXPECT_TRUE(completed);
    }
}

namespace core_public_surface_test {

struct move_counted final {
    int value_{0};
    int moves_{0};

    explicit move_counted(int value) noexcept :
        value_(value) {}
    move_counted(const move_counted&) = delete;
    move_counted& operator=(const move_counted&) = delete;
    move_counted(move_counted&& other) noexcept :
        value_(other.value_),
        moves_(other.moves_ + 1) {}
    move_counted& operator=(move_counted&&) = delete;
};

struct throwing_move_result final {
    int value_{0};

    explicit throwing_move_result(int value) noexcept :
        value_(value) {}
    throwing_move_result(const throwing_move_result&) = delete;
    throwing_move_result& operator=(const throwing_move_result&) = delete;
    throwing_move_result(throwing_move_result&& other) noexcept(false) :
        value_(other.value_) {}
    throwing_move_result& operator=(throwing_move_result&&) = delete;
};

[[nodiscard]] int double_value(int value) noexcept {
    return value * 2;
}

[[nodiscard]] int& identity_ref(int& value) noexcept {
    return value;
}

struct member_probe final {
    int field_{0};
    [[nodiscard]] int read() const noexcept {
        return field_;
    }
};

template <typename ref_type, auto fn>
concept supports_from_function = requires { ref_type::template from_function<fn>(); };

struct defer_resume_awaiter final {
    ruvia::worker_ref worker_;

    [[nodiscard]] bool await_ready() const noexcept {
        return false;
    }
    void await_suspend(std::coroutine_handle<> continuation) const noexcept {
        worker_.defer_resume(continuation);
    }
    void await_resume() const noexcept {}
};

[[nodiscard]] ruvia::task<void> defer_resume_once(ruvia::worker_ref worker, int& resumed_count) {
    co_await defer_resume_awaiter{std::move(worker)};
    ++resumed_count;
}

struct slot_driver final {
    enum class deadline_kind : std::uint8_t {
        io,
    };

    struct policy final {
        using owner_type = slot_driver;
        using deadline_kind_type = deadline_kind;

        [[noreturn]] static void throw_acquire_failure(const slot_driver&, ruvia::wait_status) {
            throw std::runtime_error("acquire failed");
        }
        [[noreturn]] static void throw_aborted(const slot_driver&, ruvia::pool_slot_abort_reason) {
            throw std::runtime_error("slot aborted");
        }
        static void expire_slot(slot_driver& owner, std::size_t slot, deadline_kind) noexcept {
            owner.expired_slot_ = slot;
        }
        static void cancel_slot(slot_driver& owner, std::size_t slot) noexcept {
            owner.cancelled_slot_ = slot;
            if (owner.on_cancel_) {
                owner.on_cancel_();
            }
        }
    };

    std::optional<std::size_t> expired_slot_;
    std::optional<std::size_t> cancelled_slot_;
    ruvia::move_only_function<void()> on_cancel_;
};

template <typename pool_type>
concept acquires_from_temporary = requires(pool_type&& pool) { std::move(pool).acquire(ruvia::operation_deadline{}, std::nullopt, {}); };
static_assert(!acquires_from_temporary<ruvia::slot_pool<slot_driver::policy>>);

ruvia::task<throwing_move_result> make_throwing_move_task(int value) {
    co_return throwing_move_result(value);
}

ruvia::task<bool> verify_core_public_primitives(ruvia::event_loop_ref loop) {
    const auto current = ruvia::worker_ref::current();
    if (!current.valid() || current.id() != loop.worker().id()) {
        co_return false;
    }
    auto exec = ruvia::asio_executor(current);
    bool posted = false;
    const auto completion = co_await ruvia::async_asio([&](auto handler) {
        asio::post(exec, [&, h = std::move(handler)]() mutable {
            posted = true;
            h(std::error_code{});
        });
    });
    if (!completion.ok() || !posted) {
        co_return false;
    }

    // Rvalue channel_sender supports send_wait directly.
    auto [sender, receiver] = ruvia::make_channel<int>(current, {.capacity_ = 1});
    if (!(co_await std::move(sender).send_wait(19)).accepted()) {
        co_return false;
    }
    const auto received = co_await receiver.receive();
    if (!received.has_value() || received.value() != 19) {
        co_return false;
    }

    // Public slot_pool + cancellation_guard.
    slot_driver owner;
    ruvia::slot_pool<slot_driver::policy> pool(owner, 1, current);
    const auto slot = co_await pool.acquire(ruvia::operation_deadline{}, std::nullopt, {});
    ruvia::slot_pool<slot_driver::policy>::lease_guard lease(pool, slot);
    ruvia::stop_source cancel_source;
    {
        ruvia::slot_pool<slot_driver::policy>::cancellation_guard guard(pool, slot, cancel_source.token());
        cancel_source.request_stop();
    }
    if (owner.cancelled_slot_ != slot || !pool.aborted(slot)) {
        co_return false;
    }

    // Public operation_abort_guard + lane_lease.
    bool active = false;
    auto lane = ruvia::acquire_lane(active, "busy");
    bool interrupted_flag = false;
    ruvia::operation_abort_source source;
    ruvia::stop_source op_stop;
    {
        ruvia::operation_abort_guard interrupt(source, current, {.stop_token_ = op_stop.token()}, &interrupted_flag, [](void* raw) noexcept {
            *static_cast<bool*>(raw) = true;
        }, "custom io");
        op_stop.request_stop();
        if (!interrupted_flag || interrupt.cause() != ruvia::operation_abort_cause::cancelled) {
            co_return false;
        }
    }
    co_return active;
}

}  // namespace core_public_surface_test

TEST(Ruvia, function_ref_forwards_by_value_once_and_rejects_rvalue_callables) {
    using namespace core_public_surface_test;

    static_assert(!std::is_constructible_v<ruvia::function_ref<int()>, decltype([] {
        return 1;
    })>);
    static_assert(!std::is_constructible_v<ruvia::function_ref<int()>, ruvia::move_only_function<int()>&&>);

    auto consume = [](move_counted item) noexcept {
        return item.value_ * 10 + item.moves_;
    };
    const ruvia::function_ref<int(move_counted) noexcept> view(consume);
    ASSERT_TRUE(static_cast<bool>(view));
    // The prvalue initializes the view parameter directly; only the target parameter moves it.
    EXPECT_EQ(view(move_counted(4)), 41);

    constexpr auto fn_view = ruvia::function_ref<int(int) noexcept>::from_function<&double_value>();
    EXPECT_EQ(fn_view(9), 18);

    const ruvia::function_ref<int(int) noexcept> fn_lref(double_value);
    EXPECT_EQ(fn_lref(6), 12);

    int (*fn_ptr)(int) noexcept = &double_value;
    const ruvia::function_ref<int(int) noexcept> fn_ptr_view(fn_ptr);
    fn_ptr = nullptr;
    ASSERT_TRUE(static_cast<bool>(fn_ptr_view));
    EXPECT_EQ(fn_ptr_view(5), 10);

    int (*null_fn_ptr)(int) noexcept = nullptr;
    const ruvia::function_ref<int(int) noexcept> null_ptr_view(null_fn_ptr);
    EXPECT_FALSE(static_cast<bool>(null_ptr_view));
    EXPECT_EQ(null_ptr_view, nullptr);

    ruvia::move_only_function<int(int)> wrapped_owner([bias = std::make_unique<int>(3)](int input) mutable {
        return input + *bias;
    });
    const ruvia::function_ref<int(int)> borrowed_ref(wrapped_owner);
    ASSERT_TRUE(static_cast<bool>(borrowed_ref));
    EXPECT_EQ(borrowed_ref(7), 10);

    ruvia::move_only_function<int()> mutable_empty_owner{};
    const ruvia::function_ref<int()> mutable_empty_ref(mutable_empty_owner);
    EXPECT_FALSE(static_cast<bool>(mutable_empty_ref));
    EXPECT_EQ(mutable_empty_ref, nullptr);
    mutable_empty_owner = [] {
        return 1;
    };
    EXPECT_EQ(mutable_empty_ref, nullptr);

    const ruvia::move_only_function<int() const> empty_owner{};
    const ruvia::function_ref<int() const> empty_ref(empty_owner);
    EXPECT_FALSE(static_cast<bool>(empty_ref));
    EXPECT_EQ(empty_ref, nullptr);
}

TEST(Ruvia, function_ref_borrowed_owner_invokes_replacement_without_extra_moves) {
    using core_public_surface_test::move_counted;

    struct heap_target final {
        std::array<int, 16> bias_;

        int operator()(move_counted item) & noexcept {
            return (item.value_ + bias_[0]++) * 10 + item.moves_;
        }
        int operator()(move_counted item) const& noexcept {
            return (item.value_ - bias_[0]) * 10 + item.moves_;
        }
    };
    const auto replacement = [bias = std::array<int, 16>{8}](move_counted item) noexcept {
        return (item.value_ + bias[0]) * 10 + item.moves_;
    };
    static_assert(!ruvia::move_only_function_fits_inline<heap_target>);
    static_assert(!ruvia::move_only_function_fits_inline<decltype(replacement)>);

    ruvia::move_only_function<int(move_counted) & noexcept> mutable_owner(heap_target{{3}});
    const ruvia::function_ref<int(move_counted) noexcept> mutable_view(mutable_owner);
    static_assert(noexcept(mutable_view(move_counted(4))));
    EXPECT_EQ(mutable_view(move_counted(4)), 71);
    EXPECT_EQ(mutable_view(move_counted(4)), 81);
    mutable_owner = replacement;
    EXPECT_EQ(mutable_view(move_counted(4)), 121);

    ruvia::move_only_function<int(move_counted) const & noexcept> const_owner(heap_target{{3}});
    const ruvia::function_ref<int(move_counted) const noexcept> const_view(std::as_const(const_owner));
    const ruvia::function_ref<int(move_counted)> relaxed_view(const_view);
    EXPECT_EQ(const_view(move_counted(4)), 11);
    EXPECT_EQ(relaxed_view(move_counted(4)), 11);
    const_owner = replacement;
    EXPECT_EQ(const_view(move_counted(4)), 121);
    EXPECT_EQ(relaxed_view(move_counted(4)), 121);

    const_owner = nullptr;
    EXPECT_TRUE(static_cast<bool>(relaxed_view));
    const_owner = heap_target{{2}};
    EXPECT_EQ(relaxed_view(move_counted(4)), 21);
}

TEST(RuviaDeathTest, function_ref_borrowed_owner_terminates_when_reset) {
    EXPECT_EXIT(
        {
            std::set_terminate([] {
                std::_Exit(EXIT_SUCCESS);
            });
            ruvia::move_only_function<void()> owner([] {});
            const ruvia::function_ref<void()> view(owner);
            owner = nullptr;
            view();
            std::_Exit(EXIT_FAILURE);
        },
        ::testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(RuviaDeathTest, asio_completion_terminates_when_destroyed_in_flight) {
    const auto destroy_pending_operation = [] {
        asio::io_context io;
        auto operation = ruvia::async_asio([&io](auto handler) {
            asio::post(io, [handler = std::move(handler)]() mutable {
                handler(std::error_code{});
            });
        });
        ASSERT_TRUE(operation.await_suspend(std::noop_coroutine()));
        std::set_terminate([] {
            std::_Exit(EXIT_SUCCESS);
        });
    };
    ASSERT_EXIT(
        {
            destroy_pending_operation();
            std::_Exit(EXIT_FAILURE);
        },
        ::testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(Ruvia, asio_completion_delivers_inline_partial_result_without_suspending) {
    const auto error = std::make_error_code(std::errc::operation_canceled);
    auto operation = ruvia::async_asio<int>([error](auto handler) {
        handler(error, 17);
    });
    ASSERT_FALSE(operation.await_suspend(std::noop_coroutine()));
    const auto result = operation.await_resume();
    EXPECT_EQ(result.code(), error);
    EXPECT_EQ(result.value(), 17);
}

TEST(Ruvia, asio_completion_propagates_deferred_result_construction_failure_to_waiter) {
    struct transfer_error final {};
    struct result final {
        result() = default;
        result(result&&) {
            throw transfer_error{};
        }
    };
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto operation = ruvia::async_asio<result>([&](auto handler) {
        asio::post(io, [handler = std::move(handler)]() mutable {
            handler(std::error_code{}, result{});
        });
    });
    ASSERT_TRUE(operation.await_suspend(std::noop_coroutine()));
    io.run();
    EXPECT_THROW((void)operation.await_resume(), transfer_error);
}

TEST(Ruvia, public_core_primitives_compose_interrupt_slot_pool_and_executor) {
    using namespace core_public_surface_test;

    EXPECT_FALSE(ruvia::worker_ref::current().valid());

    ruvia::worker_pool loops({.loop_count_ = 1, .queue_capacity_ = 16});
    loops.start();
    const auto loop = loops.loop(0);

    // event_loop_ref::submit accepts value types with potentially-throwing move constructors.
    auto submitted = loop.submit(make_throwing_move_task(77)).take_value();
    EXPECT_EQ(std::move(submitted).take_value().value_, 77);

    auto verify = loop.submit(verify_core_public_primitives(loop)).take_value();
    EXPECT_TRUE(std::move(verify).take_value());
    loops.join();
}

TEST(Ruvia, raw_io_context_run_binds_current_worker_and_expired_or_stopping_interrupts_fail_immediately) {
    asio::io_context io;
    ruvia::event_loop_attachment attachment(io, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    const auto worker = loop.worker();
    bool matched_inside_raw_run = false;
    bool expired_timed_out = false;
    bool stopping_fired = false;
    bool stopping_cancelled = false;
    bool post_stop_rejected = false;
    ruvia::operation_abort_source stopping_source;
    std::optional<ruvia::operation_abort_guard> stopping;
    asio::post(io, [&] {
        const auto current = ruvia::worker_ref::current();
        matched_inside_raw_run = current.valid() && current.id() == worker.id() && worker.is_current();
        ruvia::operation_abort_source expired_source;
        const ruvia::operation_options past_deadline{.timeout_ = ruvia::operation_timeout(std::chrono::steady_clock::now() - std::chrono::milliseconds(1))};
        try {
            bool unused = false;
            ruvia::operation_abort_guard expired(expired_source, worker, past_deadline, &unused, [](void*) noexcept {}, "past deadline");
        } catch (const std::system_error& error) {
            expired_timed_out = error.code() == std::errc::timed_out;
        }
        const ruvia::operation_options future_deadline{.timeout_ = ruvia::operation_timeout(std::chrono::steady_clock::now() + std::chrono::hours(1))};
        stopping.emplace(stopping_source, worker, future_deadline, &stopping_fired, [](void* raw) noexcept {
            *static_cast<bool*>(raw) = true;
        }, "stopping timer queue");
        attachment.request_stop();
        // Runs after attachment.request_stop()'s posted control callback has retired the timer queue.
        asio::post(io, [&] {
            stopping_cancelled = stopping_fired && stopping->cause() == ruvia::operation_abort_cause::worker_stopping;
            stopping.reset();
            const ruvia::operation_options after_deadline{.timeout_ = ruvia::operation_timeout(std::chrono::steady_clock::now() + std::chrono::hours(1))};
            try {
                ruvia::operation_abort_source after_source;
                bool unused = false;
                ruvia::operation_abort_guard after_stop(after_source, worker, after_deadline, &unused, [](void*) noexcept {}, "stopped timer queue");
            } catch (const std::system_error& error) {
                post_stop_rejected = error.code() == std::errc::operation_canceled;
            }
        });
    });
    {
        const ruvia::event_loop_runner_guard runner(attachment);
        io.run();
    }
    stopping.reset();
    EXPECT_TRUE(matched_inside_raw_run);
    EXPECT_TRUE(expired_timed_out);
    EXPECT_TRUE(stopping_cancelled);
    EXPECT_TRUE(post_stop_rejected);
    EXPECT_FALSE(ruvia::worker_ref::current().valid());
}

namespace {

struct captured_failure_record final {
    std::string context_;
    std::string detail_;
};

std::mutex& captured_failures_mutex() noexcept {
    static std::mutex mutex;
    return mutex;
}

std::vector<captured_failure_record>& captured_failures() noexcept {
    static std::vector<captured_failure_record> records;
    return records;
}

void record_test_unhandled_failure(std::string_view context, std::string_view detail) noexcept {
    try {
        const std::lock_guard lock(captured_failures_mutex());
        captured_failures().push_back({std::string(context), std::string(detail)});
    } catch (...) {
    }
}

struct scoped_failure_sink_guard final {
    ruvia::unhandled_failure_sink previous_;

    explicit scoped_failure_sink_guard(ruvia::unhandled_failure_sink replacement) noexcept :
        previous_(ruvia::set_unhandled_failure_sink(replacement)) {}

    ~scoped_failure_sink_guard() {
        ruvia::set_unhandled_failure_sink(previous_);
    }

    scoped_failure_sink_guard(const scoped_failure_sink_guard&) = delete;
    scoped_failure_sink_guard& operator=(const scoped_failure_sink_guard&) = delete;
};

}  // namespace

TEST(Ruvia, unhandled_failure_sink_installs_delivers_all_and_restores_default) {
    {
        const std::lock_guard lock(captured_failures_mutex());
        captured_failures().clear();
    }
    EXPECT_EQ(ruvia::get_unhandled_failure_sink(), nullptr);

    {
        const scoped_failure_sink_guard guard(&record_test_unhandled_failure);
        EXPECT_EQ(guard.previous_, nullptr);
        EXPECT_EQ(ruvia::get_unhandled_failure_sink(), &record_test_unhandled_failure);

        ruvia::report_unhandled_failure("ctx-std", std::make_exception_ptr(std::runtime_error("boom")));
        ruvia::report_unhandled_failure("ctx-multi", std::make_exception_ptr(std::runtime_error("dup")), 3);
        ruvia::report_unhandled_failure("ctx-unknown", std::make_exception_ptr(42));
        ruvia::report_unhandled_failure("ctx-null", nullptr);
        ruvia::report_unhandled_failure("ctx-zero", std::make_exception_ptr(std::runtime_error("ignored")), 0);
        const std::system_error portable(std::make_error_code(std::errc::timed_out), "portable failure detail longer than inline string storage");
        const std::system_error native(std::error_code(1, std::system_category()), "native system error");
        ruvia::report_unhandled_failure("ctx-portable", std::make_exception_ptr(portable));
        ruvia::report_unhandled_failure("ctx-native", std::make_exception_ptr(native));
        const std::string long_detail(512, 'd');
        constexpr auto max_occurrences = (std::numeric_limits<std::size_t>::max)();
        ruvia::report_unhandled_failure("ctx-long", std::make_exception_ptr(std::runtime_error(long_detail)), 3);
        ruvia::report_unhandled_failure("ctx-empty", std::make_exception_ptr(std::runtime_error("")), max_occurrences);

        // Custom sink bypasses the built-in stderr rate limiter (burst = 20).
        for (int index = 0; index < 25; ++index) {
            ruvia::report_unhandled_failure("ctx-burst", std::make_exception_ptr(std::runtime_error("burst")));
        }

        const std::lock_guard lock(captured_failures_mutex());
        ASSERT_EQ(captured_failures().size(), 32U);
        EXPECT_EQ(captured_failures()[0].context_, "ctx-std");
        EXPECT_EQ(captured_failures()[0].detail_, "boom");
        EXPECT_EQ(captured_failures()[1].context_, "ctx-multi");
        EXPECT_EQ(captured_failures()[1].detail_, "dup (x3)");
        EXPECT_EQ(captured_failures()[2].context_, "ctx-unknown");
        EXPECT_EQ(captured_failures()[2].detail_, "unknown exception");
        EXPECT_EQ(captured_failures()[3].context_, "ctx-portable");
        EXPECT_EQ(captured_failures()[3].detail_, portable.what());
        EXPECT_EQ(captured_failures()[4].context_, "ctx-native");
        EXPECT_EQ(captured_failures()[4].detail_, ruvia::system_error_text(native));
        EXPECT_EQ(captured_failures()[5].context_, "ctx-long");
        EXPECT_EQ(captured_failures()[5].detail_, long_detail + " (x3)");
        EXPECT_EQ(captured_failures()[6].context_, "ctx-empty");
        EXPECT_EQ(captured_failures()[6].detail_, " (x" + std::to_string(max_occurrences) + ")");
        EXPECT_EQ(captured_failures().back().context_, "ctx-burst");
        EXPECT_EQ(captured_failures().back().detail_, "burst");
    }

    EXPECT_EQ(ruvia::get_unhandled_failure_sink(), nullptr);
}

TEST(Ruvia, worker_group_collapses_equivalent_failures_without_reporting_the_primary_twice) {
    {
        const std::lock_guard lock(captured_failures_mutex());
        captured_failures().clear();
    }
    const scoped_failure_sink_guard guard(&record_test_unhandled_failure);
    const std::string message(256, 'x');
    const auto primary = std::make_exception_ptr(std::logic_error(message));
    const auto unknown = std::make_exception_ptr(42);
    const std::system_error upstream(std::error_code(1, std::system_category()), "upstream");
    std::array<ruvia::worker_runtime, 7> workers;
    ruvia::worker_group group;
    for (auto& worker : workers) {
        group.add(worker);
    }
    ASSERT_TRUE(workers[0].fail(std::make_exception_ptr(std::logic_error(message))));
    ASSERT_TRUE(workers[1].fail(std::make_exception_ptr(std::runtime_error(message))));
    ASSERT_TRUE(workers[2].fail(unknown));
    ASSERT_TRUE(workers[3].fail(std::make_exception_ptr(upstream)));
    ASSERT_TRUE(workers[4].fail(std::make_exception_ptr(std::runtime_error(message))));
    ASSERT_TRUE(workers[5].fail(unknown));
    ASSERT_TRUE(workers[6].fail(std::make_exception_ptr(upstream)));
    EXPECT_EQ(group.join(primary), primary);
    EXPECT_EQ(group.join(), primary);

    const std::lock_guard lock(captured_failures_mutex());
    const auto& reports = captured_failures();
    ASSERT_EQ(reports.size(), 3U);
    for (const auto& report : reports) {
        EXPECT_EQ(report.context_, "additional worker");
    }
    EXPECT_EQ(std::ranges::count(reports, message + " (x2)", &captured_failure_record::detail_), 1);
    EXPECT_EQ(std::ranges::count(reports, "unknown exception (x2)", &captured_failure_record::detail_), 1);
    EXPECT_EQ(std::ranges::count(reports, ruvia::system_error_text(upstream) + " (x2)", &captured_failure_record::detail_), 1);
}

TEST(Ruvia, slot_pool_rejects_off_worker_deadline_changes_without_disarming) {
    using core_public_surface_test::slot_driver;
    using clock = std::chrono::steady_clock;
    asio::io_context io;
    ruvia::event_loop_attachment attachment(io, {.blocking_pool_ = nullptr});
    const auto loop = attachment.loop();
    slot_driver owner;
    ruvia::slot_pool<slot_driver::policy> pool(owner, 1, loop.worker());
    constexpr auto kind = slot_driver::deadline_kind::io;
    const auto later = (clock::time_point::max)();
    const auto past = (clock::time_point::min)();
    std::size_t slot = 0;
    {
        const ruvia::event_loop_runner_guard runner(attachment);
        slot = pool.try_acquire().value();
        EXPECT_TRUE(pool.arm_deadline(slot, later, kind));
    }
    EXPECT_THROW((void)pool.arm_deadline(slot, std::nullopt, kind), std::logic_error);
    EXPECT_THROW((void)pool.arm_deadline(slot, past, kind), std::logic_error);
    EXPECT_THROW((void)pool.arm_deadline(slot, later, kind), std::logic_error);
    {
        const ruvia::event_loop_runner_guard runner(attachment);
        const auto* armed = pool.deadline_kind(slot);
        EXPECT_NE(armed, nullptr);
        if (armed != nullptr) {
            EXPECT_EQ(*armed, kind);
        }
        EXPECT_FALSE(pool.arm_deadline(slot, past, kind));
        EXPECT_EQ(pool.deadline_kind(slot), nullptr);
        EXPECT_TRUE(pool.arm_deadline(slot, later, kind));
        EXPECT_TRUE(pool.arm_deadline(slot, std::nullopt, kind));
        EXPECT_EQ(pool.deadline_kind(slot), nullptr);
        pool.release(slot);
    }
    attachment.request_stop();
    attachment.run();
}

TEST(Ruvia, slot_pool_stop_retires_deadline_before_notifying_policy) {
    using core_public_surface_test::slot_driver;
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::event_loop_attachment attachment(io, {.blocking_pool_ = nullptr});
    const auto loop = attachment.loop();
    const auto worker = loop.worker();
    slot_driver owner;
    ruvia::slot_pool<slot_driver::policy> pool(owner, 1, worker);
    bool notified = false;
    asio::post(io, [&] {
        const auto slot = pool.try_acquire().value();
        owner.on_cancel_ = [&, slot] {
            EXPECT_TRUE(pool.aborted(slot));
            EXPECT_EQ(pool.deadline_kind(slot), nullptr);
            pool.release(slot);
            notified = true;
        };
        EXPECT_TRUE(pool.arm_deadline(slot, (std::chrono::steady_clock::time_point::max)(), slot_driver::deadline_kind::io));
        attachment.request_stop();
    });
    attachment.run();
    EXPECT_TRUE(notified);
}

TEST(Ruvia, slot_pool_try_acquire_and_o1_slot_cancellation) {
    using namespace core_public_surface_test;

    asio::io_context io;
    ruvia::event_loop_attachment attachment(io, {.queue_capacity_ = 16});
    const auto loop = attachment.loop();
    const auto worker = loop.worker();

    bool zero_size_rejected = false;
    bool invalid_size_rejected = false;
    bool all_slots_acquired = false;
    bool targeted_cancel_ok = false;
    bool stale_and_oob_ignored = false;
    bool closed_refuses_acquire = false;

    asio::post(io, [&] {
        slot_driver owner;
        try {
            ruvia::slot_pool<slot_driver::policy> zero_sized(owner, 0, worker);
            static_cast<void>(zero_sized);
        } catch (const std::invalid_argument&) {
            zero_size_rejected = true;
        }
        try {
            ruvia::slot_pool<slot_driver::policy> oversized(owner, ruvia::slot_pool<slot_driver::policy>::max_slot_count + 1, worker);
            static_cast<void>(oversized);
        } catch (const std::invalid_argument&) {
            invalid_size_rejected = true;
        }

        ruvia::slot_pool<slot_driver::policy> pool(owner, 8, worker);
        std::vector<std::size_t> leased;
        while (const auto slot = pool.try_acquire()) {
            leased.push_back(*slot);
        }
        all_slots_acquired = leased.size() == 8 && !pool.try_acquire().has_value();

        const auto slot_a = leased[0];
        const auto slot_b = leased[5];
        ruvia::stop_source stop_a;
        ruvia::stop_source stop_b;
        std::uint64_t stale_b_id = 0;
        {
            ruvia::slot_pool<slot_driver::policy>::cancellation_guard guard_a(pool, slot_a, stop_a.token());
            ruvia::slot_pool<slot_driver::policy>::cancellation_guard guard_b(pool, slot_b, stop_b.token());
            stale_b_id = guard_b.id();
            const bool encoded_ok = (guard_a.id() & ruvia::slot_pool<slot_driver::policy>::slot_index_mask) == slot_a && (guard_b.id() & ruvia::slot_pool<slot_driver::policy>::slot_index_mask) == slot_b && (guard_a.id() >> ruvia::slot_pool<slot_driver::policy>::slot_index_bits) != 0 && (guard_b.id() >> ruvia::slot_pool<slot_driver::policy>::slot_index_bits) > (guard_a.id() >> ruvia::slot_pool<slot_driver::policy>::slot_index_bits);
            stop_b.request_stop();
            targeted_cancel_ok = encoded_ok && owner.cancelled_slot_ == slot_b && pool.aborted(slot_b) && !pool.aborted(slot_a);
        }

        owner.cancelled_slot_.reset();
        ruvia::stop_source fresh_b;
        {
            ruvia::slot_pool<slot_driver::policy>::cancellation_guard guard_b2(pool, slot_b, fresh_b.token());
            // Stale generation for slot_b and out-of-range slot index must both be ignored.
            pool.cancel_operation_by_id(stale_b_id);
            pool.cancel_operation_by_id((std::uint64_t{1} << ruvia::slot_pool<slot_driver::policy>::slot_index_bits) | 99U);
            pool.cancel_operation_by_id(0);
            stale_and_oob_ignored = !owner.cancelled_slot_.has_value() && !pool.aborted(slot_b);
        }

        for (const auto slot : leased) {
            pool.release(slot);
        }
        closed_refuses_acquire = pool.close() && !pool.try_acquire().has_value();
        attachment.request_stop();
    });
    attachment.run();

    EXPECT_TRUE(zero_size_rejected);
    EXPECT_TRUE(invalid_size_rejected);
    EXPECT_TRUE(all_slots_acquired);
    EXPECT_TRUE(targeted_cancel_ok);
    EXPECT_TRUE(stale_and_oob_ignored);
    EXPECT_TRUE(closed_refuses_acquire);
}

TEST(Ruvia, slot_pool_wrong_worker_cannot_claim_cancellation) {
    using pool_type = ruvia::slot_pool<core_public_surface_test::slot_driver::policy>;
    asio::io_context owner_context;
    asio::io_context other_context;
    ruvia::event_loop_attachment owner_attachment(owner_context);
    ruvia::event_loop_attachment other_attachment(other_context);
    const auto owner_loop = owner_attachment.loop();
    const auto other_loop = other_attachment.loop();
    core_public_surface_test::slot_driver driver;
    pool_type pool(driver, 1, owner_loop.worker());
    ruvia::stop_source stop;
    std::size_t slot = 0;
    std::uint64_t previous_id = 0;
    asio::post(owner_context, [&] {
        slot = pool.try_acquire().value();
        ruvia::stop_source previous_stop;
        const pool_type::cancellation_guard previous(pool, slot, previous_stop.token());
        previous_id = previous.id();
        previous_stop.request_stop();
        EXPECT_TRUE(pool.aborted(slot));
    });
    {
        const ruvia::event_loop_runner_guard runner(owner_attachment);
        owner_context.poll();
    }

    asio::post(other_context, [&] {
        EXPECT_TRUE(other_loop.worker().is_current());
        EXPECT_THROW((void)pool_type::cancellation_guard(pool, slot, stop.token()), std::logic_error);
        other_attachment.request_stop();
    });
    other_attachment.run();

    asio::post(owner_context, [&] {
        EXPECT_TRUE(pool.aborted(slot));
        const pool_type::cancellation_guard current(pool, slot, stop.token());
        EXPECT_EQ(current.id(), previous_id + (std::uint64_t{1} << pool_type::slot_index_bits));
        EXPECT_FALSE(pool.aborted(slot));
        driver.cancelled_slot_.reset();
        stop.request_stop();
        EXPECT_EQ(driver.cancelled_slot_, slot);
        EXPECT_TRUE(pool.aborted(slot));
        pool.release(slot);
        owner_attachment.request_stop();
    });
    owner_attachment.run();
}

TEST(Ruvia, worker_dispatcher_bounded_drain_yields_and_asio_context_interop) {
    ruvia::event_loop_ref empty_loop;
    EXPECT_THROW(static_cast<void>(ruvia::asio_context(empty_loop)), std::logic_error);
    EXPECT_THROW(static_cast<void>(ruvia::asio_executor(empty_loop)), std::logic_error);

    ruvia::worker_pool loops({.loop_count_ = 1, .queue_capacity_ = 512});
    const auto loop = loops.loop(0);
    EXPECT_EQ(&ruvia::asio_context(loop), &ruvia::asio_executor(loop).context());

    constexpr std::size_t total_tasks = 300;
    std::atomic<std::size_t> completed{0};
    std::atomic<std::size_t> observed_at_interleave{0};
    std::atomic_bool order_ok{true};
    std::promise<void> all_done;

    const auto worker = loop.worker();
    for (std::size_t index = 0; index < total_tasks; ++index) {
        ASSERT_EQ(worker.post([index, &completed, &order_ok, &all_done] {
            const auto prior = completed.fetch_add(1, std::memory_order_acq_rel);
            if (prior != index) {
                order_ok.store(false, std::memory_order_relaxed);
            }
            if (prior + 1 == total_tasks) {
                all_done.set_value();
            }
        }),
            ruvia::post_status::accepted);
    }

    // Queued after the first drain; it must run before the backlog is exhausted.
    asio::post(ruvia::asio_context(loop), [&observed_at_interleave, &completed] {
        observed_at_interleave.store(completed.load(std::memory_order_acquire), std::memory_order_release);
    });

    loops.start();
    ASSERT_EQ(all_done.get_future().wait_for(std::chrono::seconds(10)), std::future_status::ready);
    loops.join();

    EXPECT_TRUE(order_ok.load());
    EXPECT_EQ(completed.load(), total_tasks);
    EXPECT_GT(observed_at_interleave.load(), 0U);
    EXPECT_LT(observed_at_interleave.load(), total_tasks);
    EXPECT_THROW(static_cast<void>(ruvia::asio_context(loop)), std::logic_error);
    EXPECT_THROW(static_cast<void>(ruvia::asio_executor(loop)), std::logic_error);
}

namespace worker_queue_cancellation_tests {

struct noop_cancelable final {
    void cancel_operation_by_id(std::uint64_t) noexcept {}
};

[[nodiscard]] ruvia::task<void> verify_worker_cancellation_on_worker(
    const std::shared_ptr<ruvia::worker_cancellation_target<noop_cancelable>>& target,
    ruvia::event_loop_attachment& attachment,
    ruvia::stop_token token,
    bool& armed_twice_rejected,
    bool& zero_id_rejected_on_worker) {
    using target_type = ruvia::worker_cancellation_target<noop_cancelable>;
    std::uint64_t on_worker_identity = 0;
    ruvia::worker_cancellation_registration<target_type> registration;
    EXPECT_FALSE(registration.bound());
    EXPECT_EQ(registration.id(), std::uint64_t{0});
    EXPECT_THROW(registration.arm(token), std::logic_error);
    registration.reset();
    registration.bind(target, on_worker_identity);
    EXPECT_TRUE(registration.bound());
    EXPECT_NE(registration.id(), std::uint64_t{0});
    EXPECT_EQ(on_worker_identity, registration.id());
    EXPECT_THROW(registration.bind(target, on_worker_identity), std::logic_error);
    registration.arm(token);
    try {
        registration.arm(token);
    } catch (const std::logic_error&) {
        armed_twice_rejected = true;
    }
    registration.reset();
    EXPECT_FALSE(registration.bound());
    EXPECT_EQ(on_worker_identity, std::uint64_t{0});
    // Can rebind after reset() with an explicit non-zero operation id.
    registration.bind(target, on_worker_identity, 77);
    EXPECT_TRUE(registration.bound());
    EXPECT_EQ(registration.id(), std::uint64_t{77});
    EXPECT_EQ(on_worker_identity, std::uint64_t{77});
    registration.arm(token);
    try {
        ruvia::worker_cancellation_registration<target_type> zero_id(target, on_worker_identity, 0);
        static_cast<void>(zero_id);
    } catch (const std::invalid_argument&) {
        zero_id_rejected_on_worker = true;
    }
    attachment.request_stop();
    co_return;
}

}  // namespace worker_queue_cancellation_tests

TEST(Ruvia, worker_cancellation_wrong_worker_and_preconditions_throw_logic_error) {
    using worker_queue_cancellation_tests::noop_cancelable;

    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    const auto worker = loop.worker();

    noop_cancelable target_object;
    auto target = ruvia::make_worker_cancellation_target(target_object, worker);
    using target_type = ruvia::worker_cancellation_target<noop_cancelable>;
    // Calling next_operation_id() off the bound worker throws std::logic_error.
    EXPECT_THROW(static_cast<void>(target->next_operation_id()), std::logic_error);

    std::uint64_t identity = 0;
    EXPECT_THROW((ruvia::worker_cancellation_registration<target_type>(target, identity)), std::logic_error);
    EXPECT_THROW((ruvia::worker_cancellation_registration<target_type>(target, identity, 0)), std::logic_error);

    std::shared_ptr<target_type> null_target;
    EXPECT_THROW((ruvia::worker_cancellation_registration<target_type>(null_target, identity)), std::invalid_argument);

    ruvia::stop_source source;
    bool armed_twice_rejected = false;
    bool zero_id_rejected_on_worker = false;
    auto root = loop.submit(worker_queue_cancellation_tests::verify_worker_cancellation_on_worker(target, attachment, source.token(), armed_twice_rejected, zero_id_rejected_on_worker)).take_value();
    attachment.run();
    std::move(root).take_value();
    target->detach(target_object);
    EXPECT_TRUE(armed_twice_rejected);
    EXPECT_TRUE(zero_id_rejected_on_worker);
}

TEST(RuviaDeathTest, slot_pool_terminates_when_destroyed_with_leased_slots) {
    using pool_type = ruvia::slot_pool<core_public_surface_test::slot_driver::policy>;
    ASSERT_EXIT(
        {
            std::set_terminate([] {
                std::_Exit(EXIT_SUCCESS);
            });
            asio::io_context io;
            ruvia::event_loop_attachment attachment(io);
            const auto loop = attachment.loop();
            const auto worker = loop.worker();
            core_public_surface_test::slot_driver driver;
            asio::post(io, [&] {
                {
                    pool_type pool(driver, 1, worker);
                    static_cast<void>(pool.try_acquire());
                }
                attachment.request_stop();
            });
            attachment.run();
            std::_Exit(EXIT_FAILURE);
        },
        ::testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(Ruvia, async_asio_worker_bound_resumes_on_target_worker_and_consumes_result) {
    using namespace core_public_surface_test;
    ruvia::worker_pool loops({.loop_count_ = 1, .queue_capacity_ = 16});
    loops.start();
    const auto loop = loops.loop(0);
    const auto worker = loop.worker();

    std::jthread completion_thread;
    bool resumed_on_worker = false;
    auto run_async_asio = [](const ruvia::worker_ref& w, std::jthread& t, bool& resumed) -> ruvia::task<throwing_move_result> {
        auto completion = co_await ruvia::async_asio<throwing_move_result>(w, [&](auto handler) {
            t = std::jthread([h = std::move(handler)]() mutable {
                std::move(h)(std::error_code{}, throwing_move_result(91));
            });
        });
        resumed = ruvia::worker_ref::current().valid() && ruvia::worker_ref::current().id() == w.id();
        co_return std::move(completion).take_value();
    };
    auto root = loop.submit(run_async_asio(worker, completion_thread, resumed_on_worker)).take_value();

    const auto result = std::move(root).take_value();
    completion_thread.join();
    loops.join();
    EXPECT_TRUE(resumed_on_worker);
    EXPECT_EQ(result.value_, 91);
}

TEST(Ruvia, function_ref_cross_signature_conversion_and_constraints) {
    using namespace core_public_surface_test;

    using plain_ref = ruvia::function_ref<void()>;
    using noexcept_ref = ruvia::function_ref<void() noexcept>;
    using const_ref = ruvia::function_ref<void() const>;
    using const_noexcept_ref = ruvia::function_ref<void() const noexcept>;

    // Relaxing const and/or noexcept is permitted for lvalues, const lvalues, and rvalues.
    static_assert(std::is_constructible_v<plain_ref, noexcept_ref&>);
    static_assert(std::is_constructible_v<plain_ref, const noexcept_ref&>);
    static_assert(std::is_constructible_v<plain_ref, noexcept_ref&&>);
    static_assert(std::is_convertible_v<noexcept_ref, plain_ref>);
    static_assert(std::is_constructible_v<plain_ref, const_ref&>);
    static_assert(std::is_constructible_v<plain_ref, const_ref&&>);
    static_assert(std::is_constructible_v<plain_ref, const_noexcept_ref&>);
    static_assert(std::is_constructible_v<plain_ref, const_noexcept_ref&&>);
    static_assert(std::is_constructible_v<const_ref, const_noexcept_ref&>);
    static_assert(std::is_constructible_v<const_ref, const_noexcept_ref&&>);
    static_assert(std::is_constructible_v<noexcept_ref, const_noexcept_ref&>);
    static_assert(std::is_constructible_v<noexcept_ref, const_noexcept_ref&&>);

    // Tightening const or noexcept, or changing the plain signature, is rejected.
    static_assert(!std::is_constructible_v<noexcept_ref, plain_ref&>);
    static_assert(!std::is_constructible_v<noexcept_ref, plain_ref&&>);
    static_assert(!std::is_constructible_v<const_ref, plain_ref&>);
    static_assert(!std::is_constructible_v<const_ref, plain_ref&&>);
    static_assert(!std::is_constructible_v<const_noexcept_ref, plain_ref&>);
    static_assert(!std::is_constructible_v<const_ref, noexcept_ref&>);
    static_assert(!std::is_constructible_v<const_noexcept_ref, noexcept_ref&>);
    static_assert(!std::is_constructible_v<noexcept_ref, const_ref&>);
    static_assert(!std::is_constructible_v<const_noexcept_ref, const_ref&>);
    static_assert(!std::is_constructible_v<plain_ref, ruvia::function_ref<int()>&>);
    static_assert(!std::is_constructible_v<plain_ref, ruvia::function_ref<void(int)>&>);

    // Unsupported signatures fail the public concept checks without instantiating their traits.
    static_assert(!ruvia::convertible_function_ref_signature<int, void()>);
    static_assert(!ruvia::convertible_function_ref_signature<void() noexcept, int>);
    static_assert(!ruvia::mutable_function_ref_owner_signature<int, void()>);
    static_assert(!ruvia::mutable_function_ref_owner_signature<void() &, int>);
    static_assert(!ruvia::const_function_ref_owner_signature<int, void() const>);
    static_assert(!ruvia::const_function_ref_owner_signature<void() const&, int>);
    static_assert(!ruvia::function_ref_function_target<int, decltype(double_value)>);
    static_assert(!ruvia::function_ref_callable_target<int, decltype([](int value) {
        return value;
    })>);
    static_assert(!ruvia::function_ref_nontype_target<int(int) volatile, &double_value>);
    static_assert(!ruvia::function_ref_nontype_target<int(int) &, &double_value>);

    // Member pointers are rejected at constraint evaluation time.
    static_assert(!std::is_constructible_v<ruvia::function_ref<int(const member_probe&)>, decltype(&member_probe::read)&>);
    static_assert(!std::is_constructible_v<ruvia::function_ref<int(const member_probe&)>, decltype(&member_probe::read)>);
    static_assert(!std::is_constructible_v<ruvia::function_ref<int(const member_probe&)>, decltype(&member_probe::field_)&>);
    static_assert(!std::is_constructible_v<ruvia::function_ref<int(const member_probe&)>, decltype(&member_probe::field_)>);
    static_assert(!supports_from_function<ruvia::function_ref<int(const member_probe&)>, &member_probe::read>);

    // from_function rejects binding a by-value function to a reference-returning signature.
    static_assert(!supports_from_function<ruvia::function_ref<const int&(int)>, &double_value>);
    static_assert(!supports_from_function<ruvia::function_ref<const int&(int) noexcept>, &double_value>);
    static_assert(supports_from_function<ruvia::function_ref<const int&(int&) noexcept>, &identity_ref>);
    static_assert(supports_from_function<ruvia::function_ref<int&(int&) noexcept>, &identity_ref>);

    // Converting an empty function_ref across signatures preserves empty state.
    const noexcept_ref empty_noexcept{};
    const plain_ref empty_from_lvalue(empty_noexcept);
    const plain_ref empty_from_rvalue(noexcept_ref{});
    const const_noexcept_ref empty_const_noexcept{};
    const const_ref empty_const(empty_const_noexcept);
    const noexcept_ref empty_relaxed_const(empty_const_noexcept);
    const plain_ref empty_relaxed_both(empty_const_noexcept);
    EXPECT_FALSE(static_cast<bool>(empty_from_lvalue));
    EXPECT_EQ(empty_from_lvalue, nullptr);
    EXPECT_FALSE(static_cast<bool>(empty_from_rvalue));
    EXPECT_FALSE(static_cast<bool>(empty_const));
    EXPECT_FALSE(static_cast<bool>(empty_relaxed_const));
    EXPECT_FALSE(static_cast<bool>(empty_relaxed_both));

    // Cross-signature assignment copies target/thunk directly; destroying the local view does not dangle.
    int calls = 0;
    auto target = [&calls]() noexcept {
        ++calls;
    };
    plain_ref outer;
    {
        const noexcept_ref inner(target);
        outer = inner;
        EXPECT_EQ(outer.raw_target(), inner.raw_target());
    }
    ASSERT_TRUE(static_cast<bool>(outer));
    outer();
    EXPECT_EQ(calls, 1);

    const plain_ref from_rvalue = const_noexcept_ref(target);
    ASSERT_TRUE(static_cast<bool>(from_rvalue));
    from_rvalue();
    EXPECT_EQ(calls, 2);

    constexpr auto strict_fn = ruvia::function_ref<int(int) noexcept>::from_function<&double_value>();
    constexpr ruvia::function_ref<int(int)> relaxed_fn = strict_fn;
    static_assert(static_cast<bool>(relaxed_fn));
    EXPECT_EQ(relaxed_fn(11), 22);

    int value = 42;
    constexpr auto ref_fn = ruvia::function_ref<const int&(int&) noexcept>::from_function<&identity_ref>();
    EXPECT_EQ(&ref_fn(value), &value);
}

TEST(Ruvia, move_only_function_cross_signature_preserves_empty_state) {
    using namespace core_public_surface_test;

    // Empty move_only_function conversions across compatible signatures stay empty.
    ruvia::move_only_function<void() noexcept> empty_noexcept{};
    const ruvia::move_only_function<void()> from_noexcept(std::move(empty_noexcept));
    EXPECT_FALSE(static_cast<bool>(from_noexcept));
    EXPECT_EQ(from_noexcept, nullptr);

    ruvia::move_only_function<void() const noexcept> empty_const_noexcept_a{};
    const ruvia::move_only_function<void() const> from_const_noexcept_to_const(std::move(empty_const_noexcept_a));
    EXPECT_FALSE(static_cast<bool>(from_const_noexcept_to_const));

    ruvia::move_only_function<void() const noexcept> empty_const_noexcept_b{};
    const ruvia::move_only_function<void() noexcept> from_const_noexcept_to_noexcept(std::move(empty_const_noexcept_b));
    EXPECT_FALSE(static_cast<bool>(from_const_noexcept_to_noexcept));

    ruvia::move_only_function<void() const noexcept> empty_const_noexcept_c{};
    const ruvia::move_only_function<void()> from_const_noexcept_to_plain(std::move(empty_const_noexcept_c));
    EXPECT_FALSE(static_cast<bool>(from_const_noexcept_to_plain));

    ruvia::move_only_function<void() & noexcept> empty_lref{};
    const ruvia::move_only_function<void() &> from_lref(std::move(empty_lref));
    EXPECT_FALSE(static_cast<bool>(from_lref));

    ruvia::move_only_function<void() && noexcept> empty_rref{};
    const ruvia::move_only_function<void() &&> from_rref(std::move(empty_rref));
    EXPECT_FALSE(static_cast<bool>(from_rref));

    ruvia::move_only_function<void() const & noexcept> empty_const_lref{};
    const ruvia::move_only_function<void() const&> from_const_lref(std::move(empty_const_lref));
    EXPECT_FALSE(static_cast<bool>(from_const_lref));

    ruvia::move_only_function<void() const && noexcept> empty_const_rref{};
    const ruvia::move_only_function<void() const&&> from_const_rref(std::move(empty_const_rref));
    EXPECT_FALSE(static_cast<bool>(from_const_rref));

    // Empty function_ref conversions into move_only_function stay empty.
    const ruvia::function_ref<void()> empty_ref{};
    const ruvia::move_only_function<void()> from_empty_ref(empty_ref);
    EXPECT_FALSE(static_cast<bool>(from_empty_ref));
    EXPECT_EQ(from_empty_ref, nullptr);

    const ruvia::function_ref<void() noexcept> empty_noexcept_ref{};
    const ruvia::move_only_function<void()> from_empty_noexcept_ref(empty_noexcept_ref);
    const ruvia::move_only_function<void() noexcept> from_empty_noexcept_ref_strict(empty_noexcept_ref);
    EXPECT_FALSE(static_cast<bool>(from_empty_noexcept_ref));
    EXPECT_FALSE(static_cast<bool>(from_empty_noexcept_ref_strict));

    const ruvia::function_ref<void() const noexcept> empty_const_noexcept_ref{};
    const ruvia::move_only_function<void() const> from_empty_const_ref(empty_const_noexcept_ref);
    EXPECT_FALSE(static_cast<bool>(from_empty_const_ref));

    // Non-empty cross-signature conversions still invoke the underlying target.
    ruvia::move_only_function<int() noexcept> live_noexcept([]() noexcept {
        return 17;
    });
    ruvia::move_only_function<int()> widened_owner(std::move(live_noexcept));
    EXPECT_FALSE(static_cast<bool>(live_noexcept));
    ASSERT_TRUE(static_cast<bool>(widened_owner));
    EXPECT_EQ(widened_owner(), 17);

    const ruvia::function_ref<int(int) noexcept> live_ref(double_value);
    ruvia::move_only_function<int(int)> from_live_ref(live_ref);
    ASSERT_TRUE(static_cast<bool>(from_live_ref));
    EXPECT_EQ(from_live_ref(6), 12);
}

TEST(Ruvia, worker_dispatcher_drains_local_completions_and_resumes_without_runner_guard) {
    using namespace core_public_surface_test;

    struct local_completion_node final : ruvia::worker_completion_node {
        bool ran_{false};

        local_completion_node() noexcept :
            worker_completion_node{nullptr, &run} {}

        static void run(ruvia::worker_completion_node* raw) noexcept {
            static_cast<local_completion_node*>(raw)->ran_ = true;
        }
    };

    asio::io_context io;
    ruvia::event_loop_attachment attachment(io, {.queue_capacity_ = 16});
    const auto loop = attachment.loop();
    const auto worker = loop.worker();

    int resumed_count = 0;
    local_completion_node first_node;
    auto first_resume = loop.submit(defer_resume_once(worker, resumed_count)).take_value();
    asio::post(io, [&] {
        ASSERT_TRUE(worker.enqueue_completion(first_node));
    });

    // Enqueue both a local resume and a local completion under event_loop_runner_guard
    // without executing the posted drain_completions() handler yet.
    {
        const ruvia::event_loop_runner_guard runner(attachment);
        ASSERT_EQ(io.run_one(), 1U);
        ASSERT_EQ(io.run_one(), 1U);
    }
    EXPECT_FALSE(first_node.ran_);
    EXPECT_EQ(resumed_count, 0);
    EXPECT_FALSE(first_resume.ready());

    // Drive io_context::run() without event_loop_runner_guard. Local completions
    // and resumes queued above must still drain and complete cleanly.
    asio::post(io, [&io] {
        asio::post(io, [&io] {
            io.stop();
        });
    });
    io.run();
    io.restart();

    EXPECT_TRUE(first_node.ran_);
    EXPECT_EQ(resumed_count, 1);
    ASSERT_TRUE(first_resume.ready());
    std::move(first_resume).take_value();

    // Re-entering event_loop_runner_guard must find the local completion lane healthy.
    local_completion_node second_node;
    auto second_resume = loop.submit(defer_resume_once(worker, resumed_count)).take_value();
    {
        const ruvia::event_loop_runner_guard runner(attachment);
        asio::post(io, [&] {
            ASSERT_TRUE(worker.enqueue_completion(second_node));
        });
        while (io.poll() != 0U) {
        }
    }
    EXPECT_TRUE(second_node.ran_);
    EXPECT_EQ(resumed_count, 2);
    ASSERT_TRUE(second_resume.ready());
    std::move(second_resume).take_value();

    attachment.request_stop();
    attachment.run();
}

namespace worker_queue_contract_tests {

template <template <typename> class wrapper_template>
struct accepts_single_type_template final {
    static constexpr bool value = std::is_object_v<wrapper_template<void()>>;
};

static_assert(accepts_single_type_template<ruvia::function_ref>::value);
static_assert(accepts_single_type_template<ruvia::move_only_function>::value);

template <typename signature_type>
concept owning_callable_signature = requires { sizeof(ruvia::move_only_function<signature_type>); };

struct member_reference final {
    int& operator()() && noexcept {
        return value_;
    }
    int value_{};
};

static_assert(!owning_callable_signature<int&() &&>);
using nothrow_consuming_reference = int&() && noexcept;
static_assert(!owning_callable_signature<nothrow_consuming_reference>);
static_assert(!ruvia::move_only_function_target<nothrow_consuming_reference, member_reference>);
static_assert(!ruvia::convertible_move_only_function_signature<int&() const, int&() &&>);
static_assert(owning_callable_signature<int&() &>);

}  // namespace worker_queue_contract_tests

TEST(Ruvia, function_ref_from_raw_null_normalization_and_move_only_function_void_and_adoption) {
    // from_raw(non_null_ptr, nullptr) normalizes target to nullptr and equals default empty ref.
    int dummy = 42;
    const auto normalized = ruvia::function_ref<void()>::from_raw(&dummy, nullptr);
    const ruvia::function_ref<void()> default_empty{};
    EXPECT_FALSE(static_cast<bool>(normalized));
    EXPECT_EQ(normalized.raw_target(), nullptr);
    EXPECT_EQ(normalized.raw_invoke(), nullptr);
    EXPECT_EQ(normalized, nullptr);
    EXPECT_EQ(normalized, default_empty);

    const auto normalized_const_noexcept = ruvia::function_ref<int() const noexcept>::from_raw(&dummy, nullptr);
    EXPECT_EQ(normalized_const_noexcept.raw_target(), nullptr);
    EXPECT_EQ(normalized_const_noexcept, ruvia::function_ref<int() const noexcept>{});
    static_assert(!std::is_constructible_v<ruvia::move_only_function<void()>, const ruvia::move_only_function<void() const>&>);

    // move_only_function<void(...)> accepts non-void return values and discards them immediately.
    int destroyed_count = 0;
    struct tracked_return final {
        int* destroyed_{};
        ~tracked_return() {
            if (destroyed_ != nullptr) {
                ++*destroyed_;
            }
        }
    };
    ruvia::move_only_function<void()> void_discarding([&destroyed_count]() -> tracked_return {
        return tracked_return{&destroyed_count};
    });
    ASSERT_TRUE(static_cast<bool>(void_discarding));
    void_discarding();
    EXPECT_EQ(destroyed_count, 1);

    ruvia::move_only_function<void(int) noexcept> void_noexcept_discarding([](int x) noexcept -> int {
        return x + 1;
    });
    void_noexcept_discarding(5);

    // Cross-signature move adoption is noexcept and steals heap targets without secondary allocation.
    static_assert(std::is_nothrow_constructible_v<ruvia::move_only_function<int()>, ruvia::move_only_function<int() noexcept>&&>);
    static_assert(std::is_nothrow_constructible_v<ruvia::move_only_function<void()>, ruvia::move_only_function<void() noexcept>&&>);

    struct large_heap_callable final {
        std::array<std::uint64_t, 16> padding_{};
        const large_heap_callable* self_address_{nullptr};

        [[nodiscard]] const large_heap_callable* operator()() noexcept {
            self_address_ = this;
            return this;
        }
    };
    static_assert(!ruvia::move_only_function_fits_inline<large_heap_callable>);

    ruvia::move_only_function<const large_heap_callable*() noexcept> strict_heap(large_heap_callable{});
    const auto* before_move_address = strict_heap();
    ASSERT_NE(before_move_address, nullptr);

    ruvia::move_only_function<const large_heap_callable*()> widened_heap(std::move(strict_heap));
    EXPECT_FALSE(static_cast<bool>(strict_heap));
    ASSERT_TRUE(static_cast<bool>(widened_heap));
    const auto* after_move_address = widened_heap();
    EXPECT_EQ(after_move_address, before_move_address);
}

TEST(Ruvia, worker_selection_hash_matches_fnv1a_64_vectors) {
    using namespace std::string_view_literals;

    EXPECT_EQ(ruvia::worker_selection_hash(""sv), 0xcbf29ce484222325ULL);
    EXPECT_EQ(ruvia::worker_selection_hash("a"sv), 0xaf63dc4c8601ec8cULL);
    EXPECT_EQ(ruvia::worker_selection_hash("foobar"sv), 0x85944171f73967e8ULL);
    EXPECT_NE(ruvia::worker_selection_hash("a\0b"sv), ruvia::worker_selection_hash("a\0c"sv));
}

TEST(Ruvia, asio_completion_delivers_abandoned_error_for_unbound_and_worker_bound_operations) {
    // Unbound async_asio reports asio_abandoned_completion when the foreign io_context drops the handler.
    {
        auto operation = ruvia::async_asio<int>([](auto handler) {
            asio::io_context dropped_io;
            asio::post(dropped_io, [h = std::move(handler)]() mutable {
                h(std::error_code{}, 99);
            });
        });
        bool resumed = false;
        struct resume_flag_frame final {
            static ruvia::task<void> make(bool& flag) {
                flag = true;
                co_return;
            }
        };
        // Handler was dropped inside initiate before await_suspend returns -> completes inline!
        EXPECT_FALSE(operation.await_suspend(std::noop_coroutine()));
        EXPECT_THROW((void)operation.await_resume(), ruvia::asio_abandoned_completion);
        static_cast<void>(resumed);
        static_cast<void>(sizeof(resume_flag_frame));
    }

    // Also test deferred abandonment after suspension for both unbound and worker-bound async_asio.
    {
        auto foreign_io = std::make_unique<asio::io_context>();
        auto operation = ruvia::async_asio<int>([&foreign_io](auto handler) {
            asio::post(*foreign_io, [h = std::move(handler)]() mutable {
                h(std::error_code{}, 7);
            });
        });
        ASSERT_TRUE(operation.await_suspend(std::noop_coroutine()));
        foreign_io.reset();
        EXPECT_THROW((void)operation.await_resume(), ruvia::asio_abandoned_completion);
    }

    {
        asio::io_context worker_io;
        ruvia::event_loop_attachment attachment(worker_io, {.queue_capacity_ = 8});
        const auto loop = attachment.loop();
        const auto worker = loop.worker();
        bool caught_abandoned = false;
        const auto exercise = [&]() -> ruvia::task<void> {
            auto foreign_io = std::make_unique<asio::io_context>();
            try {
                (void)co_await ruvia::async_asio<int>(worker, [&foreign_io](auto handler) {
                    asio::post(*foreign_io, [h = std::move(handler)]() mutable {
                        h(std::error_code{}, 7);
                    });
                    // Drop the foreign io_context after posting on another turn via timer/defer_cleanup.
                    foreign_io.reset();
                });
            } catch (const ruvia::asio_abandoned_completion&) {
                caught_abandoned = true;
            }
            attachment.request_stop();
        };
        auto root = loop.submit(exercise()).take_value();
        attachment.run();
        std::move(root).take_value();
        EXPECT_TRUE(caught_abandoned);
    }
}

TEST(RuviaDeathTest, asio_completion_terminates_when_initiate_throws_after_handing_off_handler) {
    const auto initiate_handoff_then_throw = [] {
        asio::io_context live_io;
        std::set_terminate([] {
            std::_Exit(EXIT_SUCCESS);
        });
        try {
            auto operation = ruvia::async_asio([&live_io](auto handler) {
                asio::post(live_io, [h = std::move(handler)]() mutable {
                    h(std::error_code{});
                });
                throw std::runtime_error("thrown after handing off completion handler");
            });
            (void)operation.await_suspend(std::noop_coroutine());
        } catch (const std::runtime_error&) {
        }
    };
    ASSERT_EXIT(
        {
            initiate_handoff_then_throw();
            std::_Exit(EXIT_FAILURE);
        },
        ::testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(Ruvia, slot_pool_accepts_value_worker_operation_timeout_and_typed_on_leave) {
    using pool_type = ruvia::slot_pool<core_public_surface_test::slot_driver::policy>;
    static_assert(!std::is_default_constructible_v<pool_type::acquire_awaiter>);
    static_assert(!std::is_constructible_v<pool_type::acquire_awaiter, pool_type&, ruvia::pool_lease_acquire_operation>);
    static_assert(!std::is_move_constructible_v<pool_type::lease_guard>);
    static_assert(!std::is_move_assignable_v<pool_type::lease_guard>);
    static_assert(!std::is_move_constructible_v<pool_type::cancellation_guard>);
    static_assert(!std::is_move_assignable_v<pool_type::cancellation_guard>);

    asio::io_context io;
    ruvia::event_loop_attachment attachment(io, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    core_public_surface_test::slot_driver driver;
    pool_type pool(driver, 1, loop.worker());
    EXPECT_EQ(pool.worker().id(), loop.worker().id());

    int leave_count = 0;
    bool timed_out_caught = false;
    struct leave_probe final {
        int* count_{};
        void on_leave() noexcept {
            ++*count_;
        }
    };

    const auto exercise = [&]() -> ruvia::task<void> {
        const auto first = pool.try_acquire();
        EXPECT_TRUE(first.has_value());
        leave_probe probe{&leave_count};
        auto waiter = pool.acquire(ruvia::operation_deadline{}, ruvia::operation_timeout(std::chrono::milliseconds(3)), {});
        waiter.set_on_leave<&leave_probe::on_leave>(probe);
        try {
            (void)co_await std::move(waiter);
        } catch (const std::runtime_error&) {
            timed_out_caught = true;
        }
        pool.release(*first);
        attachment.request_stop();
    };
    auto root = loop.submit(exercise()).take_value();
    attachment.run();
    std::move(root).take_value();
    EXPECT_TRUE(timed_out_caught);
    EXPECT_EQ(leave_count, 1);
}

TEST(Ruvia, slot_pool_release_clears_armed_deadline_before_reacquiring_slot) {
    using pool_type = ruvia::slot_pool<core_public_surface_test::slot_driver::policy>;
    asio::io_context io;
    ruvia::event_loop_attachment attachment(io, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    core_public_surface_test::slot_driver driver;
    pool_type pool(driver, 1, loop.worker());

    const auto run = [&]() -> ruvia::task<void> {
        const auto first = pool.try_acquire();
        EXPECT_TRUE(first.has_value());
        if (first.has_value()) {
            EXPECT_TRUE(pool.arm_deadline(*first, std::chrono::steady_clock::now() + std::chrono::milliseconds(15), core_public_surface_test::slot_driver::deadline_kind::io));
            pool.release(*first);
        }
        const auto second = pool.try_acquire();
        EXPECT_TRUE(second.has_value());
        (void)co_await ruvia::sleep_for(loop.worker(), std::chrono::milliseconds(35));
        EXPECT_FALSE(driver.expired_slot_.has_value());
        if (second.has_value()) {
            pool.release(*second);
        }
        attachment.request_stop();
    };
    auto root = loop.submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
}
