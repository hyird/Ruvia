#pragma once

#include <concepts>
#include <cstddef>
#include <functional>
#include <tuple>
#include <type_traits>
#include <utility>

#include "ruvia/context.h"
#include "ruvia/detail/route_registration.h"
#include "ruvia/http_response.h"
#include "ruvia/middleware.h"
#include "ruvia/model_binding.h"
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
    (!requires { requires json_model_codec<std::remove_cvref_t<t_type>>::borrows_storage; });

template <typename t_type>
inline constexpr bool is_stream_http_return = std::same_as<t_type, task<void>> || std::same_as<t_type, void>;

template <typename result_type>
using http_handler_context = std::conditional_t<is_stream_http_return<result_type>, stream_context, buffered_context>;

}  // namespace detail

template <typename t_type>
concept valid_http_handler_return =
    detail::is_stream_http_return<t_type> ||
    std::same_as<t_type, task<http_response>> ||
    std::same_as<t_type, http_response> ||
    detail::json_route_model<typename detail::unwrapped_task<t_type>::type>;

namespace detail {

template <typename... types>
struct route_type_list final {
    static constexpr std::size_t size = sizeof...(types);
};

template <typename needle, typename list>
struct route_type_list_contains : std::false_type {};

template <typename needle, typename... types>
struct route_type_list_contains<needle, route_type_list<types...>> : std::bool_constant<(std::same_as<needle, types> || ...)> {};

template <typename needle, typename list>
inline constexpr bool route_type_list_contains_v = route_type_list_contains<needle, list>::value;

template <typename list>
struct route_type_list_unique : std::true_type {};

template <typename head, typename... tail>
struct route_type_list_unique<route_type_list<head, tail...>> : std::bool_constant<!route_type_list_contains_v<head, route_type_list<tail...>> && route_type_list_unique<route_type_list<tail...>>::value> {};

template <typename list>
inline constexpr bool route_type_list_unique_v = route_type_list_unique<list>::value;

template <typename left, typename right>
struct route_type_list_concat;

template <typename... left, typename... right>
struct route_type_list_concat<route_type_list<left...>, route_type_list<right...>> final {
    using type = route_type_list<left..., right...>;
};

template <typename source, typename excluded>
struct route_type_list_difference;

template <typename excluded>
struct route_type_list_difference<route_type_list<>, excluded> final {
    using type = route_type_list<>;
};

template <typename head, typename... tail, typename excluded>
struct route_type_list_difference<route_type_list<head, tail...>, excluded> final {
    using rest = typename route_type_list_difference<route_type_list<tail...>, excluded>::type;
    using type = std::conditional_t<route_type_list_contains_v<head, excluded>, rest, typename route_type_list_concat<route_type_list<head>, rest>::type>;
};

template <typename list>
struct route_type_list_first final {
    using type = void;
};

template <typename head, typename... tail>
struct route_type_list_first<route_type_list<head, tail...>> final {
    using type = head;
};

// Track both the explicitly validated model types and whether any explicit
// modifier on the group/route already reads the request body.
template <bool has_body_binder_value, typename... model_types>
struct route_model_arguments final {
    static constexpr bool has_body_binder = has_body_binder_value;
    using models_list = route_type_list<model_types...>;

    template <bool other_body_binder, typename... inner_types>
    constexpr auto operator+(route_model_arguments<other_body_binder, inner_types...>) const noexcept {
        return route_model_arguments<has_body_binder_value || other_body_binder, model_types..., inner_types...>{};
    }
};

template <typename modifier_type>
constexpr bool modifier_reads_request_body() noexcept {
    if constexpr (requires { std::remove_cvref_t<modifier_type>::ruvia_reads_request_body; }) {
        return std::remove_cvref_t<modifier_type>::ruvia_reads_request_body;
    } else {
        return false;
    }
}

template <route_modifier modifier_type>
constexpr auto modifier_models() noexcept {
    if constexpr (is_model_validator_modifier<modifier_type>) {
        return route_model_arguments<modifier_reads_request_body<modifier_type>(), typename std::remove_cvref_t<modifier_type>::ruvia_validation_body_type>{};
    } else {
        return route_model_arguments<false>{};
    }
}

template <route_modifier... modifier_types>
constexpr auto route_models() noexcept {
    return (route_model_arguments<false>{} + ... + modifier_models<modifier_types>());
}

// Extract exact return type and parameter list from member pointers, function
// pointers, move_only_function, and non-overloaded callables/lambdas.
template <typename t_type>
struct member_function_traits final {
    static constexpr bool valid = false;
};

#define RUVIA_DETAIL_MEMBER_TRAITS(qualifiers)                                                   \
    template <typename result_type, typename class_type, typename... args_types>                 \
    struct member_function_traits<result_type (class_type::*)(args_types...) qualifiers> final { \
        static constexpr bool valid = true;                                                      \
        using owner_type = class_type;                                                           \
        using return_type = result_type;                                                         \
        using args_list = route_type_list<args_types...>;                                        \
    };

RUVIA_DETAIL_MEMBER_TRAITS()
RUVIA_DETAIL_MEMBER_TRAITS(const)
RUVIA_DETAIL_MEMBER_TRAITS(&)
RUVIA_DETAIL_MEMBER_TRAITS(const&)
RUVIA_DETAIL_MEMBER_TRAITS(noexcept)
RUVIA_DETAIL_MEMBER_TRAITS(const noexcept)
RUVIA_DETAIL_MEMBER_TRAITS(& noexcept)
RUVIA_DETAIL_MEMBER_TRAITS(const& noexcept)

#undef RUVIA_DETAIL_MEMBER_TRAITS

template <typename t_type>
struct handler_signature final {
    static constexpr bool valid = false;
    static constexpr bool is_member = false;
};

template <typename result_type, typename class_type, typename... args_types>
struct handler_signature<result_type (class_type::*)(args_types...)> final {
    static constexpr bool valid = true;
    static constexpr bool is_member = true;
    using controller_type = class_type;
    using return_type = result_type;
    using args_list = route_type_list<args_types...>;
};
template <typename result_type, typename class_type, typename... args_types>
struct handler_signature<result_type (class_type::*)(args_types...) const> final {
    static constexpr bool valid = true;
    static constexpr bool is_member = true;
    using controller_type = class_type;
    using return_type = result_type;
    using args_list = route_type_list<args_types...>;
};
template <typename result_type, typename class_type, typename... args_types>
struct handler_signature<result_type (class_type::*)(args_types...) &> final {
    static constexpr bool valid = true;
    static constexpr bool is_member = true;
    using controller_type = class_type;
    using return_type = result_type;
    using args_list = route_type_list<args_types...>;
};
template <typename result_type, typename class_type, typename... args_types>
struct handler_signature<result_type (class_type::*)(args_types...) const&> final {
    static constexpr bool valid = true;
    static constexpr bool is_member = true;
    using controller_type = class_type;
    using return_type = result_type;
    using args_list = route_type_list<args_types...>;
};
template <typename result_type, typename class_type, typename... args_types>
struct handler_signature<result_type (class_type::*)(args_types...) noexcept> final {
    static constexpr bool valid = true;
    static constexpr bool is_member = true;
    using controller_type = class_type;
    using return_type = result_type;
    using args_list = route_type_list<args_types...>;
};
template <typename result_type, typename class_type, typename... args_types>
struct handler_signature<result_type (class_type::*)(args_types...) const noexcept> final {
    static constexpr bool valid = true;
    static constexpr bool is_member = true;
    using controller_type = class_type;
    using return_type = result_type;
    using args_list = route_type_list<args_types...>;
};
template <typename result_type, typename class_type, typename... args_types>
struct handler_signature<result_type (class_type::*)(args_types...) & noexcept> final {
    static constexpr bool valid = true;
    static constexpr bool is_member = true;
    using controller_type = class_type;
    using return_type = result_type;
    using args_list = route_type_list<args_types...>;
};
template <typename result_type, typename class_type, typename... args_types>
struct handler_signature<result_type (class_type::*)(args_types...) const & noexcept> final {
    static constexpr bool valid = true;
    static constexpr bool is_member = true;
    using controller_type = class_type;
    using return_type = result_type;
    using args_list = route_type_list<args_types...>;
};

template <typename result_type, typename... args_types>
struct handler_signature<result_type (*)(args_types...)> final {
    static constexpr bool valid = true;
    static constexpr bool is_member = false;
    using return_type = result_type;
    using args_list = route_type_list<args_types...>;
};

template <typename result_type, typename... args_types>
struct handler_signature<result_type (*)(args_types...) noexcept> final {
    static constexpr bool valid = true;
    static constexpr bool is_member = false;
    using return_type = result_type;
    using args_list = route_type_list<args_types...>;
};

template <typename sig_type>
struct plain_function_decomp final {
    static constexpr bool valid = false;
};

template <typename result_type, typename... args_types>
struct plain_function_decomp<result_type(args_types...)> final {
    static constexpr bool valid = true;
    using return_type = result_type;
    using args_list = route_type_list<args_types...>;
};

template <typename stored_signature>
struct handler_signature<move_only_function<stored_signature>> final {
    using decomp = plain_function_decomp<typename function_signature<stored_signature>::plain_type>;
    static constexpr bool valid = decomp::valid;
    static constexpr bool is_member = false;
    using return_type = typename decomp::return_type;
    using args_list = typename decomp::args_list;
};

template <typename functor_type>
    requires(std::is_class_v<functor_type> && !is_move_only_function_v<functor_type> && requires { &functor_type::operator(); } && member_function_traits<decltype(&functor_type::operator())>::valid)
struct handler_signature<functor_type> final {
    using op = member_function_traits<decltype(&functor_type::operator())>;
    static constexpr bool valid = true;
    static constexpr bool is_member = false;
    using return_type = typename op::return_type;
    using args_list = typename op::args_list;
};

template <typename param_type>
inline constexpr bool is_const_model_ref = std::is_lvalue_reference_v<param_type> && std::is_const_v<std::remove_reference_t<param_type>> && !std::is_volatile_v<std::remove_reference_t<param_type>>;

template <typename list>
struct extract_model_params final {
    static constexpr bool valid = false;
    using models = route_type_list<>;
};

template <typename... params>
struct extract_model_params<route_type_list<params...>> final {
    static constexpr bool valid = (is_const_model_ref<params> && ...) && route_type_list_unique_v<route_type_list<std::remove_cvref_t<params>...>>;
    using models = route_type_list<std::remove_cvref_t<params>...>;
};

// Decompose handler parameters into role prefix + requested model parameters.
template <typename session_type, typename return_type, typename args_list>
struct parse_route_params final {
    static constexpr bool valid = false;
    static constexpr bool buffered = false;
    using requested_models = route_type_list<>;
};

// HTTP buffered or streaming route: `(Context&, const Models&...) -> Return`.
template <typename return_type, typename first_arg, typename... rest_args>
struct parse_route_params<void, return_type, route_type_list<first_arg, rest_args...>> final {
    static constexpr bool valid_return = valid_http_handler_return<return_type>;
    using expected_context = http_handler_context<return_type>;
    static constexpr bool valid_context = std::same_as<first_arg, expected_context&>;
    using models_check = extract_model_params<route_type_list<rest_args...>>;
    static constexpr bool valid = valid_return && valid_context && models_check::valid;
    static constexpr bool buffered = !is_stream_http_return<return_type>;
    using requested_models = typename models_check::models;
};

// Upgraded route (WebSocket or CONNECT tunnel): `(upgraded_context&, Session&, const Models&...) -> task<void>`.
template <typename session_type, typename return_type, typename first_arg, typename second_arg, typename... rest_args>
    requires(!std::is_void_v<session_type>)
struct parse_route_params<session_type, return_type, route_type_list<first_arg, second_arg, rest_args...>> final {
    using models_check = extract_model_params<route_type_list<rest_args...>>;
    static constexpr bool valid = std::same_as<return_type, task<void>> &&
        std::same_as<first_arg, upgraded_context&> &&
        std::same_as<second_arg, session_type&> &&
        models_check::valid;
    static constexpr bool buffered = false;
    using requested_models = typename models_check::models;
};

template <typename raw_handler_type, typename explicit_models_type, typename session_type, bool allow_auto_json_body>
struct route_binding final {
private:
    using handler_type = std::decay_t<raw_handler_type>;
    using sig = handler_signature<handler_type>;

    static consteval bool check_controller() {
        if constexpr (!sig::valid || !sig::is_member) {
            return true;
        } else {
            using ctrl = typename sig::controller_type;
            return std::is_final_v<ctrl> && std::is_default_constructible_v<ctrl>;
        }
    }

    static consteval auto parse_params() {
        if constexpr (!sig::valid) {
            return parse_route_params<session_type, void, route_type_list<>>{};
        } else {
            return parse_route_params<session_type, typename sig::return_type, typename sig::args_list>{};
        }
    }

    using parsed = decltype(parse_params());
    using explicit_list = typename explicit_models_type::models_list;
    using requested_list = typename parsed::requested_models;
    using unbound_list = typename route_type_list_difference<requested_list, explicit_list>::type;

    static consteval bool check_models() {
        if constexpr (!parsed::valid) {
            return false;
        } else if constexpr (unbound_list::size == 0) {
            return true;
        } else if constexpr (unbound_list::size == 1 && allow_auto_json_body && !explicit_models_type::has_body_binder) {
            using candidate = typename route_type_list_first<unbound_list>::type;
            return request_json_input<candidate>;
        } else {
            return false;
        }
    }

    static constexpr bool upgraded = !std::is_void_v<session_type>;

public:
    static constexpr bool is_member = sig::is_member;
    static constexpr bool buffered = parsed::buffered;
    using context_type = std::conditional_t<buffered, buffered_context, stream_context>;
    using task_type = std::conditional_t<buffered, task<http_response>, task<void>>;
    using auto_body_model_type = std::conditional_t<
        parsed::valid && unbound_list::size == 1 && allow_auto_json_body && !explicit_models_type::has_body_binder,
        typename route_type_list_first<unbound_list>::type,
        void>;
    using invoke_fn_type = std::conditional_t<buffered, route_handler::invoke_type, route_stream_handler::invoke_type>;

    static consteval bool valid() {
        return sig::valid && check_controller() && check_models();
    }

    static auto controller_type_descriptor() noexcept
        requires(is_member && valid())
    {
        return controller_descriptor_of<typename sig::controller_type>();
    }

private:
    template <typename invoke_callable, typename... model_types>
    static decltype(auto) invoke_with_models(invoke_callable&& fn, context_type& c, route_type_list<model_types...>) {
        if constexpr (upgraded) {
            auto [upgraded_context_value, session] = require_route_upgrade<session_type>(c);
            return fn(upgraded_context_value, session, validated_model<model_types>(c)...);
        } else {
            return fn(c, validated_model<model_types>(c)...);
        }
    }

    template <typename invoke_callable>
    static task_type adapt_result(invoke_callable fn, context_type& c) {
        using result = typename sig::return_type;
        if constexpr (std::same_as<result, void>) {
            invoke_with_models(fn, c, requested_list{});
            co_return;
        } else if constexpr (std::same_as<result, http_response>) {
            co_return invoke_with_models(fn, c, requested_list{});
        } else if constexpr (unwrapped_task<result>::is_task) {
            co_return response::json(co_await invoke_with_models(fn, c, requested_list{}));
        } else {
            co_return response::json(invoke_with_models(fn, c, requested_list{}));
        }
    }

    template <typename invoke_callable>
    static task_type dispatch_callable(invoke_callable&& fn, context_type& c) {
        if constexpr (std::same_as<typename sig::return_type, task_type>) {
            return invoke_with_models(fn, c, requested_list{});
        } else {
            return adapt_result(std::forward<invoke_callable>(fn), c);
        }
    }

public:
    [[nodiscard]] static invoke_fn_type thunk() noexcept
        requires(valid())
    {
        if constexpr (is_member) {
            using ctrl = typename sig::controller_type;
            return +[](void* raw_target, context_type& c) -> task_type {
                const auto& bound = *static_cast<const bound_route_target*>(raw_target);
                auto& instance = *static_cast<ctrl*>(bound.instance_);
                const auto member = bound.action_->template as<handler_type>();
                return dispatch_callable(
                    [&instance, member](auto&... args) -> decltype(auto) {
                    return (instance.*member)(args...);
                },
                    c);
            };
        } else {
            return +[](void* raw_target, context_type& c) -> task_type {
                const auto& bound = *static_cast<const bound_route_target*>(raw_target);
                auto& callable = *static_cast<handler_type*>(bound.instance_);
                return dispatch_callable(
                    [&callable](auto&... args) -> decltype(auto) {
                    return std::invoke(callable, args...);
                },
                    c);
            };
        }
    }
};

}  // namespace detail

}  // namespace ruvia
