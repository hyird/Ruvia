#pragma once

#include <array>
#include <concepts>
#include <cstddef>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "ruvia/controller.h"
#include "ruvia/function_ref.h"
#include "ruvia/http_error.h"
#include "ruvia/http_tunnel.h"
#include "ruvia/middleware.h"
#include "ruvia/move_only_function.h"
#include "ruvia/rate_limiting.h"
#include "ruvia/task.h"
#include "ruvia/websocket.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_services.h"

namespace ruvia {

class request_stream;
class http_client;
class document_root_publisher;
class router;
template <typename... group_models>
class route_group;
namespace detail {
class router_state;
}

using router_handler = move_only_function<task<http_response>(context&)>;
using router_stream_handler = move_only_function<task<void>(context&)>;

namespace detail {

template <typename fn_type>
struct is_move_only_fn : std::false_type {};
template <typename sig_type>
struct is_move_only_fn<move_only_function<sig_type>> : std::true_type {};

template <typename fn_type>
[[nodiscard]] bool callable_is_empty(const fn_type& fn) noexcept {
    using raw_type = std::remove_cvref_t<fn_type>;
    if constexpr (std::is_pointer_v<raw_type> || is_move_only_fn<raw_type>::value) {
        return !fn;
    } else {
        return false;
    }
}

template <typename result_type, typename target_type, typename... model_types>
struct route_model_call_signatures final {
    using mutable_type = result_type (target_type::*)(context&, const model_types&...);
    using const_type = result_type (target_type::*)(context&, const model_types&...) const;
    using mutable_lvalue_type = result_type (target_type::*)(context&, const model_types&...) &;
    using const_lvalue_type = result_type (target_type::*)(context&, const model_types&...) const&;

    static void accept_mutable(mutable_type) noexcept;
    static void accept_const(const_type) noexcept;
    static void accept_mutable_lvalue(mutable_lvalue_type) noexcept;
    static void accept_const_lvalue(const_lvalue_type) noexcept;
};

template <typename fn_type, typename... model_types>
constexpr bool accepts_exact_http_models(route_model_arguments<model_types...>) noexcept {
    using target_type = std::decay_t<fn_type>;
    if constexpr (sizeof...(model_types) == 0) {
        return false;
    } else if constexpr (std::invocable<target_type&, context&, const model_types&...>) {
        using result_type = std::invoke_result_t<target_type&, context&, const model_types&...>;
        if constexpr (!valid_http_handler_return<result_type>) {
            return false;
        } else if constexpr (std::is_class_v<target_type> && !is_move_only_fn<target_type>::value) {
            using signatures = route_model_call_signatures<result_type, target_type, model_types...>;
            return requires { signatures::accept_mutable(&target_type::operator()); } ||
                requires { signatures::accept_const(&target_type::operator()); } ||
                requires { signatures::accept_mutable_lvalue(&target_type::operator()); } ||
                requires { signatures::accept_const_lvalue(&target_type::operator()); };
        } else {
            using fn_ptr = result_type (*)(context&, const model_types&...);
            return std::is_convertible_v<target_type, fn_ptr> || std::same_as<target_type, move_only_function<result_type(context&, const model_types&...)>>;
        }
    } else {
        return false;
    }
}

template <typename fn_type, typename... model_types>
concept http_callback_with_models = accepts_exact_http_models<fn_type>(route_model_arguments<model_types...>{});

template <typename fn_type>
concept http_callback_context_only = std::invocable<std::decay_t<fn_type>&, context&> && valid_http_handler_return<std::invoke_result_t<std::decay_t<fn_type>&, context&>>;

template <typename fn_type, typename... model_types>
concept router_http_callback = http_callback_with_models<fn_type, model_types...> || http_callback_context_only<fn_type>;

template <typename fn_type, typename... model_types>
constexpr bool is_stream_http_callback() noexcept {
    using target_type = std::decay_t<fn_type>;
    if constexpr (http_callback_with_models<fn_type, model_types...>) {
        return is_stream_http_return<std::invoke_result_t<target_type&, context&, const model_types&...>>;
    } else {
        return is_stream_http_return<std::invoke_result_t<target_type&, context&>>;
    }
}

template <typename fn_type, typename... model_types>
concept router_stream_http_callback = router_http_callback<fn_type, model_types...> && is_stream_http_callback<fn_type, model_types...>();

template <typename fn_type, typename... model_types>
concept router_websocket_callback =
    (sizeof...(model_types) > 0 && requires(std::decay_t<fn_type>& fn, upgraded_context& c, websocket& ws) {
        { fn(c, ws, std::declval<const model_types&>()...) } -> std::same_as<task<void>>;
    }) || requires(std::decay_t<fn_type>& fn, upgraded_context& c, websocket& ws) {
        { fn(c, ws) } -> std::same_as<task<void>>;
    };

template <typename fn_type, typename... model_types>
concept router_tunnel_callback =
    (sizeof...(model_types) > 0 && requires(std::decay_t<fn_type>& fn, upgraded_context& c, http_tunnel& tunnel) {
        { fn(c, tunnel, std::declval<const model_types&>()...) } -> std::same_as<task<void>>;
    }) || requires(std::decay_t<fn_type>& fn, upgraded_context& c, http_tunnel& tunnel) {
        { fn(c, tunnel) } -> std::same_as<task<void>>;
    };

template <typename callback_type, typename... model_types>
struct router_http_value_adapter final {
    callback_type fn_;

    [[nodiscard]] static task<http_response> invoke_async_model(callback_type& fn, context& c) {
        auto model = co_await invoke_call(fn, c);
        co_return c.json(model);
    }

    [[nodiscard]] static task<http_response> invoke_sync_value(callback_type& fn, context& c) {
        using result_type = decltype(invoke_call(fn, c));
        if constexpr (std::same_as<result_type, http_response>) {
            co_return invoke_call(fn, c);
        } else {
            auto model = invoke_call(fn, c);
            co_return c.json(model);
        }
    }

    [[nodiscard]] static decltype(auto) invoke_call(callback_type& fn, context& c) {
        if constexpr (http_callback_with_models<callback_type, model_types...>) {
            return route_model_arguments<model_types...>::invoke(fn, c);
        } else {
            return fn(c);
        }
    }

    [[nodiscard]] task<http_response> operator()(context& c) {
        using result_type = decltype(invoke_call(fn_, c));
        if constexpr (std::same_as<result_type, task<http_response>>) {
            return invoke_call(fn_, c);
        } else if constexpr (unwrapped_task<result_type>::is_task) {
            return invoke_async_model(fn_, c);
        } else {
            return invoke_sync_value(fn_, c);
        }
    }
};

template <typename callback_type, typename... model_types>
struct router_http_stream_adapter final {
    callback_type fn_;

    [[nodiscard]] static task<void> invoke_sync_void(callback_type& fn, context& c) {
        if constexpr (http_callback_with_models<callback_type, model_types...>) {
            route_model_arguments<model_types...>::invoke(fn, c);
        } else {
            fn(c);
        }
        co_return;
    }

    [[nodiscard]] task<void> operator()(context& c) {
        if constexpr (http_callback_with_models<callback_type, model_types...>) {
            using result_type = std::invoke_result_t<callback_type&, context&, const model_types&...>;
            if constexpr (std::same_as<result_type, task<void>>) {
                return route_model_arguments<model_types...>::invoke(fn_, c);
            } else {
                return invoke_sync_void(fn_, c);
            }
        } else {
            using result_type = std::invoke_result_t<callback_type&, context&>;
            if constexpr (std::same_as<result_type, task<void>>) {
                return fn_(c);
            } else {
                return invoke_sync_void(fn_, c);
            }
        }
    }
};

template <typename callback_type, typename... model_types>
struct router_websocket_adapter final {
    callback_type fn_;

    [[nodiscard]] task<void> operator()(context& c) {
        auto& ws_ctx = detail::require_route_websocket_context(c);
        auto& ws = detail::require_route_websocket(c);
        if constexpr (sizeof...(model_types) > 0 && std::invocable<callback_type&, upgraded_context&, websocket&, const model_types&...>) {
            return fn_(ws_ctx, ws, detail::validated_model<model_types>(c)...);
        } else {
            return fn_(ws_ctx, ws);
        }
    }
};

template <typename callback_type, typename... model_types>
struct router_tunnel_adapter final {
    callback_type fn_;

    [[nodiscard]] task<void> operator()(context& c) {
        auto& tun_ctx = detail::require_route_tunnel_context(c);
        auto& tunnel = detail::require_route_tunnel(c);
        if constexpr (sizeof...(model_types) > 0 && std::invocable<callback_type&, upgraded_context&, http_tunnel&, const model_types&...>) {
            return fn_(tun_ctx, tunnel, detail::validated_model<model_types>(c)...);
        } else {
            return fn_(tun_ctx, tunnel);
        }
    }
};

template <typename fn_type, typename... model_types>
[[nodiscard]] auto bind_router_http_callback(fn_type&& fn, route_model_arguments<model_types...>) {
    using raw_type = std::decay_t<fn_type>;
    if constexpr (is_stream_http_callback<fn_type, model_types...>()) {
        if (callable_is_empty(fn)) {
            return router_stream_handler(nullptr);
        }
        if constexpr (http_callback_with_models<fn_type, model_types...>) {
            return router_stream_handler(router_http_stream_adapter<raw_type, model_types...>{std::forward<fn_type>(fn)});
        } else if constexpr (std::same_as<std::invoke_result_t<raw_type&, context&>, task<void>>) {
            return router_stream_handler(std::forward<fn_type>(fn));
        } else {
            return router_stream_handler(router_http_stream_adapter<raw_type, model_types...>{std::forward<fn_type>(fn)});
        }
    } else {
        if (callable_is_empty(fn)) {
            return router_handler(nullptr);
        }
        if constexpr (http_callback_with_models<fn_type, model_types...>) {
            return router_handler(router_http_value_adapter<raw_type, model_types...>{std::forward<fn_type>(fn)});
        } else if constexpr (std::same_as<std::invoke_result_t<raw_type&, context&>, task<http_response>>) {
            return router_handler(std::forward<fn_type>(fn));
        } else {
            return router_handler(router_http_value_adapter<raw_type, model_types...>{std::forward<fn_type>(fn)});
        }
    }
}

template <typename fn_type, typename... model_types>
[[nodiscard]] router_stream_handler bind_router_websocket_callback(fn_type&& fn, route_model_arguments<model_types...>) {
    if (callable_is_empty(fn)) {
        return router_stream_handler(nullptr);
    }
    return router_stream_handler(router_websocket_adapter<std::decay_t<fn_type>, model_types...>{std::forward<fn_type>(fn)});
}

template <typename fn_type, typename... model_types>
[[nodiscard]] router_stream_handler bind_router_tunnel_callback(fn_type&& fn, route_model_arguments<model_types...>) {
    if (callable_is_empty(fn)) {
        return router_stream_handler(nullptr);
    }
    return router_stream_handler(router_tunnel_adapter<std::decay_t<fn_type>, model_types...>{std::forward<fn_type>(fn)});
}

template <typename tuple_type, std::size_t... indices>
constexpr bool all_tuple_prefix_route_modifiers(std::index_sequence<indices...>) noexcept {
    return (route_modifier<std::remove_cvref_t<std::tuple_element_t<indices, tuple_type>>> && ...);
}

template <typename tuple_type, std::size_t... indices>
constexpr bool all_tuple_copyable_route_modifiers(std::index_sequence<indices...>) noexcept {
    return ((route_modifier<std::remove_cvref_t<std::tuple_element_t<indices, tuple_type>>> && std::copy_constructible<std::remove_cvref_t<std::tuple_element_t<indices, tuple_type>>>) && ...);
}

template <typename...>
struct route_arg_pack final {};

template <typename tuple_type, typename... template_modifiers, std::size_t... indices>
constexpr auto merged_route_models(std::index_sequence<indices...>) noexcept {
    return route_models<template_modifiers..., std::remove_cvref_t<std::tuple_element_t<indices, tuple_type>>...>();
}

template <typename... template_modifiers, typename tuple_type, std::size_t... indices>
[[nodiscard]] std::vector<controller_middleware_descriptor> build_route_descriptors(std::span<const controller_middleware_descriptor> group_descriptors, tuple_type&& args, std::index_sequence<indices...>) {
    std::vector<controller_middleware_descriptor> result;
    result.reserve(group_descriptors.size() + sizeof...(template_modifiers) + sizeof...(indices));
    result.insert(result.end(), group_descriptors.begin(), group_descriptors.end());
    (result.push_back(make_route_modifier_descriptor<template_modifiers>()), ...);
    (result.push_back(make_route_modifier_descriptor_value(std::forward<std::tuple_element_t<indices, tuple_type>>(std::get<indices>(args)))), ...);
    return result;
}

template <typename modifier_type>
inline constexpr bool is_model_validator_modifier = requires {
    typename std::remove_cvref_t<modifier_type>::ruvia_validation_body_type;
};

template <typename config_type, typename arg_type>
concept route_trailing_config = std::same_as<std::remove_cvref_t<arg_type>, config_type>;

template <typename... args_types>
concept http_route_args = sizeof...(args_types) >= 1 && all_tuple_copyable_route_modifiers<std::tuple<args_types&&...>>(std::make_index_sequence<sizeof...(args_types) - 1>{});

template <typename prefix_models, typename args_pack, typename... template_modifiers>
struct route_arg_checker;

template <typename... prefix_model_types, typename... args_types, typename... template_modifiers>
struct route_arg_checker<route_model_arguments<prefix_model_types...>, route_arg_pack<args_types...>, template_modifiers...> final {
    static constexpr bool http() noexcept {
        if constexpr (!http_route_args<args_types...>) {
            return false;
        } else {
            using tuple_type = std::tuple<args_types&&...>;
            constexpr std::size_t mod_count = sizeof...(args_types) - 1;
            using models_type = decltype(route_model_arguments<prefix_model_types...>{} + merged_route_models<tuple_type, template_modifiers...>(std::make_index_sequence<mod_count>{}));
            using handler_type = std::tuple_element_t<mod_count, tuple_type>;
            return []<typename... model_types>(route_model_arguments<model_types...>) {
                return router_http_callback<handler_type, model_types...>;
            }(models_type{});
        }
    }

    static constexpr bool stream() noexcept {
        if constexpr (!http_route_args<args_types...>) {
            return false;
        } else {
            using tuple_type = std::tuple<args_types&&...>;
            constexpr std::size_t mod_count = sizeof...(args_types) - 1;
            using models_type = decltype(route_model_arguments<prefix_model_types...>{} + merged_route_models<tuple_type, template_modifiers...>(std::make_index_sequence<mod_count>{}));
            using handler_type = std::tuple_element_t<mod_count, tuple_type>;
            return []<typename... model_types>(route_model_arguments<model_types...>) {
                return router_stream_http_callback<handler_type, model_types...>;
            }(models_type{});
        }
    }

    static constexpr bool websocket_variadic() noexcept {
        if constexpr (sizeof...(args_types) < 2) {
            return false;
        } else {
            using tuple_type = std::tuple<args_types&&...>;
            constexpr std::size_t n = sizeof...(args_types);
            using last_type = std::tuple_element_t<n - 1, tuple_type>;
            constexpr bool has_cfg = route_trailing_config<websocket_route_config, last_type>;
            if constexpr (has_cfg && n < 3) {
                return false;
            } else {
                constexpr std::size_t mod_count = has_cfg ? (n - 2) : (n - 1);
                if constexpr (!all_tuple_copyable_route_modifiers<tuple_type>(std::make_index_sequence<mod_count>{})) {
                    return false;
                } else {
                    using models_type = decltype(route_model_arguments<prefix_model_types...>{} + merged_route_models<tuple_type, template_modifiers...>(std::make_index_sequence<mod_count>{}));
                    using handler_type = std::tuple_element_t<mod_count, tuple_type>;
                    return !route_modifier<std::remove_cvref_t<handler_type>> && []<typename... model_types>(route_model_arguments<model_types...>) {
                        return router_websocket_callback<handler_type, model_types...>;
                    }(models_type{});
                }
            }
        }
    }

    static constexpr bool tunnel_variadic() noexcept {
        if constexpr (sizeof...(args_types) < 2) {
            return false;
        } else {
            using tuple_type = std::tuple<args_types&&...>;
            constexpr std::size_t n = sizeof...(args_types);
            using last_type = std::tuple_element_t<n - 1, tuple_type>;
            constexpr bool has_cfg = route_trailing_config<http_tunnel_route_config, last_type>;
            if constexpr (has_cfg && n < 3) {
                return false;
            } else {
                constexpr std::size_t mod_count = has_cfg ? (n - 2) : (n - 1);
                if constexpr (!all_tuple_copyable_route_modifiers<tuple_type>(std::make_index_sequence<mod_count>{})) {
                    return false;
                } else {
                    using models_type = decltype(route_model_arguments<prefix_model_types...>{} + merged_route_models<tuple_type, template_modifiers...>(std::make_index_sequence<mod_count>{}));
                    using handler_type = std::tuple_element_t<mod_count, tuple_type>;
                    return !route_modifier<std::remove_cvref_t<handler_type>> && []<typename... model_types>(route_model_arguments<model_types...>) {
                        return router_tunnel_callback<handler_type, model_types...>;
                    }(models_type{});
                }
            }
        }
    }
};

template <typename prefix_models, typename args_pack, typename... template_modifiers>
constexpr bool check_http_route_args() noexcept {
    return route_arg_checker<prefix_models, args_pack, template_modifiers...>::http();
}

template <typename prefix_models, typename args_pack, typename... template_modifiers>
constexpr bool check_stream_http_route_args() noexcept {
    return route_arg_checker<prefix_models, args_pack, template_modifiers...>::stream();
}

template <typename prefix_models, typename args_pack, typename... template_modifiers>
constexpr bool check_websocket_variadic_args() noexcept {
    return route_arg_checker<prefix_models, args_pack, template_modifiers...>::websocket_variadic();
}

template <typename prefix_models, typename args_pack, typename... template_modifiers>
constexpr bool check_tunnel_variadic_args() noexcept {
    return route_arg_checker<prefix_models, args_pack, template_modifiers...>::tunnel_variadic();
}

template <typename models_arg>
struct route_group_for_models;

template <typename... model_types>
struct route_group_for_models<route_model_arguments<model_types...>> final {
    using type = route_group<model_types...>;
};

template <typename prefix_models, typename tuple_type, std::size_t mod_count, typename... template_modifiers>
using route_group_for_prefix_t = typename route_group_for_models<decltype(prefix_models{} + merged_route_models<tuple_type, template_modifiers...>(std::make_index_sequence<mod_count>{}))>::type;

template <typename callback_type, typename group_type>
concept valid_group_callback = std::invocable<callback_type&, group_type&> && (!route_modifier<std::remove_cvref_t<callback_type>>);

}  // namespace detail

// An explicitly owned, worker-local route engine, independent of application
// and controller discovery. Configure and freeze on its owner worker, then
// await dispatch(stream) from a request_stream callback on that same worker.
// Handlers and middleware instances belong to this router; concurrent requests
// interleave only on its worker. Use one router per worker, not shared mutable
// handlers across workers. Captured references must outlive all dispatches.
// The worker is retained. Configuration, freezing and destruction of the last
// owner run on that worker. A dispatch task retains the frozen state, so the
// facade need not outlive that task; the request still must.
class router final : public dispatch_configuration<router> {
public:
    explicit router(worker_ref worker);
    ~router();
    router(const router&) = delete;
    router& operator=(const router&) = delete;
    router(router&&) = delete;
    router& operator=(router&&) = delete;

    // Mounts macro-declared (`RUVIA_ROUTES_BEGIN` ... `RUVIA_ROUTES_END`)
    // controllers onto this standalone worker-local router. One instance per
    // named controller is constructed when `freeze()` compiles the route table.
    template <typename... controller_types>
        requires(sizeof...(controller_types) > 0)
    router& controllers() & RUVIA_LIFETIMEBOUND {
        const std::array<detail::controller_registrar, sizeof...(controller_types)> registrars{detail::controller_registrar_of<controller_types>()...};
        return add_controllers(registrars);
    }
    template <typename... controller_types>
        requires(sizeof...(controller_types) > 0)
    router& controllers() && = delete;

    // Methods are case-sensitive HTTP tokens. Extension methods have the same
    // static-path restriction as controller routes. Paths and callbacks are
    // owned before return; template and constructed value modifiers reuse
    // middleware/body policies in registration order before the trailing handler.
    template <route_modifier... modifiers, typename... args_types>
        requires(detail::check_http_route_args<detail::route_model_arguments<>, detail::route_arg_pack<args_types...>, modifiers...>())
    router& add(std::string_view method, std::string_view path, args_types&&... args) & RUVIA_LIFETIMEBOUND {
        auto tuple = std::forward_as_tuple(std::forward<args_types>(args)...);
        constexpr std::size_t mod_count = sizeof...(args_types) - 1;
        auto descriptors = detail::build_route_descriptors<modifiers...>({}, std::move(tuple), std::make_index_sequence<mod_count>{});
        auto models = detail::merged_route_models<decltype(tuple), modifiers...>(std::make_index_sequence<mod_count>{});
        auto bound = detail::bind_router_http_callback(std::forward<std::tuple_element_t<mod_count, decltype(tuple)>>(std::get<mod_count>(tuple)), models);
        if constexpr (std::same_as<decltype(bound), router_stream_handler>) {
            return add_stream(method, path, std::move(bound), descriptors);
        } else {
            return add_buffered(method, path, std::move(bound), descriptors);
        }
    }
    template <route_modifier... modifiers, typename... args_types>
    router& add(std::string_view, std::string_view, args_types&&...) && = delete;

    template <route_modifier... modifiers, typename... args_types>
        requires(detail::check_http_route_args<detail::route_model_arguments<>, detail::route_arg_pack<args_types...>, modifiers...>())
    router& get(std::string_view path, args_types&&... args) & RUVIA_LIFETIMEBOUND {
        return add<modifiers...>("GET", path, std::forward<args_types>(args)...);
    }
    template <route_modifier... modifiers, typename... args_types>
    router& get(std::string_view, args_types&&...) && = delete;

    template <route_modifier... modifiers, typename... args_types>
        requires(detail::check_http_route_args<detail::route_model_arguments<>, detail::route_arg_pack<args_types...>, modifiers...>())
    router& post(std::string_view path, args_types&&... args) & RUVIA_LIFETIMEBOUND {
        return add<modifiers...>("POST", path, std::forward<args_types>(args)...);
    }
    template <route_modifier... modifiers, typename... args_types>
    router& post(std::string_view, args_types&&...) && = delete;

    template <route_modifier... modifiers, typename... args_types>
        requires(detail::check_http_route_args<detail::route_model_arguments<>, detail::route_arg_pack<args_types...>, modifiers...>())
    router& put(std::string_view path, args_types&&... args) & RUVIA_LIFETIMEBOUND {
        return add<modifiers...>("PUT", path, std::forward<args_types>(args)...);
    }
    template <route_modifier... modifiers, typename... args_types>
    router& put(std::string_view, args_types&&...) && = delete;

    template <route_modifier... modifiers, typename... args_types>
        requires(detail::check_http_route_args<detail::route_model_arguments<>, detail::route_arg_pack<args_types...>, modifiers...>())
    router& patch(std::string_view path, args_types&&... args) & RUVIA_LIFETIMEBOUND {
        return add<modifiers...>("PATCH", path, std::forward<args_types>(args)...);
    }
    template <route_modifier... modifiers, typename... args_types>
    router& patch(std::string_view, args_types&&...) && = delete;

    template <route_modifier... modifiers, typename... args_types>
        requires(detail::check_http_route_args<detail::route_model_arguments<>, detail::route_arg_pack<args_types...>, modifiers...>())
    router& delete_(std::string_view path, args_types&&... args) & RUVIA_LIFETIMEBOUND {
        return add<modifiers...>("DELETE", path, std::forward<args_types>(args)...);
    }
    template <route_modifier... modifiers, typename... args_types>
    router& delete_(std::string_view, args_types&&...) && = delete;

    template <route_modifier... modifiers, typename... args_types>
        requires(detail::check_http_route_args<detail::route_model_arguments<>, detail::route_arg_pack<args_types...>, modifiers...>())
    router& head(std::string_view path, args_types&&... args) & RUVIA_LIFETIMEBOUND {
        return add<modifiers...>("HEAD", path, std::forward<args_types>(args)...);
    }
    template <route_modifier... modifiers, typename... args_types>
    router& head(std::string_view, args_types&&...) && = delete;

    template <route_modifier... modifiers, typename... args_types>
        requires(detail::check_http_route_args<detail::route_model_arguments<>, detail::route_arg_pack<args_types...>, modifiers...>())
    router& options(std::string_view path, args_types&&... args) & RUVIA_LIFETIMEBOUND {
        return add<modifiers...>("OPTIONS", path, std::forward<args_types>(args)...);
    }
    template <route_modifier... modifiers, typename... args_types>
    router& options(std::string_view, args_types&&...) && = delete;

    template <route_modifier... modifiers, typename... args_types>
        requires(detail::check_stream_http_route_args<detail::route_model_arguments<>, detail::route_arg_pack<args_types...>, modifiers...>())
    router& stream(std::string_view method, std::string_view path, args_types&&... args) & RUVIA_LIFETIMEBOUND {
        auto tuple = std::forward_as_tuple(std::forward<args_types>(args)...);
        constexpr std::size_t mod_count = sizeof...(args_types) - 1;
        auto descriptors = detail::build_route_descriptors<modifiers...>({}, std::move(tuple), std::make_index_sequence<mod_count>{});
        auto models = detail::merged_route_models<decltype(tuple), modifiers...>(std::make_index_sequence<mod_count>{});
        return add_stream(method, path, detail::bind_router_http_callback(std::forward<std::tuple_element_t<mod_count, decltype(tuple)>>(std::get<mod_count>(tuple)), models), descriptors);
    }
    template <route_modifier... modifiers, typename... args_types>
    router& stream(std::string_view, std::string_view, args_types&&...) && = delete;

    // The WebSocket route of `path`: `(upgraded_context&, websocket&, const Models&...) -> task<void>`.
    template <route_modifier... modifiers, typename fn_type>
        requires(!route_modifier<std::remove_cvref_t<fn_type>> && []<typename... model_types>(detail::route_model_arguments<model_types...>) {
            return detail::router_websocket_callback<fn_type, model_types...>;
        }(detail::route_models<modifiers...>()))
    router& websocket(std::string_view path, fn_type&& handler, websocket_route_config config = {}) & RUVIA_LIFETIMEBOUND {
        const std::array<detail::controller_middleware_descriptor, sizeof...(modifiers)> descriptors{detail::make_route_modifier_descriptor<modifiers>()...};
        return add_websocket(path, detail::bind_router_websocket_callback(std::forward<fn_type>(handler), detail::route_models<modifiers...>()), std::move(config), descriptors);
    }
    template <route_modifier... modifiers, typename first_modifier, typename... rest_types>
        requires(route_modifier<std::remove_cvref_t<first_modifier>> && detail::check_websocket_variadic_args<detail::route_model_arguments<>, detail::route_arg_pack<first_modifier, rest_types...>, modifiers...>())
    router& websocket(std::string_view path, first_modifier&& first, rest_types&&... rest) & RUVIA_LIFETIMEBOUND {
        return dispatch_websocket_variadic<detail::route_model_arguments<>, modifiers...>({}, path, std::forward<first_modifier>(first), std::forward<rest_types>(rest)...);
    }
    template <route_modifier... modifiers, typename fn_type>
        requires(!route_modifier<std::remove_cvref_t<fn_type>>)
    router& websocket(std::string_view, fn_type&&, websocket_route_config = {}) && = delete;
    template <route_modifier... modifiers, typename first_modifier, typename... rest_types>
        requires(route_modifier<std::remove_cvref_t<first_modifier>> && sizeof...(rest_types) >= 1)
    router& websocket(std::string_view, first_modifier&&, rest_types&&...) && = delete;

    // CONNECT to host:port or "*": `(upgraded_context&, http_tunnel&, const Models&...) -> task<void>`.
    template <route_modifier... modifiers, typename fn_type>
        requires(!route_modifier<std::remove_cvref_t<fn_type>> && []<typename... model_types>(detail::route_model_arguments<model_types...>) {
            return detail::router_tunnel_callback<fn_type, model_types...>;
        }(detail::route_models<modifiers...>()))
    router& connect(std::string_view authority, fn_type&& handler, http_tunnel_route_config config = {}) & RUVIA_LIFETIMEBOUND {
        const std::array<detail::controller_middleware_descriptor, sizeof...(modifiers)> descriptors{detail::make_route_modifier_descriptor<modifiers>()...};
        return add_tunnel({}, authority, detail::bind_router_tunnel_callback(std::forward<fn_type>(handler), detail::route_models<modifiers...>()), config, descriptors);
    }
    template <route_modifier... modifiers, typename first_modifier, typename... rest_types>
        requires(route_modifier<std::remove_cvref_t<first_modifier>> && detail::check_tunnel_variadic_args<detail::route_model_arguments<>, detail::route_arg_pack<first_modifier, rest_types...>, modifiers...>())
    router& connect(std::string_view authority, first_modifier&& first, rest_types&&... rest) & RUVIA_LIFETIMEBOUND {
        return dispatch_tunnel_variadic<detail::route_model_arguments<>, modifiers...>({}, {}, authority, std::forward<first_modifier>(first), std::forward<rest_types>(rest)...);
    }
    template <route_modifier... modifiers, typename fn_type>
        requires(!route_modifier<std::remove_cvref_t<fn_type>>)
    router& connect(std::string_view, fn_type&&, http_tunnel_route_config = {}) && = delete;
    template <route_modifier... modifiers, typename first_modifier, typename... rest_types>
        requires(route_modifier<std::remove_cvref_t<first_modifier>> && sizeof...(rest_types) >= 1)
    router& connect(std::string_view, first_modifier&&, rest_types&&...) && = delete;

    // Extended CONNECT protocol on `path`: `(upgraded_context&, http_tunnel&, const Models&...) -> task<void>`.
    template <route_modifier... modifiers, typename fn_type>
        requires(!route_modifier<std::remove_cvref_t<fn_type>> && []<typename... model_types>(detail::route_model_arguments<model_types...>) {
            return detail::router_tunnel_callback<fn_type, model_types...>;
        }(detail::route_models<modifiers...>()))
    router& connect_protocol(std::string_view protocol, std::string_view path, fn_type&& handler, http_tunnel_route_config config = {}) & RUVIA_LIFETIMEBOUND {
        const std::array<detail::controller_middleware_descriptor, sizeof...(modifiers)> descriptors{detail::make_route_modifier_descriptor<modifiers>()...};
        return add_tunnel(protocol, path, detail::bind_router_tunnel_callback(std::forward<fn_type>(handler), detail::route_models<modifiers...>()), config, descriptors);
    }
    template <route_modifier... modifiers, typename first_modifier, typename... rest_types>
        requires(route_modifier<std::remove_cvref_t<first_modifier>> && detail::check_tunnel_variadic_args<detail::route_model_arguments<>, detail::route_arg_pack<first_modifier, rest_types...>, modifiers...>())
    router& connect_protocol(std::string_view protocol, std::string_view path, first_modifier&& first, rest_types&&... rest) & RUVIA_LIFETIMEBOUND {
        return dispatch_tunnel_variadic<detail::route_model_arguments<>, modifiers...>({}, protocol, path, std::forward<first_modifier>(first), std::forward<rest_types>(rest)...);
    }
    template <route_modifier... modifiers, typename fn_type>
        requires(!route_modifier<std::remove_cvref_t<fn_type>>)
    router& connect_protocol(std::string_view, std::string_view, fn_type&&, http_tunnel_route_config = {}) && = delete;
    template <route_modifier... modifiers, typename first_modifier, typename... rest_types>
        requires(route_modifier<std::remove_cvref_t<first_modifier>> && sizeof...(rest_types) >= 1)
    router& connect_protocol(std::string_view, std::string_view, first_modifier&&, rest_types&&...) && = delete;

private:
    template <typename tuple_type, std::size_t count, route_modifier... modifiers>
    using child_group_type = detail::route_group_for_prefix_t<detail::route_model_arguments<>, tuple_type, count, modifiers...>;

public:
    // Route groups: either pass a callback receiving `route_group<Models...>&`,
    // or omit the callback to obtain a handle for prefix + shared middleware
    // and group-level model validation scoping.
    template <route_modifier... modifiers, typename... args_types>
        requires(detail::all_tuple_copyable_route_modifiers<std::tuple<args_types&&...>>(std::make_index_sequence<sizeof...(args_types)>{}))
    [[nodiscard]] child_group_type<std::tuple<args_types&&...>, sizeof...(args_types), modifiers...> group(std::string_view prefix, args_types&&... group_modifiers) & RUVIA_LIFETIMEBOUND;
    template <route_modifier... modifiers, typename... args_types>
        requires(detail::all_tuple_copyable_route_modifiers<std::tuple<args_types&&...>>(std::make_index_sequence<sizeof...(args_types)>{}))
    child_group_type<std::tuple<args_types&&...>, sizeof...(args_types), modifiers...> group(std::string_view, args_types&&...) && = delete;

    template <route_modifier... modifiers, typename... args_types>
        requires(sizeof...(args_types) >= 1 &&
            detail::all_tuple_copyable_route_modifiers<std::tuple<args_types&&...>>(std::make_index_sequence<sizeof...(args_types) - 1>{}) &&
            detail::valid_group_callback<
                std::tuple_element_t<sizeof...(args_types) - 1, std::tuple<args_types&&...>>,
                child_group_type<std::tuple<args_types&&...>, sizeof...(args_types) - 1, modifiers...>>)
    router& group(std::string_view prefix, args_types&&... args) & RUVIA_LIFETIMEBOUND;
    template <route_modifier... modifiers, typename... args_types>
        requires(sizeof...(args_types) >= 1 &&
                    detail::all_tuple_copyable_route_modifiers<std::tuple<args_types&&...>>(std::make_index_sequence<sizeof...(args_types) - 1>{}) &&
                    detail::valid_group_callback<
                        std::tuple_element_t<sizeof...(args_types) - 1, std::tuple<args_types&&...>>,
                        child_group_type<std::tuple<args_types&&...>, sizeof...(args_types) - 1, modifiers...>>)
    router& group(std::string_view, args_types&&...) && = delete;

    // use(), use_at(), use_worker_state(), on_error(), on_not_found() and
    // rate_limit() are the dispatch_configuration members application shares.
    // Here they apply to the requests this router dispatches, are counted and
    // instantiated per router (which is per worker), and are accepted on the
    // owner worker until freeze().

    // Lend caller-owned clients and per-worker state to the requests this
    // router dispatches, so worker_services_access::http_client(alias),
    // worker_state<T>() and extension capabilities (such as ruvia::db() /
    // ruvia::redis() bound via ruvia::bind_db() / ruvia::bind_redis()) resolve
    // here. A router with any bound client resolves every client lookup only
    // among its own, and one with any bound state every state lookup; otherwise
    // the host's registrations apply. Each client must run on this router's
    // worker (std::invalid_argument otherwise) and, like each state, outlive
    // every dispatch: shut it down only after the host serving this router has
    // shut down. Aliases are unique per kind; "default" is what alias-less
    // lookups name.
    // alias names this client's default configuration in this router.
    router& bind_http_client(std::string_view alias, const http_client& client RUVIA_LIFETIMEBOUND) & RUVIA_LIFETIMEBOUND;
    router& bind_http_client(std::string_view, const http_client&) && = delete;
    router& bind_http_client(std::string_view, const http_client&&) = delete;
    template <typename client_type>
    router& bind_client_extension(const worker_ref& client_worker, borrowed_text alias, const client_type& client RUVIA_LIFETIMEBOUND) & RUVIA_LIFETIMEBOUND {
        return bind_erased_client_extension(type_key<client_type>(), client_worker, alias.view(), std::addressof(client));
    }
    template <typename client_type>
    router& bind_client_extension(const worker_ref&, borrowed_text, const client_type&) && = delete;
    template <typename client_type>
    router& bind_client_extension(const worker_ref&, borrowed_text, const client_type&&) = delete;
    // One caller-owned instance per type; the router never destroys it. The
    // lending counterpart of use_worker_state(), whose instance it owns.
    template <typename state_type>
    router& bind_worker_state(state_type& state RUVIA_LIFETIMEBOUND) & RUVIA_LIFETIMEBOUND {
        return add_worker_state(detail::worker_state_definition::borrow(state));
    }
    template <typename state_type>
    router& bind_worker_state(state_type&) && = delete;

    // Mounts a document-root publisher onto this standalone router before
    // freeze(). Unmatched requests check the publisher's latest snapshot before
    // falling back to on_not_found(); snapshot updates take effect atomically
    // between requests. Pass nullptr to clear.
    router& set_document_root(document_root_publisher publisher) & RUVIA_LIFETIMEBOUND;
    router& set_document_root(document_root_publisher) && = delete;
    router& set_document_root(std::nullptr_t) & RUVIA_LIFETIMEBOUND;
    router& set_document_root(std::nullptr_t) && = delete;

    // Compiles the shared route/method/parameter/middleware engine and creates
    // this worker's middleware once. Failure leaves configuration editable;
    // success seals every registration. Repeated freeze is a logic error.
    void freeze() &;
    void freeze() && = delete;

    // Single-shot for each request, before another response has been selected.
    // Uses the transport's cancellation, body budgets, response writer,
    // WebSocket/tunnel acceptance and connection services. HEAD/OPTIONS/405/
    // 501, errors, middleware, URL generation and buffered subrequests use the
    // normal route engine.
    // Cold operations retain router state and belong to the request's scope;
    // neither a saved operation nor a handler may outlive its request.
    [[nodiscard]] task<void> dispatch(request_stream& stream) &;
    task<void> dispatch(request_stream&) && = delete;

private:
    friend class dispatch_configuration<router>;
    template <typename...>
    friend class route_group;

    template <typename prefix_models, route_modifier... template_modifiers, typename... args_types>
    router& dispatch_websocket_variadic(std::span<const detail::controller_middleware_descriptor> prefix_descriptors, std::string_view path, args_types&&... args) {
        auto tuple = std::forward_as_tuple(std::forward<args_types>(args)...);
        constexpr std::size_t n = sizeof...(args_types);
        using last_type = std::tuple_element_t<n - 1, decltype(tuple)>;
        if constexpr (n >= 2 && detail::route_trailing_config<websocket_route_config, last_type>) {
            constexpr std::size_t mod_count = n - 2;
            static_assert(detail::all_tuple_copyable_route_modifiers<decltype(tuple)>(std::make_index_sequence<mod_count>{}), "leading route arguments must be copy-constructible route modifiers");
            auto descriptors = detail::build_route_descriptors<template_modifiers...>(prefix_descriptors, tuple, std::make_index_sequence<mod_count>{});
            auto models = prefix_models{} + detail::merged_route_models<decltype(tuple), template_modifiers...>(std::make_index_sequence<mod_count>{});
            using handler_type = std::tuple_element_t<mod_count, decltype(tuple)>;
            static_assert([]<typename... model_types>(detail::route_model_arguments<model_types...>) {
                return detail::router_websocket_callback<handler_type, model_types...>;
            }(models), "WebSocket handler must take (upgraded_context&, websocket&, const Models&...) -> task<void>");
            return add_websocket(path, detail::bind_router_websocket_callback(std::forward<handler_type>(std::get<mod_count>(tuple)), models), std::get<n - 1>(tuple), descriptors);
        } else {
            constexpr std::size_t mod_count = n - 1;
            static_assert(detail::all_tuple_copyable_route_modifiers<decltype(tuple)>(std::make_index_sequence<mod_count>{}), "leading route arguments must be copy-constructible route modifiers");
            auto descriptors = detail::build_route_descriptors<template_modifiers...>(prefix_descriptors, tuple, std::make_index_sequence<mod_count>{});
            auto models = prefix_models{} + detail::merged_route_models<decltype(tuple), template_modifiers...>(std::make_index_sequence<mod_count>{});
            using handler_type = std::tuple_element_t<mod_count, decltype(tuple)>;
            static_assert([]<typename... model_types>(detail::route_model_arguments<model_types...>) {
                return detail::router_websocket_callback<handler_type, model_types...>;
            }(models), "WebSocket handler must take (upgraded_context&, websocket&, const Models&...) -> task<void>");
            return add_websocket(path, detail::bind_router_websocket_callback(std::forward<handler_type>(std::get<mod_count>(tuple)), models), {}, descriptors);
        }
    }

    template <typename prefix_models, route_modifier... template_modifiers, typename... args_types>
    router& dispatch_tunnel_variadic(std::span<const detail::controller_middleware_descriptor> prefix_descriptors, std::string_view protocol, std::string_view target, args_types&&... args) {
        auto tuple = std::forward_as_tuple(std::forward<args_types>(args)...);
        constexpr std::size_t n = sizeof...(args_types);
        using last_type = std::tuple_element_t<n - 1, decltype(tuple)>;
        if constexpr (n >= 2 && detail::route_trailing_config<http_tunnel_route_config, last_type>) {
            constexpr std::size_t mod_count = n - 2;
            static_assert(detail::all_tuple_copyable_route_modifiers<decltype(tuple)>(std::make_index_sequence<mod_count>{}), "leading route arguments must be copy-constructible route modifiers");
            auto descriptors = detail::build_route_descriptors<template_modifiers...>(prefix_descriptors, tuple, std::make_index_sequence<mod_count>{});
            auto models = prefix_models{} + detail::merged_route_models<decltype(tuple), template_modifiers...>(std::make_index_sequence<mod_count>{});
            using handler_type = std::tuple_element_t<mod_count, decltype(tuple)>;
            static_assert([]<typename... model_types>(detail::route_model_arguments<model_types...>) {
                return detail::router_tunnel_callback<handler_type, model_types...>;
            }(models), "tunnel handler must take (upgraded_context&, http_tunnel&, const Models&...) -> task<void>");
            return add_tunnel(protocol, target, detail::bind_router_tunnel_callback(std::forward<handler_type>(std::get<mod_count>(tuple)), models), std::get<n - 1>(tuple), descriptors);
        } else {
            constexpr std::size_t mod_count = n - 1;
            static_assert(detail::all_tuple_copyable_route_modifiers<decltype(tuple)>(std::make_index_sequence<mod_count>{}), "leading route arguments must be copy-constructible route modifiers");
            auto descriptors = detail::build_route_descriptors<template_modifiers...>(prefix_descriptors, tuple, std::make_index_sequence<mod_count>{});
            auto models = prefix_models{} + detail::merged_route_models<decltype(tuple), template_modifiers...>(std::make_index_sequence<mod_count>{});
            using handler_type = std::tuple_element_t<mod_count, decltype(tuple)>;
            static_assert([]<typename... model_types>(detail::route_model_arguments<model_types...>) {
                return detail::router_tunnel_callback<handler_type, model_types...>;
            }(models), "tunnel handler must take (upgraded_context&, http_tunnel&, const Models&...) -> task<void>");
            return add_tunnel(protocol, target, detail::bind_router_tunnel_callback(std::forward<handler_type>(std::get<mod_count>(tuple)), models), {}, descriptors);
        }
    }

    router& bind_erased_client_extension(const void* kind_key, const worker_ref& client_worker, std::string_view alias, const void* client) &;
    router& add_controllers(std::span<const detail::controller_registrar> registrars);
    router& add_buffered(std::string_view method, std::string_view path, router_handler handler, std::span<const detail::controller_middleware_descriptor> modifiers);
    router& add_stream(std::string_view method, std::string_view path, router_stream_handler handler, std::span<const detail::controller_middleware_descriptor> modifiers);
    router& add_websocket(std::string_view path, router_stream_handler handler, websocket_route_config config, std::span<const detail::controller_middleware_descriptor> modifiers);
    router& add_tunnel(std::string_view protocol, std::string_view target, router_stream_handler handler, http_tunnel_route_config config, std::span<const detail::controller_middleware_descriptor> modifiers);
    void edit_configuration(function_ref<void(detail::app_configuration&)> edit);

    std::shared_ptr<detail::router_state> state_;
};

// Scoped route registration group created by `router::group(...)` or
// `route_group::group(...)`, inheriting prefix, group middlewares, and
// group-level validated model types (`group_models...`).
template <typename... group_models>
class route_group final {
    using prefix_models_type = detail::route_model_arguments<group_models...>;

public:
    route_group(const route_group&) = delete;
    route_group& operator=(const route_group&) = delete;
    route_group(route_group&&) noexcept = default;
    route_group& operator=(route_group&&) = delete;

    template <route_modifier... modifiers>
        requires((!detail::is_model_validator_modifier<modifiers>) && ...)
    route_group& use() & RUVIA_LIFETIMEBOUND {
        (descriptors_.push_back(detail::make_route_modifier_descriptor<modifiers>()), ...);
        return *this;
    }
    template <route_modifier... modifiers>
    route_group& use() && = delete;

    template <int = 0, typename modifier_type>
        requires(route_modifier<std::remove_cvref_t<modifier_type>> &&
            std::copy_constructible<std::remove_cvref_t<modifier_type>> &&
            !detail::is_model_validator_modifier<modifier_type>)
    route_group& use(modifier_type&& modifier) & RUVIA_LIFETIMEBOUND {
        descriptors_.push_back(detail::make_route_modifier_descriptor_value(std::forward<modifier_type>(modifier)));
        return *this;
    }
    template <int = 0, typename modifier_type>
    route_group& use(modifier_type&&) && = delete;

    template <route_modifier... modifiers, typename... args_types>
        requires(detail::check_http_route_args<prefix_models_type, detail::route_arg_pack<args_types...>, modifiers...>())
    route_group& add(std::string_view method, std::string_view path, args_types&&... args) & RUVIA_LIFETIMEBOUND {
        auto tuple = std::forward_as_tuple(std::forward<args_types>(args)...);
        constexpr std::size_t mod_count = sizeof...(args_types) - 1;
        auto descriptors = detail::build_route_descriptors<modifiers...>(descriptors_, std::move(tuple), std::make_index_sequence<mod_count>{});
        auto models = prefix_models_type{} + detail::merged_route_models<decltype(tuple), modifiers...>(std::make_index_sequence<mod_count>{});
        const auto joined = detail::join_route_group_path(prefix_, path);
        auto bound = detail::bind_router_http_callback(std::forward<std::tuple_element_t<mod_count, decltype(tuple)>>(std::get<mod_count>(tuple)), models);
        if constexpr (std::same_as<decltype(bound), router_stream_handler>) {
            router_.add_stream(method, joined, std::move(bound), descriptors);
        } else {
            router_.add_buffered(method, joined, std::move(bound), descriptors);
        }
        return *this;
    }
    template <route_modifier... modifiers, typename... args_types>
    route_group& add(std::string_view, std::string_view, args_types&&...) && = delete;

    template <route_modifier... modifiers, typename... args_types>
        requires(detail::check_http_route_args<prefix_models_type, detail::route_arg_pack<args_types...>, modifiers...>())
    route_group& get(std::string_view path, args_types&&... args) & RUVIA_LIFETIMEBOUND {
        return add<modifiers...>("GET", path, std::forward<args_types>(args)...);
    }
    template <route_modifier... modifiers, typename... args_types>
    route_group& get(std::string_view, args_types&&...) && = delete;

    template <route_modifier... modifiers, typename... args_types>
        requires(detail::check_http_route_args<prefix_models_type, detail::route_arg_pack<args_types...>, modifiers...>())
    route_group& post(std::string_view path, args_types&&... args) & RUVIA_LIFETIMEBOUND {
        return add<modifiers...>("POST", path, std::forward<args_types>(args)...);
    }
    template <route_modifier... modifiers, typename... args_types>
    route_group& post(std::string_view, args_types&&...) && = delete;

    template <route_modifier... modifiers, typename... args_types>
        requires(detail::check_http_route_args<prefix_models_type, detail::route_arg_pack<args_types...>, modifiers...>())
    route_group& put(std::string_view path, args_types&&... args) & RUVIA_LIFETIMEBOUND {
        return add<modifiers...>("PUT", path, std::forward<args_types>(args)...);
    }
    template <route_modifier... modifiers, typename... args_types>
    route_group& put(std::string_view, args_types&&...) && = delete;

    template <route_modifier... modifiers, typename... args_types>
        requires(detail::check_http_route_args<prefix_models_type, detail::route_arg_pack<args_types...>, modifiers...>())
    route_group& patch(std::string_view path, args_types&&... args) & RUVIA_LIFETIMEBOUND {
        return add<modifiers...>("PATCH", path, std::forward<args_types>(args)...);
    }
    template <route_modifier... modifiers, typename... args_types>
    route_group& patch(std::string_view, args_types&&...) && = delete;

    template <route_modifier... modifiers, typename... args_types>
        requires(detail::check_http_route_args<prefix_models_type, detail::route_arg_pack<args_types...>, modifiers...>())
    route_group& delete_(std::string_view path, args_types&&... args) & RUVIA_LIFETIMEBOUND {
        return add<modifiers...>("DELETE", path, std::forward<args_types>(args)...);
    }
    template <route_modifier... modifiers, typename... args_types>
    route_group& delete_(std::string_view, args_types&&...) && = delete;

    template <route_modifier... modifiers, typename... args_types>
        requires(detail::check_http_route_args<prefix_models_type, detail::route_arg_pack<args_types...>, modifiers...>())
    route_group& head(std::string_view path, args_types&&... args) & RUVIA_LIFETIMEBOUND {
        return add<modifiers...>("HEAD", path, std::forward<args_types>(args)...);
    }
    template <route_modifier... modifiers, typename... args_types>
    route_group& head(std::string_view, args_types&&...) && = delete;

    template <route_modifier... modifiers, typename... args_types>
        requires(detail::check_http_route_args<prefix_models_type, detail::route_arg_pack<args_types...>, modifiers...>())
    route_group& options(std::string_view path, args_types&&... args) & RUVIA_LIFETIMEBOUND {
        return add<modifiers...>("OPTIONS", path, std::forward<args_types>(args)...);
    }
    template <route_modifier... modifiers, typename... args_types>
    route_group& options(std::string_view, args_types&&...) && = delete;

    template <route_modifier... modifiers, typename... args_types>
        requires(detail::check_stream_http_route_args<prefix_models_type, detail::route_arg_pack<args_types...>, modifiers...>())
    route_group& stream(std::string_view method, std::string_view path, args_types&&... args) & RUVIA_LIFETIMEBOUND {
        auto tuple = std::forward_as_tuple(std::forward<args_types>(args)...);
        constexpr std::size_t mod_count = sizeof...(args_types) - 1;
        auto descriptors = detail::build_route_descriptors<modifiers...>(descriptors_, std::move(tuple), std::make_index_sequence<mod_count>{});
        auto models = prefix_models_type{} + detail::merged_route_models<decltype(tuple), modifiers...>(std::make_index_sequence<mod_count>{});
        const auto joined = detail::join_route_group_path(prefix_, path);
        router_.add_stream(method, joined, detail::bind_router_http_callback(std::forward<std::tuple_element_t<mod_count, decltype(tuple)>>(std::get<mod_count>(tuple)), models), descriptors);
        return *this;
    }
    template <route_modifier... modifiers, typename... args_types>
    route_group& stream(std::string_view, std::string_view, args_types&&...) && = delete;

    template <route_modifier... modifiers, typename fn_type>
        requires(!route_modifier<std::remove_cvref_t<fn_type>> && []<typename... model_types>(detail::route_model_arguments<model_types...>) {
            return detail::router_websocket_callback<fn_type, model_types...>;
        }(prefix_models_type{} + detail::route_models<modifiers...>()))
    route_group& websocket(std::string_view path, fn_type&& handler, websocket_route_config config = {}) & RUVIA_LIFETIMEBOUND {
        auto merged = descriptors_;
        merged.reserve(merged.size() + sizeof...(modifiers));
        (merged.push_back(detail::make_route_modifier_descriptor<modifiers>()), ...);
        const auto joined = detail::join_route_group_path(prefix_, path);
        router_.add_websocket(joined, detail::bind_router_websocket_callback(std::forward<fn_type>(handler), prefix_models_type{} + detail::route_models<modifiers...>()), std::move(config), merged);
        return *this;
    }
    template <route_modifier... modifiers, typename first_modifier, typename... rest_types>
        requires(route_modifier<std::remove_cvref_t<first_modifier>> && detail::check_websocket_variadic_args<prefix_models_type, detail::route_arg_pack<first_modifier, rest_types...>, modifiers...>())
    route_group& websocket(std::string_view path, first_modifier&& first, rest_types&&... rest) & RUVIA_LIFETIMEBOUND {
        const auto joined = detail::join_route_group_path(prefix_, path);
        router_.dispatch_websocket_variadic<prefix_models_type, modifiers...>(descriptors_, joined, std::forward<first_modifier>(first), std::forward<rest_types>(rest)...);
        return *this;
    }
    template <route_modifier... modifiers, typename fn_type>
        requires(!route_modifier<std::remove_cvref_t<fn_type>>)
    route_group& websocket(std::string_view, fn_type&&, websocket_route_config = {}) && = delete;
    template <route_modifier... modifiers, typename first_modifier, typename... rest_types>
        requires(route_modifier<std::remove_cvref_t<first_modifier>> && sizeof...(rest_types) >= 1)
    route_group& websocket(std::string_view, first_modifier&&, rest_types&&...) && = delete;

    template <route_modifier... modifiers, typename fn_type>
        requires(!route_modifier<std::remove_cvref_t<fn_type>> && []<typename... model_types>(detail::route_model_arguments<model_types...>) {
            return detail::router_tunnel_callback<fn_type, model_types...>;
        }(prefix_models_type{} + detail::route_models<modifiers...>()))
    route_group& connect(std::string_view authority, fn_type&& handler, http_tunnel_route_config config = {}) & RUVIA_LIFETIMEBOUND {
        auto merged = descriptors_;
        merged.reserve(merged.size() + sizeof...(modifiers));
        (merged.push_back(detail::make_route_modifier_descriptor<modifiers>()), ...);
        router_.add_tunnel({}, authority, detail::bind_router_tunnel_callback(std::forward<fn_type>(handler), prefix_models_type{} + detail::route_models<modifiers...>()), config, merged);
        return *this;
    }
    template <route_modifier... modifiers, typename first_modifier, typename... rest_types>
        requires(route_modifier<std::remove_cvref_t<first_modifier>> && detail::check_tunnel_variadic_args<prefix_models_type, detail::route_arg_pack<first_modifier, rest_types...>, modifiers...>())
    route_group& connect(std::string_view authority, first_modifier&& first, rest_types&&... rest) & RUVIA_LIFETIMEBOUND {
        router_.dispatch_tunnel_variadic<prefix_models_type, modifiers...>(descriptors_, {}, authority, std::forward<first_modifier>(first), std::forward<rest_types>(rest)...);
        return *this;
    }
    template <route_modifier... modifiers, typename fn_type>
        requires(!route_modifier<std::remove_cvref_t<fn_type>>)
    route_group& connect(std::string_view, fn_type&&, http_tunnel_route_config = {}) && = delete;
    template <route_modifier... modifiers, typename first_modifier, typename... rest_types>
        requires(route_modifier<std::remove_cvref_t<first_modifier>> && sizeof...(rest_types) >= 1)
    route_group& connect(std::string_view, first_modifier&&, rest_types&&...) && = delete;

    template <route_modifier... modifiers, typename fn_type>
        requires(!route_modifier<std::remove_cvref_t<fn_type>> && []<typename... model_types>(detail::route_model_arguments<model_types...>) {
            return detail::router_tunnel_callback<fn_type, model_types...>;
        }(prefix_models_type{} + detail::route_models<modifiers...>()))
    route_group& connect_protocol(std::string_view protocol, std::string_view path, fn_type&& handler, http_tunnel_route_config config = {}) & RUVIA_LIFETIMEBOUND {
        auto merged = descriptors_;
        merged.reserve(merged.size() + sizeof...(modifiers));
        (merged.push_back(detail::make_route_modifier_descriptor<modifiers>()), ...);
        const auto joined = detail::join_route_group_path(prefix_, path);
        router_.add_tunnel(protocol, joined, detail::bind_router_tunnel_callback(std::forward<fn_type>(handler), prefix_models_type{} + detail::route_models<modifiers...>()), config, merged);
        return *this;
    }
    template <route_modifier... modifiers, typename first_modifier, typename... rest_types>
        requires(route_modifier<std::remove_cvref_t<first_modifier>> && detail::check_tunnel_variadic_args<prefix_models_type, detail::route_arg_pack<first_modifier, rest_types...>, modifiers...>())
    route_group& connect_protocol(std::string_view protocol, std::string_view path, first_modifier&& first, rest_types&&... rest) & RUVIA_LIFETIMEBOUND {
        const auto joined = detail::join_route_group_path(prefix_, path);
        router_.dispatch_tunnel_variadic<prefix_models_type, modifiers...>(descriptors_, protocol, joined, std::forward<first_modifier>(first), std::forward<rest_types>(rest)...);
        return *this;
    }
    template <route_modifier... modifiers, typename fn_type>
        requires(!route_modifier<std::remove_cvref_t<fn_type>>)
    route_group& connect_protocol(std::string_view, std::string_view, fn_type&&, http_tunnel_route_config = {}) && = delete;
    template <route_modifier... modifiers, typename first_modifier, typename... rest_types>
        requires(route_modifier<std::remove_cvref_t<first_modifier>> && sizeof...(rest_types) >= 1)
    route_group& connect_protocol(std::string_view, std::string_view, first_modifier&&, rest_types&&...) && = delete;

private:
    template <typename tuple_type, std::size_t count, route_modifier... modifiers>
    using child_group_type = detail::route_group_for_prefix_t<prefix_models_type, tuple_type, count, modifiers...>;

public:
    template <route_modifier... modifiers, typename... args_types>
        requires(detail::all_tuple_copyable_route_modifiers<std::tuple<args_types&&...>>(std::make_index_sequence<sizeof...(args_types)>{}))
    [[nodiscard]] child_group_type<std::tuple<args_types&&...>, sizeof...(args_types), modifiers...> group(std::string_view prefix, args_types&&... group_modifiers) & RUVIA_LIFETIMEBOUND {
        using child_type = child_group_type<std::tuple<args_types&&...>, sizeof...(args_types), modifiers...>;
        auto tuple = std::forward_as_tuple(std::forward<args_types>(group_modifiers)...);
        return child_type(router_, detail::join_route_group_path(prefix_, prefix), detail::build_route_descriptors<modifiers...>(descriptors_, std::move(tuple), std::make_index_sequence<sizeof...(args_types)>{}));
    }
    template <route_modifier... modifiers, typename... args_types>
        requires(detail::all_tuple_copyable_route_modifiers<std::tuple<args_types&&...>>(std::make_index_sequence<sizeof...(args_types)>{}))
    child_group_type<std::tuple<args_types&&...>, sizeof...(args_types), modifiers...> group(std::string_view, args_types&&...) && = delete;

    template <route_modifier... modifiers, typename... args_types>
        requires(sizeof...(args_types) >= 1 &&
            detail::all_tuple_copyable_route_modifiers<std::tuple<args_types&&...>>(std::make_index_sequence<sizeof...(args_types) - 1>{}) &&
            detail::valid_group_callback<
                std::tuple_element_t<sizeof...(args_types) - 1, std::tuple<args_types&&...>>,
                child_group_type<std::tuple<args_types&&...>, sizeof...(args_types) - 1, modifiers...>>)
    route_group& group(std::string_view prefix, args_types&&... args) & RUVIA_LIFETIMEBOUND {
        constexpr std::size_t mod_count = sizeof...(args_types) - 1;
        using child_type = child_group_type<std::tuple<args_types&&...>, mod_count, modifiers...>;
        auto tuple = std::forward_as_tuple(std::forward<args_types>(args)...);
        auto child = child_type(router_, detail::join_route_group_path(prefix_, prefix), detail::build_route_descriptors<modifiers...>(descriptors_, tuple, std::make_index_sequence<mod_count>{}));
        std::get<mod_count>(tuple)(child);
        return *this;
    }
    template <route_modifier... modifiers, typename... args_types>
        requires(sizeof...(args_types) >= 1 &&
                    detail::all_tuple_copyable_route_modifiers<std::tuple<args_types&&...>>(std::make_index_sequence<sizeof...(args_types) - 1>{}) &&
                    detail::valid_group_callback<
                        std::tuple_element_t<sizeof...(args_types) - 1, std::tuple<args_types&&...>>,
                        child_group_type<std::tuple<args_types&&...>, sizeof...(args_types) - 1, modifiers...>>)
    route_group& group(std::string_view, args_types&&...) && = delete;

private:
    friend class router;
    template <typename...>
    friend class route_group;

    route_group(router& router_value, std::string prefix, std::vector<detail::controller_middleware_descriptor> descriptors) noexcept :
        router_(router_value),
        prefix_(std::move(prefix)),
        descriptors_(std::move(descriptors)) {}

    router& router_;
    std::string prefix_;
    std::vector<detail::controller_middleware_descriptor> descriptors_;
};

template <route_modifier... modifiers, typename... args_types>
    requires(detail::all_tuple_copyable_route_modifiers<std::tuple<args_types&&...>>(std::make_index_sequence<sizeof...(args_types)>{}))
inline router::child_group_type<std::tuple<args_types&&...>, sizeof...(args_types), modifiers...> router::group(std::string_view prefix, args_types&&... group_modifiers) & {
    using child_type = child_group_type<std::tuple<args_types&&...>, sizeof...(args_types), modifiers...>;
    auto tuple = std::forward_as_tuple(std::forward<args_types>(group_modifiers)...);
    return child_type(*this, detail::join_route_group_path({}, prefix), detail::build_route_descriptors<modifiers...>({}, std::move(tuple), std::make_index_sequence<sizeof...(args_types)>{}));
}

template <route_modifier... modifiers, typename... args_types>
    requires(sizeof...(args_types) >= 1 &&
        detail::all_tuple_copyable_route_modifiers<std::tuple<args_types&&...>>(std::make_index_sequence<sizeof...(args_types) - 1>{}) &&
        detail::valid_group_callback<
            std::tuple_element_t<sizeof...(args_types) - 1, std::tuple<args_types&&...>>,
            router::child_group_type<std::tuple<args_types&&...>, sizeof...(args_types) - 1, modifiers...>>)
inline router& router::group(std::string_view prefix, args_types&&... args) & {
    constexpr std::size_t mod_count = sizeof...(args_types) - 1;
    using child_type = child_group_type<std::tuple<args_types&&...>, mod_count, modifiers...>;
    auto tuple = std::forward_as_tuple(std::forward<args_types>(args)...);
    auto child = child_type(*this, detail::join_route_group_path({}, prefix), detail::build_route_descriptors<modifiers...>({}, tuple, std::make_index_sequence<mod_count>{}));
    std::get<mod_count>(tuple)(child);
    return *this;
}

}  // namespace ruvia
