#pragma once

#include <concepts>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <type_traits>
#include <utility>

#include "ruvia/detail/worker_call.h"
#include "ruvia/function_ref.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/move_only_function.h"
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
    const auto worker = worker_ref::current();
    auto awaiter = start(linked.options()).operator co_await();
    co_await child_completion{awaiter};
    // An unbound completion may arrive on another thread. Retire the child
    // and its borrowed options on the initiating worker, if there was one.
    if (worker.valid()) {
        co_await return_to_owner_worker{worker};
    }
    co_return awaiter.await_resume();
}

}  // namespace detail

template <typename start_type>
concept linked_operation_starter = (!std::is_reference_v<start_type>) && std::move_constructible<start_type> && std::invocable<start_type&, const operation_options&> && detail::is_linked_operation_task_v<std::invoke_result_t<start_type&, const operation_options&>>;

// Starts one operation of a host-bound handle: the handle's own options with
// the host's cancellation linked, never replaced by a user token.
// Even with a single token, the cold child may borrow both the starter
// (a coroutine lambda's closure) and its options until it finishes.
template <linked_operation_starter start_type>
[[nodiscard]] std::invoke_result_t<start_type&, const operation_options&> start_linked_operation(const operation_options& options, const stop_token& host_stop, start_type start) {
    if (detail::is_null_callable(start)) {
        throw std::invalid_argument("linked operation requires a starter");
    }
    using result_type = typename std::invoke_result_t<start_type&, const operation_options&>::value_type;
    // Moving the starter can retire the owner of either borrowed argument.
    auto operation = options;
    auto stop = host_stop;
    return detail::run_linked_operation<result_type>(std::move(operation), std::move(stop), std::move(start));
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
    optional_operation_link& operator=(optional_operation_link&& other) noexcept;

    [[nodiscard]] const operation_options& options() const& noexcept RUVIA_LIFETIMEBOUND {
        return link_ ? link_->options() : inline_options_;
    }
    const operation_options& options() const&& = delete;

private:
    std::unique_ptr<const linked_operation_options> link_;
    operation_options inline_options_;
};

enum class operation_abort_cause : std::uint8_t {
    cancelled,
    timed_out,
    worker_stopping,
};

// The deadline and stop token of one running operation. Both are delivered on
// the operation's worker, where the first records its cause and calls
// `interrupt()` once. Stop observed through the final admission check throws
// operation_canceled without invoking `interrupt()`.
class operation_abort_guard final {
public:
    operation_abort_guard(const worker_ref& worker_value, const operation_options& options, function_ref<void() noexcept> interrupt, const char* operation_name RUVIA_LIFETIMEBOUND);
    operation_abort_guard(const operation_abort_guard&) = delete;
    operation_abort_guard& operator=(const operation_abort_guard&) = delete;
    operation_abort_guard(operation_abort_guard&&) = delete;
    operation_abort_guard& operator=(operation_abort_guard&&) = delete;

    [[nodiscard]] bool interrupted() const noexcept {
        return cause_.has_value();
    }

    [[nodiscard]] std::optional<operation_abort_cause> cause() const noexcept {
        return cause_;
    }

    void throw_if_interrupted() const;

    [[noreturn]] static void throw_cause(operation_abort_cause cause, const char* operation_name);

private:
    void cancel() const noexcept {
        fire(operation_abort_cause::cancelled);
    }
    void fire(operation_abort_cause cause) const noexcept;

    function_ref<void() noexcept> interrupt_;
    const char* operation_name_;
    mutable std::optional<operation_abort_cause> cause_;
    worker_timer_registration timer_;
    // Withdraw pending stops before retiring the timer and its target.
    worker_cancellation_registration cancellation_;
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
