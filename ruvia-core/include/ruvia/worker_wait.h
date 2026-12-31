#pragma once

#include <concepts>
#include <coroutine>
#include <cstdint>
#include <memory>
#include <mutex>
#include <system_error>
#include <utility>

#include "ruvia/move_only_function.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/suspend_race.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"

namespace ruvia {

namespace detail {

enum class bounded_wait_arm_mode : std::uint8_t {
    none,
    regular,
    retained_io,
};

// Shared intrusive completion node, deadline bounds, suspend-race state, and
// stop registration for one bounded worker wait. Declare as the last member of
// an awaiter so stop callback teardown completes before any state it touches.
template <suspend_race_value outcome_type>
class bounded_wait_node final : private worker_completion_node {
public:
    bounded_wait_node(worker_ref worker, operation_options options) noexcept :
        worker_completion_node{nullptr, &run_completion},
        bounds_(std::move(worker), std::move(options)) {}

    bounded_wait_node(const bounded_wait_node&) = delete;
    bounded_wait_node& operator=(const bounded_wait_node&) = delete;
    bounded_wait_node(bounded_wait_node&& other) noexcept :
        worker_completion_node{nullptr, &run_completion},
        bounds_(std::move(other.bounds_)) {}
    bounded_wait_node& operator=(bounded_wait_node&&) = delete;
    void operator&() const = delete;

    [[nodiscard]] wait_bounds& bounds() noexcept {
        return bounds_;
    }
    [[nodiscard]] const wait_bounds& bounds() const noexcept {
        return bounds_;
    }
    [[nodiscard]] suspend_race_state<outcome_type>& completion() noexcept {
        return completion_;
    }
    [[nodiscard]] const suspend_race_state<outcome_type>& completion() const noexcept {
        return completion_;
    }

    void reset_stop() noexcept {
        stop_registration_.reset();
    }

    void cancel_deadline() noexcept {
        bounds_.cancel_deadline();
    }

    // Pin the bound endpoint before publication: the awakened coroutine may
    // immediately destroy this node on another thread.
    void wake() noexcept {
        const auto worker = bounds_.worker();
        worker.enqueue_completion_or_terminate(*this);
    }

    // Register before publishing the continuation, never under the domain
    // lock. A stop before linking is observed by the locked admission check.
    template <typename owner_type, void (owner_type::*on_end)(wait_status) noexcept>
    [[nodiscard]] bool arm(owner_type& owner, bounded_wait_arm_mode mode = bounded_wait_arm_mode::regular) {
        if (mode == bounded_wait_arm_mode::none) {
            return true;
        }
        const bool armed = mode == bounded_wait_arm_mode::retained_io
            ? wait_bounds_access::arm_io_deadline<owner_type, on_end>(bounds_, owner)
            : bounds_.template arm_deadline<owner_type, on_end>(owner);
        if (armed && bounds_.token().stoppable()) {
            auto callback = [target = std::addressof(owner)]() noexcept {
                (target->*on_end)(wait_status::cancelled);
            };
            static_assert(move_only_function_fits_inline<decltype(callback)>);
            bounds_.token().register_callback(stop_registration_, std::move(callback));
        }
        return armed;
    }

    [[nodiscard]] outcome_type take_value() noexcept(noexcept(completion_.take_value())) {
        reset_stop();
        cancel_deadline();
        return completion_.take_value();
    }

private:
    static void run_completion(worker_completion_node* node) {
        static_cast<bounded_wait_node*>(node)->completion_.continuation().resume();
    }

    wait_bounds bounds_;
    suspend_race_state<outcome_type> completion_;
    // Last so callback unregistration completes before timer and completion teardown.
    stop_registration stop_registration_;
};

}  // namespace detail

// A shared owner that links itself into its worker's shutdown registry
// through a worker_shutdown_registration member named shutdown_registration_.
template <typename state_type>
concept worker_shutdown_registered = worker_shutdown_observer<state_type> && std::same_as<decltype(state_type::shutdown_registration_), worker_shutdown_registration>;

// Allocates a worker-bound state and links its shutdown_registration_ into its
// worker's shutdown registry. Losing admission to stop is cancellation even
// when a caller has already checked accepting() before constructing the state.
template <typename state_type, typename... arg_types>
    requires worker_shutdown_registered<state_type> && requires(const state_type& state) {
        { state.worker() } -> std::same_as<const worker_ref&>;
    }
[[nodiscard]] std::shared_ptr<state_type> make_worker_wait_state(arg_types&&... args) {
    auto state_value = std::make_shared<state_type>(std::forward<arg_types>(args)...);
    if (!state_value->worker().register_shutdown(state_value, &state_type::shutdown_registration_)) {
        throw std::system_error(std::make_error_code(std::errc::operation_canceled), "cannot register state on a stopping worker");
    }
    return state_value;
}

// Non-allocating intrusive FIFO linked through previous_/next_/queued_ members.
// Caller's lock guards every call; a waiter must be removed before destruction.
template <typename waiter_type>
class intrusive_waiter_fifo final {
public:
    intrusive_waiter_fifo() noexcept = default;
    intrusive_waiter_fifo(const intrusive_waiter_fifo&) = delete;
    intrusive_waiter_fifo& operator=(const intrusive_waiter_fifo&) = delete;
    intrusive_waiter_fifo(intrusive_waiter_fifo&&) = delete;
    intrusive_waiter_fifo& operator=(intrusive_waiter_fifo&&) = delete;

    [[nodiscard]] waiter_type* front() const noexcept {
        return head_;
    }

    void push_back(waiter_type& waiter) noexcept {
        waiter.previous_ = tail_;
        waiter.next_ = nullptr;
        waiter.queued_ = true;
        if (tail_ != nullptr) {
            tail_->next_ = std::addressof(waiter);
        } else {
            head_ = std::addressof(waiter);
        }
        tail_ = std::addressof(waiter);
    }

    // False when `waiter` was not queued.
    [[nodiscard]] bool remove(waiter_type& waiter) noexcept {
        if (!waiter.queued_) {
            return false;
        }
        if (waiter.previous_ != nullptr) {
            waiter.previous_->next_ = waiter.next_;
        } else {
            head_ = waiter.next_;
        }
        if (waiter.next_ != nullptr) {
            waiter.next_->previous_ = waiter.previous_;
        } else {
            tail_ = waiter.previous_;
        }
        waiter.previous_ = nullptr;
        waiter.next_ = nullptr;
        waiter.queued_ = false;
        return true;
    }

private:
    waiter_type* head_{nullptr};
    waiter_type* tail_{nullptr};
};

namespace detail {

// Declare before the queue lock: commit the outcomes under that lock, then
// publish the resumptions after unlocking. Only suspended waiters are linked;
// their tasks keep them alive until wake() publishes the sole resumption.
template <typename waiter_type>
class bounded_wait_batch final {
public:
    ~bounded_wait_batch() {
        while (auto* node = ready_.try_pop_front()) {
            node->wait_.wake();
        }
    }

    void complete(waiter_type& node, wait_status status) noexcept {
        (void)node.wait_.completion().complete(std::move(status));
        ready_.push_back(node);
    }

    void complete_all(intrusive_waiter_fifo<waiter_type>& queue, wait_status status) noexcept {
        while (auto* node = queue.front()) {
            (void)queue.remove(*node);
            complete(*node, status);
        }
    }

private:
    // Reuse next_ after unlinking; draining a shutdown batch cannot allocate.
    intrusive_fifo<waiter_type, &waiter_type::next_> ready_;
};

// Arm before linking: setup failure has nothing to undo. The domain decides
// admission under its lock; only a committed suspension is ever reachable by
// a releasing thread. A successful admission can itself wake other waiters.
template <typename waiter_type, typename try_complete_type>
[[nodiscard]] bool suspend_fifo_wait(
    waiter_type& node, std::coroutine_handle<> continuation, std::mutex& mutex, intrusive_waiter_fifo<waiter_type>& queue,
    try_complete_type try_complete_locked, bounded_wait_arm_mode mode = bounded_wait_arm_mode::regular) {
    const bool armed = node.wait_.template arm<waiter_type, &waiter_type::on_end>(node, mode);
    bounded_wait_batch<waiter_type> ready;
    const std::lock_guard lock(mutex);
    if (try_complete_locked(armed, ready)) {
        return false;
    }
    queue.push_back(node);
    return node.wait_.completion().suspend(continuation);
}

template <typename waiter_type>
void end_fifo_wait(waiter_type& node, wait_status status, std::mutex& mutex, intrusive_waiter_fifo<waiter_type>& queue) noexcept {
    bounded_wait_batch<waiter_type> ready;
    const std::lock_guard lock(mutex);
    if (queue.remove(node)) {
        ready.complete(node, status);
    }
}

}  // namespace detail

}  // namespace ruvia
