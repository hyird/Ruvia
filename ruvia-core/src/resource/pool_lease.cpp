#include "ruvia/pool_lease.h"

#include <chrono>
#include <coroutine>
#include <cstddef>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>

#include "ruvia/detail/worker_io_timer.h"
#include "ruvia/function_ref.h"
#include "ruvia/intrusive_list.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_cancellation.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"
#include "ruvia/worker_wait.h"

namespace ruvia {

pool_lease::pool_lease(pool_lease&& other) noexcept :
    owner_(std::exchange(other.owner_, nullptr)),
    slot_(other.slot_) {}

pool_lease& pool_lease::operator=(pool_lease&& other) noexcept {
    // Publish the replacement before returning the old grant: a leave
    // callback can synchronously observe or release the new one.
    pool_lease replacement(std::move(other));
    std::swap(owner_, replacement.owner_);
    std::swap(slot_, replacement.slot_);
    return *this;
}

pool_lease::~pool_lease() {
    release();
}

std::size_t pool_lease::slot() const {
    if (!valid()) {
        throw std::logic_error("pool lease is no longer active");
    }
    return slot_;
}

void pool_lease::release() noexcept {
    if (auto* owner = std::exchange(owner_, nullptr)) {
        owner->release(slot_);
    }
}

struct pool_lease_scheduler::waiter_state_type final {
    using waiter_list = intrusive_list<detail::pool_lease_waiter, &detail::pool_lease_waiter::link_>;

    explicit waiter_state_type(const worker_ref& worker) :
        stopping_(detail::wait_shutdown_token(worker)) {}

    // Subscribe only while the queue is nonempty. Reset joins a foreign
    // producer and withdraws a posted stop before the last waiter leaves.
    void push(detail::pool_lease_waiter& waiter) {
        if (!stopped_ && waiters_.empty()) {
            shutdown_.arm(waiter.owner_->worker_, stopping_, function_ref<void() noexcept>::from_member<&waiter_state_type::stop>(*this));
        }
        if (stopped_ && !waiter.retained_io_) {
            waiter.finish(wait_result<pool_lease>::from_status(wait_status::worker_stopping));
            return;
        }
        waiters_.push_back(waiter);
        if (waiter.can_share()) {
            ++shared_waiters_;
        }
    }

    void remove(detail::pool_lease_waiter& waiter) noexcept {
        if (!waiters_.remove(waiter)) {
            return;
        }
        if (waiter.can_share()) {
            --shared_waiters_;
        }
        if (waiters_.empty()) {
            shutdown_.reset();
        }
    }

    [[nodiscard]] detail::pool_lease_waiter* next() noexcept {
        while (auto* waiter = waiters_.front()) {
            // A release can precede delivery of a remote stop or a timer.
            const auto& worker = waiter->owner_->worker_;
            if (!stopped_ && !worker.accepting()) {
                stop();
                continue;
            }
            if (stopped_ && !waiter->retained_io_.available_for(worker)) {
                waiter->finish(wait_result<pool_lease>::from_status(wait_status::worker_stopping));
            } else if (waiter->stopped()) {
                waiter->finish(wait_result<pool_lease>::from_status(wait_status::cancelled));
            } else if (waiter->expired()) {
                waiter->finish(wait_result<pool_lease>::from_status(wait_status::timed_out));
            } else {
                return waiter;
            }
        }
        return nullptr;
    }

    void dispatch_shared() noexcept {
        if (dispatching_) {
            return;
        }
        dispatching_ = true;
        while (auto* head = next()) {
            if (!head->try_share()) {
                break;
            }
        }
        dispatching_ = false;
    }

    void complete_waiters(wait_status status) noexcept {
        // Detach the whole batch before cancelling timers: reclaiming the
        // timer heap can reenter cancellation of a successor during traversal.
        waiter_list ready;
        waiters_.for_each([this, &ready, status](detail::pool_lease_waiter& waiter) noexcept {
            if (status == wait_status::closed || !waiter.retained_io_) {
                remove(waiter);
                ready.push_back(waiter);
            }
        });
        while (auto* waiter = ready.try_pop_front()) {
            waiter->retire();
            waiter->deliver(wait_result<pool_lease>::from_status(status));
        }
    }

    void stop() noexcept {
        stopped_ = true;
        shutdown_.reset();
        complete_waiters(wait_status::worker_stopping);
        dispatch_shared();
    }

    // A physical handoff need not inspect the next waiter unless someone
    // behind it can use capacity on an already leased slot.
    std::size_t shared_waiters_{0};
    waiter_list waiters_;
    stop_token stopping_;
    worker_cancellation_registration shutdown_;
    bool stopped_{false};
    bool dispatching_{false};
};

pool_lease_scheduler::pool_lease_scheduler(std::size_t pool_size, worker_ref worker_value) :
    worker_(worker_value.valid() ? std::move(worker_value) : throw std::invalid_argument("pool lease scheduler requires a valid worker")),
    free_head_(pool_size != 0 ? pool_size - 1 : throw std::invalid_argument("pool lease scheduler capacity must be nonzero")),
    remaining_links_(free_head_ != 0 ? std::make_unique_for_overwrite<std::size_t[]>(free_head_) : nullptr) {
    for (std::size_t i = 0; i < free_head_; ++i) {
        remaining_links_[i] = i;
    }
}

pool_lease_scheduler::~pool_lease_scheduler() {
    if (reserved_acquires_.load(std::memory_order_acquire) != 0 || leased_count_ != 0 || (waiter_state_ && !waiter_state_->waiters_.empty())) {
        std::terminate();
    }
}

pool_lease_acquire_operation pool_lease_scheduler::acquire(operation_options options) & noexcept {
    return pool_lease_acquire_operation(*this, std::move(options));
}

std::optional<pool_lease> pool_lease_scheduler::take_free_slot() noexcept {
    if (free_head_ == no_free_slot) {
        return std::nullopt;
    }
    const auto slot = free_head_;
    free_head_ = slot_link(slot);
    ++leased_count_;
    return pool_lease(*this, slot);
}

std::optional<pool_lease> pool_lease_scheduler::try_acquire() & {
    if (!worker_.is_current()) {
        throw std::logic_error("pool lease acquire must run on its bound worker");
    }
    return closing_ ? std::nullopt : take_free_slot();
}

void pool_lease_scheduler::release(std::size_t slot) noexcept {
    if (!worker_.is_current()) {
        std::terminate();
    }
    if (waiter_state_) {
        if (auto* waiter = waiter_state_->next()) {
            waiter->finish(wait_result<pool_lease>::from_value(pool_lease(*this, slot)));
            detail::pool_lease_waiter::dispatch(*this);
            return;
        }
    }
    slot_link(slot) = free_head_;
    free_head_ = slot;
    --leased_count_;
}

bool pool_lease_scheduler::close() noexcept {
    if (closing_) {
        return false;
    }
    closing_ = true;
    if (waiter_state_) {
        waiter_state_->complete_waiters(wait_status::closed);
    }
    return true;
}

bool pool_lease_scheduler::closed() const noexcept {
    return closing_;
}

void pool_lease_scheduler::prepare_waiters() {
    if (!waiter_state_) {
        auto pending = std::make_unique<waiter_state_type>(worker_);
        // Allocation can reenter the scheduler and publish a queue of its own.
        if (!waiter_state_) {
            waiter_state_ = std::move(pending);
        }
    }
}

void detail::pool_lease_waiter::dispatch(pool_lease_scheduler& scheduler) noexcept {
    if (auto* queue = scheduler.waiter_state_.get(); queue && queue->shared_waiters_ != 0) {
        queue->dispatch_shared();
    }
}

bool detail::pool_lease_waiter::expired() const noexcept {
    return deadline_ && *deadline_ <= std::chrono::steady_clock::now();
}

void detail::pool_lease_waiter::unlink() noexcept {
    if (auto* queue = owner_->waiter_state_.get()) {
        queue->remove(*this);
    }
    timer_.cancel();
}

void detail::pool_lease_waiter::retire() noexcept {
    cancellation_.reset();
    unlink();
}

void detail::pool_lease_waiter::deliver(wait_result<pool_lease> result) noexcept {
    if (shared_) {
        shared_->resolve_(*this, std::move(result));
    } else {
        static_cast<pool_lease_acquire_operation&>(*this).resolve(std::move(result));
    }
}

void detail::pool_lease_waiter::finish(wait_result<pool_lease> result) noexcept {
    unlink();
    // A request with an active phase retains its single stop subscription
    // across the handoff. No other completion may address it again.
    active_ = result.has_value() && can_share();
    if (!active_) {
        cancellation_.reset();
    }
    deliver(std::move(result));
}

bool detail::pool_lease_waiter::try_share() noexcept {
    if (!can_share()) {
        return false;
    }
    const auto slot = shared_->available_(*this);
    if (!slot) {
        return false;
    }
    unlink();
    active_ = true;
    shared_->share_(*this, *slot);
    return true;
}

void detail::pool_lease_waiter::interrupt(wait_status status) noexcept {
    if (auto* queue = owner_->waiter_state_.get(); queue && queue->waiters_.contains(*this)) {
        auto& scheduler = *owner_;
        finish(wait_result<pool_lease>::from_status(status));
        dispatch(scheduler);
    }
}

void detail::pool_lease_waiter::cancel() noexcept {
    if (active_) {
        shared_->cancel_active_(*this);
    } else {
        interrupt(wait_status::cancelled);
    }
}

void detail::pool_lease_waiter::arm_stop() {
    if (stop_.stoppable()) {
        cancellation_.arm(owner_->worker_, stop_, function_ref<void() noexcept>::from_member<&pool_lease_waiter::cancel>(*this));
    }
}

bool detail::pool_lease_waiter::try_complete() noexcept {
    if (owner_->closing_) {
        finish(wait_result<pool_lease>::from_status(wait_status::closed));
    } else if (stopped()) {
        finish(wait_result<pool_lease>::from_status(wait_status::cancelled));
    } else {
        // A reservation starts new work. For ordinary leases the deadline
        // only bounds waiting, and cleanup may take an idle slot during stop.
        const bool needs_admission = can_share() || owner_->free_head_ == pool_lease_scheduler::no_free_slot;
        if (needs_admission && ((!owner_->worker_.accepting() && !retained_io_.available_for(owner_->worker_)) || worker_ref_access::timers_stopping(owner_->worker_))) {
            finish(wait_result<pool_lease>::from_status(wait_status::worker_stopping));
        } else if (needs_admission && expired()) {
            finish(wait_result<pool_lease>::from_status(wait_status::timed_out));
        } else if (auto lease = owner_->take_free_slot()) {
            finish(wait_result<pool_lease>::from_value(std::move(*lease)));
        } else {
            return (!owner_->waiter_state_ || owner_->waiter_state_->waiters_.empty()) && try_share();
        }
    }
    return true;
}

bool detail::pool_lease_waiter::prepare(const operation_deadline& deadline, retained_io_token retained_io) {
    if (!owner_->worker_.is_current()) {
        throw std::logic_error("pool lease acquire must run on its bound worker");
    }
    deadline_ = deadline.deadline();
    // A provider can finish bounded I/O on behalf of a live dependent.
    // Neither an unbounded request nor a token from another worker qualifies.
    if (retained_io && deadline_ && retained_io.available_for(owner_->worker_)) {
        retained_io_ = retained_io;
    }
    if (can_share()) {
        arm_stop();
        // This arrival itself supplies demand, even if every older waiter
        // is an exclusive request whose cancellation has yet to dispatch.
        if (owner_->waiter_state_) {
            owner_->waiter_state_->dispatch_shared();
        }
    }
    if (try_complete()) {
        return true;
    }
    owner_->prepare_waiters();
    return false;
}

void detail::pool_lease_waiter::enqueue() {
    // A composing awaiter or lazy queue setup may have changed admission.
    if (try_complete()) {
        return;
    }
    if (deadline_) {
        // No queue link exists during fallible setup. A reentrant release
        // returns the slot to the pool, not to a half-constructed operation.
        auto on_timer = [this](worker_timer_status status) noexcept {
            interrupt(status == worker_timer_status::expired ? wait_status::timed_out : wait_status::worker_stopping);
        };
        const bool armed = retained_io_ ? schedule_io_timer(timer_, retained_io_, *deadline_, on_timer) : timer_.schedule(owner_->worker_, *deadline_, on_timer);
        if (!armed) {
            finish(wait_result<pool_lease>::from_status(wait_status::worker_stopping));
            return;
        }
    }
    if (!can_share()) {
        arm_stop();
    }
    if ((deadline_ || stop_.has_state()) && try_complete()) {
        return;
    }
    owner_->waiter_state_->push(*this);
}

void pool_lease_acquire_operation::run_completion(worker_completion_node* node) {
    const auto continuation = static_cast<pool_lease_acquire_operation*>(node)->completion_.continuation();
    continuation.resume();
}

pool_lease_acquire_operation::pool_lease_acquire_operation(pool_lease_scheduler& owner_value, operation_options options) noexcept :
    worker_completion_node{nullptr, &run_completion},
    pool_lease_waiter(&owner_value, std::move(options.stop_token_)),
    timeout_(options.timeout_) {
    owner_->reserved_acquires_.fetch_add(1, std::memory_order_relaxed);
}

pool_lease_acquire_operation::pool_lease_acquire_operation(pool_lease_acquire_operation&& other) noexcept :
    worker_completion_node{nullptr, &run_completion},
    pool_lease_waiter(std::exchange(other.owner_, nullptr), std::move(other.stop_)),
    wait_(std::move(other.wait_)),
    timeout_(other.timeout_),
    on_leave_(std::exchange(other.on_leave_, nullptr)) {}

pool_lease_acquire_operation::~pool_lease_acquire_operation() {
    if (completion_.unconsumed_after_suspend()) {
        std::terminate();
    }
    if (owner_) {
        // Drop an unobserved synchronous grant before unpinning its scheduler.
        (void)completion_.take_ready_before_suspend();
        owner_->reserved_acquires_.fetch_sub(1, std::memory_order_release);
    }
}

void pool_lease_acquire_operation::resolve(wait_result<pool_lease> result_value) noexcept {
    if (completion_.complete(std::move(result_value))) {
        if (const auto callback = std::exchange(on_leave_, nullptr)) {
            callback();
        }
        owner_->worker_.enqueue_completion_or_terminate(*this);
    }
}

bool pool_lease_acquire_operation::await_ready() {
    wait_.start();
    return prepare(operation_deadline(timeout_));
}

bool pool_lease_acquire_operation::await_suspend(std::coroutine_handle<> continuation) {
    enqueue();
    return completion_.suspend(continuation);
}

wait_result<pool_lease> pool_lease_acquire_operation::await_resume() noexcept {
    return completion_.take_value();
}

}  // namespace ruvia
