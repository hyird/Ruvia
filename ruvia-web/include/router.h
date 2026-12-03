#pragma once

#include <array>
#include <concepts>
#include <cstddef>
#include <memory>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>

#include "controller.h"
#include "function_ref.h"
#include "http_error.h"
#include "http_tunnel.h"
#include "middleware.h"
#include "move_only_function.h"
#include "rate_limiting.h"
#include "task.h"
#include "websocket.h"
#include "worker_ref.h"
#include "worker_services.h"

namespace ruvia {

class request_stream;
class http_client;
class document_root_publisher;
#ifdef RUVIA_ENABLE_DATABASE
class db_client;
#endif
#ifdef RUVIA_ENABLE_REDIS
class redis_client;
#endif
namespace detail {
class router_state;
}

using router_handler = move_only_function<task<http_response>(context&)>;
using router_stream_handler = move_only_function<task<void>(context&)>;

namespace detail {

template <typename result_type, typename target_type, typename... model_types>
struct route_model_call_signatures final {
    using mutable_type = task<result_type> (target_type::*)(context&, const model_types&...);
    using const_type = task<result_type> (target_type::*)(context&, const model_types&...) const;
    using mutable_lvalue_type = task<result_type> (target_type::*)(context&, const model_types&...) &;
    using const_lvalue_type = task<result_type> (target_type::*)(context&, const model_types&...) const&;

    static void accept_mutable(mutable_type) noexcept;
    static void accept_const(const_type) noexcept;
    static void accept_mutable_lvalue(mutable_lvalue_type) noexcept;
    static void accept_const_lvalue(const_lvalue_type) noexcept;
};

template <typename result_type, typename fn_type, typename... model_types>
constexpr bool accepts_route_models(route_model_arguments<model_types...>) noexcept {
    using target_type = std::decay_t<fn_type>;
    using signature = task<result_type>(context&, const model_types&...);
    if constexpr (sizeof...(model_types) == 0) {
        return false;
    } else if constexpr (std::is_class_v<target_type>) {
        // Resolve even a generic or overloaded call operator against the exact
        // model types. Implicit conversions could otherwise conceal a mismatch.
        using signatures = route_model_call_signatures<result_type, target_type, model_types...>;
        constexpr bool mutable_call = requires { signatures::accept_mutable(&target_type::operator()); };
        constexpr bool const_call = requires { signatures::accept_const(&target_type::operator()); };
        constexpr bool mutable_lvalue_call = requires { signatures::accept_mutable_lvalue(&target_type::operator()); };
        constexpr bool const_lvalue_call = requires { signatures::accept_const_lvalue(&target_type::operator()); };
        return mutable_call || const_call || mutable_lvalue_call || const_lvalue_call;
    } else {
        return std::is_convertible_v<target_type, signature*>;
    }
}

template <typename fn_type, typename result_type, typename... modifiers>
concept router_callback = std::constructible_from<move_only_function<task<result_type>(context&)>, fn_type> || accepts_route_models<result_type, fn_type>(route_models<modifiers...>());

template <typename result_type, typename fn_type, typename... model_types>
move_only_function<task<result_type>(context&)> bind_router_callback(fn_type&& fn, route_model_arguments<model_types...> models) {
    if constexpr (accepts_route_models<result_type, fn_type>(decltype(models){})) {
        using target_type = std::remove_cvref_t<fn_type>;
        using typed_callback = move_only_function<task<result_type>(context&, const model_types&...)>;
        if constexpr (std::is_pointer_v<target_type> || std::same_as<target_type, typed_callback>) {
            if (!fn) {
                return nullptr;
            }
        }
        return [callback = std::forward<fn_type>(fn)](context& c) mutable {
            return decltype(models)::invoke(callback, c);
        };
    } else {
        return std::forward<fn_type>(fn);
    }
}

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
    // owned before return; modifiers reuse controller middleware/body policies.
    template <route_modifier... modifiers, typename fn_type = router_handler>
        requires detail::router_callback<fn_type, http_response, modifiers...>
    router& add(std::string_view method, std::string_view path, fn_type&& handler) & RUVIA_LIFETIMEBOUND {
        const std::array<detail::controller_middleware_descriptor, sizeof...(modifiers)> descriptors{detail::make_route_modifier_descriptor<modifiers>()...};
        return add_buffered(method, path, detail::bind_router_callback<http_response>(std::forward<fn_type>(handler), detail::route_models<modifiers...>()), descriptors);
    }
    template <route_modifier... modifiers, typename fn_type = router_handler>
    router& add(std::string_view, std::string_view, fn_type&&) && = delete;

    template <route_modifier... modifiers, typename fn_type = router_handler>
        requires detail::router_callback<fn_type, http_response, modifiers...>
    router& get(std::string_view path, fn_type&& handler) & RUVIA_LIFETIMEBOUND {
        return add<modifiers...>("GET", path, std::forward<fn_type>(handler));
    }
    template <route_modifier... modifiers, typename fn_type = router_handler>
    router& get(std::string_view, fn_type&&) && = delete;

    template <route_modifier... modifiers, typename fn_type = router_handler>
        requires detail::router_callback<fn_type, http_response, modifiers...>
    router& post(std::string_view path, fn_type&& handler) & RUVIA_LIFETIMEBOUND {
        return add<modifiers...>("POST", path, std::forward<fn_type>(handler));
    }
    template <route_modifier... modifiers, typename fn_type = router_handler>
    router& post(std::string_view, fn_type&&) && = delete;

    template <route_modifier... modifiers, typename fn_type = router_handler>
        requires detail::router_callback<fn_type, http_response, modifiers...>
    router& put(std::string_view path, fn_type&& handler) & RUVIA_LIFETIMEBOUND {
        return add<modifiers...>("PUT", path, std::forward<fn_type>(handler));
    }
    template <route_modifier... modifiers, typename fn_type = router_handler>
    router& put(std::string_view, fn_type&&) && = delete;

    template <route_modifier... modifiers, typename fn_type = router_handler>
        requires detail::router_callback<fn_type, http_response, modifiers...>
    router& patch(std::string_view path, fn_type&& handler) & RUVIA_LIFETIMEBOUND {
        return add<modifiers...>("PATCH", path, std::forward<fn_type>(handler));
    }
    template <route_modifier... modifiers, typename fn_type = router_handler>
    router& patch(std::string_view, fn_type&&) && = delete;

    template <route_modifier... modifiers, typename fn_type = router_handler>
        requires detail::router_callback<fn_type, http_response, modifiers...>
    router& delete_(std::string_view path, fn_type&& handler) & RUVIA_LIFETIMEBOUND {
        return add<modifiers...>("DELETE", path, std::forward<fn_type>(handler));
    }
    template <route_modifier... modifiers, typename fn_type = router_handler>
    router& delete_(std::string_view, fn_type&&) && = delete;

    template <route_modifier... modifiers, typename fn_type = router_handler>
        requires detail::router_callback<fn_type, http_response, modifiers...>
    router& head(std::string_view path, fn_type&& handler) & RUVIA_LIFETIMEBOUND {
        return add<modifiers...>("HEAD", path, std::forward<fn_type>(handler));
    }
    template <route_modifier... modifiers, typename fn_type = router_handler>
    router& head(std::string_view, fn_type&&) && = delete;

    template <route_modifier... modifiers, typename fn_type = router_handler>
        requires detail::router_callback<fn_type, http_response, modifiers...>
    router& options(std::string_view path, fn_type&& handler) & RUVIA_LIFETIMEBOUND {
        return add<modifiers...>("OPTIONS", path, std::forward<fn_type>(handler));
    }
    template <route_modifier... modifiers, typename fn_type = router_handler>
    router& options(std::string_view, fn_type&&) && = delete;

    template <route_modifier... modifiers, typename fn_type = router_stream_handler>
        requires detail::router_callback<fn_type, void, modifiers...>
    router& stream(std::string_view method, std::string_view path, fn_type&& handler) & RUVIA_LIFETIMEBOUND {
        const std::array<detail::controller_middleware_descriptor, sizeof...(modifiers)> descriptors{detail::make_route_modifier_descriptor<modifiers>()...};
        return add_stream(method, path, detail::bind_router_callback<void>(std::forward<fn_type>(handler), detail::route_models<modifiers...>()), descriptors);
    }
    template <route_modifier... modifiers, typename fn_type = router_stream_handler>
    router& stream(std::string_view, std::string_view, fn_type&&) && = delete;

    // The WebSocket route of `path`: an HTTP/1.1 Upgrade GET or an extended
    // CONNECT (RFC 8441, RFC 9220). The terminal after the route's middleware
    // negotiates through request_stream::accept_websocket(); the handler then
    // runs on context::websocket(). A rejected handshake answers 400 without
    // the handler, as does a request to the path offering no upgrade.
    template <route_modifier... modifiers, typename fn_type = router_stream_handler>
        requires detail::router_callback<fn_type, void, modifiers...>
    router& websocket(std::string_view path, fn_type&& handler, websocket_route_config config = {}) & {
        const std::array<detail::controller_middleware_descriptor, sizeof...(modifiers)> descriptors{detail::make_route_modifier_descriptor<modifiers>()...};
        return add_websocket(path, detail::bind_router_callback<void>(std::forward<fn_type>(handler), detail::route_models<modifiers...>()), std::move(config), descriptors);
    }
    template <route_modifier... modifiers, typename fn_type = router_stream_handler>
    router& websocket(std::string_view, fn_type&&, websocket_route_config = {}) && = delete;

    // CONNECT to an exact host:port authority, or "*" for any (RFC 9110
    // §9.3.6). The terminal establishes the tunnel with 200 through
    // request_stream::accept_tunnel(); the handler then runs on
    // context::tunnel().
    template <route_modifier... modifiers, typename fn_type = router_stream_handler>
        requires detail::router_callback<fn_type, void, modifiers...>
    router& connect(std::string_view authority, fn_type&& handler, http_tunnel_route_config config = {}) & {
        const std::array<detail::controller_middleware_descriptor, sizeof...(modifiers)> descriptors{detail::make_route_modifier_descriptor<modifiers>()...};
        return add_tunnel({}, authority, detail::bind_router_callback<void>(std::forward<fn_type>(handler), detail::route_models<modifiers...>()), config, descriptors);
    }
    template <route_modifier... modifiers, typename fn_type = router_stream_handler>
    router& connect(std::string_view, fn_type&&, http_tunnel_route_config = {}) && = delete;

    // An extended CONNECT protocol on `path`; "connect-udp" (RFC 9298) also
    // accepts its HTTP/1.1 Upgrade (with 101) and implies HTTP Datagrams.
    template <route_modifier... modifiers, typename fn_type = router_stream_handler>
        requires detail::router_callback<fn_type, void, modifiers...>
    router& connect_protocol(std::string_view protocol, std::string_view path, fn_type&& handler, http_tunnel_route_config config = {}) & {
        const std::array<detail::controller_middleware_descriptor, sizeof...(modifiers)> descriptors{detail::make_route_modifier_descriptor<modifiers>()...};
        return add_tunnel(protocol, path, detail::bind_router_callback<void>(std::forward<fn_type>(handler), detail::route_models<modifiers...>()), config, descriptors);
    }
    template <route_modifier... modifiers, typename fn_type = router_stream_handler>
    router& connect_protocol(std::string_view, std::string_view, fn_type&&, http_tunnel_route_config = {}) && = delete;

    // use(), use_at(), use_worker_state(), on_error(), on_not_found() and
    // rate_limit() are the dispatch_configuration members application shares.
    // Here they apply to the requests this router dispatches, are counted and
    // instantiated per router (which is per worker), and are accepted on the
    // owner worker until freeze().

    // Lend caller-owned clients and per-worker state to the requests this
    // router dispatches, so worker_services_access::redis(alias), db(alias), http_client(alias)
    // and worker_state<T>() -- and middleware built on them, such as
    // session_middleware -- resolve here. A router with any bound client
    // resolves every client lookup only among its own, and one with any bound
    // state every state lookup; otherwise the host's registrations apply.
    // Each client must run on this router's worker (std::invalid_argument
    // otherwise) and, like each state, outlive every dispatch: shut it down
    // only after the host serving this router has shut down. Aliases are
    // unique per kind; "default" is what alias-less lookups name.
#ifdef RUVIA_ENABLE_REDIS
    router& bind_redis(std::string_view alias, const redis_client& client) &;
    router& bind_redis(std::string_view, const redis_client&) && = delete;
    router& bind_redis(std::string_view, const redis_client&&) = delete;
#endif
#ifdef RUVIA_ENABLE_DATABASE
    router& bind_db(std::string_view alias, const db_client& client) &;
    router& bind_db(std::string_view, const db_client&) && = delete;
    router& bind_db(std::string_view, const db_client&&) = delete;
#endif
    // alias names this client's default configuration in this router.
    router& bind_http_client(std::string_view alias, const http_client& client) &;
    router& bind_http_client(std::string_view, const http_client&) && = delete;
    router& bind_http_client(std::string_view, const http_client&&) = delete;
    // One caller-owned instance per type; the router never destroys it. The
    // lending counterpart of use_worker_state(), whose instance it owns.
    template <typename state_type>
    router& bind_worker_state(state_type& state) & {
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

    router& add_controllers(std::span<const detail::controller_registrar> registrars);
    router& add_buffered(std::string_view method, std::string_view path, router_handler handler, std::span<const detail::controller_middleware_descriptor> modifiers);
    router& add_stream(std::string_view method, std::string_view path, router_stream_handler handler, std::span<const detail::controller_middleware_descriptor> modifiers);
    router& add_websocket(std::string_view path, router_stream_handler handler, websocket_route_config config, std::span<const detail::controller_middleware_descriptor> modifiers);
    router& add_tunnel(std::string_view protocol, std::string_view target, router_stream_handler handler, http_tunnel_route_config config, std::span<const detail::controller_middleware_descriptor> modifiers);
    void edit_configuration(function_ref<void(detail::app_configuration&)> edit);

    std::shared_ptr<detail::router_state> state_;
};

}  // namespace ruvia
