#include "ruvia/pool_lease.h"

#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>

#include "ruvia/detail/indexed_waiter_directory.h"
#include "ruvia/failure_report.h"
#include "ruvia/move_only_function.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_cancellation.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"
#include "ruvia/worker_wait.h"
#include "worker/worker_dispatcher.h"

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

struct pool_lease_scheduler::waiter_state_type final : std::enable_shared_from_this<waiter_state_type> {
    using acquire_result_type = wait_result<pool_lease>;

    explicit waiter_state_type(worker_ref worker_value) noexcept :
        worker_(std::move(worker_value)) {}

    [[nodiscard]] const worker_ref& worker() const noexcept {
        return worker_;
    }

    // First member: unlinks from the worker registry after every other member is gone.
    worker_shutdown_registration shutdown_registration_;
    worker_ref worker_;
    intrusive_waiter_fifo<detail::pool_lease_waiter> waiters_;
    detail::indexed_waiter_directory<pool_lease_acquire_operation*> cancel_directory_;
    bool finished_{false};

    [[nodiscard]] detail::pool_lease_waiter* next() noexcept {
        while (!finished_) {
            auto* waiter = waiters_.front();
            if (waiter == nullptr) {
                break;
            }
            // Capacity can return before a timer or remote stop is dispatched.
            const auto ended = waiter->ended();
            if (!ended) {
                return waiter;
            }
            (void)waiters_.remove(*waiter);
            waiter->resolve(acquire_result_type::from_status(*ended));
        }
        return nullptr;
    }

    void complete_all(wait_status status) noexcept {
        // Commit the whole queue before the first leave callback can cancel
        // another waiter, release a slot or initiate the other shutdown path.
        if (std::exchange(finished_, true)) {
            return;
        }
        while (auto* waiter = waiters_.front()) {
            (void)waiters_.remove(*waiter);
            waiter->resolve(acquire_result_type::from_status(status));
        }
    }

    void worker_stopping() noexcept {
        if (worker_.is_current()) {
            complete_all(wait_status::worker_stopping);
            return;
        }
        try {
            (void)worker_.defer_completion([retained = shared_from_this()] {
                retained->complete_all(wait_status::worker_stopping);
            });
        } catch (...) {
            report_unhandled_failure("pool_lease_scheduler::worker_stopping", std::current_exception());
            std::terminate();
        }
    }

    void dispatch(std::uint64_t waiter_id) noexcept {
        if (auto* waiter = cancel_directory_.find(waiter_id)) {
            waiter->on_end(wait_status::cancelled);
        }
    }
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
    if (reserved_acquires_.load(std::memory_order_acquire) != 0 || leased_count_ != 0 || detail::pool_lease_access::waiting(*this)) {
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
            (void)waiter_state_->waiters_.remove(*waiter);
            waiter->resolve(wait_result<pool_lease>::from_value(pool_lease(*this, slot)));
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
        waiter_state_->complete_all(wait_status::closed);
    }
    return true;
}

bool pool_lease_scheduler::closed() const noexcept {
    return closing_;
}

void pool_lease_acquire_operation::run_completion(worker_completion_node* node) {
    const auto continuation = static_cast<pool_lease_acquire_operation*>(node)->completion_.continuation();
    continuation.resume();
}

pool_lease_acquire_operation::pool_lease_acquire_operation(pool_lease_scheduler& owner_value, operation_options options) noexcept :
    worker_completion_node{nullptr, &run_completion},
    pool_lease_waiter(std::in_place_type<pool_lease_acquire_operation>),
    bounds_(owner_value.worker_, std::move(options)),
    owner_(&owner_value) {
    owner_->reserved_acquires_.fetch_add(1, std::memory_order_relaxed);
}

pool_lease_acquire_operation::pool_lease_acquire_operation(pool_lease_acquire_operation&& other) noexcept :
    worker_completion_node{nullptr, &run_completion},
    pool_lease_waiter(std::in_place_type<pool_lease_acquire_operation>),
    bounds_(std::move(other.bounds_)),
    owner_(std::exchange(other.owner_, nullptr)),
    on_leave_(std::exchange(other.on_leave_, nullptr)),
    on_leave_context_(std::exchange(other.on_leave_context_, nullptr)) {}

pool_lease_acquire_operation::~pool_lease_acquire_operation() {
    if (completion_.unconsumed_after_suspend()) {
        std::terminate();
    }
    if (owner_ != nullptr) {
        if (queued_) {
            if (owner_->worker_.valid() && !owner_->worker_.is_current()) {
                std::terminate();
            }
            cancel_registrations();
        }
        // Drop an unobserved synchronous grant before unpinning its scheduler.
        (void)completion_.take_ready_before_suspend();
        owner_->reserved_acquires_.fetch_sub(1, std::memory_order_release);
    }
}

void pool_lease_acquire_operation::cancel_registrations() noexcept {
    if (queued_) {
        (void)owner_->waiter_state_->waiters_.remove(*this);
    }
    bounds_.cancel_deadline();
    if (waiter_id_ != 0) {
        stop_registration_.reset();
        (void)owner_->waiter_state_->cancel_directory_.erase(waiter_id_);
        waiter_id_ = 0;
    }
}

void pool_lease_acquire_operation::notify_leave() noexcept {
    auto* const context = std::exchange(on_leave_context_, nullptr);
    if (auto* const callback = std::exchange(on_leave_, nullptr)) {
        callback(context);
    }
}

void pool_lease_acquire_operation::resolve(wait_result<pool_lease> result_value) noexcept {
    cancel_registrations();
    // A suspended operation keeps both its node and its scheduler alive.
    const auto& worker = owner_->worker_;
    worker_completion_node* const wake = completion_.complete(std::move(result_value)) ? this : nullptr;
    notify_leave();
    if (wake != nullptr) {
        worker.enqueue_completion_or_terminate(*wake);
    }
}

void pool_lease_acquire_operation::on_end(wait_status status) noexcept {
    if (queued_ && !owner_->waiter_state_->finished_) {
        resolve(wait_result<pool_lease>::from_status(status));
    }
}

bool pool_lease_acquire_operation::try_complete() noexcept {
    using result_type = wait_result<pool_lease>;
    if (owner_->closing_) {
        (void)completion_.complete(result_type::from_status(wait_status::closed));
    } else if (bounds_.stop_requested()) {
        (void)completion_.complete(result_type::from_status(wait_status::cancelled));
    } else if (auto lease = owner_->take_free_slot()) {
        (void)completion_.complete(result_type::from_value(std::move(*lease)));
    } else if (!owner_->worker_.accepting() || detail::worker_dispatcher::of(owner_->worker_)->timers().stopping()) {
        (void)completion_.complete(result_type::from_status(wait_status::worker_stopping));
    } else if (bounds_.deadline_passed()) {
        (void)completion_.complete(result_type::from_status(wait_status::timed_out));
    } else {
        return false;
    }
    return true;
}

bool pool_lease_acquire_operation::await_ready() {
    bounds_.start("pool lease acquire must run on its bound worker");
    if (try_complete()) {
        return true;
    }
    return !owner_->prepare_waiters() && try_complete();
}

bool pool_lease_scheduler::prepare_waiters() {
    if (!waiter_state_) {
        auto pending = std::make_shared<waiter_state_type>(worker_);
        // Allocation can reenter the scheduler and publish a queue of its own.
        if (!waiter_state_) {
            if (!worker_.register_shutdown(pending, &waiter_state_type::shutdown_registration_)) {
                return false;
            }
            waiter_state_ = std::move(pending);
        }
    }
    return !waiter_state_->finished_;
}

bool detail::pool_lease_access::prepare(pool_lease_scheduler& scheduler) {
    return scheduler.worker_.accepting() && !worker_dispatcher::of(scheduler.worker_)->timers().stopping() && scheduler.prepare_waiters();
}

bool detail::pool_lease_access::enqueue(pool_lease_scheduler& scheduler, pool_lease_waiter& waiter) noexcept {
    // The worker can stop during timer setup, after prepare() succeeded.
    if (scheduler.waiter_state_->finished_ || !scheduler.worker_.accepting()) {
        return false;
    }
    scheduler.waiter_state_->waiters_.push_back(waiter);
    return true;
}

bool detail::pool_lease_access::remove(pool_lease_scheduler& scheduler, pool_lease_waiter& waiter) noexcept {
    return waiter.queued_ && !scheduler.waiter_state_->finished_ && scheduler.waiter_state_->waiters_.remove(waiter);
}

bool detail::pool_lease_access::waiting(const pool_lease_scheduler& scheduler) noexcept {
    return scheduler.waiter_state_ && scheduler.waiter_state_->waiters_.front() != nullptr;
}

detail::pool_lease_waiter* detail::pool_lease_access::next(pool_lease_scheduler& scheduler) noexcept {
    return scheduler.waiter_state_ ? scheduler.waiter_state_->next() : nullptr;
}

bool pool_lease_acquire_operation::await_suspend(std::coroutine_handle<> continuation) {
    // A composing awaiter can return a lease or close the pool between the
    // two calls. Reuse the original absolute deadline, not a new timeout.
    if (try_complete()) {
        return false;
    }
    auto& waiter_state = *owner_->waiter_state_;
    waiter_state.waiters_.push_back(*this);

    bool armed = false;
    try {
        armed = bounds_.arm_deadline<pool_lease_acquire_operation, &pool_lease_acquire_operation::on_end>(*this);
        if (queued_ && armed && bounds_.token().stoppable()) {
            waiter_id_ = waiter_state.cancel_directory_.insert(this);
        }
    } catch (...) {
        if (!queued_) {
            return false;  // A reentrant handoff already committed the result.
        }
        cancel_registrations();
        throw;
    }
    if (!queued_) {
        // Either allocation can reenter. Retire any registration published
        // after the handoff, before its address can outlive the operation.
        cancel_registrations();
        return false;
    }
    if (!armed) {
        resolve(wait_result<pool_lease>::from_status(wait_status::worker_stopping));
    } else if (waiter_id_ != 0) {
        // Unregistration joins this callback. Only the shared queue and id
        // may escape it; on the worker the linked waiter is already known.
        auto cancel = [this]() noexcept {
            if (owner_->worker_.is_current()) {
                on_end(wait_status::cancelled);
                return;
            }
            detail::defer_worker_cancellation_task(owner_->worker_, worker_cancellation_dispatch(owner_->waiter_state_, waiter_id_));
        };
        static_assert(move_only_function_fits_inline<decltype(cancel)>);
        bounds_.token().register_callback(stop_registration_, std::move(cancel));
    }
    return completion_.suspend(continuation);
}

wait_result<pool_lease> pool_lease_acquire_operation::await_resume() noexcept {
    return completion_.take_value();
}

}  // namespace ruvia
