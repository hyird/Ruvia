#pragma once

#include <coroutine>
#include <exception>
#include <optional>
#include <type_traits>
#include <utility>
#include <variant>

namespace ruvia {

// A completion can race the suspension of the awaiter's coroutine in two
// orders: complete-then-suspend and suspend-then-complete. A caller that
// initiates an asynchronous operation must not resume the continuation from
// inside await_suspend before that coroutine is actually suspended; driving
// both orderings through this state machine makes the await_suspend return
// value (suspend or not) the single verdict on which ordering happened.
//
// Payload moves may throw; complete() then restores the state it found so the
// awaiter can retry or propagate the failure from the original call site.
// Calls must be serialized by the owner, either on one thread or under its lock.
template <typename t_type>
class suspend_race_state final {
public:
    suspend_race_state() = default;
    suspend_race_state(const suspend_race_state&) = delete;
    suspend_race_state& operator=(const suspend_race_state&) = delete;
    suspend_race_state(suspend_race_state&&) = delete;
    suspend_race_state& operator=(suspend_race_state&&) = delete;

    // Called from await_suspend after the operation was initiated: publishes
    // the continuation when still pending, or reports that the operation
    // already completed synchronously (its result is consumed by take_value()).
    [[nodiscard]] bool suspend(std::coroutine_handle<> continuation) noexcept {
        if (std::holds_alternative<pending_type>(state_)) {
            state_.template emplace<suspended_type>(continuation);
            return true;
        }
        if (std::holds_alternative<ready_before_suspend_type>(state_)) {
            return false;
        }
        std::terminate();
    }

    // Returns true only when the suspended coroutine now needs an explicit
    // wake. A completion racing before await_suspend is consumed there instead.
    [[nodiscard]] bool complete(t_type&& value) {
        if (std::holds_alternative<pending_type>(state_)) {
            try {
                state_.template emplace<ready_before_suspend_type>(std::move(value));
            } catch (...) {
                state_.template emplace<pending_type>();
                throw;
            }
            return false;
        }
        if (auto* suspended = std::get_if<suspended_type>(&state_)) {
            const auto continuation = suspended->continuation();
            try {
                state_.template emplace<ready_after_suspend_type>(std::move(value), continuation);
            } catch (...) {
                state_.template emplace<suspended_type>(continuation);
                throw;
            }
            return true;
        }
        std::terminate();
    }

    [[nodiscard]] std::coroutine_handle<> continuation() const noexcept {
        const auto* ready = std::get_if<ready_after_suspend_type>(&state_);
        if (ready == nullptr) {
            std::terminate();
        }
        return ready->continuation();
    }

    [[nodiscard]] t_type take_value() & noexcept(std::is_nothrow_move_constructible_v<t_type>) {
        struct mark_consumed final {
            state_type& state_;
            ~mark_consumed() {
                state_.template emplace<consumed_type>();
            }
        };
        if (auto* ready = std::get_if<ready_before_suspend_type>(&state_)) {
            const mark_consumed consumed{state_};
            return std::move(*ready).take_value();
        }
        if (auto* ready = std::get_if<ready_after_suspend_type>(&state_)) {
            const mark_consumed consumed{state_};
            return std::move(*ready).take_value();
        }
        std::terminate();
    }
    t_type take_value() && = delete;

    // True once suspend() published a continuation that await_resume() has not
    // yet consumed; destroying the awaiter in this window is a lifecycle
    // contract violation because a completion may already have queued resume().
    [[nodiscard]] bool unconsumed_after_suspend() const noexcept {
        return std::holds_alternative<suspended_type>(state_) || std::holds_alternative<ready_after_suspend_type>(state_);
    }

    // Extracts a result completed before suspend() when an awaiter unwinds
    // without entering await_suspend().
    [[nodiscard]] std::optional<t_type> take_ready_before_suspend() & noexcept(std::is_nothrow_move_constructible_v<t_type>) {
        if (auto* ready = std::get_if<ready_before_suspend_type>(&state_)) {
            std::optional<t_type> extracted(std::move(*ready).take_value());
            state_.template emplace<consumed_type>();
            return extracted;
        }
        return std::nullopt;
    }
    std::optional<t_type> take_ready_before_suspend() && = delete;

private:
    struct pending_type final {};
    struct consumed_type final {};

    class suspended_type final {
    public:
        explicit suspended_type(std::coroutine_handle<> continuation) noexcept :
            continuation_(continuation) {}

        [[nodiscard]] std::coroutine_handle<> continuation() const noexcept {
            return continuation_;
        }

    private:
        std::coroutine_handle<> continuation_;
    };

    class ready_before_suspend_type final {
    public:
        explicit ready_before_suspend_type(t_type&& value) noexcept(std::is_nothrow_move_constructible_v<t_type>) :
            value_(std::move(value)) {}

        [[nodiscard]] t_type take_value() && noexcept(std::is_nothrow_move_constructible_v<t_type>) {
            return std::move(value_);
        }

    private:
        t_type value_;
    };

    class ready_after_suspend_type final {
    public:
        ready_after_suspend_type(t_type&& value, std::coroutine_handle<> continuation) noexcept(std::is_nothrow_move_constructible_v<t_type>) :
            value_(std::move(value)),
            continuation_(continuation) {}

        [[nodiscard]] std::coroutine_handle<> continuation() const noexcept {
            return continuation_;
        }

        [[nodiscard]] t_type take_value() && noexcept(std::is_nothrow_move_constructible_v<t_type>) {
            return std::move(value_);
        }

    private:
        t_type value_;
        std::coroutine_handle<> continuation_;
    };

    using state_type = std::variant<pending_type, suspended_type, ready_before_suspend_type, ready_after_suspend_type, consumed_type>;

    state_type state_;
};

}  // namespace ruvia
