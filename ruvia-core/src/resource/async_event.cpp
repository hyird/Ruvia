#include "ruvia/async_event.h"

#include <memory>
#include <mutex>
#include <optional>
#include <utility>

namespace ruvia {

struct async_event::state final {
    std::mutex mutex_;
    queue_type waiters_{mutex_};
    std::optional<wait_status> result_;
};

async_event::async_event() :
    state_(std::make_shared<state>()) {}

async_event::~async_event() {
    queue_type::batch ready;
    const std::lock_guard lock(state_->mutex_);
    if (!state_->result_) {
        state_->result_ = wait_status::closed;
        ready.complete_all(state_->waiters_, wait_status::closed);
    }
}

void async_event::set() noexcept {
    queue_type::batch ready;
    const std::lock_guard lock(state_->mutex_);
    state_->result_ = wait_status::value;
    // A timer may already have expired on a paused worker. Granting, rather
    // than closing, checks every waiter's bounds at the point of publication.
    while (!state_->waiters_.empty()) {
        (void)ready.grant_one(state_->waiters_);
    }
}

bool async_event::is_set() const noexcept {
    const std::lock_guard lock(state_->mutex_);
    return state_->result_ == wait_status::value;
}

std::optional<wait_status> async_event::probe::operator()(queue_type::batch&) const noexcept {
    return owner_->result_;
}

async_event::wait_operation async_event::wait(worker_ref worker, operation_options options) const& {
    return state_->waiters_.wait(std::move(worker), std::move(options), probe{state_});
}

async_event::wait_operation async_event::wait_for_cleanup(worker_ref worker) const& {
    return state_->waiters_.wait(std::move(worker), {}, probe{state_}, detail::fifo_wait_mode::cleanup);
}

}  // namespace ruvia
