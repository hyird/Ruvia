#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <condition_variable>
#include <coroutine>
#include <cstddef>
#include <cstdint>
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

#include <asio/bind_executor.hpp>
#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/io_context.hpp>
#include <asio/post.hpp>
#include <asio/steady_timer.hpp>
#include <gtest/gtest.h>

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

}  // namespace ruvia::test::runtime_worker_lifecycle_tests

TEST(Ruvia, worker_queue_callable_destruction_can_inspect_worker) {
    using namespace ruvia::test::runtime_worker_lifecycle_tests;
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
    using namespace ruvia::test::runtime_worker_lifecycle_tests;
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
    using namespace ruvia::test::runtime_worker_lifecycle_tests;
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
    using namespace ruvia::test::runtime_worker_lifecycle_tests;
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
    using namespace ruvia::test::runtime_worker_lifecycle_tests;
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

namespace ruvia::test::runtime_worker_lifecycle_tests {

template <typename runtime_type>
concept can_async_join = requires(runtime_type&& runtime, const worker_ref& worker) { std::forward<runtime_type>(runtime).async_join(worker); };

static_assert(can_async_join<worker_runtime&>);
static_assert(!can_async_join<worker_runtime&&>);

}  // namespace ruvia::test::runtime_worker_lifecycle_tests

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
