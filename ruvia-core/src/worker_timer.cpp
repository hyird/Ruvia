#include "ruvia/worker_timer.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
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
#include "worker_io_timer.h"

namespace ruvia {

// The dispatcher's timer heap: registering a deadline, cancelling one from any
// thread, re-arming the single asio timer, and firing everything due on the
// worker.
void worker_timer_cancellation::cancel() const noexcept {
    if (generation_ == 0) {
        return;
    }
    if (auto dispatcher = dispatcher_.lock()) {
        dispatcher->request_timer_cancellation(slot_, generation_, detail::worker_dispatcher::timer_cancel_delivery::notify_cancelled);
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
    auto dispatcher = std::exchange(dispatcher_, {}).lock();
    const auto slot = std::exchange(slot_, 0);
    const auto generation = std::exchange(generation_, 0);
    if (!dispatcher || generation == 0) {
        return;
    }
    {
        std::unique_lock<std::mutex> lock(dispatcher->mutex_, std::defer_lock);
        if (detail::current_worker_dispatcher() != dispatcher.get()) {
            lock.lock();
        }
        if (!dispatcher->has_occupied_timer(slot, generation)) {
            return;
        }
        if (!notify && detail::current_worker_dispatcher() != dispatcher.get()) {
            auto expected = generation;
            if (!dispatcher->timer_slots_[slot].active_generation_.compare_exchange_strong(expected, 0, std::memory_order_acq_rel, std::memory_order_acquire)) {
                return;
            }
        }
    }
    using delivery = detail::worker_dispatcher::timer_cancel_delivery;
    dispatcher->request_timer_cancellation(slot, generation, notify ? delivery::notify_cancelled : delivery::discard);
}

bool worker_timer_registration::registered() const noexcept {
    return pending();
}

worker_timer_cancellation worker_timer_registration::cancellation() const& {
    if (!pending()) {
        throw std::logic_error("worker timer registration is not active");
    }
    return worker_timer_cancellation(dispatcher_, slot_, generation_);
}

void worker_timer_registration::bind(detail::worker_dispatcher& dispatcher, std::size_t slot, std::uint64_t generation) noexcept {
    dispatcher_ = dispatcher.weak_from_this();
    slot_ = slot;
    generation_ = generation;
}

void worker_timer_registration::release() noexcept {
    dispatcher_.reset();
    slot_ = 0;
    generation_ = 0;
}

bool worker_timer_registration::pending() const noexcept {
    if (generation_ == 0) {
        return false;
    }
    auto dispatcher = dispatcher_.lock();
    if (!dispatcher) {
        return false;
    }
    std::unique_lock<std::mutex> lock(dispatcher->mutex_, std::defer_lock);
    if (detail::current_worker_dispatcher() != dispatcher.get()) {
        lock.lock();
    }
    return dispatcher->has_occupied_timer(slot_, generation_) && dispatcher->timer_slots_[slot_].active_generation_.load(std::memory_order_acquire) == generation_;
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
        throw std::logic_error(affinity_message != nullptr ? affinity_message : "wait must run on its bound worker");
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

bool wait_bounds::arm_deadline(void* owner, end_type end, bool retain_io) & {
    const auto deadline = deadline_.deadline();
    if (!deadline.has_value()) {
        return true;
    }
    auto completion = [owner, end](worker_timer_status outcome) noexcept {
        end(owner, outcome == worker_timer_status::expired ? wait_status::timed_out : wait_status::worker_stopping);
    };
    static_assert(move_only_function_fits_inline<decltype(completion)>);
    return retain_io ? detail::schedule_io_timer(timer_, *worker_, *deadline, std::move(completion)) : timer_.schedule(*worker_, *deadline, std::move(completion));
}

// Only a cold operation may move; a started one is referenced by its timer
// callback and must stay address-stable (wait_bounds enforces it).
sleep_operation::~sleep_operation() {
    if (suspended_) {
        std::terminate();
    }
}

sleep_operation::sleep_operation(sleep_operation&& other) noexcept :
    worker_(std::exchange(other.worker_, nullptr)),
    bounds_(std::move(other.bounds_)) {
    if (other.suspended_) {
        std::terminate();
    }
}

bool sleep_operation::await_ready() {
    if (worker_ == nullptr) {
        throw std::logic_error("sleep operation cannot be awaited");
    }
    bounds_.start(*worker_, "sleep must run on its bound worker");
    if (bounds_.stop_requested()) {
        result_ = sleep_status::cancelled;
        return true;
    }
    if (!bounds_.deadline_passed()) {
        return false;
    }
    // The immediate path must honor the same shutdown outcome as timer arming.
    if (detail::worker_dispatcher::of(*worker_)->timers_stopping()) {
        result_ = sleep_status::worker_stopping;
    }
    return true;
}

// A stopped timer queue resolves immediately with the outcome stop_timers()
// would have delivered to a pending sleep.
bool sleep_operation::await_suspend(std::coroutine_handle<> continuation) {
    continuation_ = continuation;
    if (!bounds_.arm_deadline<sleep_operation, &sleep_operation::on_end>(*this)) {
        continuation_ = {};
        result_ = sleep_status::worker_stopping;
        return false;
    }
    suspended_ = true;
    if (bounds_.token().stoppable()) {
        cancellation_ = bounds_.deadline_cancellation();
        auto cancel_timer = [this]() noexcept {
            cancellation_.cancel();
        };
        static_assert(move_only_function_fits_inline<decltype(cancel_timer)>);
        bounds_.token().register_callback(stop_registration_, std::move(cancel_timer));
    }
    return true;
}

void sleep_operation::on_end(wait_status status) noexcept {
    // Commit the outcome before posting; a later stop cannot change it.
    if (bounds_.stop_requested()) {
        result_ = sleep_status::cancelled;
    } else if (status == wait_status::timed_out) {
        result_ = sleep_status::elapsed;
    } else {
        result_ = sleep_status::worker_stopping;
    }
    worker_->defer_resume(std::exchange(continuation_, {}));
}

sleep_status sleep_operation::await_resume() noexcept {
    suspended_ = false;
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

bool worker_dispatcher::schedule_timer(worker_timer_registration& registration, std::chrono::steady_clock::time_point deadline_value, move_only_function<void(worker_timer_status) noexcept> completion, timer_kind kind) {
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
    if (registration.generation_ != 0 || !registration.dispatcher_.expired()) {
        if (registration.pending()) {
            throw std::logic_error("worker timer registration is already active");
        }
        registration.release();
    }
    const auto stopped = [this, kind] {
        return timers_stopping_.load(std::memory_order_acquire) || (regular_timers_stopping_ && kind == timer_kind::regular);
    };
    if (stopped()) {
        return false;
    }

    std::size_t slot_index = no_timer_slot;
    std::uint64_t generation = 0;
    {
        std::lock_guard lock(mutex_);
        slot_index = free_timer_slot_;
        if (slot_index == no_timer_slot) {
            slot_index = timer_slots_.size();
            timer_slots_.emplace_back();
        } else {
            free_timer_slot_ = timer_slots_[slot_index].next_free_;
        }
        auto& slot = timer_slots_[slot_index];
        generation = ++next_timer_sequence_;
        if (generation == 0) {
            generation = ++next_timer_sequence_;
        }
        slot.generation_ = generation;
        slot.kind_ = kind;
        slot.next_free_ = no_timer_slot;
        ++timer_slots_in_use_;
    }
    bool committed = false;
    struct slot_reservation_guard final {
        worker_dispatcher& dispatcher_;
        std::size_t slot_index_;
        bool& committed_;
        ~slot_reservation_guard() {
            if (!committed_) {
                static_cast<void>(dispatcher_.release_timer_slot(slot_index_));
            }
        }
    } reservation_guard{*this, slot_index, committed};
    // The target's move may stop timers reentrantly. Keep this reserved slot
    // unpublished until the move completes so stop_timers() cannot retire it
    // while its callback is still being constructed.
    timer_slots_[slot_index].completion_ = std::move(completion);
    if (stopped()) {
        return false;
    }
    const auto heap_index = timers_.size();
    timers_.push_back(timer_entry{
        .deadline_ = deadline_value,
        .sequence_ = next_timer_sequence_++,
        .slot_ = slot_index,
    });
    sift_timer_up(heap_index, timers_.back());
    committed = true;
    {
        std::lock_guard lock(mutex_);
        auto& slot = timer_slots_[slot_index];
        slot.occupied_ = true;
        slot.active_generation_.store(generation, std::memory_order_release);
    }
    registration.bind(*this, slot_index, generation);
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

void worker_dispatcher::request_timer_cancellation(std::size_t slot, std::uint64_t generation, timer_cancel_delivery delivery) noexcept {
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
                asio::post(io_context_, [self = shared_from_this(), slot, generation, delivery] {
                    self->complete_timer_cancellation(slot, generation, delivery);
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
    if (delivery == timer_cancel_delivery::discard) {
        complete_timer_cancellation(slot, generation, delivery);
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
        self->complete_timer_cancellation(slot, generation, timer_cancel_delivery::notify_cancelled);
    });
}

void worker_dispatcher::complete_timer_cancellation(std::size_t slot, std::uint64_t generation, timer_cancel_delivery delivery) {
    auto completion = take_timer(slot, generation);
    if (delivery == timer_cancel_delivery::notify_cancelled && completion) {
        completion(worker_timer_status::cancelled);
    }
}

void worker_dispatcher::place_timer_entry(std::size_t index, const timer_entry& entry) noexcept {
    timers_[index] = entry;
    timer_slots_[entry.slot_].heap_index_ = index;
}

void worker_dispatcher::sift_timer_up(std::size_t index, timer_entry entry_value) noexcept {
    while (index > 0) {
        const auto parent = (index - 1) / 2;
        if (!timer_entry_earlier(entry_value, timers_[parent])) {
            break;
        }
        place_timer_entry(index, timers_[parent]);
        index = parent;
    }
    place_timer_entry(index, entry_value);
}

void worker_dispatcher::sift_timer_down(std::size_t index, timer_entry entry_value) noexcept {
    const auto size = timers_.size();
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
        place_timer_entry(index, timers_[child]);
        index = child;
    }
    place_timer_entry(index, entry_value);
}

void worker_dispatcher::erase_timer_heap_entry(std::size_t slot_index) noexcept {
    const auto index = std::exchange(timer_slots_[slot_index].heap_index_, no_timer_slot);
    if (index == no_timer_slot) {
        return;
    }
    const auto last = timers_.size() - 1;
    if (index != last) {
        const auto moved = timers_.back();
        const bool move_up = index != 0 && timer_entry_earlier(moved, timers_[index]);
        timers_.pop_back();
        if (move_up) {
            sift_timer_up(index, moved);
        } else {
            sift_timer_down(index, moved);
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
    if (!timers_.empty() || dispatching_timers_) {
        return;
    }
    if (timers_.capacity() > capacity_) {
        std::vector<timer_entry>().swap(timers_);
    }
    if (timer_slots_.size() <= capacity_ || timer_slots_in_use_ != 0) {
        return;
    }
    std::lock_guard lock(mutex_);
    timer_slots_.resize(capacity_);
    free_timer_slot_ = no_timer_slot;
    for (std::size_t index = capacity_; index-- > 0;) {
        timer_slots_[index].next_free_ = free_timer_slot_;
        free_timer_slot_ = index;
    }
}

move_only_function<void(worker_timer_status) noexcept> worker_dispatcher::take_timer(std::size_t slot_index, std::uint64_t generation) noexcept {
    if (!has_occupied_timer(slot_index, generation)) {
        return {};
    }
    return release_timer_slot(slot_index);
}

void worker_dispatcher::stop_admission_timers() noexcept {
    if (!keep_io_timers_) {
        stop_timers();
        return;
    }
    regular_timers_stopping_ = true;
    for (std::size_t index = 0; index < timer_slots_.size(); ++index) {
        const auto& slot = timer_slots_[index];
        if (slot.occupied_ && slot.kind_ == timer_kind::regular) {
            auto completion = release_timer_slot(index);
            if (completion) {
                completion(worker_timer_status::cancelled);
            }
        }
    }
}

void worker_dispatcher::stop_timers(timer_cancel_delivery delivery) noexcept {
    const bool notify = delivery == timer_cancel_delivery::notify_cancelled;
    if (timers_stopping_.exchange(true, std::memory_order_acq_rel) && notify) {
        return;
    }
    ++timer_generation_;
    timer_armed_ = false;
    // Destruction cancels the native wait. The endpoint may outlive the
    // io_context, so retire the timer while its service is still alive.
    timer_.reset();

    // Invalidate every heap index before moving or invoking a completion:
    // either operation can cancel a different timer on this worker.
    for (const auto& entry : timers_) {
        timer_slots_[entry.slot_].heap_index_ = no_timer_slot;
    }
    // Admission is closed permanently. Free the heap but keep the stable slots
    // so outstanding registrations can still read their inactive generation.
    std::vector<timer_entry>().swap(timers_);
    for (std::size_t index = 0; index < timer_slots_.size(); ++index) {
        if (!timer_slots_[index].occupied_) {
            continue;
        }
        auto completion = release_timer_slot(index);
        if (notify && completion) {
            completion(worker_timer_status::cancelled);
        }
    }
    release_drained_timer_heap();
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
    dispatching_timers_ = true;
    // One pass fires only what was due when it began. A completion that
    // schedules a deadline already in the past (a periodic timer whose work
    // outlasts its interval) waits for the re-armed wait, so I/O, deferred work,
    // and stop controls run between rounds instead of starving behind them.
    timer_round_deadline_ = std::chrono::steady_clock::now();
    timer_round_sequence_limit_ = next_timer_sequence_;
    while (!timers_.empty() && timer_due_this_round(timers_.front())) {
        auto completion = release_timer_slot(timers_.front().slot_);
        if (completion) {
            completion(worker_timer_status::expired);
        }
    }
    dispatching_timers_ = false;
    try {
        arm_timer();
    } catch (...) {
        stop_timers();
        throw;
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

move_only_function<void(worker_timer_status) noexcept> worker_dispatcher::release_timer_slot(std::size_t slot_index) noexcept {
    // Unlink before moving the callback; its move can cancel a peer.
    erase_timer_heap_entry(slot_index);
    bool claimed = false;
    {
        std::lock_guard lock(mutex_);
        auto& slot = timer_slots_[slot_index];
        slot.occupied_ = false;
        // A callback move can rearm its registration, but cannot reuse this slot
        // until the slot returns to the free list after the move finishes.
        claimed = slot.active_generation_.exchange(0, std::memory_order_acq_rel) != 0;
    }
    auto completion = std::move(timer_slots_[slot_index].completion_);
    {
        std::lock_guard lock(mutex_);
        auto& slot = timer_slots_[slot_index];
        slot.cancel_requested_ = false;
        slot.next_free_ = free_timer_slot_;
        free_timer_slot_ = slot_index;
        --timer_slots_in_use_;
    }
    release_drained_timer_heap();
    if (!claimed) {
        completion = nullptr;
    }
    return completion;
}

}  // namespace ruvia::detail
