#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

#include "data/slot_pool.h"
#include "ruvia/detail/indexed_waiter_directory.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/operation_options.h"
#include "ruvia/pool_lease.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/task_group.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_cancellation.h"
#include "ruvia/worker_timer.h"

namespace ruvia::detail {

// Shared bounded-pipeline load tracker + O(1) roomiest-group selector used by
// both SQL (depth 16) and Redis (depth 32) worker-local connection pools.
// Tracks eligible shareable connection slots in load buckets [0 .. max_depth - 1]
// with O(1) bucket bitmask lookup and O(1) slot relocation on load/eligibility
// transitions, eliminating repeated O(W * S) linear scans across pool slots.
template <std::size_t max_depth>
    requires(max_depth > 0 && max_depth <= 64)
class pipeline_load_buckets final {
public:
    static constexpr std::uint32_t unlinked = (std::numeric_limits<std::uint32_t>::max)();

    pipeline_load_buckets() noexcept {
        bucket_heads_.fill(unlinked);
    }

    void resize(std::size_t slot_count) {
        nodes_.assign(slot_count, slot_node{});
        bucket_heads_.fill(unlinked);
        nonempty_mask_ = 0;
    }

    // Updates a slot's shareability and current load (pending + reserved).
    // A slot is shareable only when eligible && load < max_depth.
    void update(std::size_t slot, bool eligible, std::size_t load) noexcept {
        if (slot >= nodes_.size()) {
            return;
        }
        const std::uint8_t target_bucket = (eligible && load < max_depth)
            ? static_cast<std::uint8_t>(load)
            : unbucketed;
        auto& node = nodes_[slot];
        if (node.bucket_ == target_bucket) {
            return;
        }
        if (node.bucket_ != unbucketed) {
            unlink(static_cast<std::uint32_t>(slot), node.bucket_);
        }
        if (target_bucket != unbucketed) {
            link_front(static_cast<std::uint32_t>(slot), target_bucket);
        }
    }

    void remove(std::size_t slot) noexcept {
        update(slot, false, 0);
    }

    [[nodiscard]] std::optional<std::size_t> roomiest_slot() const noexcept {
        if (nonempty_mask_ == 0) {
            return std::nullopt;
        }
        const auto lowest_bucket = static_cast<std::size_t>(std::countr_zero(nonempty_mask_));
        const std::uint32_t head = bucket_heads_[lowest_bucket];
        return head == unlinked ? std::nullopt : std::optional<std::size_t>(head);
    }

private:
    static constexpr std::uint8_t unbucketed = 0xFFU;

    struct slot_node final {
        std::uint32_t prev_{unlinked};
        std::uint32_t next_{unlinked};
        std::uint8_t bucket_{unbucketed};
    };

    void link_front(std::uint32_t slot, std::uint8_t bucket) noexcept {
        auto& node = nodes_[slot];
        const std::uint32_t head = bucket_heads_[bucket];
        node.prev_ = unlinked;
        node.next_ = head;
        node.bucket_ = bucket;
        if (head != unlinked) {
            nodes_[head].prev_ = slot;
        } else {
            nonempty_mask_ |= (std::uint64_t{1} << bucket);
        }
        bucket_heads_[bucket] = slot;
    }

    void unlink(std::uint32_t slot, std::uint8_t bucket) noexcept {
        auto& node = nodes_[slot];
        if (node.prev_ != unlinked) {
            nodes_[node.prev_].next_ = node.next_;
        } else {
            bucket_heads_[bucket] = node.next_;
            if (node.next_ == unlinked) {
                nonempty_mask_ &= ~(std::uint64_t{1} << bucket);
            }
        }
        if (node.next_ != unlinked) {
            nodes_[node.next_].prev_ = node.prev_;
        }
        node.prev_ = unlinked;
        node.next_ = unlinked;
        node.bucket_ = unbucketed;
    }

    std::vector<slot_node> nodes_;
    std::array<std::uint32_t, max_depth> bucket_heads_{};
    std::uint64_t nonempty_mask_{0};
};

// A shared command and an exclusive acquire occupy the same lease FIFO.
// Only the head may leave for room on an existing connection. The driver
// reserves that room synchronously; founding a new group runs on the caller's
// frame, never recursively inside another command's release().
template <typename member_type, typename event_type, std::size_t max_depth>
class pipeline_admission final {
    using cancellation_target_type = worker_cancellation_target<pipeline_admission>;

public:
    explicit pipeline_admission(slot_pool& slots RUVIA_LIFETIMEBOUND, bool sharing = true) :
        slots_(slots),
        cancellation_target_(sharing ? make_worker_cancellation_target(*this, slots.worker()) : nullptr) {
        if (sharing) {
            load_.resize(slots.slot_count_);
        }
    }
    ~pipeline_admission() {
        if (cancellation_target_) {
            cancellation_target_->detach(*this);
        }
        if (!cancellations_.empty()) {
            std::terminate();
        }
    }
    pipeline_admission(const pipeline_admission&) = delete;
    pipeline_admission& operator=(const pipeline_admission&) = delete;

    [[nodiscard]] slot_pool::acquire_awaiter acquire(const operation_deadline& timeout, std::optional<operation_timeout> acquire_timeout, stop_token stop) & RUVIA_LIFETIMEBOUND {
        auto operation = slots_.scheduler_.acquire({.timeout_ = timeout.constrained_by(acquire_timeout).timeout(), .stop_token_ = std::move(stop)});
        if (cancellation_target_) {
            operation.template set_on_leave<&pipeline_admission::dispatch>(*this);
        }
        return slot_pool::acquire_awaiter(slots_, std::move(operation));
    }

    // One cancellation identity covers both admission and the active flight.
    // The driver supplies join() and cancel_active() for its protocol only.
    class request : public pool_lease_waiter {
        friend class pipeline_admission;

    public:
        struct wait final {
            request& member_;

            [[nodiscard]] bool await_ready() const noexcept {
                return member_.event_ != event_type::none;
            }
            void operator&() const = delete;
            void await_suspend(std::coroutine_handle<> continuation) noexcept {
                member_.continuation_ = continuation;
            }
            [[nodiscard]] event_type await_resume() noexcept {
                return member_.take_event();
            }
        };

        [[nodiscard]] event_type take_event() noexcept {
            return std::exchange(event_, event_type::none);
        }
        void settle(event_type event) noexcept {
            event_ = event;
            if (auto continuation = std::exchange(continuation_, {})) {
                (void)admission_.slots_.worker().defer_resume(continuation);
            }
        }
        [[nodiscard]] bool stopped() const noexcept {
            return stop_.stop_requested();
        }

        void admit(const operation_deadline& deadline) {
            if (!admission_.slots_.worker().is_current()) {
                throw std::logic_error("pipeline admission must run on its bound worker");
            }
            deadline_ = deadline.deadline();
            if (stop_.stoppable()) {
                cancellation_id_ = admission_.cancellations_.insert(this);
                cancellation_.bind(admission_.cancellation_target_, cancellation_id_, cancellation_id_);
                cancellation_.arm(stop_);
            }
            // Registration can deliver a stop inline. An older exclusive
            // waiter can also have expired before its timer was dispatched.
            admission_.dispatch();
            if (try_admit()) {
                return;
            }
            auto& scheduler = admission_.slots_.scheduler_;
            if (!pool_lease_access::prepare(scheduler)) {
                resolve(wait_result<std::size_t>::from_status(wait_status::worker_stopping));
                return;
            }
            if (deadline_ && !timer_.schedule(scheduler.worker(), *deadline_, [this](worker_timer_status status) noexcept {
                end_wait(status == worker_timer_status::expired ? wait_status::timed_out : wait_status::worker_stopping);
            })) {
                resolve(wait_result<std::size_t>::from_status(wait_status::worker_stopping));
                return;
            }
            // Lazy queue setup and arming may allocate and reenter the pool.
            // Nothing can fail between the final recheck and linking.
            if (!try_admit() && !pool_lease_access::enqueue(scheduler, *this)) {
                resolve(wait_result<std::size_t>::from_status(wait_status::worker_stopping));
            }
        }

        [[nodiscard]] std::optional<wait_status> wait_ended() const noexcept {
            if (stopped()) {
                return wait_status::cancelled;
            }
            if (deadline_ && *deadline_ <= std::chrono::steady_clock::now()) {
                return wait_status::timed_out;
            }
            return std::nullopt;
        }
        void resolve(wait_result<std::size_t> result) noexcept {
            timer_.cancel();
            switch (result.status()) {
                case wait_status::value:
                    slot_ = result.value();
                    settle(event_type::leased);
                    return;
                case wait_status::cancelled:
                    settle(event_type::cancelled);
                    return;
                case wait_status::timed_out:
                    settle(event_type::acquire_timed_out);
                    return;
                case wait_status::closed:
                case wait_status::worker_stopping:
                    settle(event_type::closing);
                    return;
            }
        }

        std::size_t slot_{0};
        event_type event_{event_type::none};
        std::exception_ptr failure_{};
        std::optional<std::chrono::steady_clock::time_point> deadline_{};
        worker_timer_registration timer_;

    protected:
        request(pipeline_admission& admission, const stop_token& stop) noexcept :
            pool_lease_waiter(std::in_place_type<request>),
            admission_(admission),
            stop_(stop) {}
        ~request() = default;

        // Unregister before the driver releases any resource that can admit
        // another command. No posted stop can address a later occupant.
        void retire() noexcept {
            const auto id = cancellation_id_;
            cancellation_.reset();
            if (id != 0) {
                (void)admission_.cancellations_.erase(id);
            }
            timer_.cancel();
            if (queued_) {
                (void)pool_lease_access::remove(admission_.slots_.scheduler_, *this);
            }
        }

    private:
        void end_wait(wait_status status) noexcept {
            if (pool_lease_access::remove(admission_.slots_.scheduler_, *this)) {
                resolve(wait_result<std::size_t>::from_status(status));
            }
        }

        [[nodiscard]] bool try_admit() noexcept {
            auto& scheduler = admission_.slots_.scheduler_;
            if (scheduler.closed()) {
                resolve(wait_result<std::size_t>::from_status(wait_status::closed));
            } else if (const auto status = wait_ended()) {
                resolve(wait_result<std::size_t>::from_status(*status));
            } else if (pool_lease_access::waiting(scheduler)) {
                return false;
            } else if (const auto slot = scheduler.try_acquire()) {
                resolve(wait_result<std::size_t>::from_value(*slot));
            } else if (const auto shared = admission_.load_.roomiest_slot()) {
                share(*shared);
            } else {
                return false;
            }
            return true;
        }

        void share(std::size_t slot) noexcept {
            timer_.cancel();
            slot_ = slot;
            static_cast<member_type&>(*this).join();
        }

        pipeline_admission& admission_;
        const stop_token& stop_;
        std::coroutine_handle<> continuation_{};
        std::uint64_t cancellation_id_{0};
        worker_cancellation_registration<cancellation_target_type> cancellation_;
    };

    void cancel_operation_by_id(std::uint64_t id) noexcept {
        if (auto* member = cancellations_.erase(id)) {
            member->cancellation_id_ = 0;
            if (member->queued_) {
                member->end_wait(wait_status::cancelled);
            } else {
                static_cast<member_type&>(*member).cancel_active();
            }
        }
    }

    void dispatch() noexcept {
        // Expiring an exclusive head invokes its leave callback synchronously.
        // The outer loop rechecks both capacity and the next live head.
        if (dispatching_ || !pool_lease_access::waiting(slots_.scheduler_)) {
            return;
        }
        dispatching_ = true;
        while (const auto slot = load_.roomiest_slot()) {
            auto* member = pool_lease_access::take_front<request>(slots_.scheduler_);
            if (!member) {
                break;
            }
            member->share(*slot);
        }
        dispatching_ = false;
    }

    pipeline_load_buckets<max_depth> load_;

private:
    slot_pool& slots_;
    std::shared_ptr<cancellation_target_type> cancellation_target_;
    indexed_waiter_directory<request*> cancellations_;
    bool dispatching_{false};
};

inline constexpr std::size_t max_concurrent_slot_connects = 8;

// Connects all `slot_count` slots of a worker-local pool with bounded
// concurrency (`max_concurrent_slot_connects`), cancelling sibling attempts
// on the first failure or user stop and closing all slots before rethrowing.
template <
    typename connect_slot_fn,
    typename close_all_fn,
    typename throw_timeout_fn>
[[nodiscard]] task<void> connect_slots_concurrently(
    slot_pool& slots,
    std::size_t slot_count,
    operation_deadline deadline,
    stop_token user_stop,
    connect_slot_fn connect_slot,
    close_all_fn close_all,
    throw_timeout_fn throw_timeout) {
    if (slot_count == 0) {
        co_return;
    }
    if (!slots.worker().is_current()) {
        throw std::logic_error("worker cancellation registration must run on its bound worker");
    }
    if (slots.closing()) {
        slots.throw_aborted(pool_slot_abort_reason::closing);
    }
    if (user_stop.stop_requested()) {
        slots.throw_aborted(pool_slot_abort_reason::cancelled);
    }
    if (deadline.expired()) {
        throw_timeout();
    }
    if (slot_count == 1) {
        try {
            slot_pool::cancellation_guard cancellation(slots, 0, user_stop);
            slots.throw_if_aborted(0);
            co_await connect_slot(std::size_t{0}, deadline);
            slots.throw_if_aborted(0);
        } catch (...) {
            close_all();
            if (slots.closing()) {
                slots.throw_aborted(pool_slot_abort_reason::closing);
            }
            if (user_stop.stop_requested()) {
                slots.throw_aborted(pool_slot_abort_reason::cancelled);
            }
            throw;
        }
        co_return;
    }

    const std::size_t worker_count = (std::min)(slot_count, max_concurrent_slot_connects);
    stop_source startup_cancel;
    const stop_token shared_stop = startup_cancel.token();
    stop_registration user_stop_link;
    if (user_stop.stoppable()) {
        user_stop.register_callback(user_stop_link, [&startup_cancel]() noexcept {
            (void)startup_cancel.request_stop();
        });
    }

    std::size_t next_slot = 0;
    std::exception_ptr first_failure;
    const auto connect_worker = [](
                                    slot_pool& pool_slots,
                                    std::size_t total_slots,
                                    std::size_t& slot_cursor,
                                    std::exception_ptr& failure_out,
                                    stop_source& stop_out,
                                    const stop_token& linked_stop,
                                    const operation_deadline& connect_deadline,
                                    const connect_slot_fn& connect_fn,
                                    const throw_timeout_fn& timeout_fn) -> task<void> {
        while (failure_out == nullptr && !linked_stop.stop_requested()) {
            const std::size_t slot = slot_cursor++;
            if (slot >= total_slots) {
                break;
            }
            try {
                slot_pool::cancellation_guard cancellation(pool_slots, slot, linked_stop);
                pool_slots.throw_if_aborted(slot);
                if (connect_deadline.expired()) {
                    timeout_fn();
                }
                co_await connect_fn(slot, connect_deadline);
                pool_slots.throw_if_aborted(slot);
            } catch (...) {
                pool_slots.reset_abort(slot);
                if (failure_out == nullptr) {
                    failure_out = std::current_exception();
                }
                (void)stop_out.request_stop();
                break;
            }
        }
    };

    task_group connect_tasks(slots.worker());
    try {
        for (std::size_t worker_idx = 0; worker_idx < worker_count; ++worker_idx) {
            if (first_failure != nullptr || shared_stop.stop_requested()) {
                break;
            }
            connect_tasks.spawn(connect_worker(slots, slot_count, next_slot, first_failure, startup_cancel, shared_stop, deadline, connect_slot, throw_timeout));
        }
    } catch (...) {
        if (first_failure == nullptr) {
            first_failure = std::current_exception();
        }
        (void)startup_cancel.request_stop();
    }
    try {
        co_await connect_tasks.join();
    } catch (...) {
        if (first_failure == nullptr) {
            first_failure = std::current_exception();
        }
    }
    user_stop_link.reset();

    if (first_failure != nullptr || slots.closing() || user_stop.stop_requested()) {
        close_all();
        if (slots.closing()) {
            slots.throw_aborted(pool_slot_abort_reason::closing);
        }
        if (user_stop.stop_requested()) {
            slots.throw_aborted(pool_slot_abort_reason::cancelled);
        }
        std::rethrow_exception(first_failure);
    }
}

}  // namespace ruvia::detail
