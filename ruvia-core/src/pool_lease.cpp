#include "ruvia/pool_lease.h"

#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_cancellation.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"
#include "worker_dispatcher.h"

namespace ruvia {

class pool_lease_scheduler::impl_type final {
public:
    using acquire_result_type = wait_result<std::size_t>;

    static constexpr std::size_t no_free_slot = static_cast<std::size_t>(-1);
    static constexpr std::size_t slot_leased = static_cast<std::size_t>(-2);

    class waiter_queue_type final {
    public:
        void enqueue(pool_lease_acquire_operation& waiter) noexcept {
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

        void remove(pool_lease_acquire_operation& waiter) noexcept {
            if (!waiter.queued_) {
                return;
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
        }

        [[nodiscard]] bool commit_handoff(const worker_ref& worker, std::size_t index) noexcept {
            while (auto* waiter = head_) {
                // A release can run after the deadline but before its timer callback.
                if (waiter->bounds_.deadline_passed()) {
                    complete(worker, *waiter, acquire_result_type::from_status(wait_status::timed_out));
                    continue;
                }
                complete(worker, *waiter, acquire_result_type::from_value(index));
                return true;
            }
            return false;
        }

        void cancel(const worker_ref& worker, std::uint64_t id) noexcept {
            for (auto* waiter = head_; waiter != nullptr; waiter = waiter->next_) {
                if (waiter->waiter_id_ == id) {
                    complete(worker, *waiter, acquire_result_type::from_status(wait_status::cancelled));
                    return;
                }
            }
        }

        void complete_all(const worker_ref& worker, wait_status status) noexcept {
            while (auto* waiter = head_) {
                complete(worker, *waiter, acquire_result_type::from_status(status));
            }
        }

    private:
        static void complete(const worker_ref& worker, pool_lease_acquire_operation& waiter, acquire_result_type result) noexcept {
            if (auto continuation = waiter.resolve(std::move(result))) {
                worker.defer_resume(continuation);
            }
        }

        pool_lease_acquire_operation* head_{nullptr};
        pool_lease_acquire_operation* tail_{nullptr};
    };

    impl_type(std::size_t pool_size, const worker_ref& worker_value) :
        worker_(worker_value),
        next_free_(pool_size, no_free_slot),
        waiter_state_(std::make_shared<waiter_state_type>(worker_value)) {
        for (std::size_t i = 0; i < pool_size; ++i) {
            next_free_[i] = free_head_;
            free_head_ = i;
        }
        if (!worker_.register_shutdown(waiter_state_, &waiter_state_type::shutdown_registration_)) {
            waiter_state_->stopping_ = true;
        }
    }

    ~impl_type() {
        if (reserved_acquires_ != 0) {
            std::terminate();
        }
    }

    struct waiter_state_type final : std::enable_shared_from_this<waiter_state_type> {
        explicit waiter_state_type(worker_ref worker_value) :
            worker_(std::move(worker_value)),
            cancellation_target_(make_worker_cancellation_target(*this, worker_)) {}
        waiter_state_type(const waiter_state_type&) = delete;
        waiter_state_type& operator=(const waiter_state_type&) = delete;
        ~waiter_state_type() {
            cancellation_target_->detach(*this);
        }

        // First member: unlinks from the worker registry after every other member is gone.
        worker_shutdown_registration shutdown_registration_;
        worker_ref worker_;
        waiter_queue_type queue_;
        std::shared_ptr<worker_cancellation_target<waiter_state_type>> cancellation_target_;
        bool stopping_{false};

        void stop_waiters() noexcept {
            stopping_ = true;
            queue_.complete_all(worker_, wait_status::worker_stopping);
        }

        void worker_stopping() noexcept {
            if (worker_.is_current()) {
                stop_waiters();
                return;
            }
            try {
                (void)worker_.defer_completion([retained = shared_from_this()] {
                    retained->stop_waiters();
                });
            } catch (...) {
                std::terminate();
            }
        }

        void cancel_operation_by_id(std::uint64_t waiter_id) noexcept {
            queue_.cancel(worker_, waiter_id);
        }
    };

    using cancellation_target_type = worker_cancellation_target<waiter_state_type>;

    [[nodiscard]] std::optional<std::size_t> try_acquire_immediate() noexcept {
        if (closing_ || free_head_ == no_free_slot) {
            return std::nullopt;
        }
        const auto slot = free_head_;
        free_head_ = std::exchange(next_free_[slot], slot_leased);
        return slot;
    }

    [[nodiscard]] std::optional<acquire_result_type> try_acquire(const wait_bounds& bounds) {
        if (closing_) {
            return acquire_result_type::from_status(wait_status::closed);
        }
        if (bounds.stop_requested()) {
            return acquire_result_type::from_status(wait_status::cancelled);
        }
        if (const auto slot = try_acquire_immediate()) {
            return acquire_result_type::from_value(*slot);
        }
        const auto* const dispatcher = detail::worker_dispatcher::of(worker_);
        if (waiter_state_->stopping_ || !worker_.accepting() || dispatcher == nullptr || dispatcher->timers_stopping()) {
            return acquire_result_type::from_status(wait_status::worker_stopping);
        }
        if (bounds.deadline_passed()) {
            return acquire_result_type::from_status(wait_status::timed_out);
        }
        return std::nullopt;
    }

    void release(std::size_t slot) noexcept {
        if (slot >= next_free_.size() || next_free_[slot] != slot_leased) {
            std::terminate();
        }
        if (!closing_ && waiter_state_->queue_.commit_handoff(worker_, slot)) {
            return;
        }
        next_free_[slot] = free_head_;
        free_head_ = slot;
    }

    [[nodiscard]] bool close() noexcept {
        if (closing_) {
            return false;
        }
        closing_ = true;
        waiter_state_->queue_.complete_all(worker_, wait_status::closed);
        return true;
    }

    worker_ref worker_;
    std::vector<std::size_t> next_free_;
    std::size_t free_head_{no_free_slot};
    std::shared_ptr<waiter_state_type> waiter_state_;
    std::size_t reserved_acquires_{0};
    bool closing_{false};
};

pool_lease_scheduler::pool_lease_scheduler(std::size_t pool_size, const worker_ref& worker_value) {
    if (!worker_value.valid()) {
        throw std::invalid_argument("pool lease scheduler requires a valid worker");
    }
    impl_ = std::make_unique<impl_type>(pool_size, worker_value);
}

pool_lease_scheduler::~pool_lease_scheduler() = default;

pool_lease_acquire_operation pool_lease_scheduler::acquire(operation_options options) & {
    return pool_lease_acquire_operation(*impl_, std::move(options));
}

std::optional<std::size_t> pool_lease_scheduler::try_acquire() noexcept {
    return impl_->try_acquire_immediate();
}

pool_lease_acquire_operation::pool_lease_acquire_operation(pool_lease_scheduler::impl_type& owner_value, operation_options options) noexcept :
    owner_(&owner_value),
    bounds_(std::move(options)) {
    ++owner_->reserved_acquires_;
}

pool_lease_acquire_operation::pool_lease_acquire_operation(pool_lease_acquire_operation&& other) noexcept :
    owner_(other.awaited_ ? nullptr : std::exchange(other.owner_, nullptr)),
    on_leave_(std::exchange(other.on_leave_, nullptr)),
    on_leave_context_(std::exchange(other.on_leave_context_, nullptr)),
    bounds_(std::move(other.bounds_)) {
    if (other.awaited_) {
        std::terminate();
    }
}

pool_lease_acquire_operation::~pool_lease_acquire_operation() {
    stop_registration_.reset();
    if (completion_.unconsumed_after_suspend()) {
        std::terminate();
    }
    if (owner_ != nullptr) {
        if (queued_) {
            cancel_registrations();
        }
        on_leave_ = nullptr;
        on_leave_context_ = nullptr;
        --owner_->reserved_acquires_;
    }
}

void pool_lease_acquire_operation::cancel_registrations() noexcept {
    if (owner_ != nullptr) {
        owner_->waiter_state_->queue_.remove(*this);
    }
    bounds_.cancel_deadline();
    stop_registration_.reset();
}

void pool_lease_acquire_operation::notify_leave() noexcept {
    auto* const context = std::exchange(on_leave_context_, nullptr);
    if (auto* const callback = std::exchange(on_leave_, nullptr)) {
        callback(context);
    }
}

std::coroutine_handle<> pool_lease_acquire_operation::resolve(wait_result<std::size_t> result_value) noexcept {
    cancel_registrations();
    notify_leave();
    if (completion_.complete(std::move(result_value))) {
        return completion_.continuation();
    }
    return {};
}

void pool_lease_acquire_operation::on_end(wait_status status) noexcept {
    if (queued_) {
        if (auto continuation = resolve(wait_result<std::size_t>::from_status(status))) {
            owner_->worker_.defer_resume(continuation);
        }
    }
}

bool pool_lease_acquire_operation::await_ready() {
    if (owner_ == nullptr || awaited_) {
        throw std::logic_error("pool lease acquire cannot be awaited");
    }
    awaited_ = true;
    bounds_.start(owner_->worker_, "pool lease acquire must run on its bound worker");
    auto acquired = owner_->try_acquire(bounds_);
    if (!acquired) {
        return false;
    }
    (void)completion_.complete(std::move(*acquired));
    return true;
}

bool pool_lease_acquire_operation::await_suspend(std::coroutine_handle<> continuation) {
    auto& waiter_state = *owner_->waiter_state_;
    waiter_state.queue_.enqueue(*this);

    bool armed = false;
    try {
        armed = bounds_.arm_deadline<pool_lease_acquire_operation, &pool_lease_acquire_operation::on_end>(*this);
    } catch (...) {
        cancel_registrations();
        on_leave_ = nullptr;
        on_leave_context_ = nullptr;
        throw;
    }
    if (!armed) {
        (void)resolve(wait_result<std::size_t>::from_status(wait_status::worker_stopping));
    } else if (bounds_.token().stoppable()) {
        using target_type = pool_lease_scheduler::impl_type::cancellation_target_type;
        static_assert(worker_cancellation_post_is_inline<target_type>);
        waiter_id_ = waiter_state.cancellation_target_->next_operation_id();
        bounds_.token().register_callback(stop_registration_, worker_cancellation_post<target_type>(waiter_state.cancellation_target_.get(), waiter_id_));
    }
    return completion_.suspend(continuation);
}

wait_result<std::size_t> pool_lease_acquire_operation::await_resume() {
    return completion_.take_value();
}

void pool_lease_scheduler::release(std::size_t slot) noexcept {
    impl_->release(slot);
}

bool pool_lease_scheduler::close() noexcept {
    return impl_->close();
}

bool pool_lease_scheduler::closed() const noexcept {
    return impl_->closing_;
}

}  // namespace ruvia
