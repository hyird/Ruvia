#pragma once

#include <cassert>
#include <concepts>
#include <coroutine>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <variant>

#include "ruvia/delivery_result.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/operation_options.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_wait.h"

namespace ruvia {

enum class one_shot_complete_status : std::uint8_t {
    completed,
    already_completed,
    in_progress,
    receiver_closed,
    worker_stopping,
};

template <typename t_type>
concept one_shot_payload = std::is_void_v<t_type> || (std::is_object_v<t_type> && !std::is_const_v<t_type> && !std::is_volatile_v<t_type>);

template <typename t_type>
concept one_shot_value = one_shot_payload<t_type> && (std::is_void_v<t_type> || std::move_constructible<t_type>);

template <one_shot_payload t_type>
class one_shot_completion;

template <one_shot_payload t_type>
using one_shot_complete_result = delivery_result<t_type, one_shot_complete_status, one_shot_complete_status::completed>;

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

// Closing a receiver must not require the payload type to be complete.
struct one_shot_receiver_state {
    void (*close_)(one_shot_receiver_state&) noexcept;
};

template <one_shot_payload t_type>
struct one_shot_state : one_shot_receiver_state {
    using ready_storage_type = std::conditional_t<std::is_void_v<t_type>, std::monostate, t_type>;

    explicit one_shot_state(worker_ref target, bool retain_io = false) :
        one_shot_receiver_state{[](one_shot_receiver_state& state) noexcept {
            static_cast<one_shot_state&>(state).close_receiver();
        }},
        worker_(std::move(target)),
        retain_io_(retain_io) {
        if (!worker_.valid()) {
            throw std::invalid_argument("one-shot requires a valid worker");
        }
    }

    void worker_stopping() noexcept;
    void close_receiver() noexcept;

    [[nodiscard]] std::unique_lock<std::mutex> lock_state() {
        return std::unique_lock(mutex_);
    }
    [[nodiscard]] const worker_ref& worker() const noexcept {
        return worker_;
    }
    [[nodiscard]] bool retains_io() const noexcept {
        return retain_io_;
    }
    // Under mutex_: a joined job that won the claim must still deliver its
    // result during shutdown. This does not extend its original I/O timer.
    [[nodiscard]] bool accepts_completion() const noexcept {
        return completion_required_ || retain_io_ || worker_.accepting();
    }

    [[nodiscard]] std::optional<one_shot_complete_status> completion_rejection() const noexcept {
        switch (lifecycle_) {
            case one_shot_phase::pending:
                if (accepts_completion()) {
                    return std::nullopt;
                }
                return one_shot_complete_status::worker_stopping;
            case one_shot_phase::completing:
                return one_shot_complete_status::in_progress;
            case one_shot_phase::ready:
            case one_shot_phase::consumed:
                return one_shot_complete_status::already_completed;
            case one_shot_phase::receiver_closed:
                return one_shot_complete_status::receiver_closed;
            case one_shot_phase::worker_stopping:
                return one_shot_complete_status::worker_stopping;
        }
        std::terminate();
    }

    using deferred_wake = typename worker_wait_slot<std::monostate, one_shot_state>::deferred_wake;

    [[nodiscard]] deferred_wake publish_ready() {
        // A late publication still belongs to the next wait.
        auto wake = wait_slot_.complete_ended_wait();
        if (!wait_slot_.occupied()) {
            lifecycle_ = one_shot_phase::ready;
            return wake;
        }
        lifecycle_ = one_shot_phase::consumed;
        return wait_slot_.complete(wait_result<std::monostate>::from_value(std::monostate{}));
    }

    [[nodiscard]] worker_wait_slot<std::monostate, one_shot_state>& wait_slot() noexcept {
        return wait_slot_;
    }
    template <typename consume_type>
        requires(!std::is_void_v<t_type>)
    [[nodiscard]] auto take_ready(consume_type&& consume) {
        struct ready_consumption final {
            explicit ready_consumption(std::optional<ready_storage_type>& value) noexcept :
                value_(value) {}
            ready_consumption(const ready_consumption&) = delete;
            ready_consumption& operator=(const ready_consumption&) = delete;
            ~ready_consumption() {
                value_.reset();
            }
            std::optional<ready_storage_type>& value_;
        } consumption{ready_value_};
        // Construct the final outcome directly from the slot; an intermediate
        // payload would add a potentially throwing move before publication.
        return std::forward<consume_type>(consume)(std::move(*ready_value_));
    }

    [[nodiscard]] deferred_wake stop_exchange() noexcept {
        lifecycle_ = one_shot_phase::worker_stopping;
        return wait_slot_.complete(wait_status::worker_stopping);
    }

    // First member: unlinks from the worker registry after every other member is gone.
    worker_shutdown_registration shutdown_registration_;
    worker_ref worker_;
    const bool retain_io_;
    std::mutex mutex_;
    one_shot_phase lifecycle_{one_shot_phase::pending};
    bool completion_required_{false};
    // After publishing consumed/closed, the thread that claimed ready owns this
    // stable slot until its value has been moved or destroyed outside mutex_.
    [[no_unique_address]] std::optional<ready_storage_type> ready_value_;
    worker_wait_slot<std::monostate, one_shot_state<t_type>> wait_slot_;
};

template <one_shot_payload t_type>
void one_shot_state<t_type>::worker_stopping() noexcept {
    deferred_wake wake_waiter;
    {
        std::scoped_lock lock(mutex_);
        if (completion_required_ || (lifecycle_ != one_shot_phase::pending && lifecycle_ != one_shot_phase::completing)) {
            return;
        }
        wake_waiter = stop_exchange();
    }
    wake_waiter.wake();
}

template <one_shot_payload t_type>
void one_shot_state<t_type>::close_receiver() noexcept {
    bool discard = false;
    deferred_wake wake_waiter;
    {
        std::scoped_lock lock(mutex_);
        discard = lifecycle_ == one_shot_phase::ready;
        if (!discard && lifecycle_ != one_shot_phase::pending && lifecycle_ != one_shot_phase::completing) {
            return;
        }
        lifecycle_ = one_shot_phase::receiver_closed;
        // Closing the receiver does not override an already-ended wait.
        wake_waiter = wait_slot_.complete_ended_wait();
        if (wait_slot_.occupied()) {
            wake_waiter = wait_slot_.complete(wait_status::closed);
        }
    }
    wake_waiter.wake();
    if constexpr (!std::is_void_v<t_type>) {
        if (discard) {
            ready_value_.reset();
        }
    }
}

}  // namespace detail

template <one_shot_payload t_type>
class one_shot_completion final {
    using value_arg_type = std::conditional_t<std::is_void_v<t_type>, std::monostate, t_type>;

public:
    one_shot_completion() noexcept = default;
    one_shot_completion(const one_shot_completion&) = delete;
    one_shot_completion& operator=(const one_shot_completion&) = delete;
    one_shot_completion(one_shot_completion&&) noexcept = default;
    one_shot_completion& operator=(one_shot_completion&&) noexcept = default;
    ~one_shot_completion() = default;

    [[nodiscard]] bool valid() const noexcept {
        return static_cast<bool>(state_);
    }

    // Keep this completion handle alive through the call, including payload
    // moves and destruction. Concurrent attempts report in_progress while the
    // first value is being constructed.
    [[nodiscard]] one_shot_complete_result<t_type> complete(value_arg_type&& value) const
        requires(!std::is_void_v<t_type> && one_shot_value<t_type>)
    {
        return complete_impl(std::move(value));
    }
    [[nodiscard]] one_shot_complete_result<t_type> complete(const value_arg_type& value) const
        requires(!std::is_void_v<t_type> && std::copy_constructible<value_arg_type>)
    {
        return complete_impl(value);
    }
    [[nodiscard]] one_shot_complete_result<void> complete() const
        requires std::is_void_v<t_type>
    {
        const auto state = state_;
        if (state == nullptr) {
            return detail::delivery_access::reject<one_shot_complete_result<void>>(one_shot_complete_status::receiver_closed);
        }
        std::optional<one_shot_complete_status> rejection;
        typename detail::one_shot_state<t_type>::deferred_wake wake_waiter;
        {
            auto lock = state->lock_state();
            rejection = state->completion_rejection();
            if (!rejection) {
                wake_waiter = state->publish_ready();
            } else if (*rejection == one_shot_complete_status::worker_stopping) {
                wake_waiter = state->stop_exchange();
            }
        }
        wake_waiter.wake();
        if (rejection) {
            return detail::delivery_access::reject<one_shot_complete_result<void>>(*rejection);
        }
        return detail::delivery_access::accept<one_shot_complete_result<void>>();
    }

private:
    explicit one_shot_completion(std::shared_ptr<detail::one_shot_state<t_type>> state_value) noexcept :
        state_(std::move(state_value)) {}

    template <typename arg_type>
        requires(!std::is_void_v<t_type>)
    [[nodiscard]] one_shot_complete_result<t_type> complete_impl(arg_type&& value) const {
        // Payload code may synchronously rebind this handle while the call is active.
        const auto state = state_;
        if (state == nullptr) {
            return detail::delivery_access::reject<one_shot_complete_result<t_type>>(one_shot_complete_status::receiver_closed, std::forward<arg_type>(value));
        }
        std::optional<one_shot_complete_status> rejection;
        {
            auto lock = state->lock_state();
            rejection = state->completion_rejection();
            if (!rejection) {
                state->lifecycle_ = detail::one_shot_phase::completing;
            }
        }
        if (rejection) {
            return detail::delivery_access::reject<one_shot_complete_result<t_type>>(*rejection, std::forward<arg_type>(value));
        }
        try {
            state->ready_value_.emplace(std::forward<arg_type>(value));
        } catch (...) {
            auto lock = state->lock_state();
            if (state->lifecycle_ == detail::one_shot_phase::completing) {
                state->lifecycle_ = detail::one_shot_phase::pending;
            }
            throw;
        }
        typename detail::one_shot_state<t_type>::deferred_wake wake_waiter;
        {
            auto lock = state->lock_state();
            if (state->lifecycle_ == detail::one_shot_phase::receiver_closed) {
                rejection = one_shot_complete_status::receiver_closed;
            } else if (state->lifecycle_ == detail::one_shot_phase::worker_stopping || !state->accepts_completion()) {
                wake_waiter = state->stop_exchange();
                rejection = one_shot_complete_status::worker_stopping;
            } else {
                wake_waiter = state->publish_ready();
            }
        }
        wake_waiter.wake();
        if (rejection) {
            return state->take_ready([&](value_arg_type&& ready_value) {
                return detail::delivery_access::reject<one_shot_complete_result<t_type>>(*rejection, std::move(ready_value));
            });
        }
        return detail::delivery_access::accept<one_shot_complete_result<t_type>>();
    }
    std::shared_ptr<detail::one_shot_state<t_type>> state_;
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
            if (auto unconsumed = wait_.detach_ready_before_suspend(); unconsumed && unconsumed->has_value()) {
                if constexpr (!std::is_void_v<t_type>) {
                    wait_.state().ready_value_.reset();
                }
            }
        }

        [[nodiscard]] bool await_ready() {
            wait_.start("one-shot wait must run on its bound worker");
            auto& owner_value = wait_.state();
            auto lock = owner_value.lock_state();
            if (owner_value.lifecycle_ == detail::one_shot_phase::ready) {
                owner_value.lifecycle_ = detail::one_shot_phase::consumed;
                wait_.complete_ready(wait_result<std::monostate>::from_value(std::monostate{}));
                return true;
            }
            if (owner_value.lifecycle_ == detail::one_shot_phase::worker_stopping) {
                wait_.complete_ready(wait_status::worker_stopping);
                return true;
            }
            if (owner_value.lifecycle_ == detail::one_shot_phase::receiver_closed || owner_value.lifecycle_ == detail::one_shot_phase::consumed) {
                wait_.complete_ready(wait_status::closed);
                return true;
            }
            assert(owner_value.lifecycle_ == detail::one_shot_phase::pending || owner_value.lifecycle_ == detail::one_shot_phase::completing);
            return wait_.complete_or_publish("one-shot supports one pending receiver");
        }

        [[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation) {
            return wait_.suspend(continuation);
        }

        [[nodiscard]] wait_result<t_type> await_resume() {
            auto result = wait_.take_value();
            if (!result.has_value()) {
                return wait_result<t_type>::from_status(result.status());
            }
            if constexpr (std::is_void_v<t_type>) {
                return wait_result<void>::from_value();
            } else {
                const auto state = detail::receive_access::pin<t_type>(wait_);
                return state->take_ready([](t_type&& ready_value) {
                    return wait_result<t_type>::from_value(std::move(ready_value));
                });
            }
        }

    private:
        friend class one_shot_receiver;
        using state_type = detail::one_shot_state<t_type>;

        wait_operation(std::shared_ptr<state_type> state_value, operation_options options) noexcept :
            wait_(std::move(state_value), std::move(options)) {}

        worker_single_wait_awaiter<std::monostate, state_type> wait_;
    };

    // The receiver owns the receive side: destroying it closes every cold or
    // running wait. Require a named owner so storing an operation cannot
    // silently turn a temporary receiver into an already-closed operation.
    // A relative options.timeout_ bounds the wait from its start; a deadline
    // that has passed reports timed_out unless a value is ready.
    [[nodiscard]] wait_operation wait(operation_options options = {}) & noexcept RUVIA_LIFETIMEBOUND
        requires one_shot_value<t_type>
    {
        return wait_operation(std::static_pointer_cast<detail::one_shot_state<t_type>>(state_), std::move(options));
    }
    wait_operation wait(operation_options = {}) && = delete;

    // The worker every wait must run on. Makes the receive-side affinity
    // contract queryable instead of only failing at await time. A moved-from
    // receiver has no bound worker and throws std::logic_error.
    [[nodiscard]] const worker_ref& worker() const& RUVIA_LIFETIMEBOUND {
        if (!state_) {
            throw std::logic_error("one-shot receiver has no bound worker");
        }
        return static_cast<const detail::one_shot_state<t_type>&>(*state_).worker();
    }
    const worker_ref& worker() const&& = delete;

    // Closing discards an unconsumed value before returning and closes every
    // future wait. Its destruction may reenter this receiver or its completion.
    void close() noexcept {
        if (const auto state = state_) {
            state->close_(*state);
        }
    }

private:
    explicit one_shot_receiver(std::shared_ptr<detail::one_shot_state<t_type>> state_value) noexcept :
        state_(std::move(state_value)) {}
    std::shared_ptr<detail::one_shot_receiver_state> state_;
    friend struct detail::one_shot_access;
};

namespace detail {

struct one_shot_access final {
    template <one_shot_value t_type>
    [[nodiscard]] static auto completion(std::shared_ptr<one_shot_state<t_type>> state) noexcept {
        return one_shot_completion<t_type>(std::move(state));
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
[[nodiscard]] std::pair<one_shot_completion<t_type>, one_shot_receiver<t_type>> make_one_shot(worker_ref worker_value) {
    auto state_value = make_worker_wait_state<detail::one_shot_state<t_type>>(std::move(worker_value));
    auto completion = detail::one_shot_access::completion(state_value);
    return std::pair(std::move(completion), detail::one_shot_access::receiver(std::move(state_value)));
}

}  // namespace ruvia
