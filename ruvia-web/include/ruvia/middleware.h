#pragma once

#include <concepts>
#include <coroutine>
#include <cstddef>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>

#include "ruvia/borrowed_text.h"
#include "ruvia/function_ref.h"
#include "ruvia/move_only_function.h"
#include "ruvia/task.h"

namespace ruvia {

class context;
class buffered_context;
class stream_context;
class http_response;
class next;

using route_handler = function_ref<task<http_response>(buffered_context&)>;
using route_stream_handler = function_ref<task<void>(stream_context&)>;
using route_middleware = function_ref<task<void>(context&, next&)>;

// Declared before body admission, not executed as middleware. Route and
// group ceilings can only tighten the server limit; the strictest wins.
// Global use()/use_at() reject this route-only policy at compile time.
class body_limit final {
public:
    constexpr explicit body_limit(std::size_t max_bytes) :
        max_bytes_(max_bytes) {
        if (max_bytes_ == 0) {
            throw std::invalid_argument("body limit must be greater than 0");
        }
    }

    [[nodiscard]] constexpr std::size_t max_bytes() const noexcept {
        return max_bytes_;
    }

private:
    std::size_t max_bytes_;
};

namespace detail {

struct route_param_predicate;

[[nodiscard]] std::shared_ptr<const route_param_predicate> make_route_param_predicate(std::string_view name, move_only_function<bool(std::string_view) const> test);

}  // namespace detail

// Declares a parameter constraint on a dynamic route or group. The plan shares
// the immutable predicate across workers. Its argument is the decoded capture,
// borrowed for the call.
class where final {
public:
    where(std::string_view parameter, move_only_function<bool(std::string_view) const> test) :
        rule_(detail::make_route_param_predicate(parameter, std::move(test))) {}

    where(const where&) = default;
    where(where&&) noexcept = default;
    where& operator=(const where&) = default;
    where& operator=(where&&) noexcept = default;

private:
    friend struct detail::route_param_predicate;
    std::shared_ptr<const detail::route_param_predicate> rule_;
};

struct middleware_scope_options final {
    borrowed_text prefix_{};
};

namespace detail {
struct middleware_slot;
struct middleware_invocation;

template <typename policy_type>
inline constexpr bool is_route_matcher = std::same_as<std::remove_cvref_t<policy_type>, where>;

template <typename policy_type>
inline constexpr bool is_body_limit_policy = std::same_as<std::remove_cvref_t<policy_type>, body_limit>;

template <typename modifier_type>
inline constexpr bool is_model_validator_modifier = requires {
    typename std::remove_cvref_t<modifier_type>::ruvia_validation_body_type;
};

template <typename modifier_type>
concept declares_body_limit = requires { modifier_type::ruvia_request_body_limit_bytes; };

template <typename modifier_type>
concept valid_body_limit = requires {
    typename std::integral_constant<std::size_t, modifier_type::ruvia_request_body_limit_bytes>;
    requires(modifier_type::ruvia_request_body_limit_bytes > 0);
};
}  // namespace detail

class next final {
public:
    class awaitable final {
        class awaiter final {
        public:
            awaiter(const awaiter&) = delete;
            awaiter& operator=(const awaiter&) = delete;
            awaiter(awaiter&&) = delete;
            awaiter& operator=(awaiter&&) = delete;

            [[nodiscard]] bool await_ready() const noexcept {
                return invocation_ == nullptr;
            }

            [[nodiscard]] std::coroutine_handle<> await_suspend(std::coroutine_handle<> continuation) noexcept;
            void await_resume();

            const awaiter* operator&() const = delete;
            awaiter* operator&() = delete;

        private:
            friend class awaitable;

            explicit awaiter(detail::middleware_invocation* invocation) noexcept :
                invocation_(invocation) {}

            detail::middleware_invocation* invocation_;
        };

    public:
        awaitable(const awaitable&) = delete;
        awaitable& operator=(const awaitable&) = delete;
        awaitable(awaitable&&) = delete;
        awaitable& operator=(awaitable&&) = delete;

        [[nodiscard]] awaiter operator co_await() &&;
        [[nodiscard]] auto operator co_await() & = delete;
        [[nodiscard]] auto operator co_await() const& = delete;
        [[nodiscard]] auto operator co_await() const&& = delete;
        const awaitable* operator&() const = delete;
        awaitable* operator&() = delete;

    private:
        friend class next;

        awaitable(detail::middleware_slot& slot, bool first) noexcept :
            slot_(slot),
            first_(first) {}

        detail::middleware_slot& slot_;
        bool first_;
    };

    next(const next&) = delete;
    next& operator=(const next&) = delete;
    next(next&&) = delete;
    next& operator=(next&&) = delete;

    [[nodiscard]] awaitable operator()() &;
    [[nodiscard]] awaitable operator()() const& = delete;
    [[nodiscard]] awaitable operator()() && = delete;
    [[nodiscard]] awaitable operator()() const&& = delete;
    const next* operator&() const = delete;
    next* operator&() = delete;

private:
    friend struct detail::middleware_slot;

    explicit next(detail::middleware_slot& slot) noexcept :
        slot_(slot) {}

    detail::middleware_slot& slot_;
    bool invoked_{false};
};

// A middleware is any final class with a public
//     task<void> invoke(context&, next&) [const]
// member. It derives from nothing: the framework composes it through per-type
// entry points and reads its route properties from static members. A
// middleware either selects a response with c.response().set() or awaits
// next(). Only the latter enters the remaining middleware and handler.
template <typename middleware_type>
concept middleware = std::is_class_v<middleware_type> && std::is_final_v<middleware_type> && (requires { static_cast<task<void> (middleware_type::*)(context&, next&)>(&middleware_type::invoke); } || requires { static_cast<task<void> (middleware_type::*)(context&, next&) const>(&middleware_type::invoke); });
template <typename policy_type>
concept route_policy = std::is_class_v<policy_type> && std::is_final_v<policy_type> && !middleware<policy_type> &&
    !detail::is_model_validator_modifier<policy_type> && (detail::is_route_matcher<policy_type> || detail::is_body_limit_policy<policy_type> || detail::valid_body_limit<policy_type>);

template <typename modifier_type>
concept route_modifier = route_policy<std::remove_cvref_t<modifier_type>> ||
    (middleware<std::remove_cvref_t<modifier_type>> &&
        (!detail::declares_body_limit<std::remove_cvref_t<modifier_type>> || detail::valid_body_limit<std::remove_cvref_t<modifier_type>>));

}  // namespace ruvia
