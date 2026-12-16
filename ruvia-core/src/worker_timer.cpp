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
    return dispatcher->has_occupied_timer_foreign(slot_, generation_);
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

worker_timer_queue::worker_timer_queue(asio::io_context& io_context, std::size_t baseline_capacity) :
    timer_(std::in_place, io_context),
    baseline_capacity_(baseline_capacity) {
    heap_.reserve(baseline_capacity_);
    // Timer slots are address-stable (deque); they grow on demand.
}

bool worker_timer_queue::schedule(worker_dispatcher& dispatcher, worker_timer_registration& registration, std::chrono::steady_clock::time_point deadline_value, move_only_function<void(worker_timer_status) noexcept>&& completion, timer_kind kind) {
    if (!dispatcher.is_current()) {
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
        return stopping_.load(std::memory_order_acquire) ||
            (regular_stopping_ && (kind == timer_kind::regular || !has_retained_io()));
    };
    if (stopped()) {
        return false;
    }

    auto slot_index = free_slot_;
    if (slot_index == no_timer_slot) {
        // With no recycled holes, occupied slots (including reservations)
        // form a prefix followed by any unused storage retained after a burst.
        slot_index = slots_in_use_;
        if (slot_index == slots_.size()) {
            const std::lock_guard lock(timer_mutex_);
            slots_.emplace_back();
        }
    } else {
        free_slot_ = slots_[slot_index].next_free_;
    }
    auto& slot = slots_[slot_index];
    slot.kind_ = kind;
    ++slots_in_use_;
    bool committed = false;
    struct slot_reservation_guard final {
        worker_timer_queue& queue_;
        std::size_t slot_index_;
        bool& committed_;
        ~slot_reservation_guard() {
            if (!committed_) {
                queue_.release_slot(slot_index_, std::nullopt);
            }
        }
    } reservation_guard{*this, slot_index, committed};
    // The target's move may stop timers reentrantly. Keep this reserved slot
    // unpublished until the move completes so stop() cannot retire it while
    // its callback is still being constructed.
    slot.completion_ = std::move(completion);
    if (!guard.registration_ || stopped()) {
        return false;
    }
    // Assign in publication order: moving the callback can schedule a peer.
    const auto generation = next_sequence_++;
    if (next_sequence_ == 0) {
        ++next_sequence_;
    }
    const auto heap_index = heap_.size();
    heap_.push_back(timer_entry{
        .deadline_ = deadline_value,
        .sequence_ = generation,
        .slot_ = slot_index,
    });
    sift_up(heap_index, heap_.back());
    committed = true;
    {
        const std::lock_guard lock(timer_mutex_);
        slot.generation_ = generation;
    }
    registration.bind(dispatcher, slot_index, generation);
    // The armed wait already covers every deadline at or after it.
    if (!dispatching_ && (!armed_ || deadline_value < armed_deadline_)) {
        try {
            arm(dispatcher);
        } catch (...) {
            // Arming cancelled the previous wait before failing. Withdraw the
            // new entry so the caller sees a clean failure, then re-arm for the
            // entries that were pending before this call.
            registration.release();
            release_slot(slot_index, std::nullopt);
            try {
                arm(dispatcher);
            } catch (...) {
                fail("worker timer arm", std::current_exception());
            }
            throw;
        }
    }
    return true;
}

bool worker_timer_queue::has_occupied_timer_locked(std::size_t slot, std::uint64_t generation) const noexcept {
    return generation != 0 && slot < slots_.size() && slots_[slot].generation_ == generation;
}

bool worker_timer_queue::has_occupied_timer_on_worker(std::size_t slot, std::uint64_t generation) const noexcept {
    return has_occupied_timer_locked(slot, generation);
}

bool worker_timer_queue::has_occupied_timer_foreign(std::size_t slot, std::uint64_t generation) const noexcept {
    const std::lock_guard lock(timer_mutex_);
    return has_occupied_timer_locked(slot, generation);
}

bool worker_timer_queue::record_remote_cancel(std::size_t slot, std::uint64_t generation, timer_cancel_delivery delivery) noexcept {
    const std::lock_guard lock(timer_mutex_);
    if (!has_occupied_timer_locked(slot, generation)) {
        return false;
    }
    auto& request = slots_[slot].remote_cancel_;
    // One wakeup per generation. Quiet owner teardown also withdraws a token
    // notification already in the queue.
    if (request) {
        if (delivery == timer_cancel_delivery::discard) {
            request = delivery;
        }
        return false;
    }
    request = delivery;
    return !stopping_.load(std::memory_order_acquire);
}

bool worker_timer_queue::prepare_local_cancel(std::size_t slot, std::uint64_t generation, timer_cancel_delivery delivery) noexcept {
    if (!has_occupied_timer_on_worker(slot, generation)) {
        return false;
    }
    if (delivery == timer_cancel_delivery::discard) {
        release_slot(slot, std::nullopt);
        return false;
    }
    if (slots_[slot].heap_index_ == no_timer_slot) {
        return false;
    }
    erase_heap_entry(slot);
    return true;
}

void worker_timer_queue::complete_cancellation(std::size_t slot, std::uint64_t generation) noexcept {
    if (has_occupied_timer_on_worker(slot, generation)) {
        release_slot(slot, worker_timer_status::cancelled);
    }
}

void worker_timer_queue::on_wait_complete(worker_dispatcher& dispatcher, std::uint64_t generation, const std::error_code& error) {
    if (error || generation != arm_generation_) {
        return;
    }
    armed_ = false;
    fire(dispatcher);
}

bool worker_timer_queue::acquire_retained_io(const worker_dispatcher& dispatcher) {
    if (!dispatcher.is_current()) {
        throw std::logic_error("retained I/O lease must be acquired on its bound worker");
    }
    if (stopping()) {
        return false;
    }
    retained_io_leases_.fetch_add(1, std::memory_order_acq_rel);
    return true;
}

void worker_timer_queue::release_retained_io(const worker_dispatcher& dispatcher) noexcept {
    const auto previous = retained_io_leases_.fetch_sub(1, std::memory_order_acq_rel);
    if (previous == 0) {
        std::terminate();
    }
    if (!dispatcher.is_current()) {
        if (dispatcher.attached()) {
            std::terminate();
        }
        return;
    }
    if (previous == 1 && !keep_io_timers_ && regular_stopping_ && !stopping()) {
        stop();
    }
}

void worker_timer_queue::place_entry(std::size_t index, const timer_entry& entry) noexcept {
    heap_[index] = entry;
    slots_[entry.slot_].heap_index_ = index;
}

void worker_timer_queue::sift_up(std::size_t index, timer_entry entry_value) noexcept {
    while (index > 0) {
        const auto parent = (index - 1) / 2;
        if (!entry_earlier(entry_value, heap_[parent])) {
            break;
        }
        place_entry(index, heap_[parent]);
        index = parent;
    }
    place_entry(index, entry_value);
}

void worker_timer_queue::sift_down(std::size_t index, timer_entry entry_value) noexcept {
    const auto size = heap_.size();
    for (;;) {
        const auto left = index * 2 + 1;
        if (left >= size) {
            break;
        }
        const auto right = left + 1;
        const auto child = right < size && entry_earlier(heap_[right], heap_[left]) ? right : left;
        if (!entry_earlier(heap_[child], entry_value)) {
            break;
        }
        place_entry(index, heap_[child]);
        index = child;
    }
    place_entry(index, entry_value);
}

void worker_timer_queue::erase_heap_entry(std::size_t slot_index) noexcept {
    const auto index = std::exchange(slots_[slot_index].heap_index_, no_timer_slot);
    if (index == no_timer_slot) {
        return;
    }
    const auto last = heap_.size() - 1;
    if (index != last) {
        const auto moved = heap_.back();
        const bool move_up = index != 0 && entry_earlier(moved, heap_[index]);
        heap_.pop_back();
        if (move_up) {
            sift_up(index, moved);
        } else {
            sift_down(index, moved);
        }
    } else {
        heap_.pop_back();
    }
    if (heap_.empty() && !dispatching_) {
        release_drained_heap();
        if (armed_ && timer_) {
            ++arm_generation_;
            armed_ = false;
            timer_->cancel();
        }
    }
}

void worker_timer_queue::release_drained_heap() noexcept {
    if (!heap_.empty() || dispatching_) {
        return;
    }
    if (heap_.capacity() > baseline_capacity_) {
        try {
            std::vector<timer_entry> baseline;
            baseline.reserve(baseline_capacity_);
            heap_.swap(baseline);
        } catch (...) {
            std::vector<timer_entry>().swap(heap_);
        }
    }
    if (slots_.size() <= baseline_capacity_ || slots_in_use_ != 0) {
        return;
    }
    {
        const std::lock_guard lock(timer_mutex_);
        slots_.resize(baseline_capacity_);
        try {
            slots_.shrink_to_fit();
        } catch (...) {
        }
    }
    // The entire retained deque is now unused; no holes need linking.
    free_slot_ = no_timer_slot;
}

void worker_timer_queue::stop_admission() noexcept {
    if (!has_retained_io()) {
        stop();
        return;
    }
    regular_stopping_ = true;
    for (std::size_t index = 0; index < slots_.size(); ++index) {
        const auto& slot = slots_[index];
        if (slot.generation_ != 0 && slot.kind_ == timer_kind::regular) {
            release_slot(index, worker_timer_status::cancelled);
        }
    }
}

void worker_timer_queue::stop(timer_cancel_delivery delivery) noexcept {
    const bool notify = delivery == timer_cancel_delivery::notify_cancelled;
    if (stopping_.exchange(true, std::memory_order_acq_rel) && notify) {
        return;
    }
    ++arm_generation_;
    armed_ = false;
    // Destruction cancels the native wait. The endpoint may outlive the
    // io_context, so retire the timer while its service is still alive.
    timer_.reset();

    // Invalidate every heap index before moving or invoking a completion:
    // either operation can cancel a different timer on this worker.
    for (const auto& entry : heap_) {
        slots_[entry.slot_].heap_index_ = no_timer_slot;
    }
    std::vector<timer_entry>().swap(heap_);
    const std::optional<worker_timer_status> outcome = notify ? std::optional{worker_timer_status::cancelled} : std::nullopt;
    for (std::size_t index = 0; index < slots_.size(); ++index) {
        if (slots_[index].generation_ != 0) {
            release_slot(index, outcome);
        }
    }
    release_drained_heap();
}

void worker_timer_queue::arm(worker_dispatcher& dispatcher) {
    ++arm_generation_;
    const auto generation = arm_generation_;
    if (!timer_) {
        return;
    }
    if (stopping_.load(std::memory_order_acquire) || heap_.empty()) {
        if (armed_) {
            armed_ = false;
            timer_->cancel();
        }
        release_drained_heap();
        return;
    }
    armed_ = false;
    armed_deadline_ = heap_.front().deadline_;
    timer_->expires_at(armed_deadline_);
    timer_->async_wait(asio::bind_allocator(
        single_slot_allocator<std::byte>(timer_wait_slot_),
        [self = dispatcher.shared_from_this(), generation](const std::error_code& error) {
        self->on_timer_fired(generation, error);
    }));
    // Initiation may allocate and throw; only a successful wait is armed.
    armed_ = true;
}

void worker_timer_queue::fire(worker_dispatcher& dispatcher) {
    dispatching_ = true;
    // One pass fires only what was due when it began. A completion that
    // schedules a deadline already in the past (a periodic timer whose work
    // outlasts its interval) waits for the re-armed wait, so I/O, deferred work,
    // and stop controls run between rounds instead of starving behind them.
    round_deadline_ = std::chrono::steady_clock::now();
    round_sequence_limit_ = next_sequence_;
    while (!heap_.empty() && due_this_round(heap_.front())) {
        release_slot(heap_.front().slot_, worker_timer_status::expired);
    }
    dispatching_ = false;
    try {
        arm(dispatcher);
    } catch (...) {
        stop();
        throw;
    }
}

// Without an armed wait nothing pending could ever fire. Stopping the queue
// delivers every pending completion as cancelled instead of stalling silently.
void worker_timer_queue::fail(std::string_view context_value, std::exception_ptr failure) noexcept {
    report_unhandled_failure(context_value, std::move(failure));
    stop();
}

void worker_timer_queue::release_slot(std::size_t slot_index, std::optional<worker_timer_status> outcome) noexcept {
    erase_heap_entry(slot_index);
    auto& slot = slots_[slot_index];
    std::optional<timer_cancel_delivery> request;
    {
        const std::lock_guard lock(timer_mutex_);
        slot.generation_ = 0;
        request = std::exchange(slot.remote_cancel_, std::nullopt);
    }
    // A callback move can rearm its registration, but cannot reuse this slot
    // until the slot returns to the free list after the move finishes.
    auto completion = std::move(slot.completion_);
    slot.next_free_ = free_slot_;
    free_slot_ = slot_index;
    --slots_in_use_;
    release_drained_heap();
    // Either side can withdraw delivery. Otherwise a remote stop beats expiry.
    if (outcome && request != timer_cancel_delivery::discard) {
        completion(request ? worker_timer_status::cancelled : *outcome);
    }
}

bool worker_dispatcher::schedule_timer(worker_timer_registration& registration, std::chrono::steady_clock::time_point deadline_value, move_only_function<void(worker_timer_status) noexcept>&& completion, timer_kind kind) {
    return timers_.schedule(*this, registration, deadline_value, std::move(completion), kind);
}

void worker_dispatcher::request_timer_cancellation(std::size_t slot, std::uint64_t generation, timer_cancel_delivery delivery) noexcept {
    if (!is_current()) {
        // Two-step lock-free-nesting protocol: record cancellation under
        // timer_mutex_ first, release timer_mutex_, then post detached-safe
        // under mutex_ only. Never nest timer_mutex_ and mutex_.
        if (timers_.record_remote_cancel(slot, generation, delivery)) {
            try_post_detached_safe([self = shared_from_this(), slot, generation] {
                self->complete_timer_cancellation(slot, generation);
            }, "worker_timer_cancellation");
        }
        return;
    }
    if (timers_.prepare_local_cancel(slot, generation, delivery)) {
        // The caller is running synchronously on the worker; delivering its own
        // completion here would re-enter it, so the completion is posted.
        // Deferring slot extraction lets a subsequent registration.cancel() or
        // destruction on this worker withdraw the callback before the posted
        // turn runs.
        defer_or_terminate([self = shared_from_this(), slot, generation] {
            self->complete_timer_cancellation(slot, generation);
        });
    }
}

void worker_dispatcher::stop_admission_timers() noexcept {
    timers_.stop_admission();
}

void worker_dispatcher::stop_timers(timer_cancel_delivery delivery) noexcept {
    timers_.stop(delivery);
}

bool worker_dispatcher::has_occupied_timer(std::size_t slot, std::uint64_t generation) const noexcept {
    return timers_.has_occupied_timer_on_worker(slot, generation);
}

bool worker_dispatcher::has_occupied_timer_foreign(std::size_t slot, std::uint64_t generation) const noexcept {
    return timers_.has_occupied_timer_foreign(slot, generation);
}

void worker_dispatcher::complete_timer_cancellation(std::size_t slot, std::uint64_t generation) noexcept {
    timers_.complete_cancellation(slot, generation);
}

void worker_dispatcher::on_timer_fired(std::uint64_t generation, const std::error_code& error) {
    timers_.on_wait_complete(*this, generation, error);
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
