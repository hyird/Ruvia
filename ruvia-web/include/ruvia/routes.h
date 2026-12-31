#pragma once

#include <array>
#include <concepts>
#include <cstddef>
#include <functional>
#include <iterator>
#include <optional>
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
using route_configurator = function_ref<void(routes&)>;
template <typename... group_models>
class route_group;

namespace detail {

struct route_body_bound_tag final {};

[[nodiscard]] constexpr bool supports_implicit_json_body(http_known_method method) noexcept {
    return method == http_known_method::post || method == http_known_method::put || method == http_known_method::patch;
}

class route_registration_sink final {
public:
    explicit route_registration_sink(route_collection& collection) noexcept :
        collection_(collection) {}

    void publish(staged_route&& route) const {
        collection_.routes_.push_back(std::move(route));
    }

private:
    route_collection& collection_;
};

template <typename modifier_type>
concept copyable_route_modifier = route_modifier<modifier_type> && std::copy_constructible<std::remove_cvref_t<modifier_type>> &&
    std::constructible_from<std::remove_cvref_t<modifier_type>, modifier_type&&>;

template <typename... modifiers>
concept default_route_modifiers = (std::is_default_constructible_v<std::remove_cvref_t<modifiers>> && ...);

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

template <typename config_type, typename auto_body_type, typename... template_modifiers, typename tuple_type, std::size_t... indices>
[[nodiscard]] std::vector<staged_route_modifier> build_trailing_descriptors(std::span<const staged_route_modifier> group_descriptors, tuple_type& args, std::index_sequence<indices...> sequence) {
    std::vector<staged_route_modifier> result;
    const auto modifier_count = sizeof...(template_modifiers) + sizeof...(indices) - count_upgrade_configs<config_type, tuple_type>(sequence) + !std::is_void_v<auto_body_type>;
    result.reserve(group_descriptors.size() + modifier_count);
    result.insert(result.end(), group_descriptors.begin(), group_descriptors.end());
    (result.push_back(capture_route_modifier<template_modifiers>()), ...);
    auto append_one = [&]<std::size_t i>() {
        using elem_type = std::tuple_element_t<i, tuple_type>;
        using raw = std::remove_cvref_t<elem_type>;
        if constexpr (std::is_void_v<config_type> || !std::same_as<raw, config_type>) {
            result.push_back(capture_route_modifier<raw>(std::forward<elem_type>(std::get<i>(args))));
        }
    };
    (append_one.template operator()<indices>(), ...);
    if constexpr (!std::is_void_v<auto_body_type>) {
        result.push_back(capture_route_modifier<json_body<auto_body_type>>());
    }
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
        if constexpr (!valid_trailing() || !default_route_modifiers<template_modifiers...>) {
            return false;
        } else {
            return !route_modifier<std::remove_cvref_t<fn_type>> &&
                std::constructible_from<std::decay_t<fn_type>, fn_type> &&
                decltype(binding())::valid();
        }
    }
};

template <typename models_arg>
    requires route_type_list_unique_v<typename models_arg::models_list>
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

// All five hosts use the same capture order and the same publication point.
template <typename derived_type, typename prefix_models_type>
class route_registration_api {
    template <typename tuple_type, std::size_t count, route_modifier... modifiers>
    using child_group_type = route_group_for_prefix_t<prefix_models_type, tuple_type, count, modifiers...>;

    template <typename child_type, route_modifier... modifiers, typename tuple_type, std::size_t... indices>
    static auto make_group(route_registration_sink sink, std::span<const staged_route_modifier> inherited, std::string_view parent, std::string_view prefix, tuple_type& args, std::index_sequence<indices...> sequence) {
        constexpr auto count = sizeof...(indices);
        constexpr bool has_callback = count != std::tuple_size_v<tuple_type>;
        if constexpr (has_callback) {
            if (is_null_callable(std::get<count>(args))) {
                throw std::invalid_argument("route group callback must not be empty");
            }
        }
        auto joined = join_route_group_path(parent, prefix);
        auto child = child_type(sink, std::move(joined), build_trailing_descriptors<void, void, modifiers...>(inherited, args, sequence));
        if constexpr (has_callback) {
            std::invoke(std::get<count>(args), child);
        } else {
            return child;
        }
    }

protected:
    template <typename session_type, bool allow_auto_json_body, route_modifier... modifiers, typename method_type, typename fn_type, typename... trailing_types>
    derived_type& add_impl(method_type method, std::string_view path, std::optional<std::string_view> protocol, fn_type&& handler, trailing_types&&... trailing) & RUVIA_LIFETIMEBOUND {
        auto& derived = self();
        auto sink = derived.registration_sink();
        auto args = std::forward_as_tuple(std::forward<trailing_types>(trailing)...);
        using call = route_call_binding<session_type, allow_auto_json_body, prefix_models_type, fn_type&&, decltype(args), modifiers...>;
        using binding = decltype(call::binding());
        using config = typename call::config_type;

        // Every borrowed input may alias the handler or a modifier. Finish
        // reading them before invoking any user copy/move constructor.
        route_methods methods(method);
        if constexpr (!std::is_void_v<typename binding::auto_body_model_type>) {
            for (const auto m : methods.values()) {
                if (!supports_implicit_json_body(m)) {
                    throw std::invalid_argument("implicit JSON body binding is only allowed for POST, PUT, and PATCH routes");
                }
            }
        }
        auto target = std::same_as<session_type, http_tunnel> && !protocol ? std::string(path) : derived.resolve_registration_path(path);
        auto endpoint = [&]() -> staged_endpoint {
            if constexpr (std::same_as<session_type, http_tunnel>) {
                return staged_tunnel_upgrade{
                    .invoke_ = binding::thunk(),
                    .protocol_ = protocol ? std::string(require_extended_connect_protocol(*protocol)) : std::string{},
                    .config_ = extract_upgrade_config<config>(args, call::trailing_indices),
                };
            } else if constexpr (std::same_as<session_type, ::ruvia::websocket>) {
                return staged_websocket_upgrade{binding::thunk(), extract_upgrade_config<config>(args, call::trailing_indices)};
            } else {
                return binding::thunk();
            }
        }();
        sink.publish(staged_route{
            .methods_ = std::move(methods),
            .path_ = std::move(target),
            .endpoint_ = std::move(endpoint),
            .modifiers_ = build_trailing_descriptors<config, typename binding::auto_body_model_type, modifiers...>(derived.registration_descriptors(), args, call::trailing_indices),
            .target_ = binding::bind_target(std::forward<fn_type>(handler)),
        });
        return derived;
    }

public:
    template <route_modifier... modifiers>
        requires(detail::default_route_modifiers<modifiers...> && (!detail::is_model_validator_modifier<modifiers> && ...))
    derived_type& use() & RUVIA_LIFETIMEBOUND {
        auto& descriptors = self().mutable_registration_descriptors();
        std::array<detail::staged_route_modifier, sizeof...(modifiers)> batch{detail::capture_route_modifier<modifiers>()...};
        descriptors.insert(descriptors.end(), std::make_move_iterator(batch.begin()), std::make_move_iterator(batch.end()));
        return self();
    }

    template <int = 0, typename modifier_type>
        requires(detail::copyable_route_modifier<modifier_type> && !detail::is_model_validator_modifier<modifier_type>)
    derived_type& use(modifier_type&& modifier) & RUVIA_LIFETIMEBOUND {
        self().mutable_registration_descriptors().push_back(detail::capture_route_modifier<modifier_type>(std::forward<modifier_type>(modifier)));
        return self();
    }

    template <route_modifier... modifiers, typename fn_type, typename... trailing_types>
        requires(route_call_binding<void, true, prefix_models_type, fn_type&&, std::tuple<trailing_types&&...>, modifiers...>::valid())
    derived_type& add(std::string_view method, std::string_view path, fn_type&& handler, trailing_types&&... trailing) & RUVIA_LIFETIMEBOUND {
        return add_impl<void, true, modifiers...>(method, path, std::nullopt, std::forward<fn_type>(handler), std::forward<trailing_types>(trailing)...);
    }

    template <route_modifier... modifiers, typename fn_type, typename... trailing_types>
        requires(route_call_binding<void, false, prefix_models_type, fn_type&&, std::tuple<trailing_types&&...>, modifiers...>::valid())
    derived_type& get(std::string_view path, fn_type&& handler, trailing_types&&... trailing) & RUVIA_LIFETIMEBOUND {
        return add_impl<void, false, modifiers...>(http_known_method::get, path, std::nullopt, std::forward<fn_type>(handler), std::forward<trailing_types>(trailing)...);
    }

    template <route_modifier... modifiers, typename fn_type, typename... trailing_types>
        requires(route_call_binding<void, true, prefix_models_type, fn_type&&, std::tuple<trailing_types&&...>, modifiers...>::valid())
    derived_type& post(std::string_view path, fn_type&& handler, trailing_types&&... trailing) & RUVIA_LIFETIMEBOUND {
        return add_impl<void, true, modifiers...>(http_known_method::post, path, std::nullopt, std::forward<fn_type>(handler), std::forward<trailing_types>(trailing)...);
    }

    template <route_modifier... modifiers, typename fn_type, typename... trailing_types>
        requires(route_call_binding<void, true, prefix_models_type, fn_type&&, std::tuple<trailing_types&&...>, modifiers...>::valid())
    derived_type& put(std::string_view path, fn_type&& handler, trailing_types&&... trailing) & RUVIA_LIFETIMEBOUND {
        return add_impl<void, true, modifiers...>(http_known_method::put, path, std::nullopt, std::forward<fn_type>(handler), std::forward<trailing_types>(trailing)...);
    }

    template <route_modifier... modifiers, typename fn_type, typename... trailing_types>
        requires(route_call_binding<void, true, prefix_models_type, fn_type&&, std::tuple<trailing_types&&...>, modifiers...>::valid())
    derived_type& patch(std::string_view path, fn_type&& handler, trailing_types&&... trailing) & RUVIA_LIFETIMEBOUND {
        return add_impl<void, true, modifiers...>(http_known_method::patch, path, std::nullopt, std::forward<fn_type>(handler), std::forward<trailing_types>(trailing)...);
    }

    template <route_modifier... modifiers, typename fn_type, typename... trailing_types>
        requires(route_call_binding<void, false, prefix_models_type, fn_type&&, std::tuple<trailing_types&&...>, modifiers...>::valid())
    derived_type& delete_(std::string_view path, fn_type&& handler, trailing_types&&... trailing) & RUVIA_LIFETIMEBOUND {
        return add_impl<void, false, modifiers...>(http_known_method::delete_, path, std::nullopt, std::forward<fn_type>(handler), std::forward<trailing_types>(trailing)...);
    }

    template <route_modifier... modifiers, typename fn_type, typename... trailing_types>
        requires(route_call_binding<void, false, prefix_models_type, fn_type&&, std::tuple<trailing_types&&...>, modifiers...>::valid())
    derived_type& head(std::string_view path, fn_type&& handler, trailing_types&&... trailing) & RUVIA_LIFETIMEBOUND {
        return add_impl<void, false, modifiers...>(http_known_method::head, path, std::nullopt, std::forward<fn_type>(handler), std::forward<trailing_types>(trailing)...);
    }

    template <route_modifier... modifiers, typename fn_type, typename... trailing_types>
        requires(route_call_binding<void, false, prefix_models_type, fn_type&&, std::tuple<trailing_types&&...>, modifiers...>::valid())
    derived_type& options(std::string_view path, fn_type&& handler, trailing_types&&... trailing) & RUVIA_LIFETIMEBOUND {
        return add_impl<void, false, modifiers...>(http_known_method::options, path, std::nullopt, std::forward<fn_type>(handler), std::forward<trailing_types>(trailing)...);
    }

    template <route_modifier... modifiers, typename fn_type, typename... trailing_types>
        requires(route_call_binding<void, true, prefix_models_type, fn_type&&, std::tuple<trailing_types&&...>, modifiers...>::valid())
    derived_type& on(argument_list<http_known_method> methods, std::string_view path, fn_type&& handler, trailing_types&&... trailing) & RUVIA_LIFETIMEBOUND {
        return add_impl<void, true, modifiers...>(methods.span(), path, std::nullopt, std::forward<fn_type>(handler), std::forward<trailing_types>(trailing)...);
    }

    // Registers the route for GET, POST, PUT, PATCH, DELETE, and OPTIONS;
    // HEAD is served automatically via GET fallback (RFC 9110 §9.3.2) without
    // duplicating entries or blocking an explicit head() override.
    template <route_modifier... modifiers, typename fn_type, typename... trailing_types>
        requires(route_call_binding<void, false, prefix_models_type, fn_type&&, std::tuple<trailing_types&&...>, modifiers...>::valid())
    derived_type& all(std::string_view path, fn_type&& handler, trailing_types&&... trailing) & RUVIA_LIFETIMEBOUND {
        static constexpr std::array methods{http_known_method::get, http_known_method::post, http_known_method::put, http_known_method::patch, http_known_method::delete_, http_known_method::options};
        return add_impl<void, false, modifiers...>(std::span<const http_known_method>(methods), path, std::nullopt, std::forward<fn_type>(handler), std::forward<trailing_types>(trailing)...);
    }

    template <route_modifier... modifiers, typename fn_type, typename... trailing_types>
        requires(!first_is_upgrade_config_v<websocket_route_config, trailing_types...> &&
            route_call_binding<::ruvia::websocket, false, prefix_models_type, fn_type&&, std::tuple<trailing_types&&...>, modifiers...>::valid())
    derived_type& websocket(std::string_view path, fn_type&& handler, trailing_types&&... trailing) & RUVIA_LIFETIMEBOUND {
        return add_impl<::ruvia::websocket, false, modifiers...>(http_known_method::get, path, std::nullopt, std::forward<fn_type>(handler), std::forward<trailing_types>(trailing)...);
    }

    template <route_modifier... modifiers, typename fn_type, typename... trailing_types>
        requires(route_call_binding<::ruvia::websocket, false, prefix_models_type, fn_type&&, std::tuple<websocket_route_config&&, trailing_types&&...>, modifiers...>::valid())
    derived_type& websocket(std::string_view path, fn_type&& handler, websocket_route_config config, trailing_types&&... trailing) & RUVIA_LIFETIMEBOUND {
        return add_impl<::ruvia::websocket, false, modifiers...>(http_known_method::get, path, std::nullopt, std::forward<fn_type>(handler), std::move(config), std::forward<trailing_types>(trailing)...);
    }

    template <route_modifier... modifiers, typename fn_type, typename... trailing_types>
        requires(!first_is_upgrade_config_v<http_tunnel_route_config, trailing_types...> &&
            route_call_binding<http_tunnel, false, prefix_models_type, fn_type&&, std::tuple<trailing_types&&...>, modifiers...>::valid())
    derived_type& connect_protocol(std::string_view protocol, std::string_view path, fn_type&& handler, trailing_types&&... trailing) & RUVIA_LIFETIMEBOUND {
        return add_impl<http_tunnel, false, modifiers...>(http_known_method::connect, path, protocol, std::forward<fn_type>(handler), std::forward<trailing_types>(trailing)...);
    }

    template <route_modifier... modifiers, typename fn_type, typename... trailing_types>
        requires(route_call_binding<http_tunnel, false, prefix_models_type, fn_type&&, std::tuple<http_tunnel_route_config&&, trailing_types&&...>, modifiers...>::valid())
    derived_type& connect_protocol(std::string_view protocol, std::string_view path, fn_type&& handler, http_tunnel_route_config config, trailing_types&&... trailing) & RUVIA_LIFETIMEBOUND {
        return add_impl<http_tunnel, false, modifiers...>(http_known_method::connect, path, protocol, std::forward<fn_type>(handler), std::move(config), std::forward<trailing_types>(trailing)...);
    }

    template <route_modifier... modifiers, typename... args_types>
        requires(default_route_modifiers<modifiers...> &&
            all_tuple_copyable_route_modifiers<std::tuple<args_types&&...>>(std::make_index_sequence<sizeof...(args_types)>{}))
    [[nodiscard]] child_group_type<std::tuple<args_types&&...>, sizeof...(args_types), modifiers...> group(std::string_view prefix, args_types&&... group_modifiers) & RUVIA_LIFETIMEBOUND {
        using child_type = child_group_type<std::tuple<args_types&&...>, sizeof...(args_types), modifiers...>;
        auto& derived = self();
        auto tuple = std::forward_as_tuple(std::forward<args_types>(group_modifiers)...);
        return make_group<child_type, modifiers...>(
            derived.registration_sink(),
            derived.registration_descriptors(),
            derived.registration_prefix(),
            prefix,
            tuple,
            std::make_index_sequence<sizeof...(args_types)>{});
    }

    template <route_modifier... modifiers, typename... args_types>
        requires(sizeof...(args_types) >= 1 && default_route_modifiers<modifiers...> &&
            all_tuple_copyable_route_modifiers<std::tuple<args_types&&...>>(std::make_index_sequence<sizeof...(args_types) - 1>{}) &&
            valid_group_callback<
                std::tuple_element_t<sizeof...(args_types) - 1, std::tuple<args_types&&...>>,
                child_group_type<std::tuple<args_types&&...>, sizeof...(args_types) - 1, modifiers...>>)
    derived_type& group(std::string_view prefix, args_types&&... args) & RUVIA_LIFETIMEBOUND {
        constexpr std::size_t mod_count = sizeof...(args_types) - 1;
        using child_type = child_group_type<std::tuple<args_types&&...>, mod_count, modifiers...>;
        auto& derived = self();
        auto tuple = std::forward_as_tuple(std::forward<args_types>(args)...);
        make_group<child_type, modifiers...>(
            derived.registration_sink(),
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

[[nodiscard]] route_collection stage_routes(route_configurator configure);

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
        return this->template add_impl<http_tunnel, false, modifiers...>(http_known_method::connect, authority, std::nullopt, std::forward<fn_type>(handler), std::forward<trailing_types>(trailing)...);
    }

    template <route_modifier... modifiers, typename fn_type, typename... trailing_types>
        requires(detail::route_call_binding<http_tunnel, false, detail::route_model_arguments<false>, fn_type&&, std::tuple<http_tunnel_route_config&&, trailing_types&&...>, modifiers...>::valid())
    routes& connect(std::string_view authority, fn_type&& handler, http_tunnel_route_config config, trailing_types&&... trailing) & RUVIA_LIFETIMEBOUND {
        return this->template add_impl<http_tunnel, false, modifiers...>(http_known_method::connect, authority, std::nullopt, std::forward<fn_type>(handler), std::move(config), std::forward<trailing_types>(trailing)...);
    }

private:
    friend detail::route_collection detail::stage_routes(route_configurator configure);
    template <typename, typename>
    friend class detail::route_registration_api;

    explicit routes(detail::route_collection& collection_value) noexcept :
        collection_(collection_value) {}

    [[nodiscard]] detail::route_registration_sink registration_sink() noexcept {
        return detail::route_registration_sink(collection_);
    }
    [[nodiscard]] std::span<const detail::staged_route_modifier> registration_descriptors() const noexcept {
        return descriptors_;
    }
    [[nodiscard]] std::vector<detail::staged_route_modifier>& mutable_registration_descriptors() noexcept {
        return descriptors_;
    }
    [[nodiscard]] std::string_view registration_prefix() const noexcept {
        return {};
    }
    [[nodiscard]] std::string resolve_registration_path(std::string_view path) const {
        return std::string(path);
    }

    detail::route_collection& collection_;
    std::vector<detail::staged_route_modifier> descriptors_;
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
    template <typename, typename>
    friend class detail::route_registration_api;
    template <typename...>
    friend class route_group;

    [[nodiscard]] detail::route_registration_sink registration_sink() const noexcept {
        return sink_;
    }
    [[nodiscard]] std::span<const detail::staged_route_modifier> registration_descriptors() const noexcept {
        return descriptors_;
    }
    [[nodiscard]] std::vector<detail::staged_route_modifier>& mutable_registration_descriptors() noexcept {
        return descriptors_;
    }
    [[nodiscard]] std::string_view registration_prefix() const noexcept {
        return prefix_;
    }
    [[nodiscard]] std::string resolve_registration_path(std::string_view path) const {
        return detail::join_route_group_path(prefix_, path);
    }

    route_group(detail::route_registration_sink sink, std::string prefix, std::vector<detail::staged_route_modifier> descriptors) noexcept :
        sink_(sink),
        prefix_(std::move(prefix)),
        descriptors_(std::move(descriptors)) {}

    detail::route_registration_sink sink_;
    std::string prefix_;
    std::vector<detail::staged_route_modifier> descriptors_;
};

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
