#include "cancellation/worker_stop_chain.h"

#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>

#include <asio/executor_work_guard.hpp>

#include "ruvia/move_only_function.h"
#include "task/join_dependency.h"
#include "worker/worker_dispatcher.h"

namespace ruvia::detail {

worker_stop_chain::worker_stop_chain(worker_dispatcher& dispatcher) :
    dispatcher_(dispatcher),
    work_(asio::make_work_guard(dispatcher.io_context())) {}

void worker_stop_chain::configure(hooks_type hooks) noexcept {
    hooks_ = std::move(hooks);
}

void worker_stop_chain::request_stop(std::weak_ptr<const void> owner) noexcept {
    {
        const std::lock_guard lock(mutex_);
        if (stop_requested_ || work_released_) {
            return;
        }
        stop_requested_ = true;
    }
    dispatcher_.close();
    try {
        // close() can lose the race to a dispatcher failure that is still
        // notifying listeners. Keep the work guard until all of them have
        // published their cleanup.
        dispatcher_.when_shutdown_notifications_complete([this, owner = std::move(owner)] {
            const auto pinned = owner.lock();
            if (!pinned) {
                return;
            }
            {
                const std::lock_guard lock(mutex_);
                if (work_released_) {
                    return;
                }
                ++control_posts_;
            }
            post_stop_control();
        });
    } catch (...) {
        std::terminate();
    }
}

void worker_stop_chain::finalize(std::weak_ptr<const void> owner) noexcept {
    request_stop(std::move(owner));
    {
        const std::lock_guard lock(mutex_);
        if (finalization_requested_) {
            return;
        }
        finalization_requested_ = true;
        // A stop control that has not yet run consumes this request itself.
        if (!stop_control_ran_ || work_released_) {
            return;
        }
        ++control_posts_;
    }
    post_stop_control();
}

bool worker_stop_chain::post_control(move_only_function<void()>&& control) noexcept {
    {
        const std::lock_guard lock(mutex_);
        if (work_released_) {
            return false;
        }
        ++control_posts_;
    }
    // The first internal move may itself request stop. Keep the guard
    // charged until the control has reached the context.
    if (!control) {
        std::terminate();
    }
    post_counted_control(std::move(control));
    return true;
}

void worker_stop_chain::post_counted_control(move_only_function<void()>&& control) noexcept {
    // Both guard releases wait for the count, so the context keeps running
    // until the control is queued.
    const join_dependency reservation(dispatcher_);
    dispatcher_.defer_or_terminate(std::move(control));
    // Notified under the mutex: a released guard lets finalize_ destroy the
    // chain as soon as the waiter reacquires it.
    const std::lock_guard lock(mutex_);
    if (--control_posts_ == 0 && work_released_) {
        control_posts_drained_.notify_all();
    }
}

void worker_stop_chain::abandon() noexcept {
    std::optional<work_guard_type> work;
    {
        std::unique_lock lock(mutex_);
        stop_requested_ = true;
        if (!work_released_) {
            release_work_locked(lock, work);
        }
    }
    dispatcher_.timers().stop();
}

void worker_stop_chain::release_work_locked(std::unique_lock<std::mutex>& lock, std::optional<work_guard_type>& work) noexcept {
    work_released_ = true;
    control_posts_drained_.wait(lock, [this] {
        return control_posts_ == 0;
    });
    work.emplace(std::move(work_));
}

void worker_stop_chain::post_stop_control() noexcept {
    post_counted_control([this] {
        apply_stop();
    });
}

void worker_stop_chain::apply_stop() noexcept {
    if (!stop_applied_) {
        stop_applied_ = true;
        if (auto hook = std::move(hooks_.stop_admission_)) {
            hook();
        } else {
            const std::lock_guard lock(mutex_);
            finalization_requested_ = true;
        }
        dispatcher_.timers().stop_admission();
    }
    // Declared before the hook so the work guard is released after it.
    std::optional<work_guard_type> work;
    move_only_function<void() noexcept> finalize_hook;
    {
        std::unique_lock lock(mutex_);
        stop_control_ran_ = true;
        if (!finalization_requested_ || work_released_) {
            return;
        }
        release_work_locked(lock, work);
    }
    dispatcher_.timers().stop();
    // Only this finalizer owns the hook after work_released_ is published.
    // Its target's move/destructor may reenter finalize(), so move it unlocked.
    finalize_hook = std::move(hooks_.finalize_);
    if (finalize_hook) {
        finalize_hook();
    }
}

}  // namespace ruvia::detail
