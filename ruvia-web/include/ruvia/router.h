#pragma once

#include <array>
#include <concepts>
#include <cstddef>
#include <functional>
#include <memory>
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
#include "ruvia/dispatch_configuration.h"
#include "ruvia/function_ref.h"
#include "ruvia/http_response.h"
#include "ruvia/http_tunnel.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/middleware.h"
#include "ruvia/move_only_function.h"
#include "ruvia/route_handler.h"
#include "ruvia/static_root.h"
#include "ruvia/task.h"
#include "ruvia/websocket.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_services.h"

namespace ruvia {

class request_stream;
class http_client;
class static_root_publisher;
class router;
template <typename... group_models>
class route_group;

namespace detail {

class router_state;

template <typename tuple_type, std::size_t... indices>
constexpr bool all_tuple_copyable_route_modifiers(std::index_sequence<indices...>) noexcept {
    return ((route_modifier<std::remove_cvref_t<std::tuple_element_t<indices, tuple_type>>> && std::copy_constructible<std::remove_cvref_t<std::tuple_element_t<indices, tuple_type>>>) && ...);
}

template <typename tuple_type, typename... template_modifiers, std::size_t... indices>
    requires(all_tuple_copyable_route_modifiers<tuple_type>(std::index_sequence<indices...>{}))
constexpr auto merged_route_models(std::index_sequence<indices...>) noexcept {
    return route_models<template_modifiers..., std::remove_cvref_t<std::tuple_element_t<indices, tuple_type>>...>();
}

template <typename... template_modifiers, typename tuple_type, std::size_t... indices>
[[nodiscard]] std::vector<controller_middleware_descriptor> build_route_descriptors(std::span<const controller_middleware_descriptor> group_descriptors, tuple_type& args, std::index_sequence<indices...>) {
    std::vector<controller_middleware_descriptor> result;
    result.reserve(group_descriptors.size() + sizeof...(template_modifiers) + sizeof...(indices));
    result.insert(result.end(), group_descriptors.begin(), group_descriptors.end());
    (result.push_back(make_route_modifier_descriptor<template_modifiers>()), ...);
    // Only the modifier prefix is consumed here.
    (result.push_back(make_route_modifier_descriptor_value(std::forward<std::tuple_element_t<indices, tuple_type>>(std::get<indices>(args)))), ...);
    return result;
}

// The same split drives constraints and registration: a modifier prefix,
// one owned handler, and (only for upgrades) an optional trailing config.
template <typename session_type, typename prefix_models, typename tuple_type, typename... template_modifiers>
struct route_arguments final {
    using config_type = std::conditional_t<std::same_as<session_type, websocket>, websocket_route_config, http_tunnel_route_config>;
    static constexpr auto count = std::tuple_size_v<tuple_type>;
    static constexpr bool has_config = [] {
        if constexpr (std::is_void_v<session_type> || count == 0) {
            return false;
        } else {
            return std::same_as<std::remove_cvref_t<std::tuple_element_t<count - 1, tuple_type>>, config_type>;
        }
    }();
    static constexpr auto tail = has_config ? 2U : 1U;
    static constexpr auto handler_index = count < tail ? 0 : count - tail;
    static constexpr auto indices = std::make_index_sequence<handler_index>{};

    static consteval auto binding() {
        using fn_type = std::tuple_element_t<handler_index, tuple_type>;
        using models = decltype(prefix_models{} + merged_route_models<tuple_type, template_modifiers...>(indices));
        return route_binding<std::decay_t<fn_type>, models, session_type>{};
    }

    static consteval bool valid() {
        if constexpr (count < tail || !all_tuple_copyable_route_modifiers<tuple_type>(indices)) {
            return false;
        } else {
            using fn_type = std::tuple_element_t<handler_index, tuple_type>;
            return (std::is_void_v<session_type> || !route_modifier<std::remove_cvref_t<fn_type>>) &&
                std::constructible_from<std::decay_t<fn_type>, fn_type> && decltype(binding())::valid();
        }
    }

    [[nodiscard]] static config_type take_config(tuple_type& args) {
        if constexpr (has_config) {
            return std::get<count - 1>(std::move(args));
        } else {
            return {};
        }
    }

    [[nodiscard]] static auto bind(tuple_type& args) {
        using fn_type = std::tuple_element_t<handler_index, tuple_type>;
        using route = decltype(binding());
        using signature = typename route::task_type(typename route::context_type&);
        using handler = move_only_function<signature>;
        auto&& fn = std::get<handler_index>(std::move(args));
        if (is_null_callable(fn)) {
            return handler(nullptr);
        }
        if constexpr (route::direct() && std::constructible_from<handler, fn_type>) {
            return handler(std::forward<fn_type>(fn));
        } else {
            struct adapter final {
                std::decay_t<fn_type> fn_;

                auto operator()(typename route::context_type& c) {
                    return route::dispatch(fn_, c);
                }
            };
            return function_access::make<signature, adapter>(std::forward<fn_type>(fn));
        }
    }
};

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

// Shared route registration API inherited by router and route_group.
template <typename derived_type, typename prefix_models_type>
class route_registration_api {
    template <typename tuple_type, std::size_t count, route_modifier... modifiers>
    using child_group_type = route_group_for_prefix_t<prefix_models_type, tuple_type, count, modifiers...>;

public:
    // Methods are case-sensitive HTTP tokens. Extension methods have the same
    // static-path restriction as controller routes. Paths and callbacks are
    // owned before return; template and constructed value modifiers reuse
    // middleware/body policies in registration order before the trailing handler.
    template <route_modifier... modifiers, typename... args_types>
        requires(route_arguments<void, prefix_models_type, std::tuple<args_types&&...>, modifiers...>::valid())
    derived_type& add(std::string_view method, std::string_view path, args_types&&... args) & RUVIA_LIFETIMEBOUND {
        auto& derived = self();
        derived.registration_router().template register_http<prefix_models_type, modifiers...>(derived.registration_descriptors(), std::string(method), derived.resolve_registration_path(path), std::forward<args_types>(args)...);
        return derived;
    }

    template <route_modifier... modifiers, typename... args_types>
        requires(route_arguments<void, prefix_models_type, std::tuple<args_types&&...>, modifiers...>::valid())
    derived_type& get(std::string_view path, args_types&&... args) & RUVIA_LIFETIMEBOUND {
        return add<modifiers...>("GET", path, std::forward<args_types>(args)...);
    }

    template <route_modifier... modifiers, typename... args_types>
        requires(route_arguments<void, prefix_models_type, std::tuple<args_types&&...>, modifiers...>::valid())
    derived_type& post(std::string_view path, args_types&&... args) & RUVIA_LIFETIMEBOUND {
        return add<modifiers...>("POST", path, std::forward<args_types>(args)...);
    }

    template <route_modifier... modifiers, typename... args_types>
        requires(route_arguments<void, prefix_models_type, std::tuple<args_types&&...>, modifiers...>::valid())
    derived_type& put(std::string_view path, args_types&&... args) & RUVIA_LIFETIMEBOUND {
        return add<modifiers...>("PUT", path, std::forward<args_types>(args)...);
    }

    template <route_modifier... modifiers, typename... args_types>
        requires(route_arguments<void, prefix_models_type, std::tuple<args_types&&...>, modifiers...>::valid())
    derived_type& patch(std::string_view path, args_types&&... args) & RUVIA_LIFETIMEBOUND {
        return add<modifiers...>("PATCH", path, std::forward<args_types>(args)...);
    }

    template <route_modifier... modifiers, typename... args_types>
        requires(route_arguments<void, prefix_models_type, std::tuple<args_types&&...>, modifiers...>::valid())
    derived_type& delete_(std::string_view path, args_types&&... args) & RUVIA_LIFETIMEBOUND {
        return add<modifiers...>("DELETE", path, std::forward<args_types>(args)...);
    }

    template <route_modifier... modifiers, typename... args_types>
        requires(route_arguments<void, prefix_models_type, std::tuple<args_types&&...>, modifiers...>::valid())
    derived_type& head(std::string_view path, args_types&&... args) & RUVIA_LIFETIMEBOUND {
        return add<modifiers...>("HEAD", path, std::forward<args_types>(args)...);
    }

    template <route_modifier... modifiers, typename... args_types>
        requires(route_arguments<void, prefix_models_type, std::tuple<args_types&&...>, modifiers...>::valid())
    derived_type& options(std::string_view path, args_types&&... args) & RUVIA_LIFETIMEBOUND {
        return add<modifiers...>("OPTIONS", path, std::forward<args_types>(args)...);
    }

    template <route_modifier... modifiers, typename... args_types>
        requires(route_arguments<void, prefix_models_type, std::tuple<const std::decay_t<args_types>&...>, modifiers...>::valid() && (std::copy_constructible<std::decay_t<args_types>> && ...))
    derived_type& on(argument_list<http_known_method> methods, std::string_view path, args_types&&... args) & RUVIA_LIFETIMEBOUND {
        if (methods.empty()) {
            throw std::invalid_argument("router::on requires at least one HTTP method");
        }
        for (const auto method : methods) {
            const auto token = known_http_method_token(method);
            if (token.empty() || method == http_known_method::connect) {
                throw std::invalid_argument("router::on requires routable HTTP methods");
            }
        }
        std::tuple<std::decay_t<args_types>...> owned(std::forward<args_types>(args)...);
        const auto count = methods.size();
        for (std::size_t i = 0; i < count; ++i) {
            const auto token = known_http_method_token(methods[i]);
            if (i + 1 == count) {
                std::apply([&](auto&... values) {
                    (void)add<modifiers...>(token, path, std::move(values)...);
                }, owned);
            } else {
                std::apply([&](const auto&... values) {
                    (void)add<modifiers...>(token, path, values...);
                }, owned);
            }
        }
        return self();
    }

    template <route_modifier... modifiers, typename... args_types>
        requires(route_arguments<void, prefix_models_type, std::tuple<const std::decay_t<args_types>&...>, modifiers...>::valid() && (std::copy_constructible<std::decay_t<args_types>> && ...))
    derived_type& all(std::string_view path, args_types&&... args) & RUVIA_LIFETIMEBOUND {
        static constexpr std::array methods{http_known_method::get, http_known_method::post, http_known_method::put, http_known_method::patch, http_known_method::delete_, http_known_method::options};
        return on<modifiers...>(methods, path, std::forward<args_types>(args)...);
    }

    // The WebSocket route of `path`: `(upgraded_context&, websocket&, const Models&...) -> task<void>`.
    template <route_modifier... modifiers, typename fn_type>
        requires(route_arguments<::ruvia::websocket, prefix_models_type, std::tuple<fn_type&&>, modifiers...>::valid())
    derived_type& websocket(std::string_view path, fn_type&& handler, websocket_route_config config = {}) & RUVIA_LIFETIMEBOUND {
        auto& derived = self();
        derived.registration_router().template register_websocket<prefix_models_type, modifiers...>(derived.registration_descriptors(), derived.resolve_registration_path(path), std::forward<fn_type>(handler), std::move(config));
        return derived;
    }
    template <route_modifier... modifiers, typename first_modifier, typename... rest_types>
        requires(route_modifier<std::remove_cvref_t<first_modifier>> && route_arguments<::ruvia::websocket, prefix_models_type, std::tuple<first_modifier&&, rest_types&&...>, modifiers...>::valid())
    derived_type& websocket(std::string_view path, first_modifier&& first, rest_types&&... rest) & RUVIA_LIFETIMEBOUND {
        auto& derived = self();
        derived.registration_router().template register_websocket<prefix_models_type, modifiers...>(derived.registration_descriptors(), derived.resolve_registration_path(path), std::forward<first_modifier>(first), std::forward<rest_types>(rest)...);
        return derived;
    }

    // CONNECT to host:port or "*": `(upgraded_context&, http_tunnel&, const Models&...) -> task<void>`.
    template <route_modifier... modifiers, typename fn_type>
        requires(route_arguments<http_tunnel, prefix_models_type, std::tuple<fn_type&&>, modifiers...>::valid())
    derived_type& connect(std::string_view authority, fn_type&& handler, http_tunnel_route_config config = {}) & RUVIA_LIFETIMEBOUND {
        auto& derived = self();
        derived.registration_router().template register_tunnel<prefix_models_type, modifiers...>(derived.registration_descriptors(), {}, std::string(authority), std::forward<fn_type>(handler), std::move(config));
        return derived;
    }
    template <route_modifier... modifiers, typename first_modifier, typename... rest_types>
        requires(route_modifier<std::remove_cvref_t<first_modifier>> && route_arguments<http_tunnel, prefix_models_type, std::tuple<first_modifier&&, rest_types&&...>, modifiers...>::valid())
    derived_type& connect(std::string_view authority, first_modifier&& first, rest_types&&... rest) & RUVIA_LIFETIMEBOUND {
        auto& derived = self();
        derived.registration_router().template register_tunnel<prefix_models_type, modifiers...>(derived.registration_descriptors(), {}, std::string(authority), std::forward<first_modifier>(first), std::forward<rest_types>(rest)...);
        return derived;
    }

    // Extended CONNECT protocol on `path`: `(upgraded_context&, http_tunnel&, const Models&...) -> task<void>`.
    template <route_modifier... modifiers, typename fn_type>
        requires(route_arguments<http_tunnel, prefix_models_type, std::tuple<fn_type&&>, modifiers...>::valid())
    derived_type& connect_protocol(std::string_view protocol, std::string_view path, fn_type&& handler, http_tunnel_route_config config = {}) & RUVIA_LIFETIMEBOUND {
        auto& derived = self();
        auto& owner = derived.registration_router();
        owner.editable_state();
        owner.template register_tunnel<prefix_models_type, modifiers...>(derived.registration_descriptors(), std::string(require_extended_connect_protocol(protocol)), derived.resolve_registration_path(path), std::forward<fn_type>(handler), std::move(config));
        return derived;
    }
    template <route_modifier... modifiers, typename first_modifier, typename... rest_types>
        requires(route_modifier<std::remove_cvref_t<first_modifier>> && route_arguments<http_tunnel, prefix_models_type, std::tuple<first_modifier&&, rest_types&&...>, modifiers...>::valid())
    derived_type& connect_protocol(std::string_view protocol, std::string_view path, first_modifier&& first, rest_types&&... rest) & RUVIA_LIFETIMEBOUND {
        auto& derived = self();
        auto& owner = derived.registration_router();
        owner.editable_state();
        owner.template register_tunnel<prefix_models_type, modifiers...>(derived.registration_descriptors(), std::string(require_extended_connect_protocol(protocol)), derived.resolve_registration_path(path), std::forward<first_modifier>(first), std::forward<rest_types>(rest)...);
        return derived;
    }

    // Route groups: either pass a callback receiving `route_group<Models...>&`,
    // or omit the callback to obtain a handle for prefix + shared middleware
    // and group-level model validation scoping.
    template <route_modifier... modifiers, typename... args_types>
        requires(all_tuple_copyable_route_modifiers<std::tuple<args_types&&...>>(std::make_index_sequence<sizeof...(args_types)>{}))
    [[nodiscard]] child_group_type<std::tuple<args_types&&...>, sizeof...(args_types), modifiers...> group(std::string_view prefix, args_types&&... group_modifiers) & RUVIA_LIFETIMEBOUND {
        using child_type = child_group_type<std::tuple<args_types&&...>, sizeof...(args_types), modifiers...>;
        auto& derived = self();
        auto tuple = std::forward_as_tuple(std::forward<args_types>(group_modifiers)...);
        return derived.registration_router().template make_group<child_type, modifiers...>(derived.registration_descriptors(), derived.registration_prefix(), prefix, tuple, std::make_index_sequence<sizeof...(args_types)>{});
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
        derived.registration_router().template make_group<child_type, modifiers...>(derived.registration_descriptors(), derived.registration_prefix(), prefix, tuple, std::make_index_sequence<mod_count>{});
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
class router final : public dispatch_configuration<router>, public detail::route_registration_api<router, detail::route_model_arguments<>> {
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

    // use(), use_at(), use_worker_state(), on_error(), on_not_found() and
    // rate_limit() are the dispatch_configuration members application shares.
    // Here they apply to the requests this router dispatches, are counted and
    // instantiated per router (which is per worker), and are accepted on the
    // owner worker until freeze().

    // Lend caller-owned clients and per-worker state to the requests this
    // router dispatches, so worker_services_access::http_client(alias) (via
    // routes.install(ruvia::bind_http_client(alias, client))),
    // worker_state<T>() and extension capabilities (such as ruvia::db() /
    // ruvia::redis() bound via ruvia::bind_db() / ruvia::bind_redis()) can use
    // them. Explicit bindings take precedence for the matching client kind
    // and alias or state type; a miss can use the host's registrations.
    // This overlays individual bindings, not arbitrary extension registries.
    // Each client must run on this router's worker (std::invalid_argument
    // otherwise) and, like each state, outlive every dispatch: shut it down
    // only after the host serving this router has shut down. Aliases are
    // unique per kind; "default" is what alias-less lookups name.
    template <typename client_type>
    router& bind_client_extension(const worker_ref& client_worker, borrowed_text alias, const client_type& client RUVIA_LIFETIMEBOUND) & RUVIA_LIFETIMEBOUND {
        return bind_erased_client_extension(type_key<client_type>(), client_worker, alias.view(), std::addressof(client));
    }
    template <typename client_type>
    router& bind_client_extension(const worker_ref&, borrowed_text, const client_type&&) = delete;
    // One caller-owned instance per type; the router never destroys it. The
    // lending counterpart of use_worker_state(), whose instance it owns.
    template <typename state_type>
    router& bind_worker_state(state_type& state RUVIA_LIFETIMEBOUND) & RUVIA_LIFETIMEBOUND {
        return add_worker_state(detail::worker_state_definition::borrow(state));
    }

    // Mounts a static-root publisher (or builds one from config) onto this
    // standalone router before freeze(). Unmatched requests check the
    // publisher's latest snapshot before falling back to on_not_found();
    // snapshot updates take effect atomically between requests.
    router& set_static_root(static_root_publisher publisher) & RUVIA_LIFETIMEBOUND;
    router& set_static_root(static_root_publisher_config config) & RUVIA_LIFETIMEBOUND;
    router& clear_static_root() & RUVIA_LIFETIMEBOUND;

    // Compiles the shared route/method/parameter/middleware engine and creates
    // this worker's middleware once. Failure leaves configuration editable;
    // success seals every registration. Repeated freeze is a logic error.
    void freeze() &;

    // Single-shot for each request, before another response has been selected.
    // Uses the transport's cancellation, body budgets, response writer,
    // WebSocket/tunnel acceptance and connection services. HEAD/OPTIONS/405/
    // 501, errors, middleware, URL generation and buffered subrequests use the
    // normal route engine.
    // Cold operations retain router state and belong to the request's scope;
    // neither a saved operation nor a handler may outlive its request.
    [[nodiscard]] task<void> dispatch(request_stream& stream) &;

private:
    friend class dispatch_configuration<router>;
    template <typename, typename>
    friend class detail::route_registration_api;
    template <typename...>
    friend class route_group;

    using descriptor_list = std::vector<detail::controller_middleware_descriptor>;
    using descriptor_view = std::span<const detail::controller_middleware_descriptor>;

    [[nodiscard]] router& registration_router() noexcept {
        return *this;
    }
    [[nodiscard]] descriptor_view registration_descriptors() const noexcept {
        return {};
    }
    [[nodiscard]] std::string_view registration_prefix() const noexcept {
        return {};
    }
    [[nodiscard]] std::string resolve_registration_path(std::string_view path) const {
        return std::string(path);
    }

    detail::router_state& editable_state();

    // User-defined copies, moves and destructors can re-enter the router,
    // including while registrations are being relocated.
    class registration_guard final {
    public:
        explicit registration_guard(router& owner);
        registration_guard(const registration_guard&) = delete;
        registration_guard& operator=(const registration_guard&) = delete;
        ~registration_guard();

    private:
        detail::router_state& state_;
    };

    template <typename child_type, route_modifier... modifiers, typename tuple_type, std::size_t... indices>
    auto make_group(descriptor_view inherited, std::string_view parent, std::string_view prefix, tuple_type& args, std::index_sequence<indices...> sequence) {
        constexpr auto count = sizeof...(indices);
        constexpr bool has_callback = count != std::tuple_size_v<tuple_type>;
        auto child = [&] {
            registration_guard guard(*this);
            if constexpr (has_callback) {
                if (detail::is_null_callable(std::get<count>(args))) {
                    throw std::invalid_argument("route group callback must not be empty");
                }
            }
            auto joined = detail::join_route_group_path(parent, prefix);
            return child_type(*this, std::move(joined), detail::build_route_descriptors<modifiers...>(inherited, args, sequence));
        }();
        // The callback itself must be free to register nested routes.
        if constexpr (has_callback) {
            std::invoke(std::get<count>(args), child);
        } else {
            return child;
        }
    }

    // Route text and a trailing config may refer to members of a modifier
    // or handler. Own both before binding either.
    template <typename prefix_models, route_modifier... template_modifiers, typename... args_types>
    router& register_http(descriptor_view prefix_descriptors, std::string method, std::string path, args_types&&... args) {
        registration_guard guard(*this);
        auto tuple = std::forward_as_tuple(std::forward<args_types>(args)...);
        using arguments = detail::route_arguments<void, prefix_models, decltype(tuple), template_modifiers...>;
        auto descriptors = detail::build_route_descriptors<template_modifiers...>(prefix_descriptors, tuple, arguments::indices);
        return add_http(std::move(method), std::move(path), arguments::bind(tuple), std::move(descriptors));
    }

    template <typename prefix_models, route_modifier... template_modifiers, typename... args_types>
    router& register_websocket(descriptor_view prefix_descriptors, std::string path, args_types&&... args) {
        registration_guard guard(*this);
        auto tuple = std::forward_as_tuple(std::forward<args_types>(args)...);
        using arguments = detail::route_arguments<::ruvia::websocket, prefix_models, decltype(tuple), template_modifiers...>;
        auto config = arguments::take_config(tuple);
        auto descriptors = detail::build_route_descriptors<template_modifiers...>(prefix_descriptors, tuple, arguments::indices);
        return add_websocket(std::move(path), arguments::bind(tuple), std::move(config), std::move(descriptors));
    }

    template <typename prefix_models, route_modifier... template_modifiers, typename... args_types>
    router& register_tunnel(descriptor_view prefix_descriptors, std::string protocol, std::string target, args_types&&... args) {
        registration_guard guard(*this);
        auto tuple = std::forward_as_tuple(std::forward<args_types>(args)...);
        using arguments = detail::route_arguments<http_tunnel, prefix_models, decltype(tuple), template_modifiers...>;
        const auto config = arguments::take_config(tuple);
        auto descriptors = detail::build_route_descriptors<template_modifiers...>(prefix_descriptors, tuple, arguments::indices);
        return add_tunnel(std::move(protocol), std::move(target), arguments::bind(tuple), config, std::move(descriptors));
    }

    router& bind_erased_client_extension(const void* kind_key, const worker_ref& client_worker, std::string_view alias, const void* client) &;
    router& add_controllers(std::span<const detail::controller_registrar> registrars);
    router& add_http(std::string&& method, std::string&& path, router_handler&& handler, descriptor_list&& modifiers);
    router& add_http(std::string&& method, std::string&& path, router_stream_handler&& handler, descriptor_list&& modifiers);
    router& add_websocket(std::string&& path, router_stream_handler&& handler, websocket_route_config&& config, descriptor_list&& modifiers);
    router& add_tunnel(std::string&& protocol, std::string&& target, router_stream_handler&& handler, http_tunnel_route_config config, descriptor_list&& modifiers);
    void edit_configuration(function_ref<void(detail::app_configuration&)> edit);

    std::shared_ptr<detail::router_state> state_;
};

// Scoped route registration group created by `router::group(...)` or
// `route_group::group(...)`, inheriting prefix, group middlewares, and
// group-level validated model types (`group_models...`).
template <typename... group_models>
class route_group final : public detail::route_registration_api<route_group<group_models...>, detail::route_model_arguments<group_models...>> {
public:
    route_group(const route_group&) = delete;
    route_group& operator=(const route_group&) = delete;
    route_group(route_group&&) noexcept = default;
    route_group& operator=(route_group&&) = delete;

    template <route_modifier... modifiers>
        requires((!detail::is_model_validator_modifier<modifiers>) && ...)
    route_group& use() & RUVIA_LIFETIMEBOUND {
        router_.editable_state();
        if constexpr (sizeof...(modifiers) > 1) {
            descriptors_.reserve(descriptors_.size() + sizeof...(modifiers));
        }
        (descriptors_.push_back(detail::make_route_modifier_descriptor<modifiers>()), ...);
        return *this;
    }

    template <int = 0, typename modifier_type>
        requires(route_modifier<std::remove_cvref_t<modifier_type>> &&
            std::copy_constructible<std::remove_cvref_t<modifier_type>> &&
            !detail::is_model_validator_modifier<modifier_type>)
    route_group& use(modifier_type&& modifier) & RUVIA_LIFETIMEBOUND {
        router::registration_guard guard(router_);
        descriptors_.push_back(detail::make_route_modifier_descriptor_value(std::forward<modifier_type>(modifier)));
        return *this;
    }

private:
    friend class router;
    template <typename, typename>
    friend class detail::route_registration_api;
    template <typename...>
    friend class route_group;

    [[nodiscard]] router& registration_router() noexcept {
        return router_;
    }
    [[nodiscard]] std::span<const detail::controller_middleware_descriptor> registration_descriptors() const noexcept {
        return descriptors_;
    }
    [[nodiscard]] std::string_view registration_prefix() const noexcept {
        return prefix_;
    }
    [[nodiscard]] std::string resolve_registration_path(std::string_view path) const {
        return detail::join_route_group_path(prefix_, path);
    }

    route_group(router& router_value, std::string prefix, std::vector<detail::controller_middleware_descriptor> descriptors) noexcept :
        router_(router_value),
        prefix_(std::move(prefix)),
        descriptors_(std::move(descriptors)) {}

    router& router_;
    std::string prefix_;
    std::vector<detail::controller_middleware_descriptor> descriptors_;
};

}  // namespace ruvia
