#pragma once

#include <chrono>
#include <concepts>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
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

    slot_pool(owner_type& owner_value RUVIA_LIFETIMEBOUND, std::size_t slot_count, const worker_ref& worker_value RUVIA_LIFETIMEBOUND) :
        owner_(owner_value),
        worker_(worker_value),
        slots_(checked_slot_count(slot_count)),
        scheduler_(slot_count, worker_),
        cancellation_target_(make_worker_cancellation_target(*this, worker_)) {}

    slot_pool(owner_type&, std::size_t, worker_ref&&) = delete;
    slot_pool(owner_type&, std::size_t, const worker_ref&&) = delete;

    ~slot_pool() {
        cancellation_target_->detach(*this);
    }

    slot_pool(const slot_pool&) = delete;
    slot_pool& operator=(const slot_pool&) = delete;
    slot_pool(slot_pool&&) = delete;
    slot_pool& operator=(slot_pool&&) = delete;

    [[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND {
        return worker_;
    }
    const worker_ref& worker() const&& = delete;

    class acquire_awaiter final {
    public:
        acquire_awaiter(owner_type& owner, pool_lease_acquire_operation acquire) noexcept :
            owner_(owner),
            acquire_(std::move(acquire)) {}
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
                return result_value.value();
            }
            policy_type::throw_acquire_failure(owner_, result_value.status());
        }
        void set_on_leave(void (*callback)(void*) noexcept, void* context) noexcept {
            acquire_.set_on_leave(callback, context);
        }

    private:
        owner_type& owner_;
        pool_lease_acquire_operation acquire_;
    };

    // The common free-slot path completes directly in the caller's frame.
    // Saturated pools use the same scheduler, timeout and cancellation path.
    [[nodiscard]] acquire_awaiter acquire(const operation_deadline& timeout, std::optional<timeout_duration> acquire_timeout, stop_token stop_token_value) {
        return acquire_awaiter(owner_, scheduler_.acquire({.timeout_ = timeout.constrained_by(acquire_timeout).timeout(), .stop_token_ = std::move(stop_token_value)}));
    }

    // Leases a free slot without waiting; nullopt while every slot is leased
    // or the pool is closing. A free slot is exactly what acquire() leases
    // without suspending.
    [[nodiscard]] std::optional<std::size_t> try_acquire() noexcept {
        return scheduler_.try_acquire();
    }

    // A release that names no live lease is a caller bug and cannot be
    // reported through a noexcept path.
    void release(std::size_t slot) noexcept {
        scheduler_.release(slot);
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
        lease_guard(slot_pool& pool, std::size_t slot) noexcept :
            pool_(pool),
            slot_(slot) {}
        lease_guard(const lease_guard&) = delete;
        lease_guard& operator=(const lease_guard&) = delete;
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
        cancellation_guard(slot_pool& pool, std::size_t slot, const stop_token& stop_token_value) :
            registration_(pool.cancellation_target_, pool.slots_[slot].cancellation_id_, pool.next_cancellation_id(slot)) {
            pool.reset_abort(slot);
            registration_.arm(stop_token_value);
        }
        cancellation_guard(const cancellation_guard&) = delete;
        cancellation_guard& operator=(const cancellation_guard&) = delete;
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
            policy_type::throw_aborted(owner_, reason);
        }
    }

    // Replaces the slot's absolute deadline. An absent deadline leaves the
    // slot unarmed; an expired one returns false so the caller reports its own
    // timeout. A scheduling failure rolls the slot back before propagating.
    [[nodiscard]] bool arm_deadline(std::size_t slot, std::optional<std::chrono::steady_clock::time_point> deadline, deadline_kind_type kind) {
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
            scheduled = state.deadline_timer_.schedule(worker_, deadline_value, [this, slot](worker_timer_status outcome) noexcept {
                if (outcome == worker_timer_status::expired) {
                    const auto expired = slots_[slot].deadline_.expire(std::chrono::steady_clock::now());
                    if (expired.has_value()) {
                        policy_type::expire_slot(owner_, slot, *expired);
                    }
                    return;
                }
                if (outcome == worker_timer_status::cancelled) {
                    auto& current = slots_[slot];
                    if (current.abort_reason_ == pool_slot_abort_reason::none) {
                        current.abort_reason_ = pool_slot_abort_reason::closing;
                        policy_type::cancel_slot(owner_, slot);
                    }
                    current.deadline_.reset();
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
            policy_type::throw_aborted(owner_, state.abort_reason_);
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

    class slot_array final {
    public:
        explicit slot_array(std::size_t slot_count) :
            entries_(std::make_unique<slot_state[]>(slot_count)),
            size_(slot_count) {}
        slot_array(const slot_array&) = delete;
        slot_array& operator=(const slot_array&) = delete;

        [[nodiscard]] std::size_t size() const noexcept {
            return size_;
        }
        [[nodiscard]] slot_state& operator[](std::size_t index) noexcept {
            return entries_[index];
        }
        [[nodiscard]] const slot_state& operator[](std::size_t index) const noexcept {
            return entries_[index];
        }
        [[nodiscard]] slot_state* begin() noexcept {
            return entries_.get();
        }
        [[nodiscard]] slot_state* end() noexcept {
            return entries_.get() + size_;
        }

    private:
        std::unique_ptr<slot_state[]> entries_;
        std::size_t size_;
    };

    [[nodiscard]] static std::size_t checked_slot_count(std::size_t slot_count) {
        if (slot_count > max_slot_count) {
            throw std::invalid_argument("slot pool size exceeds maximum addressable slot count");
        }
        return slot_count;
    }

    // Packs a non-zero 48-bit monotonic generation with the 16-bit slot index
    // so cancel_operation_by_id() locates the target slot in O(1).
    [[nodiscard]] std::uint64_t next_cancellation_id(std::size_t slot) noexcept {
        if (++next_cancellation_generation_ > max_cancellation_generation) {
            next_cancellation_generation_ = 1;
        }
        return (next_cancellation_generation_ << slot_index_bits) | static_cast<std::uint64_t>(slot);
    }

    owner_type& owner_;
    const worker_ref& worker_;
    slot_array slots_;
    pool_lease_scheduler scheduler_;
    std::shared_ptr<cancellation_target_type> cancellation_target_;
    std::uint64_t next_cancellation_generation_{0};
};

}  // namespace ruvia
