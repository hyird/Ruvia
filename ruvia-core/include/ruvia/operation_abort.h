#pragma once

#include <atomic>
#include <concepts>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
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

// Interruptible I/O operation primitives: parent-linked operation options, and
// deadline/stop delivery to running worker-affine operations.
namespace ruvia {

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
// the host's cancellation linked, never replaced by a user token.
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

// Movable owner of a long-lived host-bound operation's effective options.
// Allocates a linked_operation_options only when both the user and host tokens
// are distinct and stoppable; otherwise stores the single effective token inline.
class optional_operation_link final {
public:
    optional_operation_link() noexcept = default;
    optional_operation_link(const operation_options& options, const stop_token& host_stop);

    optional_operation_link(const optional_operation_link&) = delete;
    optional_operation_link& operator=(const optional_operation_link&) = delete;
    optional_operation_link(optional_operation_link&&) noexcept = default;
    optional_operation_link& operator=(optional_operation_link&&) noexcept = default;

    [[nodiscard]] const operation_options& options() const& noexcept RUVIA_LIFETIMEBOUND {
        return link_ ? link_->options() : inline_options_;
    }
    const operation_options& options() const&& = delete;

private:
    std::unique_ptr<const linked_operation_options> link_;
    operation_options inline_options_;
};

class operation_abort_guard;

// Routes stop requests to the running operations of one I/O owner on its
// worker. The owner must keep the source alive until all guards have been
// destroyed (destroying with active guards terminates).
class operation_abort_source final {
public:
    operation_abort_source() noexcept = default;
    operation_abort_source(const operation_abort_source&) = delete;
    operation_abort_source& operator=(const operation_abort_source&) = delete;
    operation_abort_source(operation_abort_source&&) = delete;
    operation_abort_source& operator=(operation_abort_source&&) = delete;
    ~operation_abort_source();

    void cancel_operation_by_id(std::uint64_t id) noexcept;

private:
    friend class operation_abort_guard;

    static void require_worker(worker_id bound, worker_id current);

    std::atomic<worker_id> worker_id_{0};
    std::shared_ptr<worker_cancellation_target<operation_abort_source>> target_;
    operation_abort_guard* running_{};
};

enum class operation_abort_cause : std::uint8_t {
    cancelled,
    timed_out,
    worker_stopping,
};

// The deadline and stop token of one running operation. Both are delivered on
// the operation's worker, where the first records its cause and calls
// `interrupt(target)` once. Any stop requested before or during construction
// throws operation_canceled without invoking `interrupt(target)`.
class operation_abort_guard final {
public:
    using interrupt_type = void (*)(void*) noexcept;

    operation_abort_guard(operation_abort_source& source RUVIA_LIFETIMEBOUND, const worker_ref& worker_value, const operation_options& options, void* target RUVIA_LIFETIMEBOUND, interrupt_type interrupt, const char* operation_name RUVIA_LIFETIMEBOUND);

    template <auto interrupt_fn, typename target_type>
        requires std::is_nothrow_invocable_v<decltype(interrupt_fn), target_type&>
    [[nodiscard]] static operation_abort_guard bind(
        operation_abort_source& source RUVIA_LIFETIMEBOUND,
        const worker_ref& worker_value,
        const operation_options& options,
        target_type& target RUVIA_LIFETIMEBOUND,
        const char* operation_name RUVIA_LIFETIMEBOUND) {
        return operation_abort_guard(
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
    static operation_abort_guard bind(operation_abort_source&&, const worker_ref&, const operation_options&, target_type&, const char*) = delete;
    template <auto interrupt_fn, typename target_type>
        requires(!std::is_lvalue_reference_v<target_type>)
    static operation_abort_guard bind(operation_abort_source&, const worker_ref&, const operation_options&, target_type&&, const char*) = delete;

    operation_abort_guard(operation_abort_source&&, const worker_ref&, const operation_options&, void*, interrupt_type, const char*) = delete;
    operation_abort_guard(const operation_abort_guard&) = delete;
    operation_abort_guard& operator=(const operation_abort_guard&) = delete;
    operation_abort_guard(operation_abort_guard&&) = delete;
    operation_abort_guard& operator=(operation_abort_guard&&) = delete;

    ~operation_abort_guard();

    [[nodiscard]] bool interrupted() const noexcept {
        return cause_.has_value();
    }

    [[nodiscard]] std::optional<operation_abort_cause> cause() const noexcept {
        return cause_;
    }

    void throw_if_interrupted() const;

    [[noreturn]] static void throw_cause(operation_abort_cause cause, const char* operation_name);

private:
    friend class operation_abort_source;

    void unlink() noexcept;
    void fire(operation_abort_cause cause) noexcept;

    operation_abort_source& source_;
    void* target_;
    interrupt_type interrupt_;
    const char* operation_name_;
    std::optional<operation_abort_cause> cause_;
    operation_abort_guard* next_{};
    std::uint64_t id_{};
    bool arming_{false};
    worker_timer_registration timer_;
    worker_cancellation_registration<worker_cancellation_target<operation_abort_source>> cancellation_;
};

// One operation made of several interruptible steps: each step runs with the
// time left and the same stop token, and a step's interruption is recognized
// as this operation's own.
class operation_steps final {
public:
    explicit operation_steps(operation_options operation) noexcept :
        deadline_(operation.timeout_),
        stop_(std::move(operation.stop_token_)) {}

    [[nodiscard]] std::optional<operation_options> try_next() const noexcept;
    [[nodiscard]] bool interrupted_by(operation_abort_cause cause) const noexcept;
    [[nodiscard]] bool interrupted(const std::system_error& error) const noexcept;

private:
    operation_deadline deadline_;
    stop_token stop_;
};

}  // namespace ruvia
