#pragma once

#include <concepts>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include "ruvia/http_error.h"
#include "ruvia/http_response.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/middleware.h"
#include "ruvia/rate_limiting.h"
#include "ruvia/task.h"
#include "ruvia/validation_issue.h"
#include "ruvia/worker_services.h"

namespace ruvia {

class context;
class upgraded_context;
class websocket;
class http_tunnel;

namespace detail {

// One canonical spelling is shared by application, test_app and route_table.
// router_impl receives the already-normalized registrations from the public
// configuration facades.
// A trailing slash does not create a different path scope; accepting both
// spellings at one layer and not another makes duplicate fallback handlers
// order-dependent and lets tests exercise a different route graph.
// "/" (or any all-slash spelling) is rejected: it would scope every path and
// silently shadow or duplicate the unscoped registration, which is the only
// app-wide spelling.
[[nodiscard]] std::string_view normalize_fallback_prefix(std::string_view prefix);
[[nodiscard]] std::string join_route_group_path(std::string_view prefix, std::string_view path);
[[nodiscard]] std::string_view require_extended_connect_protocol(std::string_view protocol);

class router;
class app_configuration;

template <typename t_type>
[[nodiscard]] const t_type& validated_model(const context& context_value);

template <typename controller_type>
class controller_registration_access;

// One registered controller type: how a worker constructs and destroys its
// instance, and how that instance declares its routes. Routes are declared
// once, into the process route plan; every worker afterwards only constructs
// instances.
struct controller_registrar final {
    void* (*create_)(){nullptr};
    void (*destroy_)(void* controller) noexcept = nullptr;
    void (*register_routes_)(void* controller, router&){nullptr};

    [[nodiscard]] friend bool operator==(const controller_registrar&, const controller_registrar&) noexcept = default;
};

template <typename controller_type>
[[nodiscard]] void* create_controller() {
    return std::make_unique<controller_type>().release();
}

template <typename controller_type>
void destroy_controller(void* controller_value) noexcept {
    std::default_delete<controller_type>{}(static_cast<controller_type*>(controller_value));
}

// The one registrar a controller type contributes, shared by RUVIA_ROUTES_END
// (process registry for application), router::controllers<...>() and
// test_app::controllers<...>().
template <typename controller_type>
[[nodiscard]] controller_registrar controller_registrar_of() noexcept {
    static_assert(std::is_final_v<controller_type>, "controller must be final");
    static_assert(std::is_default_constructible_v<controller_type>, "controller must be default constructible");

    return {.create_ = &create_controller<controller_type>, .destroy_ = &destroy_controller<controller_type>, .register_routes_ = &controller_registration_access<controller_type>::register_routes};
}

template <typename t_type>
struct is_task_type : std::false_type {};
template <typename t_type>
struct is_task_type<task<t_type>> : std::true_type {};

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
inline constexpr bool is_json_route_model =
    (!std::is_void_v<t_type>) &&
    (!std::same_as<std::remove_cvref_t<t_type>, http_response>) &&
    (!is_task_type<std::remove_cvref_t<t_type>>::value) &&
    json_serializable<std::remove_cvref_t<t_type>>;

template <typename t_type>
concept valid_http_handler_return =
    std::same_as<t_type, task<void>> ||
    std::same_as<t_type, void> ||
    std::same_as<t_type, task<http_response>> ||
    std::same_as<t_type, http_response> ||
    (unwrapped_task<t_type>::is_task && is_json_route_model<typename unwrapped_task<t_type>::type>) ||
    (!unwrapped_task<t_type>::is_task && is_json_route_model<t_type>);

template <typename t_type>
inline constexpr bool is_stream_http_return = std::same_as<t_type, task<void>> || std::same_as<t_type, void>;

// Only route and enclosing group validators supply typed arguments. Each
// middleware owns its validated value until its downstream task completes.
template <typename... model_types>
struct route_model_arguments final {
    template <typename... inner_types>
    constexpr auto operator+(route_model_arguments<inner_types...>) const noexcept {
        return route_model_arguments<model_types..., inner_types...>{};
    }

    template <typename owner_type, typename result_type>
    static auto signature(result_type (owner_type::*)(context&, const model_types&...)) -> result_type;
    template <typename owner_type, typename result_type>
    static auto signature(result_type (owner_type::*)(context&, const model_types&...) const) -> result_type;
    template <typename owner_type, typename result_type>
    static auto signature(result_type (owner_type::*)(context&, const model_types&...) &) -> result_type;
    template <typename owner_type, typename result_type>
    static auto signature(result_type (owner_type::*)(context&, const model_types&...) const&) -> result_type;

    template <typename owner_type>
    static void websocket_signature(task<void> (owner_type::*)(upgraded_context&, websocket&, const model_types&...));
    template <typename owner_type>
    static void websocket_signature(task<void> (owner_type::*)(upgraded_context&, websocket&, const model_types&...) const);
    template <typename owner_type>
    static void websocket_signature(task<void> (owner_type::*)(upgraded_context&, websocket&, const model_types&...) &);
    template <typename owner_type>
    static void websocket_signature(task<void> (owner_type::*)(upgraded_context&, websocket&, const model_types&...) const&);

    template <typename owner_type>
    static void tunnel_signature(task<void> (owner_type::*)(upgraded_context&, http_tunnel&, const model_types&...));
    template <typename owner_type>
    static void tunnel_signature(task<void> (owner_type::*)(upgraded_context&, http_tunnel&, const model_types&...) const);
    template <typename owner_type>
    static void tunnel_signature(task<void> (owner_type::*)(upgraded_context&, http_tunnel&, const model_types&...) &);
    template <typename owner_type>
    static void tunnel_signature(task<void> (owner_type::*)(upgraded_context&, http_tunnel&, const model_types&...) const&);

    template <typename callback, typename... target_type>
    static decltype(auto) invoke(callback&& fn, context& c, target_type&&... target) {
        return std::invoke(std::forward<callback>(fn), std::forward<target_type>(target)..., c, validated_model<model_types>(c)...);
    }
};

template <typename modifier_type>
constexpr auto modifier_models(std::type_identity<modifier_type>) noexcept {
    if constexpr (is_model_validator_modifier<modifier_type>) {
        return route_model_arguments<typename std::remove_cvref_t<modifier_type>::ruvia_validation_body_type>{};
    } else {
        return route_model_arguments<>{};
    }
}

template <route_modifier... modifier_types>
constexpr auto route_models() noexcept {
    return (route_model_arguments<>{} + ... + modifier_models(std::type_identity<modifier_types>{}));
}

}  // namespace detail

// The dispatch configuration application, test_app and router share, declared
// once: middleware, per-worker state, fallback handlers and the host-wide rate
// limit, all stored in one detail::app_configuration. A host supplies only its
// lifecycle guard -- a stopped application, a test_app before its first
// request(), an unfrozen router on its worker -- and a call that guard refuses
// throws std::logic_error. nullptr clears a setting; a cleared handler is
// destroyed after the host released its guard, so its destructor may reenter
// the host. Non-template members are defined in the library and instantiated
// there for the three hosts.
template <typename host_type>
class dispatch_configuration {
public:
    // Applies a composable configuration installer (such as use_db(cfg),
    // use_redis(cfg), bind_db(alias, client), or user-defined setup bundles)
    // to this host and returns `*this` for fluent chaining.
    template <typename installer_type>
        requires std::invocable<installer_type&&, host_type&>
    host_type& install(installer_type&& installer) & RUVIA_LIFETIMEBOUND {
        auto& self = static_cast<host_type&>(*this);
        std::invoke(std::forward<installer_type>(installer), self);
        return self;
    }
    template <typename installer_type>
    host_type& install(installer_type&&) && = delete;

    // Registers per-worker middleware instances in order before the matched
    // route's controller and route middleware. Arguments are retained at
    // registration; route model validators must be declared on their route.
    template <middleware middleware_type, typename... args_types>
    host_type& use(args_types&&... args) & RUVIA_LIFETIMEBOUND {
        require_editable();
        return add_middleware(detail::make_owned_middleware_descriptor<middleware_type>({}, std::forward<args_types>(args)...));
    }
    template <middleware middleware_type, typename... args_types>
    host_type& use(args_types&&...) && = delete;

    // Registers a constructed middleware value instance directly (copyable
    // stateful middleware such as `rate_limit({.rps_ = 5})`).
    template <int = 0, typename modifier_type>
        requires(middleware<std::remove_cvref_t<modifier_type>> && std::copy_constructible<std::remove_cvref_t<modifier_type>>)
    host_type& use(modifier_type&& modifier) & RUVIA_LIFETIMEBOUND {
        require_editable();
        return add_middleware(detail::make_owned_value_middleware_descriptor({}, std::forward<modifier_type>(modifier)));
    }
    template <int = 0, typename modifier_type>
    host_type& use(modifier_type&&) && = delete;

    // Runs the middleware exactly on requests whose path is under the prefix:
    // whole path segments, compared percent-decoded, with trailing slashes
    // normalized ("/admin" covers "/admin", "/admin/x" and "/%61dmin/x", never
    // "/administrator"). Scope follows the request path, not the route
    // pattern: a route "/:section/panel" runs it for "/admin/panel" but not
    // "/other/panel". Membership is compiled into the route plan; only a route
    // that serves paths both inside and outside the scope checks the request
    // path at dispatch. Middleware constructor arguments cannot be confused
    // with the separately named scope. A "/" prefix throws
    // std::invalid_argument: use<T>() is the only host-wide spelling.
    template <detail::scoped_middleware middleware_type, typename... args_types>
    host_type& use_at(const middleware_scope_options& options, args_types&&... args) & RUVIA_LIFETIMEBOUND {
        require_editable();
        return add_middleware(detail::make_owned_middleware_descriptor<middleware_type>(std::string(detail::normalize_fallback_prefix(options.prefix_.view())), std::forward<args_types>(args)...));
    }
    template <detail::scoped_middleware middleware_type, typename... args_types>
    host_type& use_at(const middleware_scope_options&, args_types&&...) && = delete;

    template <int = 0, typename modifier_type>
        requires(detail::scoped_middleware<std::remove_cvref_t<modifier_type>> && std::copy_constructible<std::remove_cvref_t<modifier_type>>)
    host_type& use_at(const middleware_scope_options& options, modifier_type&& modifier) & RUVIA_LIFETIMEBOUND {
        require_editable();
        return add_middleware(detail::make_owned_value_middleware_descriptor(std::string(detail::normalize_fallback_prefix(options.prefix_.view())), std::forward<modifier_type>(modifier)));
    }
    template <int = 0, typename modifier_type>
    host_type& use_at(const middleware_scope_options&, modifier_type&&) && = delete;

    // The host retains one factory per type. Each worker invokes it once per
    // startup, possibly concurrently. Only the resulting state is worker-local.
    template <typename state_type, typename factory_type>
    host_type& use_worker_state(factory_type&& factory) & RUVIA_LIFETIMEBOUND {
        require_editable();
        return add_worker_state(detail::worker_state_definition::make<state_type>(std::forward<factory_type>(factory)));
    }
    template <typename state_type, typename factory_type>
    host_type& use_worker_state(factory_type&&) && = delete;

    template <typename state_type>
    host_type& use_worker_state() & RUVIA_LIFETIMEBOUND {
        require_editable();
        return add_worker_state(detail::worker_state_definition::make<state_type>());
    }
    template <typename state_type>
    host_type& use_worker_state() && = delete;

    // The host-wide fallbacks; registering one a second time throws
    // std::invalid_argument instead of silently replacing the first.
    host_type& on_error(http_error_handler handler) & RUVIA_LIFETIMEBOUND;
    host_type& on_error(http_error_handler handler) && = delete;
    host_type& on_not_found(http_not_found_handler handler) & RUVIA_LIFETIMEBOUND;
    host_type& on_not_found(http_not_found_handler handler) && = delete;
    host_type& clear_error_handler() & RUVIA_LIFETIMEBOUND;
    host_type& clear_error_handler() && = delete;
    host_type& clear_not_found_handler() & RUVIA_LIFETIMEBOUND;
    host_type& clear_not_found_handler() && = delete;
    // Path-prefix-scoped fallbacks, the Hono sub-app scoping analog: the
    // deepest matching registered prefix wins, matching on whole path
    // segments ("/api" scopes "/api" and "/api/x", never "/apix") compared
    // percent-decoded; the prefix-less on_error/on_not_found remain the host-wide
    // fallback. A trailing slash is ignored; registering an equivalent prefix
    // twice ("/api", "/api/", "/%61pi") throws std::invalid_argument instead
    // of silently choosing by call order, and so does the prefix "/", which
    // would shadow the prefix-less form.
    host_type& on_error_at(scoped_error_handler_options options) & RUVIA_LIFETIMEBOUND;
    host_type& on_error_at(scoped_error_handler_options options) && = delete;
    host_type& on_not_found_at(scoped_not_found_handler_options options) & RUVIA_LIFETIMEBOUND;
    host_type& on_not_found_at(scoped_not_found_handler_options options) && = delete;

    // The rate limit every request of the host passes, matched or not, keyed
    // on the client address; replaces an earlier rule. A route may add its own
    // with ruvia::rate_limit<max, window_ms>; both then apply, so the stricter
    // is what a caller actually meets -- the same "narrower scope may only
    // tighten" rule server_config::max_buffered_body_bytes_ follows.
    //
    // Worker-local: each worker counts independently, so an application with
    // N workers admits up to N times this rule. Size it accordingly.
    host_type& set_rate_limit(rate_limit_config config) & RUVIA_LIFETIMEBOUND;
    host_type& set_rate_limit(rate_limit_config config) && = delete;
    host_type& clear_rate_limit() & RUVIA_LIFETIMEBOUND;
    host_type& clear_rate_limit() && = delete;

private:
    friend host_type;

    dispatch_configuration() = default;

    void require_editable();
    host_type& add_middleware(detail::owned_middleware_descriptor descriptor);
    host_type& add_worker_state(detail::worker_state_definition definition);
    // Runs `change` under the host's lifecycle guard: the host's
    // edit_configuration(function_ref<void(detail::app_configuration&)>).
    template <typename change_type>
    host_type& edit(change_type&& change);
};

}  // namespace ruvia
