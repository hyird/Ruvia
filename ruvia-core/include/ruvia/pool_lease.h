#pragma once

#include <atomic>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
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

class pool_lease_acquire_operation;
class pool_lease_scheduler;

// The index identifies a resource; only this handle can return it. The
// scheduler must outlive the grant, which is retired on its bound worker.
class pool_lease final {
public:
    pool_lease(const pool_lease&) = delete;
    pool_lease& operator=(const pool_lease&) = delete;
    pool_lease(pool_lease&& other) noexcept;
    pool_lease& operator=(pool_lease&& other) noexcept;
    ~pool_lease();

    [[nodiscard]] bool valid() const noexcept {
        return owner_ != nullptr;
    }
    [[nodiscard]] std::size_t slot() const;
    void release() noexcept;

private:
    friend class pool_lease_scheduler;
    pool_lease(pool_lease_scheduler& owner, std::size_t slot) noexcept :
        owner_(&owner),
        slot_(slot) {}

    pool_lease_scheduler* owner_;
    std::size_t slot_;
};

template <typename waiter_type>
class intrusive_waiter_fifo;

namespace detail {
struct pool_lease_access;

// One FIFO position, whether the caller is awaiting acquire() or can also
// obtain capacity elsewhere. Unlink before committing an outcome: completion
// may release another lease or close the scheduler.
class pool_lease_waiter {
    friend class ::ruvia::intrusive_waiter_fifo<pool_lease_waiter>;
    friend struct pool_lease_access;

public:
    pool_lease_waiter(const pool_lease_waiter&) = delete;
    pool_lease_waiter& operator=(const pool_lease_waiter&) = delete;

    [[nodiscard]] std::optional<wait_status> ended() const noexcept {
        return ops_->ended_(*this);
    }
    void resolve(wait_result<pool_lease> result) noexcept {
        ops_->resolve_(*this, std::move(result));
    }

protected:
    template <typename waiter_type>
    explicit pool_lease_waiter(std::in_place_type_t<waiter_type>) noexcept :
        ops_(&operations<waiter_type>) {}
    ~pool_lease_waiter() = default;

    bool queued_{false};

private:
    struct operations_type final {
        std::optional<wait_status> (*ended_)(const pool_lease_waiter&) noexcept;
        void (*resolve_)(pool_lease_waiter&, wait_result<pool_lease>) noexcept;
    };

    template <typename waiter_type>
    static constexpr operations_type operations{
        [](const pool_lease_waiter& node) noexcept {
        return static_cast<const waiter_type&>(node).wait_ended();
    },
        [](pool_lease_waiter& node, wait_result<pool_lease> result) noexcept {
        static_cast<waiter_type&>(node).resolve(std::move(result));
    }
    };

    const operations_type* ops_;
    pool_lease_waiter* previous_{nullptr};
    pool_lease_waiter* next_{nullptr};
};
}  // namespace detail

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
    [[nodiscard]] std::optional<pool_lease> try_acquire() & RUVIA_LIFETIMEBOUND;
    std::optional<pool_lease> try_acquire() && = delete;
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

    [[nodiscard]] std::size_t& slot_link(std::size_t slot) noexcept {
        return slot == 0 ? first_link_ : remaining_links_[slot - 1];
    }
    [[nodiscard]] std::optional<pool_lease> take_free_slot() noexcept;
    void release(std::size_t slot) noexcept;
    [[nodiscard]] bool prepare_waiters();

    worker_ref worker_;
    // The one-slot connection lanes need neither an array nor a queue until contended.
    std::size_t free_head_;
    std::size_t first_link_{no_free_slot};
    std::unique_ptr<std::size_t[]> remaining_links_;
    std::shared_ptr<waiter_state_type> waiter_state_;
    std::atomic<std::size_t> reserved_acquires_{0};
    std::size_t leased_count_{0};
    bool closing_{false};
};

// One acquire: single-use, movable only before it is awaited. The scheduler
// must outlive it; destroying a scheduler with live acquires terminates.
class pool_lease_acquire_operation final : private worker_completion_node, private detail::pool_lease_waiter {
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
    void set_on_leave(void (*callback)(void*) noexcept, void* context) noexcept {
        on_leave_ = callback;
        on_leave_context_ = context;
    }

    template <auto fn, typename target_type>
        requires(std::is_object_v<target_type> && std::is_nothrow_invocable_v<decltype(fn), target_type&>)
    void set_on_leave(target_type& target RUVIA_LIFETIME_CAPTURE_BY_THIS) noexcept {
        set_on_leave(
            [](void* context) noexcept {
            std::invoke(fn, *static_cast<target_type*>(context));
        },
            // Erase the address only: the thunk restores the target's original cv-qualification.
            const_cast<void*>(static_cast<const volatile void*>(std::addressof(target))));
    }
    template <auto fn, typename target_type>
        requires(!std::is_lvalue_reference_v<target_type>)
    void set_on_leave(target_type&&) = delete;

private:
    friend class pool_lease_scheduler;
    friend class detail::pool_lease_waiter;

    static void run_completion(worker_completion_node* node);

    pool_lease_acquire_operation(pool_lease_scheduler& owner_value, operation_options options) noexcept;
    [[nodiscard]] bool try_complete() noexcept;
    void cancel_registrations() noexcept;
    void notify_leave() noexcept;
    [[nodiscard]] std::optional<wait_status> wait_ended() const noexcept {
        return bounds_.ended();
    }
    void resolve(wait_result<pool_lease> result_value) noexcept;
    void on_end(wait_status status) noexcept;

    wait_bounds bounds_;
    pool_lease_scheduler* owner_;
    void (*on_leave_)(void*) noexcept {nullptr};
    void* on_leave_context_{nullptr};
    suspend_race_state<wait_result<pool_lease>> completion_;
    std::uint64_t waiter_id_{0};
    // Last so callback unregistration completes before anything it touches
    // begins destruction.
    stop_registration stop_registration_;
};

namespace detail {

struct pool_lease_access final {
    // External waiters retain their own cancellation and deadline registrations.
    // prepare() may allocate and reenter; retry admission before linking.
    [[nodiscard]] static bool prepare(pool_lease_scheduler& scheduler);
    [[nodiscard]] static bool enqueue(pool_lease_scheduler& scheduler, pool_lease_waiter& waiter) noexcept;
    [[nodiscard]] static bool remove(pool_lease_scheduler& scheduler, pool_lease_waiter& waiter) noexcept;
    [[nodiscard]] static bool waiting(const pool_lease_scheduler& scheduler) noexcept;

    // Only the live head may leave for an alternative resource. An ordinary
    // acquire in front is a barrier, never a reason to scan past it.
    template <typename waiter_type>
    [[nodiscard]] static waiter_type* take_front(pool_lease_scheduler& scheduler) noexcept {
        auto* head = next(scheduler);
        if (head == nullptr || head->ops_ != &pool_lease_waiter::operations<waiter_type>) {
            return nullptr;
        }
        (void)remove(scheduler, *head);
        return static_cast<waiter_type*>(head);
    }

private:
    [[nodiscard]] static pool_lease_waiter* next(pool_lease_scheduler& scheduler) noexcept;
};

}  // namespace detail

}  // namespace ruvia
