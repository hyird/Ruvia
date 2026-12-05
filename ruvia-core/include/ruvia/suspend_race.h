#pragma once

#include <coroutine>
#include <exception>
#include <optional>
#include <type_traits>
#include <utility>
#include <variant>

namespace ruvia {

// A completion can race the suspension of the awaiter's coroutine in two
// orders: complete-then-suspend and suspend-then-complete. Supports both
// value payloads and T = void under a single primary template.
template <typename t_type>
class suspend_race_state final {
public:
    suspend_race_state() = default;
    suspend_race_state(const suspend_race_state&) = delete;
    suspend_race_state& operator=(const suspend_race_state&) = delete;
    suspend_race_state(suspend_race_state&&) = delete;
    suspend_race_state& operator=(suspend_race_state&&) = delete;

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

    template <typename u_type = t_type>
        requires(!std::is_void_v<u_type> && std::same_as<u_type, t_type>)
    [[nodiscard]] bool complete(u_type&& value) noexcept(std::is_nothrow_move_constructible_v<t_type>) {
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
                state_.template emplace<ready_after_suspend_type>(continuation, std::move(value));
            } catch (...) {
                state_.template emplace<suspended_type>(continuation);
                throw;
            }
            return true;
        }
        std::terminate();
    }

    [[nodiscard]] bool complete() noexcept
        requires std::is_void_v<t_type>
    {
        if (std::holds_alternative<pending_type>(state_)) {
            state_.template emplace<ready_before_suspend_type>();
            return false;
        }
        if (auto* suspended = std::get_if<suspended_type>(&state_)) {
            const auto continuation = suspended->continuation();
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
        return ready->continuation();
    }

    t_type take_value() & noexcept(std::is_void_v<t_type> || std::is_nothrow_move_constructible_v<t_type>) {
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

    [[nodiscard]] bool unconsumed_after_suspend() const noexcept {
        return std::holds_alternative<suspended_type>(state_) || std::holds_alternative<ready_after_suspend_type>(state_);
    }

    [[nodiscard]] auto take_ready_before_suspend() & noexcept(std::is_void_v<t_type> || std::is_nothrow_move_constructible_v<t_type>) {
        if constexpr (std::is_void_v<t_type>) {
            if (std::holds_alternative<ready_before_suspend_type>(state_)) {
                state_.template emplace<consumed_type>();
                return true;
            }
            return false;
        } else {
            if (auto* ready = std::get_if<ready_before_suspend_type>(&state_)) {
                std::optional<t_type> extracted(std::move(*ready).take_value());
                state_.template emplace<consumed_type>();
                return extracted;
            }
            return std::optional<t_type>{};
        }
    }
    auto take_ready_before_suspend() && = delete;

private:
    struct pending_type final {};
    struct consumed_type final {};
    struct unit_type final {};
    using storage_type = std::conditional_t<std::is_void_v<t_type>, unit_type, t_type>;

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
        ready_before_suspend_type() noexcept
            requires std::is_void_v<t_type>
        = default;

        template <typename u_type = t_type>
            requires(!std::is_void_v<u_type>)
        explicit ready_before_suspend_type(u_type&& value) noexcept(std::is_nothrow_move_constructible_v<u_type>) :
            value_(std::move(value)) {}

        t_type take_value() && noexcept(std::is_void_v<t_type> || std::is_nothrow_move_constructible_v<t_type>) {
            if constexpr (!std::is_void_v<t_type>) {
                return std::move(value_);
            }
        }

    private:
        [[no_unique_address]] storage_type value_{};
    };

    class ready_after_suspend_type final {
    public:
        explicit ready_after_suspend_type(std::coroutine_handle<> continuation) noexcept
            requires std::is_void_v<t_type>
            :
            continuation_(continuation) {}

        template <typename u_type = t_type>
            requires(!std::is_void_v<u_type>)
        ready_after_suspend_type(std::coroutine_handle<> continuation, u_type&& value) noexcept(std::is_nothrow_move_constructible_v<u_type>) :
            value_(std::move(value)),
            continuation_(continuation) {}

        [[nodiscard]] std::coroutine_handle<> continuation() const noexcept {
            return continuation_;
        }

        t_type take_value() && noexcept(std::is_void_v<t_type> || std::is_nothrow_move_constructible_v<t_type>) {
            if constexpr (!std::is_void_v<t_type>) {
                return std::move(value_);
            }
        }

    private:
        [[no_unique_address]] storage_type value_{};
        std::coroutine_handle<> continuation_;
    };

    using state_type = std::variant<pending_type, suspended_type, ready_before_suspend_type, ready_after_suspend_type, consumed_type>;

    state_type state_;
};

}  // namespace ruvia
