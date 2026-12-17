#pragma once

#include <concepts>
#include <coroutine>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include "ruvia/delivery_result.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/operation_options.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_wait.h"

namespace ruvia {

enum class one_shot_send_status : std::uint8_t {
    sent,
    already_sent,
    in_progress,
    receiver_closed,
    worker_stopping,
};

template <typename t_type>
concept one_shot_payload = std::is_void_v<t_type> || (std::is_object_v<t_type> && !std::is_const_v<t_type> && !std::is_volatile_v<t_type>);

template <typename t_type>
concept one_shot_value = one_shot_payload<t_type> && (std::is_void_v<t_type> || std::move_constructible<t_type>);

template <one_shot_payload t_type>
class one_shot_sender;

template <one_shot_payload t_type>
using one_shot_send_result = delivery_result<t_type, one_shot_send_status, one_shot_send_status::sent>;

namespace detail {

enum class one_shot_phase : std::uint8_t {
    pending,
    completing,
    ready,
    consumed,
    receiver_closed,
    worker_stopping,
};

struct one_shot_access;
class one_shot_waiter_base;

// Non-template base owning all one-shot synchronization, lifecycle transitions,
// worker shutdown registration, and single-waiter wakeup. Closing a receiver or
// moving/destroying handles never requires the payload type to be complete.
class one_shot_state_base {
public:
    one_shot_state_base(const one_shot_state_base&) = delete;
    one_shot_state_base& operator=(const one_shot_state_base&) = delete;

    void worker_stopping() noexcept;
    void close_receiver() noexcept;

    [[nodiscard]] std::unique_lock<std::mutex> lock_state() {
        return std::unique_lock(mutex_);
    }
    [[nodiscard]] const worker_ref& worker() const noexcept {
        return worker_;
    }
    [[nodiscard]] worker_wait_slot<void, one_shot_state_base>& wait_slot() noexcept {
        return wait_slot_;
    }

    [[nodiscard]] std::optional<one_shot_send_status> send_void() noexcept;
    [[nodiscard]] std::optional<one_shot_send_status> begin_send() noexcept;
    void abort_send() noexcept;
    [[nodiscard]] std::optional<one_shot_send_status> commit_send() noexcept;

    // First member: unlinks from the worker registry after every other member
    // (including derived payload storage) is gone.
    worker_shutdown_registration shutdown_registration_;

protected:
    one_shot_state_base(worker_ref target, void (*discard_ready)(one_shot_state_base&) noexcept);
    ~one_shot_state_base() noexcept;

private:
    friend class one_shot_waiter_base;

    using deferred_wake = worker_wait_slot<void, one_shot_state_base>::deferred_wake;

    [[nodiscard]] bool accepts_completion() const noexcept {
        return worker_.accepting();
    }
    [[nodiscard]] std::optional<one_shot_send_status> send_rejection() const noexcept;
    [[nodiscard]] deferred_wake publish_ready() noexcept;
    [[nodiscard]] deferred_wake stop_exchange() noexcept;

    void (*discard_ready_)(one_shot_state_base&) noexcept;
    worker_ref worker_;
    std::mutex mutex_;
    one_shot_phase lifecycle_{one_shot_phase::pending};
    worker_wait_slot<void, one_shot_state_base> wait_slot_;
};

class one_shot_waiter_base final {
public:
    one_shot_waiter_base(std::shared_ptr<one_shot_state_base> state_value, operation_options options) noexcept;
    one_shot_waiter_base(one_shot_waiter_base&&) noexcept;
    one_shot_waiter_base(const one_shot_waiter_base&) = delete;
    one_shot_waiter_base& operator=(const one_shot_waiter_base&) = delete;
    one_shot_waiter_base& operator=(one_shot_waiter_base&&) = delete;
    void operator&() const = delete;
    ~one_shot_waiter_base() noexcept;

    // Detaches pre-suspend waiter state and returns true iff an unconsumed
    // ready payload must be discarded by the typed wait_operation destructor.
    [[nodiscard]] bool teardown() noexcept;
    [[nodiscard]] bool await_ready();
    [[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation);
    [[nodiscard]] wait_result<void> take_outcome() noexcept;

    [[nodiscard]] one_shot_state_base& state() const noexcept {
        return wait_.state();
    }

    template <typename payload_type>
    [[nodiscard]] auto pin_state() const noexcept {
        return receive_access::pin<payload_type>(wait_);
    }

private:
    worker_single_wait_awaiter<void, one_shot_state_base> wait_;
};

template <one_shot_payload t_type>
struct one_shot_state final : one_shot_state_base {
    explicit one_shot_state(worker_ref target) :
        one_shot_state_base(std::move(target), &discard_ready) {}

    template <typename consume_type>
    [[nodiscard]] auto take_ready(consume_type&& consume) {
        struct ready_consumption final {
            explicit ready_consumption(std::optional<t_type>& value) noexcept :
                value_(value) {}
            ready_consumption(const ready_consumption&) = delete;
            ready_consumption& operator=(const ready_consumption&) = delete;
            ~ready_consumption() {
                value_.reset();
            }
            std::optional<t_type>& value_;
        } consumption{ready_value_};
        // Construct the final outcome directly from the slot; an intermediate
        // payload would add a potentially throwing move before publication.
        return std::forward<consume_type>(consume)(std::move(*ready_value_));
    }

    static void discard_ready(one_shot_state_base& base) noexcept {
        static_cast<one_shot_state&>(base).ready_value_.reset();
    }

    // After publishing consumed/closed, the thread that claimed ready owns this
    // stable slot until its value has been moved or destroyed outside mutex_.
    std::optional<t_type> ready_value_;
};

template <>
struct one_shot_state<void> final : one_shot_state_base {
    explicit one_shot_state(worker_ref target) :
        one_shot_state_base(std::move(target), nullptr) {}
};

}  // namespace detail

template <one_shot_payload t_type>
class one_shot_sender final {
    struct void_send_tag final {};
    using value_arg_type = std::conditional_t<std::is_void_v<t_type>, void_send_tag, t_type>;

public:
    one_shot_sender() noexcept = default;
    one_shot_sender(const one_shot_sender&) = delete;
    one_shot_sender& operator=(const one_shot_sender&) = delete;
    one_shot_sender(one_shot_sender&&) noexcept = default;
    one_shot_sender& operator=(one_shot_sender&&) noexcept = default;
    ~one_shot_sender() = default;

    [[nodiscard]] bool valid() const noexcept {
        return static_cast<bool>(state_);
    }

    // Keep this sender handle alive through the call, including payload
    // moves and destruction. Concurrent attempts report in_progress while the
    // first value is being constructed.
    [[nodiscard]] one_shot_send_result<t_type> send(value_arg_type&& value) const
        requires(!std::is_void_v<t_type> && one_shot_value<t_type>)
    {
        return send_impl(std::move(value));
    }
    [[nodiscard]] one_shot_send_result<t_type> send(const value_arg_type& value) const
        requires(!std::is_void_v<t_type> && std::copy_constructible<value_arg_type>)
    {
        return send_impl(value);
    }
    [[nodiscard]] one_shot_send_result<void> send() const
        requires std::is_void_v<t_type>
    {
        const auto state = state_;
        if (state == nullptr) {
            return detail::delivery_access::reject<one_shot_send_result<void>>(one_shot_send_status::receiver_closed);
        }
        if (const auto rejection = state->send_void()) {
            return detail::delivery_access::reject<one_shot_send_result<void>>(*rejection);
        }
        return detail::delivery_access::accept<one_shot_send_result<void>>();
    }

private:
    explicit one_shot_sender(std::shared_ptr<detail::one_shot_state_base> state_value) noexcept :
        state_(std::move(state_value)) {}

    template <typename arg_type>
        requires(!std::is_void_v<t_type>)
    [[nodiscard]] one_shot_send_result<t_type> send_impl(arg_type&& value) const {
        // Payload code may synchronously rebind this handle while the call is active.
        const auto state = state_;
        if (state == nullptr) {
            return detail::delivery_access::reject<one_shot_send_result<t_type>>(one_shot_send_status::receiver_closed, std::forward<arg_type>(value));
        }
        if (const auto rejection = state->begin_send()) {
            return detail::delivery_access::reject<one_shot_send_result<t_type>>(*rejection, std::forward<arg_type>(value));
        }
        auto& typed_state = static_cast<detail::one_shot_state<t_type>&>(*state);
        try {
            typed_state.ready_value_.emplace(std::forward<arg_type>(value));
        } catch (...) {
            state->abort_send();
            throw;
        }
        if (const auto rejection = state->commit_send()) {
            return typed_state.take_ready([&](value_arg_type&& ready_value) {
                return detail::delivery_access::reject<one_shot_send_result<t_type>>(*rejection, std::move(ready_value));
            });
        }
        return detail::delivery_access::accept<one_shot_send_result<t_type>>();
    }

    std::shared_ptr<detail::one_shot_state_base> state_;
    friend struct detail::one_shot_access;
};

template <one_shot_payload t_type>
class one_shot_receiver final {
public:
    one_shot_receiver() = delete;
    one_shot_receiver(const one_shot_receiver&) = delete;
    one_shot_receiver& operator=(const one_shot_receiver&) = delete;
    one_shot_receiver(one_shot_receiver&&) noexcept = default;
    one_shot_receiver& operator=(one_shot_receiver&&) = delete;
    ~one_shot_receiver() {
        close();
    }

    [[nodiscard]] bool valid() const noexcept {
        return state_ != nullptr;
    }

    // The wait operation: single-use, movable only before it is awaited, and
    // started on the receiver's worker by co_await. Dropping a cold one has no
    // effect on the exchange.
    class wait_operation final {
    public:
        wait_operation(wait_operation&&) noexcept = default;
        wait_operation(const wait_operation&) = delete;
        wait_operation& operator=(const wait_operation&) = delete;
        wait_operation& operator=(wait_operation&&) = delete;
        void operator&() const = delete;

        ~wait_operation() {
            if (waiter_.teardown()) {
                if constexpr (!std::is_void_v<t_type>) {
                    static_cast<state_type&>(waiter_.state()).ready_value_.reset();
                }
            }
        }

        [[nodiscard]] bool await_ready() {
            return waiter_.await_ready();
        }

        [[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation) {
            return waiter_.await_suspend(continuation);
        }

        [[nodiscard]] wait_result<t_type> await_resume() {
            const auto result = waiter_.take_outcome();
            if (!result.has_value()) {
                return wait_result<t_type>::from_status(result.status());
            }
            if constexpr (std::is_void_v<t_type>) {
                return wait_result<void>::from_value();
            } else {
                const auto state = waiter_.template pin_state<t_type>();
                return static_cast<state_type&>(*state).take_ready([](t_type&& ready_value) {
                    return wait_result<t_type>::from_value(std::move(ready_value));
                });
            }
        }

    private:
        friend class one_shot_receiver;
        using state_type = detail::one_shot_state<t_type>;

        wait_operation(std::shared_ptr<detail::one_shot_state_base> state_value, operation_options options) noexcept :
            waiter_(std::move(state_value), std::move(options)) {}

        detail::one_shot_waiter_base waiter_;
    };

    // The receiver owns the receive side: destroying it closes every cold or
    // running wait. Require a named owner so storing an operation cannot
    // silently turn a temporary receiver into an already-closed operation.
    // A relative options.timeout_ bounds the wait from its start; a deadline
    // that has passed reports timed_out unless a value is ready.
    [[nodiscard]] wait_operation wait(operation_options options = {}) & noexcept RUVIA_LIFETIMEBOUND
        requires one_shot_value<t_type>
    {
        return wait_operation(state_, std::move(options));
    }
    wait_operation wait(operation_options = {}) && = delete;

    // The worker every wait must run on. Makes the receive-side affinity
    // contract queryable instead of only failing at await time. A moved-from
    // receiver has no bound worker and throws std::logic_error.
    [[nodiscard]] const worker_ref& worker() const& RUVIA_LIFETIMEBOUND {
        if (!state_) {
            throw std::logic_error("one-shot receiver has no bound worker");
        }
        return state_->worker();
    }
    const worker_ref& worker() const&& = delete;

    // Closing discards an unconsumed value before returning and closes every
    // future wait. Its destruction may reenter this receiver or its completion.
    void close() noexcept {
        if (const auto state = state_) {
            state->close_receiver();
        }
    }

private:
    explicit one_shot_receiver(std::shared_ptr<detail::one_shot_state_base> state_value) noexcept :
        state_(std::move(state_value)) {}
    std::shared_ptr<detail::one_shot_state_base> state_;
    friend struct detail::one_shot_access;
};

namespace detail {

struct one_shot_access final {
    template <one_shot_value t_type>
    [[nodiscard]] static auto sender(std::shared_ptr<one_shot_state<t_type>> state) noexcept {
        return one_shot_sender<t_type>(std::move(state));
    }

    template <one_shot_value t_type>
    [[nodiscard]] static auto receiver(std::shared_ptr<one_shot_state<t_type>> state) noexcept {
        return one_shot_receiver<t_type>(std::move(state));
    }
};

}  // namespace detail

template <one_shot_value t_type>
// The value parameter accepts both lvalue and rvalue worker refs before
// transferring the stable dispatcher endpoint into the one-shot state.
// NOLINTNEXTLINE(performance-unnecessary-value-param)
[[nodiscard]] std::pair<one_shot_sender<t_type>, one_shot_receiver<t_type>> make_one_shot(worker_ref worker_value) {
    auto state_value = make_worker_wait_state<detail::one_shot_state<t_type>>(std::move(worker_value));
    auto sender = detail::one_shot_access::sender(state_value);
    return std::pair(std::move(sender), detail::one_shot_access::receiver(std::move(state_value)));
}

}  // namespace ruvia
