#pragma once

// Offloading blocking work off worker threads onto a fixed-size thread pool.
// Callables run on a foreign thread (must own all state, never touch worker
// state, and must not synchronously wait on the same pool).

#include <concepts>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

#include "ruvia/blocking_pool_options.h"
#include "ruvia/delivery_result.h"
#include "ruvia/function_ref.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/move_only_function.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/suspend_race.h"
#include "ruvia/task.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"
#include "ruvia/worker_wait.h"

namespace ruvia {

template <typename t_type>
concept blocking_result_value = std::is_void_v<t_type> || (std::is_object_v<t_type> && !std::is_const_v<t_type> && !std::is_volatile_v<t_type> && std::move_constructible<t_type>);

template <blocking_result_value t_type>
class blocking_result;

namespace detail {
struct blocking_pool_access;

template <typename t_type>
struct blocking_payload;

template <blocking_result_value t_type>
[[nodiscard]] blocking_result<t_type> completed_blocking_result(blocking_payload<t_type>&& payload_value);
}  // namespace detail

struct blocking_pool_stats final {
    std::size_t queued_{0};
    std::size_t running_{0};
    std::uint64_t completed_{0};
    // Refused because no thread and no queue slot were free.
    std::uint64_t rejected_{0};
    // Dropped or rejected because the pool was stopping.
    std::uint64_t discarded_{0};
};

// Fixed threads, bounded queue. Construction starts the threads; join() and
// destruction stop accepting, discard queued tasks, and join all threads.
// Self-join from a pool thread, reserved post, or bound worker throws
// std::logic_error (destruction terminates).
class blocking_pool final {
public:
    explicit blocking_pool(blocking_pool_options options = {});
    ~blocking_pool();

    blocking_pool(const blocking_pool&) = delete;
    blocking_pool& operator=(const blocking_pool&) = delete;
    blocking_pool(blocking_pool&&) = delete;
    blocking_pool& operator=(blocking_pool&&) = delete;

    [[nodiscard]] std::size_t thread_count() const noexcept;
    [[nodiscard]] std::size_t queue_capacity() const noexcept;
    [[nodiscard]] blocking_pool_stats stats() const noexcept;

    // Thread-safe. Reserves admission before moving work; rejection returns
    // work untouched. Callable moves/destruction may reenter stats/post/stop.
    [[nodiscard]] post_result<> post(move_only_function<void()> work);

    // Idempotent, thread-safe. Discards queued tasks; running tasks finish.
    void request_stop() noexcept;
    // Stops and joins threads; throws std::logic_error on self-join contexts.
    void join();

private:
    friend struct detail::blocking_pool_access;

    struct impl_type;
    std::shared_ptr<impl_type> impl_;
};

enum class blocking_status : std::uint8_t {
    // Execution and result delivery both succeeded.
    completed,
    // Execution or result delivery raised an exception.
    failed,
    // The pool's queue was full. The callable never ran.
    queue_full,
    // The pool was stopped before a thread picked the task up. Never ran.
    pool_stopped,
    // The worker stopped while the task was outstanding, so there is nobody
    // left to deliver a result to. The callable may or may not have run; its
    // result, if any, was discarded on the pool thread.
    worker_stopping,
    // The caller's stop token fired first. The callable may still be running;
    // its eventual result is discarded just like a timed-out result.
    cancelled,
    // The caller stopped waiting first. The callable keeps running -- a
    // blocking call cannot be interrupted -- and its result is discarded when
    // it finishes. This releases the caller's request, not the pool thread.
    timed_out,
    // The worker's event loop was given no blocking pool. The callable never ran.
    unavailable,
};

[[nodiscard]] std::string_view describe_blocking_status(blocking_status status) noexcept;

// Thrown when a blocking operation produced no result of its own: the pool
// refused it or the worker went away. A callable's own exception is rethrown
// unchanged instead -- it is the operation's result.
class blocking_operation_rejected final : public std::runtime_error {
public:
    [[nodiscard]] blocking_status status() const noexcept {
        return status_;
    }

private:
    template <blocking_result_value>
    friend class blocking_result;

    explicit blocking_operation_rejected(blocking_status status);

    blocking_status status_;
};

namespace detail {

template <typename t_type>
struct blocking_payload final {
    using value_storage_type = std::conditional_t<std::is_void_v<t_type>, std::monostate, t_type>;
    // Index 0: completed value (or std::monostate for void);
    // index 1: failed non-null exception_ptr;
    // index 2: rejection blocking_status (never completed or failed).
    using outcome_type = std::variant<value_storage_type, std::exception_ptr, blocking_status>;

    blocking_payload() noexcept = default;

    template <std::size_t index, typename... args_type>
    explicit blocking_payload(std::in_place_index_t<index>, args_type&&... args) noexcept(std::is_nothrow_constructible_v<outcome_type, std::in_place_index_t<index>, args_type&&...>) :
        outcome_(std::in_place_index<index>, std::forward<args_type>(args)...) {}

    outcome_type outcome_{std::in_place_index<2>, blocking_status::pool_stopped};
};

enum class blocking_wait_mode : std::uint8_t {
    detach,
    join,
    retained_io,
};

enum class blocking_offload_phase : std::uint8_t {
    pending,
    running,
    ready,
    consumed,
    cancelled,
    timed_out,
    worker_stopping,
    abandoned,
};

class blocking_offload_state_base;
class blocking_offload_wait_base;

struct blocking_offload_ops final {
    void (*run_)(blocking_offload_state_base&) noexcept;
    void (*discard_)(blocking_offload_state_base&) noexcept;
};

// Dedicated single-waiter offload exchange without one_shot virtual close hooks
// or double-wait arming. Once a joined offload enters `running`, timeout,
// cancellation, and worker stop leave the waiter attached in mandatory-drain
// mode until the pool thread destroys its captures and publishes the outcome.
class blocking_offload_state_base {
public:
    blocking_offload_state_base(const blocking_offload_state_base&) = delete;
    blocking_offload_state_base& operator=(const blocking_offload_state_base&) = delete;

    [[nodiscard]] const worker_ref& worker() const noexcept {
        return worker_;
    }

    void worker_stopping() noexcept;
    [[nodiscard]] bool try_start() noexcept;
    [[nodiscard]] static bool register_shutdown(const std::shared_ptr<blocking_offload_state_base>& state);

    void run_queued() noexcept {
        ops_->run_(*this);
    }
    void discard_queued() noexcept {
        ops_->discard_(*this);
    }

protected:
    blocking_offload_state_base(worker_ref worker_value, operation_deadline deadline, stop_token stop_token_value, blocking_wait_mode mode, const blocking_offload_ops* ops) noexcept;
    ~blocking_offload_state_base() noexcept;

    [[nodiscard]] bool begin_publish() noexcept;
    [[nodiscard]] bool commit_publish() noexcept;

private:
    friend class blocking_offload_wait_base;

    [[nodiscard]] operation_options wait_options() const noexcept;
    [[nodiscard]] bool worker_accepts_locked() const noexcept;
    [[nodiscard]] bool mandatory_drain_locked() const noexcept;
    [[nodiscard]] blocking_offload_wait_base* finish_without_payload_locked(blocking_offload_phase next_phase, blocking_status outcome) noexcept;
    [[nodiscard]] bool can_publish_locked(blocking_offload_wait_base*& wake) noexcept;

    // First member: unlinks from the worker registry after every other member
    // (including derived payload and callable storage) is gone.
    worker_shutdown_registration shutdown_registration_;
    worker_ref worker_;
    const operation_deadline deadline_;
    const stop_token stop_token_;
    const blocking_offload_ops* const ops_;
    const blocking_wait_mode mode_;
    std::mutex mutex_;
    blocking_offload_phase phase_{blocking_offload_phase::pending};
    blocking_offload_wait_base* waiter_{nullptr};
};

template <typename t_type>
struct blocking_offload_state : blocking_offload_state_base {
    blocking_offload_state(worker_ref worker_value, operation_deadline deadline, stop_token stop_token_value, blocking_wait_mode mode, const blocking_offload_ops* ops) noexcept :
        blocking_offload_state_base(std::move(worker_value), deadline, std::move(stop_token_value), mode, ops) {}

    void publish_payload(blocking_payload<t_type>&& payload_value) noexcept {
        if (!begin_publish()) {
            return;
        }
        try {
            payload_.emplace(std::move(payload_value));
        } catch (...) {
            payload_.emplace(std::in_place_index<1>, std::current_exception());
        }
        if (!commit_publish()) {
            payload_.reset();
        }
    }

    std::optional<blocking_payload<t_type>> payload_;

protected:
    ~blocking_offload_state() noexcept = default;
};

template <typename fn_type>
struct blocking_offload_state_impl final : blocking_offload_state<std::invoke_result_t<fn_type&>> {
    using result_type = std::invoke_result_t<fn_type&>;
    using base_type = blocking_offload_state<result_type>;

    blocking_offload_state_impl(worker_ref worker_value, operation_deadline deadline, stop_token stop_token_value, blocking_wait_mode mode, fn_type&& fn) noexcept(std::is_nothrow_move_constructible_v<fn_type>) :
        base_type(std::move(worker_value), deadline, std::move(stop_token_value), mode, &ops),
        call_(std::in_place, std::move(fn)) {}

    static void run_entry(blocking_offload_state_base& base) noexcept {
        auto& self = static_cast<blocking_offload_state_impl&>(base);
        if (!self.try_start()) {
            self.call_.reset();
            return;
        }
        blocking_payload<result_type> payload_value;
        try {
            if constexpr (std::is_void_v<result_type>) {
                (*self.call_)();
                payload_value.outcome_.template emplace<0>();
            } else {
                payload_value.outcome_.template emplace<0>((*self.call_)());
            }
        } catch (...) {
            payload_value.outcome_.template emplace<1>(std::current_exception());
        }
        self.call_.reset();
        self.publish_payload(std::move(payload_value));
    }

    static void discard_entry(blocking_offload_state_base& base) noexcept {
        auto& self = static_cast<blocking_offload_state_impl&>(base);
        self.call_.reset();
        self.publish_payload(blocking_payload<result_type>(std::in_place_index<2>, blocking_status::pool_stopped));
    }

    static constexpr blocking_offload_ops ops{
        .run_ = &run_entry,
        .discard_ = &discard_entry,
    };

    std::optional<fn_type> call_;
};

// Non-template 16-byte queue handle that always fits inside move_only_function's
// inline buffer, eliminating a separate heap allocation for each queued offload.
class blocking_job final {
public:
    explicit blocking_job(std::shared_ptr<blocking_offload_state_base> state) noexcept :
        state_(std::move(state)) {}

    blocking_job(const blocking_job&) = delete;
    blocking_job& operator=(const blocking_job&) = delete;
    blocking_job(blocking_job&&) noexcept = default;
    blocking_job& operator=(blocking_job&&) = delete;

    ~blocking_job() {
        // A discarded queue entry still owes its waiter a result. Retire all
        // captures before publication, just as on the invocation path.
        if (auto state = std::exchange(state_, nullptr)) {
            state->discard_queued();
        }
    }

    void operator()() noexcept {
        if (auto state = std::exchange(state_, nullptr)) {
            state->run_queued();
        }
    }

private:
    std::shared_ptr<blocking_offload_state_base> state_;
};

static_assert(sizeof(blocking_job) == sizeof(std::shared_ptr<blocking_offload_state_base>));
static_assert(move_only_function_fits_inline<blocking_job>);

}  // namespace detail

// A blocking operation's value, exception, or rejection before execution.
// The outcome category is fixed after construction and status() remains
// noexcept even after moving or take_value(). Consuming a result sets
// valid() / has_value() to false and leaves value() / take_value() throwing
// std::logic_error.
template <blocking_result_value t_type>
class blocking_result final {
public:
    blocking_result(const blocking_result&) = delete;
    blocking_result& operator=(const blocking_result&) = delete;
    blocking_result(blocking_result&& other) noexcept(std::is_void_v<t_type> || std::is_nothrow_move_constructible_v<t_type>) :
        status_(other.status_),
        consumed_(std::exchange(other.consumed_, true)),
        payload_(std::move(other.payload_)) {}
    blocking_result& operator=(blocking_result&&) = delete;

    [[nodiscard]] bool valid() const noexcept {
        return !consumed_;
    }

    [[nodiscard]] blocking_status status() const noexcept {
        return status_;
    }

    // True when execution and result delivery both completed without error.
    [[nodiscard]] bool completed() const noexcept {
        return status_ == blocking_status::completed;
    }

    [[nodiscard]] bool has_value() const noexcept {
        return !consumed_ && status_ == blocking_status::completed;
    }

    [[nodiscard]] bool ok() const noexcept {
        return completed();
    }

    // Execution or result delivery failed; value() rethrows the exception.
    [[nodiscard]] bool failed() const noexcept {
        return status_ == blocking_status::failed;
    }

    [[nodiscard]] std::exception_ptr error() const noexcept {
        if (consumed_) {
            return {};
        }
        if (const auto* const err = std::get_if<1>(&payload_.outcome_)) {
            return *err;
        }
        return {};
    }

    // Rethrows the stored error, or throws blocking_operation_rejected if the
    // operation was rejected.
    template <typename self_type = t_type>
        requires(std::same_as<self_type, t_type> && !std::is_void_v<self_type>)
    [[nodiscard]] const self_type& value() const& RUVIA_LIFETIMEBOUND {
        rethrow_if_not_completed();
        return std::get<0>(payload_.outcome_);
    }

    void value() const&
        requires std::is_void_v<t_type>
    {
        rethrow_if_not_completed();
    }

    template <typename self_type = t_type>
        requires(std::same_as<self_type, t_type> && !std::is_void_v<self_type>)
    const self_type& value() const&& = delete;
    void value() const&&
        requires std::is_void_v<t_type>
    = delete;

    [[nodiscard]] t_type take_value() &&
        requires(!std::is_void_v<t_type>)
    {
        rethrow_if_not_completed();
        struct consume_on_return final {
            explicit consume_on_return(bool& flag) noexcept :
                flag_(flag) {}
            consume_on_return(const consume_on_return&) = delete;
            consume_on_return& operator=(const consume_on_return&) = delete;
            ~consume_on_return() {
                if constexpr (std::is_nothrow_move_constructible_v<t_type>) {
                    flag_ = true;
                } else if (std::uncaught_exceptions() == exceptions_) {
                    flag_ = true;
                }
            }
            bool& flag_;
            const int exceptions_{std::is_nothrow_move_constructible_v<t_type> ? 0 : std::uncaught_exceptions()};
        } consumed{consumed_};
        return std::move(std::get<0>(payload_.outcome_));
    }

    void take_value() &&
        requires std::is_void_v<t_type>
    {
        rethrow_if_not_completed();
        consumed_ = true;
    }

    // The callable completed with this value.
    template <typename u_type>
        requires(!std::is_void_v<t_type> && std::constructible_from<t_type, u_type&&>)
    [[nodiscard]] static blocking_result from_value(u_type&& value) noexcept(std::is_nothrow_constructible_v<t_type, u_type&&>) {
        return blocking_result(blocking_status::completed, std::in_place_index<0>, std::forward<u_type>(value));
    }

    [[nodiscard]] static blocking_result from_value() noexcept
        requires std::is_void_v<t_type>
    {
        return blocking_result(blocking_status::completed, std::in_place_index<0>);
    }

    // Execution or result delivery failed with this non-null exception.
    [[nodiscard]] static blocking_result from_error(std::exception_ptr error) {
        if (error == nullptr) {
            throw std::invalid_argument("blocking error result requires an exception");
        }
        return blocking_result(blocking_status::failed, std::in_place_index<1>, std::move(error));
    }

    // The operation produced no result of its own; rejection statuses only.
    [[nodiscard]] static blocking_result from_status(blocking_status status) {
        switch (status) {
            case blocking_status::queue_full:
            case blocking_status::pool_stopped:
            case blocking_status::worker_stopping:
            case blocking_status::cancelled:
            case blocking_status::timed_out:
            case blocking_status::unavailable:
                return blocking_result(status, std::in_place_index<2>, status);
            case blocking_status::completed:
            case blocking_status::failed:
                break;
        }
        throw std::invalid_argument("blocking status result requires a rejection status");
    }

private:
    friend blocking_result detail::completed_blocking_result<t_type>(detail::blocking_payload<t_type>&&);

    template <std::size_t index, typename... args_type>
    explicit blocking_result(blocking_status status, std::in_place_index_t<index>, args_type&&... args) noexcept(std::is_nothrow_constructible_v<detail::blocking_payload<t_type>, std::in_place_index_t<index>, args_type&&...>) :
        status_(status),
        payload_(std::in_place_index<index>, std::forward<args_type>(args)...) {}

    explicit blocking_result(detail::blocking_payload<t_type>&& payload_value) noexcept(std::is_nothrow_move_constructible_v<detail::blocking_payload<t_type>>) :
        status_(status_from_payload(payload_value)),
        payload_(std::move(payload_value)) {}

    [[nodiscard]] static blocking_status status_from_payload(const detail::blocking_payload<t_type>& payload) noexcept {
        if (const auto* const rejected_status = std::get_if<2>(&payload.outcome_)) {
            return *rejected_status;
        }
        return payload.outcome_.index() == 0 ? blocking_status::completed : blocking_status::failed;
    }

    void rethrow_if_not_completed() const {
        if (consumed_) {
            throw std::logic_error("blocking_result has been moved from");
        }
        if (const auto* const err = std::get_if<1>(&payload_.outcome_)) {
            std::rethrow_exception(*err);
        }
        if (const auto* const rejected_status = std::get_if<2>(&payload_.outcome_)) {
            throw blocking_operation_rejected(*rejected_status);
        }
    }

    blocking_status status_;
    bool consumed_{false};
    detail::blocking_payload<t_type> payload_;
};

namespace detail {

struct blocking_pool_access final {
    using state_type = blocking_pool::impl_type;

    [[nodiscard]] static const std::shared_ptr<state_type>& state(blocking_pool& pool RUVIA_LIFETIMEBOUND) noexcept {
        return pool.impl_;
    }

    [[nodiscard]] static post_status post_factory(std::shared_ptr<state_type> owner, function_ref<move_only_function<void()>()> factory);
    [[nodiscard]] static const char* join_rejection(const blocking_pool& pool) noexcept;
};

// A delivered payload already holds its value, its non-null error, or its
// rejection status.
template <blocking_result_value t_type>
[[nodiscard]] blocking_result<t_type> completed_blocking_result(blocking_payload<t_type>&& payload_value) {
    return blocking_result<t_type>(std::move(payload_value));
}

}  // namespace detail

template <typename fn_type>
concept blocking_callable = (!std::is_reference_v<fn_type>) && (!detail::is_reference_wrapper_v<std::remove_cv_t<fn_type>>) && std::move_constructible<fn_type> && std::invocable<fn_type&> && blocking_result_value<std::invoke_result_t<fn_type&>>;

namespace detail {

class blocking_offload_wait_base {
public:
    blocking_offload_wait_base(const blocking_offload_wait_base&) = delete;
    blocking_offload_wait_base& operator=(const blocking_offload_wait_base&) = delete;
    blocking_offload_wait_base(blocking_offload_wait_base&&) = delete;
    blocking_offload_wait_base& operator=(blocking_offload_wait_base&&) = delete;
    void operator&() const = delete;

    [[nodiscard]] bool await_ready();
    [[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation);

protected:
    explicit blocking_offload_wait_base(std::shared_ptr<blocking_offload_state_base> state_value) noexcept;
    ~blocking_offload_wait_base() noexcept;

    [[nodiscard]] blocking_offload_state_base& raw_state() noexcept {
        return *state_;
    }

    [[nodiscard]] bool teardown_unsettled() noexcept;
    [[nodiscard]] blocking_status prepare_resume();
    [[nodiscard]] bool has_infra_failure() const noexcept {
        return static_cast<bool>(infra_failure_);
    }
    [[noreturn]] void rethrow_infra_failure();
    void mark_settled() noexcept {
        settled_ = true;
    }

private:
    friend class blocking_offload_state_base;

    [[nodiscard]] bool complete_result(blocking_status status) noexcept;
    void wake() noexcept;
    void on_end(wait_status status) noexcept;

    std::shared_ptr<blocking_offload_state_base> state_;
    std::exception_ptr infra_failure_;
    bool arm_bounds_{true};
    bool settled_{false};
    // Declared last so callback unregistration completes before timer/state teardown.
    bounded_wait_node<blocking_status> wait_;
};

template <typename t_type>
class blocking_offload_wait final : public blocking_offload_wait_base {
public:
    explicit blocking_offload_wait(std::shared_ptr<blocking_offload_state<t_type>> state_value) noexcept :
        blocking_offload_wait_base(std::move(state_value)) {}

    blocking_offload_wait(const blocking_offload_wait&) = delete;
    blocking_offload_wait& operator=(const blocking_offload_wait&) = delete;
    blocking_offload_wait(blocking_offload_wait&&) = delete;
    blocking_offload_wait& operator=(blocking_offload_wait&&) = delete;
    void operator&() const = delete;

    ~blocking_offload_wait() {
        if (teardown_unsettled()) {
            state().payload_.reset();
        }
    }

    [[nodiscard]] blocking_result<t_type> await_resume() {
        const auto outcome = prepare_resume();
        if (outcome != blocking_status::completed) {
            return blocking_result<t_type>::from_status(outcome);
        }
        if (has_infra_failure()) {
            state().payload_.reset();
            rethrow_infra_failure();
        }
        struct payload_guard final {
            std::optional<blocking_payload<t_type>>& slot_;
            blocking_offload_wait& wait_;
            ~payload_guard() {
                slot_.reset();
                wait_.mark_settled();
            }
        } retire{state().payload_, *this};
        try {
            return completed_blocking_result<t_type>(std::move(*state().payload_));
        } catch (...) {
            return blocking_result<t_type>::from_error(std::current_exception());
        }
    }

private:
    [[nodiscard]] blocking_offload_state<t_type>& state() noexcept {
        return static_cast<blocking_offload_state<t_type>&>(raw_state());
    }
};

struct blocking_admission_result final {
    std::shared_ptr<blocking_offload_state_base> state_{};
    blocking_status status_{blocking_status::completed};
};

using blocking_state_factory = function_ref<std::shared_ptr<blocking_offload_state_base>(worker_ref, operation_deadline, stop_token, blocking_wait_mode)>;

[[nodiscard]] blocking_admission_result prepare_blocking_admission(
    const worker_ref& worker_value,
    operation_options& options,
    blocking_wait_mode mode,
    const std::optional<std::weak_ptr<blocking_pool_access::state_type>>& explicit_pool,
    blocking_state_factory make_state);

template <blocking_callable fn_type>
[[nodiscard]] auto run_blocking_impl(worker_ref worker_value, fn_type fn, operation_options options, blocking_wait_mode mode, std::optional<std::weak_ptr<blocking_pool_access::state_type>> explicit_pool = std::nullopt) -> task<blocking_result<std::invoke_result_t<fn_type&>>> {
    using result_type = std::invoke_result_t<fn_type&>;
    using outcome_type = blocking_result<result_type>;
    auto make_state = [&fn](worker_ref bound_worker, operation_deadline deadline, stop_token stop_token_value, blocking_wait_mode wait_mode) -> std::shared_ptr<blocking_offload_state_base> {
        return std::make_shared<blocking_offload_state_impl<fn_type>>(std::move(bound_worker), deadline, std::move(stop_token_value), wait_mode, std::move(fn));
    };
    auto admission = prepare_blocking_admission(
        worker_value,
        options,
        mode,
        explicit_pool,
        make_state);
    if (admission.status_ != blocking_status::completed) {
        co_return outcome_type::from_status(admission.status_);
    }

    co_return co_await blocking_offload_wait<result_type>(
        std::static_pointer_cast<blocking_offload_state<result_type>>(std::move(admission.state_)));
}

template <blocking_callable fn_type>
[[nodiscard]] auto launch_blocking(worker_ref worker_value, fn_type&& fn, operation_options options, blocking_wait_mode mode, std::optional<std::weak_ptr<blocking_pool_access::state_type>> explicit_pool = std::nullopt) -> task<blocking_result<std::invoke_result_t<fn_type&>>> {
    if (is_null_callable(fn)) {
        throw std::invalid_argument("blocking operation requires a callable");
    }
    return run_blocking_impl(std::move(worker_value), std::move(fn), std::move(options), mode, std::move(explicit_pool));
}

}  // namespace detail

// Runs `fn` on the worker's blocking pool (or explicit `pool`) and resumes on
// `worker_value`. Must be awaited on `worker_value` (else throws
// std::logic_error before posting). Rejections return a blocking_status without
// throwing; callable exceptions are retained in blocking_result.
// Timeout/stop_token bound waiting (a started callable runs to completion and
// its result is discarded); empty callables throw std::invalid_argument eagerly.
template <blocking_callable fn_type>
[[nodiscard]] auto run_blocking(worker_ref worker_value, fn_type fn, operation_options options = {}) -> task<blocking_result<std::invoke_result_t<fn_type&>>> {
    return detail::launch_blocking(std::move(worker_value), std::move(fn), std::move(options), detail::blocking_wait_mode::detach);
}

template <blocking_callable fn_type>
[[nodiscard]] auto run_blocking(blocking_pool& pool, worker_ref worker_value, fn_type fn, operation_options options = {}) -> task<blocking_result<std::invoke_result_t<fn_type&>>> {
    // Snapshot before moving fn: its move constructor may retire the pool.
    return detail::launch_blocking(std::move(worker_value), std::move(fn), std::move(options), detail::blocking_wait_mode::detach, std::weak_ptr(detail::blocking_pool_access::state(pool)));
}

// Like run_blocking(), except once a pool thread claims `fn`, timeout/stop/
// worker_stopping do not detach: the caller stays suspended until `fn` returns
// and destroys its captures.
template <blocking_callable fn_type>
[[nodiscard]] auto run_blocking_joined(worker_ref worker_value, fn_type fn, operation_options options = {}) -> task<blocking_result<std::invoke_result_t<fn_type&>>> {
    return detail::launch_blocking(std::move(worker_value), std::move(fn), std::move(options), detail::blocking_wait_mode::join);
}

template <blocking_callable fn_type>
[[nodiscard]] auto run_blocking_joined(blocking_pool& pool, worker_ref worker_value, fn_type fn, operation_options options = {}) -> task<blocking_result<std::invoke_result_t<fn_type&>>> {
    return detail::launch_blocking(std::move(worker_value), std::move(fn), std::move(options), detail::blocking_wait_mode::join, std::weak_ptr(detail::blocking_pool_access::state(pool)));
}

}  // namespace ruvia
