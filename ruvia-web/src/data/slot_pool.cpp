#include "data/slot_pool.h"

#include <cstddef>
#include <exception>
#include <memory>
#include <stdexcept>
#include <utility>

#include "ruvia/function_ref.h"
#include "ruvia/stop_token.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_cancellation.h"
#include "ruvia/worker_ref.h"

namespace ruvia::detail {
namespace {
constexpr std::size_t max_slot_count = 65'536;
}

slot_pool::slot_pool(void* owner, std::size_t slot_count, worker_ref worker, const operations_type& ops) :
    owner_(owner),
    ops_(ops),
    slot_count_(slot_count != 0 && slot_count <= max_slot_count ? slot_count : throw std::invalid_argument("slot pool size must be between 1 and maximum addressable slot count")),
    abort_reasons_(std::make_unique<pool_slot_abort_reason[]>(slot_count_)),
    scheduler_(slot_count_, std::move(worker)) {}

pool_lease slot_pool::acquire_awaiter::await_resume() {
    auto result = acquire_.await_resume();
    if (result.has_value()) {
        return std::move(result).take_value();
    }
    pool_.throw_acquire_failure(result.status());
}

void slot_pool::throw_acquire_failure(wait_status status) const {
    switch (status) {
        case wait_status::timed_out:
            ops_.throw_acquire_timeout_(owner_);
            throw std::logic_error("slot pool policy returned from throw_acquire_timeout");
        case wait_status::cancelled:
            throw_aborted(pool_slot_abort_reason::cancelled);
        case wait_status::closed:
        case wait_status::worker_stopping:
            throw_aborted(pool_slot_abort_reason::closing);
        case wait_status::value:
            break;
    }
    std::terminate();
}

void slot_pool::require_active(bool stop_requested) const {
    if (closing()) {
        throw_aborted(pool_slot_abort_reason::closing);
    }
    if (stop_requested) {
        throw_aborted(pool_slot_abort_reason::cancelled);
    }
}

slot_pool::cancellation_guard::cancellation_guard(slot_pool& pool, std::size_t slot, const stop_token& stop) :
    pool_(pool),
    slot_(slot) {
    pool.reset_abort(slot);
    if (stop.has_state()) {
        registration_.arm(pool.worker(), stop, function_ref<void() noexcept>::from_member<&cancellation_guard::cancel>(*this));
    }
}

void slot_pool::cancellation_guard::cancel() noexcept {
    auto& reason = pool_.abort_reasons_[slot_];
    if (reason != pool_slot_abort_reason::closing) {
        reason = pool_slot_abort_reason::cancelled;
        pool_.ops_.cancel_slot_(pool_.owner_, slot_);
    }
}

bool slot_pool::close() noexcept {
    if (!scheduler_.close()) {
        return false;
    }
    for (std::size_t i = 0; i != slot_count_; ++i) {
        if (abort_reasons_[i] == pool_slot_abort_reason::none) {
            abort_reasons_[i] = pool_slot_abort_reason::closing;
        }
    }
    return true;
}

void slot_pool::reset_abort(std::size_t slot) noexcept {
    abort_reasons_[slot] = closing() ? pool_slot_abort_reason::closing : pool_slot_abort_reason::none;
}

bool slot_pool::aborted(std::size_t slot) const noexcept {
    return abort_reasons_[slot] != pool_slot_abort_reason::none;
}

void slot_pool::throw_if_aborted(std::size_t slot) const {
    if (const auto reason = abort_reasons_[slot]; reason != pool_slot_abort_reason::none) {
        throw_aborted(reason);
    }
}

void slot_pool::throw_aborted(pool_slot_abort_reason reason) const {
    ops_.throw_aborted_(owner_, reason);
    throw std::logic_error("slot pool policy returned from throw_aborted");
}

}  // namespace ruvia::detail
