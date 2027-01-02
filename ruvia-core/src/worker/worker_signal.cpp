#include "ruvia/worker_signal.h"

#include <exception>
#include <stdexcept>
#include <utility>

namespace ruvia {

worker_signal::wait_operation::wait_operation(wait_operation&& other) noexcept :
    worker_completion_node{nullptr, &wait_operation::run_completion},
    wait_(std::move(other.wait_)),
    signal_(std::exchange(other.signal_, nullptr)) {}

worker_signal::wait_operation::~wait_operation() {
    if (signal_ != nullptr && signal_->worker_.valid() && !signal_->worker_.is_current()) {
        std::terminate();
    }
    release_reservation();
}

bool worker_signal::wait_operation::await_ready() {
    wait_.start();
    if (!detail::worker_ref_access::can_resume_here(signal_->worker_)) {
        throw std::logic_error("worker signal wait must run on its attached worker");
    }
    return signal_->take_pending();
}

bool worker_signal::wait_operation::await_suspend(std::coroutine_handle<> value) noexcept {
    if (signal_->take_pending()) {
        return false;
    }
    wait_.suspend();
    continuation_ = value;
    signal_->waiters_.push_back(*this);
    return true;
}

void worker_signal::wait_operation::await_resume() noexcept {
    if (continuation_) {
        std::terminate();
    }
    wait_.resume();
    release_reservation();
}

worker_signal::wait_operation::wait_operation(worker_signal& signal) noexcept :
    worker_completion_node{nullptr, &wait_operation::run_completion},
    signal_(&signal) {
    ++signal.reserved_waits_;
}

void worker_signal::wait_operation::run_completion(worker_completion_node* raw) {
    auto* const waiter = static_cast<wait_operation*>(raw);
    std::exchange(waiter->continuation_, {}).resume();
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
    if (reserved_waits_ != 0) {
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
        // A detached intrusive node has no recoverable owner. Enqueue failure
        // (detached context) is terminal instead of silently stranding the continuation.
        worker_.enqueue_completion_or_terminate(*waiter);
        waiter = next_value;
    }
}

}  // namespace ruvia
