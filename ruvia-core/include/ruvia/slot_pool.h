#pragma once

#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

#include "ruvia/function_ref.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/operation_options.h"
#include "ruvia/pool_lease.h"
#include "ruvia/stop_token.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_cancellation.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"

namespace ruvia {

namespace detail {
// A conforming policy throws; a returning policy is a configuration error.
[[noreturn]] void raise_slot_error(function_ref<void()> raise, const char* returned_message);
}  // namespace detail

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
    using cancellation_target_type = worker_cancellation_target<slot_pool>;

    static constexpr unsigned slot_index_bits = 16;
    static constexpr std::size_t max_slot_count = std::size_t{1} << slot_index_bits;
    static constexpr std::uint64_t slot_index_mask = (std::uint64_t{1} << slot_index_bits) - 1;
    static constexpr std::uint64_t max_cancellation_generation = (std::uint64_t{1} << (64 - slot_index_bits)) - 1;

    slot_pool(owner_type& owner_value RUVIA_LIFETIMEBOUND, std::size_t slot_count, worker_ref worker_value) :
        owner_(owner_value),
        slots_(checked_slot_count(slot_count)),
        scheduler_(slot_count, std::move(worker_value)),
        cancellation_target_(make_worker_cancellation_target(*this, scheduler_.worker())) {}

    ~slot_pool() {
        cancellation_target_->detach(*this);
        if (leased_count_ != 0) {
            std::terminate();
        }
    }

    slot_pool(const slot_pool&) = delete;
    slot_pool& operator=(const slot_pool&) = delete;
    slot_pool(slot_pool&&) = delete;
    slot_pool& operator=(slot_pool&&) = delete;

    [[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND {
        return scheduler_.worker();
    }
    const worker_ref& worker() const&& = delete;

    class acquire_awaiter final {
    public:
        acquire_awaiter(const acquire_awaiter&) = delete;
        acquire_awaiter& operator=(const acquire_awaiter&) = delete;
        acquire_awaiter(acquire_awaiter&&) noexcept = default;
        acquire_awaiter& operator=(acquire_awaiter&&) = delete;
        void operator&() const = delete;

        [[nodiscard]] bool await_ready() {
            return acquire_.await_ready();
        }
        [[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation) {
            return acquire_.await_suspend(continuation);
        }
        [[nodiscard]] std::size_t await_resume() {
            const auto result_value = acquire_.await_resume();
            if (result_value.has_value()) {
                ++pool_.leased_count_;
                return result_value.value();
            }
            const auto raise = [&] {
                policy_type::throw_acquire_failure(pool_.owner_, result_value.status());
            };
            detail::raise_slot_error(raise, "slot pool policy returned from throw_acquire_failure");
        }
        void set_on_leave(void (*callback)(void*) noexcept, void* context) noexcept {
            acquire_.set_on_leave(callback, context);
        }
        template <auto fn, typename target_type>
            requires(std::is_object_v<target_type> && std::is_nothrow_invocable_v<decltype(fn), target_type&>)
        void set_on_leave(target_type& target RUVIA_LIFETIME_CAPTURE_BY_THIS) noexcept {
            acquire_.set_on_leave<fn>(target);
        }
        template <auto fn, typename target_type>
            requires(!std::is_lvalue_reference_v<target_type>)
        void set_on_leave(target_type&&) = delete;

    private:
        friend class slot_pool;

        acquire_awaiter(slot_pool& pool RUVIA_LIFETIMEBOUND, pool_lease_acquire_operation acquire) noexcept :
            pool_(pool),
            acquire_(std::move(acquire)) {}

        slot_pool& pool_;
        pool_lease_acquire_operation acquire_;
    };

    // The common free-slot path completes directly in the caller's frame.
    // Saturated pools use the same scheduler, timeout and cancellation path.
    [[nodiscard]] acquire_awaiter acquire(const operation_deadline& timeout, std::optional<operation_timeout> acquire_timeout, stop_token stop_token_value) & RUVIA_LIFETIMEBOUND {
        return acquire_awaiter(*this, scheduler_.acquire({.timeout_ = timeout.constrained_by(acquire_timeout).timeout(), .stop_token_ = std::move(stop_token_value)}));
    }
    acquire_awaiter acquire(const operation_deadline&, std::optional<operation_timeout>, stop_token) && = delete;

    // Leases a free slot without waiting; nullopt while every slot is leased
    // or the pool is closing. A free slot is exactly what acquire() leases
    // without suspending.
    [[nodiscard]] std::optional<std::size_t> try_acquire() noexcept {
        const auto slot = scheduler_.try_acquire();
        if (slot.has_value()) {
            ++leased_count_;
        }
        return slot;
    }

    // A release that names no live lease is a caller bug and cannot be
    // reported through a noexcept path.
    void release(std::size_t slot) noexcept {
        (void)clear_deadline(slot);
        scheduler_.release(slot);
        if (leased_count_ == 0) {
            std::terminate();
        }
        --leased_count_;
    }

    // Refuses new leases and marks every slot without an abort reason as
    // closing; on true the owner must abort every connection, since a later
    // stop no longer reaches cancel_slot(). Returns false when the pool was
    // already closed; the owner then has nothing left to tear down.
    [[nodiscard]] bool close() noexcept {
        if (!scheduler_.close()) {
            return false;
        }
        for (auto& slot : slots_) {
            if (slot.abort_reason_ == pool_slot_abort_reason::none) {
                slot.abort_reason_ = pool_slot_abort_reason::closing;
            }
        }
        return true;
    }

    [[nodiscard]] bool closing() const noexcept {
        return scheduler_.closed();
    }

    // Starts an operation on a leased slot: clears a cancellation its previous
    // operation left, while closing stays permanent.
    void reset_abort(std::size_t slot) noexcept {
        slots_[slot].abort_reason_ = closing() ? pool_slot_abort_reason::closing : pool_slot_abort_reason::none;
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
            cancellation_guard(pool, slot, stop_token_value, pool.next_cancellation_id(slot)) {}
        cancellation_guard(const cancellation_guard&) = delete;
        cancellation_guard& operator=(const cancellation_guard&) = delete;
        cancellation_guard(cancellation_guard&&) = delete;
        cancellation_guard& operator=(cancellation_guard&&) = delete;
        ~cancellation_guard() {
            finish();
        }

        void finish() noexcept {
            registration_.reset();
        }

        [[nodiscard]] std::uint64_t id() const noexcept {
            return registration_.id();
        }

    private:
        cancellation_guard(slot_pool& pool, std::size_t slot, const stop_token& stop_token_value, std::uint64_t id) :
            registration_(pool.cancellation_target_, pool.slots_[slot].cancellation_id_, id) {
            pool.reset_abort(slot);
            registration_.arm(stop_token_value);
        }

        worker_cancellation_registration<cancellation_target_type> registration_;
    };

    void cancel_operation_by_id(std::uint64_t cancellation_id) noexcept {
        if (cancellation_id == 0) {
            return;
        }
        const auto index = static_cast<std::size_t>(cancellation_id & slot_index_mask);
        if (index >= slots_.size()) {
            return;
        }
        auto& slot = slots_[index];
        if (slot.cancellation_id_ != cancellation_id) {
            return;
        }
        slot.cancellation_id_ = 0;
        if (slot.abort_reason_ != pool_slot_abort_reason::closing) {
            slot.abort_reason_ = pool_slot_abort_reason::cancelled;
            policy_type::cancel_slot(owner_, index);
        }
    }

    [[nodiscard]] bool aborted(std::size_t slot) const noexcept {
        return slots_[slot].abort_reason_ != pool_slot_abort_reason::none;
    }

    void throw_if_aborted(std::size_t slot) const {
        const auto reason = slots_[slot].abort_reason_;
        if (reason != pool_slot_abort_reason::none) {
            const auto raise = [&] {
                policy_type::throw_aborted(owner_, reason);
            };
            detail::raise_slot_error(raise, "slot pool policy returned from throw_aborted");
        }
    }

    // Replaces the slot's absolute deadline. An absent deadline leaves the
    // slot unarmed; an expired one returns false so the caller reports its own
    // timeout. A scheduling failure rolls the slot back before propagating.
    [[nodiscard]] bool arm_deadline(std::size_t slot, std::optional<std::chrono::steady_clock::time_point> deadline, deadline_kind_type kind) {
        if (!scheduler_.worker().is_current()) {
            throw std::logic_error("slot pool deadline must be armed on its worker");
        }
        auto& state = slots_[slot];
        (void)clear_deadline(slot);
        if (!deadline.has_value()) {
            return true;
        }
        if (*deadline <= std::chrono::steady_clock::now()) {
            return false;
        }
        const auto deadline_value = *deadline;
        state.deadline_.arm(deadline_value, kind);
        bool scheduled = false;
        try {
            scheduled = state.deadline_timer_.schedule(scheduler_.worker(), deadline_value, [this, slot](worker_timer_status outcome) noexcept {
                if (outcome == worker_timer_status::expired) {
                    const auto expired = slots_[slot].deadline_.expire(std::chrono::steady_clock::now());
                    if (expired.has_value()) {
                        policy_type::expire_slot(owner_, slot, *expired);
                    }
                    return;
                }
                if (outcome == worker_timer_status::cancelled) {
                    auto& current = slots_[slot];
                    current.deadline_.reset();
                    if (current.abort_reason_ == pool_slot_abort_reason::none) {
                        current.abort_reason_ = pool_slot_abort_reason::closing;
                        policy_type::cancel_slot(owner_, slot);
                    }
                }
            });
        } catch (...) {
            state.deadline_timer_.cancel();
            state.deadline_.reset();
            throw;
        }
        if (!scheduled) {
            state.deadline_.reset();
            if (state.abort_reason_ == pool_slot_abort_reason::none) {
                state.abort_reason_ = pool_slot_abort_reason::closing;
            }
            throw_if_aborted(slot);
        }
        return true;
    }

    // Disarms the slot's deadline; true when it had already expired.
    [[nodiscard]] bool clear_deadline(std::size_t slot) noexcept {
        auto& state = slots_[slot];
        state.deadline_timer_.cancel();
        return state.deadline_.take_expired();
    }

    // Expires an armed deadline whose time has passed without waiting for the
    // timer; true when the deadline is (now) expired.
    [[nodiscard]] bool poll_deadline(std::size_t slot) noexcept {
        auto& deadline = slots_[slot].deadline_;
        if (deadline.expired()) {
            return true;
        }
        if (deadline.kind() == nullptr) {
            return false;
        }
        return deadline.expire(std::chrono::steady_clock::now()).has_value();
    }

    [[nodiscard]] const deadline_kind_type* deadline_kind(std::size_t slot) const& noexcept RUVIA_LIFETIMEBOUND {
        return slots_[slot].deadline_.kind();
    }
    const deadline_kind_type* deadline_kind(std::size_t) const&& = delete;

private:
    struct slot_state final {
        std::uint64_t cancellation_id_{0};
        pool_slot_abort_reason abort_reason_{pool_slot_abort_reason::none};
        deadline_lifecycle<deadline_kind_type> deadline_;
        worker_timer_registration deadline_timer_;
    };

    [[nodiscard]] static std::size_t checked_slot_count(std::size_t slot_count) {
        if (slot_count == 0 || slot_count > max_slot_count) {
            throw std::invalid_argument("slot pool size must be between 1 and maximum addressable slot count");
        }
        return slot_count;
    }

    // Packs a non-zero 48-bit monotonic generation with the 16-bit slot index
    // so cancel_operation_by_id() locates the target slot in O(1).
    [[nodiscard]] std::uint64_t next_cancellation_id(std::size_t slot) {
        if (!scheduler_.worker().is_current()) {
            throw std::logic_error("slot pool cancellation must be armed on its worker");
        }
        if (++next_cancellation_generation_ > max_cancellation_generation) {
            next_cancellation_generation_ = 1;
        }
        return (next_cancellation_generation_ << slot_index_bits) | static_cast<std::uint64_t>(slot);
    }

    owner_type& owner_;
    // Default-constructed in place and never resized: slot_state is pinned.
    std::vector<slot_state> slots_;
    pool_lease_scheduler scheduler_;
    std::shared_ptr<cancellation_target_type> cancellation_target_;
    std::size_t leased_count_{0};
    std::uint64_t next_cancellation_generation_{0};
};

}  // namespace ruvia
