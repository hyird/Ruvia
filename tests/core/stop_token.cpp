#include "ruvia/stop_token.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <future>
#include <initializer_list>
#include <latch>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <asio/bind_allocator.hpp>
#include <asio/bind_executor.hpp>
#include <asio/error.hpp>
#include <asio/io_context.hpp>
#include <gtest/gtest.h>

#include "ruvia/asio_bridge.h"
#include "ruvia/event_loop.h"
#include "ruvia/failure_report.h"
#include "ruvia/move_only_function.h"
#include "ruvia/operation_options.h"
#include "ruvia/task.h"
#include "ruvia/worker_runtime.h"

namespace {

struct callback_retirement_state final {
    ruvia::stop_registration* registration_;
    const void* marked_source_{nullptr};
    bool mark_next_move_{false};
    bool reset_requested_{false};
    bool payload_valid_{false};
    int calls_{0};
    int source_destructions_{0};
    int payload_destructions_{0};
};

struct callback_payload final {
    explicit callback_payload(callback_retirement_state& state) noexcept :
        state_(state) {}
    ~callback_payload() {
        ++state_.payload_destructions_;
    }

    callback_retirement_state& state_;
    int value_{42};
};

class reset_registration_when_source_retires final {
public:
    explicit reset_registration_when_source_retires(callback_retirement_state& state) :
        state_(&state),
        payload_(std::make_unique<callback_payload>(state)) {}
    reset_registration_when_source_retires(const reset_registration_when_source_retires&) = delete;
    reset_registration_when_source_retires& operator=(const reset_registration_when_source_retires&) = delete;
    reset_registration_when_source_retires(reset_registration_when_source_retires&& other) noexcept :
        state_(other.state_),
        payload_(std::move(other.payload_)) {
        if (std::exchange(state_->mark_next_move_, false)) {
            state_->marked_source_ = std::addressof(other);
        }
    }
    ~reset_registration_when_source_retires() {
        auto* const state = state_;
        if (state->marked_source_ == this) {
            ++state->source_destructions_;
            request_reset(*state);
        }
    }

    void operator()() const noexcept {
        ++state_->calls_;
        state_->payload_valid_ = payload_ != nullptr && payload_->value_ == 42;
        // A wrapper may transfer an allocated callable without moving its
        // target; self-reset remains exercised for that ownership strategy.
        request_reset(*state_);
    }

private:
    static void request_reset(callback_retirement_state& state) noexcept {
        if (!std::exchange(state.reset_requested_, true)) {
            state.registration_->reset();
        }
    }

    callback_retirement_state* state_;
    std::unique_ptr<callback_payload> payload_;
};

}  // namespace

TEST(Ruvia, stop_registration_self_reset_retires_each_callback_target_once) {
    ruvia::stop_source source;
    ruvia::move_only_function<void()> empty_fn;
    EXPECT_TRUE(empty_fn == nullptr);
    EXPECT_TRUE(nullptr == empty_fn);
    ruvia::move_only_function<void()> valid_fn{[] {}};
    EXPECT_TRUE(valid_fn != nullptr);
    EXPECT_TRUE(nullptr != valid_fn);
    ruvia::stop_registration registration;
    callback_retirement_state state{&registration};
    source.token().register_callback(registration, reset_registration_when_source_retires(state));
    state.mark_next_move_ = true;
    source.request_stop();
    const bool unregistered = !registration.registered();
    registration.reset();

    EXPECT_TRUE(unregistered);
    EXPECT_TRUE(state.reset_requested_);
    EXPECT_EQ(state.calls_, 1);
    EXPECT_TRUE(state.payload_valid_);
    EXPECT_EQ(state.source_destructions_, state.marked_source_ == nullptr ? 0 : 1);
    EXPECT_EQ(state.payload_destructions_, 1);
}

namespace {

struct reset_registration_move_state final {
    ruvia::stop_source* source_;
    ruvia::stop_registration* registration_;
    std::atomic_int* moves_;
    std::atomic_int* calls_;
    int stop_on_move_;
    std::atomic_bool* registration_paused_;
    std::atomic_bool* stop_completed_;
};

class reset_registration_on_move final {
public:
    explicit reset_registration_on_move(reset_registration_move_state& state_value) noexcept :
        state_(&state_value) {}

    reset_registration_on_move(const reset_registration_on_move&) = delete;
    reset_registration_on_move& operator=(const reset_registration_on_move&) = delete;

    reset_registration_on_move(reset_registration_on_move&& other) noexcept :
        state_(other.state_) {
        const int move = state_->moves_->fetch_add(1, std::memory_order_relaxed) + 1;
        if (move != state_->stop_on_move_) {
            return;
        }
        if (state_->registration_paused_ == nullptr) {
            state_->source_->request_stop();
            return;
        }
        state_->registration_paused_->store(true, std::memory_order_release);
        while (!state_->stop_completed_->load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
    }

    void operator()() const noexcept {
        state_->calls_->fetch_add(1, std::memory_order_relaxed);
        state_->registration_->reset();
    }

private:
    reset_registration_move_state* state_;
};

// Moving an inline callable into stop_callback_node is the second move. Firing
// there puts stop_requested() after register_callback()'s preflight check but
// before the intrusive node finishes construction.
constexpr int move_into_callback_state = 2;

}  // namespace

TEST(Ruvia, stop_token_registration_runs_once) {
    ruvia::stop_source source;
    std::atomic_int calls{0};
    ruvia::stop_registration registration;
    source.token().register_callback(registration, [&]() noexcept {
        EXPECT_FALSE(registration.registered());
        calls.fetch_add(1, std::memory_order_relaxed);
    });
    EXPECT_TRUE(registration.registered());
    source.request_stop();
    EXPECT_FALSE(registration.registered());
    source.request_stop();
    EXPECT_EQ(calls.load(std::memory_order_relaxed), 1);

    ruvia::stop_source next_source;
    next_source.token().register_callback(registration, [&calls]() noexcept {
        calls.fetch_add(1, std::memory_order_relaxed);
    });
    EXPECT_TRUE(registration.registered());
    next_source.request_stop();
    EXPECT_FALSE(registration.registered());
    EXPECT_EQ(calls.load(std::memory_order_relaxed), 2);
}

TEST(Ruvia, stop_token_late_registration_runs_once_after_source_teardown) {
    ruvia::stop_token token;
    {
        ruvia::stop_source source;
        token = source.token();
        source.request_stop();
    }

    int calls = 0;
    auto payload = std::make_shared<int>(42);
    const std::weak_ptr<int> retained = payload;
    {
        auto registration = token.register_callback([&calls, owned = std::move(payload)]() noexcept {
            ASSERT_TRUE(owned);
            EXPECT_EQ(*owned, 42);
            ++calls;
        });
        EXPECT_EQ(calls, 1);
        EXPECT_FALSE(registration.registered());
    }
    EXPECT_EQ(calls, 1);
    EXPECT_TRUE(retained.expired());
}

TEST(Ruvia, stop_token_registration_reuse_replaces_previous_callback) {
    ruvia::stop_source source;
    int first_calls = 0;
    int second_calls = 0;
    ruvia::stop_registration registration;
    source.token().register_callback(registration, [&first_calls]() noexcept {
        ++first_calls;
    });
    source.token().register_callback(registration, [&second_calls]() noexcept {
        ++second_calls;
    });
    EXPECT_TRUE(registration.registered());
    source.request_stop();
    EXPECT_EQ(first_calls, 0);
    EXPECT_EQ(second_calls, 1);
}

TEST(Ruvia, stop_token_rearms_registration_detached_between_live_callbacks) {
    ruvia::stop_source first;
    ruvia::stop_source second;
    auto token = first.token();
    int older_calls = 0;
    int newer_calls = 0;
    int rearmed_calls = 0;

    auto older = token.register_callback([&]() noexcept {
        ++older_calls;
    });
    ruvia::stop_registration registration;
    token.register_callback(registration, []() noexcept {
        ADD_FAILURE() << "a detached callback must not run";
    });
    const auto moved = std::move(token);
    auto newer = moved.register_callback([&]() noexcept {
        ++newer_calls;
    });

    registration.reset();
    second.token().register_callback(registration, [&]() noexcept {
        ++rearmed_calls;
    });
    first.request_stop();
    EXPECT_EQ(older_calls, 1);
    EXPECT_EQ(newer_calls, 1);
    EXPECT_EQ(rearmed_calls, 0);
    EXPECT_TRUE(registration.registered());

    second.request_stop();
    first.request_stop();
    second.request_stop();
    EXPECT_EQ(older_calls, 1);
    EXPECT_EQ(newer_calls, 1);
    EXPECT_EQ(rearmed_calls, 1);
    EXPECT_FALSE(registration.registered());
}

TEST(Ruvia, stop_token_worker_unregisters_and_rearms_across_independent_sources) {
    asio::io_context context;
    ruvia::event_loop_attachment attachment(context);
    const auto loop = attachment.loop();
    const auto& worker = loop.worker();

    struct stop_on_retirement final {
        ruvia::stop_source& source_;

        ~stop_on_retirement() {
            source_.request_stop();
        }
    };

    const auto posted = worker.post([&] {
        ruvia::stop_source first;
        ruvia::stop_source second;
        int first_calls = 0;
        int second_calls = 0;
        int rearmed_calls = 0;
        auto first_subscriber = first.token().register_callback([&]() noexcept {
            EXPECT_TRUE(worker.is_current());
            ++first_calls;
        });
        auto second_subscriber = second.token().register_callback([&]() noexcept {
            EXPECT_TRUE(worker.is_current());
            ++second_calls;
        });
        ruvia::stop_registration registration;
        auto retirement = std::make_unique<stop_on_retirement>(first);
        first.token().register_callback(registration, [retirement = std::move(retirement)]() noexcept {
            ADD_FAILURE() << "reset must unlink the callback before destroying its captures";
        });

        registration.reset();
        EXPECT_FALSE(registration.registered());
        EXPECT_TRUE(first.stop_requested());
        EXPECT_EQ(first_calls, 1);
        EXPECT_FALSE(second.stop_requested());
        EXPECT_TRUE(second_subscriber.registered());
        EXPECT_EQ(second_calls, 0);

        second.token().register_callback(registration, [&]() noexcept {
            EXPECT_TRUE(worker.is_current());
            ++rearmed_calls;
        });
        EXPECT_TRUE(registration.registered());

        int late_calls = 0;
        auto late = first.token().register_callback([&]() noexcept {
            EXPECT_TRUE(worker.is_current());
            ++late_calls;
        });
        EXPECT_EQ(late_calls, 1);
        EXPECT_FALSE(late.registered());
        EXPECT_EQ(rearmed_calls, 0);

        first.request_stop();
        second.request_stop();
        second.request_stop();
        EXPECT_EQ(first_calls, 1);
        EXPECT_EQ(late_calls, 1);
        EXPECT_EQ(second_calls, 1);
        EXPECT_EQ(rearmed_calls, 1);
        EXPECT_FALSE(second_subscriber.registered());
        EXPECT_FALSE(registration.registered());
        attachment.request_stop();
    });
    ASSERT_TRUE(posted.accepted());
    attachment.run();
}

TEST(Ruvia, stop_token_replacement_preserves_entry_state_when_retirement_clears_token) {
    struct clear_token final {
        clear_token(ruvia::stop_token& token, ruvia::stop_source* source) noexcept :
            token_(token),
            source_(source) {}
        ~clear_token() {
            token_ = {};
            if (source_ != nullptr) {
                source_->request_stop();
            }
        }
        ruvia::stop_token& token_;
        ruvia::stop_source* source_;
    };
    for (const bool stop_during_retirement : {false, true}) {
        int calls = 0;
        ruvia::stop_source source;
        auto token = source.token();
        ruvia::stop_registration registration;
        auto payload = std::make_unique<clear_token>(token, stop_during_retirement ? &source : nullptr);
        token.register_callback(registration, [owned = std::move(payload)]() noexcept {});

        token.register_callback(registration, [&calls]() noexcept {
            ++calls;
        });
        EXPECT_TRUE(!token.has_state());
        EXPECT_EQ(registration.registered(), !stop_during_retirement);
        EXPECT_EQ(calls, static_cast<int>(stop_during_retirement));
        source.request_stop();
        source.request_stop();
        EXPECT_EQ(calls, 1);
    }
}

TEST(Ruvia, stop_token_replacement_survives_token_destruction) {
    struct destroy_token final {
        explicit destroy_token(std::unique_ptr<ruvia::stop_token>& owner) noexcept :
            owner_(owner) {}
        ~destroy_token() {
            owner_.reset();
        }
        std::unique_ptr<ruvia::stop_token>& owner_;
    };
    int calls = 0;
    ruvia::stop_source source;
    auto token = std::make_unique<ruvia::stop_token>(source.token());
    ruvia::stop_registration registration;
    auto payload = std::make_unique<destroy_token>(token);
    token->register_callback(registration, [owned = std::move(payload)]() noexcept {});

    token->register_callback(registration, [&calls]() noexcept {
        ++calls;
    });
    EXPECT_TRUE(!token);
    EXPECT_TRUE(registration.registered());
    source.request_stop();
    source.request_stop();
    EXPECT_EQ(calls, 1);
}

TEST(Ruvia, stop_token_registration_can_reset_during_synchronous_construction_callback) {
    ruvia::stop_source first;
    ruvia::stop_source second;
    ruvia::stop_registration registration;
    std::atomic_int moves{0};
    std::atomic_int calls{0};

    ruvia::stop_group group{first.token(), second.token()};
    auto token = group.token();
    reset_registration_move_state state_value{&first, &registration, &moves, &calls, move_into_callback_state, nullptr, nullptr};
    token.register_callback(registration, reset_registration_on_move(state_value));

    EXPECT_TRUE(first.stop_requested());
    EXPECT_TRUE(!registration.registered());
    EXPECT_EQ(calls.load(std::memory_order_relaxed), 1);
    second.request_stop();
    EXPECT_EQ(calls.load(std::memory_order_relaxed), 1);
}

TEST(Ruvia, stop_token_registration_discards_callback_if_source_retires_during_construction) {
    struct source_state final {
        std::optional<ruvia::stop_source> source_{std::in_place};
        int moves_{0};
    } state;
    const auto token = state.source_->token();
    struct retire_source_on_move final {
        source_state& state_;
        std::shared_ptr<int> payload_;

        retire_source_on_move(source_state& state, std::shared_ptr<int> payload) noexcept :
            state_(state),
            payload_(std::move(payload)) {}

        retire_source_on_move(retire_source_on_move&& other) noexcept :
            state_(other.state_),
            payload_(std::move(other.payload_)) {
            if (++state_.moves_ == move_into_callback_state) {
                state_.source_.reset();
            }
        }

        void operator()() const noexcept {
            ADD_FAILURE() << "retiring an unstopped source must not invoke the callback";
        }
    };

    ruvia::stop_registration registration;
    auto payload = std::make_shared<int>(42);
    const std::weak_ptr<int> retained = payload;
    token.register_callback(registration, retire_source_on_move(state, std::move(payload)));
    EXPECT_FALSE(token.stoppable());
    EXPECT_FALSE(registration.registered());
    EXPECT_TRUE(retained.expired());

    state.source_.emplace();
    bool called = false;
    state.source_->token().register_callback(registration, [&called]() noexcept {
        called = true;
    });
    state.source_->request_stop();
    EXPECT_TRUE(called);
}

TEST(Ruvia, stop_token_registration_can_reset_when_stop_races_with_callback_construction) {
    ruvia::stop_source first;
    ruvia::stop_source second;
    ruvia::stop_registration registration;
    std::atomic_int moves{0};
    std::atomic_int calls{0};
    std::atomic_bool registration_paused{false};
    std::atomic_bool stop_completed{false};

    std::thread stopper([&] {
        while (!registration_paused.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        first.request_stop();
        stop_completed.store(true, std::memory_order_release);
    });

    ruvia::stop_group group{first.token(), second.token()};
    auto token = group.token();
    reset_registration_move_state state_value{&first, &registration, &moves, &calls, move_into_callback_state, &registration_paused, &stop_completed};
    token.register_callback(registration, reset_registration_on_move(state_value));
    stopper.join();

    EXPECT_TRUE(first.stop_requested());
    EXPECT_TRUE(!registration.registered());
    EXPECT_EQ(calls.load(std::memory_order_relaxed), 1);
    second.request_stop();
    EXPECT_EQ(calls.load(std::memory_order_relaxed), 1);
}

TEST(Ruvia, combined_stop_registration_reuses_storage_after_token_dies) {
    ruvia::stop_source first;
    ruvia::stop_source second;
    int calls = 0;
    ruvia::stop_registration registration;
    ruvia::stop_group group{first.token(), second.token()};
    group.token().register_callback(registration, [&calls]() noexcept {
        ++calls;
    });
    EXPECT_TRUE(registration.registered());
    first.request_stop();
    second.request_stop();
    EXPECT_EQ(calls, 1);
}

TEST(Ruvia, stop_group_propagates_nested_sources) {
    ruvia::stop_source first;
    ruvia::stop_source second;
    ruvia::stop_source third;
    ruvia::stop_group inner{first.token(), second.token()};
    ruvia::stop_group outer{inner.token(), third.token()};
    auto nested = outer.token();
    int calls = 0;
    ruvia::stop_registration registration;
    nested.register_callback(registration, [&calls]() noexcept {
        ++calls;
    });
    third.request_stop();
    first.request_stop();
    EXPECT_TRUE(nested.stop_requested());
    EXPECT_EQ(calls, 1);
}

TEST(Ruvia, stop_group_replacement_observes_stop_requested_during_unsubscribe_on_worker) {
    asio::io_context context;
    ruvia::event_loop_attachment attachment(context);
    const auto loop = attachment.loop();
    const auto& worker = loop.worker();
    ruvia::stop_source upstream;
    ruvia::stop_source inner_alternate;
    ruvia::stop_source outer_alternate;
    ruvia::stop_group inner{upstream.token(), inner_alternate.token()};
    ruvia::stop_group outer{inner.token(), outer_alternate.token()};
    const auto precursor = inner.token();
    const auto token = outer.token();

    struct stop_on_retirement final {
        ruvia::stop_source& upstream_;

        ~stop_on_retirement() {
            upstream_.request_stop();
        }
    };

    const auto posted = worker.post([&] {
        int subscriber_calls = 0;
        auto subscriber = token.register_callback([&]() noexcept {
            EXPECT_TRUE(worker.is_current());
            EXPECT_TRUE(upstream.stop_requested());
            EXPECT_TRUE(precursor.stop_requested());
            EXPECT_TRUE(token.stop_requested());
            EXPECT_FALSE(inner_alternate.stop_requested());
            EXPECT_FALSE(outer_alternate.stop_requested());
            ++subscriber_calls;
        });
        int replacement_calls = 0;
        ruvia::stop_registration registration;
        auto retirement = std::make_unique<stop_on_retirement>(upstream);
        token.register_callback(registration, [retirement = std::move(retirement)]() noexcept {
            ADD_FAILURE() << "unsubscribe must remove the old callback before retiring its captures";
        });

        // Retiring the old callback cancels the entire chain before the new
        // callback is registered. The new callback must run before this returns.
        token.register_callback(registration, [&]() noexcept {
            EXPECT_TRUE(worker.is_current());
            EXPECT_EQ(subscriber_calls, 1);
            ++replacement_calls;
        });
        EXPECT_FALSE(subscriber.registered());
        EXPECT_FALSE(registration.registered());
        EXPECT_EQ(replacement_calls, 1);

        inner_alternate.request_stop();
        outer_alternate.request_stop();
        EXPECT_EQ(subscriber_calls, 1);
        EXPECT_EQ(replacement_calls, 1);
        attachment.request_stop();
    });
    ASSERT_TRUE(posted.accepted());
    attachment.run();
}

TEST(Ruvia, stop_group_worker_can_replace_pending_subscriber_during_foreign_stop) {
    asio::io_context context;
    ruvia::event_loop_attachment attachment(context);
    const auto loop = attachment.loop();
    const auto& worker = loop.worker();
    ruvia::stop_source upstream;
    ruvia::stop_source alternate;
    ruvia::stop_group group{upstream.token(), alternate.token()};
    const auto token = group.token();

    std::barrier callback_entered(2);
    std::barrier finish_callback(2);
    std::optional<std::size_t> running;
    std::array<int, 2> original_calls{};
    std::array<ruvia::stop_registration, 2> subscribers;
    const auto subscribe = [&](std::size_t index) {
        token.register_callback(subscribers[index], [&, index]() noexcept {
            ++original_calls[index];
            // Either subscriber may run first. Pause that one, not a
            // particular position in the cancellation list.
            if (!running) {
                running = index;
                callback_entered.arrive_and_wait();
                finish_callback.arrive_and_wait();
            }
        });
    };
    subscribe(0);
    subscribe(1);

    int replacement_calls = 0;
    const auto posted = worker.post([&] {
        callback_entered.arrive_and_wait();
        if (running) {
            EXPECT_TRUE(upstream.stop_requested());
            EXPECT_TRUE(token.stop_requested());
            EXPECT_FALSE(subscribers[*running].registered());
            auto& pending = subscribers[1 - *running];
            pending.reset();
            token.register_callback(pending, [&]() noexcept {
                EXPECT_TRUE(worker.is_current());
                ++replacement_calls;
            });
            EXPECT_EQ(replacement_calls, 1);
            EXPECT_FALSE(pending.registered());
        }
        finish_callback.arrive_and_wait();
        attachment.request_stop();
    });
    ASSERT_TRUE(posted.accepted());
    std::thread stopper([&] {
        upstream.request_stop();
        if (!running) {
            callback_entered.arrive_and_drop();
            finish_callback.arrive_and_drop();
        }
    });
    attachment.run();
    stopper.join();

    alternate.request_stop();
    ASSERT_TRUE(running.has_value());
    EXPECT_EQ(original_calls[*running], 1);
    EXPECT_EQ(original_calls[1 - *running], 0);
    EXPECT_EQ(replacement_calls, 1);
}

TEST(Ruvia, stop_group_callback_can_rebind_registration_to_another_group) {
    ruvia::stop_source first;
    ruvia::stop_source second;
    ruvia::stop_source shared;
    ruvia::stop_group original{first.token(), shared.token()};
    ruvia::stop_group replacement{second.token(), shared.token()};
    ruvia::stop_registration registration;
    int original_calls = 0;
    int replacement_calls = 0;

    original.token().register_callback(registration, [&]() noexcept {
        ++original_calls;
        replacement.token().register_callback(registration, [&]() noexcept {
            ++replacement_calls;
        });
    });
    first.request_stop();
    EXPECT_TRUE(registration.registered());
    EXPECT_EQ(original_calls, 1);
    EXPECT_EQ(replacement_calls, 0);

    shared.request_stop();
    second.request_stop();
    EXPECT_FALSE(registration.registered());
    EXPECT_EQ(original_calls, 1);
    EXPECT_EQ(replacement_calls, 1);
}

TEST(Ruvia, stop_group_concurrent_parents_notify_each_registration_once) {
    ruvia::stop_source first;
    ruvia::stop_source second;
    ruvia::stop_source third;
    ruvia::stop_group inner{first.token(), second.token()};
    ruvia::stop_group outer{first.token(), inner.token(), third.token()};
    const auto token = outer.token();
    std::atomic_int calls{0};
    int removed_calls = 0;
    auto removed = token.register_callback([&]() noexcept {
        ++removed_calls;
    });
    auto kept = token.register_callback([&]() noexcept {
        ++calls;
    });
    removed.reset();
    std::barrier start{3};
    const auto request = [&](ruvia::stop_source& source) {
        start.arrive_and_wait();
        source.request_stop();
    };
    std::thread a([&] {
        request(first);
    });
    std::thread b([&] {
        request(second);
    });
    request(third);
    a.join();
    b.join();

    EXPECT_TRUE(token.stop_requested());
    EXPECT_FALSE(kept.registered());
    EXPECT_EQ(calls.load(), 1);
    EXPECT_EQ(removed_calls, 0);
}

TEST(Ruvia, stop_group_supports_many_parents_and_merges_duplicate_notifications) {
    for (std::size_t selected = 0; selected != 8; ++selected) {
        std::array<ruvia::stop_source, 8> sources;
        std::array<ruvia::stop_token, 12> tokens;
        for (std::size_t index = 0; index != sources.size(); ++index) {
            tokens[index + 2] = sources[index].token();
        }
        tokens[1] = tokens[2];
        tokens[10] = tokens[3];
        tokens[11] = tokens[6];
        ruvia::stop_group group{tokens};
        int calls = 0;
        auto registration = group.token().register_callback([&calls]() noexcept {
            ++calls;
        });
        sources[selected].request_stop();
        EXPECT_EQ(calls, 1);
        for (auto& source : sources) {
            source.request_stop();
        }
        EXPECT_EQ(calls, 1);
    }
}

TEST(Ruvia, stop_group_keeps_distinct_parents_across_growth_and_late_cancellation) {
    std::array<ruvia::stop_source, 160> sources;
    std::vector<ruvia::stop_token> parents;
    for (const auto& source : sources) {
        parents.push_back(source.token());
        parents.push_back(sources.front().token());
        parents.emplace_back();
    }
    const auto last = sources.back().token();
    ruvia::stop_group group(parents);
    parents.clear();
    int calls = 0;
    auto registration = group.token().register_callback([&calls]() noexcept {
        ++calls;
    });
    EXPECT_TRUE(sources.back().request_stop());
    EXPECT_EQ(calls, 1);
    for (const auto& source : sources) {
        parents.push_back(source.token());
    }
    const ruvia::stop_group stopped(parents);
    EXPECT_EQ(stopped.token(), last);
    EXPECT_TRUE(sources.front().request_stop());
    EXPECT_EQ(calls, 1);
}

TEST(Ruvia, stop_group_forwarding_coexists_with_rebound_callbacks_and_nested_teardown) {
    ruvia::stop_source initial;
    ruvia::stop_source parent;
    ruvia::stop_source sibling;
    ruvia::stop_source extra;
    std::optional<ruvia::stop_group> group(std::in_place, std::initializer_list<ruvia::stop_token>{sibling.token(), extra.token(), parent.token()});
    std::optional<ruvia::stop_registration> downstream(std::in_place);
    int forwarded = 0;
    group->token().register_callback(*downstream, [&group, &downstream, &forwarded]() noexcept {
        group.reset();
        downstream.reset();
        ++forwarded;
    });
    int direct = 0;
    auto registration = initial.token().register_callback([]() noexcept {
        ADD_FAILURE() << "the old registration was replaced";
    });
    parent.token().register_callback(registration, [&direct]() noexcept {
        ++direct;
    });
    ruvia::stop_token detached;
    {
        const ruvia::stop_group removed{parent.token(), sibling.token()};
        detached = removed.token();
    }
    EXPECT_TRUE(parent.request_stop());
    EXPECT_FALSE(detached.stop_requested());
    EXPECT_FALSE(group);
    EXPECT_TRUE(initial.request_stop());
    EXPECT_TRUE(sibling.request_stop());
    EXPECT_TRUE(extra.request_stop());
    EXPECT_EQ(direct, 1);
    EXPECT_EQ(forwarded, 1);
}

TEST(Ruvia, combined_stop_token_handles_single_and_pre_stopped_inputs) {
    ruvia::stop_source source;
    ruvia::stop_group single_group{{}, source.token(), source.token()};
    auto single = single_group.token();
    EXPECT_TRUE(single == source.token());
    source.request_stop();
    EXPECT_TRUE(single.stop_requested());

    ruvia::stop_source stopped;
    ruvia::stop_source idle;
    stopped.request_stop();
    ruvia::stop_group group{stopped.token(), idle.token()};
    auto combined = group.token();
    EXPECT_TRUE(combined == stopped.token());
    EXPECT_TRUE(combined.stop_requested());
}

TEST(Ruvia, stop_group_rebinding_to_a_pre_stopped_parent_runs_immediately) {
    ruvia::stop_source first;
    ruvia::stop_source second;
    ruvia::stop_source third;
    ruvia::stop_source stopped;
    ruvia::stop_group live{first.token(), second.token(), third.token()};
    stopped.request_stop();
    ruvia::stop_group already_stopped{first.token(), second.token(), third.token(), stopped.token()};
    EXPECT_EQ(already_stopped.token(), stopped.token());
    ruvia::stop_registration registration;
    int live_calls = 0;
    int stopped_calls = 0;

    live.token().register_callback(registration, [&]() noexcept {
        ++live_calls;
    });
    already_stopped.token().register_callback(registration, [&]() noexcept {
        ++stopped_calls;
    });
    EXPECT_FALSE(registration.registered());
    EXPECT_EQ(stopped_calls, 1);

    first.request_stop();
    second.request_stop();
    third.request_stop();
    stopped.request_stop();
    EXPECT_EQ(live_calls, 0);
    EXPECT_EQ(stopped_calls, 1);
}

TEST(Ruvia, combined_stop_token_observes_later_sources_after_earlier_source_dies) {
    std::optional<ruvia::stop_source> first(std::in_place);
    ruvia::stop_source second;
    const ruvia::stop_group group{first->token(), second.token()};
    const auto combined = group.token();
    first.reset();
    EXPECT_TRUE(combined.stoppable());
    int calls = 0;
    ruvia::stop_registration registration;
    combined.register_callback(registration, [&calls]() noexcept {
        ++calls;
    });
    EXPECT_TRUE(registration.registered());
    second.request_stop();
    EXPECT_TRUE(combined.stop_requested());
    EXPECT_EQ(calls, 1);
}

TEST(Ruvia, stop_token_outlives_its_source_across_threads) {
    for (const bool request_stop : {false, true}) {
        std::optional<ruvia::stop_source> source;
        std::thread([&] {
            source.emplace();
        }).join();
        auto token = source->token();
        int calls = 0;
        ruvia::stop_registration registration;
        token.register_callback(registration, [&calls]() noexcept {
            ++calls;
        });
        if (request_stop) {
            source->request_stop();
        }
        source.reset();
        EXPECT_EQ(token.stop_requested(), request_stop);
        EXPECT_EQ(token.stoppable(), request_stop);
        EXPECT_EQ(calls, request_stop ? 1 : 0);

        bool retained_state_valid = false;
        std::thread([retained = std::move(token), &registration, &retained_state_valid, request_stop]() mutable {
            retained_state_valid = retained.stop_requested() == request_stop && retained.stoppable() == request_stop;
            retained = {};
            // The registration now owns the last reference, on a thread other
            // than the already-exited thread that created the source.
            registration.reset();
        }).join();
        EXPECT_TRUE(retained_state_valid);
        EXPECT_TRUE(!registration.registered());
        EXPECT_EQ(calls, request_stop ? 1 : 0);
    }
}

TEST(Ruvia, stop_registration_reset_waits_for_callback_running_on_another_thread) {
    ruvia::stop_source source;
    std::atomic_bool entered{false};
    std::atomic_bool released{false};
    std::atomic_bool returned{false};
    ruvia::stop_registration registration;
    source.token().register_callback(registration, [&]() noexcept {
        entered.store(true, std::memory_order_release);
        while (!released.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        returned.store(true, std::memory_order_release);
    });
    std::thread stopper([&source] {
        source.request_stop();
    });
    while (!entered.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    std::thread releaser([&released] {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        released.store(true, std::memory_order_release);
    });
    registration.reset();
    const bool waited = returned.load(std::memory_order_acquire);
    releaser.join();
    stopper.join();
    EXPECT_TRUE(waited);
}

TEST(Ruvia, stop_registration_racing_with_stop_invokes_each_callback_once) {
    constexpr std::size_t rounds = 256;
    std::array<ruvia::stop_source, rounds> sources;
    std::array<std::atomic_int, rounds> calls{};
    std::barrier gate(2);
    std::thread stopper([&] {
        for (std::size_t index = 0; index < rounds; ++index) {
            gate.arrive_and_wait();
            sources[index].request_stop();
            gate.arrive_and_wait();
        }
    });

    for (std::size_t index = 0; index < rounds; ++index) {
        gate.arrive_and_wait();
        ruvia::stop_registration registration;
        sources[index].token().register_callback(registration, [&, index]() noexcept {
            calls[index].fetch_add(1, std::memory_order_relaxed);
        });
        gate.arrive_and_wait();
        registration.reset();
        sources[index].request_stop();
        EXPECT_EQ(calls[index].load(std::memory_order_relaxed), 1);
    }
    stopper.join();
}

TEST(Ruvia, stop_token_registration_synchronous_race_leaves_registration_idle_and_reusable) {
    ruvia::stop_source first;
    ruvia::stop_source second;
    ruvia::stop_source third;
    ruvia::stop_registration registration;
    std::atomic_int moves{0};
    std::atomic_int calls{0};

    struct state_type final {
        ruvia::stop_source* source_{};
        ruvia::stop_source* reuse_source_{};
        ruvia::stop_registration* registration_{};
        std::atomic_int* moves_{};
        std::atomic_int* calls_{};
    };
    struct stop_on_move_without_reset final {
        state_type* state_{};

        explicit stop_on_move_without_reset(state_type& state_value) noexcept :
            state_(&state_value) {}
        stop_on_move_without_reset(const stop_on_move_without_reset&) = delete;
        stop_on_move_without_reset& operator=(const stop_on_move_without_reset&) = delete;
        stop_on_move_without_reset(stop_on_move_without_reset&& other) noexcept :
            state_(other.state_) {
            if (state_->moves_->fetch_add(1, std::memory_order_relaxed) + 1 == move_into_callback_state) {
                state_->source_->request_stop();
            }
        }
        stop_on_move_without_reset& operator=(stop_on_move_without_reset&&) = delete;

        void operator()() const noexcept {
            state_->calls_->fetch_add(1, std::memory_order_relaxed);
            if (state_->reuse_source_ != nullptr) {
                auto* calls_ptr = state_->calls_;
                state_->reuse_source_->token().register_callback(*state_->registration_, [calls_ptr]() noexcept {
                    calls_ptr->fetch_add(10, std::memory_order_relaxed);
                });
            }
        }
    };

    ruvia::stop_group first_group{first.token(), second.token()};
    auto token = first_group.token();
    state_type first_state{&first, nullptr, &registration, &moves, &calls};
    token.register_callback(registration, stop_on_move_without_reset(first_state));
    EXPECT_TRUE(!registration.registered());
    EXPECT_EQ(calls.load(std::memory_order_relaxed), 1);

    ruvia::stop_source fourth;
    moves.store(0, std::memory_order_relaxed);
    ruvia::stop_group second_group{fourth.token(), second.token()};
    auto second_token = second_group.token();
    state_type second_state{&fourth, &third, &registration, &moves, &calls};
    second_token.register_callback(registration, stop_on_move_without_reset(second_state));
    EXPECT_TRUE(registration.registered());
    EXPECT_EQ(calls.load(std::memory_order_relaxed), 2);
    third.request_stop();
    EXPECT_EQ(calls.load(std::memory_order_relaxed), 12);
}

TEST(Ruvia, stop_token_registration_reset_pending_before_stop_already_requested_suppresses_callback) {
    ruvia::stop_source first;
    ruvia::stop_source second;
    ruvia::stop_registration registration;
    std::atomic_int moves{0};
    std::atomic_int calls{0};

    struct state_type final {
        ruvia::stop_source* source_{};
        ruvia::stop_registration* registration_{};
        std::atomic_int* moves_{};
        std::atomic_int* calls_{};
    } state{
        .source_ = &first,
        .registration_ = &registration,
        .moves_ = &moves,
        .calls_ = &calls,
    };

    struct reset_then_stop_on_move final {
        state_type* state_{};

        explicit reset_then_stop_on_move(state_type& state_value) noexcept :
            state_(&state_value) {}
        reset_then_stop_on_move(const reset_then_stop_on_move&) = delete;
        reset_then_stop_on_move& operator=(const reset_then_stop_on_move&) = delete;
        reset_then_stop_on_move(reset_then_stop_on_move&& other) noexcept :
            state_(other.state_) {
            if (state_->moves_->fetch_add(1, std::memory_order_relaxed) + 1 == move_into_callback_state) {
                state_->registration_->reset();
                state_->source_->request_stop();
            }
        }
        reset_then_stop_on_move& operator=(reset_then_stop_on_move&&) = delete;

        void operator()() const noexcept {
            state_->calls_->fetch_add(1, std::memory_order_relaxed);
        }
    };

    ruvia::stop_group group{first.token(), second.token()};
    auto token = group.token();
    token.register_callback(registration, reset_then_stop_on_move(state));
    EXPECT_TRUE(first.stop_requested());
    EXPECT_TRUE(!registration.registered());
    EXPECT_EQ(calls.load(std::memory_order_relaxed), 0);
    second.request_stop();
    EXPECT_EQ(calls.load(std::memory_order_relaxed), 0);
}

TEST(Ruvia, stop_group_can_be_destroyed_from_its_downstream_callback) {
    ruvia::stop_source first;
    ruvia::stop_source second;
    auto group = std::make_unique<ruvia::stop_group>(std::initializer_list<ruvia::stop_token>{first.token(), second.token()});
    auto token = group->token();
    int calls = 0;
    ruvia::stop_registration registration;
    token.register_callback(registration, [&]() noexcept {
        ++calls;
        registration.reset();
        group.reset();
        second.request_stop();
    });
    first.request_stop();
    EXPECT_TRUE(!group);
    EXPECT_TRUE(token.stop_requested());
    EXPECT_EQ(calls, 1);
}

TEST(Ruvia, stop_group_destruction_waits_for_cross_thread_downstream_callback) {
    ruvia::stop_source first;
    ruvia::stop_source second;
    auto group = std::make_unique<ruvia::stop_group>(std::initializer_list<ruvia::stop_token>{first.token(), second.token()});
    std::atomic_bool entered{false};
    std::atomic_bool released{false};
    std::atomic_bool returned{false};
    auto registration = group->token().register_callback([&]() noexcept {
        entered.store(true, std::memory_order_release);
        while (!released.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        returned.store(true, std::memory_order_release);
    });
    std::thread stopper([&] {
        first.request_stop();
    });
    while (!entered.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    std::thread releaser([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        released.store(true, std::memory_order_release);
    });
    group.reset();
    const bool waited = returned.load(std::memory_order_acquire);
    releaser.join();
    stopper.join();
    EXPECT_TRUE(waited);
}

TEST(Ruvia, stop_source_request_stop_returns_transition_and_defers_state_to_first_token) {
    {
        ruvia::stop_source unobserved;
        EXPECT_FALSE(unobserved.stop_requested());
        EXPECT_TRUE(unobserved.request_stop());
        EXPECT_FALSE(unobserved.request_stop());
        EXPECT_TRUE(unobserved.stop_requested());
    }
    {
        ruvia::stop_source stopped_early;
        EXPECT_TRUE(stopped_early.request_stop());
        EXPECT_FALSE(stopped_early.request_stop());
        const auto token = stopped_early.token();
        EXPECT_TRUE(token.has_state());
        EXPECT_TRUE(token.stop_requested());
        EXPECT_TRUE(token.stoppable());
        int calls = 0;
        auto reg = token.register_callback([&calls]() noexcept {
            ++calls;
        });
        EXPECT_EQ(calls, 1);
        EXPECT_FALSE(reg.registered());
    }
}

TEST(Ruvia, stop_registration_reset_allows_reentrant_rearm_from_old_callback_destructor) {
    struct rearm_on_destroy final {
        ruvia::stop_token next_token_;
        ruvia::stop_registration& registration_;
        int& next_calls_;

        ~rearm_on_destroy() {
            EXPECT_FALSE(registration_.registered());
            next_token_.register_callback(registration_, [&calls = next_calls_]() noexcept {
                ++calls;
            });
            EXPECT_TRUE(registration_.registered());
        }
    };

    ruvia::stop_source first;
    ruvia::stop_source second;
    ruvia::stop_registration registration;
    int next_calls = 0;
    auto payload = std::make_unique<rearm_on_destroy>(second.token(), registration, next_calls);
    first.token().register_callback(registration, [owned = std::move(payload)]() noexcept {
        ADD_FAILURE() << "reset must unlink the previous callback";
    });
    EXPECT_TRUE(registration.registered());

    registration.reset();
    EXPECT_TRUE(registration.registered());
    EXPECT_EQ(next_calls, 0);
    EXPECT_TRUE(first.request_stop());
    EXPECT_EQ(next_calls, 0);
    EXPECT_TRUE(second.request_stop());
    EXPECT_FALSE(second.request_stop());
    EXPECT_EQ(next_calls, 1);
    EXPECT_FALSE(registration.registered());
}

namespace {

struct stop_callback_counts final {
    int calls_{0};
    int releases_{0};
};

class counted_stop_callback final {
public:
    explicit counted_stop_callback(stop_callback_counts& counts) noexcept :
        counts_(&counts) {}

    counted_stop_callback(counted_stop_callback&& other) noexcept :
        counts_(std::exchange(other.counts_, nullptr)) {}

    ~counted_stop_callback() {
        if (counts_ != nullptr) {
            ++counts_->releases_;
        }
    }

    void operator()() const noexcept {
        ++counts_->calls_;
    }

private:
    stop_callback_counts* counts_;
};

struct stop_callback_rebind_state final {
    ruvia::move_only_function<void() noexcept> on_move_;
    ruvia::move_only_function<void() noexcept> on_source_destroy_;
    ruvia::move_only_function<void() noexcept> on_call_;
    ruvia::move_only_function<void() noexcept> on_final_destroy_;
    stop_callback_counts counts_;
    bool armed_{false};
};

class rebind_during_stop_callback_transfer final {
public:
    explicit rebind_during_stop_callback_transfer(stop_callback_rebind_state& state) noexcept :
        state_(&state) {}

    rebind_during_stop_callback_transfer(rebind_during_stop_callback_transfer&& other) noexcept :
        state_(other.state_),
        owns_(std::exchange(other.owns_, false)) {
        if (std::exchange(state_->armed_, false)) {
            other.retire_source_ = static_cast<bool>(state_->on_source_destroy_);
            if (state_->on_move_) {
                state_->on_move_();
            }
        }
    }

    ~rebind_during_stop_callback_transfer() {
        if (retire_source_) {
            state_->on_source_destroy_();
        }
        if (owns_) {
            ++state_->counts_.releases_;
            if (state_->on_final_destroy_) {
                state_->on_final_destroy_();
            }
        }
    }

    void operator()() const noexcept {
        ++state_->counts_.calls_;
        if (state_->on_call_) {
            state_->on_call_();
        }
    }

private:
    stop_callback_rebind_state* state_;
    bool owns_{true};
    bool retire_source_{false};
};

static_assert(ruvia::move_only_function_fits_inline<rebind_during_stop_callback_transfer>);

}  // namespace

TEST(Ruvia, stop_registration_destruction_cannot_relink_the_retiring_node) {
    for (const bool already_stopped : {false, true}) {
        ruvia::stop_source first;
        ruvia::stop_source next;
        if (already_stopped) {
            EXPECT_TRUE(next.request_stop());
        }
        const auto token = next.token();
        stop_callback_rebind_state target;
        stop_callback_counts replacement;
        {
            ruvia::stop_registration registration;
            target.on_final_destroy_ = [&token, &registration, &replacement, &next, already_stopped]() noexcept {
                token.register_callback(registration, counted_stop_callback(replacement));
                EXPECT_FALSE(registration.registered());
                EXPECT_EQ(replacement.releases_, 1);
                EXPECT_EQ(replacement.calls_, static_cast<int>(already_stopped));
                // Stop while the registration is still in its destructor.
                EXPECT_EQ(next.request_stop(), !already_stopped);
            };
            first.token().register_callback(registration, rebind_during_stop_callback_transfer(target));
        }
        EXPECT_EQ(target.counts_.releases_, 1);
        EXPECT_EQ(target.counts_.calls_, 0);
        EXPECT_EQ(replacement.calls_, static_cast<int>(already_stopped));
        EXPECT_EQ(replacement.releases_, 1);
    }
}

TEST(Ruvia, stop_registration_foreign_reset_cancels_rebind_staged_during_registration) {
    for (const bool stop_before_commit : {false, true}) {
        ruvia::stop_source first;
        ruvia::stop_source second;
        const auto next = second.token();
        stop_callback_rebind_state initial;
        stop_callback_counts staged;
        ruvia::stop_registration registration;
        std::latch rebind_staged{1};
        std::latch reset_completed{1};
        int moves = 0;
        bool staged_during_move = false;
        initial.on_move_ = [&initial, &moves, &next, &registration, &staged, &staged_during_move, &rebind_staged, &reset_completed]() noexcept {
            if (++moves != move_into_callback_state) {
                initial.armed_ = true;
                return;
            }
            next.register_callback(registration, counted_stop_callback(staged));
            staged_during_move = true;
            rebind_staged.count_down();
            reset_completed.wait();
        };
        initial.armed_ = true;

        std::thread resetter([&rebind_staged, &staged_during_move, &registration, &second, stop_before_commit, &reset_completed] {
            rebind_staged.wait();
            if (!staged_during_move) {
                return;
            }
            registration.reset();
            if (stop_before_commit) {
                EXPECT_TRUE(second.request_stop());
            }
            reset_completed.count_down();
        });
        first.token().register_callback(registration, rebind_during_stop_callback_transfer(initial));
        if (!staged_during_move) {
            rebind_staged.count_down();
        }
        resetter.join();
        ASSERT_TRUE(staged_during_move);

        EXPECT_FALSE(registration.registered());
        EXPECT_EQ(initial.counts_.releases_, 1);
        EXPECT_EQ(staged.releases_, 1);
        EXPECT_TRUE(first.request_stop());
        EXPECT_EQ(second.request_stop(), !stop_before_commit);
        EXPECT_EQ(initial.counts_.calls_, 0);
        EXPECT_EQ(staged.calls_, 0);
    }
}

TEST(Ruvia, stop_registration_rebinds_from_inline_target_move_and_source_destruction) {
    for (const bool request_stop : {false, true}) {
        for (const bool rebind_on_move : {false, true}) {
            ruvia::stop_source first;
            ruvia::stop_source second;
            const auto next = second.token();
            stop_callback_rebind_state state;
            stop_callback_counts next_counts;
            ruvia::stop_registration registration;
            const auto rebind = [&]() noexcept {
                EXPECT_FALSE(registration.registered());
                EXPECT_EQ(first.request_stop(), !request_stop);
                next.register_callback(registration, counted_stop_callback(next_counts));
                EXPECT_FALSE(registration.registered());
                EXPECT_EQ(next_counts.calls_, 0);
            };
            if (rebind_on_move) {
                state.on_move_ = rebind;
            } else {
                state.on_source_destroy_ = rebind;
            }
            first.token().register_callback(registration, rebind_during_stop_callback_transfer(state));
            state.armed_ = true;

            if (request_stop) {
                EXPECT_TRUE(first.request_stop());
            } else {
                registration.reset();
            }

            EXPECT_TRUE(registration.registered());
            EXPECT_EQ(state.counts_.calls_, static_cast<int>(request_stop));
            EXPECT_EQ(state.counts_.releases_, 1);
            EXPECT_EQ(next_counts.calls_, 0);
            EXPECT_EQ(next_counts.releases_, 0);
            EXPECT_FALSE(first.request_stop());
            EXPECT_TRUE(second.request_stop());
            EXPECT_FALSE(second.request_stop());
            EXPECT_FALSE(registration.registered());
            EXPECT_EQ(next_counts.calls_, 1);
            EXPECT_EQ(next_counts.releases_, 1);
        }
    }
}

TEST(Ruvia, stop_registration_reset_joins_every_claim_displaced_by_inline_rebind) {
    for (const bool oldest_first : {false, true}) {
        ruvia::stop_source first;
        ruvia::stop_source second;
        ruvia::stop_source last;
        struct callback_gate final {
            std::latch entered_{1};
            std::latch released_{1};
        };
        std::array<callback_gate, 2> gates;
        stop_callback_rebind_state first_callback;
        stop_callback_rebind_state second_callback;
        stop_callback_rebind_state last_callback;
        std::promise<void> retirement_started;
        std::latch finish_retirement{1};
        ruvia::stop_registration registration;
        first_callback.on_move_ = [&second, &registration, &second_callback]() noexcept {
            second.token().register_callback(registration, rebind_during_stop_callback_transfer(second_callback));
        };
        second_callback.on_move_ = [&last, &registration, &last_callback]() noexcept {
            last.token().register_callback(registration, rebind_during_stop_callback_transfer(last_callback));
        };
        last_callback.on_move_ = [&retirement_started, &finish_retirement]() noexcept {
            retirement_started.set_value();
            finish_retirement.wait();
        };
        first_callback.on_call_ = [&gates]() noexcept {
            gates[0].entered_.count_down();
            gates[0].released_.wait();
        };
        second_callback.on_call_ = [&gates]() noexcept {
            gates[1].entered_.count_down();
            gates[1].released_.wait();
        };
        first.token().register_callback(registration, rebind_during_stop_callback_transfer(first_callback));
        first_callback.armed_ = true;

        std::array<std::thread, 2> stoppers;
        stoppers[0] = std::thread([&first] {
            first.request_stop();
        });
        gates[0].entered_.wait();
        EXPECT_TRUE(registration.registered());
        second_callback.armed_ = true;
        stoppers[1] = std::thread([&second] {
            second.request_stop();
        });
        gates[1].entered_.wait();
        EXPECT_TRUE(registration.registered());
        last_callback.armed_ = true;

        std::promise<void> reset_returned;
        auto reset_done = reset_returned.get_future();
        std::thread resetter([&registration, &reset_returned] {
            registration.reset();
            reset_returned.set_value();
        });
        EXPECT_EQ(retirement_started.get_future().wait_for(std::chrono::seconds(1)), std::future_status::ready);

        // A second reset has no slot to retire, but must join the same claims.
        std::promise<void> busy_reset_returned;
        auto busy_reset_done = busy_reset_returned.get_future();
        std::latch busy_reset_started{1};
        std::thread busy_resetter([&busy_reset_started, &registration, &busy_reset_returned] {
            busy_reset_started.count_down();
            registration.reset();
            busy_reset_returned.set_value();
        });
        busy_reset_started.wait();
        EXPECT_EQ(busy_reset_done.wait_for(std::chrono::milliseconds(20)), std::future_status::timeout);
        finish_retirement.count_down();

        const std::size_t released = oldest_first ? 0 : 1;
        gates[released].released_.count_down();
        stoppers[released].join();
        EXPECT_EQ(reset_done.wait_for(std::chrono::milliseconds(20)), std::future_status::timeout);
        EXPECT_EQ(busy_reset_done.wait_for(std::chrono::milliseconds(20)), std::future_status::timeout);
        gates[1 - released].released_.count_down();
        stoppers[1 - released].join();
        resetter.join();
        busy_resetter.join();
        EXPECT_FALSE(registration.registered());
        EXPECT_TRUE(last.request_stop());
        EXPECT_EQ(last_callback.counts_.calls_, 0);
    }
}

TEST(Ruvia, stop_registration_destroyed_by_displaced_callback_can_be_reused_at_same_address) {
    ruvia::stop_source first;
    ruvia::stop_source second;
    ruvia::stop_source last;
    stop_callback_rebind_state old_callback;
    stop_callback_counts last_counts;
    std::optional<ruvia::stop_registration> slot(std::in_place);
    std::latch reused{1};
    std::latch finish_callback{1};
    old_callback.on_move_ = [&second, &slot]() noexcept {
        second.token().register_callback(*slot, []() noexcept {
            ADD_FAILURE() << "destroying the registration must cancel the pending rebind";
        });
    };
    old_callback.on_call_ = [&slot, &last, &last_counts, &reused, &finish_callback]() noexcept {
        slot.reset();
        last.token().register_callback(slot.emplace(), counted_stop_callback(last_counts));
        reused.count_down();
        finish_callback.wait();
    };
    first.token().register_callback(*slot, rebind_during_stop_callback_transfer(old_callback));
    old_callback.armed_ = true;

    std::thread stopper([&first] {
        first.request_stop();
    });
    reused.wait();
    EXPECT_TRUE(slot->registered());
    std::promise<void> reset_returned;
    auto reset_done = reset_returned.get_future();
    std::thread resetter([&slot, &reset_returned] {
        slot->reset();
        reset_returned.set_value();
    });
    EXPECT_EQ(reset_done.wait_for(std::chrono::seconds(1)), std::future_status::ready);
    finish_callback.count_down();
    resetter.join();
    stopper.join();
    EXPECT_TRUE(second.request_stop());
    EXPECT_TRUE(last.request_stop());
    EXPECT_EQ(last_counts.calls_, 0);
}

TEST(Ruvia, stop_registration_reuses_storage_after_nested_synchronous_callbacks_destroy_it) {
    ruvia::stop_source first;
    ruvia::stop_source stopped;
    ruvia::stop_source last;
    EXPECT_TRUE(stopped.request_stop());
    const auto stopped_token = stopped.token();
    const auto last_token = last.token();
    stop_callback_counts last_counts;
    std::optional<ruvia::stop_registration> slot(std::in_place);
    int nested_calls = 0;
    first.token().register_callback(*slot, [&slot, &nested_calls, &stopped_token, &last_token, &last_counts]() noexcept {
        stopped_token.register_callback(*slot, [&slot, &nested_calls, &stopped_token, &last_token, &last_counts]() noexcept {
            ++nested_calls;
            stopped_token.register_callback(*slot, [&slot, &nested_calls, &last_token, &last_counts]() noexcept {
                ++nested_calls;
                slot.reset();
                last_token.register_callback(slot.emplace(), counted_stop_callback(last_counts));
            });
        });
        EXPECT_EQ(nested_calls, 2);
    });

    EXPECT_TRUE(first.request_stop());
    EXPECT_EQ(nested_calls, 2);
    ASSERT_TRUE(slot.has_value());
    EXPECT_TRUE(slot->registered());
    EXPECT_TRUE(last.request_stop());
    EXPECT_EQ(last_counts.calls_, 1);
    EXPECT_EQ(last_counts.releases_, 1);
}

TEST(Ruvia, stop_registration_reset_rebinds_when_same_token_stops_during_inline_source_destruction) {
    for (const bool already_stopped : {false, true}) {
        ruvia::stop_source source;
        const auto token = source.token();
        stop_callback_rebind_state state;
        stop_callback_counts next_counts;
        ruvia::stop_registration registration;
        state.on_source_destroy_ = [&]() noexcept {
            if (already_stopped) {
                EXPECT_TRUE(source.request_stop());
            }
            token.register_callback(registration, counted_stop_callback(next_counts));
            if (!already_stopped) {
                EXPECT_TRUE(source.request_stop());
            }
            EXPECT_EQ(next_counts.calls_, static_cast<int>(already_stopped));
            EXPECT_EQ(next_counts.releases_, static_cast<int>(already_stopped));
            EXPECT_FALSE(registration.registered());
        };
        token.register_callback(registration, rebind_during_stop_callback_transfer(state));
        state.armed_ = true;

        registration.reset();

        EXPECT_FALSE(registration.registered());
        EXPECT_FALSE(source.request_stop());
        EXPECT_EQ(state.counts_.calls_, 0);
        EXPECT_EQ(state.counts_.releases_, 1);
        EXPECT_EQ(next_counts.calls_, 1);
        EXPECT_EQ(next_counts.releases_, 1);
    }
}

TEST(Ruvia, stop_registration_nested_retirement_actions_replace_or_cancel_staged_rebind) {
    for (const bool cancel : {false, true}) {
        ruvia::stop_source first;
        ruvia::stop_source second;
        const auto next = second.token();
        stop_callback_rebind_state state;
        stop_callback_counts staged;
        stop_callback_counts from_source;
        stop_callback_counts from_final;
        stop_callback_counts outer_replacement;
        ruvia::stop_registration registration;
        state.on_move_ = [&]() noexcept {
            next.register_callback(registration, counted_stop_callback(staged));
        };
        state.on_source_destroy_ = [&]() noexcept {
            if (cancel) {
                registration.reset();
            } else {
                next.register_callback(registration, counted_stop_callback(from_source));
            }
        };
        if (!cancel) {
            state.on_final_destroy_ = [&]() noexcept {
                EXPECT_TRUE(registration.registered());
                next.register_callback(registration, counted_stop_callback(from_final));
            };
        }
        first.token().register_callback(registration, rebind_during_stop_callback_transfer(state));
        state.armed_ = true;

        next.register_callback(registration, counted_stop_callback(outer_replacement));

        EXPECT_EQ(registration.registered(), !cancel);
        EXPECT_EQ(state.counts_.releases_, 1);
        EXPECT_EQ(staged.releases_, 1);
        EXPECT_EQ(from_source.releases_, static_cast<int>(!cancel));
        EXPECT_EQ(outer_replacement.releases_, 1);
        EXPECT_TRUE(first.request_stop());
        EXPECT_TRUE(second.request_stop());
        EXPECT_EQ(state.counts_.calls_, 0);
        EXPECT_EQ(staged.calls_, 0);
        EXPECT_EQ(from_source.calls_, 0);
        EXPECT_EQ(from_final.calls_, static_cast<int>(!cancel));
        EXPECT_EQ(from_final.releases_, static_cast<int>(!cancel));
        EXPECT_EQ(outer_replacement.calls_, 0);
    }
}

TEST(Ruvia, operation_options_replace_cancellation_and_keep_tighter_timeout) {
    ruvia::stop_source base;
    ruvia::stop_source replacement;
    const ruvia::operation_options original{.timeout_ = std::chrono::milliseconds(20), .stop_token_ = base.token()};
    auto inherited = ruvia::override_operation_options(original, {});
    auto replaced = ruvia::override_operation_options(inherited, {.timeout_ = std::chrono::milliseconds(50), .stop_token_ = replacement.token()});
    base.request_stop();
    EXPECT_TRUE(inherited.stop_token_.stop_requested());
    EXPECT_TRUE(!replaced.stop_token_.stop_requested());
    EXPECT_TRUE(replaced.timeout_ == ruvia::operation_timeout(std::chrono::milliseconds(20)));
    replacement.request_stop();
    EXPECT_TRUE(replaced.stop_token_.stop_requested());

    ruvia::stop_token retired;
    {
        ruvia::stop_source source;
        retired = source.token();
    }
    auto disabled = ruvia::override_operation_options(original, {.stop_token_ = retired});
    EXPECT_TRUE(disabled.stop_token_ == retired);
    EXPECT_TRUE(!disabled.stop_token_.stoppable());
}

TEST(Ruvia, equivalent_failures_compare_type_and_message) {
    const auto first = std::make_exception_ptr(std::runtime_error("redis connect timed out"));
    const auto same = std::make_exception_ptr(std::runtime_error("redis connect timed out"));
    // Same length, different bytes: a dangling what() comparison could see the
    // same freed storage for both and call them equal.
    const auto other = std::make_exception_ptr(std::runtime_error("redis connect timed in!"));
    const auto other_type = std::make_exception_ptr(std::logic_error("redis connect timed out"));
    const auto non_standard = std::make_exception_ptr(42);

    EXPECT_TRUE(ruvia::equivalent_failures(first, first));
    EXPECT_TRUE(ruvia::equivalent_failures(first, same));
    EXPECT_TRUE(!ruvia::equivalent_failures(first, other));
    EXPECT_TRUE(!ruvia::equivalent_failures(other, first));
    EXPECT_TRUE(!ruvia::equivalent_failures(first, other_type));
    EXPECT_TRUE(!ruvia::equivalent_failures(first, non_standard));
    EXPECT_TRUE(!ruvia::equivalent_failures(first, nullptr));
    EXPECT_TRUE(ruvia::equivalent_failures(non_standard, non_standard));
}

namespace {

[[nodiscard]] bool is_utf8(std::string_view text) {
    std::size_t index = 0;
    while (index < text.size()) {
        const auto lead = static_cast<unsigned char>(text[index]);
        std::size_t length = 0;
        if (lead < 0x80U) {
            length = 1;
        } else if (lead >= 0xC2U && lead <= 0xDFU) {
            length = 2;
        } else if (lead >= 0xE0U && lead <= 0xEFU) {
            length = 3;
        } else if (lead >= 0xF0U && lead <= 0xF4U) {
            length = 4;
        } else {
            return false;
        }
        if (length > text.size() - index) {
            return false;
        }
        for (std::size_t offset = 1; offset < length; ++offset) {
            if ((static_cast<unsigned char>(text[index + offset]) & 0xC0U) != 0x80U) {
                return false;
            }
        }
        index += length;
    }
    return true;
}

}  // namespace

TEST(Ruvia, error_code_text_keeps_portable_category_messages) {
    const auto timed_out = std::make_error_code(std::errc::timed_out);
    EXPECT_EQ(std::string_view(ruvia::error_code_text(timed_out)), timed_out.message());

    const std::system_error generic(timed_out, "upstream");
    EXPECT_EQ(ruvia::system_error_text(generic), std::string_view(generic.what()));
}

TEST(Ruvia, error_code_text_describes_system_codes_in_utf8) {
    for (const auto& error : {std::error_code(1, std::system_category()), std::error_code(0x7FFFFFF0, std::system_category()), std::error_code(asio::error::connection_reset), std::error_code(asio::error::host_not_found)}) {
        const auto text = ruvia::error_code_text(error);
        EXPECT_TRUE(!text.empty());
        EXPECT_TRUE(is_utf8(text));
    }

    // The context before the OS message is kept.
    const std::system_error bind(std::error_code(1, std::system_category()), "bind");
    const auto text = ruvia::system_error_text(bind);
    EXPECT_TRUE(text.starts_with("bind: "));
    EXPECT_TRUE(text.size() > std::string_view("bind: ").size());
    EXPECT_TRUE(is_utf8(text));
}

namespace {

struct alignas(4096) retained_process_value final {
    std::array<std::byte, 4096> bytes_;
};

}  // namespace

TEST(Ruvia, collect_thread_heap_preserves_live_storage) {
    std::string retained(30000, 'r');
    const auto* const retained_address = retained.data();
    std::vector<std::byte> small(17, std::byte{0x33});
    {
        std::vector<std::byte> scratch(1024, std::byte{0xaa});
        (void)scratch;
    }

    ruvia::collect_thread_heap();
    ruvia::collect_thread_heap();

    EXPECT_TRUE(retained.data() == retained_address);
    EXPECT_EQ(retained.size(), std::size_t{30000});
    EXPECT_EQ(retained.find_first_not_of('r'), std::string::npos);
    EXPECT_TRUE(std::ranges::all_of(small, [](std::byte value) {
        return value == std::byte{0x33};
    }));
}

TEST(Ruvia, storage_survives_its_allocating_thread) {
    constexpr std::size_t text_bytes = 2 * 1024 * 1024;
    std::optional<std::string> text;
    std::optional<std::vector<retained_process_value>> values;
    std::thread([&] {
        text.emplace(text_bytes, 's');
        values.emplace(3);
        for (std::size_t index = 0; index < values->size(); ++index) {
            (*values)[index].bytes_.fill(static_cast<std::byte>(index + 1));
        }
    }).join();

    for (std::size_t index = 0; index < values->size(); ++index) {
        const auto& value = (*values)[index];
        EXPECT_EQ(reinterpret_cast<std::uintptr_t>(&value) % alignof(retained_process_value), std::uintptr_t{0});
        EXPECT_TRUE(std::ranges::all_of(value.bytes_, [index](std::byte byte) {
            return byte == static_cast<std::byte>(index + 1);
        }));
    }
    EXPECT_EQ(text->size(), text_bytes);
    EXPECT_EQ(text->find_first_not_of('s'), std::string::npos);

    bool preserved_after_growth = false;
    std::thread([&] {
        values->reserve(values->capacity() + 1);
        text->append(text->capacity() + 1, 't');
        preserved_after_growth = text->find_first_not_of('s') == text_bytes && text->find_first_not_of('t', text_bytes) == std::string::npos;
        for (std::size_t index = 0; index < values->size(); ++index) {
            preserved_after_growth = preserved_after_growth && std::ranges::all_of((*values)[index].bytes_, [index](std::byte byte) {
                return byte == static_cast<std::byte>(index + 1);
            });
        }
        text.reset();
        values.reset();
    }).join();
    EXPECT_TRUE(preserved_after_growth);
}

namespace stop_token_asio_task_tests {

struct alignas(4096) aligned_result final {
    explicit aligned_result(int value) :
        value_(std::make_unique<int>(value)),
        addresses_aligned_(is_aligned(this)) {}
    aligned_result(aligned_result&& other) noexcept :
        value_(std::move(other.value_)),
        addresses_aligned_(other.addresses_aligned_ && is_aligned(&other) && is_aligned(this)) {}

    std::unique_ptr<int> value_;
    bool addresses_aligned_;
    // Fill the alignment boundary explicitly; C4324 is an error under MSVC /WX.
    std::array<std::byte, 4096 - sizeof(std::unique_ptr<int>) - sizeof(bool)> padding_;

private:
    static bool is_aligned(const void* value) noexcept {
        return reinterpret_cast<std::uintptr_t>(value) % alignof(aligned_result) == 0;
    }
};

ruvia::task<aligned_result> make_value(ruvia::worker_ref worker_value, std::unique_ptr<aligned_result> result_value) {
    if (!worker_value.is_current()) {
        throw std::logic_error("task started outside its event loop");
    }
    // Keep the over-aligned object outside coroutine locals, whose alignment
    // is independently broken by GCC 13/14.
    co_return std::move(*result_value);
}

ruvia::task<void> complete_void(ruvia::worker_ref worker_value, bool& completed) {
    if (!worker_value.is_current()) {
        throw std::logic_error("task started outside its event loop");
    }
    completed = true;
    co_return;
}

ruvia::task<void> fail() {
    throw std::runtime_error("root task failure");
    co_return;
}

ruvia::task<int> answer(bool fail = false) {
    if (fail) {
        throw std::runtime_error("no answer");
    }
    co_return 7;
}

template <typename t_type>
// Not final: Asio executors keep an allocator as an empty base.
struct counting_allocator {
    using value_type = t_type;

    explicit counting_allocator(std::size_t& allocations) noexcept :
        allocations_(&allocations) {}
    template <typename other_type>
    counting_allocator(const counting_allocator<other_type>& other) noexcept :
        allocations_(other.allocations_) {}

    [[nodiscard]] t_type* allocate(std::size_t count) {
        ++*allocations_;
        return std::allocator<t_type>().allocate(count);
    }
    void deallocate(t_type* pointer, std::size_t count) noexcept {
        std::allocator<t_type>().deallocate(pointer, count);
    }
    template <typename other_type>
    friend bool operator==(const counting_allocator& left, const counting_allocator<other_type>& right) noexcept {
        return left.allocations_ == right.allocations_;
    }

    std::size_t* allocations_;
};

}  // namespace stop_token_asio_task_tests

TEST(Ruvia, asio_task_lifecycle) {
    {
        ruvia::asio_completion<void> ok_void(std::error_code{});
        ruvia::asio_completion<void> err_void(std::make_error_code(std::errc::invalid_argument));
        ruvia::asio_completion<int> ok_val({}, 17);
        const auto& const_val = ok_val;
        EXPECT_TRUE(ok_void.ok());
        EXPECT_FALSE(ok_void.failed());
        EXPECT_FALSE(err_void.ok());
        EXPECT_TRUE(err_void.failed());
        EXPECT_TRUE(ok_val.ok());
        EXPECT_FALSE(ok_val.failed());
        EXPECT_EQ(const_val.value(), 17);
        EXPECT_EQ(ok_val.value(), 17);
        EXPECT_EQ(std::move(ok_val).take_value(), 17);
    }
    ruvia::event_loop_pool loops({.loop_count_ = 1});
    const auto loop = loops.loop(0);
    const auto worker_value = loop.worker();
    bool void_completed = false;

    auto value = loop.submit(stop_token_asio_task_tests::make_value(worker_value, std::make_unique<stop_token_asio_task_tests::aligned_result>(42))).take_value();
    auto no_value = loop.submit(stop_token_asio_task_tests::complete_void(worker_value, void_completed)).take_value();
    auto failure = loop.submit(stop_token_asio_task_tests::fail()).take_value();
    std::promise<bool> same_loop_get_rejected;
    auto same_loop_get_result = same_loop_get_rejected.get_future();
    const auto probe_posted = loop.worker().post([&] {
        try {
            static_cast<void>(std::move(value).take_value());
            same_loop_get_rejected.set_value(false);
        } catch (const std::logic_error&) {
            same_loop_get_rejected.set_value(value.valid());
        }
    });
    ASSERT_TRUE(probe_posted.accepted());

    loops.start();
    bool valid = false;
    std::optional<stop_token_asio_task_tests::aligned_result> result_value;
    try {
        const auto same_loop_guard_held = same_loop_get_result.get();
        result_value.emplace(std::move(value).take_value());
        std::move(no_value).take_value();
        bool failure_observed = false;
        try {
            std::move(failure).take_value();
        } catch (const std::runtime_error& error) {
            failure_observed = std::string_view(error.what()) == "root task failure";
        }
        valid = same_loop_guard_held && void_completed && failure_observed;
    } catch (...) {
        valid = false;
    }
    loops.request_stop();
    loops.join();
    valid = valid && result_value && result_value->addresses_aligned_ && result_value->value_ != nullptr && *result_value->value_ == 42;
    EXPECT_TRUE(valid);
}

TEST(Ruvia, asio_task_abandoned_failure_reaches_join) {
    ruvia::event_loop_pool abandoned_pool({.loop_count_ = 1});
    {
        auto unobserved = abandoned_pool.loop(0).submit(stop_token_asio_task_tests::fail()).take_value();
    }
    abandoned_pool.start();
    abandoned_pool.request_stop();
    try {
        abandoned_pool.join();
    } catch (const std::runtime_error& error) {
        EXPECT_EQ(std::string_view(error.what()), "root task failure");
        return;
    }
    ADD_FAILURE() << "Expected abandoned root task failure";
}

TEST(Ruvia, async_start_uses_handler_executor_and_allocator) {
    asio::io_context io_context;
    std::size_t allocations = 0;
    std::optional<int> delivered;
    bool failure_delivered = false;
    std::exception_ptr value_failure;
    ruvia::async_start(stop_token_asio_task_tests::answer(), asio::bind_allocator(stop_token_asio_task_tests::counting_allocator<int>(allocations), asio::bind_executor(io_context.get_executor(), [&delivered](ruvia::task_completion_result<int>&& result_value) {
        if (result_value.index() == 0) {
            delivered = std::get<0>(result_value);
        }
    })));
    ruvia::async_start(stop_token_asio_task_tests::fail(), asio::bind_executor(io_context.get_executor(), [&failure_delivered](std::exception_ptr failure) {
        failure_delivered = failure != nullptr;
    }));
    ruvia::async_start(stop_token_asio_task_tests::answer(true), asio::bind_executor(io_context.get_executor(), [&value_failure](ruvia::task_completion_result<int>&& result_value) {
        ASSERT_EQ(result_value.index(), 1U);
        value_failure = std::move(std::get<1>(result_value));
    }));
    // These tasks complete inline; delivery waits for the handler's executor.
    EXPECT_FALSE(delivered.has_value());
    EXPECT_FALSE(failure_delivered);
    EXPECT_EQ(value_failure, nullptr);
    io_context.run();
    EXPECT_EQ(delivered, 7);
    EXPECT_TRUE(failure_delivered);
    ASSERT_NE(value_failure, nullptr);
    EXPECT_THROW(std::rethrow_exception(value_failure), std::runtime_error);
    EXPECT_GT(allocations, 0U);
}

TEST(Ruvia, event_loop_submit_returns_rejected_task) {
    ruvia::event_loop_pool loops({.loop_count_ = 1, .queue_capacity_ = 1});
    const auto loop = loops.loop(0);
    auto accepted = loop.submit(stop_token_asio_task_tests::answer());
    ASSERT_TRUE(accepted.accepted());
    EXPECT_EQ(accepted.rejected(), nullptr);
    auto moved_accepted = std::move(accepted);
    EXPECT_FALSE(accepted.has_value());
    EXPECT_THROW((void)std::move(accepted).take_value(), std::logic_error);
    auto root = std::move(moved_accepted).take_value();
    EXPECT_FALSE(moved_accepted.has_value());
    EXPECT_THROW((void)std::move(moved_accepted).take_value(), std::logic_error);

    auto full = loop.submit(stop_token_asio_task_tests::answer());
    EXPECT_EQ(full.status(), ruvia::post_status::queue_full);
    ASSERT_NE(full.rejected(), nullptr);
    EXPECT_THROW(static_cast<void>(full.value()), std::logic_error);
    EXPECT_THROW(static_cast<void>(std::move(full).take_value()), std::logic_error);
    ASSERT_NE(full.rejected(), nullptr);
    auto moved_full = std::move(full);
    EXPECT_EQ(full.rejected(), nullptr);
    EXPECT_THROW((void)std::move(full).take_rejected(), std::logic_error);
    auto returned = std::move(moved_full).take_rejected();
    EXPECT_EQ(moved_full.rejected(), nullptr);
    EXPECT_THROW((void)std::move(moved_full).take_rejected(), std::logic_error);

    EXPECT_FALSE(root.ready());
    EXPECT_FALSE(root.wait_for(ruvia::operation_timeout(std::chrono::steady_clock::now())));
    EXPECT_FALSE(root.wait_for(ruvia::operation_timeout(std::chrono::steady_clock::time_point{})));
    EXPECT_FALSE(root.wait_for(std::chrono::milliseconds(1)));
    EXPECT_THROW(static_cast<void>(root.wait_for(std::chrono::milliseconds(0))), std::invalid_argument);
    EXPECT_THROW(static_cast<void>(root.wait_for(std::chrono::milliseconds(-1))), std::invalid_argument);
    loops.start();
    EXPECT_TRUE(root.wait_for(std::chrono::seconds(30)));
    EXPECT_TRUE(root.ready());
    EXPECT_EQ(std::move(root).take_value(), 7);
    EXPECT_FALSE(root.ready());
    EXPECT_EQ(loop.submit(std::move(returned)).take_value().take_value(), 7);

    loops.request_stop();
    loops.join();
    auto stopped = loop.submit(stop_token_asio_task_tests::answer());
    EXPECT_EQ(stopped.status(), ruvia::post_status::stopping);
    EXPECT_NE(stopped.rejected(), nullptr);
    EXPECT_THROW(static_cast<void>(std::move(stopped).take_value()), std::logic_error);
    static_cast<void>(std::move(stopped).take_rejected());
}
