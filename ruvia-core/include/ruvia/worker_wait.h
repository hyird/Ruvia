#pragma once

#include <concepts>
#include <coroutine>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include "ruvia/lifetimebound.h"
#include "ruvia/move_only_function.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/suspend_race.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"

// Building blocks of a worker-bound wait with a single pending waiter, as used
// by one_shot and custom single-waiter primitives. A composed primitive owns a
// shared domain state with a worker_wait_slot, and each of its cold wait
// operations owns a worker_single_wait_awaiter by value:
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

namespace detail {

struct receive_access final {
    // A payload move or destructor can destroy the awaiter holding the last
    // state reference. Keep the slot alive through extraction and cleanup.
    template <typename payload_type, typename operation_type>
    [[nodiscard]] static auto pin(const operation_type& operation) noexcept {
        if constexpr (std::is_trivially_move_constructible_v<payload_type> && std::is_trivially_destructible_v<payload_type>) {
            return operation.state_.get();
        } else {
            return operation.state_;
        }
    }
};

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
    explicit bounded_wait_node(operation_options options) noexcept :
        worker_completion_node{nullptr, &run_completion},
        bounds_(std::move(options)) {}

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

    // Completion has already detached the waiter and released the domain lock.
    // Copying `worker` pins the endpoint across completion publication.
    void wake(worker_ref worker) noexcept {
        this->next_ = nullptr;
        worker.enqueue_completion_or_terminate(*this);
    }

    template <typename owner_type, void (owner_type::*on_end)(wait_status) noexcept>
    void register_stop_callback(owner_type& owner) noexcept {
        auto* const target = std::addressof(owner);
        auto callback = [target]() noexcept {
            (target->*on_end)(wait_status::cancelled);
        };
        static_assert(move_only_function_fits_inline<decltype(callback)>);
        bounds_.token().register_callback(stop_registration_, std::move(callback));
    }

private:
    static void run_completion(worker_completion_node* node) {
        auto* const waiter = static_cast<bounded_wait_node*>(node);
        waiter->bounds_.cancel_deadline();
        waiter->completion_.continuation().resume();
    }

    wait_bounds bounds_;
    suspend_race_state<outcome_type> completion_;
    // Last so callback unregistration completes before timer and completion teardown.
    stop_registration stop_registration_;
};

// Shared await_suspend protocol for bounded worker waits: arm the deadline
// outside the domain lock, commit suspension under the domain lock (via
// `commit`), reconcile timer cancellation if already completed or unbounded,
// and register stop-token cancellation once actually suspended.
template <
    typename owner_type,
    void (owner_type::*on_end)(wait_status) noexcept,
    suspend_race_value outcome_type,
    typename on_arm_failure_type,
    typename commit_type>
[[nodiscard]] bool suspend_bounded_wait(
    bounded_wait_node<outcome_type>& wait,
    owner_type& owner,
    std::coroutine_handle<> continuation,
    bounded_wait_arm_mode arm_mode,
    on_arm_failure_type&& on_arm_failure,
    commit_type&& commit) {
    bool armed = true;
    if (arm_mode != bounded_wait_arm_mode::none) {
        try {
            armed = arm_mode == bounded_wait_arm_mode::retained_io
                ? wait_bounds_access::arm_io_deadline<owner_type, on_end>(wait.bounds(), owner)
                : wait.bounds().template arm_deadline<owner_type, on_end>(owner);
        } catch (...) {
            return on_arm_failure(continuation);
        }
    }
    bool suspended = false;
    const auto suspend_here = [&]() noexcept {
        suspended = wait.completion().suspend(continuation);
    };
    const bool still_bounded = commit(armed, suspend_here);
    const bool bounded = arm_mode != bounded_wait_arm_mode::none && armed;
    if (bounded && (!suspended || !still_bounded)) {
        wait.cancel_deadline();
    }
    if (bounded && suspended && still_bounded && wait.bounds().token().stoppable()) {
        wait.template register_stop_callback<owner_type, on_end>(owner);
    }
    return suspended;
}

}  // namespace detail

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
        if (!occupied()) {
            throw std::logic_error("worker wait slot has no pending waiter");
        }
        return complete_attached(std::move(result_value));
    }

    // Reject invalid statuses before detaching, even when the slot is empty.
    [[nodiscard]] deferred_wake complete(wait_status status) {
        auto outcome = wait_result<t_type>::from_status(status);
        return occupied() ? complete_attached(std::move(outcome)) : deferred_wake{};
    }

    // Before delivering a new value, recognize bounds that have already
    // ended even if their timer or stop callback has not reached the slot.
    // The caller must release its domain lock before invoking wake().
    [[nodiscard]] deferred_wake complete_ended_wait() noexcept {
        if (waiter_ != nullptr) {
            if (const auto ended = waiter_->wait_.bounds().ended()) {
                return complete_attached(wait_result<t_type>::from_status(*ended));
            }
        }
        return {};
    }

private:
    friend awaiter_type;

    [[nodiscard]] deferred_wake complete_attached(wait_result<t_type>&& outcome) noexcept {
        auto* const waiter = std::exchange(waiter_, nullptr);
        return deferred_wake(waiter->complete_result(std::move(outcome)) ? waiter : nullptr);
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
class worker_single_wait_awaiter final {
public:
    worker_single_wait_awaiter(std::shared_ptr<state_type> state_value, operation_options options) noexcept :
        state_(std::move(state_value)),
        wait_(std::move(options)) {
        static_assert(worker_wait_state<state_type, t_type>);
    }

    worker_single_wait_awaiter(const worker_single_wait_awaiter&) = delete;
    worker_single_wait_awaiter& operator=(const worker_single_wait_awaiter&) = delete;
    worker_single_wait_awaiter(worker_single_wait_awaiter&& other) noexcept :
        state_(std::move(other.state_)),
        wait_(std::move(other.wait_)) {}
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
        wait_.bounds().start(state_->worker(), affinity_message);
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
        complete_ready(wait_result<t_type>::from_status(status));
    }
    void complete_ready(wait_status) && = delete;

    // The pending-receiver step shared by every domain awaiter, called with the
    // state's lock held once the domain found nothing to deliver: completes an
    // already stopped or expired wait, otherwise publishes it as the single
    // pending receiver. Returns true when the wait completed without pending.
    [[nodiscard]] bool complete_or_publish(const char* occupied_message) & {
        if (const auto ended = wait_.bounds().ended()) {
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
        return detail::suspend_bounded_wait<worker_single_wait_awaiter, &worker_single_wait_awaiter::on_end>(
            wait_,
            *this,
            continuation,
            detail::bounded_wait_arm_mode::regular,
            [this, &owner_value](std::coroutine_handle<>) -> bool {
            auto lock = owner_value.lock_state();
            if (owner_value.wait_slot().detach(this)) {
                throw;
            }
            // A completion already detached this wait and owns the outcome.
            return false;
        },
            [this, &owner_value](bool armed, auto&& suspend_here) noexcept -> bool {
            auto lock = owner_value.lock_state();
            auto& slot = owner_value.wait_slot();
            if (!armed && slot.detach(this)) {
                complete_ready(wait_status::worker_stopping);
            }
            const bool still_bounded = slot.holds(this);
            suspend_here();
            return still_bounded;
        });
    }
    bool suspend(std::coroutine_handle<>) && = delete;

    [[nodiscard]] wait_result<t_type> take_value() & noexcept {
        return wait_.completion().take_value();
    }
    wait_result<t_type> take_value() && = delete;

    // Detaches cancellation/wait slot before suspend and surfaces any unconsumed
    // pre-suspend outcome so owning awaiters can reclaim its payload or slot.
    [[nodiscard]] std::optional<wait_result<t_type>> detach_ready_before_suspend() & noexcept {
        detach_before_suspend();
        return wait_.completion().take_ready_before_suspend();
    }
    std::optional<wait_result<t_type>> detach_ready_before_suspend() && = delete;

private:
    friend class worker_wait_slot<t_type, state_type>;
    friend struct detail::receive_access;

    // Once the callback and slot are detached, no other thread can access the
    // pre-suspend result; reclaim it without the state lock.
    void detach_before_suspend() noexcept {
        wait_.reset_stop();
        if (!state_) {
            return;
        }
        auto lock = state_->lock_state();
        if (wait_.completion().unconsumed_after_suspend()) {
            std::terminate();
        }
        (void)state_->wait_slot().detach(this);
    }

    [[nodiscard]] bool complete_result(wait_result<t_type>&& result_value) noexcept {
        return wait_.completion().complete(std::move(result_value));
    }

    // Completion has already detached the intrusive waiter and released the
    // domain lock before wake() runs. A failed completion dispatch is therefore
    // unrecoverable and shares the same explicit terminate boundary as
    // worker_signal and timer cancellation.
    void wake() noexcept {
        wait_.wake(state().worker());
    }

    void on_end(wait_status status) noexcept {
        auto& owner = state();
        typename worker_wait_slot<t_type, state_type>::deferred_wake wake_waiter;
        {
            auto lock = owner.lock_state();
            auto& slot = owner.wait_slot();
            if (slot.holds(this)) {
                wake_waiter = slot.complete_attached(wait_result<t_type>::from_status(status));
            }
        }
        wake_waiter.wake();
    }

    std::shared_ptr<state_type> state_;
    // Last so stop callback unregistration completes before the state, timer,
    // and borrowed dispatcher begin destruction.
    detail::bounded_wait_node<wait_result<t_type>> wait_;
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
