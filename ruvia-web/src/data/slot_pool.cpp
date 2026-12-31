#include "data/slot_pool.h"

#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include "ruvia/operation_options.h"
#include "ruvia/pool_lease.h"
#include "ruvia/stop_token.h"
#include "ruvia/worker_cancellation.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"

namespace ruvia::detail {

static_assert(!std::is_polymorphic_v<slot_state_base>);
static_assert(!std::is_polymorphic_v<slot_pool_core>);

bool slot_pool_acquire_awaiter::await_ready() {
    return acquire_.await_ready();
}

bool slot_pool_acquire_awaiter::await_suspend(std::coroutine_handle<> continuation) {
    return acquire_.await_suspend(continuation);
}

std::size_t slot_pool_acquire_awaiter::await_resume() {
    auto result_value = acquire_.await_resume();
    if (result_value.has_value()) {
        return std::move(result_value).take_value().detach_slot();
    }
    pool_.ops_->throw_acquire_failure_(pool_.owner_, result_value.status());
    throw std::logic_error("slot pool policy returned from throw_acquire_failure");
}

slot_pool_cancellation_guard::slot_pool_cancellation_guard(slot_pool_core& pool, std::size_t slot, const stop_token& stop_token_value) {
    const auto id = pool.next_cancellation_id(slot);
    registration_.bind(pool.cancellation_target_.get(), pool.slot_at(slot).cancellation_id_, id);
    pool.reset_abort(slot);
    registration_.arm(stop_token_value);
}

std::size_t slot_pool_core::checked_slot_count(std::size_t slot_count) {
    if (slot_count == 0 || slot_count > max_slot_count) {
        throw std::invalid_argument("slot pool size must be between 1 and maximum addressable slot count");
    }
    return slot_count;
}

slot_pool_core::slot_pool_core(void* owner, void* slots, std::size_t slot_count, worker_ref worker_value, const slot_pool_ops& ops) :
    owner_(owner),
    slots_(slots),
    slot_count_(slot_count),
    ops_(&ops),
    scheduler_(slot_count, std::move(worker_value)),
    cancellation_target_(make_worker_cancellation_target(*this, scheduler_.worker())) {}

slot_pool_core::~slot_pool_core() {
    cancellation_target_->detach(*this);
    if (scheduler_.leased_count() != 0) {
        std::terminate();
    }
}

slot_pool_acquire_awaiter slot_pool_core::acquire(const operation_deadline& timeout, std::optional<operation_timeout> acquire_timeout, stop_token stop_token_value) & {
    return slot_pool_acquire_awaiter(*this, scheduler_.acquire({.timeout_ = timeout.constrained_by(acquire_timeout).timeout(), .stop_token_ = std::move(stop_token_value)}));
}

std::optional<std::size_t> slot_pool_core::try_acquire() noexcept {
    if (auto lease = scheduler_.try_acquire()) {
        return lease->detach_slot();
    }
    return std::nullopt;
}

void slot_pool_core::release(std::size_t slot) noexcept {
    pool_lease_access::require_leased(scheduler_, slot);
    (void)clear_deadline(slot);
    scheduler_.release(slot);
}

bool slot_pool_core::close() noexcept {
    if (!scheduler_.close()) {
        return false;
    }
    for (std::size_t i = 0; i != slot_count_; ++i) {
        auto& slot = slot_at(i);
        if (slot.abort_reason_ == pool_slot_abort_reason::none) {
            slot.abort_reason_ = pool_slot_abort_reason::closing;
        }
    }
    return true;
}

bool slot_pool_core::closing() const noexcept {
    return scheduler_.closed();
}

void slot_pool_core::reset_abort(std::size_t slot) noexcept {
    slot_at(slot).abort_reason_ = closing() ? pool_slot_abort_reason::closing : pool_slot_abort_reason::none;
}

void slot_pool_core::cancel_operation_by_id(std::uint64_t cancellation_id) noexcept {
    if (cancellation_id == 0) {
        return;
    }
    const auto index = static_cast<std::size_t>(cancellation_id & slot_index_mask);
    if (index >= slot_count_) {
        return;
    }
    auto& slot = slot_at(index);
    if (slot.cancellation_id_ != cancellation_id) {
        return;
    }
    slot.cancellation_id_ = 0;
    if (slot.abort_reason_ != pool_slot_abort_reason::closing) {
        slot.abort_reason_ = pool_slot_abort_reason::cancelled;
        ops_->cancel_slot_(owner_, index);
    }
}

bool slot_pool_core::aborted(std::size_t slot) const noexcept {
    return slot_at(slot).abort_reason_ != pool_slot_abort_reason::none;
}

void slot_pool_core::throw_if_aborted(std::size_t slot) const {
    const auto reason = slot_at(slot).abort_reason_;
    if (reason != pool_slot_abort_reason::none) {
        ops_->throw_aborted_(owner_, reason);
        throw std::logic_error("slot pool policy returned from throw_aborted");
    }
}

bool slot_pool_core::arm_deadline(
    std::size_t slot,
    std::optional<std::chrono::steady_clock::time_point> deadline,
    void (*set_kind)(void* slots, std::size_t slot, const void* kind) noexcept,
    const void* kind) {
    if (!scheduler_.worker().is_current()) {
        throw std::logic_error("slot pool deadline must be armed on its worker");
    }
    auto& state = slot_at(slot);
    (void)clear_deadline(slot);
    if (!deadline.has_value()) {
        return true;
    }
    if (*deadline <= std::chrono::steady_clock::now()) {
        return false;
    }
    const auto deadline_value = *deadline;
    state.deadline_time_ = deadline_value;
    state.deadline_phase_ = slot_deadline_phase::active;
    set_kind(slots_, slot, kind);
    bool scheduled = false;
    try {
        scheduled = state.deadline_timer_.schedule(scheduler_.worker(), deadline_value, [this, slot](worker_timer_status outcome) noexcept {
            auto& current = slot_at(slot);
            if (outcome == worker_timer_status::expired) {
                if (current.deadline_phase_ == slot_deadline_phase::active && current.deadline_time_ <= std::chrono::steady_clock::now()) {
                    current.deadline_phase_ = slot_deadline_phase::expired;
                    ops_->expire_slot_(owner_, slots_, slot);
                }
                return;
            }
            if (outcome == worker_timer_status::cancelled) {
                current.deadline_phase_ = slot_deadline_phase::inactive;
                if (current.abort_reason_ == pool_slot_abort_reason::none) {
                    current.abort_reason_ = pool_slot_abort_reason::closing;
                    ops_->cancel_slot_(owner_, slot);
                }
            }
        });
    } catch (...) {
        state.deadline_timer_.cancel();
        state.deadline_phase_ = slot_deadline_phase::inactive;
        throw;
    }
    if (!scheduled) {
        state.deadline_phase_ = slot_deadline_phase::inactive;
        if (state.abort_reason_ == pool_slot_abort_reason::none) {
            state.abort_reason_ = pool_slot_abort_reason::closing;
        }
        throw_if_aborted(slot);
    }
    return true;
}

bool slot_pool_core::clear_deadline(std::size_t slot) noexcept {
    auto& state = slot_at(slot);
    state.deadline_timer_.cancel();
    return std::exchange(state.deadline_phase_, slot_deadline_phase::inactive) == slot_deadline_phase::expired;
}

bool slot_pool_core::poll_deadline(std::size_t slot) noexcept {
    auto& state = slot_at(slot);
    if (state.deadline_phase_ == slot_deadline_phase::expired) {
        return true;
    }
    if (state.deadline_phase_ == slot_deadline_phase::inactive) {
        return false;
    }
    if (state.deadline_time_ > std::chrono::steady_clock::now()) {
        return false;
    }
    state.deadline_phase_ = slot_deadline_phase::expired;
    return true;
}

std::uint64_t slot_pool_core::next_cancellation_id(std::size_t slot) {
    if (!scheduler_.worker().is_current()) {
        throw std::logic_error("slot pool cancellation must be armed on its worker");
    }
    if (++next_cancellation_generation_ > max_cancellation_generation) {
        next_cancellation_generation_ = 1;
    }
    return (next_cancellation_generation_ << slot_index_bits) | static_cast<std::uint64_t>(slot);
}

}  // namespace ruvia::detail
