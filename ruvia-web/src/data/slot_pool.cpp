#include "data/slot_pool.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <utility>

#include "ruvia/stop_token.h"
#include "ruvia/worker_cancellation.h"
#include "ruvia/worker_ref.h"

namespace ruvia::detail {

slot_pool::slot_pool(void* owner, std::size_t slot_count, worker_ref worker, const operations_type& ops) :
    owner_(owner),
    ops_(ops),
    slot_count_(slot_count != 0 && slot_count <= max_slot_count ? slot_count : throw std::invalid_argument("slot pool size must be between 1 and maximum addressable slot count")),
    slots_(std::make_unique<slot_state[]>(slot_count_)),
    scheduler_(slot_count_, std::move(worker)),
    cancellation_target_(make_worker_cancellation_target(*this, this->worker())) {}

slot_pool::~slot_pool() {
    cancellation_target_->detach(*this);
}

pool_lease slot_pool::acquire_awaiter::await_resume() {
    auto result = acquire_.await_resume();
    if (result.has_value()) {
        return std::move(result).take_value();
    }
    pool_.ops_.throw_acquire_failure_(pool_.owner_, result.status());
    throw std::logic_error("slot pool policy returned from throw_acquire_failure");
}

slot_pool::cancellation_guard::cancellation_guard(slot_pool& pool, std::size_t slot, const stop_token& stop) {
    const auto id = pool.next_cancellation_id(slot);
    registration_.bind(pool.cancellation_target_.get(), pool.slots_[slot].cancellation_id_, id);
    pool.reset_abort(slot);
    registration_.arm(stop);
}

bool slot_pool::close() noexcept {
    if (!scheduler_.close()) {
        return false;
    }
    for (std::size_t i = 0; i != slot_count_; ++i) {
        if (slots_[i].abort_reason_ == pool_slot_abort_reason::none) {
            slots_[i].abort_reason_ = pool_slot_abort_reason::closing;
        }
    }
    return true;
}

void slot_pool::reset_abort(std::size_t slot) noexcept {
    slots_[slot].abort_reason_ = closing() ? pool_slot_abort_reason::closing : pool_slot_abort_reason::none;
}

void slot_pool::cancel_operation_by_id(std::uint64_t cancellation_id) noexcept {
    const auto index = static_cast<std::size_t>(cancellation_id & slot_index_mask);
    if (cancellation_id == 0 || index >= slot_count_) {
        return;
    }
    auto& slot = slots_[index];
    if (slot.cancellation_id_ != cancellation_id) {
        return;
    }
    slot.cancellation_id_ = 0;
    if (slot.abort_reason_ != pool_slot_abort_reason::closing) {
        slot.abort_reason_ = pool_slot_abort_reason::cancelled;
        ops_.cancel_slot_(owner_, index);
    }
}

bool slot_pool::aborted(std::size_t slot) const noexcept {
    return slots_[slot].abort_reason_ != pool_slot_abort_reason::none;
}

void slot_pool::throw_if_aborted(std::size_t slot) const {
    if (const auto reason = slots_[slot].abort_reason_; reason != pool_slot_abort_reason::none) {
        throw_aborted(reason);
    }
}

void slot_pool::throw_aborted(pool_slot_abort_reason reason) const {
    ops_.throw_aborted_(owner_, reason);
    throw std::logic_error("slot pool policy returned from throw_aborted");
}

std::uint64_t slot_pool::next_cancellation_id(std::size_t slot) {
    if (!worker().is_current()) {
        throw std::logic_error("slot pool cancellation must be armed on its worker");
    }
    if (++next_cancellation_generation_ > max_cancellation_generation) {
        next_cancellation_generation_ = 1;
    }
    return (next_cancellation_generation_ << slot_index_bits) | static_cast<std::uint64_t>(slot);
}

}  // namespace ruvia::detail
