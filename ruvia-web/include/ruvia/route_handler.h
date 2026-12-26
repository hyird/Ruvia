#pragma once

#include <concepts>
#include <cstddef>
#include <functional>
#include <type_traits>
#include <utility>

#include "ruvia/context.h"
#include "ruvia/http_response.h"
#include "ruvia/middleware.h"
#include "ruvia/move_only_function.h"
#include "ruvia/task.h"
#include "ruvia/validation_issue.h"

namespace ruvia {

using router_handler = move_only_function<task<http_response>(buffered_context&)>;
using router_stream_handler = move_only_function<task<void>(stream_context&)>;

namespace detail {

template <typename t_type>
struct unwrapped_task final {
    using type = t_type;
    static constexpr bool is_task = false;
};
template <typename t_type>
struct unwrapped_task<task<t_type>> final {
    using type = t_type;
    static constexpr bool is_task = true;
};

template <typename t_type>
concept json_route_model =
    (!std::is_void_v<t_type> && !std::is_reference_v<t_type>) &&
    (!std::same_as<std::remove_cvref_t<t_type>, http_response>) &&
    (!unwrapped_task<std::remove_cvref_t<t_type>>::is_task) &&
    json_serializable<std::remove_cvref_t<t_type>> &&
    // The handler's locals are already gone when the adapter calls json().
    // Borrowed output must instead be encoded explicitly while its owner lives.
    (!requires { requires json_model_codec<std::remove_cvref_t<t_type>>::borrows_storage; });

template <typename t_type>
inline constexpr bool is_stream_http_return = std::same_as<t_type, task<void>> || std::same_as<t_type, void>;

template <typename result_type>
using http_handler_context = std::conditional_t<is_stream_http_return<result_type>, stream_context, buffered_context>;

}  // namespace detail

// Both controller members and explicit router callbacks accept these results.
template <typename t_type>
concept valid_http_handler_return =
    detail::is_stream_http_return<t_type> ||
    std::same_as<t_type, task<http_response>> ||
    std::same_as<t_type, http_response> ||
    detail::json_route_model<typename detail::unwrapped_task<t_type>::type>;

namespace detail {

// Only route and enclosing group validators supply typed arguments. Each
// middleware owns its validated value until its downstream task completes.
template <typename... model_types>
struct route_model_arguments final {
    template <typename... inner_types>
    constexpr auto operator+(route_model_arguments<inner_types...>) const noexcept {
        return route_model_arguments<model_types..., inner_types...>{};
    }
};

// A controller supplies a member at compile time and its worker-local instance
// at dispatch. For an explicit route the target itself is the owned callable.
template <typename target_type, typename models, typename session_type = void, auto member = nullptr>
struct route_binding;

template <typename target_type, typename... model_types, typename session_type, auto member>
struct route_binding<target_type, route_model_arguments<model_types...>, session_type, member> final {
private:
    static constexpr bool is_member = !std::same_as<decltype(member), std::nullptr_t>;
    static constexpr bool upgraded = !std::is_void_v<session_type>;

    template <typename... args>
        requires((is_member && std::invocable<decltype(member), target_type&, args&...>) || (!is_member && std::invocable<target_type&, args&...>))
    static decltype(auto) call(target_type& target, args&... values) {
        if constexpr (is_member) {
            return std::invoke(member, target, values...);
        } else {
            return std::invoke(target, values...);
        }
    }

    template <typename signature>
    static consteval bool matches_member() {
        if constexpr (is_member) {
            return std::is_convertible_v<decltype(member), signature>;
        } else {
            return requires { static_cast<signature>(&target_type::operator()); };
        }
    }

    // Invocability alone would allow a shared base, a const session, or
    // copies/conversions of the validated models. Require the exact arguments.
    template <typename role, typename... args>
    static consteval bool matches() {
        if constexpr (!requires(target_type& target, role& c, args&... values) { call(target, c, values...); }) {
            return false;
        } else {
            using result = decltype(call(std::declval<target_type&>(), std::declval<role&>(), std::declval<args&>()...));
            using signature = result(role&, args & ...);
            if constexpr (upgraded ? !std::same_as<result, task<void>> : (!valid_http_handler_return<result> || !std::same_as<role, http_handler_context<result>>)) {
                return false;
            } else if constexpr (!is_member && is_move_only_function_v<target_type>) {
                return []<typename stored>(move_only_function<stored>*) {
                    return std::same_as<typename function_signature<stored>::plain_type, signature>;
                }(static_cast<target_type*>(nullptr));
            } else if constexpr (std::is_class_v<target_type>) {
                return matches_member<result (target_type::*)(role&, args&...)>() ||
                    matches_member<result (target_type::*)(role&, args&...) const>() ||
                    matches_member<result (target_type::*)(role&, args&...) &>() ||
                    matches_member<result (target_type::*)(role&, args&...) const&>();
            } else {
                return std::is_convertible_v<target_type, signature*>;
            }
        }
    }

    template <typename... roles>
    static constexpr bool consumes_models = sizeof...(model_types) != 0 && matches<roles..., const model_types...>();

    template <typename... roles>
    static consteval bool accepts() {
        if constexpr (consumes_models<roles...>) {
            return true;
        } else {
            return matches<roles...>();
        }
    }

    static constexpr bool buffered = [] {
        if constexpr (upgraded) {
            return false;
        } else {
            return accepts<buffered_context>();
        }
    }();

public:
    using context_type = std::conditional_t<buffered, buffered_context, stream_context>;
    using task_type = std::conditional_t<buffered, task<http_response>, task<void>>;

    static consteval bool valid() {
        if constexpr (upgraded) {
            return accepts<upgraded_context, session_type>();
        } else {
            return buffered != accepts<stream_context>();
        }
    }

private:
    static decltype(auto) invoke(target_type& target, context_type& c) {
        auto apply = [&]<typename... roles>(roles&... args) -> decltype(auto) {
            if constexpr (consumes_models<roles...>) {
                return call(target, args..., validated_model<model_types>(c)...);
            } else {
                // Omission affects injection only; all validators still run upstream.
                return call(target, args...);
            }
        };
        if constexpr (upgraded) {
            auto [upgraded_context_value, session] = require_route_upgrade<session_type>(c);
            return apply(upgraded_context_value, session);
        } else {
            return apply(c);
        }
    }

    // Probe the adapter only after valid() accepted the exact handler signature.
    // A data member initializer can instantiate invoke() during constraint checks.
    static consteval bool native_task() {
        return std::same_as<decltype(invoke(std::declval<target_type&>(), std::declval<context_type&>())), task_type>;
    }

    static task_type adapt_http(target_type& target, context_type& c) {
        using result = decltype(invoke(target, c));
        if constexpr (std::same_as<result, void>) {
            invoke(target, c);
            co_return;
        } else if constexpr (std::same_as<result, http_response>) {
            co_return invoke(target, c);
        } else if constexpr (unwrapped_task<result>::is_task) {
            co_return c.json(co_await invoke(target, c));
        } else {
            co_return c.json(invoke(target, c));
        }
    }

public:
    static consteval bool direct() {
        if constexpr (upgraded) {
            return false;
        } else {
            return native_task() && !consumes_models<context_type>;
        }
    }

    // Forward native tasks as-is. Only synchronous results and JSON
    // serialization need an adapter coroutine.
    [[nodiscard]] static task_type dispatch(target_type& target, context_type& c) {
        if constexpr (native_task()) {
            return invoke(target, c);
        } else {
            return adapt_http(target, c);
        }
    }
};

template <route_modifier modifier_type>
constexpr auto modifier_models() noexcept {
    if constexpr (is_model_validator_modifier<modifier_type>) {
        return route_model_arguments<typename std::remove_cvref_t<modifier_type>::ruvia_validation_body_type>{};
    } else {
        return route_model_arguments<>{};
    }
}

template <route_modifier... modifier_types>
constexpr auto route_models() noexcept {
    return (route_model_arguments<>{} + ... + modifier_models<modifier_types>());
}

}  // namespace detail

}  // namespace ruvia
