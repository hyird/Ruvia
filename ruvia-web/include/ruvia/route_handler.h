#pragma once

#include <concepts>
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
    (!std::is_void_v<t_type>) &&
    (!std::same_as<std::remove_cvref_t<t_type>, http_response>) &&
    (!unwrapped_task<std::remove_cvref_t<t_type>>::is_task) &&
    json_serializable<std::remove_cvref_t<t_type>>;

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

    template <typename owner_type, typename result_type>
    static auto signature(result_type (owner_type::*)(http_handler_context<result_type>&, const model_types&...)) -> result_type;
    template <typename owner_type, typename result_type>
    static auto signature(result_type (owner_type::*)(http_handler_context<result_type>&, const model_types&...) const) -> result_type;
    template <typename owner_type, typename result_type>
    static auto signature(result_type (owner_type::*)(http_handler_context<result_type>&, const model_types&...) &) -> result_type;
    template <typename owner_type, typename result_type>
    static auto signature(result_type (owner_type::*)(http_handler_context<result_type>&, const model_types&...) const&) -> result_type;

    template <typename session_type, typename owner_type>
    static void upgrade_signature(task<void> (owner_type::*)(upgraded_context&, session_type&, const model_types&...));
    template <typename session_type, typename owner_type>
    static void upgrade_signature(task<void> (owner_type::*)(upgraded_context&, session_type&, const model_types&...) const);
    template <typename session_type, typename owner_type>
    static void upgrade_signature(task<void> (owner_type::*)(upgraded_context&, session_type&, const model_types&...) &);
    template <typename session_type, typename owner_type>
    static void upgrade_signature(task<void> (owner_type::*)(upgraded_context&, session_type&, const model_types&...) const&);

    template <typename callback, typename context_type, typename... target_type>
    static decltype(auto) invoke(callback&& fn, context_type& c, target_type&&... target) {
        return std::invoke(std::forward<callback>(fn), std::forward<target_type>(target)..., c, validated_model<model_types>(c)...);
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
