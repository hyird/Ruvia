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
#include "ruvia/capability_scope.h"
#include "ruvia/one_shot.h"
#include "ruvia/stop_token.h"
#include "ruvia/suspend_race.h"
#include "ruvia/task_group.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_pool.h"
#include "ruvia/worker_signal.h"
#include "ruvia/worker_timer.h"
#include "worker_task_fixture.h"

namespace ruvia::test::scoped_operation_tests {

static_assert(!std::is_default_constructible_v<capability_scope>);
static_assert(std::is_constructible_v<capability_scope, const worker_ref&>);
static_assert(!std::is_constructible_v<capability_scope, worker_ref&&>);
static_assert(!std::is_constructible_v<capability_scope, const worker_ref&&>);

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

    closing_allocator(capability_scope& scope, payload_counter& counter) noexcept :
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

    capability_scope* scope_;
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

ruvia::task<void> observe_direct_retirement(ruvia::capability_scope& operations, direct_retirement_observation& observation) {
    co_await operations.close_and_join();
    observation.joined_after_expiry_ = observation.expirations_ == 1 && observation.payload_.expired() && !operations.has_pending_operations();
}

ruvia::task<void> exercise_direct_retirement(ruvia::worker_ref worker, direct_child_outcome outcome, direct_retirement_observation& observation) {
    ruvia::capability_scope operations(worker);
    ruvia::task_group children(worker);
    ruvia::task_group observers(worker);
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

struct attached_worker final {
    asio::io_context io_;
    event_loop_attachment attachment_{io_, {.queue_capacity_ = 8}};
    const event_loop_ref loop_{attachment_.loop()};
    const worker_ref worker_{loop_.worker()};

    void run(const auto& exercise) {
        asio::post(io_, exercise);
        attachment_.run();
    }
};

struct retiring_capability final {
    retiring_capability(ruvia::capability_scope& scope, payload_counter& resource, int& expired_count, bool& expired_before_cleanup, std::unique_ptr<retiring_capability>* self, std::unique_ptr<retiring_capability>* sibling) :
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
    test_scoped_capability(ruvia::capability_scope& scope, int& expired_count, payload_counter* resource = nullptr, std::size_t* bytes_at_expire = nullptr, const bool* lease_active = nullptr, bool* lease_at_expire = nullptr) :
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

struct frame_retirement final {
    payload_counter resource_;
    int expired_{};
    std::size_t bytes_at_expire_{(std::numeric_limits<std::size_t>::max)()};
    std::optional<test_scoped_capability> capability_;

    void observe(capability_scope& scope, const bool* lease_active = nullptr, bool* lease_at_expire = nullptr) {
        capability_.emplace(scope, expired_, &resource_, &bytes_at_expire_, lease_active, lease_at_expire);
    }

    void expect_released() const {
        EXPECT_EQ(expired_, 1);
        EXPECT_EQ(bytes_at_expire_, 0U);
        EXPECT_EQ(resource_.live_allocations(), 0U);
        EXPECT_EQ(resource_.live_bytes(), 0U);
    }
};

struct closing_frames final {
    explicit closing_frames(capability_scope& scope) :
        scope_(scope) {
        frame_.observe(scope_);
    }

    struct input final {
        input(closing_frames& owner, char fill) :
            payload_(1024, fill, &owner.frame_.resource_),
            owner_(&owner) {}
        input(const input&) = delete;
        input& operator=(const input&) = delete;
        input(input&& other) noexcept :
            payload_(std::move(other.payload_)),
            owner_(std::exchange(other.owner_, nullptr)) {}
        input& operator=(input&&) = delete;
        ~input() {
            if (owner_ != nullptr) {
                owner_->scope_.close();
                owner_->scope_.close();
                owner_->premature_expiry_ = owner_->premature_expiry_ || owner_->frame_.expired_ != 0;
                ++owner_->retired_;
            }
        }

        tracked_payload payload_;
        closing_frames* owner_;
    };

    static task<void> cold(input) {
        co_return;
    }

    [[nodiscard]] task<void> attach(char fill) {
        return scope_.attach(cold(input(*this, fill)));
    }

    void expect_closed() const {
        EXPECT_FALSE(scope_.active());
        EXPECT_FALSE(scope_.has_pending_operations());
        EXPECT_EQ(retired_, 2);
        EXPECT_FALSE(premature_expiry_);
        frame_.expect_released();
    }

    capability_scope& scope_;
    frame_retirement frame_;
    int retired_{};
    bool premature_expiry_{};
};

// Start the await on the owner without transferring the attached task to submit().
template <typename value_type>
task<value_type> await_scoped_operation(task<value_type>& operation) {
    co_return co_await std::move(operation);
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

ruvia::task<std::size_t> join_and_observe_bytes(ruvia::capability_scope& scope, const payload_counter& resource) {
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

task<void> await_scoped_operation(task<throw_on_second_move>& operation) {
    static_cast<void>(co_await std::move(operation));
}

template <typename value_type>
struct suspended_operation final {
    worker_pool loops_{{.loop_count_ = 1}};
    const event_loop_ref loop_{loops_.loop(0)};
    const worker_ref worker_{loop_.worker()};
    worker_signal signal_{worker_};
    capability_scope scope_{worker_};
    frame_retirement frame_;
    std::promise<void> started_;
    std::future<void> entered_{started_.get_future()};
    std::optional<task<value_type>> operation_;

    [[nodiscard]] auto start(const auto& make_task, const bool* lease_active = nullptr, bool* lease_at_expire = nullptr) {
        loops_.start();
        const auto attach = [this, &make_task, lease_active, lease_at_expire]() -> task<void> {
            frame_.observe(scope_, lease_active, lease_at_expire);
            auto source = scope_.attach(make_task());
            operation_.emplace(std::move(source));
            EXPECT_FALSE(source.valid());
            EXPECT_TRUE(operation_->valid());
            EXPECT_TRUE(scope_.has_pending_operations());
            co_return;
        };
        loop_.submit(attach()).take_value().take_value();
        auto root = loop_.submit(await_scoped_operation(*operation_)).take_value();
        entered_.get();
        return root;
    }

    void join(std::atomic_bool* stop_requested = nullptr) {
        auto joined = loop_.submit(join_and_observe_bytes(scope_, frame_.resource_)).take_value();
        if (stop_requested != nullptr) {
            stop_requested->store(true);
        }
        const auto notified = loop_.worker().post([this] {
            signal_.notify();
        });
        EXPECT_EQ(std::move(joined).take_value(), 0U);
        EXPECT_TRUE(notified == post_status::accepted);
    }
};

void expect_operation_failure(root_task<void>& root, const char* message) {
    try {
        std::move(root).take_value();
        ADD_FAILURE() << "tracked operation did not rethrow " << message;
    } catch (const std::runtime_error& error) {
        EXPECT_STREQ(error.what(), message);
    }
}

void expect_rejected_await(const event_loop_ref& loop, task<void>& operation) {
    auto root = loop.submit(await_scoped_operation(operation)).take_value();
    EXPECT_THROW(std::move(root).take_value(), std::logic_error);
}

task<void> expired_task() {
    ADD_FAILURE() << "expired task ran";
    co_return;
}

void unexpected_completion(std::exception_ptr) {
    ADD_FAILURE() << "rejected initiation delivered a completion";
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

ruvia::task<void> join_operation_scope(ruvia::capability_scope& operations) {
    co_await operations.close_and_join();
}

struct reentrant_retirement final {
    explicit reentrant_retirement(capability_scope& scope) :
        scope_(scope) {}

    capability_scope& scope_;
    frame_retirement frame_;
    bool child_spawned_{};
    bool pending_operations_at_spawn_{};
    int expirations_at_spawn_{};
    std::size_t bytes_at_spawn_{};
    std::size_t allocations_after_join_{};
    std::size_t bytes_after_join_{};
    int expirations_after_join_{};

    task<void> join() {
        co_await scope_.close_and_join();
        allocations_after_join_ = frame_.resource_.live_allocations();
        bytes_after_join_ = frame_.resource_.live_bytes();
        expirations_after_join_ = frame_.expired_;
    }
};

struct reentrant_frame_input final {
    reentrant_frame_input(task_group& children, reentrant_retirement& stats) :
        payload_(1024, 'r', &stats.frame_.resource_),
        children_(&children),
        stats_(stats) {}
    reentrant_frame_input(const reentrant_frame_input&) = delete;
    reentrant_frame_input& operator=(const reentrant_frame_input&) = delete;
    reentrant_frame_input(reentrant_frame_input&& other) noexcept :
        payload_(std::move(other.payload_)),
        children_(std::exchange(other.children_, nullptr)),
        stats_(other.stats_) {}
    reentrant_frame_input& operator=(reentrant_frame_input&&) = delete;
    ~reentrant_frame_input() noexcept {
        if (children_ == nullptr) {
            return;
        }
        children_->spawn(stats_.join());
        stats_.child_spawned_ = true;
        stats_.pending_operations_at_spawn_ = stats_.scope_.has_pending_operations();
        stats_.expirations_at_spawn_ = stats_.frame_.expired_;
        stats_.bytes_at_spawn_ = stats_.frame_.resource_.live_bytes();
    }

    tracked_payload payload_;
    task_group* children_;
    reentrant_retirement& stats_;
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

enum class retirement_trigger { drop_task,
    close_scope };

task<void> run_reentrant_cold_drop(const worker_ref& worker, reentrant_retirement& stats, retirement_trigger trigger) {
    task_group children(worker);
    {
        auto operation = stats.scope_.attach(cold_with_reentrant_input(reentrant_frame_input(children, stats)));
        if (trigger == retirement_trigger::close_scope) {
            stats.scope_.close();
        }
    }
    co_await children.join();
}

void check_reentrant_retirement(retirement_trigger trigger) {
    worker_pool loops({.loop_count_ = 1});
    const auto loop = loops.loop(0);
    const auto worker = loop.worker();
    capability_scope scope(worker);
    reentrant_retirement stats(scope);
    loops.start();
    const auto exercise = [&worker, &scope, &stats, trigger]() -> task<void> {
        stats.frame_.observe(scope);
        co_await run_reentrant_cold_drop(worker, stats, trigger);
    };
    loop.submit(exercise()).take_value().take_value();

    EXPECT_TRUE(stats.child_spawned_);
    EXPECT_TRUE(stats.pending_operations_at_spawn_);
    EXPECT_EQ(stats.expirations_at_spawn_, 0);
    EXPECT_GT(stats.bytes_at_spawn_, 0U);
    EXPECT_EQ(stats.allocations_after_join_, 0U);
    EXPECT_EQ(stats.bytes_after_join_, 0U);
    EXPECT_EQ(stats.expirations_after_join_, 1);
    stats.frame_.expect_released();
    EXPECT_FALSE(scope.has_pending_operations());
    loops.request_stop();
    loops.join();
}

struct reentrant_closer final {
    void expire() noexcept {
        ++expired_;
        scope_.close();
    }

    capability_scope& scope_;
    int& expired_;
};

}  // namespace ruvia::test::scoped_operation_tests

TEST(Ruvia, scoped_operation_direct_spawn_retires_frame_before_join_and_capability_expiry) {
    using namespace ruvia::test::scoped_operation_tests;
    ruvia::worker_pool loops({.loop_count_ = 1});
    const auto loop = loops.loop(0);
    loops.start();
    for (auto outcome : {direct_child_outcome::immediate, direct_child_outcome::suspended, direct_child_outcome::failed, direct_child_outcome::cancelled}) {
        SCOPED_TRACE(static_cast<int>(outcome));
        direct_retirement_observation observation;
        auto root = loop.submit(exercise_direct_retirement(loop.worker(), outcome, observation)).take_value();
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
    attached_worker owner;
    owner.run([&] {
        payload_counter outer, inner;
        std::optional<ruvia::task<void>> sibling;
        ruvia::capability_scope scope(owner.worker_);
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
        owner.attachment_.request_stop();
    });
}

TEST(Ruvia, scoped_operation_cold_frame_cleanup_can_reenter_scope_close) {
    using namespace ruvia::test::scoped_operation_tests;
    attached_worker owner;
    owner.run([&] {
        ruvia::capability_scope scope(owner.worker_);
        closing_frames frames(scope);
        auto first = frames.attach('a');
        auto second = frames.attach('b');
        scope.close();
        frames.expect_closed();
        scope.close();
        EXPECT_EQ(frames.retired_, 2);
        EXPECT_EQ(frames.frame_.expired_, 1);
        owner.attachment_.request_stop();
    });
}

TEST(Ruvia, scoped_operation_dropping_cold_frame_can_close_scope) {
    using namespace ruvia::test::scoped_operation_tests;
    attached_worker owner;
    owner.run([&] {
        ruvia::capability_scope scope(owner.worker_);
        closing_frames frames(scope);
        auto sibling = frames.attach('a');
        {
            auto dropped = frames.attach('b');
        }
        frames.expect_closed();
        EXPECT_FALSE(sibling.valid());
        owner.attachment_.request_stop();
    });
}

TEST(Ruvia, scoped_operation_scope_close_allows_retiring_frame_to_drop_its_task) {
    using namespace ruvia::test::scoped_operation_tests;
    attached_worker owner;
    owner.run([&] {
        ruvia::capability_scope scope(owner.worker_);
        frame_retirement frame;
        frame.observe(scope);
        std::unique_ptr<ruvia::task<void>> operation;
        operation = std::make_unique<ruvia::task<void>>(scope.attach(cold_with_task_drop(task_drop_input(frame.resource_, operation))));

        scope.close();

        EXPECT_EQ(operation, nullptr);
        EXPECT_FALSE(scope.has_pending_operations());
        frame.expect_released();
        owner.attachment_.request_stop();
    });
}

TEST(Ruvia, scoped_operation_close_and_join_releases_frame_before_expiring_capabilities) {
    using namespace ruvia::test::scoped_operation_tests;
    bool lease_active = false;
    bool lease_at_expire = true;
    suspended_operation<void> run;
    auto root = run.start([&] {
        // Only the coroutine frame owns payload storage during the observation.
        return wait_with_payload(tracked_payload(1024, 'p', &run.frame_.resource_), run.signal_, run.started_, frame_lease(lease_active));
    }, &lease_active, &lease_at_expire);
    run.join();
    std::move(root).take_value();

    run.frame_.expect_released();
    EXPECT_FALSE(lease_at_expire);
    EXPECT_FALSE(lease_active);
    run.loops_.request_stop();
    run.loops_.join();
}

TEST(Ruvia, scoped_operation_exception_releases_frame_before_expiring_capabilities) {
    using namespace ruvia::test::scoped_operation_tests;
    suspended_operation<void> run;
    auto root = run.start([&] {
        return wait_then_throw(tracked_payload(1024, 'x', &run.frame_.resource_), run.signal_, run.started_);
    });
    run.join();
    expect_operation_failure(root, "operation failure");
    run.frame_.expect_released();
    run.loops_.request_stop();
    run.loops_.join();
}

TEST(Ruvia, scoped_operation_cooperative_cancellation_releases_frame_before_expiring_capabilities) {
    using namespace ruvia::test::scoped_operation_tests;
    suspended_operation<bool> run;
    std::atomic_bool stop_requested{false};
    auto root = run.start([&] {
        return wait_then_observe_cancellation(tracked_payload(1024, 'x', &run.frame_.resource_), run.signal_, run.started_, stop_requested);
    });
    run.join(&stop_requested);
    EXPECT_TRUE(std::move(root).take_value());
    run.frame_.expect_released();
    run.loops_.request_stop();
    run.loops_.join();
}

TEST(Ruvia, scoped_operation_seal_retires_capabilities_when_last_operation_finishes) {
    using namespace ruvia::test::scoped_operation_tests;
    auto exercise = [](const ruvia::worker_ref& worker) -> ruvia::task<void> {
        ruvia::capability_scope scope(worker);
        int expired_count = 0;
        bool lease_active = false;
        bool lease_at_expire = true;
        test_scoped_capability capability(scope, expired_count, nullptr, nullptr, &lease_active, &lease_at_expire);
        ruvia::worker_signal signal(worker);
        ruvia::stop_source stop;
        auto last_status = ruvia::sleep_status::elapsed;
        ruvia::task_group first(worker);
        ruvia::task_group last(worker);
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
        ruvia::capability_scope first(worker);
        test_scoped_capability first_capability(first, first_expirations);
        for (const int expected : {1, 2}) {
            EXPECT_EQ(co_await first_capability.attach(wait_for_tick(worker, tick, ticks, timer)), expected);
            EXPECT_FALSE(first.has_pending_operations());
            EXPECT_EQ(first_expirations, 0);
        }
        co_await first.close_and_join();
        EXPECT_EQ(first_expirations, 1);

        int second_expirations = 0;
        ruvia::capability_scope second(worker);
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
    suspended_operation<owned_result> run;
    auto& parameter_resource = run.frame_.resource_;
    payload_counter result_resource;
    const auto allocations_per_result = [&] {
        const tracked_payload sample(2048, 'r', &result_resource);
        return result_resource.live_allocations();
    }();
    auto root = run.start([&] {
        return wait_and_return(tracked_payload(1024, 'p', &parameter_resource), result_resource, run.signal_, run.started_);
    });
    run.join();
    {
        owned_result result_value = std::move(root).take_value();
        EXPECT_FALSE(run.scope_.has_pending_operations());
        run.frame_.expect_released();
        EXPECT_EQ(result_value.bytes_.size(), 2048U);
        EXPECT_EQ(result_resource.live_allocations(), allocations_per_result);
        {
            const auto repeat = [](const ruvia::worker_ref& worker, payload_counter& parameters, payload_counter& results) -> ruvia::task<owned_result> {
                ruvia::capability_scope repeated_scope(worker);
                co_return co_await repeated_scope.attach(return_with_payload(tracked_payload(1024, 'q', &parameters), results));
            };
            auto repeated_result = run.loop_.submit(repeat(run.worker_, parameter_resource, result_resource)).take_value().take_value();
            EXPECT_EQ(parameter_resource.live_allocations(), 0U);
            EXPECT_EQ(result_resource.live_allocations(), 2 * allocations_per_result);
            EXPECT_EQ(result_value.bytes_.find_first_not_of('r'), std::string::npos);
            EXPECT_EQ(repeated_result.bytes_.size(), 2048U);
            EXPECT_EQ(repeated_result.bytes_.find_first_not_of('s'), std::string::npos);
        }
        EXPECT_EQ(result_resource.live_allocations(), allocations_per_result);
    }
    EXPECT_EQ(result_resource.live_allocations(), 0U);
    run.loops_.request_stop();
    run.loops_.join();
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
        ruvia::capability_scope scope(worker);
        ruvia::worker_signal started(worker);
        ruvia::worker_signal release(worker);

        const auto produce = [](tracked_payload input, ruvia::worker_signal& entered, ruvia::worker_signal& resume, ruvia::capability_scope& operations, int& write_count, payload_counter& result_allocations) -> ruvia::task<owned_result> {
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
        const auto close = [](ruvia::worker_signal& entered, ruvia::worker_signal& resume, const ruvia::root_task<owned_result>& result, const ruvia::worker_ref& target, ruvia::capability_scope& operations, const payload_counter& frame_allocations) -> ruvia::task<void> {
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
    ruvia::capability_scope operations(worker);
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

    const auto close = [](ruvia::capability_scope& scope, const int& expirations) -> ruvia::task<void> {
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
        ruvia::capability_scope operations(worker);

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
        ruvia::task_group children(worker);
        {
            payload_counter cold_resource;
            int expired_count = 0;
            ruvia::capability_scope operations(worker);
            test_scoped_capability capability(operations, expired_count);
            auto cold = capability.attach(cold_with_payload(tracked_payload(1024, 'c', &cold_resource)));
            children.spawn(consume(capability.attach(use_capability_after_release(release_result, capability)), result, result_received, finish_consumer, consumer_finished));
            EXPECT_GT(cold_resource.live_bytes(), 0U);

            ruvia::task_group closer(worker);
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
            ruvia::capability_scope scope(worker);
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
                if (!producer.send(owned_result(2048, 'r', &result_resource)).accepted()) {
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
    ruvia::worker_pool loops({.loop_count_ = 1});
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
    ruvia::worker_pool loops({.loop_count_ = 1});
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
    suspended_operation<throw_on_second_move> run;
    payload_counter result_resource;
    int moves = 0;
    auto root = run.start([&] {
        return wait_and_return_throwing_result(tracked_payload(1024, 'p', &run.frame_.resource_), result_resource, moves, run.signal_, run.started_);
    });
    run.join();
    expect_operation_failure(root, "result extraction failed");
    EXPECT_EQ(moves, 2);
    run.frame_.expect_released();
    EXPECT_EQ(result_resource.live_allocations(), 0U);
    run.loops_.request_stop();
    run.loops_.join();
}

TEST(Ruvia, scoped_operation_scope_close_reclaims_cold_frame_before_capability_expiry) {
    using namespace ruvia::test::scoped_operation_tests;
    attached_worker owner;
    owner.run([&] {
        ruvia::capability_scope scope(owner.worker_);
        frame_retirement frame;
        frame.observe(scope);
        auto operation = scope.attach(cold_with_payload(tracked_payload(1024, 'p', &frame.resource_)));
        EXPECT_NE(frame.resource_.live_allocations(), 0U);
        scope.close();
        frame.expect_released();
        EXPECT_FALSE(scope.has_pending_operations());
        // The expired public operation may remain alive after its frame is gone.
        static_cast<void>(operation);
        owner.attachment_.request_stop();
    });
}

TEST(Ruvia, scoped_operation_expired_by_scope_close_rejects_start) {
    using namespace ruvia::test::scoped_operation_tests;
    ruvia::worker_pool loops({.loop_count_ = 1});
    const auto loop = loops.loop(0);
    payload_counter resource;
    loops.start();
    {
        ruvia::capability_scope scope(loop.worker());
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

        expect_rejected_await(loop, *operation);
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
    ruvia::capability_scope scope(owner_loop.worker());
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

        auto stopping = ruvia::event_loop_ref{}.submit(std::move(*operation));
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
    ruvia::capability_scope scope(owner_loop.worker());
    std::optional<ruvia::task<void>> empty;
    std::optional<ruvia::task<void>> expired;
    {
        const ruvia::event_loop_runner_guard runner(owner);
        empty.emplace(scope.attach(expired_task()));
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
    ruvia::capability_scope scope(worker);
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
    attached_worker owner;
    owner.run([&] {
        ruvia::capability_scope scope(owner.worker_);
        auto operation = scope.attach(expired_task());
        auto deferred = ruvia::async_start(std::move(operation), asio::deferred);
        scope.close();

        auto completion = asio::bind_executor(owner.io_.get_executor(), unexpected_completion);
        EXPECT_THROW(std::move(deferred)(std::move(completion)), std::logic_error);
        owner.attachment_.request_stop();
    });
}

TEST(Ruvia, asio_start_rejects_live_scoped_task_before_cross_worker_handoff) {
    using namespace ruvia::test::scoped_operation_tests;
    asio::io_context owner_io;
    asio::io_context other_io;
    ruvia::event_loop_attachment owner(owner_io, {.blocking_pool_ = nullptr});
    ruvia::event_loop_attachment other(other_io, {.blocking_pool_ = nullptr});
    const auto owner_loop = owner.loop();
    ruvia::capability_scope scope(owner_loop.worker());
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
    attached_worker owner;
    owner.run([&] {
        ruvia::capability_scope scope(owner.worker_);
        payload_counter allocations;
        auto operation = scope.attach(expired_task());
        auto completion = asio::bind_allocator(closing_allocator<int>(scope, allocations), asio::bind_executor(owner.io_.get_executor(), unexpected_completion));
        EXPECT_THROW(ruvia::async_start(std::move(operation), std::move(completion)), std::logic_error);
        EXPECT_EQ(allocations.live_allocations(), 0U);
        owner.attachment_.request_stop();
    });
}

TEST(Ruvia, scoped_operation_created_after_scope_close_discards_cold_frame) {
    using namespace ruvia::test::scoped_operation_tests;
    ruvia::worker_pool loops({.loop_count_ = 1});
    const auto loop = loops.loop(0);
    ruvia::capability_scope scope(loop.worker());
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

    expect_rejected_await(loop, *operation);
    loops.request_stop();
    loops.join();

    EXPECT_EQ(resource.live_allocations(), 0U);
    EXPECT_EQ(resource.live_bytes(), 0U);
}

TEST(Ruvia, scoped_operation_cold_frame_drop_allows_reentrant_parent_join) {
    using namespace ruvia::test::scoped_operation_tests;
    check_reentrant_retirement(retirement_trigger::drop_task);
}

TEST(Ruvia, scoped_operation_completed_operation_rejects_second_await) {
    using namespace ruvia::test::scoped_operation_tests;
    ruvia::worker_pool loops({.loop_count_ = 1});
    const auto loop = loops.loop(0);
    const auto worker_value = loop.worker();
    ruvia::capability_scope scope(worker_value);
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

    expect_rejected_await(loop, *operation);
    loops.request_stop();
    loops.join();
    scope.close();
}

TEST(Ruvia, scoped_operation_rejects_empty_task_without_starting) {
    using namespace ruvia::test::scoped_operation_tests;
    ruvia::worker_pool loops({.loop_count_ = 1});
    const auto loop = loops.loop(0);
    ruvia::capability_scope scope(loop.worker());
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
        EXPECT_THROW(std::move(*root).take_value(), std::logic_error);
    }
    EXPECT_FALSE(scope.has_pending_operations());
    loops.request_stop();
    loops.join();
    EXPECT_TRUE(retained.valid());
}

TEST(Ruvia, scoped_operation_scope_drain_allows_reentrant_join_after_all_frames_release) {
    using namespace ruvia::test::scoped_operation_tests;
    check_reentrant_retirement(retirement_trigger::close_scope);
}

TEST(Ruvia, scoped_operation_join_retires_cold_frames_when_cleanup_drops_a_sibling) {
    using namespace ruvia::test::scoped_operation_tests;
    ruvia::worker_pool loops({.loop_count_ = 1});
    const auto loop = loops.loop(0);
    ruvia::capability_scope scope(loop.worker());
    frame_retirement frame;
    auto& resource = frame.resource_;
    std::unique_ptr<ruvia::task<void>> sibling;
    std::optional<ruvia::task<void>> operation;
    loops.start();
    loop.submit([&]() -> ruvia::task<void> {
        frame.observe(scope);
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
    EXPECT_EQ(sibling, nullptr);
    frame.expect_released();
    EXPECT_FALSE(scope.has_pending_operations());
    loops.request_stop();
    loops.join();
    static_cast<void>(operation);
}

TEST(Ruvia, scoped_capabilities_copy_move_and_unregister_without_expiring_other_owners) {
    using namespace ruvia::test::scoped_operation_tests;
    attached_worker owner;
    owner.run([&] {
        ruvia::capability_scope scope(owner.worker_);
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
            EXPECT_THROW(capability->use(), std::logic_error);
        }
        scope.close();
        EXPECT_EQ(expired_count, 3);
        owner.attachment_.request_stop();
    });
}

TEST(Ruvia, scoped_capability_cleanup_can_destroy_its_owner_and_a_sibling) {
    using namespace ruvia::test::scoped_operation_tests;
    attached_worker owner;
    owner.run([&] {
        ruvia::capability_scope scope(owner.worker_);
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
        owner.attachment_.request_stop();
    });
}

TEST(Ruvia, scoped_capability_cleanup_can_reenter_scope_close) {
    using namespace ruvia::test::scoped_operation_tests;
    attached_worker owner;
    owner.run([&] {
        ruvia::capability_scope scope(owner.worker_);
        int expired = 0;
        reentrant_closer state{scope, expired};
        ruvia::capability_registration<&reentrant_closer::expire> registration(scope, state);
        scope.close();
        EXPECT_EQ(expired, 1);
        owner.attachment_.request_stop();
    });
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

            std::unique_ptr<ruvia::capability_scope>* scope_;
            ruvia::task_group* children_;
            bool* cleanup_active_;
            bool* joined_during_cleanup_;
        };
        static ruvia::task<void> join(state& value) {
            co_await (*value.scope_)->close_and_join();
            *value.joined_during_cleanup_ = *value.cleanup_active_;
            value.scope_->reset();
        }
        static ruvia::task<void> drive(const ruvia::worker_ref& worker, bool& joined_during_cleanup) {
            auto scope = std::make_unique<ruvia::capability_scope>(worker);
            ruvia::task_group children(worker);
            bool cleanup_active = false;
            state value{&scope, &children, &cleanup_active, &joined_during_cleanup};
            ruvia::capability_registration<&state::expire> capability(*scope, value);
            scope->close();
            co_await children.join();
        }
    };
    ruvia::worker_pool loops({.loop_count_ = 1});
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
    ruvia::worker_pool loops({.loop_count_ = 1});
    const auto loop = loops.loop(0);
    const auto worker_value = loop.worker();
    ruvia::worker_signal signal(worker_value);
    ruvia::capability_scope scope(worker_value);
    int expired = 0;
    reentrant_closer state{scope, expired};
    std::optional<ruvia::capability_registration<&reentrant_closer::expire>> registration;
    struct concurrent_join_case final {
        static ruvia::task<void> wait_for_signal(ruvia::worker_signal& sig) {
            static_cast<void>(co_await sig.wait());
        }
        static ruvia::task<void> run_join(ruvia::capability_scope& target_scope, bool& completed) {
            co_await target_scope.close_and_join();
            completed = true;
        }
        static ruvia::task<void> drive(const ruvia::worker_ref& worker, ruvia::worker_signal& sig, ruvia::capability_scope& target_scope, std::optional<ruvia::capability_registration<&reentrant_closer::expire>>& reg, reentrant_closer& closer_state, bool& completed) {
            reg.emplace(target_scope, closer_state);
            auto op = target_scope.attach(wait_for_signal(sig));
            ruvia::task_group tasks(worker);
            tasks.spawn(await_scoped_operation(op));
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
    ruvia::worker_pool loops({.loop_count_ = 1});
    const auto loop = loops.loop(0);
    const auto worker_value = loop.worker();
    payload_counter resource;
    int expired_count = 0;
    bool join_destroyed_scope = false;
    struct inline_destroy_input final {
        inline_destroy_input(payload_counter& res, ruvia::task_group& children, std::unique_ptr<ruvia::capability_scope>& owned_scope, int& expired, bool& destroyed) :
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
        static ruvia::task<void> join_and_reset(std::unique_ptr<ruvia::capability_scope>* owned_scope, int* expired, bool* destroyed) {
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
        ruvia::task_group* children_;
        std::unique_ptr<ruvia::capability_scope>* owned_scope_;
        int* expired_;
        bool* destroyed_;
    };
    struct inline_destroy_case final {
        static ruvia::task<void> cold_body(inline_destroy_input input) {
            static_cast<void>(input);
            co_return;
        }
        static ruvia::task<void> drive(const ruvia::worker_ref& worker, payload_counter& res, int& expired, bool& destroyed) {
            ruvia::task_group children(worker);
            auto owned_scope = std::make_unique<ruvia::capability_scope>(worker);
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
        ruvia::capability_scope scope(worker);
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
            ruvia::capability_scope unwind_scope(worker);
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
    EXPECT_THROW((void)ruvia::capability_scope(empty_worker), std::invalid_argument);
    ruvia::capability_scope bound_scope(affinity_worker);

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
        ruvia::capability_scope scope(worker);
        ruvia::stop_source stop;
        auto attached = scope.attach([](const ruvia::worker_ref& w, ruvia::stop_token tok) -> ruvia::task<void> {
            (void)co_await ruvia::sleep_for(w, std::chrono::hours(1), std::move(tok));
        }(worker, stop.token()));
        ruvia::task_group driver(worker);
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
    ruvia::worker_pool pool({.loop_count_ = 1, .queue_capacity_ = 64});
    pool.start();
    const auto loop = pool.loop(0);
    const auto worker = loop.worker();

    for (int iteration = 0; iteration < 200; ++iteration) {
        std::optional<ruvia::capability_scope> scope;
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
