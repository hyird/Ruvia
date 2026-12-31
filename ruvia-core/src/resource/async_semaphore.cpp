#include "ruvia/async_semaphore.h"

#include <coroutine>
#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <utility>

#include "ruvia/stop_token.h"
#include "ruvia/worker_wait.h"

namespace ruvia {

struct async_semaphore::state final {
    explicit state(std::size_t capacity) noexcept :
        capacity_(capacity),
        available_(capacity) {}

    // Only a contended acquisition needs a shutdown registration. Its callback
    // can outlive the acquiring task, so it never points into that task's frame.
    struct waiter final {
        waiter(std::shared_ptr<state> owner, worker_ref worker, operation_options options, admission mode) noexcept :
            owner_(std::move(owner)),
            worker_(std::move(worker)),
            mode_(mode),
            wait_(std::move(options)) {}

        void operator&() const = delete;

        void worker_stopping() noexcept {
            on_end(wait_status::worker_stopping);
        }

        void on_end(wait_status status) noexcept {
            detail::end_fifo_wait(*this, status, owner_->mutex_, owner_->waiters_);
        }

        [[nodiscard]] std::optional<wait_status> ended() const noexcept {
            if (mode_ == admission::cleanup) {
                return std::nullopt;
            }
            return worker_.accepting() ? wait_.bounds().ended() : wait_status::worker_stopping;
        }

        [[nodiscard]] bool await_ready() {
            wait_.bounds().start(worker_, "async_semaphore::acquire must run on its caller worker");
            return false;
        }

        [[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation) {
            return detail::suspend_fifo_wait(*this, continuation, owner_->mutex_, owner_->waiters_, [this](bool armed, auto&) noexcept {
                auto status = armed ? ended() : wait_status::worker_stopping;
                if (!status) {
                    status = owner_->take_locked();
                }
                if (!status) {
                    return false;
                }
                (void)wait_.completion().complete(std::move(*status));
                return true;
            }, mode_ == admission::cleanup ? detail::bounded_wait_arm_mode::none : detail::bounded_wait_arm_mode::regular);
        }

        [[nodiscard]] wait_status await_resume() noexcept {
            wait_.reset_stop();
            wait_.cancel_deadline();
            return wait_.completion().take_value();
        }

        worker_shutdown_registration shutdown_registration_;
        std::shared_ptr<state> owner_;
        worker_ref worker_;
        const admission mode_;
        waiter* previous_{nullptr};
        waiter* next_{nullptr};
        bool queued_{false};
        detail::bounded_wait_node<wait_status> wait_;
    };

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

    [[nodiscard]] std::optional<wait_status> admit(const worker_ref& worker, const stop_token& stop, const operation_deadline& deadline, admission mode) noexcept {
        const std::lock_guard lock(mutex_);
        if (mode == admission::cleanup) {
            return take_locked();
        }
        if (!worker.accepting()) {
            return wait_status::worker_stopping;
        }
        if (stop.stop_requested()) {
            return wait_status::cancelled;
        }
        if (deadline.expired()) {
            return wait_status::timed_out;
        }
        return take_locked();
    }

    void release() noexcept {
        detail::bounded_wait_batch<waiter> ready;
        const std::lock_guard lock(mutex_);
        while (auto* head = waiters_.front()) {
            (void)waiters_.remove(*head);
            // Don't depend on the worker running a pending timer or stop callback.
            if (const auto ended = head->ended()) {
                ready.complete(*head, *ended);
            } else {
                ready.complete(*head, wait_status::value);
                return;
            }
        }
        ++available_;
    }

    const std::size_t capacity_;
    std::mutex mutex_;
    std::size_t available_;
    bool closed_{false};
    intrusive_waiter_fifo<waiter> waiters_;
};

async_semaphore::permit::permit(std::shared_ptr<state> owner) noexcept :
    owner_(std::move(owner)) {}

async_semaphore::permit& async_semaphore::permit::operator=(permit&& other) noexcept {
    if (this != &other) {
        release();
        owner_ = std::move(other.owner_);
    }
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
    return acquire_task(state_, std::move(worker), std::move(options), admission::regular);
}

task<wait_result<async_semaphore::permit>> async_semaphore::acquire_for_cleanup(worker_ref worker) const& {
    return acquire_task(state_, std::move(worker), {}, admission::cleanup);
}

task<wait_result<async_semaphore::permit>> async_semaphore::acquire_task(std::shared_ptr<state> owner, worker_ref worker, operation_options options, admission mode) {
    if (!worker.is_current()) {
        throw std::logic_error("async_semaphore::acquire must run on its caller worker");
    }
    const operation_deadline deadline(options.timeout_);
    auto status = owner->admit(worker, options.stop_token_, deadline, mode);
    if (!status) {
        options.timeout_ = deadline.timeout();
        auto pending = std::make_shared<state::waiter>(owner, std::move(worker), std::move(options), mode);
        if (mode == admission::regular && !pending->worker_.register_shutdown(pending, &state::waiter::shutdown_registration_)) {
            co_return wait_result<permit>::from_status(wait_status::worker_stopping);
        }
        status = co_await *pending;
    }
    if (*status != wait_status::value) {
        co_return wait_result<permit>::from_status(*status);
    }
    co_return wait_result<permit>::from_value(permit(std::move(owner)));
}

void async_semaphore::close() noexcept {
    detail::bounded_wait_batch<state::waiter> ready;
    const std::lock_guard lock(state_->mutex_);
    state_->closed_ = true;
    ready.complete_all(state_->waiters_, wait_status::closed);
}

}  // namespace ruvia
