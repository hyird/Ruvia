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
#include <new>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <asio/post.hpp>
#include <asio/steady_timer.hpp>

#include "ruvia/detail/worker_io_timer.h"
#include "ruvia/failure_report.h"
#include "ruvia/move_only_function.h"
#include "ruvia/stop_token.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_ref.h"
#include "worker/worker_dispatcher.h"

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

    [[nodiscard]] bool withdrawn() const noexcept {
        return !registration_ || cancelled_;
    }

    worker_timer_registration* registration_;
    bool cancelled_{false};
};

worker_timer_registration::~worker_timer_registration() {
    if (scheduling_) {
        scheduling_->registration_ = nullptr;
    }
    if (generation_ != 0) {
        // Retiring the callback can reenter schedule() after unregister
        // clears the generation. A dying registration cannot own a new timer.
        scheduling_guard retiring(*this);
        unregister(false);
    }
}

void worker_timer_registration::cancel() noexcept {
    unregister(false);
}

void worker_timer_registration::cancel_and_notify() noexcept {
    unregister(true);
}

void worker_timer_registration::unregister(bool notify) noexcept {
    // Withdraw any in-progress schedule, including while it is checking a
    // previous generation. Only an already published generation can notify.
    if (scheduling_) {
        scheduling_->cancelled_ = true;
    }
    if (generation_ == 0) {
        return;
    }
    const auto dispatcher = dispatcher_.lock();
    const auto slot = slot_;
    const auto generation = generation_;
    release();
    if (dispatcher) {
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
    slot_ = 0;
    generation_ = 0;
    // Freeing a retired worker's last weak reference may reenter cancel(),
    // replace this registration or destroy it. Leave no fields to clear.
    dispatcher_.reset();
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
        return dispatcher->timers().has_occupied_timer_on_worker(slot_, generation_);
    }
    return dispatcher->timers().has_occupied_timer_foreign(slot_, generation_);
}

wait_bounds::wait_bounds(wait_bounds&& other) noexcept :
    wait_(std::move(other.wait_)),
    worker_(std::move(other.worker_)),
    timeout_(other.timeout_),
    token_(std::move(other.token_)) {}

void wait_bounds::start(const char* affinity_message) & {
    wait_.start();
    if (!detail::worker_ref_access::can_resume_here(worker_)) {
        throw std::logic_error(affinity_message != nullptr ? affinity_message : "wait must run on its bound worker");
    }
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
    return retain_io ? detail::schedule_io_timer(timer_, worker_, *deadline, std::move(completion)) : timer_.schedule(worker_, *deadline, std::move(completion));
}

sleep_operation::sleep_operation(sleep_operation&& other) noexcept :
    bounds_(std::move(other.bounds_)) {}

bool sleep_operation::await_ready() {
    bounds_.start("sleep must run on its bound worker");
    if (bounds_.stop_requested()) {
        (void)completion_.complete(sleep_status::cancelled);
        return true;
    }
    if (!bounds_.deadline_passed()) {
        return false;
    }
    // The immediate path must honor the same shutdown outcome as timer arming.
    const auto& timers = detail::worker_dispatcher::of(bounds_.worker())->timers();
    (void)completion_.complete(timers.admission_stopped(detail::timer_kind::regular) ? sleep_status::worker_stopping : sleep_status::elapsed);
    return true;
}

bool sleep_operation::await_suspend(std::coroutine_handle<> continuation) {
    // Cancellation can race the ready probe or timer setup. Apply the same
    // precedence as a pending sleep even if shutdown refuses the timer.
    if (bounds_.stop_requested() || !bounds_.arm_deadline<sleep_operation, &sleep_operation::on_end>(*this)) {
        on_end(wait_status::worker_stopping);
        return false;
    }
    // Growing the timer queue can run user code. Do not hand off a sleep
    // that already ended during setup or leave a timer borrowing its frame.
    if (const auto ended = bounds_.ended()) {
        bounds_.cancel_deadline();
        on_end(*ended);
        return false;
    }
    if (bounds_.token().stoppable()) {
        cancellation_ = bounds_.deadline_cancellation();
        auto cancel_timer = [this]() noexcept {
            cancellation_.cancel();
        };
        static_assert(move_only_function_fits_inline<decltype(cancel_timer)>);
        bounds_.token().register_callback(stop_registration_, std::move(cancel_timer));
    }
    return completion_.suspend(continuation);
}

void sleep_operation::on_end(wait_status status) noexcept {
    // Commit the outcome before posting; a later stop cannot change it.
    const auto elapsed = status == wait_status::timed_out ? sleep_status::elapsed : sleep_status::worker_stopping;
    if (completion_.complete(bounds_.stop_requested() ? sleep_status::cancelled : elapsed)) {
        bounds_.worker().defer_resume(completion_.continuation());
    }
}

sleep_status sleep_operation::await_resume() noexcept {
    return completion_.take_value();
}

// A non-positive duration is a target that has already passed.
sleep_operation sleep_for(worker_ref worker_value, timeout_duration duration, stop_token stop_token_value) noexcept {
    auto target = operation_timeout::try_from_value(duration).value_or(operation_timeout((std::chrono::steady_clock::time_point::min)()));
    return sleep_operation(std::move(worker_value), target, std::move(stop_token_value));
}

sleep_operation sleep_until(worker_ref worker_value, std::chrono::steady_clock::time_point deadline, stop_token stop_token_value) noexcept {
    return sleep_operation(std::move(worker_value), operation_timeout(deadline), std::move(stop_token_value));
}
}  // namespace ruvia

namespace ruvia::detail {

worker_timer_queue::worker_timer_queue(asio::io_context& io_context, std::size_t baseline_capacity) :
    timer_(std::in_place, io_context),
    baseline_capacity_(baseline_capacity) {
    heap_.reserve(baseline_capacity_);
}

// A slot must not move while its completion is being constructed or retired.
// Allocate both the block and any larger directory outside the leaf lock:
// an allocation hook can cancel a peer or even schedule another timer.
void worker_timer_queue::grow_slots() {
    auto block = std::make_unique<slot_block>();
    decltype(blocks_) grown;
    while (slots_in_use_ == slot_capacity()) {
        if (blocks_.size() == blocks_.capacity() && grown.capacity() <= blocks_.size()) {
            grown.reserve(blocks_.size() * 2 + 1);
            continue;
        }
        const std::lock_guard lock(timer_mutex_);
        if (blocks_.size() == blocks_.capacity()) {
            for (auto& existing : blocks_) {
                grown.push_back(std::move(existing));
            }
            blocks_.swap(grown);
        }
        blocks_.push_back(std::move(block));
        return;
    }
}

bool worker_timer_queue::schedule(worker_dispatcher& dispatcher, worker_timer_registration& registration, std::chrono::steady_clock::time_point deadline_value, move_only_function<void(worker_timer_status) noexcept>&& completion, timer_kind kind) {
    if (!dispatcher.is_current() || !dispatcher.attached()) {
        throw std::logic_error("worker timers must be scheduled on their attached worker");
    }
    if (registration.scheduling_) {
        throw std::logic_error("worker timer registration is already active");
    }
    worker_timer_registration::scheduling_guard guard(registration);
    if (registration.generation_ != 0) {
        if (registration.pending()) {
            throw std::logic_error("worker timer registration is already active");
        }
        // The pending check may have dropped the old dispatcher's last owner.
        if (guard.withdrawn()) {
            return false;
        }
        registration.release();
    }
    if (guard.withdrawn() || admission_stopped(kind)) {
        return false;
    }

    // Releasing the old block directory can schedule peers that consume
    // every new slot before grow_slots() returns.
    while (slots_in_use_ == slot_capacity()) {
        grow_slots();
        if (guard.withdrawn() || admission_stopped(kind)) {
            return false;
        }
    }
    // Recheck the free list after any reentrant allocation.
    const auto slot_index = free_slot_ == no_timer_slot ? slots_in_use_ : free_slot_;
    auto& slot = slot_at(slot_index);
    if (free_slot_ != no_timer_slot) {
        free_slot_ = slot.next_free_;
    }
    slot.kind_ = kind;
    ++slots_in_use_;
    struct slot_reservation_guard final {
        worker_timer_queue& queue_;
        std::size_t slot_index_;

        ~slot_reservation_guard() {
            if (slot_index_ != no_timer_slot) {
                queue_.release_slot(slot_index_, std::nullopt);
            }
        }
    } reservation_guard{*this, slot_index};
    // The target's move may stop timers reentrantly. Keep this reserved slot
    // unpublished until the move completes so stop() cannot retire it while
    // its callback is still being constructed.
    slot.completion_ = std::move(completion);
    // Both allocating the new heap and releasing the old storage can reenter
    // cancellation or shutdown. Recheck after each growth before publication.
    for (;;) {
        if (guard.withdrawn() || admission_stopped(kind)) {
            return false;
        }
        if (heap_.size() < heap_.capacity()) {
            break;
        }
        if (heap_.size() == heap_.max_size()) {
            throw std::length_error("worker timer capacity exhausted");
        }
        std::vector<timer_entry> grown;
        grown.reserve((std::min)(heap_.max_size(), (std::max)(baseline_capacity_, heap_.size() * 2)));
        if (guard.withdrawn() || admission_stopped(kind)) {
            return false;
        }
        if (heap_.size() == heap_.capacity() && heap_.size() < grown.capacity()) {
            grown.assign(heap_.begin(), heap_.end());
            heap_.swap(grown);
        }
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
    // Keep the generation unpublished through native initiation. A nested
    // shutdown may clear the heap, but must not deliver an unbound callback.
    if (!dispatching_ && !arming_ && (!armed_ || deadline_value < armed_deadline_)) {
        try {
            arm(dispatcher);
        } catch (...) {
            // Restore the previous deadlines before propagating the failure.
            reservation_guard.slot_index_ = no_timer_slot;
            release_slot(slot_index, std::nullopt);
            try {
                arm(dispatcher);
            } catch (...) {
                fail("worker timer arm", std::current_exception());
            }
            throw;
        }
        if (guard.withdrawn() || admission_stopped(kind)) {
            return false;
        }
    }
    reservation_guard.slot_index_ = no_timer_slot;
    {
        const std::lock_guard lock(timer_mutex_);
        slot.generation_ = generation;
    }
    registration.bind(dispatcher, slot_index, generation);
    return true;
}

bool worker_timer_queue::has_occupied_timer_locked(std::size_t slot, std::uint64_t generation) const noexcept {
    return generation != 0 && slot < slot_capacity() && slot_at(slot).generation_ == generation;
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
    auto& request = slot_at(slot).remote_cancel_;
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
    if (slot_at(slot).heap_index_ == no_timer_slot) {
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
    // Cancellation and rearming invalidate the old generation first. An
    // error on the current wait leaves the heap without a progress source.
    if (generation != arm_generation_) {
        return;
    }
    armed_ = false;
    if (error) {
        stop();
        throw std::system_error(error, "worker timer wait");
    }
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
    if (previous == 1 && regular_stopping_ && !stopping()) {
        stop();
    }
}

void worker_timer_queue::place_entry(std::size_t index, const timer_entry& entry) noexcept {
    heap_[index] = entry;
    slot_at(entry.slot_).heap_index_ = index;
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
    const auto index = std::exchange(slot_at(slot_index).heap_index_, no_timer_slot);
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
    if (heap_.empty() && !dispatching_ && armed_ && timer_) {
        ++arm_generation_;
        armed_ = false;
        timer_->cancel();
    }
}

void worker_timer_queue::release_drained_heap() noexcept {
    if (!heap_.empty() || dispatching_) {
        return;
    }
    if (heap_.capacity() > baseline_capacity_) {
        // The slot has been claimed and released before any allocation here.
        // A new timer published during reserve must keep its heap and wakeup.
        std::vector<timer_entry> baseline;
        try {
            baseline.reserve(baseline_capacity_);
        } catch (const std::bad_alloc&) {
            // Reclaim the burst storage even if the baseline cannot be restored.
        }
        if (!heap_.empty()) {
            return;
        }
        heap_.swap(baseline);
    }
    const auto keep = (baseline_capacity_ + slot_block_size - 1) / slot_block_size;
    if (blocks_.size() <= keep || slots_in_use_ != 0) {
        return;
    }
    decltype(blocks_) baseline;
    try {
        baseline.reserve(keep);
    } catch (const std::bad_alloc&) {
        // Drop all blocks if even the baseline directory cannot be restored.
    }
    if (blocks_.size() <= keep || slots_in_use_ != 0) {
        return;
    }
    const std::lock_guard lock(timer_mutex_);
    if (baseline.capacity() >= keep) {
        for (std::size_t i = 0; i < keep; ++i) {
            baseline.push_back(std::move(blocks_[i]));
        }
    }
    blocks_.swap(baseline);
    free_slot_ = no_timer_slot;
}

void worker_timer_queue::stop_admission() noexcept {
    if (!has_retained_io()) {
        stop();
        return;
    }
    regular_stopping_ = true;
    for (std::size_t index = 0; index < slot_capacity(); ++index) {
        const auto& slot = slot_at(index);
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
    // An allocation inside async_wait can run a nested stop turn. Leave
    // destruction to the initiating stack while Asio still borrows the timer.
    if (!arming_) {
        timer_.reset();
    }

    // Invalidate every heap index before moving or invoking a completion:
    // either operation can cancel a different timer on this worker.
    for (const auto& entry : heap_) {
        slot_at(entry.slot_).heap_index_ = no_timer_slot;
    }
    std::vector<timer_entry>().swap(heap_);
    const std::optional<worker_timer_status> outcome = notify ? std::optional{worker_timer_status::cancelled} : std::nullopt;
    for (std::size_t index = 0; index < slot_capacity(); ++index) {
        if (slot_at(index).generation_ != 0) {
            release_slot(index, outcome);
        }
    }
    release_drained_heap();
}

void worker_timer_queue::arm(worker_dispatcher& dispatcher) {
    ++arm_generation_;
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
    struct initiation_guard final {
        worker_timer_queue& queue_;
        ~initiation_guard() {
            queue_.arming_ = false;
            if (queue_.stopping()) {
                queue_.timer_.reset();
            }
        }
    } guard{*this};
    arming_ = true;
    armed_ = false;
    // Nested schedules update the heap, never the native timer currently in
    // use. Only a new earlier deadline needs a replacement wait.
    for (;;) {
        armed_deadline_ = heap_.front().deadline_;
        timer_->expires_at(armed_deadline_);
        timer_->async_wait([self = dispatcher.shared_from_this(), generation = arm_generation_](const std::error_code& error) {
            self->timers().on_wait_complete(*self, generation, error);
        });
        if (stopping()) {
            return;
        }
        if (heap_.empty()) {
            ++arm_generation_;
            timer_->cancel();
            return;
        }
        if (armed_deadline_ <= heap_.front().deadline_) {
            armed_ = true;
            return;
        }
        ++arm_generation_;
    }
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
    auto& slot = slot_at(slot_index);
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
    // Either side can withdraw delivery. Otherwise a remote stop beats expiry.
    // Reclamation can allocate and reenter owner teardown. Once the generation
    // is cleared, the owner can no longer withdraw a callback borrowing it.
    if (outcome && request != timer_cancel_delivery::discard) {
        completion(request ? worker_timer_status::cancelled : *outcome);
    }
    release_drained_heap();
}

void worker_dispatcher::request_timer_cancellation(std::size_t slot, std::uint64_t generation, timer_cancel_delivery delivery) noexcept {
    if (!is_current()) {
        // Two-step lock-free-nesting protocol: record cancellation under
        // timer_mutex_ first, release timer_mutex_, then post detached-safe
        // under mutex_ only. Never nest timer_mutex_ and mutex_.
        if (timers_.record_remote_cancel(slot, generation, delivery)) {
            try_post_detached_safe([self = shared_from_this(), slot, generation] {
                self->timers().complete_cancellation(slot, generation);
            }, "worker_timer_cancellation");
        }
        return;
    }
    if (timers_.prepare_local_cancel(slot, generation, delivery)) {
        // Deferring slot extraction lets a subsequent registration.cancel() or
        // destruction on this worker withdraw the callback before the posted
        // turn runs without re-entering the caller synchronously.
        defer_or_terminate([self = shared_from_this(), slot, generation] {
            self->timers().complete_cancellation(slot, generation);
        });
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
    return dispatcher->timers().schedule(*dispatcher, timer, deadline, std::move(completion), kind);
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
    return dispatcher_->timers().schedule(*dispatcher_, timer, deadline, std::move(completion), detail::timer_kind::io);
}

bool detail::schedule_io_timer(worker_timer_registration& timer, const worker_ref& worker, std::chrono::steady_clock::time_point deadline, move_only_function<void(worker_timer_status) noexcept> completion) {
    return schedule_worker_timer(timer, worker, deadline, std::move(completion), detail::timer_kind::io);
}

bool detail::schedule_io_timer(worker_timer_registration& timer, retained_io_token retained_io, std::chrono::steady_clock::time_point deadline, move_only_function<void(worker_timer_status) noexcept> completion) {
    return retained_io.schedule_timer(timer, deadline, std::move(completion));
}

}  // namespace ruvia
