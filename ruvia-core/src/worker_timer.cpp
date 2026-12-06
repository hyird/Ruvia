#include "ruvia/worker_timer.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <asio/post.hpp>
#include <asio/steady_timer.hpp>

#include "ruvia/failure_report.h"
#include "ruvia/move_only_function.h"
#include "ruvia/stop_token.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_ref.h"
#include "worker_dispatcher.h"

namespace ruvia {

// The dispatcher's timer heap: registering a deadline, cancelling one from any
// thread, re-arming the single asio timer, and firing everything due on the
// worker.
void worker_timer_cancellation::cancel() const noexcept {
    if (dispatcher_ != nullptr && generation_ != 0) {
        dispatcher_->request_timer_cancellation(slot_, generation_, true);
    }
}

worker_timer_registration::~worker_timer_registration() {
    unregister(false);
}

void worker_timer_registration::cancel() noexcept {
    unregister(false);
}

void worker_timer_registration::cancel_and_notify() noexcept {
    unregister(true);
}

void worker_timer_registration::unregister(bool notify) noexcept {
    auto* dispatcher = std::exchange(dispatcher_, nullptr);
    const auto* slot_state = std::exchange(slot_state_, nullptr);
    const auto slot = std::exchange(slot_, 0);
    const auto generation = std::exchange(generation_, 0);
    if (dispatcher == nullptr || slot_state == nullptr || slot_state->active_generation_.load(std::memory_order_acquire) != generation) {
        return;
    }
    if (!notify && detail::current_worker_dispatcher() != dispatcher) {
        auto expected = generation;
        if (!const_cast<detail::timer_slot*>(slot_state)->active_generation_.compare_exchange_strong(expected, 0, std::memory_order_acq_rel, std::memory_order_acquire)) {
            return;
        }
    }
    dispatcher->request_timer_cancellation(slot, generation, notify);
}

bool worker_timer_registration::registered() const noexcept {
    return dispatcher_ != nullptr;
}

worker_timer_cancellation worker_timer_registration::cancellation() const& {
    if (!pending()) {
        throw std::logic_error("worker timer registration is not active");
    }
    return worker_timer_cancellation(*dispatcher_, slot_, generation_);
}

void worker_timer_registration::bind(detail::worker_dispatcher& dispatcher, std::size_t slot, std::uint64_t generation, const detail::timer_slot& slot_state) noexcept {
    dispatcher_ = &dispatcher;
    slot_state_ = &slot_state;
    slot_ = slot;
    generation_ = generation;
}

void worker_timer_registration::release() noexcept {
    dispatcher_ = nullptr;
    slot_state_ = nullptr;
    slot_ = 0;
    generation_ = 0;
}

bool worker_timer_registration::pending() const noexcept {
    // Pairs with the release store that deactivates the slot on its own worker
    // before expiry or cancellation delivers a completion.
    return slot_state_ != nullptr && generation_ != 0 && slot_state_->active_generation_.load(std::memory_order_acquire) == generation_;
}

wait_bounds::wait_bounds(wait_bounds&& other) noexcept :
    timeout_(other.timeout_),
    token_(std::move(other.token_)) {
    if (other.worker_ != nullptr) {
        std::terminate();
    }
}

void wait_bounds::start(const worker_ref& worker, const char* affinity_message) & {
    if (worker_ != nullptr) {
        throw std::logic_error("wait cannot be awaited twice");
    }
    if (!worker.is_current()) {
        throw std::logic_error(affinity_message);
    }
    worker_ = &worker;
    deadline_ = operation_deadline(timeout_);
}

std::optional<wait_status> wait_bounds::ended() const noexcept {
    if (stop_requested()) {
        return wait_status::cancelled;
    }
    if (deadline_passed()) {
        return wait_status::timed_out;
    }
    return std::nullopt;
}

bool wait_bounds::arm_deadline(void* owner, end_type end, bool watch_worker) & {
    const auto deadline = deadline_.deadline();
    if (!deadline.has_value() && !watch_worker) {
        return true;
    }
    auto completion = [owner, end](worker_timer_status outcome) noexcept {
        end(owner, outcome == worker_timer_status::expired ? wait_status::timed_out : wait_status::worker_stopping);
    };
    static_assert(detail::move_only_function_fits_inline<decltype(completion)>);
    return timer_.schedule(*worker_, deadline.value_or((std::chrono::steady_clock::time_point::max)()), std::move(completion));
}

// Only a cold operation may move; a started one is referenced by its timer
// callback and must stay address-stable (wait_bounds enforces it).
sleep_operation::sleep_operation(sleep_operation&& other) noexcept :
    worker_(std::exchange(other.worker_, nullptr)),
    bounds_(std::move(other.bounds_)) {}

bool sleep_operation::await_ready() {
    if (worker_ == nullptr) {
        throw std::logic_error("sleep operation cannot be awaited");
    }
    bounds_.start(*worker_, "sleep must run on its bound worker");
    if (bounds_.stop_requested()) {
        result_ = sleep_status::stop_requested;
        return true;
    }
    if (!bounds_.deadline_passed()) {
        return false;
    }
    // The immediate path must honor the same shutdown outcome as timer arming.
    if (detail::worker_dispatcher::of(*worker_)->timers_stopping()) {
        result_ = sleep_status::stop_requested;
    }
    return true;
}

// A stopped timer queue resolves immediately with the outcome stop_timers()
// would have delivered to a pending sleep.
bool sleep_operation::await_suspend(std::coroutine_handle<> continuation) {
    continuation_ = continuation;
    if (!bounds_.arm_deadline<sleep_operation, &sleep_operation::on_end>(*this)) {
        result_ = sleep_status::stop_requested;
        return false;
    }
    if (bounds_.token().stoppable()) {
        bounds_.token().register_callback(stop_registration_, [cancellation = bounds_.deadline_cancellation()] {
            cancellation.cancel();
        });
    }
    return true;
}

void sleep_operation::on_end(wait_status status) noexcept {
    // Commit the outcome before posting; a later stop cannot change it.
    result_ = status == wait_status::timed_out && !bounds_.stop_requested() ? sleep_status::elapsed : sleep_status::stop_requested;
    worker_->defer_resume(std::exchange(continuation_, {}));
}

sleep_status sleep_operation::await_resume() const noexcept {
    return result_;
}

// A non-positive duration is a target that has already passed.
sleep_operation sleep_for(const worker_ref& worker_value, timeout_duration duration, stop_token stop_token_value) noexcept {
    auto target = operation_timeout::try_from_value(duration).value_or(operation_timeout((std::chrono::steady_clock::time_point::min)()));
    return sleep_operation(worker_value, target, std::move(stop_token_value));
}

sleep_operation sleep_until(const worker_ref& worker_value, std::chrono::steady_clock::time_point deadline, stop_token stop_token_value) noexcept {
    return sleep_operation(worker_value, operation_timeout(deadline), std::move(stop_token_value));
}
}  // namespace ruvia

namespace ruvia::detail {

bool worker_dispatcher::schedule_timer(worker_timer_registration& registration, std::chrono::steady_clock::time_point deadline_value, move_only_function<void(worker_timer_status)> completion) {
    if (!is_current()) {
        throw std::logic_error("worker timers must be scheduled on their worker");
    }
    if (registration.scheduling_) {
        throw std::logic_error("worker timer registration is already active");
    }
    registration.scheduling_ = true;
    struct scheduling_guard final {
        explicit scheduling_guard(bool& scheduling) noexcept :
            scheduling_(scheduling) {}
        scheduling_guard(const scheduling_guard&) = delete;
        scheduling_guard& operator=(const scheduling_guard&) = delete;
        ~scheduling_guard() {
            scheduling_ = false;
        }
        bool& scheduling_;
    } guard{registration.scheduling_};
    if (registration.dispatcher_ != nullptr) {
        // The previous binding may belong to another worker; its slot state is
        // the only part of that worker read here.
        if (registration.pending()) {
            throw std::logic_error("worker timer registration is already active");
        }
        registration.release();
    }
    // Detachment also stops the timer queue, so one check covers both.
    if (timers_stopping_.load(std::memory_order_acquire)) {
        return false;
    }

    std::size_t slot_index = free_timer_slot_;
    if (slot_index == no_timer_slot) {
        slot_index = timer_slots_.size();
        timer_slots_.emplace_back();
    } else {
        free_timer_slot_ = timer_slots_[slot_index].next_free_;
    }
    auto& slot = timer_slots_[slot_index];
    if (++slot.generation_ == 0) {
        ++slot.generation_;
    }
    slot.next_free_ = no_timer_slot;
    slot.cancel_requested_ = false;
    // The target's move may stop timers reentrantly. Keep this reserved slot
    // unpublished until the move completes so stop_timers() cannot retire it
    // while its callback is still being constructed.
    slot.completion_ = std::move(completion);
    if (timers_stopping_.load(std::memory_order_acquire)) {
        static_cast<void>(release_timer_slot(slot_index));
        return false;
    }
    slot.occupied_ = true;
    slot.active_generation_.store(slot.generation_, std::memory_order_release);
    const auto heap_index = timers_.size();
    try {
        timers_.push_back(timer_entry{
            .deadline_ = deadline_value,
            .sequence_ = next_timer_sequence_++,
            .slot_ = slot_index,
        });
    } catch (...) {
        // Roll the slot back; the moved-in completion is destroyed uninvoked.
        static_cast<void>(release_timer_slot(slot_index));
        throw;
    }
    slot.heap_index_ = heap_index;
    sift_timer_up(heap_index);
    const auto generation = slot.generation_;
    registration.bind(*this, slot_index, generation, slot);
    // The armed wait already covers every deadline at or after it.
    if (!dispatching_timers_ && (!timer_armed_ || deadline_value < armed_deadline_)) {
        try {
            arm_timer();
        } catch (...) {
            // Arming cancelled the previous wait before failing. Withdraw the
            // new entry so the caller sees a clean failure, then re-arm for the
            // entries that were pending before this call.
            registration.release();
            static_cast<void>(take_timer(slot_index, generation));
            try {
                arm_timer();
            } catch (...) {
                fail_timers("worker timer arm", std::current_exception());
            }
            throw;
        }
    }
    return true;
}

void worker_dispatcher::request_timer_cancellation(std::size_t slot, std::uint64_t generation, bool notify) noexcept {
    if (current_worker_dispatcher() != this) {
        bool post_remote = false;
        {
            std::lock_guard lock(mutex_);
            if (!context_attached_) {
                return;
            }
            if (!io_context_.get_executor().running_in_this_thread()) {
                // The native context runner can still retire a peer from a
                // shutdown callback, just like run_context()'s worker thread.
                if (timers_stopping_.load(std::memory_order_acquire)) {
                    return;
                }
                ++defer_count_;
                post_remote = true;
            }
        }
        if (post_remote) {
            try {
                // A stopped io_context can be restarted; queue the cancellation
                // so a destroyed registration cannot leave a live slot that
                // expires after that restart. The handler already runs fresh on
                // the worker, exactly like fire_timers(), so it delivers the
                // completion inline instead of posting a second hop.
                asio::post(io_context_, [self = shared_from_this(), slot, generation, notify] {
                    auto completion = self->take_timer(slot, generation);
                    if (notify && completion) {
                        completion(worker_timer_status::cancelled);
                    }
                });
            } catch (...) {
                report_unhandled_failure("worker_timer_cancellation", std::current_exception());
                finish_defer();
                std::terminate();
            }
            finish_defer();
            return;
        }
    }
    if (!notify) {
        static_cast<void>(take_timer(slot, generation));
        return;
    }
    if (!has_occupied_timer(slot, generation)) {
        return;
    }
    auto& slot_state = timer_slots_[slot];
    if (slot_state.cancel_requested_) {
        return;
    }
    slot_state.cancel_requested_ = true;
    erase_timer_heap_entry(slot);
    // The caller is running synchronously on the worker; delivering its own
    // completion here would re-enter it, so the completion is posted. Deferring
    // slot extraction lets a subsequent registration.cancel() or destruction on
    // this worker withdraw the callback before the posted turn runs.
    defer_or_terminate([self = shared_from_this(), slot, generation] {
        auto completion = self->take_timer(slot, generation);
        if (completion) {
            completion(worker_timer_status::cancelled);
        }
    });
}

void worker_dispatcher::sift_timer_up(std::size_t index) noexcept {
    const auto entry_value = timers_[index];
    while (index > 0) {
        const auto parent = (index - 1) / 2;
        if (!timer_entry_earlier(entry_value, timers_[parent])) {
            break;
        }
        timers_[index] = timers_[parent];
        timer_slots_[timers_[index].slot_].heap_index_ = index;
        index = parent;
    }
    timers_[index] = entry_value;
    timer_slots_[entry_value.slot_].heap_index_ = index;
}

void worker_dispatcher::sift_timer_down(std::size_t index) noexcept {
    const auto size = timers_.size();
    const auto entry_value = timers_[index];
    for (;;) {
        const auto left = index * 2 + 1;
        if (left >= size) {
            break;
        }
        const auto right = left + 1;
        const auto child = right < size && timer_entry_earlier(timers_[right], timers_[left]) ? right : left;
        if (!timer_entry_earlier(timers_[child], entry_value)) {
            break;
        }
        timers_[index] = timers_[child];
        timer_slots_[timers_[index].slot_].heap_index_ = index;
        index = child;
    }
    timers_[index] = entry_value;
    timer_slots_[entry_value.slot_].heap_index_ = index;
}

void worker_dispatcher::erase_timer_heap_entry(std::size_t slot_index) noexcept {
    const auto index = std::exchange(timer_slots_[slot_index].heap_index_, no_timer_slot);
    if (index == no_timer_slot) {
        return;
    }
    const auto last = timers_.size() - 1;
    if (index != last) {
        const auto replaced = timers_[index];
        const auto moved = timers_[last];
        timers_.pop_back();
        timers_[index] = moved;
        timer_slots_[moved.slot_].heap_index_ = index;
        if (timer_entry_earlier(moved, replaced)) {
            sift_timer_up(index);
        } else {
            sift_timer_down(index);
        }
    } else {
        timers_.pop_back();
    }
    if (timers_.empty() && !dispatching_timers_) {
        release_drained_timer_heap();
        if (timer_armed_ && timer_) {
            ++timer_generation_;
            timer_armed_ = false;
            timer_->cancel();
        }
    }
}

void worker_dispatcher::release_drained_timer_heap() noexcept {
    // Slots stay: registrations keep their addresses and (slot, generation)
    // pairs across threads, so only the heap, which nothing references, shrinks.
    // The heap regrows geometrically on the next burst.
    if (timers_.empty() && timers_.capacity() > capacity_) {
        std::vector<timer_entry>().swap(timers_);
    }
}

move_only_function<void(worker_timer_status)> worker_dispatcher::take_timer(std::size_t slot_index, std::uint64_t generation) noexcept {
    if (!has_occupied_timer(slot_index, generation)) {
        return {};
    }
    const bool active = timer_slots_[slot_index].active_generation_.load(std::memory_order_acquire) == generation;
    // Remove the heap entry before moving the completion: its target
    // may cancel another timer reentrantly.
    timer_slots_[slot_index].cancel_requested_ = true;
    erase_timer_heap_entry(slot_index);
    auto completion = release_timer_slot(slot_index);
    return active ? std::move(completion) : move_only_function<void(worker_timer_status)>{};
}

void worker_dispatcher::stop_timers() noexcept {
    if (timers_stopping_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    ++timer_generation_;
    timer_armed_ = false;
    if (timer_) {
        timer_->cancel();
        // The timer object is bound to the worker io_context service.  A
        // worker_ref may keep the dispatcher endpoint alive after shutdown,
        // so stopping timers must release the Asio object while the context is
        // still known to be alive rather than leaving that work to the
        // dispatcher's eventual destructor.
        timer_.reset();
    }

    // Invalidate every heap index before moving or invoking a completion:
    // either operation can cancel a different timer on this worker.
    for (const auto& entry : timers_) {
        timer_slots_[entry.slot_].heap_index_ = no_timer_slot;
    }
    timers_.clear();
    release_drained_timer_heap();
    for (std::size_t index = 0; index < timer_slots_.size(); ++index) {
        if (!timer_slots_[index].occupied_) {
            continue;
        }
        const bool active = timer_slots_[index].active_generation_.load(std::memory_order_acquire) != 0;
        auto completion = release_timer_slot(index);
        try {
            if (active && completion) {
                completion(worker_timer_status::cancelled);
            }
        } catch (...) {
            std::terminate();
        }
    }
}

void worker_dispatcher::arm_timer() {
    ++timer_generation_;
    const auto generation = timer_generation_;
    if (!timer_) {
        return;
    }
    if (timers_stopping_.load(std::memory_order_acquire) || timers_.empty()) {
        if (timer_armed_) {
            timer_armed_ = false;
            timer_->cancel();
        }
        release_drained_timer_heap();
        return;
    }
    timer_armed_ = false;
    armed_deadline_ = timers_.front().deadline_;
    timer_->expires_at(armed_deadline_);
    timer_->async_wait([self = shared_from_this(), generation](const std::error_code& error) {
        if (error || generation != self->timer_generation_) {
            return;
        }
        self->timer_armed_ = false;
        self->fire_timers();
    });
    // Initiation may allocate and throw; only a successful wait is armed.
    timer_armed_ = true;
}

void worker_dispatcher::fire_timers() {
    std::exception_ptr failure;
    dispatching_timers_ = true;
    // One pass fires only what was due when it began. A completion that
    // schedules a deadline already in the past (a periodic timer whose work
    // outlasts its interval) waits for the re-armed wait, so I/O, deferred work,
    // and stop controls run between rounds instead of starving behind them.
    timer_round_deadline_ = std::chrono::steady_clock::now();
    timer_round_sequence_limit_ = next_timer_sequence_;
    try {
        while (!timers_.empty() && timer_due_this_round(timers_.front())) {
            const auto slot_index = timers_.front().slot_;
            erase_timer_heap_entry(slot_index);
            const bool active = timer_slots_[slot_index].active_generation_.load(std::memory_order_acquire) != 0;
            auto completion = release_timer_slot(slot_index);
            if (active && completion) {
                completion(worker_timer_status::expired);
            }
        }
    } catch (...) {
        failure = std::current_exception();
    }
    // Restore the queue before propagating a user callback failure. An external
    // io_context owner may catch it and continue running the remaining timers.
    dispatching_timers_ = false;
    if (failure && next_timer_sequence_ != timer_round_sequence_limit_) {
        // A callback exception can leave both the old and new due entries
        // in the heap. Restore deadline order now that the round ended.
        for (auto parent = timers_.size() / 2; parent != 0;) {
            sift_timer_down(--parent);
        }
    }
    try {
        arm_timer();
    } catch (...) {
        if (failure) {
            fail_timers("worker timer re-arm", std::current_exception());
        } else {
            stop_timers();
            throw;
        }
    }
    if (failure) {
        std::rethrow_exception(failure);
    }
}

// Without an armed wait nothing pending could ever fire. Stopping the queue
// delivers every pending completion as cancelled instead of stalling silently.
void worker_dispatcher::fail_timers(std::string_view context_value, std::exception_ptr failure) noexcept {
    report_unhandled_failure(context_value, std::move(failure));
    stop_timers();
}

bool worker_dispatcher::has_occupied_timer(std::size_t slot, std::uint64_t generation) const noexcept {
    return generation != 0 && slot < timer_slots_.size() && timer_slots_[slot].occupied_ && timer_slots_[slot].generation_ == generation;
}

move_only_function<void(worker_timer_status)> worker_dispatcher::release_timer_slot(std::size_t slot_index) noexcept {
    auto& slot = timer_slots_[slot_index];
    slot.occupied_ = false;
    slot.cancel_requested_ = false;
    slot.heap_index_ = no_timer_slot;
    // A callback move can rearm its registration, but cannot reuse this slot
    // until the move has finished.
    slot.active_generation_.store(0, std::memory_order_release);
    auto completion = std::move(slot.completion_);
    slot.next_free_ = free_timer_slot_;
    free_timer_slot_ = slot_index;
    return completion;
}

}  // namespace ruvia::detail
