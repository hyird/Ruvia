#include <atomic>
#include <chrono>
#include <cstddef>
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

#include "ruvia/asio_bridge.h"
#include "ruvia/event_loop.h"
#include "ruvia/one_shot.h"
#include "ruvia/operation_scope.h"
#include "ruvia/stop_token.h"
#include "ruvia/suspend_race.h"
#include "ruvia/task_scope.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_signal.h"
#include "ruvia/worker_timer.h"
#include "worker_task_fixture.h"

namespace ruvia::test::scoped_operation_tests {

static_assert(!std::is_default_constructible_v<operation_scope>);
static_assert(std::is_constructible_v<operation_scope, const worker_ref&>);
static_assert(!std::is_constructible_v<operation_scope, worker_ref&&>);
static_assert(!std::is_constructible_v<operation_scope, const worker_ref&&>);

class payload_counter final {
public:
    void acquire(std::size_t bytes) noexcept {
        ++live_allocations_;
        live_bytes_ += bytes;
    }

    void release(std::size_t bytes) noexcept {
        --live_allocations_;
        live_bytes_ -= bytes;
    }

    [[nodiscard]] std::size_t live_allocations() const noexcept {
        return live_allocations_;
    }

    [[nodiscard]] std::size_t live_bytes() const noexcept {
        return live_bytes_;
    }

private:
    std::size_t live_allocations_{0};
    std::size_t live_bytes_{0};
};

template <typename t_type>
struct closing_allocator {
    using value_type = t_type;

    closing_allocator(operation_scope& scope, payload_counter& counter) noexcept :
        scope_(&scope),
        counter_(&counter) {}

    template <typename other_type>
    closing_allocator(const closing_allocator<other_type>& other) noexcept :
        scope_(other.scope_),
        counter_(other.counter_) {}

    t_type* allocate(std::size_t count) {
        scope_->close();
        auto* result = std::allocator<t_type>{}.allocate(count);
        counter_->acquire(count * sizeof(t_type));
        return result;
    }

    void deallocate(t_type* address, std::size_t count) noexcept {
        std::allocator<t_type>{}.deallocate(address, count);
        counter_->release(count * sizeof(t_type));
    }

    operation_scope* scope_;
    payload_counter* counter_;
};

class tracked_payload final {
public:
    tracked_payload(std::size_t count, char fill, payload_counter* counter) :
        bytes_(count, fill),
        counter_(counter) {
        if (counter_ != nullptr) {
            counter_->acquire(bytes_.size());
        }
    }

    tracked_payload(const tracked_payload&) = delete;
    tracked_payload& operator=(const tracked_payload&) = delete;

    tracked_payload(tracked_payload&& other) noexcept :
        bytes_(std::move(other.bytes_)),
        counter_(std::exchange(other.counter_, nullptr)) {}

    tracked_payload& operator=(tracked_payload&&) = delete;

    ~tracked_payload() {
        if (counter_ != nullptr) {
            counter_->release(bytes_.size());
        }
    }

    [[nodiscard]] bool empty() const noexcept {
        return bytes_.empty();
    }

    [[nodiscard]] std::size_t size() const noexcept {
        return bytes_.size();
    }

    [[nodiscard]] std::size_t find_first_not_of(char ch) const noexcept {
        return bytes_.find_first_not_of(ch);
    }

private:
    std::string bytes_;
    payload_counter* counter_{nullptr};
};

enum class direct_child_outcome : std::uint8_t { immediate,
    suspended,
    failed,
    cancelled };

struct direct_retirement_observation final {
    std::weak_ptr<int> payload_;
    std::exception_ptr failure_;
    int value_{};
    int expirations_{};
    bool expired_after_release_{};
    bool joined_after_expiry_{};
    bool cancelled_{};

    void expire() noexcept {
        ++expirations_;
        expired_after_release_ = payload_.expired();
    }
};

ruvia::task<void> direct_scoped_child(std::shared_ptr<int> payload, ruvia::worker_signal& gate, ruvia::stop_token token, direct_child_outcome outcome, direct_retirement_observation& observation) {
    if (outcome != direct_child_outcome::immediate) {
        co_await gate.wait();
    }
    observation.value_ = *payload;
    observation.cancelled_ = token.stop_requested();
    if (outcome == direct_child_outcome::failed) {
        throw std::runtime_error("scoped child failure");
    }
}

ruvia::task<void> observe_direct_retirement(ruvia::operation_scope& operations, direct_retirement_observation& observation) {
    co_await operations.close_and_join();
    observation.joined_after_expiry_ = observation.expirations_ == 1 && observation.payload_.expired() && !operations.has_pending_operations();
}

ruvia::task<void> exercise_direct_retirement(ruvia::worker_ref worker, direct_child_outcome outcome, direct_retirement_observation& observation) {
    ruvia::operation_scope operations(worker);
    ruvia::task_scope children(worker);
    ruvia::task_scope observers(worker);
    ruvia::worker_signal gate(worker);
    auto payload = std::make_shared<int>(42);
    observation.payload_ = payload;
    ruvia::capability_registration<&direct_retirement_observation::expire> capability(operations, observation);
    children.spawn(operations.attach(direct_scoped_child(std::move(payload), gate, children.token(), outcome, observation)));
    observers.spawn(observe_direct_retirement(operations, observation));
    if (outcome == direct_child_outcome::cancelled) {
        children.request_stop();
    }
    gate.notify();
    try {
        co_await children.join();
    } catch (...) {
        observation.failure_ = std::current_exception();
    }
    co_await observers.join();
}

struct closing_frame_input final {
    closing_frame_input(tracked_payload payload, ruvia::operation_scope& scope, int& retired, int& expired, bool& premature_expiry) :
        payload_(std::move(payload)),
        scope_(&scope),
        retired_(&retired),
        expired_(&expired),
        premature_expiry_(&premature_expiry) {}
    closing_frame_input(const closing_frame_input&) = delete;
    closing_frame_input& operator=(const closing_frame_input&) = delete;
    closing_frame_input(closing_frame_input&& other) noexcept :
        payload_(std::move(other.payload_)),
        scope_(std::exchange(other.scope_, nullptr)),
        retired_(other.retired_),
        expired_(other.expired_),
        premature_expiry_(other.premature_expiry_) {}
    closing_frame_input& operator=(closing_frame_input&&) = delete;
    ~closing_frame_input() {
        if (scope_ != nullptr) {
            scope_->close();
            scope_->close();
            *premature_expiry_ = *premature_expiry_ || *expired_ != 0;
            ++*retired_;
        }
    }

    tracked_payload payload_;
    ruvia::operation_scope* scope_;
    int* retired_;
    int* expired_;
    bool* premature_expiry_;
};

ruvia::task<void> cold_with_reentrant_close(closing_frame_input input) {
    static_cast<void>(input);
    co_return;
}

struct retiring_capability final {
    retiring_capability(ruvia::operation_scope& scope, payload_counter& resource, int& expired_count, bool& expired_before_cleanup, std::unique_ptr<retiring_capability>* self, std::unique_ptr<retiring_capability>* sibling) :
        payload_(1024, 'p', &resource),
        expired_count_(expired_count),
        expired_before_cleanup_(expired_before_cleanup),
        self_(self),
        sibling_(sibling),
        registration_(scope, *this) {}

    void expire() noexcept {
        ++expired_count_;
        try {
            registration_.require_active();
        } catch (const std::logic_error&) {
            expired_before_cleanup_ = true;
        }
        auto* self = self_;
        auto* sibling = sibling_;
        if (sibling != nullptr) {
            sibling->reset();
        }
        if (self != nullptr) {
            self->reset();
        }
    }

    tracked_payload payload_;
    int& expired_count_;
    bool& expired_before_cleanup_;
    std::unique_ptr<retiring_capability>* self_;
    std::unique_ptr<retiring_capability>* sibling_;
    ruvia::capability_registration<&retiring_capability::expire> registration_;
};

class test_scoped_capability final {
public:
    test_scoped_capability(ruvia::operation_scope& scope, int& expired_count, payload_counter* resource = nullptr, std::size_t* bytes_at_expire = nullptr, const bool* lease_active = nullptr, bool* lease_at_expire = nullptr) :
        expired_count_(&expired_count),
        resource_(resource),
        bytes_at_expire_(bytes_at_expire),
        lease_active_(lease_active),
        lease_at_expire_(lease_at_expire),
        registration_(scope, *this) {}

    test_scoped_capability(const test_scoped_capability& other) noexcept :
        expired_count_(other.expired_count_),
        resource_(other.resource_),
        bytes_at_expire_(other.bytes_at_expire_),
        lease_active_(other.lease_active_),
        lease_at_expire_(other.lease_at_expire_),
        registration_(other.registration_, *this) {}

    test_scoped_capability(test_scoped_capability&& other) noexcept :
        expired_count_(std::exchange(other.expired_count_, nullptr)),
        resource_(other.resource_),
        bytes_at_expire_(other.bytes_at_expire_),
        lease_active_(other.lease_active_),
        lease_at_expire_(other.lease_at_expire_),
        registration_(std::move(other.registration_), *this) {}

    void use() const {
        registration_.require_active();
    }

    template <typename value_type>
    ruvia::task<value_type> attach(ruvia::task<value_type> operation) const {
        return registration_.attach(std::move(operation));
    }

private:
    void expire() noexcept {
        ++*expired_count_;
        if (resource_ != nullptr && bytes_at_expire_ != nullptr) {
            *bytes_at_expire_ = resource_->live_bytes();
        }
        if (lease_active_ != nullptr && lease_at_expire_ != nullptr) {
            *lease_at_expire_ = *lease_active_;
        }
    }

    int* expired_count_;
    payload_counter* resource_;
    std::size_t* bytes_at_expire_;
    const bool* lease_active_;
    bool* lease_at_expire_;
    ruvia::capability_registration<&test_scoped_capability::expire> registration_;
};

ruvia::task<void> await_scoped_operation(ruvia::task<void>& operation) {
    co_await std::move(operation);
}

ruvia::task<void> cold_with_payload(tracked_payload payload_value) {
    if (payload_value.empty()) {
        throw std::runtime_error("payload unexpectedly empty");
    }
    co_return;
}

class frame_lease final {
public:
    explicit frame_lease(bool& active) noexcept :
        active_(&active) {
        *active_ = true;
    }
    frame_lease(const frame_lease&) = delete;
    frame_lease& operator=(const frame_lease&) = delete;
    frame_lease(frame_lease&& other) noexcept :
        active_(std::exchange(other.active_, nullptr)) {}
    frame_lease& operator=(frame_lease&&) = delete;
    ~frame_lease() {
        if (active_ != nullptr) {
            *active_ = false;
        }
    }

private:
    bool* active_;
};

ruvia::task<std::size_t> join_and_observe_bytes(ruvia::operation_scope& scope, const payload_counter& resource) {
    co_await scope.close_and_join();
    co_return resource.live_bytes();
}

ruvia::task<void> wait_with_payload(tracked_payload payload_value, ruvia::worker_signal& signal, std::promise<void>& started, frame_lease lease_value) {
    static_cast<void>(lease_value);
    started.set_value();
    co_await signal.wait();
    if (payload_value.empty()) {
        throw std::runtime_error("payload unexpectedly empty");
    }
}

ruvia::task<void> wait_then_throw(tracked_payload payload_value, ruvia::worker_signal& signal, std::promise<void>& started) {
    started.set_value();
    co_await signal.wait();
    if (!payload_value.empty()) {
        throw std::runtime_error("operation failure");
    }
}

ruvia::task<bool> wait_then_observe_cancellation(tracked_payload payload_value, ruvia::worker_signal& signal, std::promise<void>& started, std::atomic_bool& stop_requested) {
    started.set_value();
    co_await signal.wait();
    co_return !payload_value.empty() && stop_requested.load();
}

// A moved-from result can still borrow its owner. Track those borrows without
// relying on a library's string layout.
class delivery_borrow final {
public:
    explicit delivery_borrow(std::atomic_uint& borrows) noexcept :
        borrows_(&borrows) {
        borrows_->fetch_add(1);
    }
    delivery_borrow(const delivery_borrow&) = delete;
    delivery_borrow& operator=(const delivery_borrow&) = delete;
    delivery_borrow(delivery_borrow&& other) noexcept :
        delivery_borrow(*other.borrows_) {}
    delivery_borrow& operator=(delivery_borrow&&) = delete;
    ~delivery_borrow() {
        borrows_->fetch_sub(1);
    }

private:
    std::atomic_uint* borrows_;
};

ruvia::task<delivery_borrow> return_delivery_borrow(std::atomic_uint& borrows, bool fail) {
    if (fail) {
        throw std::runtime_error("delivery failed");
    }
    co_return delivery_borrow(borrows);
}

ruvia::task<delivery_borrow> return_cold_delivery_borrow(delivery_borrow borrow) {
    co_return std::move(borrow);
}

struct owned_result final {
    owned_result(std::size_t count, char fill, payload_counter* resource) :
        bytes_(count, fill, resource) {}
    tracked_payload bytes_;
};

ruvia::task<owned_result> wait_and_return(tracked_payload payload_value, payload_counter& result_resource, ruvia::worker_signal& signal, std::promise<void>& started) {
    started.set_value();
    co_await signal.wait();
    owned_result result_value(2048, 'r', &result_resource);
    if (payload_value.empty()) {
        throw std::runtime_error("payload unexpectedly empty");
    }
    co_return result_value;
}

ruvia::task<owned_result> return_with_payload(tracked_payload payload_value, payload_counter& result_resource) {
    owned_result result_value(2048, 's', &result_resource);
    if (payload_value.empty()) {
        throw std::runtime_error("payload unexpectedly empty");
    }
    co_return result_value;
}

ruvia::task<ruvia::wait_result<owned_result>> wait_for_owned_result(tracked_payload frame_payload, ruvia::one_shot_receiver<owned_result>& receiver, ruvia::stop_token token) {
    static_cast<void>(frame_payload);
    co_return co_await receiver.wait({.stop_token_ = std::move(token)});
}

struct throw_on_second_move final {
    throw_on_second_move(payload_counter& resource, int& moves) :
        bytes_(2048, 'm', &resource),
        moves_(&moves) {}
    throw_on_second_move(const throw_on_second_move&) = delete;
    throw_on_second_move& operator=(const throw_on_second_move&) = delete;
    throw_on_second_move(throw_on_second_move&& other) :
        bytes_(std::move(other.bytes_)),
        moves_(other.moves_) {
        if (++*moves_ == 2) {
            throw std::runtime_error("result extraction failed");
        }
    }
    throw_on_second_move& operator=(throw_on_second_move&&) = delete;

    tracked_payload bytes_;
    int* moves_;
};

ruvia::task<throw_on_second_move> wait_and_return_throwing_result(tracked_payload payload_value, payload_counter& result_resource, int& moves, ruvia::worker_signal& signal, std::promise<void>& started) {
    started.set_value();
    co_await signal.wait();
    if (payload_value.empty()) {
        throw std::runtime_error("payload unexpectedly empty");
    }
    throw_on_second_move result(result_resource, moves);
    co_return result;
}

ruvia::task<void> await_throwing_result(ruvia::task<throw_on_second_move>& operation) {
    static_cast<void>(co_await std::move(operation));
}

ruvia::task<owned_result> await_scoped_result(ruvia::task<owned_result>& operation) {
    co_return co_await std::move(operation);
}

ruvia::task<bool> await_scoped_bool(ruvia::task<bool>& operation) {
    co_return co_await std::move(operation);
}

ruvia::task<void> complete_immediately() {
    co_return;
}

ruvia::task<std::unique_ptr<int>> use_capability_after_release(
    ruvia::worker_signal& release, test_scoped_capability& capability) {
    co_await release.wait();
    capability.use();
    co_return std::make_unique<int>(42);
}

ruvia::task<void> join_operation_scope(ruvia::operation_scope& operations) {
    co_await operations.close_and_join();
}

struct reentrant_retirement_stats final {
    bool child_spawned_{};
    bool pending_operations_at_spawn_{};
    int expirations_at_spawn_{};
    std::size_t bytes_at_spawn_{};
    std::size_t allocations_after_join_{};
    std::size_t bytes_after_join_{};
    int expirations_after_join_{};
};

ruvia::task<void> join_and_observe_task(ruvia::operation_scope& scope, payload_counter& resource, int& expired_count, reentrant_retirement_stats& stats) {
    co_await scope.close_and_join();
    stats.allocations_after_join_ = resource.live_allocations();
    stats.bytes_after_join_ = resource.live_bytes();
    stats.expirations_after_join_ = expired_count;
}

struct reentrant_frame_input final {
    reentrant_frame_input(payload_counter* resource, ruvia::task_scope& children, ruvia::operation_scope& parent_scope, payload_counter& counting_resource_value, int& expired_count, reentrant_retirement_stats& stats) :
        payload_(1024, 'r', resource),
        children_(&children),
        parent_scope_(&parent_scope),
        counting_resource_(&counting_resource_value),
        expired_count_(&expired_count),
        stats_(&stats) {}
    reentrant_frame_input(const reentrant_frame_input&) = delete;
    reentrant_frame_input& operator=(const reentrant_frame_input&) = delete;
    reentrant_frame_input(reentrant_frame_input&& other) noexcept :
        payload_(std::move(other.payload_)),
        children_(std::exchange(other.children_, nullptr)),
        parent_scope_(other.parent_scope_),
        counting_resource_(other.counting_resource_),
        expired_count_(other.expired_count_),
        stats_(other.stats_) {}
    reentrant_frame_input& operator=(reentrant_frame_input&&) = delete;
    ~reentrant_frame_input() noexcept {
        if (children_ == nullptr) {
            return;
        }
        children_->spawn(join_and_observe_task(*parent_scope_, *counting_resource_, *expired_count_, *stats_));
        stats_->child_spawned_ = true;
        stats_->pending_operations_at_spawn_ = parent_scope_->has_pending_operations();
        stats_->expirations_at_spawn_ = *expired_count_;
        stats_->bytes_at_spawn_ = counting_resource_->live_bytes();
    }

    tracked_payload payload_;
    ruvia::task_scope* children_;
    ruvia::operation_scope* parent_scope_;
    payload_counter* counting_resource_;
    int* expired_count_;
    reentrant_retirement_stats* stats_;
};

ruvia::task<void> cold_with_reentrant_input(reentrant_frame_input input) {
    if (input.payload_.empty()) {
        throw std::runtime_error("payload unexpectedly empty");
    }
    co_return;
}

struct task_drop_input final {
    task_drop_input(payload_counter& resource, std::unique_ptr<ruvia::task<void>>& target) :
        payload_(1024, 's', &resource),
        target_(&target) {}
    task_drop_input(const task_drop_input&) = delete;
    task_drop_input& operator=(const task_drop_input&) = delete;
    task_drop_input(task_drop_input&& other) noexcept :
        payload_(std::move(other.payload_)),
        target_(std::exchange(other.target_, nullptr)) {}
    task_drop_input& operator=(task_drop_input&&) = delete;
    ~task_drop_input() {
        if (target_ != nullptr) {
            target_->reset();
        }
    }

    tracked_payload payload_;
    std::unique_ptr<ruvia::task<void>>* target_;
};

ruvia::task<void> cold_with_task_drop(task_drop_input input) {
    if (input.payload_.empty()) {
        throw std::runtime_error("payload unexpectedly empty");
    }
    co_return;
}

ruvia::task<void> run_reentrant_cold_drop(const ruvia::worker_ref& worker_value, ruvia::operation_scope& parent_scope, payload_counter& resource, int& expired_count, reentrant_retirement_stats& stats, bool close_scope = false) {
    ruvia::task_scope children(worker_value);
    {
        auto operation = parent_scope.attach(cold_with_reentrant_input(reentrant_frame_input(&resource, children, parent_scope, resource, expired_count, stats)));
        if (close_scope) {
            parent_scope.close();
        }
        static_cast<void>(operation);
    }
    co_await children.join();
}

}  // namespace ruvia::test::scoped_operation_tests

TEST(Ruvia, scoped_operation_direct_spawn_retires_frame_before_join_and_capability_expiry) {
    using namespace ruvia::test::scoped_operation_tests;
    using ruvia::test::scoped_operation_tests::direct_child_outcome;
    ruvia::event_loop_pool loops({.loop_count_ = 1});
    const auto loop = loops.loop(0);
    loops.start();
    for (auto outcome : {direct_child_outcome::immediate, direct_child_outcome::suspended, direct_child_outcome::failed, direct_child_outcome::cancelled}) {
        SCOPED_TRACE(static_cast<int>(outcome));
        ruvia::test::scoped_operation_tests::direct_retirement_observation observation;
        auto root = loop.submit(ruvia::test::scoped_operation_tests::exercise_direct_retirement(loop.worker(), outcome, observation)).take_value();
        std::move(root).take_value();
        EXPECT_EQ(observation.value_, 42);
        EXPECT_EQ(observation.expirations_, 1);
        EXPECT_TRUE(observation.expired_after_release_);
        EXPECT_TRUE(observation.joined_after_expiry_);
        EXPECT_EQ(observation.cancelled_, outcome == direct_child_outcome::cancelled);
        if (outcome == direct_child_outcome::failed) {
            ASSERT_TRUE(observation.failure_ != nullptr);
            EXPECT_THROW(std::rethrow_exception(observation.failure_), std::runtime_error);
        } else {
            EXPECT_TRUE(observation.failure_ == nullptr);
        }
    }
    loops.request_stop();
    loops.join();
}

TEST(Ruvia, scoped_operation_nested_creation_during_parameter_move_keeps_frames_independent) {
    using namespace ruvia::test::scoped_operation_tests;
    struct frame_input final {
        frame_input(tracked_payload outer, payload_counter& inner, std::optional<ruvia::task<void>>& sibling) :
            outer_(std::move(outer)),
            inner_(inner),
            sibling_(sibling) {
            sibling_.emplace(cold_with_payload(tracked_payload(32, 'i', &inner_)));
        }
        frame_input(frame_input&& other) :
            frame_input(std::move(other.outer_), other.inner_, other.sibling_) {}

        tracked_payload outer_;
        payload_counter& inner_;
        std::optional<ruvia::task<void>>& sibling_;
    };
    const auto make_outer = [](frame_input input) -> ruvia::task<void> {
        static_cast<void>(input);
        co_return;
    };
    asio::io_context io_context;
    ruvia::event_loop_attachment attachment(io_context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    const auto worker = loop.worker();
    asio::post(io_context, [&] {
        payload_counter outer, inner;
        std::optional<ruvia::task<void>> sibling;
        ruvia::operation_scope scope(worker);
        auto task = scope.attach(make_outer(frame_input(tracked_payload(64, 'o', &outer), inner, sibling)));
        ASSERT_TRUE(task.valid());
        EXPECT_EQ(outer.live_bytes(), 64U);
        scope.close();
        EXPECT_FALSE(task.valid());
        EXPECT_EQ(outer.live_bytes(), 0U);
        ASSERT_TRUE(sibling && sibling->valid());
        EXPECT_EQ(inner.live_bytes(), 32U);
        sibling.reset();
        EXPECT_EQ(inner.live_bytes(), 0U);
        attachment.request_stop();
    });
    attachment.run();
}

TEST(Ruvia, scoped_operation_cold_frame_cleanup_can_reenter_scope_close) {
    using namespace ruvia::test::scoped_operation_tests;
    asio::io_context io_context;
    ruvia::event_loop_attachment attachment(io_context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    const auto worker = loop.worker();
    asio::post(io_context, [&] {
        ruvia::operation_scope scope(worker);
        payload_counter resource;
        int retired = 0;
        int expired = 0;
        bool premature_expiry = false;
        std::size_t bytes_at_expire = (std::numeric_limits<std::size_t>::max)();
        test_scoped_capability capability(scope, expired, &resource, &bytes_at_expire);
        auto first = scope.attach(ruvia::test::scoped_operation_tests::cold_with_reentrant_close(ruvia::test::scoped_operation_tests::closing_frame_input(tracked_payload(1024, 'a', &resource), scope, retired, expired, premature_expiry)));
        auto second = scope.attach(ruvia::test::scoped_operation_tests::cold_with_reentrant_close(ruvia::test::scoped_operation_tests::closing_frame_input(tracked_payload(1024, 'b', &resource), scope, retired, expired, premature_expiry)));
        scope.close();
        EXPECT_EQ(retired, 2);
        EXPECT_EQ(expired, 1);
        EXPECT_FALSE(premature_expiry);
        EXPECT_FALSE(scope.active());
        EXPECT_FALSE(scope.has_pending_operations());
        EXPECT_EQ(resource.live_allocations(), 0U);
        EXPECT_EQ(bytes_at_expire, 0U);
        scope.close();
        EXPECT_EQ(retired, 2);
        EXPECT_EQ(expired, 1);
        attachment.request_stop();
    });
    attachment.run();
}

TEST(Ruvia, scoped_operation_dropping_cold_frame_can_close_scope) {
    using namespace ruvia::test::scoped_operation_tests;
    asio::io_context io_context;
    ruvia::event_loop_attachment attachment(io_context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    const auto worker = loop.worker();
    asio::post(io_context, [&] {
        ruvia::operation_scope scope(worker);
        payload_counter resource;
        int retired = 0;
        int expired = 0;
        bool premature_expiry = false;
        std::size_t bytes_at_expire = std::numeric_limits<std::size_t>::max();
        test_scoped_capability capability(scope, expired, &resource, &bytes_at_expire);
        auto sibling = scope.attach(ruvia::test::scoped_operation_tests::cold_with_reentrant_close(ruvia::test::scoped_operation_tests::closing_frame_input(tracked_payload(1024, 'a', &resource), scope, retired, expired, premature_expiry)));
        {
            auto dropped = scope.attach(ruvia::test::scoped_operation_tests::cold_with_reentrant_close(ruvia::test::scoped_operation_tests::closing_frame_input(tracked_payload(1024, 'b', &resource), scope, retired, expired, premature_expiry)));
        }
        EXPECT_FALSE(scope.active());
        EXPECT_FALSE(scope.has_pending_operations());
        EXPECT_FALSE(sibling.valid());
        EXPECT_EQ(retired, 2);
        EXPECT_EQ(expired, 1);
        EXPECT_FALSE(premature_expiry);
        EXPECT_EQ(bytes_at_expire, 0U);
        attachment.request_stop();
    });
    attachment.run();
}

TEST(Ruvia, scoped_operation_scope_close_allows_retiring_frame_to_drop_its_task) {
    using namespace ruvia::test::scoped_operation_tests;
    asio::io_context io_context;
    ruvia::event_loop_attachment attachment(io_context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    const auto worker = loop.worker();
    asio::post(io_context, [&] {
        ruvia::operation_scope scope(worker);
        payload_counter resource;
        int expired = 0;
        std::size_t bytes_at_expire = std::numeric_limits<std::size_t>::max();
        test_scoped_capability capability(scope, expired, &resource, &bytes_at_expire);
        std::unique_ptr<ruvia::task<void>> operation;
        operation = std::make_unique<ruvia::task<void>>(scope.attach(cold_with_task_drop(task_drop_input(resource, operation))));

        scope.close();

        EXPECT_EQ(operation, nullptr);
        EXPECT_FALSE(scope.has_pending_operations());
        EXPECT_EQ(expired, 1);
        EXPECT_EQ(bytes_at_expire, 0U);
        attachment.request_stop();
    });
    attachment.run();
}

TEST(Ruvia, scoped_operation_close_and_join_releases_frame_before_expiring_capabilities) {
    using namespace ruvia::test::scoped_operation_tests;
    ruvia::event_loop_pool loops({.loop_count_ = 1});
    const auto loop = loops.loop(0);
    const auto worker_value = loop.worker();
    ruvia::worker_signal signal(worker_value);
    ruvia::operation_scope scope(worker_value);
    int expired_count = 0;
    payload_counter parameter_resource;
    std::size_t bytes_at_expire = static_cast<std::size_t>(-1);
    bool lease_active = false;
    bool lease_at_expire = true;
    std::optional<test_scoped_capability> capability;
    auto started_promise = std::promise<void>();
    auto started = started_promise.get_future();
    std::optional<ruvia::task<void>> operation;
    loops.start();
    loop.submit([&]() -> ruvia::task<void> {
        capability.emplace(scope, expired_count, &parameter_resource, &bytes_at_expire, &lease_active, &lease_at_expire);
        // Only the coroutine frame owns payload storage during the observation.
        operation.emplace(scope.attach(wait_with_payload(tracked_payload(1024, 'p', &parameter_resource), signal, started_promise, frame_lease(lease_active))));
        co_return;
    }())
        .take_value()
        .take_value();
    auto operation_root = loop.submit(await_scoped_operation(*operation)).take_value();
    started.get();

    auto join_root = loop.submit(join_and_observe_bytes(scope, parameter_resource)).take_value();
    const auto notified = loop.worker().post([&] {
        signal.notify();
    });
    const auto bytes_at_join = std::move(join_root).take_value();
    std::move(operation_root).take_value();

    EXPECT_TRUE(notified == ruvia::post_status::accepted);
    EXPECT_EQ(expired_count, 1);
    EXPECT_EQ(bytes_at_expire, 0U);
    EXPECT_EQ(parameter_resource.live_allocations(), 0U);
    EXPECT_EQ(bytes_at_join, 0U);
    EXPECT_TRUE(!lease_at_expire);
    EXPECT_TRUE(!lease_active);
    loops.request_stop();
    loops.join();
}

TEST(Ruvia, scoped_operation_exception_releases_frame_before_expiring_capabilities) {
    using namespace ruvia::test::scoped_operation_tests;
    ruvia::event_loop_pool loops({.loop_count_ = 1});
    const auto loop = loops.loop(0);
    const auto worker_value = loop.worker();
    ruvia::worker_signal signal(worker_value);
    ruvia::operation_scope scope(worker_value);
    int expired_count = 0;
    payload_counter resource;
    std::size_t bytes_at_expire = static_cast<std::size_t>(-1);
    std::optional<test_scoped_capability> capability;
    std::promise<void> started_promise;
    auto started = started_promise.get_future();
    std::optional<ruvia::task<void>> operation;
    loops.start();
    loop.submit([&]() -> ruvia::task<void> {
        capability.emplace(scope, expired_count, &resource, &bytes_at_expire);
        operation.emplace(scope.attach(wait_then_throw(tracked_payload(1024, 'x', &resource), signal, started_promise)));
        co_return;
    }())
        .take_value()
        .take_value();
    auto operation_root = loop.submit(await_scoped_operation(*operation)).take_value();
    started.get();

    auto join_root = loop.submit(join_and_observe_bytes(scope, resource)).take_value();
    const auto notified = loop.worker().post([&] {
        signal.notify();
    });
    EXPECT_EQ(std::move(join_root).take_value(), 0U);
    try {
        std::move(operation_root).take_value();
        ADD_FAILURE() << "tracked operation did not rethrow the user failure";
    } catch (const std::runtime_error& error) {
        EXPECT_STREQ(error.what(), "operation failure");
    }
    EXPECT_TRUE(notified == ruvia::post_status::accepted);
    EXPECT_EQ(expired_count, 1);
    EXPECT_EQ(bytes_at_expire, 0U);
    EXPECT_EQ(resource.live_allocations(), 0U);
    loops.request_stop();
    loops.join();
}

TEST(Ruvia, scoped_operation_cooperative_cancellation_releases_frame_before_expiring_capabilities) {
    using namespace ruvia::test::scoped_operation_tests;
    ruvia::event_loop_pool loops({.loop_count_ = 1});
    const auto loop = loops.loop(0);
    const auto worker_value = loop.worker();
    ruvia::worker_signal signal(worker_value);
    ruvia::operation_scope scope(worker_value);
    int expired_count = 0;
    payload_counter resource;
    std::size_t bytes_at_expire = static_cast<std::size_t>(-1);
    std::optional<test_scoped_capability> capability;
    std::promise<void> started_promise;
    auto started = started_promise.get_future();
    std::atomic_bool stop_requested{false};
    std::optional<ruvia::task<bool>> operation;
    loops.start();
    loop.submit([&]() -> ruvia::task<void> {
        capability.emplace(scope, expired_count, &resource, &bytes_at_expire);
        operation.emplace(scope.attach(wait_then_observe_cancellation(tracked_payload(1024, 'x', &resource), signal, started_promise, stop_requested)));
        co_return;
    }())
        .take_value()
        .take_value();
    auto operation_root = loop.submit(await_scoped_bool(*operation)).take_value();
    started.get();

    auto join_root = loop.submit(join_and_observe_bytes(scope, resource)).take_value();
    stop_requested.store(true);
    const auto notified = loop.worker().post([&] {
        signal.notify();
    });
    EXPECT_EQ(std::move(join_root).take_value(), 0U);
    EXPECT_TRUE(std::move(operation_root).take_value());
    EXPECT_TRUE(notified == ruvia::post_status::accepted);
    EXPECT_EQ(expired_count, 1);
    EXPECT_EQ(bytes_at_expire, 0U);
    EXPECT_EQ(resource.live_allocations(), 0U);
    loops.request_stop();
    loops.join();
}

TEST(Ruvia, scoped_operation_seal_retires_capabilities_when_last_operation_finishes) {
    using namespace ruvia::test::scoped_operation_tests;
    auto exercise = [](const ruvia::worker_ref& worker) -> ruvia::task<void> {
        ruvia::operation_scope scope(worker);
        int expired_count = 0;
        bool lease_active = false;
        bool lease_at_expire = true;
        test_scoped_capability capability(scope, expired_count, nullptr, nullptr, &lease_active, &lease_at_expire);
        ruvia::worker_signal signal(worker);
        ruvia::stop_source stop;
        auto last_status = ruvia::sleep_status::elapsed;
        ruvia::task_scope first(worker);
        ruvia::task_scope last(worker);
        payload_counter cold_resource;
        auto oldest = scope.attach(cold_with_payload(tracked_payload(1024, 'o', &cold_resource)));
        first.spawn(scope.attach([](ruvia::worker_signal& completion) -> ruvia::task<void> {
            co_await completion.wait();
        }(signal)));
        auto sibling = std::make_unique<ruvia::task<void>>(scope.attach(cold_with_payload(tracked_payload(1024, 's', &cold_resource))));
        auto newest = scope.attach(cold_with_task_drop(task_drop_input(cold_resource, sibling)));
        last.spawn(scope.attach([](const ruvia::worker_ref& target, ruvia::stop_token token, frame_lease lease, ruvia::sleep_status& status) -> ruvia::task<void> {
            static_cast<void>(lease);
            status = co_await ruvia::sleep_for(target, std::chrono::hours(1), std::move(token));
        }(worker, stop.token(), frame_lease(lease_active), last_status)));

        scope.seal();
        EXPECT_FALSE(oldest.valid());
        EXPECT_FALSE(newest.valid());
        EXPECT_EQ(sibling, nullptr);
        EXPECT_EQ(cold_resource.live_bytes(), 0U);
        capability.use();
        signal.notify();
        co_await first.join();
        capability.use();

        stop.request_stop();
        co_await last.join();
        EXPECT_EQ(last_status, ruvia::sleep_status::cancelled);
        EXPECT_EQ(expired_count, 1);
        EXPECT_FALSE(lease_at_expire);
        EXPECT_THROW(capability.use(), std::logic_error);

        scope.close();
        EXPECT_EQ(expired_count, 1);
    };

    decltype(auto) context = ruvia::test::new_test_io_context();
    ruvia::event_loop_attachment attachment(context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    ruvia::test::run_worker_tasks(attachment, exercise(loop.worker()));
}

TEST(Ruvia, scoped_operation_reuses_worker_timer_and_signal_across_scopes) {
    using namespace ruvia::test::scoped_operation_tests;
    const auto exercise = [](const ruvia::worker_ref& worker) -> ruvia::task<void> {
        ruvia::worker_signal tick(worker);
        int ticks = 0;
        ruvia::worker_timer_registration timer;
        const auto wait_for_tick = [](const ruvia::worker_ref& target, ruvia::worker_signal& completed, int& count, ruvia::worker_timer_registration& registration) -> ruvia::task<int> {
            // A due timer completes on a later worker turn, without a timed sleep.
            const auto on_tick = [&completed, &count](ruvia::worker_timer_status status) noexcept {
                EXPECT_EQ(status, ruvia::worker_timer_status::expired);
                ++count;
                completed.notify();
            };
            if (!registration.schedule(target, std::chrono::steady_clock::now(), on_tick)) {
                throw std::runtime_error("worker rejected the timer");
            }
            co_await completed.wait();
            co_return count;
        };

        int first_expirations = 0;
        ruvia::operation_scope first(worker);
        test_scoped_capability first_capability(first, first_expirations);
        for (const int expected : {1, 2}) {
            EXPECT_EQ(co_await first_capability.attach(wait_for_tick(worker, tick, ticks, timer)), expected);
            EXPECT_FALSE(first.has_pending_operations());
            EXPECT_EQ(first_expirations, 0);
        }
        co_await first.close_and_join();
        EXPECT_EQ(first_expirations, 1);

        int second_expirations = 0;
        ruvia::operation_scope second(worker);
        test_scoped_capability second_capability(second, second_expirations);
        EXPECT_EQ(co_await second_capability.attach(wait_for_tick(worker, tick, ticks, timer)), 3);
        EXPECT_FALSE(second.has_pending_operations());
        EXPECT_EQ(second_expirations, 0);
        co_await second.close_and_join();
        EXPECT_EQ(second_expirations, 1);
        EXPECT_EQ(first_expirations, 1);
    };

    decltype(auto) context = ruvia::test::new_test_io_context();
    ruvia::event_loop_attachment attachment(context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    ruvia::test::run_worker_tasks(attachment, exercise(loop.worker()));
}

TEST(Ruvia, scoped_operation_result_survives_join_after_frame_release) {
    using namespace ruvia::test::scoped_operation_tests;
    ruvia::event_loop_pool loops({.loop_count_ = 1});
    const auto loop = loops.loop(0);
    const auto worker_value = loop.worker();
    ruvia::worker_signal signal(worker_value);
    ruvia::operation_scope scope(worker_value);
    int expired_count = 0;
    payload_counter parameter_resource;
    payload_counter result_resource;
    const auto allocations_per_result = [&] {
        const tracked_payload sample(2048, 'r', &result_resource);
        return result_resource.live_allocations();
    }();
    std::size_t bytes_at_expire = static_cast<std::size_t>(-1);
    std::optional<test_scoped_capability> capability;
    std::promise<void> started_promise;
    auto started = started_promise.get_future();
    std::optional<ruvia::task<owned_result>> operation;
    loops.start();
    loop.submit([&]() -> ruvia::task<void> {
        capability.emplace(scope, expired_count, &parameter_resource, &bytes_at_expire);
        auto source = scope.attach(wait_and_return(tracked_payload(1024, 'p', &parameter_resource), result_resource, signal, started_promise));
        operation.emplace(std::move(source));
        EXPECT_FALSE(source.valid());
        EXPECT_TRUE(operation->valid());
        EXPECT_TRUE(scope.has_pending_operations());
        co_return;
    }())
        .take_value()
        .take_value();
    auto operation_root = loop.submit(await_scoped_result(*operation)).take_value();
    started.get();

    auto join_root = loop.submit(join_and_observe_bytes(scope, parameter_resource)).take_value();
    const auto notified = loop.worker().post([&] {
        signal.notify();
    });
    EXPECT_EQ(std::move(join_root).take_value(), 0U);
    {
        owned_result result_value = std::move(operation_root).take_value();
        EXPECT_FALSE(scope.has_pending_operations());
        EXPECT_TRUE(notified == ruvia::post_status::accepted);
        EXPECT_EQ(expired_count, 1);
        EXPECT_EQ(bytes_at_expire, 0U);
        EXPECT_EQ(parameter_resource.live_allocations(), 0U);
        EXPECT_EQ(result_value.bytes_.size(), 2048U);
        EXPECT_EQ(result_resource.live_allocations(), allocations_per_result);
        {
            const auto repeat = [](const ruvia::worker_ref& worker, payload_counter& parameters, payload_counter& results) -> ruvia::task<owned_result> {
                ruvia::operation_scope repeated_scope(worker);
                co_return co_await repeated_scope.attach(return_with_payload(tracked_payload(1024, 'q', &parameters), results));
            };
            auto repeated_result = loop.submit(repeat(worker_value, parameter_resource, result_resource)).take_value().take_value();
            EXPECT_EQ(parameter_resource.live_allocations(), 0U);
            EXPECT_EQ(result_resource.live_allocations(), 2 * allocations_per_result);
            EXPECT_EQ(result_value.bytes_.find_first_not_of('r'), std::string::npos);
            EXPECT_EQ(repeated_result.bytes_.size(), 2048U);
            EXPECT_EQ(repeated_result.bytes_.find_first_not_of('s'), std::string::npos);
        }
        EXPECT_EQ(result_resource.live_allocations(), allocations_per_result);
    }
    EXPECT_EQ(result_resource.live_allocations(), 0U);
    loops.request_stop();
    loops.join();
}

TEST(Ruvia, scoped_operation_publishes_one_owned_root_result_after_close) {
    using namespace ruvia::test::scoped_operation_tests;
    payload_counter frame_resource;
    payload_counter result_resource;
    int writes = 0;
    auto root = [&] {
        decltype(auto) context = ruvia::test::new_test_io_context();
        ruvia::event_loop_attachment attachment(context, {.queue_capacity_ = 8, .blocking_pool_ = nullptr});
        const auto loop = attachment.loop();
        const auto& worker = loop.worker();
        ruvia::operation_scope scope(worker);
        ruvia::worker_signal started(worker);
        ruvia::worker_signal release(worker);

        const auto produce = [](tracked_payload input, ruvia::worker_signal& entered, ruvia::worker_signal& resume, ruvia::operation_scope& operations, int& write_count, payload_counter& result_allocations) -> ruvia::task<owned_result> {
            entered.notify();
            co_await resume.wait();
            EXPECT_FALSE(operations.active());
            EXPECT_EQ(input.size(), 1024U);
            ++write_count;
            co_return owned_result(2048, 'r', &result_allocations);
        };
        std::optional<ruvia::root_task<owned_result>> pending;
        asio::post(context, [&] {
            pending.emplace(loop.submit(scope.attach(produce(tracked_payload(1024, 'p', &frame_resource), started, release, scope, writes, result_resource))).take_value());
        });
        context.poll();
        const auto close = [](ruvia::worker_signal& entered, ruvia::worker_signal& resume, const ruvia::root_task<owned_result>& result, const ruvia::worker_ref& target, ruvia::operation_scope& operations, const payload_counter& frame_allocations) -> ruvia::task<void> {
            co_await entered.wait();
            EXPECT_FALSE(result.ready());
            // Post the release so close_and_join seals the running operation first.
            asio::post(ruvia::asio_executor(target), [&resume] {
                resume.notify();
            });
            co_await operations.close_and_join();
            EXPECT_FALSE(operations.has_pending_operations());
            EXPECT_EQ(frame_allocations.live_allocations(), 0U);
        };
        ruvia::test::run_worker_tasks(attachment, close(started, release, *pending, worker, scope, frame_resource));
        return std::move(*pending);
    }();

    EXPECT_EQ(writes, 1);
    ASSERT_TRUE(root.ready());
    {
        const auto result = std::move(root).take_value();
        EXPECT_THROW(static_cast<void>(std::move(root).take_value()), std::logic_error);
        EXPECT_EQ(result_resource.live_allocations(), 1U);
        EXPECT_EQ(result.bytes_.size(), 2048U);
        EXPECT_EQ(result.bytes_.find_first_not_of('r'), std::string::npos);
    }
    EXPECT_EQ(result_resource.live_allocations(), 0U);
}

TEST(Ruvia, scoped_operation_join_waits_for_both_independently_ready_root_results) {
    using namespace ruvia::test::scoped_operation_tests;
    decltype(auto) context = ruvia::test::new_test_io_context();
    ruvia::event_loop_attachment attachment(context, {.queue_capacity_ = 8, .blocking_pool_ = nullptr});
    const auto loop = attachment.loop();
    const auto& worker = loop.worker();
    ruvia::worker_signal release_early(worker);
    ruvia::worker_signal release_late(worker);
    ruvia::operation_scope operations(worker);
    int expired_count = 0;
    std::optional<test_scoped_capability> capability;

    const auto produce = [](ruvia::worker_signal& release, int value) -> ruvia::task<std::unique_ptr<int>> {
        co_await release.wait();
        co_return std::make_unique<int>(value);
    };
    std::optional<ruvia::root_task<std::unique_ptr<int>>> late_opt;
    std::optional<ruvia::root_task<std::unique_ptr<int>>> early_opt;
    asio::post(context, [&] {
        capability.emplace(operations, expired_count);
        late_opt.emplace(loop.submit(operations.attach(produce(release_late, 29))).take_value());
        early_opt.emplace(loop.submit(operations.attach(produce(release_early, 17))).take_value());
    });
    context.poll();
    auto& late = *late_opt;
    auto& early = *early_opt;

    const auto close = [](ruvia::operation_scope& scope, const int& expirations) -> ruvia::task<void> {
        co_await scope.close_and_join();
        EXPECT_FALSE(scope.has_pending_operations());
        EXPECT_EQ(expirations, 1);
    };
    auto joined = loop.submit(close(operations, expired_count)).take_value();
    context.poll();
    EXPECT_FALSE(operations.active());

    EXPECT_TRUE(worker.post([&release_early] {
        release_early.notify();
    }).ok());
    context.poll();
    EXPECT_TRUE(early.ready());
    EXPECT_FALSE(late.ready());
    EXPECT_FALSE(joined.ready());
    EXPECT_TRUE(operations.has_pending_operations());
    EXPECT_EQ(expired_count, 0);

    EXPECT_TRUE(worker.post([&release_late] {
        release_late.notify();
    }).ok());
    context.poll();
    ASSERT_TRUE(joined.ready());
    std::move(joined).take_value();
    attachment.request_stop();
    attachment.run();

    ASSERT_TRUE(early.ready());
    ASSERT_TRUE(late.ready());
    const auto early_result = std::move(early).take_value();
    const auto late_result = std::move(late).take_value();
    ASSERT_TRUE(early_result);
    ASSERT_TRUE(late_result);
    EXPECT_EQ(*early_result, 17);
    EXPECT_EQ(*late_result, 29);
}

TEST(Ruvia, scoped_operation_can_swap_pending_root_results_during_join) {
    using namespace ruvia::test::scoped_operation_tests;
    payload_counter result_resource;
    auto [first_slot, second_slot] = [&] {
        decltype(auto) context = ruvia::test::new_test_io_context();
        ruvia::event_loop_attachment attachment(context, {.queue_capacity_ = 8, .blocking_pool_ = nullptr});
        const auto loop = attachment.loop();
        const auto& worker = loop.worker();
        ruvia::worker_signal release(worker);
        ruvia::operation_scope operations(worker);

        const auto produce = [](ruvia::worker_signal& resume, payload_counter& result_allocations, std::size_t size, char fill) -> ruvia::task<owned_result> {
            co_await resume.wait();
            co_return owned_result(size, fill, &result_allocations);
        };
        std::optional<ruvia::root_task<owned_result>> first_opt;
        std::optional<ruvia::root_task<owned_result>> second_opt;
        asio::post(context, [&] {
            first_opt.emplace(loop.submit(operations.attach(produce(release, result_resource, 1024, 'a'))).take_value());
            second_opt.emplace(loop.submit(operations.attach(produce(release, result_resource, 2048, 'b'))).take_value());
        });
        context.poll();
        auto& first = *first_opt;
        auto& second = *second_opt;

        auto joined = loop.submit(join_operation_scope(operations)).take_value();
        context.poll();
        EXPECT_FALSE(joined.ready());
        EXPECT_FALSE(first.ready());
        EXPECT_FALSE(second.ready());
        std::swap(first, second);

        EXPECT_TRUE(worker.post([&release] {
            release.notify();
        }).ok());
        attachment.request_stop();
        attachment.run();
        std::move(joined).take_value();
        return std::pair{std::move(first), std::move(second)};
    }();

    ASSERT_TRUE(first_slot.ready());
    ASSERT_TRUE(second_slot.ready());
    EXPECT_EQ(result_resource.live_allocations(), 2U);
    {
        const auto result = std::move(first_slot).take_value();
        EXPECT_EQ(result.bytes_.size(), 2048U);
        EXPECT_EQ(result.bytes_.find_first_not_of('b'), std::string::npos);
    }
    EXPECT_EQ(result_resource.live_allocations(), 1U);
    {
        const auto result = std::move(second_slot).take_value();
        EXPECT_EQ(result.bytes_.size(), 1024U);
        EXPECT_EQ(result.bytes_.find_first_not_of('a'), std::string::npos);
    }
    EXPECT_EQ(result_resource.live_allocations(), 0U);
}

TEST(Ruvia, scoped_operation_join_leaves_result_consumer_owned_by_task_scope) {
    using namespace ruvia::test::scoped_operation_tests;
    auto exercise = [](const ruvia::worker_ref& worker) -> ruvia::task<void> {
        ruvia::worker_signal release_result(worker);
        ruvia::worker_signal result_received(worker);
        ruvia::worker_signal finish_consumer(worker);
        std::unique_ptr<int> result;
        bool consumer_finished = false;
        const auto consume = [](ruvia::task<std::unique_ptr<int>> pending, std::unique_ptr<int>& destination, ruvia::worker_signal& received, ruvia::worker_signal& finish, bool& finished) -> ruvia::task<void> {
            destination = co_await std::move(pending);
            received.notify();
            co_await finish.wait();
            finished = true;
        };
        ruvia::task_scope children(worker);
        {
            payload_counter cold_resource;
            int expired_count = 0;
            ruvia::operation_scope operations(worker);
            test_scoped_capability capability(operations, expired_count);
            auto cold = capability.attach(cold_with_payload(tracked_payload(1024, 'c', &cold_resource)));
            children.spawn(consume(capability.attach(use_capability_after_release(release_result, capability)), result, result_received, finish_consumer, consumer_finished));
            EXPECT_GT(cold_resource.live_bytes(), 0U);

            ruvia::task_scope closer(worker);
            closer.spawn(join_operation_scope(operations));
            EXPECT_FALSE(operations.active());
            EXPECT_TRUE(operations.has_pending_operations());
            EXPECT_EQ(cold_resource.live_bytes(), 0U);
            EXPECT_EQ(expired_count, 0);

            release_result.notify();
            co_await closer.join();
            EXPECT_FALSE(operations.has_pending_operations());
            EXPECT_THROW(capability.use(), std::logic_error);
            operations.close();
            EXPECT_EQ(expired_count, 1);
        }

        // Closing the operation arena did not join or stop its result consumer.
        co_await result_received.wait();
        EXPECT_EQ(result ? *result : 0, 42);
        EXPECT_EQ(children.size(), 1U);
        EXPECT_FALSE(children.stop_requested());
        EXPECT_FALSE(consumer_finished);
        finish_consumer.notify();
        co_await children.join();
        EXPECT_TRUE(consumer_finished);
    };

    decltype(auto) context = ruvia::test::new_test_io_context();
    ruvia::event_loop_attachment attachment(context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    ruvia::test::run_worker_tasks(attachment, exercise(loop.worker()));
}

TEST(Ruvia, scoped_operation_join_retires_frame_when_owned_result_and_stop_compete) {
    using namespace ruvia::test::scoped_operation_tests;
    auto exercise = [](const ruvia::worker_ref& worker, bool stop_first) -> ruvia::task<void> {
        using outcome_type = ruvia::wait_result<owned_result>;
        using completion_type = ruvia::task_completion_result<outcome_type>;
        payload_counter parameter_resource;
        payload_counter result_resource;
        auto [producer, receiver] = ruvia::make_one_shot<owned_result>(worker);
        ruvia::stop_source stop;
        ruvia::worker_signal delivered(worker);
        std::optional<completion_type> completion;
        {
            ruvia::operation_scope scope(worker);
            int expired_count = 0;
            std::size_t bytes_at_expire = std::numeric_limits<std::size_t>::max();
            test_scoped_capability capability(scope, expired_count, &parameter_resource, &bytes_at_expire);
            ruvia::async_start(scope.attach(wait_for_owned_result(tracked_payload(1024, 'p', &parameter_resource), receiver, stop.token())), asio::bind_executor(ruvia::asio_executor(worker), [&](completion_type&& result) {
                EXPECT_FALSE(scope.has_pending_operations());
                EXPECT_EQ(parameter_resource.live_allocations(), 0U);
                EXPECT_FALSE(completion.has_value());
                completion.emplace(std::move(result));
                delivered.notify();
            }));

            // Run both events in one worker turn, after join seals the scope
            // but before the result or cancellation can resume the waiter.
            const auto posted = worker.post([&] {
                EXPECT_FALSE(scope.active());
                EXPECT_TRUE(scope.has_pending_operations());
                EXPECT_EQ(expired_count, 0);
                if (stop_first) {
                    stop.request_stop();
                }
                if (!producer.complete(owned_result(2048, 'r', &result_resource)).accepted()) {
                    ADD_FAILURE() << "one-shot rejected the owned result";
                    receiver.close();
                }
                if (!stop_first) {
                    stop.request_stop();
                }
            });
            if (!posted.ok()) {
                ADD_FAILURE() << "worker rejected the competing events";
                receiver.close();
            }
            co_await scope.close_and_join();
            EXPECT_FALSE(scope.has_pending_operations());
            EXPECT_EQ(expired_count, 1);
            EXPECT_EQ(bytes_at_expire, 0U);
            EXPECT_THROW(capability.use(), std::logic_error);
            co_await delivered.wait();
        }

        EXPECT_EQ(result_resource.live_allocations(), 1U);
        auto& completed = completion.value();
        if (const auto* failure = std::get_if<std::exception_ptr>(&completed)) {
            std::rethrow_exception(*failure);
        }
        auto& outcome = std::get<outcome_type>(completed);
        const auto check_payload = [](outcome_type&& result) {
            ASSERT_TRUE(result.has_value());
            const auto value = std::move(result).take_value();
            EXPECT_EQ(value.bytes_.size(), 2048U);
            EXPECT_EQ(value.bytes_.find_first_not_of('r'), std::string::npos);
        };
        if (stop_first) {
            EXPECT_EQ(outcome.status(), ruvia::wait_status::cancelled);
            check_payload(co_await receiver.wait());
        } else {
            check_payload(std::move(outcome));
        }
        EXPECT_EQ(result_resource.live_allocations(), 0U);
    };

    for (const bool stop_first : {false, true}) {
        SCOPED_TRACE(stop_first ? "stop before result" : "result before stop");
        decltype(auto) context = ruvia::test::new_test_io_context();
        ruvia::event_loop_attachment attachment(context, {.queue_capacity_ = 8, .blocking_pool_ = nullptr});
        const auto loop = attachment.loop();
        ruvia::test::run_worker_tasks(attachment, exercise(loop.worker(), stop_first));
    }
}

TEST(Ruvia, root_result_publication_retires_delivery_borrows_before_get_returns) {
    using namespace ruvia::test::scoped_operation_tests;
    ruvia::event_loop_pool loops({.loop_count_ = 1});
    const auto loop = loops.loop(0);
    loops.start();
    std::atomic_uint borrows{0};
    for (unsigned repeat = 0; repeat != 64; ++repeat) {
        auto root = loop.submit(return_delivery_borrow(borrows, false)).take_value();
        {
            auto result_value = std::move(root).take_value();
            EXPECT_EQ(borrows.load(), 1U);
        }
        EXPECT_EQ(borrows.load(), 0U);
        auto failed = loop.submit(return_delivery_borrow(borrows, true)).take_value();
        EXPECT_TRUE(ruvia::test::throws_on([&] {
            (void)std::move(failed).take_value();
        }));
        EXPECT_EQ(borrows.load(), 0U);
    }
    loops.request_stop();
    loops.join();
}

TEST(Ruvia, root_rejected_launch_retires_cold_input_before_publishing_failure) {
    using namespace ruvia::test::scoped_operation_tests;
    ruvia::event_loop_pool loops({.loop_count_ = 1});
    const auto loop = loops.loop(0);
    std::atomic_uint borrows{0};
    EXPECT_TRUE(loop.worker().post([] {
        throw std::runtime_error("stop launch queue");
    }) == ruvia::post_status::accepted);
    auto root = loop.submit(return_cold_delivery_borrow(delivery_borrow(borrows))).take_value();
    EXPECT_EQ(borrows.load(), 1U);
    loops.start();
    EXPECT_TRUE(ruvia::test::throws_on([&] {
        (void)std::move(root).take_value();
    }));
    EXPECT_EQ(borrows.load(), 0U);
    EXPECT_TRUE(ruvia::test::throws_on([&] {
        loops.join();
    }));
}

TEST(Ruvia, scoped_operation_result_move_failure_releases_frame_before_join) {
    using namespace ruvia::test::scoped_operation_tests;
    ruvia::event_loop_pool loops({.loop_count_ = 1});
    const auto loop = loops.loop(0);
    const auto worker_value = loop.worker();
    ruvia::worker_signal signal(worker_value);
    ruvia::operation_scope scope(worker_value);
    payload_counter parameter_resource;
    payload_counter result_resource;
    int moves = 0;
    int expired_count = 0;
    std::size_t bytes_at_expire = std::numeric_limits<std::size_t>::max();
    std::optional<test_scoped_capability> capability;
    std::promise<void> started_promise;
    auto started = started_promise.get_future();
    std::optional<ruvia::task<throw_on_second_move>> operation;
    loops.start();
    loop.submit([&]() -> ruvia::task<void> {
        capability.emplace(scope, expired_count, &parameter_resource, &bytes_at_expire);
        operation.emplace(scope.attach(wait_and_return_throwing_result(tracked_payload(1024, 'p', &parameter_resource), result_resource, moves, signal, started_promise)));
        co_return;
    }())
        .take_value()
        .take_value();
    auto operation_root = loop.submit(await_throwing_result(*operation)).take_value();
    started.get();

    auto join_root = loop.submit(join_and_observe_bytes(scope, parameter_resource)).take_value();
    const auto notified = loop.worker().post([&] {
        signal.notify();
    });
    EXPECT_EQ(std::move(join_root).take_value(), 0U);
    bool failed_at_extraction = false;
    try {
        std::move(operation_root).take_value();
    } catch (const std::runtime_error& error) {
        failed_at_extraction = std::string_view(error.what()) == "result extraction failed";
    }
    EXPECT_TRUE(failed_at_extraction);
    EXPECT_TRUE(notified == ruvia::post_status::accepted);
    EXPECT_EQ(moves, 2);
    EXPECT_EQ(expired_count, 1);
    EXPECT_EQ(bytes_at_expire, 0U);
    EXPECT_EQ(parameter_resource.live_allocations(), 0U);
    EXPECT_EQ(result_resource.live_allocations(), 0U);
    loops.request_stop();
    loops.join();
}

TEST(Ruvia, scoped_operation_scope_close_reclaims_cold_frame_before_capability_expiry) {
    using namespace ruvia::test::scoped_operation_tests;
    asio::io_context io_context;
    ruvia::event_loop_attachment attachment(io_context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    const auto worker = loop.worker();
    asio::post(io_context, [&] {
        ruvia::operation_scope scope(worker);
        payload_counter resource;
        int expired_count = 0;
        std::size_t bytes_at_expire = std::numeric_limits<std::size_t>::max();
        test_scoped_capability capability(scope, expired_count, &resource, &bytes_at_expire);
        auto operation = scope.attach(cold_with_payload(tracked_payload(1024, 'p', &resource)));
        EXPECT_TRUE(resource.live_allocations() != 0);
        scope.close();
        EXPECT_EQ(expired_count, 1);
        EXPECT_EQ(bytes_at_expire, 0U);
        EXPECT_EQ(resource.live_allocations(), 0U);
        EXPECT_EQ(resource.live_bytes(), 0U);
        EXPECT_TRUE(!scope.has_pending_operations());
        // The expired public operation may remain alive after its frame is gone.
        static_cast<void>(operation);
        attachment.request_stop();
    });
    attachment.run();
}

TEST(Ruvia, scoped_operation_expired_by_scope_close_rejects_start) {
    using namespace ruvia::test::scoped_operation_tests;
    ruvia::event_loop_pool loops({.loop_count_ = 1});
    const auto loop = loops.loop(0);
    payload_counter resource;
    loops.start();
    {
        ruvia::operation_scope scope(loop.worker());
        std::optional<ruvia::task<void>> operation;
        loop.submit([&]() -> ruvia::task<void> {
            operation.emplace(scope.attach(cold_with_payload(tracked_payload(1024, 'p', &resource))));
            EXPECT_TRUE(resource.live_bytes() > 0U);
            scope.close();
            EXPECT_EQ(resource.live_bytes(), 0U);
            co_return;
        }())
            .take_value()
            .take_value();

        auto expired_root = loop.submit(await_scoped_operation(*operation)).take_value();
        bool rejected_as_expired = false;
        try {
            std::move(expired_root).take_value();
        } catch (const std::logic_error&) {
            rejected_as_expired = true;
        }
        EXPECT_TRUE(rejected_as_expired);
    }
    loops.request_stop();
    loops.join();
    EXPECT_EQ(resource.live_allocations(), 0U);
    EXPECT_EQ(resource.live_bytes(), 0U);
}

TEST(Ruvia, event_loop_submit_rejects_live_scoped_task_before_cross_worker_handoff) {
    using namespace ruvia::test::scoped_operation_tests;
    asio::io_context owner_io;
    asio::io_context other_io;
    ruvia::event_loop_attachment owner(owner_io, {.queue_capacity_ = 1, .blocking_pool_ = nullptr});
    ruvia::event_loop_attachment other(other_io, {.blocking_pool_ = nullptr});
    const auto owner_loop = owner.loop();
    const auto other_loop = other.loop();
    ruvia::operation_scope scope(owner_loop.worker());
    payload_counter resource;
    std::optional<ruvia::task<int>> operation;
    const auto value_on_owner = [](tracked_payload input, const ruvia::worker_ref& bound_worker) -> ruvia::task<int> {
        EXPECT_TRUE(bound_worker.is_current());
        co_return static_cast<int>(input.size());
    };

    {
        const ruvia::event_loop_runner_guard runner(owner);
        operation.emplace(scope.attach(value_on_owner(tracked_payload(1024, 'p', &resource), owner_loop.worker())));
        EXPECT_THROW((void)other_loop.submit(std::move(*operation)), std::logic_error);
        EXPECT_TRUE(operation->valid());
        EXPECT_EQ(resource.live_allocations(), 1U);

        ASSERT_TRUE(owner_loop.worker().post([] {}).accepted());
        auto rejected = owner_loop.submit(std::move(*operation));
        ASSERT_EQ(rejected.status(), ruvia::post_status::queue_full);
        operation.emplace(std::move(rejected).take_rejected());

        auto stopping = ruvia::event_loop{}.submit(std::move(*operation));
        ASSERT_EQ(stopping.status(), ruvia::post_status::stopping);
        operation.emplace(std::move(stopping).take_rejected());
    }
    {
        const ruvia::event_loop_runner_guard runner(other);
        EXPECT_THROW((void)owner_loop.submit(std::move(*operation)), std::logic_error);
        EXPECT_THROW((void)other_loop.submit(std::move(*operation)), std::logic_error);
        EXPECT_TRUE(operation->valid());
    }

    owner_io.poll();
    std::optional<ruvia::root_task<int>> root;
    {
        const ruvia::event_loop_runner_guard runner(owner);
        root.emplace(owner_loop.submit(std::move(*operation)).take_value());
    }
    owner_io.poll();
    ASSERT_TRUE(root->ready());
    EXPECT_EQ(std::move(*root).take_value(), 1024);
    EXPECT_EQ(resource.live_allocations(), 0U);
    EXPECT_FALSE(scope.has_pending_operations());

    owner.request_stop();
    other.request_stop();
    owner.run();
    other.run();
}

TEST(Ruvia, event_loop_submit_admits_empty_and_expired_scoped_tasks_before_reporting_failure) {
    using namespace ruvia::test::scoped_operation_tests;
    asio::io_context owner_io;
    asio::io_context other_io;
    ruvia::event_loop_attachment owner(owner_io, {.blocking_pool_ = nullptr});
    ruvia::event_loop_attachment other(other_io, {.blocking_pool_ = nullptr});
    const auto owner_loop = owner.loop();
    const auto other_loop = other.loop();
    ruvia::operation_scope scope(owner_loop.worker());
    const auto must_not_run = []() -> ruvia::task<void> {
        ADD_FAILURE() << "expired scoped task ran";
        co_return;
    };
    std::optional<ruvia::task<void>> empty;
    std::optional<ruvia::task<void>> expired;
    {
        const ruvia::event_loop_runner_guard runner(owner);
        empty.emplace(scope.attach(must_not_run()));
        expired.emplace(std::move(*empty));
        scope.close();
    }
    auto empty_result = other_loop.submit(std::move(*empty));
    auto expired_result = other_loop.submit(std::move(*expired));
    ASSERT_TRUE(empty_result.accepted());
    ASSERT_TRUE(expired_result.accepted());
    auto empty_root = std::move(empty_result).take_value();
    auto expired_root = std::move(expired_result).take_value();

    other_io.poll();
    ASSERT_TRUE(empty_root.ready());
    ASSERT_TRUE(expired_root.ready());
    EXPECT_THROW(std::move(empty_root).take_value(), std::logic_error);
    EXPECT_THROW(std::move(expired_root).take_value(), std::logic_error);

    owner.request_stop();
    other.request_stop();
    owner.run();
    other.run();
}

TEST(Ruvia, asio_scoped_start_retires_foreign_completion_on_start_worker_before_delivery) {
    using namespace ruvia::test::scoped_operation_tests;
    asio::io_context owner_io;
    asio::io_context handler_io;
    ruvia::event_loop_attachment attachment(owner_io, {.blocking_pool_ = nullptr});
    const auto loop = attachment.loop();
    const auto worker = loop.worker();
    ruvia::operation_scope scope(worker);
    payload_counter frames;
    ruvia::move_only_function<void()> finish;
    const auto produce = [&](tracked_payload frame) -> ruvia::task<int> {
        (void)co_await ruvia::async_asio([&](auto handler) {
            finish = [handler = std::move(handler)]() mutable {
                handler(std::error_code{});
            };
        });
        EXPECT_FALSE(worker.is_current());
        co_return static_cast<int>(frame.size());
    };
    bool delivered = false;
    asio::post(owner_io, [&] {
        ruvia::async_start(scope.attach(produce(tracked_payload(1024, 'p', &frames))),
            asio::bind_executor(handler_io.get_executor(), [&](ruvia::task_completion_result<int>&& value) {
            EXPECT_TRUE(handler_io.get_executor().running_in_this_thread());
            EXPECT_FALSE(worker.is_current());
            EXPECT_EQ(std::get<0>(value), 1024);
            EXPECT_EQ(frames.live_allocations(), 0U);
            EXPECT_FALSE(scope.has_pending_operations());
            delivered = true;
        }));
        scope.seal();
    });
    owner_io.poll();
    ASSERT_TRUE(finish);
    attachment.request_stop();
    owner_io.poll();
    // No root_task owns this initiation. A suspended scoped task still
    // needs the actual starting worker, not the handler's executor.
    EXPECT_TRUE(attachment.valid());
    std::thread producer([&] {
        finish();
    });
    producer.join();
    EXPECT_EQ(frames.live_allocations(), 1U);
    attachment.run();
    EXPECT_FALSE(attachment.valid());
    EXPECT_FALSE(delivered);
    handler_io.run();
    EXPECT_TRUE(delivered);
}

TEST(Ruvia, asio_deferred_start_rejects_task_expired_before_initiation) {
    using namespace ruvia::test::scoped_operation_tests;
    asio::io_context io;
    ruvia::event_loop_attachment attachment(io, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    const auto worker = loop.worker();
    asio::post(io, [&] {
        ruvia::operation_scope scope(worker);
        auto operation = scope.attach([]() -> ruvia::task<void> {
            ADD_FAILURE() << "expired task ran";
            co_return;
        }());
        auto deferred = ruvia::async_start(std::move(operation), asio::deferred);
        scope.close();

        auto completion = asio::bind_executor(io.get_executor(), [](std::exception_ptr) {
            ADD_FAILURE() << "rejected initiation delivered a completion";
        });
        EXPECT_THROW(std::move(deferred)(std::move(completion)), std::logic_error);
        attachment.request_stop();
    });
    attachment.run();
}

TEST(Ruvia, asio_start_rejects_live_scoped_task_before_cross_worker_handoff) {
    using namespace ruvia::test::scoped_operation_tests;
    asio::io_context owner_io;
    asio::io_context other_io;
    ruvia::event_loop_attachment owner(owner_io, {.blocking_pool_ = nullptr});
    ruvia::event_loop_attachment other(other_io, {.blocking_pool_ = nullptr});
    const auto owner_loop = owner.loop();
    ruvia::operation_scope scope(owner_loop.worker());
    payload_counter resource;
    std::size_t runs = 0;
    const auto work = [](tracked_payload input, const ruvia::worker_ref& bound_worker, std::size_t& started_count) -> ruvia::task<int> {
        EXPECT_TRUE(bound_worker.is_current());
        ++started_count;
        co_return static_cast<int>(input.size());
    };
    std::optional<ruvia::task<int>> immediate;
    auto deferred = [&] {
        const ruvia::event_loop_runner_guard runner(owner);
        immediate.emplace(scope.attach(work(tracked_payload(1024, 'i', &resource), owner_loop.worker(), runs)));
        return ruvia::async_start(scope.attach(work(tracked_payload(2048, 'd', &resource), owner_loop.worker(), runs)), asio::deferred);
    }();

    int delivered = 0;
    const auto completion = [&] {
        return asio::bind_executor(owner_io.get_executor(), [&](ruvia::task_completion_result<int>&& result) {
            ASSERT_EQ(result.index(), 0U);
            delivered += std::get<0>(result);
        });
    };
    {
        const ruvia::event_loop_runner_guard runner(other);
        EXPECT_THROW(ruvia::async_start(std::move(*immediate), completion()), std::logic_error);
        EXPECT_THROW((void)ruvia::as_awaitable(std::move(*immediate)), std::logic_error);
        EXPECT_THROW(std::move(deferred)(completion()), std::logic_error);
        EXPECT_TRUE(immediate->valid());
        EXPECT_EQ(resource.live_allocations(), 2U);
        EXPECT_EQ(runs, 0U);
    }
    {
        const ruvia::event_loop_runner_guard runner(owner);
        ruvia::async_start(std::move(*immediate), completion());
        std::move(deferred)(completion());
        EXPECT_EQ(runs, 2U);
        EXPECT_EQ(resource.live_allocations(), 0U);
        EXPECT_FALSE(scope.has_pending_operations());
    }
    owner_io.poll();
    EXPECT_EQ(delivered, 3072);
    owner.request_stop();
    other.request_stop();
    owner.run();
    other.run();
}

TEST(Ruvia, asio_start_rolls_back_when_allocator_expires_task) {
    using namespace ruvia::test::scoped_operation_tests;
    asio::io_context io;
    ruvia::event_loop_attachment attachment(io, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    const auto worker = loop.worker();
    asio::post(io, [&] {
        ruvia::operation_scope scope(worker);
        ruvia::test::scoped_operation_tests::payload_counter allocations;
        auto operation = scope.attach([]() -> ruvia::task<void> {
            ADD_FAILURE() << "expired task ran";
            co_return;
        }());
        auto completion = asio::bind_allocator(ruvia::test::scoped_operation_tests::closing_allocator<int>(scope, allocations), asio::bind_executor(io.get_executor(), [](std::exception_ptr) {
            ADD_FAILURE() << "rejected initiation delivered a completion";
        }));
        EXPECT_THROW(ruvia::async_start(std::move(operation), std::move(completion)), std::logic_error);
        EXPECT_EQ(allocations.live_allocations(), 0U);
        attachment.request_stop();
    });
    attachment.run();
}

TEST(Ruvia, scoped_operation_created_after_scope_close_discards_cold_frame) {
    using namespace ruvia::test::scoped_operation_tests;
    ruvia::event_loop_pool loops({.loop_count_ = 1});
    const auto loop = loops.loop(0);
    ruvia::operation_scope scope(loop.worker());
    payload_counter resource;
    scope.close();

    std::optional<ruvia::task<void>> operation;
    loops.start();
    loop.submit([&]() -> ruvia::task<void> {
        operation.emplace(scope.attach(cold_with_payload(tracked_payload(1024, 'p', &resource))));
        EXPECT_EQ(resource.live_allocations(), 0U);
        EXPECT_EQ(resource.live_bytes(), 0U);
        co_return;
    }())
        .take_value()
        .take_value();

    auto expired_root = loop.submit(await_scoped_operation(*operation)).take_value();
    bool rejected_as_expired = false;
    try {
        std::move(expired_root).take_value();
    } catch (const std::logic_error&) {
        rejected_as_expired = true;
    }
    EXPECT_TRUE(rejected_as_expired);
    loops.request_stop();
    loops.join();

    EXPECT_EQ(resource.live_allocations(), 0U);
    EXPECT_EQ(resource.live_bytes(), 0U);
}

TEST(Ruvia, scoped_operation_cold_frame_drop_allows_reentrant_parent_join) {
    using namespace ruvia::test::scoped_operation_tests;
    ruvia::event_loop_pool loops({.loop_count_ = 1});
    const auto loop = loops.loop(0);
    const auto worker_value = loop.worker();
    ruvia::operation_scope parent_scope(worker_value);
    payload_counter resource;
    int expired_count = 0;
    std::size_t bytes_at_expire = std::numeric_limits<std::size_t>::max();
    std::optional<test_scoped_capability> capability;
    reentrant_retirement_stats stats;

    loops.start();
    loop.submit([&]() -> ruvia::task<void> {
        capability.emplace(parent_scope, expired_count, &resource, &bytes_at_expire);
        co_await run_reentrant_cold_drop(worker_value, parent_scope, resource, expired_count, stats);
    }())
        .take_value()
        .take_value();

    EXPECT_TRUE(stats.child_spawned_);
    EXPECT_TRUE(stats.pending_operations_at_spawn_);
    EXPECT_EQ(stats.expirations_at_spawn_, 0);
    EXPECT_TRUE(stats.bytes_at_spawn_ > 0U);
    EXPECT_EQ(expired_count, 1);
    EXPECT_EQ(bytes_at_expire, 0U);
    EXPECT_EQ(stats.allocations_after_join_, 0U);
    EXPECT_EQ(stats.bytes_after_join_, 0U);
    EXPECT_EQ(stats.expirations_after_join_, 1);
    EXPECT_EQ(resource.live_allocations(), 0U);
    EXPECT_EQ(resource.live_bytes(), 0U);
    EXPECT_TRUE(!parent_scope.has_pending_operations());
    loops.request_stop();
    loops.join();
}

TEST(Ruvia, scoped_operation_completed_operation_rejects_second_await) {
    using namespace ruvia::test::scoped_operation_tests;
    ruvia::event_loop_pool loops({.loop_count_ = 1});
    const auto loop = loops.loop(0);
    const auto worker_value = loop.worker();
    ruvia::operation_scope scope(worker_value);
    std::optional<ruvia::task<void>> operation;
    loops.start();
    loop.submit([&]() -> ruvia::task<void> {
        operation.emplace(scope.attach(complete_immediately()));
        co_return;
    }())
        .take_value()
        .take_value();
    auto first_root = loop.submit(await_scoped_operation(*operation)).take_value();
    std::move(first_root).take_value();

    auto repeated_root = loop.submit(await_scoped_operation(*operation)).take_value();
    bool rejected_as_completed = false;
    try {
        std::move(repeated_root).take_value();
    } catch (const std::logic_error&) {
        rejected_as_completed = true;
    }
    EXPECT_TRUE(rejected_as_completed);
    loops.request_stop();
    loops.join();
    scope.close();
}

TEST(Ruvia, scoped_operation_rejects_empty_task_without_starting) {
    using namespace ruvia::test::scoped_operation_tests;
    ruvia::event_loop_pool loops({.loop_count_ = 1});
    const auto loop = loops.loop(0);
    ruvia::operation_scope scope(loop.worker());
    auto source = complete_immediately();
    auto retained = std::move(source);
    loops.start();
    loop.submit([&]() -> ruvia::task<void> {
        EXPECT_THROW((void)scope.attach(std::move(source)), std::logic_error);
        EXPECT_FALSE(scope.has_pending_operations());
        co_return;
    }())
        .take_value()
        .take_value();

    auto first_root = loop.submit(await_scoped_operation(source)).take_value();
    auto repeated_root = loop.submit(await_scoped_operation(source)).take_value();
    for (auto* root : {&first_root, &repeated_root}) {
        bool rejected = false;
        try {
            std::move(*root).take_value();
        } catch (const std::logic_error&) {
            rejected = true;
        }
        EXPECT_TRUE(rejected);
    }
    EXPECT_FALSE(scope.has_pending_operations());
    loops.request_stop();
    loops.join();
    EXPECT_TRUE(retained.valid());
}

TEST(Ruvia, scoped_operation_scope_drain_allows_reentrant_join_after_all_frames_release) {
    using namespace ruvia::test::scoped_operation_tests;
    ruvia::event_loop_pool loops({.loop_count_ = 1});
    const auto loop = loops.loop(0);
    const auto worker_value = loop.worker();
    ruvia::operation_scope scope(worker_value);
    payload_counter resource;
    int expired_count = 0;
    std::size_t bytes_at_expire = std::numeric_limits<std::size_t>::max();
    std::optional<test_scoped_capability> capability;
    reentrant_retirement_stats stats;
    loops.start();
    loop.submit([&]() -> ruvia::task<void> {
        capability.emplace(scope, expired_count, &resource, &bytes_at_expire);
        co_await run_reentrant_cold_drop(worker_value, scope, resource, expired_count, stats, true);
    }())
        .take_value()
        .take_value();
    EXPECT_TRUE(stats.child_spawned_);
    EXPECT_TRUE(stats.pending_operations_at_spawn_);
    EXPECT_EQ(stats.expirations_at_spawn_, 0);
    EXPECT_TRUE(stats.bytes_at_spawn_ > 0U);
    EXPECT_EQ(expired_count, 1);
    EXPECT_EQ(bytes_at_expire, 0U);
    EXPECT_EQ(stats.allocations_after_join_, 0U);
    EXPECT_EQ(stats.bytes_after_join_, 0U);
    EXPECT_EQ(stats.expirations_after_join_, 1);
    EXPECT_EQ(resource.live_allocations(), 0U);
    EXPECT_TRUE(!scope.has_pending_operations());
    loops.request_stop();
    loops.join();
}

TEST(Ruvia, scoped_operation_join_retires_cold_frames_when_cleanup_drops_a_sibling) {
    using namespace ruvia::test::scoped_operation_tests;
    ruvia::event_loop_pool loops({.loop_count_ = 1});
    const auto loop = loops.loop(0);
    ruvia::operation_scope scope(loop.worker());
    payload_counter resource;
    int expired_count = 0;
    std::size_t bytes_at_expire = std::numeric_limits<std::size_t>::max();
    std::optional<test_scoped_capability> capability;
    std::unique_ptr<ruvia::task<void>> sibling;
    std::optional<ruvia::task<void>> operation;
    loops.start();
    loop.submit([&]() -> ruvia::task<void> {
        capability.emplace(scope, expired_count, &resource, &bytes_at_expire);
        sibling = std::make_unique<ruvia::task<void>>(scope.attach(cold_with_payload(tracked_payload(1024, 'p', &resource))));
        const auto sibling_allocations = resource.live_allocations();
        operation.emplace(scope.attach(cold_with_task_drop(task_drop_input(resource, sibling))));
        EXPECT_EQ(resource.live_allocations(), 2 * sibling_allocations);
        co_return;
    }())
        .take_value()
        .take_value();
    auto joined = loop.submit(join_and_observe_bytes(scope, resource)).take_value();
    EXPECT_EQ(std::move(joined).take_value(), 0U);
    EXPECT_TRUE(sibling == nullptr);
    EXPECT_EQ(expired_count, 1);
    EXPECT_EQ(bytes_at_expire, 0U);
    EXPECT_EQ(resource.live_allocations(), 0U);
    EXPECT_EQ(resource.live_bytes(), 0U);
    EXPECT_TRUE(!scope.has_pending_operations());
    loops.request_stop();
    loops.join();
    static_cast<void>(operation);
}

TEST(Ruvia, scoped_capabilities_copy_move_and_unregister_without_expiring_other_owners) {
    using namespace ruvia::test::scoped_operation_tests;
    asio::io_context io_context;
    ruvia::event_loop_attachment attachment(io_context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    const auto worker = loop.worker();
    asio::post(io_context, [&] {
        ruvia::operation_scope scope(worker);
        int expired_count = 0;
        int discarded_count = 0;
        test_scoped_capability tail(scope, expired_count);
        test_scoped_capability source(scope, expired_count);
        std::optional<test_scoped_capability> discarded(std::in_place, scope, discarded_count);
        test_scoped_capability moved(std::move(source));
        EXPECT_THROW(source.use(), std::logic_error);
        test_scoped_capability copied(moved);
        discarded.reset();
        EXPECT_EQ(expired_count, 0);
        scope.close();
        EXPECT_EQ(expired_count, 3);
        EXPECT_EQ(discarded_count, 0);

        test_scoped_capability expired_copy(copied);
        for (const auto* capability : {&source, &moved, &copied, &tail, &expired_copy}) {
            bool rejected = false;
            try {
                capability->use();
            } catch (const std::logic_error&) {
                rejected = true;
            }
            EXPECT_TRUE(rejected);
        }
        scope.close();
        EXPECT_EQ(expired_count, 3);
        attachment.request_stop();
    });
    attachment.run();
}

TEST(Ruvia, scoped_capability_cleanup_can_destroy_its_owner_and_a_sibling) {
    using namespace ruvia::test::scoped_operation_tests;
    asio::io_context io_context;
    ruvia::event_loop_attachment attachment(io_context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    const auto worker = loop.worker();
    asio::post(io_context, [&] {
        ruvia::operation_scope scope(worker);
        payload_counter resource;
        int expired_count = 0;
        bool expired_before_cleanup = false;
        std::unique_ptr<retiring_capability> self;
        auto sibling = std::make_unique<retiring_capability>(scope, resource, expired_count, expired_before_cleanup, nullptr, nullptr);
        self = std::make_unique<retiring_capability>(scope, resource, expired_count, expired_before_cleanup, &self, &sibling);
        scope.close();
        EXPECT_TRUE(self == nullptr);
        EXPECT_TRUE(sibling == nullptr);
        EXPECT_TRUE(expired_before_cleanup);
        EXPECT_EQ(expired_count, 1);
        EXPECT_EQ(resource.live_allocations(), 0U);
        EXPECT_EQ(resource.live_bytes(), 0U);
        attachment.request_stop();
    });
    attachment.run();
}

TEST(Ruvia, scoped_capability_cleanup_can_reenter_scope_close) {
    using namespace ruvia::test::scoped_operation_tests;
    asio::io_context io_context;
    ruvia::event_loop_attachment attachment(io_context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    const auto worker = loop.worker();
    asio::post(io_context, [&] {
        ruvia::operation_scope scope(worker);
        int expired = 0;
        struct reentrant_closer final {
            void expire() noexcept {
                ++*expired_;
                scope_->close();
            }

            ruvia::operation_scope* scope_;
            int* expired_;
        } state{&scope, &expired};
        ruvia::capability_registration<&reentrant_closer::expire> registration(scope, state);
        scope.close();
        EXPECT_EQ(expired, 1);
        attachment.request_stop();
    });
    attachment.run();
}

TEST(Ruvia, scoped_capability_reentrant_join_waits_for_cleanup) {
    using namespace ruvia::test::scoped_operation_tests;
    struct reentrant_join_case final {
        struct state final {
            void expire() noexcept {
                *cleanup_active_ = true;
                children_->spawn(join(*this));
                *cleanup_active_ = false;
            }

            std::unique_ptr<ruvia::operation_scope>* scope_;
            ruvia::task_scope* children_;
            bool* cleanup_active_;
            bool* joined_during_cleanup_;
        };
        static ruvia::task<void> join(state& value) {
            co_await (*value.scope_)->close_and_join();
            *value.joined_during_cleanup_ = *value.cleanup_active_;
            value.scope_->reset();
        }
        static ruvia::task<void> drive(const ruvia::worker_ref& worker, bool& joined_during_cleanup) {
            auto scope = std::make_unique<ruvia::operation_scope>(worker);
            ruvia::task_scope children(worker);
            bool cleanup_active = false;
            state value{&scope, &children, &cleanup_active, &joined_during_cleanup};
            ruvia::capability_registration<&state::expire> capability(*scope, value);
            scope->close();
            co_await children.join();
        }
    };
    ruvia::event_loop_pool loops({.loop_count_ = 1});
    const auto loop = loops.loop(0);
    bool joined_during_cleanup = false;
    auto root = loop.submit(reentrant_join_case::drive(loop.worker(), joined_during_cleanup)).take_value();
    loops.start();
    std::move(root).take_value();
    EXPECT_TRUE(!joined_during_cleanup);
    loops.request_stop();
    loops.join();
}

TEST(Ruvia, scoped_capability_cleanup_can_reenter_scope_close_during_join_resume) {
    using namespace ruvia::test::scoped_operation_tests;
    ruvia::event_loop_pool loops({.loop_count_ = 1});
    const auto loop = loops.loop(0);
    const auto worker_value = loop.worker();
    ruvia::worker_signal signal(worker_value);
    ruvia::operation_scope scope(worker_value);
    int expired = 0;
    struct reentrant_closer final {
        void expire() noexcept {
            ++*expired_;
            scope_->close();
        }

        ruvia::operation_scope* scope_;
        int* expired_;
    } state{&scope, &expired};
    std::optional<ruvia::capability_registration<&reentrant_closer::expire>> registration;
    struct concurrent_join_case final {
        static ruvia::task<void> wait_for_signal(ruvia::worker_signal& sig) {
            static_cast<void>(co_await sig.wait());
        }
        static ruvia::task<void> run_operation(ruvia::task<void>& op) {
            co_await std::move(op);
        }
        static ruvia::task<void> run_join(ruvia::operation_scope& target_scope, bool& completed) {
            co_await target_scope.close_and_join();
            completed = true;
        }
        static ruvia::task<void> drive(const ruvia::worker_ref& worker, ruvia::worker_signal& sig, ruvia::operation_scope& target_scope, std::optional<ruvia::capability_registration<&reentrant_closer::expire>>& reg, reentrant_closer& closer_state, bool& completed) {
            reg.emplace(target_scope, closer_state);
            auto op = target_scope.attach(wait_for_signal(sig));
            ruvia::task_scope tasks(worker);
            tasks.spawn(run_operation(op));
            tasks.spawn(run_join(target_scope, completed));
            sig.notify();
            co_await tasks.join();
        }
    };
    bool joined_completed = false;
    loops.start();
    auto root = loop.submit(concurrent_join_case::drive(worker_value, signal, scope, registration, state, joined_completed)).take_value();
    std::move(root).take_value();
    EXPECT_TRUE(joined_completed);
    EXPECT_EQ(expired, 1);
    loops.request_stop();
    loops.join();
}

TEST(Ruvia, scoped_operation_close_drain_allows_reentrant_join_to_destroy_scope_inline) {
    using namespace ruvia::test::scoped_operation_tests;
    ruvia::event_loop_pool loops({.loop_count_ = 1});
    const auto loop = loops.loop(0);
    const auto worker_value = loop.worker();
    payload_counter resource;
    int expired_count = 0;
    bool join_destroyed_scope = false;
    struct inline_destroy_input final {
        inline_destroy_input(payload_counter& res, ruvia::task_scope& children, std::unique_ptr<ruvia::operation_scope>& owned_scope, int& expired, bool& destroyed) :
            payload_(512, 'd', &res),
            children_(&children),
            owned_scope_(&owned_scope),
            expired_(&expired),
            destroyed_(&destroyed) {}
        inline_destroy_input(const inline_destroy_input&) = delete;
        inline_destroy_input& operator=(const inline_destroy_input&) = delete;
        inline_destroy_input(inline_destroy_input&& other) noexcept :
            payload_(std::move(other.payload_)),
            children_(std::exchange(other.children_, nullptr)),
            owned_scope_(other.owned_scope_),
            expired_(other.expired_),
            destroyed_(other.destroyed_) {}
        inline_destroy_input& operator=(inline_destroy_input&&) = delete;
        static ruvia::task<void> join_and_reset(std::unique_ptr<ruvia::operation_scope>* owned_scope, int* expired, bool* destroyed) {
            co_await (*owned_scope)->close_and_join();
            *destroyed = (*expired == 1);
            owned_scope->reset();
        }
        ~inline_destroy_input() noexcept {
            if (children_ == nullptr) {
                return;
            }
            children_->spawn(join_and_reset(owned_scope_, expired_, destroyed_));
        }
        tracked_payload payload_;
        ruvia::task_scope* children_;
        std::unique_ptr<ruvia::operation_scope>* owned_scope_;
        int* expired_;
        bool* destroyed_;
    };
    struct inline_destroy_case final {
        static ruvia::task<void> cold_body(inline_destroy_input input) {
            static_cast<void>(input);
            co_return;
        }
        static ruvia::task<void> drive(const ruvia::worker_ref& worker, payload_counter& res, int& expired, bool& destroyed) {
            ruvia::task_scope children(worker);
            auto owned_scope = std::make_unique<ruvia::operation_scope>(worker);
            test_scoped_capability capability(*owned_scope, expired);
            {
                auto cold_op = owned_scope->attach(cold_body(inline_destroy_input(res, children, owned_scope, expired, destroyed)));
                owned_scope->close();
            }
            co_await children.join();
        }
    };
    auto root = loop.submit(inline_destroy_case::drive(worker_value, resource, expired_count, join_destroyed_scope)).take_value();
    loops.start();
    std::move(root).take_value();
    EXPECT_TRUE(join_destroyed_scope);
    EXPECT_EQ(expired_count, 1);
    EXPECT_EQ(resource.live_allocations(), 0U);
    loops.request_stop();
    loops.join();
}

TEST(Ruvia, task_is_pointer_sized_and_attached_task_enforces_worker_affinity) {
    using namespace ruvia::test::scoped_operation_tests;
    static_assert(sizeof(ruvia::task<int>) == sizeof(void*));
    static_assert(sizeof(ruvia::task<void>) == sizeof(void*));

    asio::io_context io_context;
    auto attachment = ruvia::event_loop_attachment(io_context, {.queue_capacity_ = 8});
    const auto loop = attachment.loop();
    const auto worker = loop.worker();

    asio::post(io_context, [&] {
        ruvia::operation_scope scope(worker);
        auto op = scope.attach(complete_immediately());
        static_assert(sizeof(op) == sizeof(void*));
        EXPECT_TRUE(op.valid());
        auto moved(std::move(op));
        EXPECT_FALSE(op.valid());
        EXPECT_TRUE(moved.valid());
        scope.close();
        EXPECT_FALSE(moved.valid());

        // Destroying a constructed awaiter before await_suspend() retires the cold
        // scoped task cleanly instead of terminating on a premature running phase.
        {
            ruvia::operation_scope unwind_scope(worker);
            auto unwind_op = unwind_scope.attach(complete_immediately());
            {
                auto awaiter = std::move(unwind_op).operator co_await();
                EXPECT_FALSE(awaiter.await_ready());
            }
            EXPECT_FALSE(unwind_scope.has_pending_operations());
        }

        // Void specializations of wait_result and suspend_race_state work natively.
        {
            auto ok_wait = ruvia::wait_result<void>::from_value();
            EXPECT_TRUE(ok_wait.ok());
            ok_wait.value();
            std::move(ok_wait).take_value();
            const auto cancelled_wait = ruvia::wait_result<void>::from_status(ruvia::wait_status::cancelled);
            EXPECT_FALSE(cancelled_wait.has_value());
            EXPECT_THROW(cancelled_wait.value(), std::logic_error);

            ruvia::suspend_race_state<void> race;
            EXPECT_FALSE(race.complete());
            EXPECT_TRUE(race.take_ready_before_suspend());
        }
        attachment.request_stop();
    });
    attachment.run();

    asio::io_context affinity_context;
    auto affinity_attachment = ruvia::event_loop_attachment(affinity_context, {.queue_capacity_ = 8});
    const auto affinity_loop = affinity_attachment.loop();
    const auto affinity_worker = affinity_loop.worker();

    const ruvia::worker_ref empty_worker;
    EXPECT_THROW((void)ruvia::operation_scope(empty_worker), std::invalid_argument);
    ruvia::operation_scope bound_scope(affinity_worker);

    // Off-worker attach() and capability_registration must fail before linking.
    EXPECT_THROW((void)bound_scope.attach(complete_immediately()), std::logic_error);
    EXPECT_FALSE(bound_scope.has_pending_operations());
    {
        int expired = 0;
        EXPECT_THROW((void)test_scoped_capability(bound_scope, expired), std::logic_error);
        EXPECT_EQ(expired, 0);
    }

    // Awaiting close_and_join() from off the bound worker throws std::logic_error.
    auto join_op = bound_scope.close_and_join();
    EXPECT_THROW((void)join_op.await_ready(), std::logic_error);

    // Starting a bound task from off its bound worker throws std::logic_error;
    // retiring the cold task back on the bound worker succeeds cleanly.
    std::optional<ruvia::task<void>> bound_op;
    ASSERT_TRUE(affinity_worker.post([&] {
        bound_op.emplace(bound_scope.attach(complete_immediately()));
    }).accepted());
    {
        const ruvia::event_loop_runner_guard runner(affinity_attachment);
        affinity_context.poll();
    }
    ASSERT_TRUE(bound_op.has_value());
    EXPECT_THROW((void)std::move(*bound_op).operator co_await(), std::logic_error);
    EXPECT_TRUE(bound_op->valid());
    ASSERT_TRUE(affinity_worker.post([&] {
        bound_op.reset();
        bound_scope.close();
        affinity_attachment.request_stop();
    }).accepted());
    affinity_attachment.run();
}

TEST(RuviaDeathTest, operation_scope_join_terminates_when_destroyed_before_await_resume) {
    using namespace ruvia::test::scoped_operation_tests;
    const auto destroy_join_after_wake_before_resume = [] {
        asio::io_context io_context;
        ruvia::event_loop_attachment attachment(io_context, {.queue_capacity_ = 8});
        const auto loop = attachment.loop();
        const auto worker = loop.worker();
        const ruvia::event_loop_runner_guard runner(attachment);
        ruvia::operation_scope scope(worker);
        ruvia::stop_source stop;
        auto attached = scope.attach([](const ruvia::worker_ref& w, ruvia::stop_token tok) -> ruvia::task<void> {
            (void)co_await ruvia::sleep_for(w, std::chrono::hours(1), std::move(tok));
        }(worker, stop.token()));
        ruvia::task_scope driver(worker);
        driver.spawn(std::move(attached));

        auto join_op = scope.close_and_join();
        ASSERT_FALSE(join_op.await_ready());
        ASSERT_TRUE(join_op.await_suspend(std::noop_coroutine()));
        // Finish the attached operation so finish_retirement_if_idle clears join_continuation_
        // and defers resumption, then let join_op destroy without calling await_resume().
        stop.request_stop();
        while (io_context.poll() != 0U) {
        }
        std::set_terminate([] {
            std::_Exit(EXIT_SUCCESS);
        });
    };
    ASSERT_EXIT(
        {
            destroy_join_after_wake_before_resume();
            std::_Exit(EXIT_FAILURE);
        },
        ::testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(Ruvia, task_valid_concurrent_during_scope_retirement) {
    using namespace ruvia::test::scoped_operation_tests;
    ruvia::event_loop_pool pool({.loop_count_ = 1, .queue_capacity_ = 64});
    pool.start();
    const auto loop = pool.loop(0);
    const auto worker = loop.worker();

    for (int iteration = 0; iteration < 200; ++iteration) {
        std::optional<ruvia::operation_scope> scope;
        std::optional<ruvia::task<void>> attached;
        std::promise<void> attached_ready;
        ASSERT_TRUE(worker.post([&] {
            scope.emplace(worker);
            attached.emplace(scope->attach(complete_immediately()));
            attached_ready.set_value();
        }).accepted());
        attached_ready.get_future().wait();

        std::promise<void> retired;
        ASSERT_TRUE(worker.post([&] {
            scope->close();
            retired.set_value();
        }).accepted());

        bool saw_invalid = false;
        while (attached->valid()) {
            std::this_thread::yield();
        }
        saw_invalid = !attached->valid();
        EXPECT_TRUE(saw_invalid);
        retired.get_future().wait();

        std::promise<void> cleaned;
        ASSERT_TRUE(worker.post([&] {
            attached.reset();
            scope.reset();
            cleaned.set_value();
        }).accepted());
        cleaned.get_future().wait();
    }
    pool.join();
}
