#pragma once

#include <array>
#include <concepts>
#include <cstddef>
#include <functional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "ruvia/borrowed_text.h"
#include "ruvia/context.h"
#include "ruvia/detail/route_registration.h"
#include "ruvia/function_ref.h"
#include "ruvia/http_message.h"
#include "ruvia/http_response.h"
#include "ruvia/http_tunnel.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/middleware.h"
#include "ruvia/model_binding.h"
#include "ruvia/route_handler.h"
#include "ruvia/task.h"
#include "ruvia/websocket.h"

namespace ruvia {

class routes;
template <typename... group_models>
class route_group;

namespace detail {

struct route_body_bound_tag final {};

[[nodiscard]] constexpr bool supports_implicit_json_body(http_known_method method) noexcept {
    return method == http_known_method::post || method == http_known_method::put || method == http_known_method::patch;
}

template <typename modifier_type>
concept copyable_route_modifier = route_modifier<std::remove_cvref_t<modifier_type>> && std::copy_constructible<std::remove_cvref_t<modifier_type>>;

template <typename tuple_type, std::size_t... indices>
constexpr bool all_tuple_copyable_route_modifiers(std::index_sequence<indices...>) noexcept {
    return (copyable_route_modifier<std::tuple_element_t<indices, tuple_type>> && ...);
}

template <typename config_type, typename tuple_type, std::size_t... indices>
constexpr std::size_t count_upgrade_configs(std::index_sequence<indices...>) noexcept {
    if constexpr (std::is_void_v<config_type>) {
        return 0;
    } else {
        return ((std::same_as<std::remove_cvref_t<std::tuple_element_t<indices, tuple_type>>, config_type> ? 1U : 0U) + ... + 0U);
    }
}

template <typename config_type, typename element_type>
constexpr bool valid_trailing_route_arg() noexcept {
    using raw = std::remove_cvref_t<element_type>;
    if constexpr (!std::is_void_v<config_type> && std::same_as<raw, config_type>) {
        return true;
    } else {
        return copyable_route_modifier<element_type>;
    }
}

template <typename config_type, typename tuple_type, std::size_t... indices>
constexpr bool valid_trailing_route_args(std::index_sequence<indices...> seq) noexcept {
    return count_upgrade_configs<config_type, tuple_type>(seq) <= 1U && (valid_trailing_route_arg<config_type, std::tuple_element_t<indices, tuple_type>>() && ...);
}

template <typename config_type, typename element_type>
constexpr auto single_trailing_models() noexcept {
    using raw = std::remove_cvref_t<element_type>;
    if constexpr (!std::is_void_v<config_type> && std::same_as<raw, config_type>) {
        return route_model_arguments<false>{};
    } else {
        return modifier_models<raw>();
    }
}

template <typename config_type, typename tuple_type, typename... template_modifiers, std::size_t... indices>
constexpr auto merged_trailing_models(std::index_sequence<indices...>) noexcept {
    return (route_models<template_modifiers...>() + ... + single_trailing_models<config_type, std::tuple_element_t<indices, tuple_type>>());
}

template <typename config_type, typename... template_modifiers, typename tuple_type, std::size_t... indices>
[[nodiscard]] std::vector<controller_middleware_descriptor> build_trailing_descriptors(std::span<const controller_middleware_descriptor> group_descriptors, tuple_type& args, std::index_sequence<indices...>) {
    std::vector<controller_middleware_descriptor> result;
    result.reserve(group_descriptors.size() + sizeof...(template_modifiers) + sizeof...(indices) + 1U);
    result.insert(result.end(), group_descriptors.begin(), group_descriptors.end());
    (result.push_back(make_route_modifier_descriptor<template_modifiers>()), ...);
    auto append_one = [&]<std::size_t i>() {
        using elem_type = std::tuple_element_t<i, tuple_type>;
        using raw = std::remove_cvref_t<elem_type>;
        if constexpr (std::is_void_v<config_type> || !std::same_as<raw, config_type>) {
            result.push_back(make_route_modifier_descriptor_value(std::forward<elem_type>(std::get<i>(args))));
        }
    };
    (append_one.template operator()<indices>(), ...);
    return result;
}

template <typename config_type, typename tuple_type, std::size_t... indices>
[[nodiscard]] config_type extract_upgrade_config(tuple_type& args, std::index_sequence<indices...>) {
    config_type result{};
    auto take_one = [&]<std::size_t i>() {
        using elem_type = std::tuple_element_t<i, tuple_type>;
        if constexpr (std::same_as<std::remove_cvref_t<elem_type>, config_type>) {
            result = std::forward<elem_type>(std::get<i>(args));
        }
    };
    (take_one.template operator()<indices>(), ...);
    return result;
}

template <typename config_type, typename... types>
struct first_is_upgrade_config : std::false_type {};

template <typename config_type, typename first_type, typename... rest_types>
struct first_is_upgrade_config<config_type, first_type, rest_types...> : std::bool_constant<std::same_as<std::remove_cvref_t<first_type>, config_type>> {};

template <typename config_type, typename... types>
inline constexpr bool first_is_upgrade_config_v = first_is_upgrade_config<config_type, types...>::value;

// Validates `(handler, trailing...)` where trailing args are zero or more
// copyable route modifiers (and, for upgrade routes, at most one config).
template <typename session_type, bool allow_auto_json_body, typename prefix_models, typename fn_type, typename trailing_tuple, typename... template_modifiers>
struct route_call_binding final {
    using config_type = std::conditional_t<
        std::is_void_v<session_type>,
        void,
        std::conditional_t<std::same_as<session_type, websocket>, websocket_route_config, http_tunnel_route_config>>;
    static constexpr auto trailing_count = std::tuple_size_v<trailing_tuple>;
    static constexpr auto trailing_indices = std::make_index_sequence<trailing_count>{};

    static consteval bool valid_trailing() {
        return valid_trailing_route_args<config_type, trailing_tuple>(trailing_indices);
    }

    static consteval auto binding() {
        using models = decltype(prefix_models{} + merged_trailing_models<config_type, trailing_tuple, template_modifiers...>(trailing_indices));
        return route_binding<std::decay_t<fn_type>, models, session_type, allow_auto_json_body>{};
    }

    static consteval bool valid() {
        if constexpr (!valid_trailing()) {
            return false;
        } else {
            return !route_modifier<std::remove_cvref_t<fn_type>> &&
                std::constructible_from<std::decay_t<fn_type>, fn_type> &&
                decltype(binding())::valid();
        }
    }
};

template <typename models_arg>
struct route_group_for_models;

template <typename... model_types>
struct route_group_for_models<route_model_arguments<false, model_types...>> final {
    using type = route_group<model_types...>;
};

template <typename... model_types>
struct route_group_for_models<route_model_arguments<true, model_types...>> final {
    using type = route_group<route_body_bound_tag, model_types...>;
};

template <typename prefix_models, typename tuple_type, std::size_t mod_count, typename... template_modifiers>
using route_group_for_prefix_t = typename route_group_for_models<
    decltype(prefix_models{} + merged_trailing_models<void, tuple_type, template_modifiers...>(std::make_index_sequence<mod_count>{}))>::type;

template <typename... group_models>
struct group_models_to_arguments final {
    using type = route_model_arguments<false, group_models...>;
};

template <typename... group_models>
struct group_models_to_arguments<route_body_bound_tag, group_models...> final {
    using type = route_model_arguments<true, group_models...>;
};

template <typename callback_type, typename group_type>
concept valid_group_callback = std::invocable<callback_type&, group_type&> && (!route_modifier<std::remove_cvref_t<callback_type>>);

// Shared registration mechanics binding any handler (member pointer or
// callable) into a detail::route_collection.
struct route_sink_registrar final {
    template <bool allow_auto_json_body, typename prefix_models, route_modifier... template_modifiers, typename fn_type, typename... trailing_types>
    static void register_http(route_collection& target, std::span<const controller_middleware_descriptor> prefix_descriptors, std::string method, std::string path, fn_type&& handler, trailing_types&&... trailing) {
        if (classify_http_method(method) == http_known_method::connect) {
            throw std::invalid_argument("CONNECT routes must use connect() or connect_protocol()");
        }
        auto tuple = std::forward_as_tuple(std::forward<trailing_types>(trailing)...);
        using call = route_call_binding<void, allow_auto_json_body, prefix_models, fn_type&&, decltype(tuple), template_modifiers...>;
        using binding = decltype(call::binding());
        if constexpr (!std::is_void_v<typename binding::auto_body_model_type>) {
            if (!supports_implicit_json_body(classify_http_method(method))) {
                throw std::invalid_argument("implicit JSON body binding is only allowed for POST, PUT, and PATCH routes");
            }
        }
        auto descriptors = build_trailing_descriptors<void, template_modifiers...>(prefix_descriptors, tuple, call::trailing_indices);
        if constexpr (!std::is_void_v<typename binding::auto_body_model_type>) {
            descriptors.push_back(make_route_modifier_descriptor<json_body<typename binding::auto_body_model_type>>());
        }
        append_bound<binding>(target, std::move(method), std::move(path), std::forward<fn_type>(handler), std::move(descriptors), std::monostate{});
    }

    template <bool allow_auto_json_body, typename prefix_models, route_modifier... template_modifiers, typename fn_type, typename... trailing_types>
    static void register_http_multi(route_collection& target, std::span<const controller_middleware_descriptor> prefix_descriptors, std::span<const http_known_method> methods, std::string path, fn_type&& handler, trailing_types&&... trailing) {
        if (methods.empty()) {
            throw std::invalid_argument("routes::on requires at least one HTTP method");
        }
        auto tuple = std::forward_as_tuple(std::forward<trailing_types>(trailing)...);
        using call = route_call_binding<void, allow_auto_json_body, prefix_models, fn_type&&, decltype(tuple), template_modifiers...>;
        using binding = decltype(call::binding());
        for (const auto method : methods) {
            const auto token = known_http_method_token(method);
            if (token.empty() || method == http_known_method::connect) {
                throw std::invalid_argument("routes::on requires routable HTTP methods");
            }
            if constexpr (!std::is_void_v<typename binding::auto_body_model_type>) {
                if (!supports_implicit_json_body(method)) {
                    throw std::invalid_argument("implicit JSON body binding is only allowed for POST, PUT, and PATCH routes");
                }
            }
        }
        auto descriptors = build_trailing_descriptors<void, template_modifiers...>(prefix_descriptors, tuple, call::trailing_indices);
        if constexpr (!std::is_void_v<typename binding::auto_body_model_type>) {
            descriptors.push_back(make_route_modifier_descriptor<json_body<typename binding::auto_body_model_type>>());
        }
        const auto bound = bind_target<binding>(target, std::forward<fn_type>(handler));
        const auto count = methods.size();
        for (std::size_t i = 0; i < count; ++i) {
            const auto token = known_http_method_token(methods[i]);
            const bool last = (i + 1 == count);
            target.append_route(staged_route{
                .method_ = std::string(token),
                .path_ = last ? std::move(path) : path,
                .is_controller_ = binding::is_member,
                .target_slot_ = bound.slot_,
                .member_action_ = bound.member_action_,
                .invoke_ = binding::thunk(),
                .upgrade_ = std::monostate{},
                .modifiers_ = last ? std::move(descriptors) : descriptors,
            });
        }
    }

    template <typename prefix_models, route_modifier... template_modifiers, typename fn_type, typename... trailing_types>
    static void register_websocket(route_collection& target, std::span<const controller_middleware_descriptor> prefix_descriptors, std::string path, fn_type&& handler, trailing_types&&... trailing) {
        auto tuple = std::forward_as_tuple(std::forward<trailing_types>(trailing)...);
        using call = route_call_binding<::ruvia::websocket, false, prefix_models, fn_type&&, decltype(tuple), template_modifiers...>;
        using binding = decltype(call::binding());
        auto config = extract_upgrade_config<websocket_route_config>(tuple, call::trailing_indices);
        auto descriptors = build_trailing_descriptors<websocket_route_config, template_modifiers...>(prefix_descriptors, tuple, call::trailing_indices);
        append_bound<binding>(target, "GET", std::move(path), std::forward<fn_type>(handler), std::move(descriptors), std::move(config));
    }

    template <typename prefix_models, route_modifier... template_modifiers, typename fn_type, typename... trailing_types>
    static void register_tunnel(route_collection& target, std::span<const controller_middleware_descriptor> prefix_descriptors, std::string protocol, std::string target_path, fn_type&& handler, trailing_types&&... trailing) {
        auto tuple = std::forward_as_tuple(std::forward<trailing_types>(trailing)...);
        using call = route_call_binding<http_tunnel, false, prefix_models, fn_type&&, decltype(tuple), template_modifiers...>;
        using binding = decltype(call::binding());
        auto config = extract_upgrade_config<http_tunnel_route_config>(tuple, call::trailing_indices);
        auto descriptors = build_trailing_descriptors<http_tunnel_route_config, template_modifiers...>(prefix_descriptors, tuple, call::trailing_indices);
        append_bound<binding>(target, "CONNECT", std::move(target_path), std::forward<fn_type>(handler), std::move(descriptors), staged_tunnel_upgrade{.protocol_ = std::move(protocol), .config_ = config});
    }

    template <typename child_type, route_modifier... modifiers, typename tuple_type, std::size_t... indices>
    static auto make_group(route_collection& target, std::span<const controller_middleware_descriptor> inherited, std::string_view parent, std::string_view prefix, tuple_type& args, std::index_sequence<indices...> sequence) {
        constexpr auto count = sizeof...(indices);
        constexpr bool has_callback = count != std::tuple_size_v<tuple_type>;
        if constexpr (has_callback) {
            if (is_null_callable(std::get<count>(args))) {
                throw std::invalid_argument("route group callback must not be empty");
            }
        }
        auto joined = join_route_group_path(parent, prefix);
        auto child = child_type(target, std::move(joined), build_trailing_descriptors<void, modifiers...>(inherited, args, sequence));
        if constexpr (has_callback) {
            std::invoke(std::get<count>(args), child);
        } else {
            return child;
        }
    }

private:
    struct bound_target final {
        std::size_t slot_{0};
        inline_member_action member_action_{};
    };

    template <typename binding, typename fn_type>
    [[nodiscard]] static bound_target bind_target(route_collection& target, fn_type&& handler) {
        if constexpr (binding::is_member) {
            if (handler == nullptr) {
                throw std::invalid_argument("route handler must not be empty");
            }
            return {
                .slot_ = target.ensure_controller(binding::controller_type_descriptor()),
                .member_action_ = inline_member_action::make(handler),
            };
        } else {
            if (is_null_callable(handler)) {
                throw std::invalid_argument("route handler must not be empty");
            }
            return {
                .slot_ = target.add_callable(callable_descriptor::make(std::forward<fn_type>(handler))),
                .member_action_ = {},
            };
        }
    }

    template <typename binding, typename fn_type, typename upgrade_type>
    static void append_bound(route_collection& target, std::string&& method, std::string&& path, fn_type&& handler, std::vector<controller_middleware_descriptor>&& modifiers, upgrade_type&& upgrade) {
        const auto bound = bind_target<binding>(target, std::forward<fn_type>(handler));
        target.append_route(staged_route{
            .method_ = std::move(method),
            .path_ = std::move(path),
            .is_controller_ = binding::is_member,
            .target_slot_ = bound.slot_,
            .member_action_ = bound.member_action_,
            .invoke_ = binding::thunk(),
            .upgrade_ = std::forward<upgrade_type>(upgrade),
            .modifiers_ = std::move(modifiers),
        });
    }
};

// Shared route registration surface inherited by ruvia::routes and
// ruvia::route_group so every host shares one registration implementation with
// zero duplication.
template <typename derived_type, typename prefix_models_type>
class route_registration_api {
    template <typename tuple_type, std::size_t count, route_modifier... modifiers>
    using child_group_type = route_group_for_prefix_t<prefix_models_type, tuple_type, count, modifiers...>;

    template <bool allow_auto_json_body, route_modifier... modifiers, typename fn_type, typename... trailing_types>
    derived_type& add_impl(std::string_view method, std::string_view path, fn_type&& handler, trailing_types&&... trailing) & RUVIA_LIFETIMEBOUND {
        auto& derived = self();
        route_sink_registrar::template register_http<allow_auto_json_body, prefix_models_type, modifiers...>(
            derived.registration_collection(),
            derived.registration_descriptors(),
            std::string(method),
            derived.resolve_registration_path(path),
            std::forward<fn_type>(handler),
            std::forward<trailing_types>(trailing)...);
        return derived;
    }

public:
    template <route_modifier... modifiers>
        requires((!detail::is_model_validator_modifier<modifiers>) && ...)
    derived_type& use() & RUVIA_LIFETIMEBOUND {
        auto& descriptors = self().mutable_registration_descriptors();
        if constexpr (sizeof...(modifiers) > 1) {
            descriptors.reserve(descriptors.size() + sizeof...(modifiers));
        }
        (descriptors.push_back(detail::make_route_modifier_descriptor<modifiers>()), ...);
        return self();
    }

    template <int = 0, typename modifier_type>
        requires(detail::copyable_route_modifier<modifier_type> && !detail::is_model_validator_modifier<modifier_type>)
    derived_type& use(modifier_type&& modifier) & RUVIA_LIFETIMEBOUND {
        self().mutable_registration_descriptors().push_back(detail::make_route_modifier_descriptor_value(std::forward<modifier_type>(modifier)));
        return self();
    }

    template <route_modifier... modifiers, typename fn_type, typename... trailing_types>
        requires(route_call_binding<void, true, prefix_models_type, fn_type&&, std::tuple<trailing_types&&...>, modifiers...>::valid())
    derived_type& add(std::string_view method, std::string_view path, fn_type&& handler, trailing_types&&... trailing) & RUVIA_LIFETIMEBOUND {
        return add_impl<true, modifiers...>(method, path, std::forward<fn_type>(handler), std::forward<trailing_types>(trailing)...);
    }

    template <route_modifier... modifiers, typename fn_type, typename... trailing_types>
        requires(route_call_binding<void, false, prefix_models_type, fn_type&&, std::tuple<trailing_types&&...>, modifiers...>::valid())
    derived_type& get(std::string_view path, fn_type&& handler, trailing_types&&... trailing) & RUVIA_LIFETIMEBOUND {
        return add_impl<false, modifiers...>("GET", path, std::forward<fn_type>(handler), std::forward<trailing_types>(trailing)...);
    }

    template <route_modifier... modifiers, typename fn_type, typename... trailing_types>
        requires(route_call_binding<void, true, prefix_models_type, fn_type&&, std::tuple<trailing_types&&...>, modifiers...>::valid())
    derived_type& post(std::string_view path, fn_type&& handler, trailing_types&&... trailing) & RUVIA_LIFETIMEBOUND {
        return add_impl<true, modifiers...>("POST", path, std::forward<fn_type>(handler), std::forward<trailing_types>(trailing)...);
    }

    template <route_modifier... modifiers, typename fn_type, typename... trailing_types>
        requires(route_call_binding<void, true, prefix_models_type, fn_type&&, std::tuple<trailing_types&&...>, modifiers...>::valid())
    derived_type& put(std::string_view path, fn_type&& handler, trailing_types&&... trailing) & RUVIA_LIFETIMEBOUND {
        return add_impl<true, modifiers...>("PUT", path, std::forward<fn_type>(handler), std::forward<trailing_types>(trailing)...);
    }

    template <route_modifier... modifiers, typename fn_type, typename... trailing_types>
        requires(route_call_binding<void, true, prefix_models_type, fn_type&&, std::tuple<trailing_types&&...>, modifiers...>::valid())
    derived_type& patch(std::string_view path, fn_type&& handler, trailing_types&&... trailing) & RUVIA_LIFETIMEBOUND {
        return add_impl<true, modifiers...>("PATCH", path, std::forward<fn_type>(handler), std::forward<trailing_types>(trailing)...);
    }

    template <route_modifier... modifiers, typename fn_type, typename... trailing_types>
        requires(route_call_binding<void, false, prefix_models_type, fn_type&&, std::tuple<trailing_types&&...>, modifiers...>::valid())
    derived_type& delete_(std::string_view path, fn_type&& handler, trailing_types&&... trailing) & RUVIA_LIFETIMEBOUND {
        return add_impl<false, modifiers...>("DELETE", path, std::forward<fn_type>(handler), std::forward<trailing_types>(trailing)...);
    }

    template <route_modifier... modifiers, typename fn_type, typename... trailing_types>
        requires(route_call_binding<void, false, prefix_models_type, fn_type&&, std::tuple<trailing_types&&...>, modifiers...>::valid())
    derived_type& head(std::string_view path, fn_type&& handler, trailing_types&&... trailing) & RUVIA_LIFETIMEBOUND {
        return add_impl<false, modifiers...>("HEAD", path, std::forward<fn_type>(handler), std::forward<trailing_types>(trailing)...);
    }

    template <route_modifier... modifiers, typename fn_type, typename... trailing_types>
        requires(route_call_binding<void, false, prefix_models_type, fn_type&&, std::tuple<trailing_types&&...>, modifiers...>::valid())
    derived_type& options(std::string_view path, fn_type&& handler, trailing_types&&... trailing) & RUVIA_LIFETIMEBOUND {
        return add_impl<false, modifiers...>("OPTIONS", path, std::forward<fn_type>(handler), std::forward<trailing_types>(trailing)...);
    }

    template <route_modifier... modifiers, typename fn_type, typename... trailing_types>
        requires(route_call_binding<void, true, prefix_models_type, fn_type&&, std::tuple<trailing_types&&...>, modifiers...>::valid())
    derived_type& on(argument_list<http_known_method> methods, std::string_view path, fn_type&& handler, trailing_types&&... trailing) & RUVIA_LIFETIMEBOUND {
        auto& derived = self();
        route_sink_registrar::template register_http_multi<true, prefix_models_type, modifiers...>(
            derived.registration_collection(),
            derived.registration_descriptors(),
            methods.span(),
            derived.resolve_registration_path(path),
            std::forward<fn_type>(handler),
            std::forward<trailing_types>(trailing)...);
        return derived;
    }

    // Registers the route for GET, POST, PUT, PATCH, DELETE, and OPTIONS;
    // HEAD is served automatically via GET fallback (RFC 9110 §9.3.2) without
    // duplicating entries or blocking an explicit head() override.
    template <route_modifier... modifiers, typename fn_type, typename... trailing_types>
        requires(route_call_binding<void, false, prefix_models_type, fn_type&&, std::tuple<trailing_types&&...>, modifiers...>::valid())
    derived_type& all(std::string_view path, fn_type&& handler, trailing_types&&... trailing) & RUVIA_LIFETIMEBOUND {
        static constexpr std::array methods{http_known_method::get, http_known_method::post, http_known_method::put, http_known_method::patch, http_known_method::delete_, http_known_method::options};
        auto& derived = self();
        route_sink_registrar::template register_http_multi<false, prefix_models_type, modifiers...>(
            derived.registration_collection(),
            derived.registration_descriptors(),
            methods,
            derived.resolve_registration_path(path),
            std::forward<fn_type>(handler),
            std::forward<trailing_types>(trailing)...);
        return derived;
    }

    template <route_modifier... modifiers, typename fn_type, typename... trailing_types>
        requires(!first_is_upgrade_config_v<websocket_route_config, trailing_types...> &&
            route_call_binding<::ruvia::websocket, false, prefix_models_type, fn_type&&, std::tuple<trailing_types&&...>, modifiers...>::valid())
    derived_type& websocket(std::string_view path, fn_type&& handler, trailing_types&&... trailing) & RUVIA_LIFETIMEBOUND {
        auto& derived = self();
        route_sink_registrar::template register_websocket<prefix_models_type, modifiers...>(
            derived.registration_collection(),
            derived.registration_descriptors(),
            derived.resolve_registration_path(path),
            std::forward<fn_type>(handler),
            std::forward<trailing_types>(trailing)...);
        return derived;
    }

    template <route_modifier... modifiers, typename fn_type, typename... trailing_types>
        requires(route_call_binding<::ruvia::websocket, false, prefix_models_type, fn_type&&, std::tuple<websocket_route_config&&, trailing_types&&...>, modifiers...>::valid())
    derived_type& websocket(std::string_view path, fn_type&& handler, websocket_route_config config, trailing_types&&... trailing) & RUVIA_LIFETIMEBOUND {
        auto& derived = self();
        route_sink_registrar::template register_websocket<prefix_models_type, modifiers...>(
            derived.registration_collection(),
            derived.registration_descriptors(),
            derived.resolve_registration_path(path),
            std::forward<fn_type>(handler),
            std::move(config),
            std::forward<trailing_types>(trailing)...);
        return derived;
    }

    template <route_modifier... modifiers, typename fn_type, typename... trailing_types>
        requires(!first_is_upgrade_config_v<http_tunnel_route_config, trailing_types...> &&
            route_call_binding<http_tunnel, false, prefix_models_type, fn_type&&, std::tuple<trailing_types&&...>, modifiers...>::valid())
    derived_type& connect_protocol(std::string_view protocol, std::string_view path, fn_type&& handler, trailing_types&&... trailing) & RUVIA_LIFETIMEBOUND {
        auto& derived = self();
        route_sink_registrar::template register_tunnel<prefix_models_type, modifiers...>(
            derived.registration_collection(),
            derived.registration_descriptors(),
            std::string(require_extended_connect_protocol(protocol)),
            derived.resolve_registration_path(path),
            std::forward<fn_type>(handler),
            std::forward<trailing_types>(trailing)...);
        return derived;
    }

    template <route_modifier... modifiers, typename fn_type, typename... trailing_types>
        requires(route_call_binding<http_tunnel, false, prefix_models_type, fn_type&&, std::tuple<http_tunnel_route_config&&, trailing_types&&...>, modifiers...>::valid())
    derived_type& connect_protocol(std::string_view protocol, std::string_view path, fn_type&& handler, http_tunnel_route_config config, trailing_types&&... trailing) & RUVIA_LIFETIMEBOUND {
        auto& derived = self();
        route_sink_registrar::template register_tunnel<prefix_models_type, modifiers...>(
            derived.registration_collection(),
            derived.registration_descriptors(),
            std::string(require_extended_connect_protocol(protocol)),
            derived.resolve_registration_path(path),
            std::forward<fn_type>(handler),
            std::move(config),
            std::forward<trailing_types>(trailing)...);
        return derived;
    }

    template <route_modifier... modifiers, typename... args_types>
        requires(all_tuple_copyable_route_modifiers<std::tuple<args_types&&...>>(std::make_index_sequence<sizeof...(args_types)>{}))
    [[nodiscard]] child_group_type<std::tuple<args_types&&...>, sizeof...(args_types), modifiers...> group(std::string_view prefix, args_types&&... group_modifiers) & RUVIA_LIFETIMEBOUND {
        using child_type = child_group_type<std::tuple<args_types&&...>, sizeof...(args_types), modifiers...>;
        auto& derived = self();
        auto tuple = std::forward_as_tuple(std::forward<args_types>(group_modifiers)...);
        return route_sink_registrar::template make_group<child_type, modifiers...>(
            derived.registration_collection(),
            derived.registration_descriptors(),
            derived.registration_prefix(),
            prefix,
            tuple,
            std::make_index_sequence<sizeof...(args_types)>{});
    }

    template <route_modifier... modifiers, typename... args_types>
        requires(sizeof...(args_types) >= 1 &&
            all_tuple_copyable_route_modifiers<std::tuple<args_types&&...>>(std::make_index_sequence<sizeof...(args_types) - 1>{}) &&
            valid_group_callback<
                std::tuple_element_t<sizeof...(args_types) - 1, std::tuple<args_types&&...>>,
                child_group_type<std::tuple<args_types&&...>, sizeof...(args_types) - 1, modifiers...>>)
    derived_type& group(std::string_view prefix, args_types&&... args) & RUVIA_LIFETIMEBOUND {
        constexpr std::size_t mod_count = sizeof...(args_types) - 1;
        using child_type = child_group_type<std::tuple<args_types&&...>, mod_count, modifiers...>;
        auto& derived = self();
        auto tuple = std::forward_as_tuple(std::forward<args_types>(args)...);
        route_sink_registrar::template make_group<child_type, modifiers...>(
            derived.registration_collection(),
            derived.registration_descriptors(),
            derived.registration_prefix(),
            prefix,
            tuple,
            std::make_index_sequence<mod_count>{});
        return derived;
    }

protected:
    route_registration_api() = default;
    ~route_registration_api() = default;
    route_registration_api(const route_registration_api&) = delete;
    route_registration_api& operator=(const route_registration_api&) = delete;
    route_registration_api(route_registration_api&&) noexcept = default;
    route_registration_api& operator=(route_registration_api&&) = delete;

private:
    [[nodiscard]] derived_type& self() noexcept {
        return static_cast<derived_type&>(*this);
    }
};

struct routes_access;

}  // namespace detail

// Concrete route declaration surface passed to domain route functions:
//     inline void routes(ruvia::routes& r) { ... }
// Shared by application, http_server, http_server_group, test_app, and router.
class routes final : public detail::route_registration_api<routes, detail::route_model_arguments<false>> {
public:
    routes(const routes&) = delete;
    routes& operator=(const routes&) = delete;
    routes(routes&&) = delete;
    routes& operator=(routes&&) = delete;

    // Authority-form CONNECT has no path prefix, so it is declared only at top
    // level (never inside a path-prefixed route_group).
    template <route_modifier... modifiers, typename fn_type, typename... trailing_types>
        requires(!detail::first_is_upgrade_config_v<http_tunnel_route_config, trailing_types...> &&
            detail::route_call_binding<http_tunnel, false, detail::route_model_arguments<false>, fn_type&&, std::tuple<trailing_types&&...>, modifiers...>::valid())
    routes& connect(std::string_view authority, fn_type&& handler, trailing_types&&... trailing) & RUVIA_LIFETIMEBOUND {
        detail::route_sink_registrar::template register_tunnel<detail::route_model_arguments<false>, modifiers...>(
            collection_,
            descriptors_,
            {},
            std::string(authority),
            std::forward<fn_type>(handler),
            std::forward<trailing_types>(trailing)...);
        return *this;
    }

    template <route_modifier... modifiers, typename fn_type, typename... trailing_types>
        requires(detail::route_call_binding<http_tunnel, false, detail::route_model_arguments<false>, fn_type&&, std::tuple<http_tunnel_route_config&&, trailing_types&&...>, modifiers...>::valid())
    routes& connect(std::string_view authority, fn_type&& handler, http_tunnel_route_config config, trailing_types&&... trailing) & RUVIA_LIFETIMEBOUND {
        detail::route_sink_registrar::template register_tunnel<detail::route_model_arguments<false>, modifiers...>(
            collection_,
            descriptors_,
            {},
            std::string(authority),
            std::forward<fn_type>(handler),
            std::move(config),
            std::forward<trailing_types>(trailing)...);
        return *this;
    }

private:
    friend struct detail::routes_access;
    template <typename, typename>
    friend class detail::route_registration_api;

    explicit routes(detail::route_collection& collection_value) noexcept :
        collection_(collection_value) {}

    [[nodiscard]] detail::route_collection& registration_collection() noexcept {
        return collection_;
    }
    [[nodiscard]] std::span<const detail::controller_middleware_descriptor> registration_descriptors() const noexcept {
        return descriptors_;
    }
    [[nodiscard]] std::vector<detail::controller_middleware_descriptor>& mutable_registration_descriptors() noexcept {
        return descriptors_;
    }
    [[nodiscard]] std::string_view registration_prefix() const noexcept {
        return {};
    }
    [[nodiscard]] std::string resolve_registration_path(std::string_view path) const {
        return std::string(path);
    }

    detail::route_collection& collection_;
    std::vector<detail::controller_middleware_descriptor> descriptors_;
};

// Scoped route group created by `routes::group(...)` or `route_group::group(...)`,
// inheriting prefix, group middlewares, and group-level validated model types.
template <typename... group_models>
class route_group final
    : public detail::route_registration_api<
          route_group<group_models...>,
          typename detail::group_models_to_arguments<group_models...>::type> {
public:
    route_group(const route_group&) = delete;
    route_group& operator=(const route_group&) = delete;
    route_group(route_group&&) noexcept = default;
    route_group& operator=(route_group&&) = delete;

private:
    friend struct detail::route_sink_registrar;
    template <typename, typename>
    friend class detail::route_registration_api;
    template <typename...>
    friend class route_group;

    [[nodiscard]] detail::route_collection& registration_collection() const noexcept {
        return *collection_;
    }
    [[nodiscard]] std::span<const detail::controller_middleware_descriptor> registration_descriptors() const noexcept {
        return descriptors_;
    }
    [[nodiscard]] std::vector<detail::controller_middleware_descriptor>& mutable_registration_descriptors() noexcept {
        return descriptors_;
    }
    [[nodiscard]] std::string_view registration_prefix() const noexcept {
        return prefix_;
    }
    [[nodiscard]] std::string resolve_registration_path(std::string_view path) const {
        return detail::join_route_group_path(prefix_, path);
    }

    route_group(detail::route_collection& collection, std::string prefix, std::vector<detail::controller_middleware_descriptor> descriptors) noexcept :
        collection_(&collection),
        prefix_(std::move(prefix)),
        descriptors_(std::move(descriptors)) {}

    detail::route_collection* collection_;
    std::string prefix_;
    std::vector<detail::controller_middleware_descriptor> descriptors_;
};

namespace detail {

struct routes_access final {
    [[nodiscard]] static routes make(route_collection& collection) noexcept {
        return routes(collection);
    }

    [[nodiscard]] static route_collection& collection(routes& r) noexcept {
        return r.collection_;
    }
};

}  // namespace detail

using route_configurator = function_ref<void(routes&)>;

namespace detail {

template <typename fn_type>
concept route_configurator_callable = std::invocable<fn_type&, routes&> && std::same_as<std::invoke_result_t<fn_type&, routes&>, void>;

template <typename fn_type>
[[nodiscard]] inline route_configurator bind_route_configurator(fn_type& fn) {
    if (is_null_callable(fn)) {
        throw std::invalid_argument("route configurator must not be empty");
    }
    return route_configurator(fn);
}

}  // namespace detail

}  // namespace ruvia
