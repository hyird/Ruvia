#pragma once

#include <concepts>
#include <coroutine>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include "ruvia/lifetimebound.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/suspend_race.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"

// Building blocks of a worker-bound wait with a single pending waiter, as used
// by channel and one_shot. A composed primitive owns a shared domain state
// with a worker_wait_slot, and each of its cold wait operations owns a
// worker_single_wait_awaiter by value:
//
//   await_ready    start(), then under lock_state() either complete_ready()
//                  with an outcome the domain already has, or
//                  complete_or_publish() to become the pending waiter;
//   await_suspend  suspend();
//   await_resume   take_value().
//
// Domain events complete the pending waiter through the slot under the same
// lock; a worker_shutdown_registration routes worker_stopping there.

namespace ruvia {

// A status or inert token can be transferred and retired under a borrowed
// domain lock. Store owning payloads separately and transfer only their slot
// or pointer here, so moving or destroying the payload never runs under it.
template <typename t_type>
concept worker_wait_token = std::same_as<t_type, void> ||
    (suspend_race_value<t_type> && std::is_trivially_move_constructible_v<t_type> &&
        std::is_trivially_destructible_v<t_type> &&
        (!std::is_copy_constructible_v<t_type> || std::is_trivially_copy_constructible_v<t_type>));

template <worker_wait_token t_type, typename state_type>
class worker_single_wait_awaiter;
template <worker_wait_token t_type, typename state_type>
class worker_wait_slot;

// A shared owner that links itself into its worker's shutdown registry
// through a worker_shutdown_registration member named shutdown_registration_
// (see make_worker_wait_state()).
template <typename state_type>
concept worker_shutdown_registered = worker_shutdown_observer<state_type> && std::same_as<decltype(state_type::shutdown_registration_), worker_shutdown_registration>;

// The domain state contract: the bound worker, the lock guarding the slot,
// the slot itself, and the shutdown registration that routes the worker's
// stopping notification to the slot. Every slot member is called with that
// lock held.
template <typename state_type, typename t_type>
concept worker_wait_state = worker_wait_token<t_type> && worker_shutdown_registered<state_type> && requires(state_type& state, const state_type& const_state) {
    { const_state.worker() } -> std::same_as<const worker_ref&>;
    state.lock_state();
    { state.wait_slot() } -> std::same_as<worker_wait_slot<t_type, state_type>&>;
};

// The single pending-waiter attachment of a domain state. The state owns it by
// value next to its domain fields and guards it with its own lock; every
// member is called with that lock held. Every terminal source completes the
// waiter through this one transition, so detachment, result publication, and
// wake ordering cannot drift between owners.
template <worker_wait_token t_type, typename state_type>
class worker_wait_slot final {
public:
    using awaiter_type = worker_single_wait_awaiter<t_type, state_type>;

    class [[nodiscard]] deferred_wake final {
    public:
        deferred_wake() noexcept = default;
        deferred_wake(const deferred_wake&) = delete;
        deferred_wake& operator=(const deferred_wake&) = delete;
        deferred_wake(deferred_wake&& other) noexcept :
            waiter_(std::exchange(other.waiter_, nullptr)) {}
        deferred_wake& operator=(deferred_wake&& other) noexcept {
            if (this != &other) {
                waiter_ = std::exchange(other.waiter_, nullptr);
            }
            return *this;
        }

        [[nodiscard]] explicit operator bool() const noexcept {
            return waiter_ != nullptr;
        }

        // Must be called after releasing the domain state lock.
        void wake() noexcept {
            if (auto* waiter = std::exchange(waiter_, nullptr)) {
                waiter->wake();
            }
        }

    private:
        friend class worker_wait_slot;

        explicit deferred_wake(awaiter_type* waiter) noexcept :
            waiter_(waiter) {}

        awaiter_type* waiter_{nullptr};
    };

    worker_wait_slot() noexcept = default;
    worker_wait_slot(const worker_wait_slot&) = delete;
    worker_wait_slot& operator=(const worker_wait_slot&) = delete;
    worker_wait_slot(worker_wait_slot&&) = delete;
    worker_wait_slot& operator=(worker_wait_slot&&) = delete;

    [[nodiscard]] bool occupied() const noexcept {
        return waiter_ != nullptr;
    }

    // Transfers result_value to the attached waiter, which must exist. The
    // caller must release its domain lock before invoking the returned wake().
    [[nodiscard]] deferred_wake complete(wait_result<t_type>&& result_value) {
        auto* waiter = waiter_;
        if (waiter == nullptr) {
            throw std::logic_error("worker wait slot has no pending waiter");
        }
        const bool should_wake = waiter->complete_result(std::move(result_value));
        waiter_ = nullptr;
        return deferred_wake(should_wake ? waiter : nullptr);
    }

    // Completes the attached waiter, if any, with a terminal status. Passing
    // wait_status::value throws std::invalid_argument. The caller must release
    // its domain lock before invoking wake() on the returned token.
    [[nodiscard]] deferred_wake complete(wait_status status) {
        auto outcome = wait_result<t_type>::from_status(status);
        auto* waiter = std::exchange(waiter_, nullptr);
        if (waiter != nullptr && waiter->complete_result(std::move(outcome))) {
            return deferred_wake(waiter);
        }
        return {};
    }

    // Before delivering a new value, recognize bounds that have already
    // ended even if their timer or stop callback has not reached the slot.
    // The caller must release its domain lock before invoking wake().
    [[nodiscard]] deferred_wake complete_ended_wait() noexcept {
        if (waiter_ != nullptr) {
            if (const auto ended = waiter_->bounds_.ended()) {
                return complete_terminal(*ended);
            }
        }
        return {};
    }

private:
    friend awaiter_type;

    [[nodiscard]] deferred_wake complete_terminal(wait_status status) noexcept {
        auto* waiter = std::exchange(waiter_, nullptr);
        if (waiter != nullptr && waiter->complete_terminal_status(status)) {
            return deferred_wake(waiter);
        }
        return {};
    }

    void publish(awaiter_type& waiter) noexcept {
        waiter_ = std::addressof(waiter);
    }

    [[nodiscard]] bool holds(const awaiter_type* waiter) const noexcept {
        return waiter_ == waiter;
    }

    // Detaches waiter without completing it; returns false when it was no
    // longer attached.
    [[nodiscard]] bool detach(const awaiter_type* waiter) noexcept {
        if (waiter_ != waiter) {
            return false;
        }
        waiter_ = nullptr;
        return true;
    }

    awaiter_type* waiter_{nullptr};
};

// Shared storage and transition machinery for one worker-bound waiter. Domain
// awaiters own this component by value and publish its typed address directly,
// without an outer-owner pointer, allocation, virtual dispatch, or type erasure.
// state_type must satisfy worker_wait_state<state_type, t_type>.
//
// A relative timeout starts when the wait starts; an absolute deadline that has
// already passed completes the wait as timed_out without suspending. Once the worker's timer
// queue stops, a timed wait completes as worker_stopping.
//
// The awaiter is cold until start(): nothing publishes its address before
// then, so a cold awaiter may move; a started one must stay address-stable.
template <worker_wait_token t_type, typename state_type>
class worker_single_wait_awaiter final : private worker_completion_node {
public:
    worker_single_wait_awaiter(std::shared_ptr<state_type> state_value, operation_options options) noexcept :
        worker_completion_node{nullptr, &run_completion},
        state_(std::move(state_value)),
        bounds_(std::move(options)) {
        static_assert(worker_wait_state<state_type, t_type>);
    }

    worker_single_wait_awaiter(const worker_single_wait_awaiter&) = delete;
    worker_single_wait_awaiter& operator=(const worker_single_wait_awaiter&) = delete;
    worker_single_wait_awaiter(worker_single_wait_awaiter&& other) noexcept :
        worker_completion_node{nullptr, &run_completion},
        state_(std::move(other.state_)),
        bounds_(std::move(other.bounds_)) {}
    worker_single_wait_awaiter& operator=(worker_single_wait_awaiter&&) = delete;
    void operator&() const = delete;

    ~worker_single_wait_awaiter() {
        detach_before_suspend();
    }

    // The first step of every domain await_ready: a wait starts once, on the
    // worker its state is bound to. A moved-from awaiter has no state.
    void start(const char* affinity_message) & {
        if (!state_) {
            throw std::logic_error("worker wait cannot be awaited");
        }
        bounds_.start(state_->worker(), affinity_message);
    }
    void start(const char*) && = delete;

    // The awaiter may be the last owner of the domain state.
    [[nodiscard]] state_type& state() const& noexcept RUVIA_LIFETIMEBOUND {
        return *state_;
    }
    state_type& state() const&& = delete;

    // Completes a started wait from await_ready, before it can suspend, with
    // an outcome the domain already holds.
    void complete_ready(wait_result<t_type>&& result_value) & noexcept {
        (void)complete_result(std::move(result_value));
    }
    void complete_ready(wait_result<t_type>&&) && = delete;

    void complete_ready(wait_status status) & {
        (void)complete_result(wait_result<t_type>::from_status(status));
    }
    void complete_ready(wait_status) && = delete;

    // The pending-receiver step shared by every domain awaiter, called with the
    // state's lock held once the domain found nothing to deliver: completes an
    // already stopped or expired wait, otherwise publishes it as the single
    // pending receiver. Returns true when the wait completed without pending.
    [[nodiscard]] bool complete_or_publish(const char* occupied_message) & {
        if (const auto ended = bounds_.ended()) {
            complete_ready(*ended);
            return true;
        }
        if (state().wait_slot().occupied()) {
            throw std::logic_error(occupied_message != nullptr ? occupied_message : "worker wait slot is already occupied");
        }
        state().wait_slot().publish(*this);
        return false;
    }
    bool complete_or_publish(const char*) && = delete;

    [[nodiscard]] bool suspend(std::coroutine_handle<> continuation) & {
        auto& owner_value = state();
        auto* waiter = this;
        // Arm the deadline outside the domain lock: the timer only fires on
        // this worker after suspension. A concurrent complete() between
        // await_ready and locking below may already detach this waiter.
        bool armed = false;
        try {
            if constexpr (requires { { owner_value.retains_io() } -> std::same_as<bool>; }) {
                if (owner_value.retains_io()) {
                    armed = detail::wait_bounds_access::arm_io_deadline<worker_single_wait_awaiter, &worker_single_wait_awaiter::on_end>(bounds_, *this);
                } else {
                    armed = bounds_.arm_deadline<worker_single_wait_awaiter, &worker_single_wait_awaiter::on_end>(*this);
                }
            } else {
                armed = bounds_.arm_deadline<worker_single_wait_awaiter, &worker_single_wait_awaiter::on_end>(*this);
            }
        } catch (...) {
            auto lock = owner_value.lock_state();
            if (owner_value.wait_slot().detach(waiter)) {
                throw;
            }
            // A completion already detached this wait and owns the outcome.
            return false;
        }
        bool cancel_timer = false;
        bool suspended = false;
        {
            auto lock = owner_value.lock_state();
            auto& slot = owner_value.wait_slot();
            if (!armed) {
                if (slot.detach(waiter)) {
                    (void)complete_terminal_status(wait_status::worker_stopping);
                }
            } else if (!slot.holds(waiter)) {
                cancel_timer = true;
            }
            // Completion may arrive from another thread. Publish the
            // continuation under the same lock as the result transition.
            suspended = completion_.suspend(continuation);
            if (!suspended) {
                cancel_timer = true;
            }
        }
        if (cancel_timer) {
            bounds_.cancel_deadline();
        }
        // Registered only once the wait really suspends. A stop requested since
        // await_ready runs the callback inline, which completes the wait as
        // cancelled under the state lock before request_stop() returns, so a
        // value sent on the same stack afterwards is queued, not delivered to a
        // cancelled receiver. The callback fits the inline storage of
        // move_only_function, so registration cannot fail.
        if (suspended && bounds_.token().stoppable()) {
            // Unregistration keeps the waiter and its state alive through the
            // callback. As with close(), do not request stop under the state lock.
            bounds_.token().register_callback(stop_registration_, [this]() noexcept {
                on_end(wait_status::cancelled);
            });
        }
        return suspended;
    }
    bool suspend(std::coroutine_handle<>) && = delete;

    [[nodiscard]] wait_result<t_type> take_value() & noexcept {
        return completion_.take_value();
    }
    wait_result<t_type> take_value() && = delete;

    // Detaches cancellation/wait slot before suspend and surfaces any unconsumed
    // pre-suspend outcome so owning awaiters can reclaim its payload or slot.
    [[nodiscard]] std::optional<wait_result<t_type>> detach_ready_before_suspend() & noexcept {
        detach_before_suspend();
        return completion_.take_ready_before_suspend();
    }
    std::optional<wait_result<t_type>> detach_ready_before_suspend() && = delete;

private:
    friend class worker_wait_slot<t_type, state_type>;

    // Once the callback and slot are detached, no other thread can access the
    // pre-suspend result; reclaim it without the state lock.
    void detach_before_suspend() noexcept {
        stop_registration_.reset();
        if (!state_) {
            return;
        }
        auto lock = state_->lock_state();
        if (completion_.unconsumed_after_suspend()) {
            std::terminate();
        }
        (void)state_->wait_slot().detach(this);
    }

    static void run_completion(worker_completion_node* node) noexcept {
        const auto continuation = static_cast<worker_single_wait_awaiter*>(node)->completion_.continuation();
        continuation.resume();
    }

    [[nodiscard]] bool complete_result(wait_result<t_type>&& result_value) noexcept {
        return completion_.complete(std::move(result_value));
    }

    [[nodiscard]] bool complete_status(wait_status status) {
        return completion_.complete(wait_result<t_type>::from_status(status));
    }

    [[nodiscard]] bool complete_terminal_status(wait_status status) noexcept {
        try {
            return complete_status(status);
        } catch (...) {
            std::terminate();
        }
    }

    // Completion has already detached the intrusive waiter and released the
    // domain lock before wake() runs. A failed completion dispatch is therefore
    // unrecoverable and shares the same explicit terminate boundary as
    // worker_signal and timer cancellation.
    void wake() noexcept {
        bounds_.cancel_deadline();
        const auto worker = state().worker();
        this->next_ = nullptr;
        worker.enqueue_completion_or_terminate(*this);
    }

    void on_end(wait_status status) noexcept {
        auto& owner = state();
        typename worker_wait_slot<t_type, state_type>::deferred_wake wake_waiter;
        {
            auto lock = owner.lock_state();
            auto& slot = owner.wait_slot();
            if (slot.holds(this)) {
                wake_waiter = slot.complete_terminal(status);
            }
        }
        wake_waiter.wake();
    }

    std::shared_ptr<state_type> state_;
    wait_bounds bounds_;
    suspend_race_state<wait_result<t_type>> completion_;
    // Last so callback unregistration completes before the state, timer, and
    // borrowed dispatcher begin destruction.
    stop_registration stop_registration_;
};

// Allocates a worker-bound domain state and links its shutdown_registration_
// into the worker's shutdown registry, so the worker's stopping notification
// reaches every state whose endpoints are still alive. The state's constructor
// receives args and must bind the worker that worker() returns. A stopping
// worker throws std::runtime_error.
template <typename state_type, typename... arg_types>
    requires worker_shutdown_registered<state_type> && requires(const state_type& state) {
        { state.worker() } -> std::same_as<const worker_ref&>;
    }
[[nodiscard]] std::shared_ptr<state_type> make_worker_wait_state(arg_types&&... args) {
    auto state_value = std::make_shared<state_type>(std::forward<arg_types>(args)...);
    if (!state_value->worker().register_shutdown(state_value, &state_type::shutdown_registration_)) {
        throw std::runtime_error("cannot register state on a stopping worker");
    }
    return state_value;
}

// FIFO of suspended operations linked through their own previous_/next_/queued_
// members; it never allocates. The owner's lock guards every call, and a
// waiter must be removed before it is destroyed. A waiter type that keeps
// those members private befriends `intrusive_waiter_fifo<waiter_type>`.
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

}  // namespace ruvia
