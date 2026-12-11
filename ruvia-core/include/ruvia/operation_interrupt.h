#pragma once

#include <atomic>
#include <chrono>
#include <concepts>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <type_traits>
#include <utility>

#include "ruvia/lifetimebound.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/worker_cancellation.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"

// Interruptible I/O operation primitives: single-operation lane leases,
// parent-linked operation options, and deadline/stop delivery to running
// worker-affine operations.
namespace ruvia {

// A failed claim leaves the lane untouched; the caller supplies its domain error.
class operation_lane_lease final {
public:
    explicit operation_lane_lease(bool& active RUVIA_LIFETIMEBOUND) noexcept :
        active_(active ? nullptr : &active) {
        if (active_ != nullptr) {
            *active_ = true;
        }
    }

    operation_lane_lease(const operation_lane_lease&) = delete;
    operation_lane_lease& operator=(const operation_lane_lease&) = delete;
    operation_lane_lease(operation_lane_lease&& other) noexcept :
        active_(std::exchange(other.active_, nullptr)) {}
    operation_lane_lease& operator=(operation_lane_lease&&) = delete;

    ~operation_lane_lease() noexcept {
        if (active_ != nullptr) {
            *active_ = false;
        }
    }

    [[nodiscard]] explicit operator bool() const noexcept {
        return active_ != nullptr;
    }

private:
    bool* active_;
};

[[nodiscard]] inline operation_lane_lease acquire_operation_lane(bool& active RUVIA_LIFETIMEBOUND, const char* in_progress_message) {
    operation_lane_lease lease(active);
    if (!lease) {
        throw std::logic_error(in_progress_message != nullptr ? in_progress_message : "operation lane is already active");
    }
    return lease;
}

namespace detail {

template <typename t_type>
inline constexpr bool is_linked_operation_task_v = false;

template <typename value_type>
inline constexpr bool is_linked_operation_task_v<task<value_type>> = true;

template <typename result_type, typename start_type>
[[nodiscard]] task<result_type> run_linked_operation(operation_options options, stop_token host_stop, start_type start) {
    const linked_operation_options linked(options, host_stop);
    co_return co_await start(linked.options());
}

}  // namespace detail

template <typename start_type>
concept linked_operation_starter = (!std::is_reference_v<start_type>) && std::move_constructible<start_type> && std::invocable<start_type&, const operation_options&> && detail::is_linked_operation_task_v<std::invoke_result_t<start_type&, const operation_options&>>;

// Starts one operation of a host-bound handle: the handle's own options with
// the host's cancellation linked, never replaced by a user token. When the
// tokens are the same or either side cannot stop, `start` receives one
// directly, without a wrapper coroutine frame or allocation; otherwise a
// wrapper frame owns the link until the operation completes.
template <linked_operation_starter start_type>
[[nodiscard]] std::invoke_result_t<start_type&, const operation_options&> start_linked_operation(const operation_options& options, const stop_token& host_stop, start_type start) {
    if (!host_stop.stoppable() || options.stop_token_ == host_stop) {
        return start(options);
    }
    if (!options.stop_token_.stoppable()) {
        return start(operation_options{.timeout_ = options.timeout_, .stop_token_ = host_stop});
    }
    using result_type = typename std::invoke_result_t<start_type&, const operation_options&>::value_type;
    return detail::run_linked_operation<result_type>(options, host_stop, std::move(start));
}

// The user token when it can stop, otherwise the host's. Alone it decides
// whether a host-bound wait is bounded; as operation input it is complete only
// when make_operation_link() returned null.
[[nodiscard]] inline operation_options bound_operation_options(const operation_options& options, const stop_token& host_stop) noexcept {
    if (options.stop_token_.stoppable() || !host_stop.stoppable()) {
        return options;
    }
    return {.timeout_ = options.timeout_, .stop_token_ = host_stop};
}

// The heap-owned link of a long-lived host-bound resource (stream, transaction)
// that outlives the call creating it; null when one token alone cancels it.
[[nodiscard]] inline std::unique_ptr<const linked_operation_options> make_operation_link(const operation_options& options, const stop_token& host_stop) {
    if (!options.stop_token_.stoppable() || !host_stop.stoppable() || options.stop_token_ == host_stop) {
        return nullptr;
    }
    return std::make_unique<const linked_operation_options>(options, host_stop);
}

class operation_interrupt;

// Routes stop requests to the running operations of one I/O owner on its
// worker. The first operation binds the source to that worker. The owner
// keeps the source at a stable address until all operations have completed.
// Only stoppable operations use the shared target and running list. The
// target is detached on destruction, so a later stop reaches no owner.
class operation_interrupt_source final {
public:
    operation_interrupt_source() noexcept = default;
    operation_interrupt_source(const operation_interrupt_source&) = delete;
    operation_interrupt_source& operator=(const operation_interrupt_source&) = delete;
    operation_interrupt_source(operation_interrupt_source&&) = delete;
    operation_interrupt_source& operator=(operation_interrupt_source&&) = delete;
    ~operation_interrupt_source() {
        if (target_) {
            target_->detach(*this);
        }
    }

    void cancel_operation_by_id(std::uint64_t id) noexcept;

private:
    friend class operation_interrupt;

    static void require_worker(worker_id bound, worker_id current) {
        if (bound != 0 && bound != current) {
            throw std::logic_error("operation interrupt source belongs to another worker");
        }
    }

    // The first caller publishes the identity before accessing worker state,
    // so competing attempts from another worker never touch the target/list.
    std::atomic<worker_id> worker_id_{0};
    std::shared_ptr<worker_cancellation_target<operation_interrupt_source>> target_;
    operation_interrupt* running_{};
};

enum class operation_interrupt_cause : std::uint8_t {
    cancelled,
    timed_out,
    worker_stopping,
};

// The deadline and stop token of one running operation. Both are delivered on
// the operation's worker, where the first records its cause and calls
// `interrupt(target)` once. A stop requested before construction throws
// operation_canceled before anything is armed.
class operation_interrupt final {
public:
    using interrupt_type = void (*)(void*) noexcept;

    operation_interrupt(operation_interrupt_source& source RUVIA_LIFETIMEBOUND, const worker_ref& worker_value RUVIA_LIFETIMEBOUND, const operation_options& options, void* target RUVIA_LIFETIMEBOUND, interrupt_type interrupt, const char* operation_name RUVIA_LIFETIMEBOUND) :
        source_(source),
        target_(target),
        interrupt_(interrupt),
        operation_name_(operation_name) {
        if (!worker_value.is_current()) {
            throw std::logic_error("operation interrupt must be armed on its worker");
        }
        const auto current = worker_value.id();
        auto bound = source_.worker_id_.load(std::memory_order_acquire);
        operation_interrupt_source::require_worker(bound, current);
        if (interrupt_ == nullptr || operation_name_ == nullptr) {
            throw std::invalid_argument("operation interrupt requires a callback and operation name");
        }
        if (options.stop_token_.stop_requested()) {
            throw_cause(operation_interrupt_cause::cancelled, operation_name_);
        }
        std::optional<std::chrono::steady_clock::time_point> deadline;
        if (options.timeout_.has_value()) {
            const auto now = std::chrono::steady_clock::now();
            deadline = options.timeout_->deadline_from(now);
            if (*deadline <= now) {
                throw_cause(operation_interrupt_cause::timed_out, operation_name_);
            }
        }
        if (bound == 0 && !source_.worker_id_.compare_exchange_strong(bound, current, std::memory_order_acq_rel, std::memory_order_acquire)) {
            operation_interrupt_source::require_worker(bound, current);
        }
        const bool stoppable = options.stop_token_.stoppable();
        if (stoppable && !source_.target_) {
            source_.target_ = make_worker_cancellation_target(source_, worker_value);
        }
        if (deadline.has_value()) {
            if (!timer_.schedule(worker_value, *deadline, [this](worker_timer_status outcome) noexcept {
                if (outcome == worker_timer_status::expired) {
                    fire(operation_interrupt_cause::timed_out);
                } else if (outcome == worker_timer_status::cancelled) {
                    fire(operation_interrupt_cause::worker_stopping);
                }
            })) {
                throw_cause(operation_interrupt_cause::worker_stopping, operation_name_);
            }
        }
        if (stoppable) {
            // Linked before arming: a stop requested meanwhile is delivered inline.
            next_ = source_.running_;
            source_.running_ = this;
            try {
                cancellation_.emplace(source_.target_, id_);
                cancellation_->arm(options.stop_token_);
            } catch (...) {
                cancellation_.reset();
                unlink();
                throw;
            }
        }
    }

    template <typename fn_type, fn_type interrupt_fn, typename target_type>
        requires std::is_nothrow_invocable_v<fn_type, target_type&>
    operation_interrupt(
        operation_interrupt_source& source RUVIA_LIFETIMEBOUND,
        const worker_ref& worker_value RUVIA_LIFETIMEBOUND,
        const operation_options& options,
        target_type& target RUVIA_LIFETIMEBOUND,
        std::integral_constant<fn_type, interrupt_fn>,
        const char* operation_name RUVIA_LIFETIMEBOUND) :
        operation_interrupt(
            source,
            worker_value,
            options,
            std::addressof(target),
            [](void* raw) noexcept {
                std::invoke(interrupt_fn, *static_cast<target_type*>(raw));
            },
            operation_name) {}

    template <typename fn_type, fn_type interrupt_fn, typename target_type>
    operation_interrupt(operation_interrupt_source&&, const worker_ref&, const operation_options&, target_type&, std::integral_constant<fn_type, interrupt_fn>, const char*) = delete;
    template <typename fn_type, fn_type interrupt_fn, typename target_type>
    operation_interrupt(operation_interrupt_source&, worker_ref&&, const operation_options&, target_type&, std::integral_constant<fn_type, interrupt_fn>, const char*) = delete;
    template <typename fn_type, fn_type interrupt_fn, typename target_type>
    operation_interrupt(operation_interrupt_source&, const worker_ref&&, const operation_options&, target_type&, std::integral_constant<fn_type, interrupt_fn>, const char*) = delete;
    template <typename fn_type, fn_type interrupt_fn, typename target_type>
        requires(!std::is_lvalue_reference_v<target_type>)
    operation_interrupt(operation_interrupt_source&, const worker_ref&, const operation_options&, target_type&&, std::integral_constant<fn_type, interrupt_fn>, const char*) = delete;

    template <auto interrupt_fn, typename target_type>
        requires std::is_nothrow_invocable_v<decltype(interrupt_fn), target_type&>
    [[nodiscard]] static operation_interrupt bind(
        operation_interrupt_source& source RUVIA_LIFETIMEBOUND,
        const worker_ref& worker_value RUVIA_LIFETIMEBOUND,
        const operation_options& options,
        target_type& target RUVIA_LIFETIMEBOUND,
        const char* operation_name RUVIA_LIFETIMEBOUND) {
        return operation_interrupt(
            source,
            worker_value,
            options,
            std::addressof(target),
            [](void* raw) noexcept {
            std::invoke(interrupt_fn, *static_cast<target_type*>(raw));
        },
            operation_name);
    }

    template <auto interrupt_fn, typename target_type>
    static operation_interrupt bind(operation_interrupt_source&&, const worker_ref&, const operation_options&, target_type&, const char*) = delete;
    template <auto interrupt_fn, typename target_type>
    static operation_interrupt bind(operation_interrupt_source&, worker_ref&&, const operation_options&, target_type&, const char*) = delete;
    template <auto interrupt_fn, typename target_type>
    static operation_interrupt bind(operation_interrupt_source&, const worker_ref&&, const operation_options&, target_type&, const char*) = delete;
    template <auto interrupt_fn, typename target_type>
        requires(!std::is_lvalue_reference_v<target_type>)
    static operation_interrupt bind(operation_interrupt_source&, const worker_ref&, const operation_options&, target_type&&, const char*) = delete;

    operation_interrupt(operation_interrupt_source&&, const worker_ref&, const operation_options&, void*, interrupt_type, const char*) = delete;
    operation_interrupt(operation_interrupt_source&, worker_ref&&, const operation_options&, void*, interrupt_type, const char*) = delete;
    operation_interrupt(operation_interrupt_source&, const worker_ref&&, const operation_options&, void*, interrupt_type, const char*) = delete;
    operation_interrupt(const operation_interrupt&) = delete;
    operation_interrupt& operator=(const operation_interrupt&) = delete;
    operation_interrupt(operation_interrupt&&) = delete;
    operation_interrupt& operator=(operation_interrupt&&) = delete;

    ~operation_interrupt() {
        if (cancellation_.has_value()) {
            // Joins a stop callback before this operation leaves the source.
            cancellation_.reset();
            unlink();
        }
    }

    [[nodiscard]] bool interrupted() const noexcept {
        return cause_.has_value();
    }

    [[nodiscard]] std::optional<operation_interrupt_cause> cause() const noexcept {
        return cause_;
    }

    // Throws std::system_error (timed_out or operation_canceled) once interrupted.
    void throw_if_interrupted() const {
        if (cause_.has_value()) {
            throw_cause(*cause_, operation_name_);
        }
    }

    [[noreturn]] static void throw_cause(operation_interrupt_cause cause, const char* operation_name) {
        throw std::system_error(std::make_error_code(cause == operation_interrupt_cause::timed_out ? std::errc::timed_out : std::errc::operation_canceled), operation_name != nullptr ? operation_name : "operation interrupted");
    }

private:
    friend class operation_interrupt_source;

    void unlink() noexcept {
        for (auto** link = &source_.running_; *link != nullptr; link = &(*link)->next_) {
            if (*link == this) {
                *link = next_;
                return;
            }
        }
    }

    void fire(operation_interrupt_cause cause) noexcept {
        if (cause_.has_value()) {
            return;
        }
        cause_ = cause;
        interrupt_(target_);
    }

    operation_interrupt_source& source_;
    void* target_;
    interrupt_type interrupt_;
    const char* operation_name_;
    std::optional<operation_interrupt_cause> cause_;
    operation_interrupt* next_{};
    std::uint64_t id_{};
    worker_timer_registration timer_;
    // Declared last: its reset joins a pending stop callback first.
    std::optional<worker_cancellation_registration<worker_cancellation_target<operation_interrupt_source>>> cancellation_;
};

inline void operation_interrupt_source::cancel_operation_by_id(std::uint64_t id) noexcept {
    if (id == 0) {
        return;
    }
    for (auto* running = running_; running != nullptr; running = running->next_) {
        if (running->id_ == id) {
            running->fire(operation_interrupt_cause::cancelled);
            return;
        }
    }
}

// One operation made of several interruptible steps: each step runs with the
// time left and the same stop token, and a step's interruption is recognized
// as this operation's own.
class operation_steps final {
public:
    explicit operation_steps(operation_options operation) noexcept :
        deadline_(operation.timeout_),
        stop_(std::move(operation.stop_token_)) {}

    // The time left and the same stop token for the next step; std::nullopt
    // once the deadline has passed.
    [[nodiscard]] std::optional<operation_options> try_next() const noexcept {
        if (deadline_.expired()) {
            return std::nullopt;
        }
        return operation_options{.timeout_ = deadline_.timeout(), .stop_token_ = stop_};
    }

    // Whether this operation's own deadline or stop token accounts for `cause`.
    [[nodiscard]] bool interrupted_by(operation_interrupt_cause cause) const noexcept {
        switch (cause) {
            case operation_interrupt_cause::timed_out:
                return deadline_.expired();
            case operation_interrupt_cause::cancelled:
                return stop_.stop_requested();
            case operation_interrupt_cause::worker_stopping:
                return false;
        }
        return false;
    }

    // Whether `error` is a step interrupted by this operation's deadline or stop token.
    [[nodiscard]] bool interrupted(const std::system_error& error) const noexcept {
        return (error.code() == std::errc::timed_out && interrupted_by(operation_interrupt_cause::timed_out)) || (error.code() == std::errc::operation_canceled && interrupted_by(operation_interrupt_cause::cancelled));
    }

private:
    operation_deadline deadline_;
    stop_token stop_;
};

}  // namespace ruvia
