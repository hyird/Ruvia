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
#include <optional>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <asio/bind_allocator.hpp>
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
        dispatcher->request_timer_cancellation(slot_, generation_, detail::timer_cancel_delivery::notify_cancelled);
    }
}

// An inline completion can destroy its registration while moving into a
// reserved slot. Whichever lifetime ends first unlinks the other.
struct worker_timer_registration::scheduling_guard final {
    explicit scheduling_guard(worker_timer_registration& registration) noexcept :
        registration_(&registration) {
        registration.scheduling_ = this;
    }

    scheduling_guard(const scheduling_guard&) = delete;
    scheduling_guard& operator=(const scheduling_guard&) = delete;

    ~scheduling_guard() {
        if (registration_) {
            registration_->scheduling_ = nullptr;
        }
    }

    worker_timer_registration* registration_;
};

worker_timer_registration::~worker_timer_registration() {
    if (scheduling_) {
        scheduling_->registration_ = nullptr;
    }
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
    if (dispatcher && generation != 0) {
        using delivery = detail::timer_cancel_delivery;
        dispatcher->request_timer_cancellation(slot, generation, notify ? delivery::notify_cancelled : delivery::discard);
    }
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
    if (detail::current_worker_dispatcher() == dispatcher.get()) {
        return dispatcher->has_occupied_timer(slot_, generation_);
    }
    const std::lock_guard lock(dispatcher->mutex_);
    return dispatcher->has_occupied_timer(slot_, generation_);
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

bool worker_dispatcher::schedule_timer(worker_timer_registration& registration, std::chrono::steady_clock::time_point deadline_value, move_only_function<void(worker_timer_status) noexcept>&& completion, timer_kind kind) {
    if (!is_current()) {
        throw std::logic_error("worker timers must be scheduled on their worker");
    }
    if (registration.scheduling_) {
        throw std::logic_error("worker timer registration is already active");
    }
    worker_timer_registration::scheduling_guard guard(registration);
    if (registration.generation_ != 0 || !registration.dispatcher_.expired()) {
        if (registration.pending()) {
            throw std::logic_error("worker timer registration is already active");
        }
        registration.release();
    }
    const auto stopped = [this, kind] {
        return timers_stopping_.load(std::memory_order_acquire) ||
            (regular_timers_stopping_ && (kind == timer_kind::regular || !has_retained_io()));
    };
    if (stopped()) {
        return false;
    }

    auto slot_index = free_timer_slot_;
    if (slot_index == no_timer_slot) {
        // With no recycled holes, occupied slots (including reservations)
        // form a prefix followed by any unused storage retained after a burst.
        slot_index = timer_slots_in_use_;
        if (slot_index == timer_slots_.size()) {
            const std::scoped_lock lock(mutex_);
            timer_slots_.emplace_back();
        }
    } else {
        free_timer_slot_ = timer_slots_[slot_index].next_free_;
    }
    auto& slot = timer_slots_[slot_index];
    slot.kind_ = kind;
    ++timer_slots_in_use_;
    bool committed = false;
    struct slot_reservation_guard final {
        worker_dispatcher& dispatcher_;
        std::size_t slot_index_;
        bool& committed_;
        ~slot_reservation_guard() {
            if (!committed_) {
                dispatcher_.release_timer_slot(slot_index_, std::nullopt);
            }
        }
    } reservation_guard{*this, slot_index, committed};
    // The target's move may stop timers reentrantly. Keep this reserved slot
    // unpublished until the move completes so stop_timers() cannot retire it
    // while its callback is still being constructed.
    slot.completion_ = std::move(completion);
    if (!guard.registration_ || stopped()) {
        return false;
    }
    // Assign in publication order: moving the callback can schedule a peer.
    const auto generation = next_timer_sequence_++;
    if (next_timer_sequence_ == 0) {
        ++next_timer_sequence_;
    }
    const auto heap_index = timers_.size();
    timers_.push_back(timer_entry{
        .deadline_ = deadline_value,
        .sequence_ = generation,
        .slot_ = slot_index,
    });
    sift_timer_up(heap_index, timers_.back());
    committed = true;
    {
        const std::scoped_lock lock(mutex_);
        slot.generation_ = generation;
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
            release_timer_slot(slot_index, std::nullopt);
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
            if (!context_attached_ || !has_occupied_timer(slot, generation)) {
                return;
            }
            if (!io_context_.get_executor().running_in_this_thread()) {
                auto& request = timer_slots_[slot].remote_cancel_;
                // One wakeup per generation. Quiet owner teardown also
                // withdraws a token notification already in the queue.
                if (request) {
                    if (delivery == timer_cancel_delivery::discard) {
                        request = delivery;
                    }
                    return;
                }
                request = delivery;
                if (timers_stopping_.load(std::memory_order_acquire)) {
                    return;
                }
                ++defer_count_;
                post_remote = true;
            }
        }
        if (post_remote) {
            try {
                // A stopped context can restart. The original slot may have
                // been retired or rebound by the time the wakeup runs.
                asio::post(io_context_, [self = shared_from_this(), slot, generation] {
                    self->complete_timer_cancellation(slot, generation);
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
    if (!has_occupied_timer(slot, generation)) {
        return;
    }
    if (delivery == timer_cancel_delivery::discard) {
        release_timer_slot(slot, std::nullopt);
        return;
    }
    if (timer_slots_[slot].heap_index_ == no_timer_slot) {
        return;
    }
    erase_timer_heap_entry(slot);
    // The caller is running synchronously on the worker; delivering its own
    // completion here would re-enter it, so the completion is posted. Deferring
    // slot extraction lets a subsequent registration.cancel() or destruction on
    // this worker withdraw the callback before the posted turn runs.
    defer_or_terminate([self = shared_from_this(), slot, generation] {
        self->complete_timer_cancellation(slot, generation);
    });
}

void worker_dispatcher::complete_timer_cancellation(std::size_t slot, std::uint64_t generation) noexcept {
    if (has_occupied_timer(slot, generation)) {
        release_timer_slot(slot, worker_timer_status::cancelled);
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
    const std::size_t baseline_capacity = (std::min)(capacity_, initial_timer_capacity_cap);
    if (timers_.capacity() > baseline_capacity) {
        try {
            std::vector<timer_entry> baseline;
            baseline.reserve(baseline_capacity);
            timers_.swap(baseline);
        } catch (...) {
            std::vector<timer_entry>().swap(timers_);
        }
    }
    if (timer_slots_.size() <= baseline_capacity || timer_slots_in_use_ != 0) {
        return;
    }
    {
        const std::scoped_lock lock(mutex_);
        timer_slots_.resize(baseline_capacity);
        try {
            timer_slots_.shrink_to_fit();
        } catch (...) {
        }
    }
    // The entire retained deque is now unused; no holes need linking.
    free_timer_slot_ = no_timer_slot;
}

void worker_dispatcher::stop_admission_timers() noexcept {
    if (!has_retained_io()) {
        stop_timers();
        return;
    }
    regular_timers_stopping_ = true;
    for (std::size_t index = 0; index < timer_slots_.size(); ++index) {
        const auto& slot = timer_slots_[index];
        if (slot.generation_ != 0 && slot.kind_ == timer_kind::regular) {
            release_timer_slot(index, worker_timer_status::cancelled);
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
    std::vector<timer_entry>().swap(timers_);
    const std::optional<worker_timer_status> outcome = notify ? std::optional{worker_timer_status::cancelled} : std::nullopt;
    for (std::size_t index = 0; index < timer_slots_.size(); ++index) {
        if (timer_slots_[index].generation_ != 0) {
            release_timer_slot(index, outcome);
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
    timer_->async_wait(asio::bind_allocator(
        single_slot_allocator<std::byte>(timer_wait_slot_),
        [self = shared_from_this(), generation](const std::error_code& error) {
        if (error || generation != self->timer_generation_) {
            return;
        }
        self->timer_armed_ = false;
        self->fire_timers();
    }));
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
        release_timer_slot(timers_.front().slot_, worker_timer_status::expired);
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
    return generation != 0 && slot < timer_slots_.size() && timer_slots_[slot].generation_ == generation;
}

void worker_dispatcher::release_timer_slot(std::size_t slot_index, std::optional<worker_timer_status> outcome) noexcept {
    erase_timer_heap_entry(slot_index);
    auto& slot = timer_slots_[slot_index];
    std::optional<timer_cancel_delivery> request;
    {
        const std::scoped_lock lock(mutex_);
        slot.generation_ = 0;
        request = std::exchange(slot.remote_cancel_, std::nullopt);
    }
    // A callback move can rearm its registration, but cannot reuse this slot
    // until the slot returns to the free list after the move finishes.
    auto completion = std::move(slot.completion_);
    slot.next_free_ = free_timer_slot_;
    free_timer_slot_ = slot_index;
    --timer_slots_in_use_;
    release_drained_timer_heap();
    // Either side can withdraw delivery. Otherwise a remote stop beats expiry.
    if (outcome && request != timer_cancel_delivery::discard) {
        completion(request ? worker_timer_status::cancelled : *outcome);
    }
}

}  // namespace ruvia::detail

namespace ruvia {

namespace {

// Moving an inline callback can rebind worker or reschedule timer. Forward
// the entry point's owned callback untouched until the slot is reserved.
bool schedule_worker_timer(worker_timer_registration& timer, const worker_ref& worker, std::chrono::steady_clock::time_point deadline, move_only_function<void(worker_timer_status) noexcept>&& completion, detail::timer_kind kind) {
    if (!completion) {
        throw std::invalid_argument("worker timer completion must be callable");
    }
    auto* const dispatcher = detail::worker_dispatcher::of(worker);
    if (dispatcher == nullptr) {
        throw std::invalid_argument("worker timer requires a valid worker");
    }
    return dispatcher->schedule_timer(timer, deadline, std::move(completion), kind);
}

}  // namespace

bool worker_timer_registration::schedule(const worker_ref& worker_value, std::chrono::steady_clock::time_point deadline_value, move_only_function<void(worker_timer_status) noexcept> completion) & {
    return schedule_worker_timer(*this, worker_value, deadline_value, std::move(completion), detail::timer_kind::regular);
}

bool detail::retained_io_token::schedule_timer(worker_timer_registration& timer, std::chrono::steady_clock::time_point deadline, move_only_function<void(worker_timer_status) noexcept> completion) const {
    if (!completion) {
        throw std::invalid_argument("worker timer completion must be callable");
    }
    if (dispatcher_ == nullptr) {
        return false;
    }
    return dispatcher_->schedule_timer(timer, deadline, std::move(completion), detail::timer_kind::io);
}

bool detail::schedule_io_timer(worker_timer_registration& timer, const worker_ref& worker, std::chrono::steady_clock::time_point deadline, move_only_function<void(worker_timer_status) noexcept> completion) {
    return schedule_worker_timer(timer, worker, deadline, std::move(completion), detail::timer_kind::io);
}

bool detail::schedule_io_timer(worker_timer_registration& timer, retained_io_token retained_io, std::chrono::steady_clock::time_point deadline, move_only_function<void(worker_timer_status) noexcept> completion) {
    return retained_io.schedule_timer(timer, deadline, std::move(completion));
}

}  // namespace ruvia
