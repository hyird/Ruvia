#include "ruvia/worker_cancellation.h"

#include <atomic>
#include <cstdint>
#include <exception>
#include <memory>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include "ruvia/failure_report.h"
#include "ruvia/move_only_function.h"
#include "ruvia/stop_token.h"
#include "ruvia/worker_ref.h"

namespace ruvia::detail {

static_assert(!std::is_polymorphic_v<worker_cancellation_target_base>);
static_assert(!std::is_polymorphic_v<worker_cancellation_registration_base>);
static_assert(worker_cancellation_post_is_inline<worker_cancellation_target_base>);

std::uint64_t worker_cancellation_target_base::next_operation_id() {
    if (!worker_.is_current()) {
        throw std::logic_error("worker cancellation operation id must be allocated on its bound worker");
    }
    if (++next_operation_id_ == 0) {
        ++next_operation_id_;
    }
    return next_operation_id_;
}

std::shared_ptr<worker_cancellation_target_base> worker_cancellation_target_base::retain() noexcept {
    auto target = weak_from_this().lock();
    if (!target) {
        std::terminate();
    }
    return target;
}

void worker_cancellation_target_base::dispatch(std::uint64_t operation_id) noexcept {
    if (void* const owner = owner_.load(std::memory_order_acquire)) {
        cancel_(owner, operation_id);
    }
}

void worker_cancellation_target_base::detach_owner(void* expected_owner) noexcept {
    void* const previous = owner_.exchange(nullptr, std::memory_order_acq_rel);
    if (previous != nullptr && previous != expected_owner) {
        std::terminate();
    }
}

void defer_worker_cancellation_task(const worker_ref& worker, move_only_function<void()> task) noexcept {
    try {
        (void)worker.defer_completion(std::move(task));
    } catch (...) {
        report_unhandled_failure("worker cancellation dispatch", std::current_exception());
        std::terminate();
    }
}

void defer_worker_cancellation(std::shared_ptr<worker_cancellation_target_base> retained, std::uint64_t operation_id) noexcept {
    const auto worker = retained->worker();
    defer_worker_cancellation_task(worker, worker_cancellation_dispatch<worker_cancellation_target_base>(std::move(retained), operation_id));
}

void post_worker_cancellation(worker_cancellation_target_base* target, std::uint64_t operation_id) noexcept {
    if (target->worker().is_current()) {
        target->dispatch(operation_id);
        return;
    }
    defer_worker_cancellation(target->retain(), operation_id);
}

worker_cancellation_registration_base::~worker_cancellation_registration_base() {
    reset();
}

void worker_cancellation_registration_base::bind(worker_cancellation_target_base* target, std::uint64_t& identity) {
    if (target_ != nullptr) {
        throw std::logic_error("worker cancellation registration is already bound");
    }
    if (target == nullptr) {
        throw std::invalid_argument("worker cancellation registration requires a valid target");
    }
    const auto allocated = target->next_operation_id();
    target_ = target;
    identity_ = &identity;
    id_ = allocated;
    armed_ = false;
    identity = id_;
}

void worker_cancellation_registration_base::bind(worker_cancellation_target_base* target, std::uint64_t& identity, std::uint64_t operation_id) {
    if (target_ != nullptr) {
        throw std::logic_error("worker cancellation registration is already bound");
    }
    if (target == nullptr) {
        throw std::invalid_argument("worker cancellation registration requires a valid target");
    }
    if (!target->worker().is_current()) {
        throw std::logic_error("worker cancellation registration must run on its bound worker");
    }
    if (operation_id == 0) {
        throw std::invalid_argument("worker cancellation operation id must be non-zero");
    }
    target_ = target;
    identity_ = &identity;
    id_ = operation_id;
    armed_ = false;
    identity = id_;
}

void worker_cancellation_registration_base::arm(const stop_token& token) {
    if (target_ == nullptr || armed_) {
        throw std::logic_error("worker cancellation registration cannot be armed");
    }
    armed_ = true;
    if (token.stoppable()) {
        // stop_token delivers an already-requested stop inline and invokes
        // a linked callback at most once. A second stop_requested dispatch
        // would duplicate cancellation and race a foreign queued delivery.
        token.register_callback(registration_, worker_cancellation_post<worker_cancellation_target_base>(target_, id_));
    }
}

void worker_cancellation_registration_base::reset() noexcept {
    registration_.reset();
    if (identity_ != nullptr && *identity_ == id_) {
        *identity_ = 0;
    }
    identity_ = nullptr;
    target_ = nullptr;
    id_ = 0;
    armed_ = false;
}

}  // namespace ruvia::detail
