#pragma once

#include <concepts>
#include <coroutine>
#include <exception>
#include <optional>
#include <type_traits>
#include <utility>
#include <variant>

namespace ruvia {

template <typename t_type>
concept suspend_race_value = std::is_void_v<t_type> || (std::is_object_v<t_type> && !std::is_const_v<t_type> && !std::is_volatile_v<t_type> && std::move_constructible<t_type>);

// A completion can race the suspension of the awaiter's coroutine in two
// orders: complete-then-suspend and suspend-then-complete. Supports both
// value payloads and T = void under a single primary template.
template <suspend_race_value t_type>
class suspend_race_state final {
public:
    suspend_race_state() noexcept = default;
    ~suspend_race_state() {
        if (unconsumed_after_suspend()) {
            std::terminate();
        }
    }
    suspend_race_state(const suspend_race_state&) = delete;
    suspend_race_state& operator=(const suspend_race_state&) = delete;
    suspend_race_state(suspend_race_state&&) = delete;
    suspend_race_state& operator=(suspend_race_state&&) = delete;

    [[nodiscard]] bool suspend(std::coroutine_handle<> continuation) noexcept {
        if (std::holds_alternative<pending_type>(state_)) {
            state_.template emplace<suspended_type>(continuation);
            return true;
        }
        if (auto* ready = std::get_if<ready_before_suspend_type>(&state_); ready && !std::exchange(ready->suspend_attempted_, true)) {
            return false;
        }
        std::terminate();
    }

    template <typename u_type = t_type>
        requires(!std::is_void_v<u_type> && std::same_as<u_type, t_type>)
    [[nodiscard]] bool complete(u_type&& value) noexcept(std::is_nothrow_move_constructible_v<u_type>) {
        if constexpr (std::is_nothrow_move_constructible_v<u_type>) {
            if (std::holds_alternative<pending_type>(state_)) {
                state_.template emplace<ready_before_suspend_type>(std::move(value));
                return false;
            }
            if (auto* suspended = std::get_if<suspended_type>(&state_)) {
                const auto continuation = suspended->continuation_;
                state_.template emplace<ready_after_suspend_type>(continuation, std::move(value));
                return true;
            }
            std::terminate();
        } else {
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
                const auto continuation = suspended->continuation_;
                try {
                    state_.template emplace<ready_after_suspend_type>(continuation, std::move(value));
                } catch (...) {
                    state_.template emplace<suspended_type>(continuation);
                    throw;
                }
                return true;
            }
            std::terminate();
        }
    }

    [[nodiscard]] bool complete() noexcept
        requires std::is_void_v<t_type>
    {
        if (std::holds_alternative<pending_type>(state_)) {
            state_.template emplace<ready_before_suspend_type>();
            return false;
        }
        if (auto* suspended = std::get_if<suspended_type>(&state_)) {
            const auto continuation = suspended->continuation_;
            state_.template emplace<ready_after_suspend_type>(continuation);
            return true;
        }
        std::terminate();
    }

    [[nodiscard]] std::coroutine_handle<> continuation() const noexcept {
        const auto* ready = std::get_if<ready_after_suspend_type>(&state_);
        if (ready == nullptr) {
            std::terminate();
        }
        return ready->continuation_;
    }

    [[nodiscard]] t_type take_value() & noexcept(std::is_nothrow_move_constructible_v<t_type>)
        requires(!std::is_void_v<t_type>)
    {
        return take_value_impl();
    }

    void take_value() & noexcept
        requires std::is_void_v<t_type>
    {
        take_value_impl();
    }

    t_type take_value() && = delete;

    [[nodiscard]] bool unconsumed_after_suspend() const noexcept {
        return std::holds_alternative<suspended_type>(state_) || std::holds_alternative<ready_after_suspend_type>(state_);
    }

    [[nodiscard]] std::conditional_t<std::is_void_v<t_type>, bool, std::optional<t_type>> take_ready_before_suspend() & noexcept(std::is_void_v<t_type> || std::is_nothrow_move_constructible_v<t_type>) {
        if constexpr (std::is_void_v<t_type>) {
            if (std::holds_alternative<ready_before_suspend_type>(state_)) {
                state_.template emplace<consumed_type>();
                return true;
            }
            return false;
        } else {
            if (auto* ready = std::get_if<ready_before_suspend_type>(&state_)) {
                const mark_consumed consumed{state_};
                return std::optional<t_type>(std::move(ready->value_));
            }
            return std::optional<t_type>{};
        }
    }
    std::conditional_t<std::is_void_v<t_type>, bool, std::optional<t_type>> take_ready_before_suspend() && = delete;

private:
    struct pending_type final {};
    struct consumed_type final {};

    struct suspended_type final {
        std::coroutine_handle<> continuation_;
    };

    template <typename value_type>
    struct ready_before_suspend_storage final {
        explicit ready_before_suspend_storage(value_type&& value) noexcept(std::is_nothrow_move_constructible_v<value_type>) :
            value_(std::move(value)) {}
        value_type value_;
        bool suspend_attempted_{false};
    };

    template <typename value_type>
    struct ready_after_suspend_storage final {
        ready_after_suspend_storage(std::coroutine_handle<> continuation, value_type&& value) noexcept(std::is_nothrow_move_constructible_v<value_type>) :
            continuation_(continuation),
            value_(std::move(value)) {}
        std::coroutine_handle<> continuation_;
        value_type value_;
    };

    struct ready_before_suspend_void final {
        bool suspend_attempted_{false};
    };

    struct ready_after_suspend_void final {
        explicit ready_after_suspend_void(std::coroutine_handle<> continuation) noexcept :
            continuation_(continuation) {}
        std::coroutine_handle<> continuation_;
    };

    using ready_before_suspend_type = std::conditional_t<std::is_void_v<t_type>, ready_before_suspend_void, ready_before_suspend_storage<t_type>>;
    using ready_after_suspend_type = std::conditional_t<std::is_void_v<t_type>, ready_after_suspend_void, ready_after_suspend_storage<t_type>>;

    using state_type = std::variant<pending_type, suspended_type, ready_before_suspend_type, ready_after_suspend_type, consumed_type>;

    t_type take_value_impl() noexcept(std::is_void_v<t_type> || std::is_nothrow_move_constructible_v<t_type>) {
        if constexpr (std::is_void_v<t_type>) {
            if (std::holds_alternative<ready_before_suspend_type>(state_) || std::holds_alternative<ready_after_suspend_type>(state_)) {
                state_.template emplace<consumed_type>();
                return;
            }
            std::terminate();
        } else {
            if (auto* ready = std::get_if<ready_before_suspend_type>(&state_)) {
                const mark_consumed consumed{state_};
                return t_type(std::move(ready->value_));
            }
            if (auto* ready = std::get_if<ready_after_suspend_type>(&state_)) {
                const mark_consumed consumed{state_};
                return t_type(std::move(ready->value_));
            }
            std::terminate();
        }
    }

    struct mark_consumed final {
        explicit mark_consumed(state_type& state) noexcept :
            state_(state) {}
        mark_consumed(const mark_consumed&) = delete;
        mark_consumed& operator=(const mark_consumed&) = delete;
        ~mark_consumed() {
            state_.template emplace<consumed_type>();
        }
        state_type& state_;
    };

    state_type state_{pending_type{}};
};

}  // namespace ruvia
