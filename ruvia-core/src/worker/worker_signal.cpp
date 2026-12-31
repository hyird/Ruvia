#include "ruvia/worker_signal.h"

#include <exception>
#include <stdexcept>
#include <utility>

namespace ruvia {

worker_signal::wait_operation::wait_operation(wait_operation&& other) noexcept :
    worker_completion_node{nullptr, &wait_operation::run_completion},
    signal_(std::exchange(other.signal_, nullptr)) {
    if (other.started_) {
        std::terminate();
    }
}

worker_signal::wait_operation::~wait_operation() {
    if (state_ != await_state_type::idle) {
        std::terminate();
    }
    if (signal_ != nullptr && signal_->worker_.valid() && !signal_->worker_.is_current()) {
        std::terminate();
    }
    release_reservation();
}

bool worker_signal::wait_operation::await_ready() {
    if (signal_ == nullptr || started_) {
        throw std::logic_error("worker signal wait cannot be awaited");
    }
    if (!signal_->worker_.is_current()) {
        throw std::logic_error("worker signal operation must run on its worker");
    }
    started_ = true;
    if (!signal_->pending_) {
        return false;
    }
    signal_->pending_ = false;
    return true;
}

bool worker_signal::wait_operation::await_suspend(std::coroutine_handle<> value) noexcept {
    continuation_ = value;
    state_ = await_state_type::linked;
    signal_->waiters_.push_back(*this);
    return true;
}

void worker_signal::wait_operation::await_resume() noexcept {
    release_reservation();
}

worker_signal::wait_operation::wait_operation(worker_signal& signal) noexcept :
    worker_completion_node{nullptr, &wait_operation::run_completion},
    signal_(&signal) {
    ++signal.reserved_waits_;
}

void worker_signal::wait_operation::run_completion(worker_completion_node* raw) {
    auto* const waiter = static_cast<wait_operation*>(raw);
    auto* const signal = waiter->signal_;
    const auto continuation = waiter->continuation_;
    signal->resume_scheduled(waiter, continuation);
}

void worker_signal::wait_operation::release_reservation() noexcept {
    if (signal_ != nullptr) {
        --signal_->reserved_waits_;
        signal_ = nullptr;
    }
}

worker_signal::worker_signal(worker_ref worker_value) :
    worker_(require_worker(std::move(worker_value))) {}

worker_signal::~worker_signal() {
    if (!waiters_.empty() || scheduled_waiters_ != 0 || reserved_waits_ != 0) {
        std::terminate();
    }
}

worker_signal::wait_operation worker_signal::wait() & {
    require_current_worker();
    return wait_operation(*this);
}

worker_ref worker_signal::require_worker(worker_ref worker_value) {
    if (!worker_value.valid()) {
        throw std::invalid_argument("worker signal requires a valid worker");
    }
    return worker_value;
}

void worker_signal::require_current_worker() const {
    if (!worker_.is_current()) {
        throw std::logic_error("worker signal operation must run on its worker");
    }
}

void worker_signal::notify() & {
    require_current_worker();

    auto* waiter = waiters_.take_all();
    if (waiter == nullptr) {
        pending_ = true;
        return;
    }

    while (waiter != nullptr) {
        auto* next_value = waiter->wait_next_;
        waiter->wait_next_ = nullptr;
        waiter->state_ = await_state_type::scheduled;
        ++scheduled_waiters_;
        // A detached intrusive node has no recoverable owner. Enqueue failure
        // (detached context) is terminal instead of silently stranding the continuation.
        worker_.enqueue_completion_or_terminate(*waiter);
        waiter = next_value;
    }
}

void worker_signal::resume_scheduled(wait_operation* waiter, std::coroutine_handle<> continuation) {
    if (!worker_.is_current() || waiter->state_ != await_state_type::scheduled || waiter->continuation_ != continuation || scheduled_waiters_ == 0) {
        std::terminate();
    }
    --scheduled_waiters_;
    waiter->continuation_ = {};
    waiter->state_ = await_state_type::idle;
    continuation.resume();
}

}  // namespace ruvia
