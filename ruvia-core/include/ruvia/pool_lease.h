#pragma once

#include <atomic>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include "ruvia/lifetimebound.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/suspend_race.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"

namespace ruvia {

class pool_lease;
class pool_lease_acquire_operation;
class pool_lease_scheduler;

template <typename waiter_type>
class intrusive_waiter_fifo;

namespace detail {
struct pool_lease_access;
}  // namespace detail

// RAII permit for one leased slot from a pool_lease_scheduler. Move-only;
// automatically releases the slot back to its scheduler on destruction unless
// explicitly released or detached.
class pool_lease final {
public:
    pool_lease() noexcept = default;
    pool_lease(const pool_lease&) = delete;
    pool_lease& operator=(const pool_lease&) = delete;
    pool_lease(pool_lease&& other) noexcept :
        scheduler_(std::exchange(other.scheduler_, nullptr)),
        slot_(other.slot_) {}
    pool_lease& operator=(pool_lease&& other) noexcept {
        if (this != &other) {
            release();
            scheduler_ = std::exchange(other.scheduler_, nullptr);
            slot_ = other.slot_;
        }
        return *this;
    }
    ~pool_lease() {
        release();
    }

    [[nodiscard]] bool valid() const noexcept {
        return scheduler_ != nullptr;
    }
    [[nodiscard]] explicit operator bool() const noexcept {
        return valid();
    }
    [[nodiscard]] std::size_t slot() const {
        if (scheduler_ == nullptr) {
            throw std::logic_error("pool_lease is empty");
        }
        return slot_;
    }

    void release() noexcept;

    // Transfers manual release responsibility to the caller (for low-level
    // slot pools that release by slot index).
    [[nodiscard]] std::size_t detach_slot() {
        if (scheduler_ == nullptr) {
            throw std::logic_error("pool_lease is empty");
        }
        scheduler_ = nullptr;
        return slot_;
    }

private:
    friend class pool_lease_scheduler;
    friend class pool_lease_acquire_operation;

    pool_lease(pool_lease_scheduler* scheduler, std::size_t slot) noexcept :
        scheduler_(scheduler),
        slot_(slot) {}

    pool_lease_scheduler* scheduler_{nullptr};
    std::size_t slot_{0};
};

// Single-worker owner of pool slot leases and their asynchronous wait queue.
// The worker endpoint is retained once by the scheduler. Acquires copy
// their inputs before return and borrow only their scheduler, which must
// outlive them.
class pool_lease_scheduler final {
public:
    pool_lease_scheduler(std::size_t pool_size, worker_ref worker_value);

    pool_lease_scheduler(const pool_lease_scheduler&) = delete;
    pool_lease_scheduler& operator=(const pool_lease_scheduler&) = delete;
    pool_lease_scheduler(pool_lease_scheduler&&) = delete;
    pool_lease_scheduler& operator=(pool_lease_scheduler&&) = delete;
    ~pool_lease_scheduler();

    [[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND {
        return worker_;
    }
    const worker_ref& worker() const&& = delete;

    [[nodiscard]] pool_lease_acquire_operation acquire(operation_options options = {}) & noexcept RUVIA_LIFETIMEBOUND;
    pool_lease_acquire_operation acquire(operation_options = {}) && = delete;
    [[nodiscard]] std::optional<pool_lease> try_acquire() noexcept;

    // Commits a detached slot to the first queued waiter whose deadline has
    // not passed, or returns it to the free list. Waiter resumption is deferred.
    void release(std::size_t slot) noexcept;
    [[nodiscard]] bool close() noexcept;
    [[nodiscard]] bool closed() const noexcept;
    [[nodiscard]] std::size_t leased_count() const noexcept {
        return leased_count_;
    }

private:
    friend class pool_lease;
    friend class pool_lease_acquire_operation;
    friend struct detail::pool_lease_access;

    struct waiter_state_type;
    static constexpr std::size_t no_free_slot = static_cast<std::size_t>(-1);
    static constexpr std::size_t slot_leased = static_cast<std::size_t>(-2);

    [[nodiscard]] std::size_t& slot_link(std::size_t slot) noexcept {
        return slot == 0 ? first_link_ : remaining_links_[slot - 1];
    }
    [[nodiscard]] std::optional<std::size_t> take_free_slot() noexcept;

    worker_ref worker_;
    std::size_t slot_count_;
    std::size_t first_link_{no_free_slot};
    std::unique_ptr<std::size_t[]> remaining_links_;
    std::size_t free_head_;
    std::shared_ptr<waiter_state_type> waiter_state_;
    std::atomic<std::size_t> reserved_acquires_{0};
    std::size_t leased_count_{0};
    bool closing_{false};
};

inline void pool_lease::release() noexcept {
    if (auto* const owner = std::exchange(scheduler_, nullptr)) {
        owner->release(slot_);
    }
}

// One acquire: single-use, movable only before it is awaited. The scheduler
// must outlive it; destroying a scheduler with live acquires terminates.
class pool_lease_acquire_operation final : private worker_completion_node {
public:
    pool_lease_acquire_operation(pool_lease_acquire_operation&& other) noexcept;
    pool_lease_acquire_operation(const pool_lease_acquire_operation&) = delete;
    pool_lease_acquire_operation& operator=(const pool_lease_acquire_operation&) = delete;
    pool_lease_acquire_operation& operator=(pool_lease_acquire_operation&&) = delete;
    void operator&() const = delete;
    ~pool_lease_acquire_operation();

    [[nodiscard]] bool await_ready();
    [[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation);
    [[nodiscard]] wait_result<pool_lease> await_resume() noexcept;

private:
    friend class pool_lease_scheduler;
    friend struct detail::pool_lease_access;
    friend class intrusive_waiter_fifo<pool_lease_acquire_operation>;

    static void run_completion(worker_completion_node* node);

    pool_lease_acquire_operation(pool_lease_scheduler& owner_value, operation_options options) noexcept;
    [[nodiscard]] bool try_complete() noexcept;
    void cancel_registrations() noexcept;
    void notify_leave() noexcept;
    void resolve(wait_result<pool_lease> result_value) noexcept;
    void on_end(wait_status status) noexcept;

    pool_lease_scheduler* owner_;
    pool_lease_acquire_operation* previous_{nullptr};
    pool_lease_acquire_operation* next_{nullptr};
    void (*on_leave_)(void*) noexcept {nullptr};
    void* on_leave_context_{nullptr};
    wait_bounds bounds_;
    suspend_race_state<wait_result<pool_lease>> completion_;
    std::uint64_t waiter_id_{0};
    bool queued_{false};
    bool awaited_{false};
    stop_registration stop_registration_;
};

namespace detail {

struct pool_lease_access final {
    static void set_on_leave(pool_lease_acquire_operation& op, void (*callback)(void*) noexcept, void* context) noexcept {
        op.on_leave_ = callback;
        op.on_leave_context_ = context;
    }

    template <auto fn, typename target_type>
        requires(std::is_object_v<target_type> && std::is_nothrow_invocable_v<decltype(fn), target_type&>)
    static void set_on_leave(pool_lease_acquire_operation& op, target_type& target) noexcept {
        set_on_leave(
            op,
            [](void* context) noexcept {
            std::invoke(fn, *static_cast<target_type*>(context));
        },
            const_cast<void*>(static_cast<const volatile void*>(std::addressof(target))));
    }

    static void require_leased(pool_lease_scheduler& scheduler, std::size_t slot) noexcept {
        if (slot >= scheduler.slot_count_ || scheduler.slot_link(slot) != pool_lease_scheduler::slot_leased) {
            std::terminate();
        }
    }
};

}  // namespace detail

}  // namespace ruvia
