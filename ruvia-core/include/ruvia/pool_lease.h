#pragma once

#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>

#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/suspend_race.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"

namespace ruvia {

class pool_lease_acquire_operation;

namespace detail {
template <typename waiter_type>
class intrusive_waiter_fifo;
}  // namespace detail

// Single-worker owner of pool slot leases and their asynchronous wait queue.
// The worker endpoint is retained once by the scheduler. Acquires copy
// their inputs before return and borrow only their scheduler, which must
// outlive them.
class pool_lease_scheduler final {
public:
    pool_lease_scheduler(std::size_t pool_size, const worker_ref& worker_value);

    pool_lease_scheduler(const pool_lease_scheduler&) = delete;
    pool_lease_scheduler& operator=(const pool_lease_scheduler&) = delete;
    pool_lease_scheduler(pool_lease_scheduler&&) = delete;
    pool_lease_scheduler& operator=(pool_lease_scheduler&&) = delete;
    ~pool_lease_scheduler();

    [[nodiscard]] pool_lease_acquire_operation acquire(operation_options options = {}) & noexcept;
    pool_lease_acquire_operation acquire(operation_options = {}) && = delete;
    [[nodiscard]] std::optional<std::size_t> try_acquire() noexcept;

    // Commits the slot to the first queued waiter whose deadline has not
    // passed, or returns it to the free list. Waiter resumption is deferred.
    void release(std::size_t slot) noexcept;
    [[nodiscard]] bool close() noexcept;
    [[nodiscard]] bool closed() const noexcept;

private:
    friend class pool_lease_acquire_operation;

    class impl_type;
    std::unique_ptr<impl_type> impl_;
};

// One acquire: single-use, movable only before it is awaited. The scheduler
// must outlive it; destroying a scheduler with live acquires terminates.
class pool_lease_acquire_operation final {
public:
    pool_lease_acquire_operation(pool_lease_acquire_operation&& other) noexcept;
    pool_lease_acquire_operation(const pool_lease_acquire_operation&) = delete;
    pool_lease_acquire_operation& operator=(const pool_lease_acquire_operation&) = delete;
    pool_lease_acquire_operation& operator=(pool_lease_acquire_operation&&) = delete;
    void operator&() const = delete;
    ~pool_lease_acquire_operation();

    [[nodiscard]] bool await_ready();
    [[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation);
    [[nodiscard]] wait_result<std::size_t> await_resume() noexcept;
    void set_on_leave(void (*callback)(void*) noexcept, void* context) noexcept {
        on_leave_ = callback;
        on_leave_context_ = context;
    }

private:
    friend class pool_lease_scheduler;
    friend class detail::intrusive_waiter_fifo<pool_lease_acquire_operation>;

    pool_lease_acquire_operation(pool_lease_scheduler::impl_type& owner_value, operation_options options) noexcept;
    void cancel_registrations() noexcept;
    void notify_leave() noexcept;
    [[nodiscard]] std::coroutine_handle<> resolve(wait_result<std::size_t> result_value) noexcept;
    void on_end(wait_status status) noexcept;

    pool_lease_scheduler::impl_type* owner_;
    pool_lease_acquire_operation* previous_{nullptr};
    pool_lease_acquire_operation* next_{nullptr};
    void (*on_leave_)(void*) noexcept {nullptr};
    void* on_leave_context_{nullptr};
    wait_bounds bounds_;
    suspend_race_state<wait_result<std::size_t>> completion_;
    std::uint64_t waiter_id_{0};
    bool queued_{false};
    bool awaited_{false};
    // Last so callback unregistration completes before anything it touches
    // begins destruction.
    stop_registration stop_registration_;
};

}  // namespace ruvia
