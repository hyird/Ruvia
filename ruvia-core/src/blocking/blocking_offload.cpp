#include <coroutine>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>

#include "ruvia/blocking_pool.h"
#include "ruvia/detail/worker_io_timer.h"
#include "ruvia/move_only_function.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_wait.h"

namespace ruvia {

namespace {

[[nodiscard]] const char* blocking_status_message(blocking_status status) noexcept {
    switch (status) {
        case blocking_status::completed:
            return "completed";
        case blocking_status::failed:
            return "blocking operation failed";
        case blocking_status::queue_full:
            return "blocking pool queue is full";
        case blocking_status::pool_stopped:
            return "blocking pool is stopped";
        case blocking_status::worker_stopping:
            return "worker is stopping";
        case blocking_status::cancelled:
            return "blocking operation was cancelled";
        case blocking_status::timed_out:
            return "blocking operation timed out";
        case blocking_status::unavailable:
            return "worker has no blocking pool";
        case blocking_status::moved_from:
            return "blocking result has been moved from";
    }
    return "unknown";
}

}  // namespace

std::string_view describe_blocking_status(blocking_status status) noexcept {
    return blocking_status_message(status);
}

// Only blocking_result::value() constructs this, after ruling out completed.
blocking_operation_rejected::blocking_operation_rejected(blocking_status status) :
    std::runtime_error(blocking_status_message(status)),
    status_(status) {}

namespace detail {

static_assert(!std::is_polymorphic_v<blocking_offload_state_base>);
static_assert(!std::is_polymorphic_v<blocking_offload_wait_base>);

blocking_offload_state_base::blocking_offload_state_base(worker_ref worker_value, operation_deadline deadline, stop_token stop_token_value, blocking_wait_mode mode, const blocking_offload_ops* ops) noexcept :
    worker_(std::move(worker_value)),
    deadline_(deadline),
    stop_token_(std::move(stop_token_value)),
    ops_(ops),
    mode_(mode) {}

blocking_offload_state_base::~blocking_offload_state_base() noexcept = default;

operation_options blocking_offload_state_base::wait_options() const noexcept {
    return {.timeout_ = deadline_.timeout(), .stop_token_ = stop_token_};
}

void blocking_offload_state_base::worker_stopping() noexcept {
    blocking_offload_wait_base* wake = nullptr;
    {
        const std::lock_guard lock(mutex_);
        if (phase_ != blocking_offload_phase::pending &&
            !(phase_ == blocking_offload_phase::running && mode_ != blocking_wait_mode::join)) {
            return;
        }
        wake = finish_without_payload_locked(blocking_offload_phase::worker_stopping, blocking_status::worker_stopping);
    }
    if (wake != nullptr) {
        wake->wake();
    }
}

bool blocking_offload_state_base::try_start() noexcept {
    blocking_offload_wait_base* wake = nullptr;
    {
        const std::lock_guard lock(mutex_);
        if (phase_ != blocking_offload_phase::pending) {
            return false;
        }
        if (!worker_accepts_locked()) {
            wake = finish_without_payload_locked(blocking_offload_phase::worker_stopping, blocking_status::worker_stopping);
        } else if (stop_token_.stop_requested()) {
            wake = finish_without_payload_locked(blocking_offload_phase::cancelled, blocking_status::cancelled);
        } else if (deadline_.expired()) {
            wake = finish_without_payload_locked(blocking_offload_phase::timed_out, blocking_status::timed_out);
        } else {
            phase_ = blocking_offload_phase::running;
            return true;
        }
    }
    if (wake != nullptr) {
        wake->wake();
    }
    return false;
}

bool blocking_offload_state_base::register_shutdown(const std::shared_ptr<blocking_offload_state_base>& state) {
    return state->worker_.register_shutdown(state, &blocking_offload_state_base::shutdown_registration_);
}

bool blocking_offload_state_base::begin_publish() noexcept {
    blocking_offload_wait_base* wake = nullptr;
    bool can_publish = false;
    {
        const std::lock_guard lock(mutex_);
        can_publish = can_publish_locked(wake);
    }
    if (wake != nullptr) {
        wake->wake();
    }
    return can_publish;
}

bool blocking_offload_state_base::commit_publish() noexcept {
    blocking_offload_wait_base* wake = nullptr;
    bool committed = false;
    {
        const std::lock_guard lock(mutex_);
        if (can_publish_locked(wake)) {
            committed = true;
            if (waiter_ != nullptr) {
                phase_ = blocking_offload_phase::consumed;
                auto* const waiter = std::exchange(waiter_, nullptr);
                wake = waiter->complete_result(blocking_status::completed) ? waiter : nullptr;
            } else {
                phase_ = blocking_offload_phase::ready;
            }
        }
    }
    if (wake != nullptr) {
        wake->wake();
    }
    return committed;
}

bool blocking_offload_state_base::worker_accepts_locked() const noexcept {
    return mode_ == blocking_wait_mode::retained_io || worker_.accepting();
}

bool blocking_offload_state_base::mandatory_drain_locked() const noexcept {
    return mode_ == blocking_wait_mode::join && phase_ == blocking_offload_phase::running;
}

blocking_offload_wait_base* blocking_offload_state_base::finish_without_payload_locked(blocking_offload_phase next_phase, blocking_status outcome) noexcept {
    phase_ = next_phase;
    if (auto* const waiter = std::exchange(waiter_, nullptr)) {
        return waiter->complete_result(outcome) ? waiter : nullptr;
    }
    return nullptr;
}

bool blocking_offload_state_base::can_publish_locked(blocking_offload_wait_base*& wake) noexcept {
    if (phase_ != blocking_offload_phase::running && phase_ != blocking_offload_phase::pending) {
        return false;
    }
    if (mode_ == blocking_wait_mode::join && phase_ == blocking_offload_phase::running) {
        return true;
    }
    if (!worker_accepts_locked()) {
        wake = finish_without_payload_locked(blocking_offload_phase::worker_stopping, blocking_status::worker_stopping);
        return false;
    }
    if (stop_token_.stop_requested()) {
        wake = finish_without_payload_locked(blocking_offload_phase::cancelled, blocking_status::cancelled);
        return false;
    }
    if (deadline_.expired()) {
        wake = finish_without_payload_locked(blocking_offload_phase::timed_out, blocking_status::timed_out);
        return false;
    }
    return true;
}

blocking_offload_wait_base::blocking_offload_wait_base(std::shared_ptr<blocking_offload_state_base> state_value) noexcept :
    state_(std::move(state_value)),
    wait_(state_->wait_options()) {}

blocking_offload_wait_base::~blocking_offload_wait_base() noexcept = default;

bool blocking_offload_wait_base::teardown_unsettled() noexcept {
    if (settled_) {
        return false;
    }
    wait_.reset_stop();
    if (!state_) {
        return false;
    }
    bool discard_payload = false;
    {
        const std::lock_guard lock(state_->mutex_);
        if (wait_.completion().unconsumed_after_suspend()) {
            std::terminate();
        }
        if (state_->waiter_ == this) {
            state_->waiter_ = nullptr;
            if (state_->phase_ == blocking_offload_phase::pending) {
                state_->phase_ = blocking_offload_phase::abandoned;
            }
        }
        if (const auto ready = wait_.completion().take_ready_before_suspend(); ready && *ready == blocking_status::completed) {
            discard_payload = true;
        }
    }
    wait_.cancel_deadline();
    settled_ = true;
    return discard_payload;
}

bool blocking_offload_wait_base::await_ready() {
    wait_.bounds().start(state_->worker(), "blocking work must be awaited on its bound worker");
    const std::lock_guard lock(state_->mutex_);
    switch (state_->phase_) {
        case blocking_offload_phase::ready:
            state_->phase_ = blocking_offload_phase::consumed;
            (void)complete_result(blocking_status::completed);
            return true;
        case blocking_offload_phase::cancelled:
            (void)complete_result(blocking_status::cancelled);
            return true;
        case blocking_offload_phase::timed_out:
            (void)complete_result(blocking_status::timed_out);
            return true;
        case blocking_offload_phase::worker_stopping:
            (void)complete_result(blocking_status::worker_stopping);
            return true;
        case blocking_offload_phase::consumed:
        case blocking_offload_phase::abandoned:
            std::terminate();
        case blocking_offload_phase::pending:
        case blocking_offload_phase::running:
            break;
    }
    const bool mandatory_drain = state_->mandatory_drain_locked();
    if (!mandatory_drain) {
        if (const auto ended = wait_.bounds().ended()) {
            const auto status = *ended == wait_status::cancelled ? blocking_status::cancelled : blocking_status::timed_out;
            const auto phase = *ended == wait_status::cancelled ? blocking_offload_phase::cancelled : blocking_offload_phase::timed_out;
            state_->phase_ = phase;
            (void)complete_result(status);
            return true;
        }
    }
    arm_bounds_ = !mandatory_drain;
    state_->waiter_ = this;
    return false;
}

bool blocking_offload_wait_base::await_suspend(std::coroutine_handle<> continuation) {
    const auto arm_mode = !arm_bounds_
        ? bounded_wait_arm_mode::none
        : (state_->mode_ == blocking_wait_mode::retained_io ? bounded_wait_arm_mode::retained_io : bounded_wait_arm_mode::regular);
    return suspend_bounded_wait<blocking_offload_wait_base, &blocking_offload_wait_base::on_end>(
        wait_,
        *this,
        continuation,
        arm_mode,
        [this](std::coroutine_handle<> handle) -> bool {
        auto failure = std::current_exception();
        const std::lock_guard lock(state_->mutex_);
        if (state_->mode_ == blocking_wait_mode::join && state_->phase_ != blocking_offload_phase::pending) {
            // Already claimed by a pool thread: transition this waiter
            // into mandatory-drain mode and rethrow after drain finishes.
            infra_failure_ = std::move(failure);
            return wait_.completion().suspend(handle);
        }
        if (state_->waiter_ == this) {
            state_->waiter_ = nullptr;
            state_->phase_ = blocking_offload_phase::abandoned;
            throw;
        }
        return wait_.completion().suspend(handle);
    },
        [this](bool armed, auto&& suspend_here) noexcept -> bool {
        const std::lock_guard lock(state_->mutex_);
        if (!armed && state_->waiter_ == this && !state_->mandatory_drain_locked()) {
            state_->waiter_ = nullptr;
            state_->phase_ = blocking_offload_phase::worker_stopping;
            (void)complete_result(blocking_status::worker_stopping);
        }
        const bool still_bounded = state_->waiter_ == this && !state_->mandatory_drain_locked();
        suspend_here();
        return still_bounded;
    });
}

blocking_status blocking_offload_wait_base::prepare_resume() {
    wait_.reset_stop();
    const auto outcome = wait_.completion().take_value();
    if (outcome != blocking_status::completed) {
        settled_ = true;
        if (infra_failure_) {
            std::rethrow_exception(infra_failure_);
        }
    }
    return outcome;
}

void blocking_offload_wait_base::rethrow_infra_failure() {
    settled_ = true;
    std::rethrow_exception(infra_failure_);
}

bool blocking_offload_wait_base::complete_result(blocking_status status) noexcept {
    return wait_.completion().complete(std::move(status));
}

void blocking_offload_wait_base::wake() noexcept {
    wait_.wake(state_->worker());
}

void blocking_offload_wait_base::on_end(wait_status status) noexcept {
    blocking_offload_wait_base* wake_target = nullptr;
    {
        const std::lock_guard lock(state_->mutex_);
        if (state_->waiter_ != this || state_->mandatory_drain_locked()) {
            return;
        }
        const auto outcome = status == wait_status::cancelled
            ? blocking_status::cancelled
            : (status == wait_status::timed_out ? blocking_status::timed_out : blocking_status::worker_stopping);
        const auto next_phase = status == wait_status::cancelled
            ? blocking_offload_phase::cancelled
            : (status == wait_status::timed_out ? blocking_offload_phase::timed_out : blocking_offload_phase::worker_stopping);
        wake_target = state_->finish_without_payload_locked(next_phase, outcome);
    }
    if (wake_target != nullptr) {
        wake_target->wake();
    }
}

namespace {

[[nodiscard]] blocking_admission_result prepare_blocking_admission_impl(
    const worker_ref& worker_value,
    operation_options& options,
    blocking_wait_mode mode,
    const std::optional<std::weak_ptr<blocking_pool_access::state_type>>& explicit_pool,
    const retained_io_token* retained_io,
    blocking_state_factory make_state) {
    const auto reject = [](blocking_status status) noexcept -> blocking_admission_result {
        return {.state_ = {}, .status_ = status};
    };
    const operation_deadline deadline(options.timeout_);

    // Every outcome the wait would decide without the callable is decided
    // first, so a misplaced, cancelled, or expired call never occupies a pool
    // thread or queue slot for a result nobody receives.
    if (!worker_value.is_current()) {
        throw std::logic_error("blocking work must be awaited on its bound worker");
    }
    // Only an omitted pool selects the worker's pool. Expiry is a stopped
    // explicit destination, not permission to post elsewhere.
    auto* const bound_pool = explicit_pool ? nullptr : worker_value.blocking_pool();
    if (!explicit_pool && bound_pool == nullptr) {
        return reject(blocking_status::unavailable);
    }
    if (options.stop_token_.stop_requested()) {
        return reject(blocking_status::cancelled);
    }
    if (deadline.expired()) {
        return reject(blocking_status::timed_out);
    }
    const bool retain_io = mode == blocking_wait_mode::retained_io;
    if (retained_io != nullptr) {
        if (!retained_io_available(*retained_io) || retained_io_worker(*retained_io).id() != worker_value.id() || !deadline.deadline()) {
            return reject(blocking_status::worker_stopping);
        }
    } else if (retain_io) {
        if (!deadline.deadline() || !retained_io_available(worker_value)) {
            return reject(blocking_status::worker_stopping);
        }
    } else if (!worker_value.accepting()) {
        return reject(blocking_status::worker_stopping);
    }

    auto pool = explicit_pool ? explicit_pool->lock() : blocking_pool_access::state(*bound_pool);
    if (!pool) {
        return reject(blocking_status::pool_stopped);
    }

    // Reserve pool capacity before allocating exchange/shutdown state so a
    // saturated or stopped pool pays zero heap allocations or hook locks.
    std::shared_ptr<blocking_offload_state_base> state;
    bool worker_stopped_during_admission = false;
    auto prepare = [&worker_value, deadline, &options, mode, retain_io, make_state, &state, &worker_stopped_during_admission]() -> move_only_function<void()> {
        auto candidate = make_state(worker_value, deadline, std::move(options.stop_token_), mode);
        if (!retain_io && !blocking_offload_state_base::register_shutdown(candidate)) {
            worker_stopped_during_admission = true;
            return {};
        }
        state = candidate;
        return function_access::make<void(), blocking_job>(std::move(candidate));
    };
    const auto posted = blocking_pool_access::post_factory(std::move(pool), prepare);
    if (worker_stopped_during_admission) {
        return reject(blocking_status::worker_stopping);
    }
    if (posted != post_status::accepted) {
        return reject(posted == post_status::queue_full ? blocking_status::queue_full : blocking_status::pool_stopped);
    }
    return {.state_ = std::move(state), .status_ = blocking_status::completed};
}

}  // namespace

blocking_admission_result prepare_blocking_admission(
    const worker_ref& worker_value,
    operation_options& options,
    blocking_wait_mode mode,
    const std::optional<std::weak_ptr<blocking_pool_access::state_type>>& explicit_pool,
    blocking_state_factory make_state) {
    return prepare_blocking_admission_impl(worker_value, options, mode, explicit_pool, nullptr, make_state);
}

blocking_admission_result prepare_retained_blocking_admission(
    const worker_ref& worker_value,
    operation_options& options,
    const std::optional<std::weak_ptr<blocking_pool_access::state_type>>& explicit_pool,
    retained_io_token retained_io,
    blocking_state_factory make_state) {
    return prepare_blocking_admission_impl(worker_value, options, blocking_wait_mode::retained_io, explicit_pool, &retained_io, make_state);
}

}  // namespace detail

}  // namespace ruvia
