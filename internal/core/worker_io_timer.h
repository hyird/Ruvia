#pragma once

#include <chrono>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>

#include "ruvia/blocking_pool.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/move_only_function.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"

namespace ruvia::detail {

class retained_io_lease;

// Non-owning worker-bound capability borrowed from a live retained_io_lease.
class retained_io_token final {
public:
    constexpr retained_io_token() noexcept = default;

    [[nodiscard]] constexpr explicit operator bool() const noexcept {
        return dispatcher_ != nullptr;
    }

    [[nodiscard]] constexpr bool valid() const noexcept {
        return dispatcher_ != nullptr;
    }

    [[nodiscard]] bool available() const noexcept;
    [[nodiscard]] worker_ref worker() const noexcept;
    [[nodiscard]] bool schedule_timer(worker_timer_registration& timer, std::chrono::steady_clock::time_point deadline, move_only_function<void(worker_timer_status) noexcept> completion) const;

private:
    friend class retained_io_lease;

    explicit constexpr retained_io_token(worker_dispatcher* dispatcher) noexcept :
        dispatcher_(dispatcher) {}

    worker_dispatcher* dispatcher_{nullptr};
};

// Scoped worker-bound lease that keeps I/O deadlines and retained blocking
// offloads available between admission close and lease release / finalization.
class retained_io_lease final {
public:
    retained_io_lease() noexcept = default;
    explicit retained_io_lease(const worker_ref& worker);
    ~retained_io_lease() noexcept {
        reset();
    }

    retained_io_lease(const retained_io_lease&) = delete;
    retained_io_lease& operator=(const retained_io_lease&) = delete;

    retained_io_lease(retained_io_lease&& other) noexcept :
        dispatcher_(std::exchange(other.dispatcher_, nullptr)) {}

    retained_io_lease& operator=(retained_io_lease&& other) noexcept {
        if (this != &other) {
            auto incoming = std::exchange(other.dispatcher_, nullptr);
            reset();
            dispatcher_ = std::move(incoming);
        }
        return *this;
    }

    void reset() noexcept;

    [[nodiscard]] explicit operator bool() const noexcept {
        return dispatcher_ != nullptr;
    }

    [[nodiscard]] retained_io_token token() const& noexcept RUVIA_LIFETIMEBOUND {
        return retained_io_token(dispatcher_.get());
    }
    retained_io_token token() const&& = delete;

private:
    std::shared_ptr<worker_dispatcher> dispatcher_;
};

// Owner-worker only. Available only while the host retains I/O deadlines.
[[nodiscard]] bool retained_io_available(const worker_ref& worker) noexcept;
[[nodiscard]] bool retained_io_available(retained_io_token token) noexcept;
[[nodiscard]] worker_ref retained_io_worker(retained_io_token token) noexcept;

[[nodiscard]] blocking_admission_result prepare_retained_blocking_admission(
    const worker_ref& worker_value,
    operation_options& options,
    const std::optional<std::weak_ptr<blocking_pool_access::state_type>>& explicit_pool,
    retained_io_token retained_io,
    blocking_state_factory make_state);

template <blocking_callable fn_type>
[[nodiscard]] auto run_blocking_impl(worker_ref worker_value, fn_type fn, operation_options options, retained_io_token retained_io, std::optional<std::weak_ptr<blocking_pool_access::state_type>> explicit_pool = std::nullopt) -> task<blocking_result<std::invoke_result_t<fn_type&>>> {
    using result_type = std::invoke_result_t<fn_type&>;
    using outcome_type = blocking_result<result_type>;
    auto make_state = [&fn](worker_ref bound_worker, operation_deadline deadline, stop_token stop_token_value, blocking_wait_mode wait_mode) -> std::shared_ptr<blocking_offload_state_base> {
        return std::make_shared<blocking_offload_state_impl<fn_type>>(std::move(bound_worker), deadline, std::move(stop_token_value), wait_mode, std::move(fn));
    };
    auto admission = prepare_retained_blocking_admission(
        worker_value,
        options,
        explicit_pool,
        retained_io,
        make_state);
    if (admission.status_ != blocking_status::completed) {
        co_return outcome_type::from_status(admission.status_);
    }

    co_return co_await blocking_offload_wait<result_type>(
        std::static_pointer_cast<blocking_offload_state<result_type>>(std::move(admission.state_)));
}

template <blocking_callable fn_type>
[[nodiscard]] auto run_blocking_impl(retained_io_token retained_io, fn_type fn, operation_options options = {}, std::optional<std::weak_ptr<blocking_pool_access::state_type>> explicit_pool = std::nullopt) -> task<blocking_result<std::invoke_result_t<fn_type&>>> {
    auto worker_value = retained_io_worker(retained_io);
    return run_blocking_impl(std::move(worker_value), std::move(fn), std::move(options), retained_io, std::move(explicit_pool));
}

// A host with peer dependencies may keep I/O deadlines alive between closing
// admission and finalization. Ordinary timers still stop at admission close.
void keep_io_timers_until_finalize(const worker_ref& worker) noexcept;
[[nodiscard]] bool schedule_io_timer(worker_timer_registration& timer, const worker_ref& worker, std::chrono::steady_clock::time_point deadline, move_only_function<void(worker_timer_status) noexcept> completion);
[[nodiscard]] bool schedule_io_timer(worker_timer_registration& timer, retained_io_token retained_io, std::chrono::steady_clock::time_point deadline, move_only_function<void(worker_timer_status) noexcept> completion);

}  // namespace ruvia::detail
