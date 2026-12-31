#pragma once

#include <atomic>
#include <chrono>
#include <concepts>
#include <coroutine>
#include <cstddef>
#include <memory>
#include <optional>
#include <utility>

#include "ruvia/detail/cold_wait.h"
#include "ruvia/detail/worker_io_timer.h"
#include "ruvia/function_ref.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/suspend_race.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_cancellation.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"

namespace ruvia {

class pool_lease;
class pool_lease_acquire_operation;
class pool_lease_scheduler;

// The index identifies a resource; only this handle can return it. The
// scheduler must outlive the grant, which is retired on its bound worker.
class pool_lease final {
public:
    pool_lease() noexcept = default;
    pool_lease(const pool_lease&) = delete;
    pool_lease& operator=(const pool_lease&) = delete;
    pool_lease(pool_lease&& other) noexcept;
    pool_lease& operator=(pool_lease&& other) noexcept;
    ~pool_lease();

    [[nodiscard]] bool valid() const noexcept {
        return owner_ != nullptr;
    }
    [[nodiscard]] explicit operator bool() const noexcept {
        return valid();
    }
    [[nodiscard]] std::size_t slot() const;
    void release() noexcept;
    [[nodiscard]] std::size_t detach_slot();

private:
    friend class pool_lease_scheduler;
    pool_lease(pool_lease_scheduler& owner, std::size_t slot) noexcept :
        owner_(&owner),
        slot_(slot) {}

    pool_lease_scheduler* owner_{nullptr};
    std::size_t slot_{0};
};

template <typename waiter_type>
class intrusive_waiter_fifo;

namespace detail {

// One admission protocol for a physical lease or a reservation on an
// already leased slot. Only the head can accept an alternative. The owner
// supplies the availability probe and commits the reservation synchronously.
class pool_lease_waiter {
    friend class ::ruvia::intrusive_waiter_fifo<pool_lease_waiter>;
    friend class ::ruvia::pool_lease_scheduler;
    friend class ::ruvia::pool_lease_acquire_operation;

public:
    pool_lease_waiter(const pool_lease_waiter&) = delete;
    pool_lease_waiter& operator=(const pool_lease_waiter&) = delete;

    static void dispatch(pool_lease_scheduler& scheduler) noexcept;

protected:
    template <typename waiter_type>
    pool_lease_waiter(std::in_place_type_t<waiter_type>, pool_lease_scheduler* owner, stop_token stop) noexcept :
        owner_(owner),
        ops_(&operations<waiter_type>),
        stop_(std::move(stop)) {}
    ~pool_lease_waiter() = default;

    [[nodiscard]] bool prepare(const operation_deadline& deadline, retained_io_token retained_io = {});
    void enqueue();
    void retire() noexcept;
    [[nodiscard]] bool stopped() const noexcept {
        return stop_.stop_requested();
    }

    pool_lease_scheduler* owner_;
    // Reusable for the active operation only after admission has disarmed it.
    worker_timer_registration timer_;
    std::optional<std::chrono::steady_clock::time_point> deadline_;

private:
    struct operations_type final {
        void (*resolve_)(pool_lease_waiter&, wait_result<pool_lease>) noexcept;
        std::optional<std::size_t> (*available_)(const pool_lease_waiter&) noexcept;
        void (*share_)(pool_lease_waiter&, std::size_t) noexcept;
        void (*cancel_active_)(pool_lease_waiter&) noexcept;
    };

    template <typename waiter_type>
    static consteval operations_type make_operations() {
        operations_type ops{};
        ops.resolve_ = [](pool_lease_waiter& node, wait_result<pool_lease> result) noexcept {
            static_cast<waiter_type&>(node).resolve(std::move(result));
        };
        if constexpr (!std::same_as<waiter_type, pool_lease_acquire_operation>) {
            ops.available_ = [](const pool_lease_waiter& node) noexcept {
                return static_cast<const waiter_type&>(node).available_slot();
            };
            ops.share_ = [](pool_lease_waiter& node, std::size_t slot) noexcept {
                static_cast<waiter_type&>(node).share(slot);
            };
            ops.cancel_active_ = [](pool_lease_waiter& node) noexcept {
                static_cast<waiter_type&>(node).cancel_active();
            };
        }
        return ops;
    }

    template <typename waiter_type>
    static constexpr operations_type operations = make_operations<waiter_type>();

    [[nodiscard]] bool can_share() const noexcept {
        return ops_->available_ != nullptr;
    }
    [[nodiscard]] bool expired() const noexcept;
    [[nodiscard]] bool try_complete() noexcept;
    [[nodiscard]] bool try_share() noexcept;
    void finish(wait_result<pool_lease> result) noexcept;
    void unlink() noexcept;
    void arm_stop();
    void cancel() noexcept;
    void interrupt(wait_status status) noexcept;

    const operations_type* ops_;
    pool_lease_waiter* previous_{nullptr};
    pool_lease_waiter* next_{nullptr};
    bool queued_{false};
    bool active_{false};
    retained_io_token retained_io_;
    stop_token stop_;
    worker_cancellation_registration cancellation_;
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
    void release(std::size_t slot) noexcept;
    [[nodiscard]] bool close() noexcept;
    [[nodiscard]] bool closed() const noexcept;
    [[nodiscard]] std::size_t leased_count() const noexcept {
        return leased_count_;
    }

private:
    friend class pool_lease;
    friend class pool_lease_acquire_operation;
    friend class detail::pool_lease_waiter;

    struct waiter_state_type;
    static constexpr std::size_t no_free_slot = static_cast<std::size_t>(-1);

    [[nodiscard]] std::size_t& slot_link(std::size_t slot) noexcept {
        return slot == 0 ? first_link_ : remaining_links_[slot - 1];
    }
    [[nodiscard]] std::optional<pool_lease> take_free_slot() noexcept;
    void prepare_waiters();

    worker_ref worker_;
    // The one-slot connection lanes need neither an array nor a queue until contended.
    std::size_t free_head_;
    std::size_t first_link_{no_free_slot};
    std::unique_ptr<std::size_t[]> remaining_links_;
    std::unique_ptr<waiter_state_type> waiter_state_;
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
    void set_on_leave(function_ref<void() noexcept> callback) & noexcept {
        on_leave_ = callback;
    }

private:
    friend class pool_lease_scheduler;
    friend class detail::pool_lease_waiter;

    static void run_completion(worker_completion_node* node);

    pool_lease_acquire_operation(pool_lease_scheduler& owner_value, operation_options options) noexcept;
    void resolve(wait_result<pool_lease> result_value) noexcept;

    detail::cold_wait wait_;
    std::optional<operation_timeout> timeout_;
    function_ref<void() noexcept> on_leave_;
    suspend_race_state<wait_result<pool_lease>> completion_;
};

}  // namespace ruvia
