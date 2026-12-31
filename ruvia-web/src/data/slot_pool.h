#pragma once

#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>

#include "ruvia/lifetimebound.h"
#include "ruvia/operation_options.h"
#include "ruvia/pool_lease.h"
#include "ruvia/stop_token.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_cancellation.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"

namespace ruvia {

enum class pool_slot_abort_reason : std::uint8_t {
    none,
    cancelled,
    closing,
};

template <typename policy_type>
concept slot_pool_policy = requires(
    typename policy_type::owner_type& owner,
    const typename policy_type::owner_type& const_owner,
    std::size_t slot,
    wait_status status,
    pool_slot_abort_reason reason,
    typename policy_type::deadline_kind_type kind) {
    typename policy_type::owner_type;
    typename policy_type::deadline_kind_type;
    policy_type::throw_acquire_failure(const_owner, status);
    policy_type::throw_aborted(const_owner, reason);
    { policy_type::expire_slot(owner, slot, kind) } noexcept;
    { policy_type::cancel_slot(owner, slot) } noexcept;
};

namespace detail {

enum class slot_deadline_phase : std::uint8_t {
    inactive,
    active,
    expired,
};

struct slot_state_base {
    std::uint64_t cancellation_id_{0};
    pool_slot_abort_reason abort_reason_{pool_slot_abort_reason::none};
    slot_deadline_phase deadline_phase_{slot_deadline_phase::inactive};
    std::chrono::steady_clock::time_point deadline_time_{};
    worker_timer_registration deadline_timer_;
};

struct slot_pool_ops final {
    void (*throw_acquire_failure_)(const void* owner, wait_status status);
    void (*throw_aborted_)(const void* owner, pool_slot_abort_reason reason);
    void (*expire_slot_)(void* owner, void* slots, std::size_t slot) noexcept;
    void (*cancel_slot_)(void* owner, std::size_t slot) noexcept;
    slot_state_base* (*slot_at_)(void* slots, std::size_t index) noexcept;
};

class slot_pool_core;

class slot_pool_acquire_awaiter final {
public:
    slot_pool_acquire_awaiter(const slot_pool_acquire_awaiter&) = delete;
    slot_pool_acquire_awaiter& operator=(const slot_pool_acquire_awaiter&) = delete;
    slot_pool_acquire_awaiter(slot_pool_acquire_awaiter&&) noexcept = default;
    slot_pool_acquire_awaiter& operator=(slot_pool_acquire_awaiter&&) = delete;
    void operator&() const = delete;

    [[nodiscard]] bool await_ready();
    [[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation);
    [[nodiscard]] std::size_t await_resume();

    void set_on_leave(void (*callback)(void*) noexcept, void* context) noexcept {
        pool_lease_access::set_on_leave(acquire_, callback, context);
    }
    template <auto fn, typename target_type>
        requires(std::is_object_v<target_type> && std::is_nothrow_invocable_v<decltype(fn), target_type&>)
    void set_on_leave(target_type& target RUVIA_LIFETIME_CAPTURE_BY_THIS) noexcept {
        pool_lease_access::set_on_leave<fn>(acquire_, target);
    }
    template <auto fn, typename target_type>
        requires(!std::is_lvalue_reference_v<target_type>)
    void set_on_leave(target_type&&) = delete;

private:
    friend class slot_pool_core;

    slot_pool_acquire_awaiter(const slot_pool_core& pool RUVIA_LIFETIMEBOUND, pool_lease_acquire_operation acquire) noexcept :
        pool_(pool),
        acquire_(std::move(acquire)) {}

    const slot_pool_core& pool_;
    pool_lease_acquire_operation acquire_;
};

class slot_pool_cancellation_guard final {
public:
    slot_pool_cancellation_guard(slot_pool_core& pool RUVIA_LIFETIMEBOUND, std::size_t slot, const stop_token& stop_token_value);
    slot_pool_cancellation_guard(const slot_pool_cancellation_guard&) = delete;
    slot_pool_cancellation_guard& operator=(const slot_pool_cancellation_guard&) = delete;
    slot_pool_cancellation_guard(slot_pool_cancellation_guard&&) = delete;
    slot_pool_cancellation_guard& operator=(slot_pool_cancellation_guard&&) = delete;
    ~slot_pool_cancellation_guard() = default;

    void finish() noexcept {
        registration_.reset();
    }

    [[nodiscard]] std::uint64_t id() const noexcept {
        return registration_.id();
    }

private:
    worker_cancellation_registration_base registration_;
};

class slot_pool_core final {
public:
    static constexpr unsigned slot_index_bits = 16;
    static constexpr std::size_t max_slot_count = std::size_t{1} << slot_index_bits;
    static constexpr std::uint64_t slot_index_mask = (std::uint64_t{1} << slot_index_bits) - 1;
    static constexpr std::uint64_t max_cancellation_generation = (std::uint64_t{1} << (64 - slot_index_bits)) - 1;

    [[nodiscard]] static std::size_t checked_slot_count(std::size_t slot_count);

    slot_pool_core(void* owner, void* slots, std::size_t slot_count, worker_ref worker_value, const slot_pool_ops& ops);
    ~slot_pool_core();

    slot_pool_core(const slot_pool_core&) = delete;
    slot_pool_core& operator=(const slot_pool_core&) = delete;
    slot_pool_core(slot_pool_core&&) = delete;
    slot_pool_core& operator=(slot_pool_core&&) = delete;

    [[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND {
        return scheduler_.worker();
    }

    [[nodiscard]] slot_pool_acquire_awaiter acquire(const operation_deadline& timeout, std::optional<operation_timeout> acquire_timeout, stop_token stop_token_value) &;
    [[nodiscard]] std::optional<std::size_t> try_acquire() noexcept;
    void release(std::size_t slot) noexcept;
    [[nodiscard]] bool close() noexcept;
    [[nodiscard]] bool closing() const noexcept;
    void reset_abort(std::size_t slot) noexcept;
    void cancel_operation_by_id(std::uint64_t cancellation_id) noexcept;
    [[nodiscard]] bool aborted(std::size_t slot) const noexcept;
    void throw_if_aborted(std::size_t slot) const;
    [[nodiscard]] bool arm_deadline(
        std::size_t slot,
        std::optional<std::chrono::steady_clock::time_point> deadline,
        void (*set_kind)(void* slots, std::size_t slot, const void* kind) noexcept,
        const void* kind);
    [[nodiscard]] bool clear_deadline(std::size_t slot) noexcept;
    [[nodiscard]] bool poll_deadline(std::size_t slot) noexcept;

private:
    friend class slot_pool_acquire_awaiter;
    friend class slot_pool_cancellation_guard;

    [[nodiscard]] slot_state_base& slot_at(std::size_t slot) const noexcept {
        return *ops_->slot_at_(slots_, slot);
    }
    [[nodiscard]] std::uint64_t next_cancellation_id(std::size_t slot);

    void* owner_;
    void* slots_;
    std::size_t slot_count_;
    const slot_pool_ops* ops_;
    pool_lease_scheduler scheduler_;
    std::shared_ptr<worker_cancellation_target<slot_pool_core>> cancellation_target_;
    std::uint64_t next_cancellation_generation_{0};
};

}  // namespace detail

// The connection-slot bookkeeping every pooled client shares: lease scheduling,
// stop-token cancellation addressed by operation id, and one deadline timer per
// slot. Only the error type and what an expiry or cancellation does to the
// driver's connection differ, so those are supplied by `policy_type`.
//
// The pool is worker-affine and address-stable: slot state lives in one array
// sized at construction, and pending timers and cancellation registrations
// borrow it by address.
template <slot_pool_policy policy_type>
class slot_pool final {
public:
    using owner_type = typename policy_type::owner_type;
    using deadline_kind_type = typename policy_type::deadline_kind_type;
    using acquire_awaiter = detail::slot_pool_acquire_awaiter;

    static constexpr unsigned slot_index_bits = detail::slot_pool_core::slot_index_bits;
    static constexpr std::size_t max_slot_count = detail::slot_pool_core::max_slot_count;
    static constexpr std::uint64_t slot_index_mask = detail::slot_pool_core::slot_index_mask;
    static constexpr std::uint64_t max_cancellation_generation = detail::slot_pool_core::max_cancellation_generation;

    slot_pool(owner_type& owner_value RUVIA_LIFETIMEBOUND, std::size_t slot_count, worker_ref worker_value) :
        slots_(std::make_unique<slot_state[]>(detail::slot_pool_core::checked_slot_count(slot_count))),
        core_(std::addressof(owner_value), slots_.get(), slot_count, std::move(worker_value), ops()) {}

    ~slot_pool() = default;

    slot_pool(const slot_pool&) = delete;
    slot_pool& operator=(const slot_pool&) = delete;
    slot_pool(slot_pool&&) = delete;
    slot_pool& operator=(slot_pool&&) = delete;

    [[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND {
        return core_.worker();
    }
    const worker_ref& worker() const&& = delete;

    // The common free-slot path completes directly in the caller's frame.
    // Saturated pools use the same scheduler, timeout and cancellation path.
    [[nodiscard]] acquire_awaiter acquire(const operation_deadline& timeout, std::optional<operation_timeout> acquire_timeout, stop_token stop_token_value) & RUVIA_LIFETIMEBOUND {
        return core_.acquire(timeout, acquire_timeout, std::move(stop_token_value));
    }
    acquire_awaiter acquire(const operation_deadline&, std::optional<operation_timeout>, stop_token) && = delete;

    // Leases a free slot without waiting; nullopt while every slot is leased
    // or the pool is closing. A free slot is exactly what acquire() leases
    // without suspending.
    [[nodiscard]] std::optional<std::size_t> try_acquire() noexcept {
        return core_.try_acquire();
    }

    // A release that names no live lease is a caller bug and cannot be
    // reported through a noexcept path.
    void release(std::size_t slot) noexcept {
        core_.release(slot);
    }

    // Refuses new leases and marks every slot without an abort reason as
    // closing; on true the owner must abort every connection, since a later
    // stop no longer reaches cancel_slot(). Returns false when the pool was
    // already closed; the owner then has nothing left to tear down.
    [[nodiscard]] bool close() noexcept {
        return core_.close();
    }

    [[nodiscard]] bool closing() const noexcept {
        return core_.closing();
    }

    // Starts an operation on a leased slot: clears a cancellation its previous
    // operation left, while closing stays permanent.
    void reset_abort(std::size_t slot) noexcept {
        core_.reset_abort(slot);
    }

    // Releases a lease on scope exit, however the operation between acquire
    // and release ends.
    class lease_guard final {
    public:
        lease_guard(slot_pool& pool RUVIA_LIFETIMEBOUND, std::size_t slot) noexcept :
            pool_(pool),
            slot_(slot) {}
        lease_guard(const lease_guard&) = delete;
        lease_guard& operator=(const lease_guard&) = delete;
        lease_guard(lease_guard&&) = delete;
        lease_guard& operator=(lease_guard&&) = delete;
        ~lease_guard() {
            pool_.release(slot_);
        }

    private:
        slot_pool& pool_;
        std::size_t slot_;
    };

    // Binds the operation's stop token to one slot for the duration of the
    // operation. A stop delivered on (or posted to) the worker reaches
    // cancel_operation_by_id(), which marks the slot cancelled and lets the
    // policy abort the driver connection.
    class cancellation_guard final {
    public:
        cancellation_guard(slot_pool& pool RUVIA_LIFETIMEBOUND, std::size_t slot, const stop_token& stop_token_value) :
            guard_(pool.core_, slot, stop_token_value) {}
        cancellation_guard(const cancellation_guard&) = delete;
        cancellation_guard& operator=(const cancellation_guard&) = delete;
        cancellation_guard(cancellation_guard&&) = delete;
        cancellation_guard& operator=(cancellation_guard&&) = delete;
        ~cancellation_guard() = default;

        void finish() noexcept {
            guard_.finish();
        }

        [[nodiscard]] std::uint64_t id() const noexcept {
            return guard_.id();
        }

    private:
        detail::slot_pool_cancellation_guard guard_;
    };

    void cancel_operation_by_id(std::uint64_t cancellation_id) noexcept {
        core_.cancel_operation_by_id(cancellation_id);
    }

    [[nodiscard]] bool aborted(std::size_t slot) const noexcept {
        return core_.aborted(slot);
    }

    void throw_if_aborted(std::size_t slot) const {
        core_.throw_if_aborted(slot);
    }

    // Replaces the slot's absolute deadline. An absent deadline leaves the
    // slot unarmed; an expired one returns false so the caller reports its own
    // timeout. A scheduling failure rolls the slot back before propagating.
    [[nodiscard]] bool arm_deadline(std::size_t slot, std::optional<std::chrono::steady_clock::time_point> deadline, deadline_kind_type kind) {
        return core_.arm_deadline(slot, deadline, &set_deadline_kind, std::addressof(kind));
    }

    // Disarms the slot's deadline; true when it had already expired.
    [[nodiscard]] bool clear_deadline(std::size_t slot) noexcept {
        return core_.clear_deadline(slot);
    }

    // Expires an armed deadline whose time has passed without waiting for the
    // timer; true when the deadline is (now) expired.
    [[nodiscard]] bool poll_deadline(std::size_t slot) noexcept {
        return core_.poll_deadline(slot);
    }

    [[nodiscard]] const deadline_kind_type* deadline_kind(std::size_t slot) const& noexcept RUVIA_LIFETIMEBOUND {
        return slots_[slot].deadline_phase_ != detail::slot_deadline_phase::inactive ? std::addressof(slots_[slot].deadline_kind_) : nullptr;
    }
    const deadline_kind_type* deadline_kind(std::size_t) const&& = delete;

private:
    struct slot_state final : detail::slot_state_base {
        deadline_kind_type deadline_kind_{};
    };

    static void set_deadline_kind(void* slots, std::size_t slot, const void* kind) noexcept {
        static_cast<slot_state*>(slots)[slot].deadline_kind_ = *static_cast<const deadline_kind_type*>(kind);
    }

    [[nodiscard]] static consteval detail::slot_pool_ops make_ops() noexcept {
        return detail::slot_pool_ops{
            .throw_acquire_failure_ =
                [](const void* owner, wait_status status) {
            policy_type::throw_acquire_failure(*static_cast<const owner_type*>(owner), status);
        },
            .throw_aborted_ =
                [](const void* owner, pool_slot_abort_reason reason) {
            policy_type::throw_aborted(*static_cast<const owner_type*>(owner), reason);
        },
            .expire_slot_ =
                [](void* owner, void* slots, std::size_t slot) noexcept {
            const auto kind = static_cast<slot_state*>(slots)[slot].deadline_kind_;
            policy_type::expire_slot(*static_cast<owner_type*>(owner), slot, kind);
        },
            .cancel_slot_ =
                [](void* owner, std::size_t slot) noexcept {
            policy_type::cancel_slot(*static_cast<owner_type*>(owner), slot);
        },
            .slot_at_ =
                [](void* slots, std::size_t index) noexcept -> detail::slot_state_base* {
            return std::addressof(static_cast<slot_state*>(slots)[index]);
        },
        };
    }

    [[nodiscard]] static const detail::slot_pool_ops& ops() noexcept {
        static constexpr detail::slot_pool_ops table = make_ops();
        return table;
    }

    // Default-constructed in place and never resized: slot_state is pinned.
    // Declared before core_ so core_ detaches cancellation and validates leases
    // before slot timer registrations are destroyed.
    std::unique_ptr<slot_state[]> slots_;
    detail::slot_pool_core core_;
};

}  // namespace ruvia
