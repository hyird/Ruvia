#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

#include "ruvia/detail/indexed_waiter_directory.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/operation_options.h"
#include "ruvia/slot_pool.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_wait.h"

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

// Intrusive FIFO queue for exclusive or shared admission waiters paired with
// arrival-order barrier queries.
template <typename node_type, node_type* node_type::* prev_member, node_type* node_type::* next_member>
class intrusive_admission_fifo final {
public:
    void push_back(node_type& node) noexcept {
        node.*prev_member = tail_;
        node.*next_member = nullptr;
        if (tail_ != nullptr) {
            tail_->*next_member = &node;
        } else {
            head_ = &node;
        }
        tail_ = &node;
    }

    void erase(node_type& node) noexcept {
        node_type* const prev = node.*prev_member;
        node_type* const next = node.*next_member;
        if (prev != nullptr) {
            prev->*next_member = next;
        } else if (head_ == &node) {
            head_ = next;
        }
        if (next != nullptr) {
            next->*prev_member = prev;
        } else if (tail_ == &node) {
            tail_ = prev;
        }
        node.*prev_member = nullptr;
        node.*next_member = nullptr;
    }

    [[nodiscard]] node_type* front() const noexcept {
        return head_;
    }

    [[nodiscard]] bool empty() const noexcept {
        return head_ == nullptr;
    }

private:
    node_type* head_{nullptr};
    node_type* tail_{nullptr};
};

// Arrival-order fairness gate shared by worker-local SQL and Redis pools that
// multiplex shared pipelined commands alongside exclusive slot leases. Every
// arriving shared or exclusive caller receives a monotonic arrival stamp; a
// shared command may join or take a free slot only while no uncancelled older
// exclusive waiter is queued in the lease scheduler.
class exclusive_admission_gate final {
public:
    using leave_callback_type = void (*)(void*) noexcept;

    exclusive_admission_gate(void* owner, leave_callback_type on_leave) noexcept :
        owner_(owner),
        on_leave_(on_leave) {}

    exclusive_admission_gate(const exclusive_admission_gate&) = delete;
    exclusive_admission_gate& operator=(const exclusive_admission_gate&) = delete;
    exclusive_admission_gate(exclusive_admission_gate&&) = delete;
    exclusive_admission_gate& operator=(exclusive_admission_gate&&) = delete;

    [[nodiscard]] std::uint64_t next_arrival() noexcept {
        return ++arrivals_;
    }

    // The arrival of the oldest caller still waiting for a lease, if any. One
    // whose stop was requested no longer counts: the lease scheduler drops it
    // at once, while the resumption that unlists it may come a turn later.
    [[nodiscard]] std::optional<std::uint64_t> oldest_exclusive_arrival() const noexcept {
        for (const auto* waiting = exclusive_waits_.front(); waiting != nullptr; waiting = waiting->next_) {
            if (!waiting->stop_.stop_requested()) {
                return waiting->arrival_;
            }
        }
        return std::nullopt;
    }

    [[nodiscard]] bool may_share(std::uint64_t arrival) const noexcept {
        const auto oldest = oldest_exclusive_arrival();
        return !oldest.has_value() || arrival < *oldest;
    }

    // A caller waiting for a lease, listed in arrival order while queued in
    // the lease scheduler and unlinked immediately upon resolution.
    class exclusive_wait final {
    public:
        exclusive_wait(exclusive_admission_gate& gate RUVIA_LIFETIMEBOUND, const stop_token& stop RUVIA_LIFETIMEBOUND) noexcept :
            gate_(gate),
            stop_(stop),
            arrival_(gate.next_arrival()) {}
        exclusive_wait(const exclusive_wait&) = delete;
        exclusive_wait& operator=(const exclusive_wait&) = delete;
        ~exclusive_wait() {
            leave();
        }

        void enter() noexcept {
            if (!queued_) {
                gate_.exclusive_waits_.push_back(*this);
            }
        }

        void leave() noexcept {
            if (gate_.exclusive_waits_.remove(*this)) {
                gate_.notify_leave();
            }
        }

    private:
        friend class exclusive_admission_gate;
        friend class intrusive_waiter_fifo<exclusive_wait>;

        exclusive_admission_gate& gate_;
        const stop_token& stop_;
        std::uint64_t arrival_;
        exclusive_wait* previous_{nullptr};
        exclusive_wait* next_{nullptr};
        bool queued_{false};
    };

    template <typename slot_pool_type>
    class acquire_awaiter final {
    public:
        acquire_awaiter(
            exclusive_admission_gate& gate RUVIA_LIFETIMEBOUND,
            slot_pool_type& slots RUVIA_LIFETIMEBOUND,
            const operation_deadline& timeout,
            std::optional<operation_timeout> acquire_timeout,
            const stop_token& stop RUVIA_LIFETIMEBOUND) :
            waiting_(gate, stop),
            acquire_(slots.acquire(timeout, acquire_timeout, stop)) {}
        acquire_awaiter(const acquire_awaiter&) = delete;
        acquire_awaiter& operator=(const acquire_awaiter&) = delete;
        void operator&() const = delete;

        [[nodiscard]] bool await_ready() {
            return acquire_.await_ready();
        }
        [[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation) {
            waiting_.enter();
            acquire_.template set_on_leave<&exclusive_wait::leave>(waiting_);
            try {
                if (!acquire_.await_suspend(continuation)) {
                    waiting_.leave();
                    return false;
                }
                return true;
            } catch (...) {
                waiting_.leave();
                throw;
            }
        }
        [[nodiscard]] std::size_t await_resume() {
            return acquire_.await_resume();
        }

    private:
        exclusive_wait waiting_;
        typename slot_pool_type::acquire_awaiter acquire_;
    };

    template <typename slot_pool_type>
    [[nodiscard]] acquire_awaiter<slot_pool_type> acquire(
        slot_pool_type& slots RUVIA_LIFETIMEBOUND,
        const operation_deadline& timeout,
        std::optional<operation_timeout> acquire_timeout,
        const stop_token& stop RUVIA_LIFETIMEBOUND) & RUVIA_LIFETIMEBOUND {
        return acquire_awaiter<slot_pool_type>(*this, slots, timeout, acquire_timeout, stop);
    }
    template <typename slot_pool_type>
    acquire_awaiter<slot_pool_type> acquire(slot_pool_type&, const operation_deadline&, std::optional<operation_timeout>, stop_token&&) & = delete;
    template <typename slot_pool_type>
    acquire_awaiter<slot_pool_type> acquire(slot_pool_type&, const operation_deadline&, std::optional<operation_timeout>, const stop_token&) && = delete;

private:
    void notify_leave() noexcept {
        if (on_leave_ != nullptr) {
            on_leave_(owner_);
        }
    }

    void* owner_{nullptr};
    leave_callback_type on_leave_{nullptr};
    std::uint64_t arrivals_{0};
    intrusive_waiter_fifo<exclusive_wait> exclusive_waits_;
};

inline constexpr std::size_t max_concurrent_slot_connects = 8;

// Connects all `slot_count` slots of a worker-local pool with bounded
// concurrency (`max_concurrent_slot_connects`), cancelling sibling attempts
// on the first failure or user stop and closing all slots before rethrowing.
template <
    slot_pool_policy policy_type,
    typename connect_slot_fn,
    typename close_all_fn,
    typename throw_timeout_fn>
[[nodiscard]] task<void> connect_slots_concurrently(
    typename policy_type::owner_type& owner,
    slot_pool<policy_type>& slots,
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
        policy_type::throw_aborted(owner, pool_slot_abort_reason::closing);
    }
    if (user_stop.stop_requested()) {
        policy_type::throw_aborted(owner, pool_slot_abort_reason::cancelled);
    }
    if (deadline.expired()) {
        throw_timeout();
    }
    if (slot_count == 1) {
        try {
            typename slot_pool<policy_type>::cancellation_guard cancellation(slots, 0, user_stop);
            slots.throw_if_aborted(0);
            co_await connect_slot(std::size_t{0}, deadline);
            slots.throw_if_aborted(0);
        } catch (...) {
            close_all();
            if (slots.closing()) {
                policy_type::throw_aborted(owner, pool_slot_abort_reason::closing);
            }
            if (user_stop.stop_requested()) {
                policy_type::throw_aborted(owner, pool_slot_abort_reason::cancelled);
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
                                    slot_pool<policy_type>& pool_slots,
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
                typename slot_pool<policy_type>::cancellation_guard cancellation(pool_slots, slot, linked_stop);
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
            policy_type::throw_aborted(owner, pool_slot_abort_reason::closing);
        }
        if (user_stop.stop_requested()) {
            policy_type::throw_aborted(owner, pool_slot_abort_reason::cancelled);
        }
        std::rethrow_exception(first_failure);
    }
}

}  // namespace ruvia::detail
