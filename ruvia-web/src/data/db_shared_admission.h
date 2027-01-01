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
#include <utility>
#include <variant>
#include <vector>

#include "data/connection_startup.h"
#include "data/slot_pool.h"
#include "ruvia/detail/worker_io_timer.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/operation_options.h"
#include "ruvia/pool_lease.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/wait_result.h"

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
public:
    explicit pipeline_admission(slot_pool& slots RUVIA_LIFETIMEBOUND, bool sharing = true) :
        slots_(slots) {
        if (sharing) {
            load_.resize(slots.slot_count_);
        }
    }
    pipeline_admission(const pipeline_admission&) = delete;
    pipeline_admission& operator=(const pipeline_admission&) = delete;

    [[nodiscard]] slot_pool::acquire_awaiter acquire(const operation_deadline& timeout, std::optional<operation_timeout> acquire_timeout, stop_token stop) & RUVIA_LIFETIMEBOUND {
        return slot_pool::acquire_awaiter(slots_, slots_.scheduler_.acquire({.timeout_ = timeout.constrained_by(acquire_timeout).timeout(), .stop_token_ = std::move(stop)}));
    }

    // One registration covers both admission and the active flight.
    // The driver supplies join() and cancel_active() for its protocol only.
    class request : public pool_lease_waiter {
        struct pending final {};
        struct joined final {};

    public:
        // A founder takes the unique grant. A follower already has a place
        // in the group; its driver may also have completed the command.
        struct admission_wait final {
            request& member_;

            [[nodiscard]] bool await_ready() const noexcept {
                return !std::holds_alternative<pending>(member_.result_);
            }
            void operator&() const = delete;
            void await_suspend(std::coroutine_handle<> continuation) noexcept {
                member_.continuation_ = continuation;
            }
            [[nodiscard]] std::optional<pool_lease> await_resume() {
                auto& result = member_.result_;
                if (std::holds_alternative<joined>(result)) {
                    return std::nullopt;
                }
                auto& slots = member_.admission_.slots_;
                if (const auto* failure = std::get_if<wait_status>(&result)) {
                    slots.throw_acquire_failure(*failure);
                }
                // The grant is committed, but no command has started. A stop
                // in the handoff gap returns the lease without touching I/O.
                slots.require_active(member_.stopped());
                auto& lease = std::get<pool_lease>(result);
                member_.slot_ = lease.slot();
                slots.reset_abort(member_.slot_);
                return std::move(lease);
            }
        };

        [[nodiscard]] admission_wait admit(const operation_deadline& deadline, retained_io_token retained_io = {}) & RUVIA_LIFETIMEBOUND {
            if (!prepare(deadline, retained_io)) {
                enqueue();
            }
            return {*this};
        }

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
            wake();
        }

        using pool_lease_waiter::deadline_;
        using pool_lease_waiter::stopped;
        using pool_lease_waiter::timer_;

        std::size_t slot_{0};
        event_type event_{event_type::none};
        std::exception_ptr failure_{};

    protected:
        request(pipeline_admission& admission, stop_token stop) noexcept :
            pool_lease_waiter(admission.slots_.scheduler_, std::move(stop), operations_),
            admission_(admission) {}
        ~request() = default;

        // A reservation needs the caller to send. A driver that stages a
        // command in join() wakes only when its reply or failure arrives.
        void wake() noexcept {
            if (auto continuation = std::exchange(continuation_, {})) {
                (void)admission_.slots_.worker().defer_resume(continuation);
            }
        }

    private:
        static void resolve(pool_lease_waiter& waiter, wait_result<pool_lease> result) noexcept {
            auto& member = static_cast<request&>(waiter);
            if (result.has_value()) {
                member.result_.template emplace<pool_lease>(std::move(result).take_value());
            } else {
                member.result_.template emplace<wait_status>(result.status());
            }
            member.wake();
        }

        [[nodiscard]] static std::optional<std::size_t> available(const pool_lease_waiter& waiter) noexcept {
            return static_cast<const request&>(waiter).admission_.load_.roomiest_slot();
        }

        static void share(pool_lease_waiter& waiter, std::size_t slot) noexcept {
            auto& member = static_cast<member_type&>(waiter);
            member.slot_ = slot;
            member.result_.template emplace<joined>();
            member.join();
        }

        static void cancel_flight(pool_lease_waiter& waiter) noexcept {
            static_cast<member_type&>(waiter).cancel_active();
        }

        static constexpr shared_operations operations_{&resolve, &available, &share, &cancel_flight};

        pipeline_admission& admission_;
        std::variant<pending, joined, pool_lease, wait_status> result_;
        std::coroutine_handle<> continuation_{};
    };

    void dispatch() noexcept {
        pool_lease_waiter::dispatch(slots_.scheduler_);
    }

    pipeline_load_buckets<max_depth> load_;

private:
    slot_pool& slots_;
};

// Each slot owns its cancellation registration for exactly one open. The
// enclosing batch joins all opens before disconnecting or reusing the slots.
template <typename connect_slot_fn, typename close_all_fn, typename throw_timeout_fn>
[[nodiscard]] task<void> connect_slots_concurrently(slot_pool& slots, std::size_t slot_count, operation_deadline deadline, stop_token user_stop, connect_slot_fn connect_slot, close_all_fn close_all, throw_timeout_fn throw_timeout) {
    return connect_batch<max_concurrent_slot_connects>(slots.worker(), slot_count, {.timeout_ = deadline.timeout(), .stop_token_ = std::move(user_stop)},
        [&slots, connect_slot](std::size_t slot, const operation_deadline& timeout, const stop_token& stop) -> task<void> {
        slot_pool::cancellation_guard cancellation(slots, slot, stop);
        slots.throw_if_aborted(slot);
        co_await connect_slot(slot, timeout);
        slots.throw_if_aborted(slot);
    },
        [&slots, throw_timeout](const stop_token& stop, const operation_deadline& timeout) {
        slots.require_active(stop.stop_requested());
        if (timeout.expired()) {
            throw_timeout();
        }
    },
        std::move(close_all));
}

}  // namespace ruvia::detail
