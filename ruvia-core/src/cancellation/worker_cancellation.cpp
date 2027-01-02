#include "ruvia/worker_cancellation.h"

#include <cstddef>
#include <exception>
#include <mutex>
#include <stdexcept>

#include "ruvia/move_only_function.h"
#include "worker/worker_dispatcher.h"

namespace ruvia {

worker_cancellation_registration::worker_cancellation_registration(const worker_ref& worker, const stop_token& stop, function_ref<void() noexcept> cancel) {
    arm(worker, stop, cancel);
}

worker_cancellation_registration::~worker_cancellation_registration() {
    reset();
}

void worker_cancellation_registration::arm(const worker_ref& worker, const stop_token& stop, function_ref<void() noexcept> cancel) & {
    if (cancel_) {
        throw std::logic_error("worker cancellation registration is already armed");
    }
    if (!detail::worker_ref_access::can_resume_here(worker)) {
        throw std::logic_error("worker cancellation must be armed on its attached worker");
    }
    if (!cancel) {
        throw std::invalid_argument("worker cancellation requires a callback");
    }
    cancel_ = cancel;
    if (!stop.stoppable()) {
        return;
    }
    worker_ = worker;
    auto notify = [this]() noexcept {
        auto& dispatcher = *detail::worker_dispatcher::of(worker_);
        if (dispatcher.is_current()) {
            // The terminal shutdown hook retains affinity after detachment,
            // but delivery has ended just as it has for foreign producers.
            if (!dispatcher.attached()) {
                return;
            }
            // The callback may reset, rearm or destroy this registration.
            const auto callback = cancel_;
            callback();
        } else {
            dispatcher.enqueue_cancellation(*this);
        }
    };
    static_assert(move_only_function_fits_inline<decltype(notify)>);
    stop.register_callback(registration_, notify);
}

void worker_cancellation_registration::reset() noexcept {
    detail::stop_state_ref retired;
    if (auto* const dispatcher = detail::worker_dispatcher::of(worker_)) {
        if (dispatcher->attached() && !dispatcher->is_current()) {
            std::terminate();
        }
        // Join the only foreign writer of our membership. Other producers
        // can still change our neighbours, so unlink under the queue lock.
        retired = registration_.unlink_and_join(stop_registration::retirement::reuse);
        if (link_.linked()) {
            dispatcher->withdraw_cancellation(*this);
        }
    }
    cancel_ = nullptr;
    worker_ = {};
}

namespace detail {

void worker_dispatcher::enqueue_cancellation(worker_cancellation_registration& registration) noexcept {
    std::unique_lock lock(mutex_);
    if (!attached_locked()) {
        return;
    }
    cancellations_.pending_.push_back(registration);
    if (!cancellations_.scheduled_) {
        cancellations_.scheduled_ = true;
        publish_completion_locked(cancellations_, lock);
    }
}

void worker_dispatcher::withdraw_cancellation(worker_cancellation_registration& registration) noexcept {
    const std::lock_guard lock(mutex_);
    (void)cancellations_.pending_.remove(registration);
}

void worker_dispatcher::drain_cancellations(worker_completion_node* node) noexcept {
    auto& drain = *static_cast<cancellation_drain*>(node);
    auto& owner = drain.owner_;
    std::unique_lock lock(owner.mutex_);
    for (std::size_t count = 0; !drain.pending_.empty(); ++count) {
        if (count == completion_lane::max_batch || owner.local_defer_posted_) {
            // The current completion batch still owns the wakeup; its normal
            // return path will schedule another turn for this marker.
            (void)owner.completions_.enqueue_node_locked(drain);
            return;
        }
        auto* registration = drain.pending_.try_pop_front();
        lock.unlock();
        // Claim only one at a time. This callback may destroy any of its peers.
        const auto callback = registration->cancel_;
        callback();
        lock.lock();
    }
    drain.scheduled_ = false;
}

}  // namespace detail
}  // namespace ruvia
