#include "ruvia/async_semaphore.h"

#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <utility>

#include "ruvia/worker_wait.h"

namespace ruvia {

struct async_semaphore::state final {
    explicit state(std::size_t capacity) noexcept :
        capacity_(capacity),
        available_(capacity) {}

    // Empty means saturated. A returned permit goes directly to the queue
    // head, so available_ is always zero while any waiter is linked.
    [[nodiscard]] std::optional<wait_status> take_locked() noexcept {
        if (closed_) {
            return wait_status::closed;
        }
        if (available_ == 0) {
            return std::nullopt;
        }
        --available_;
        return wait_status::value;
    }

    [[nodiscard]] static task<wait_result<permit>> acquire(std::shared_ptr<state> owner, worker_ref worker, operation_options options, detail::fifo_wait_mode mode) {
        const auto take = [target = owner.get()](auto&) noexcept {
            return target->take_locked();
        };
        const auto status = co_await owner->waiters_.wait(std::move(worker), std::move(options), take, mode);
        if (status != wait_status::value) {
            co_return wait_result<permit>::from_status(status);
        }
        co_return wait_result<permit>::from_value(permit(std::move(owner)));
    }

    void release() noexcept {
        detail::bounded_wait_fifo<>::batch ready;
        const std::lock_guard lock(mutex_);
        if (!ready.grant_one(waiters_)) {
            ++available_;
        }
    }

    const std::size_t capacity_;
    std::mutex mutex_;
    std::size_t available_;
    bool closed_{false};
    detail::bounded_wait_fifo<> waiters_{mutex_};
};

async_semaphore::permit::permit(std::shared_ptr<state> owner) noexcept :
    owner_(std::move(owner)) {}

async_semaphore::permit& async_semaphore::permit::operator=(permit&& other) noexcept {
    // Posting the old permit's handoff can reenter this handle.
    permit incoming(std::move(other));
    owner_.swap(incoming.owner_);
    return *this;
}

async_semaphore::permit::~permit() {
    release();
}

bool async_semaphore::permit::valid() const noexcept {
    return owner_ != nullptr;
}

void async_semaphore::permit::release() noexcept {
    if (auto owner = std::move(owner_)) {
        owner->release();
    }
}

async_semaphore::async_semaphore(std::size_t capacity) {
    if (capacity == 0) {
        throw std::invalid_argument("async_semaphore capacity must be nonzero");
    }
    state_ = std::make_shared<state>(capacity);
}

async_semaphore::~async_semaphore() {
    close();
}

std::size_t async_semaphore::capacity() const noexcept {
    return state_->capacity_;
}

std::size_t async_semaphore::available() const noexcept {
    const std::lock_guard lock(state_->mutex_);
    return state_->closed_ ? 0 : state_->available_;
}

bool async_semaphore::closed() const noexcept {
    const std::lock_guard lock(state_->mutex_);
    return state_->closed_;
}

std::optional<async_semaphore::permit> async_semaphore::try_acquire() const noexcept {
    {
        const std::lock_guard lock(state_->mutex_);
        if (state_->take_locked() != wait_status::value) {
            return std::nullopt;
        }
    }
    return permit(state_);
}

task<wait_result<async_semaphore::permit>> async_semaphore::acquire(worker_ref worker, operation_options options) const& {
    return state::acquire(state_, std::move(worker), std::move(options), detail::fifo_wait_mode::admission);
}

task<wait_result<async_semaphore::permit>> async_semaphore::acquire_for_cleanup(worker_ref worker) const& {
    return state::acquire(state_, std::move(worker), {}, detail::fifo_wait_mode::cleanup);
}

void async_semaphore::close() noexcept {
    detail::bounded_wait_fifo<>::batch ready;
    const std::lock_guard lock(state_->mutex_);
    state_->closed_ = true;
    ready.complete_all(state_->waiters_, wait_status::closed);
}

}  // namespace ruvia
