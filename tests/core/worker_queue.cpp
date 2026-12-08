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
#include "ruvia/delivery_result.h"
#include "ruvia/event_loop.h"
#include "ruvia/failure_report.h"
#include "ruvia/function_ref.h"
#include "ruvia/move_only_function.h"
#include "ruvia/operation_interrupt.h"
#include "ruvia/slot_pool.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/worker_cancellation.h"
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
    context.poll();
    EXPECT_TRUE(first_ran);
    EXPECT_EQ(destructions, 0u);

    context.restart();
    ASSERT_EQ(worker.post_payload(std::move(retained), wrap), ruvia::post_status::accepted);
    context.poll();
    EXPECT_EQ(wraps, 1u);
    EXPECT_EQ(received, 17);
    EXPECT_EQ(destructions, 1u);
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
    context.poll();
    EXPECT_FALSE(worker.valid());
    const std::vector<std::string_view> expected{
        "first", "sibling", "completion while full", "reentrant", "reentrant sibling", "stop", "drained after stop", "completion after stop"
    };
    EXPECT_EQ(calls, expected);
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
            .failure_ = [&](std::exception_ptr failure) {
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
            .failure_ = [&](std::exception_ptr failure) {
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
    context.poll();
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

TEST(Ruvia, noexcept_function_preserves_mutable_target_through_const_owner) {
    using fn_type = ruvia::move_only_function<int() noexcept>;
    const auto throwing = [] {
        return 0;
    };
    static_assert(!std::is_constructible_v<fn_type, decltype(throwing)>);
    static_assert(std::is_nothrow_invocable_r_v<int, const fn_type&>);

    fn_type source([count = std::make_unique<int>(4)]() mutable noexcept {
        return ++*count;
    });
    const fn_type destination(std::move(source));
    EXPECT_FALSE(source);
    EXPECT_EQ(destination(), 5);
    EXPECT_EQ(destination(), 6);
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

ruvia::task<bool> verify_core_public_primitives(ruvia::event_loop loop) {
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

    // Public operation_interrupt + operation_lane_lease.
    bool active = false;
    auto lane = ruvia::claim_operation_lane(active, "busy");
    bool interrupted_flag = false;
    ruvia::operation_interrupt_source source;
    ruvia::stop_source op_stop;
    {
        ruvia::operation_interrupt interrupt(source, current, {.stop_token_ = op_stop.token()}, &interrupted_flag, [](void* raw) noexcept {
            *static_cast<bool*>(raw) = true;
        }, "custom io");
        op_stop.request_stop();
        if (!interrupted_flag || interrupt.cause() != ruvia::operation_interrupt_cause::cancelled) {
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
    // 1 move into operator() parameter, 0 extra moves through the thunk.
    EXPECT_EQ(view(move_counted(4)), 41);

    constexpr auto fn_view = ruvia::function_ref<int(int) noexcept>::from_function<&double_value>();
    EXPECT_EQ(fn_view(9), 18);

    const ruvia::move_only_function<int()> empty_owner{};
    const ruvia::function_ref<int()> empty_ref(empty_owner);
    EXPECT_FALSE(static_cast<bool>(empty_ref));
    EXPECT_EQ(empty_ref, nullptr);
}

TEST(RuviaDeathTest, asio_completion_terminates_when_destroyed_in_flight) {
    const auto destroy_pending_operation = [] {
        asio::io_context io;
        auto operation = ruvia::async_asio([&io](auto handler) {
            asio::post(io, [handler] {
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
        asio::post(io, [handler] {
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

    ruvia::event_loop_pool loops({.loop_count_ = 1, .queue_capacity_ = 16});
    loops.start();
    const auto loop = loops.loop(0);

    // event_loop::submit accepts value types with potentially-throwing move constructors.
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
    ruvia::operation_interrupt_source stopping_source;
    std::optional<ruvia::operation_interrupt> stopping;
    asio::post(io, [&] {
        const auto current = ruvia::worker_ref::current();
        matched_inside_raw_run = current.valid() && current.id() == worker.id() && worker.is_current();
        ruvia::operation_interrupt_source expired_source;
        const ruvia::operation_options past_deadline{.timeout_ = ruvia::operation_timeout(std::chrono::steady_clock::now() - std::chrono::milliseconds(1))};
        try {
            bool unused = false;
            ruvia::operation_interrupt expired(expired_source, worker, past_deadline, &unused, [](void*) noexcept {}, "past deadline");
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
            stopping_cancelled = stopping_fired && stopping->cause() == ruvia::operation_interrupt_cause::cancelled;
            stopping.reset();
            const ruvia::operation_options after_deadline{.timeout_ = ruvia::operation_timeout(std::chrono::steady_clock::now() + std::chrono::hours(1))};
            try {
                ruvia::operation_interrupt_source after_source;
                bool unused = false;
                ruvia::operation_interrupt after_stop(after_source, worker, after_deadline, &unused, [](void*) noexcept {}, "stopped timer queue");
            } catch (const std::system_error& error) {
                post_stop_rejected = error.code() == std::errc::operation_canceled;
            }
        });
    });
    io.run();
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

    bool invalid_size_rejected = false;
    bool all_slots_acquired = false;
    bool targeted_cancel_ok = false;
    bool stale_and_oob_ignored = false;
    bool closed_refuses_acquire = false;

    asio::post(io, [&] {
        slot_driver owner;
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
    owner_context.poll();

    asio::post(other_context, [&] {
        EXPECT_TRUE(other_loop.worker().is_current());
        EXPECT_THROW((void)pool_type::cancellation_guard(pool, slot, stop.token()), std::logic_error);
        other_attachment.request_stop();
    });
    other_context.run();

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
    owner_context.run();
}

TEST(Ruvia, worker_dispatcher_bounded_drain_yields_and_asio_context_interop) {
    ruvia::event_loop empty_loop;
    EXPECT_THROW(static_cast<void>(ruvia::asio_context(empty_loop)), std::logic_error);
    EXPECT_THROW(static_cast<void>(ruvia::asio_executor(empty_loop)), std::logic_error);

    ruvia::event_loop_pool loops({.loop_count_ = 1, .queue_capacity_ = 512});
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
    const ruvia::stop_token& token,
    bool& armed_twice_rejected,
    bool& zero_id_rejected_on_worker) {
    using target_type = ruvia::worker_cancellation_target<noop_cancelable>;
    std::uint64_t on_worker_identity = 0;
    ruvia::worker_cancellation_registration<target_type> registration(target, on_worker_identity);
    registration.arm(token);
    try {
        registration.arm(token);
    } catch (const std::logic_error&) {
        armed_twice_rejected = true;
    }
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
