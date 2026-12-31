#pragma once

#include <concepts>
#include <functional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include "ruvia/http_error.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/middleware.h"
#include "ruvia/rate_limiting.h"
#include "ruvia/static_root.h"
#include "ruvia/worker_capability.h"
#include "ruvia/worker_services.h"

namespace ruvia {

class router;

namespace detail {

class app_configuration;

template <typename host_type>
concept capability_host = requires(host_type& host, const worker_capability_catalog& expected, worker_capability_catalog replacement) {
    { host.capabilities() } -> std::same_as<worker_capability_catalog>;
    { host.try_set_capabilities(expected, std::move(replacement)) } -> std::same_as<bool>;
};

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
    // Host installers run once. A catalog-only change runs outside the host
    // guard and must be replayable if another writer wins publication.
    template <typename installer_type>
        requires(std::invocable<installer_type&&, host_type&> ||
            (detail::capability_host<host_type> && std::invocable<const std::remove_reference_t<installer_type>&, worker_capability_catalog&>))
    host_type& install(installer_type&& installer) & RUVIA_LIFETIMEBOUND {
        auto& self = static_cast<host_type&>(*this);
        if constexpr (std::invocable<installer_type&&, host_type&>) {
            std::invoke(std::forward<installer_type>(installer), self);
        } else {
            for (;;) {
                const auto snapshot = self.capabilities();
                auto next = snapshot;
                std::invoke(std::as_const(installer), next);
                if (self.try_set_capabilities(snapshot, std::move(next))) {
                    break;
                }
            }
        }
        return self;
    }

    // Registers per-worker middleware instances in order before the matched
    // route's controller and route middleware. Arguments are retained at
    // registration; route model validators must be declared on their route.
    template <middleware middleware_type, typename... args_types>
    host_type& use(args_types&&... args) & RUVIA_LIFETIMEBOUND {
        require_editable();
        return add_middleware(detail::make_owned_middleware_descriptor<middleware_type>({}, std::forward<args_types>(args)...));
    }

    // Registers a constructed middleware value instance directly (copyable
    // stateful middleware such as `rate_limit({.rps_ = 5})`).
    template <int = 0, typename modifier_type>
        requires(middleware<std::remove_cvref_t<modifier_type>> && std::copy_constructible<std::remove_cvref_t<modifier_type>>)
    host_type& use(modifier_type&& modifier) & RUVIA_LIFETIMEBOUND {
        require_editable();
        return add_middleware(detail::make_owned_value_middleware_descriptor({}, std::forward<modifier_type>(modifier)));
    }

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

    template <int = 0, typename modifier_type>
        requires(detail::scoped_middleware<std::remove_cvref_t<modifier_type>> && std::copy_constructible<std::remove_cvref_t<modifier_type>>)
    host_type& use_at(const middleware_scope_options& options, modifier_type&& modifier) & RUVIA_LIFETIMEBOUND {
        require_editable();
        return add_middleware(detail::make_owned_value_middleware_descriptor(std::string(detail::normalize_fallback_prefix(options.prefix_.view())), std::forward<modifier_type>(modifier)));
    }

    // The host retains one factory per type. Each worker invokes it once per
    // startup, possibly concurrently. Only the resulting state is worker-local.
    template <typename state_type, typename factory_type>
    host_type& use_worker_state(factory_type&& factory) & RUVIA_LIFETIMEBOUND {
        require_editable();
        return add_worker_state(detail::worker_state_definition::make<state_type>(std::forward<factory_type>(factory)));
    }

    template <typename state_type>
    host_type& use_worker_state() & RUVIA_LIFETIMEBOUND {
        require_editable();
        return add_worker_state(detail::worker_state_definition::make<state_type>());
    }

    host_type& clear_middlewares() & RUVIA_LIFETIMEBOUND;
    host_type& clear_worker_states() & RUVIA_LIFETIMEBOUND;

    // The host-wide fallbacks; registering one a second time throws
    // std::invalid_argument instead of silently replacing the first.
    host_type& on_error(http_error_handler handler) & RUVIA_LIFETIMEBOUND;
    host_type& on_not_found(http_not_found_handler handler) & RUVIA_LIFETIMEBOUND;
    host_type& clear_error_handler() & RUVIA_LIFETIMEBOUND;
    host_type& clear_not_found_handler() & RUVIA_LIFETIMEBOUND;
    host_type& clear_error_handlers() & RUVIA_LIFETIMEBOUND;
    host_type& clear_not_found_handlers() & RUVIA_LIFETIMEBOUND;
    // Path-prefix-scoped fallbacks, the Hono sub-app scoping analog: the
    // deepest matching registered prefix wins, matching on whole path
    // segments ("/api" scopes "/api" and "/api/x", never "/apix") compared
    // percent-decoded; the prefix-less on_error/on_not_found remain the host-wide
    // fallback. A trailing slash is ignored; registering an equivalent prefix
    // twice ("/api", "/api/", "/%61pi") throws std::invalid_argument instead
    // of silently choosing by call order, and so does the prefix "/", which
    // would shadow the prefix-less form.
    host_type& on_error_at(scoped_error_handler_options options) & RUVIA_LIFETIMEBOUND;
    host_type& on_not_found_at(scoped_not_found_handler_options options) & RUVIA_LIFETIMEBOUND;

    // A mounted publisher is shared; the caller drives its refresh. A config
    // is validated and copied now but scanned at run() or first dispatch().
    // Only application schedules periodic refresh for its own configuration.
    // A router always runs on a worker: prepare its publisher off the worker
    // or await static_root_publisher::open_async() before mounting it.
    host_type& set_static_root(static_root_publisher publisher) & RUVIA_LIFETIMEBOUND;
    host_type& set_static_root(static_root_publisher_config config) & RUVIA_LIFETIMEBOUND
        requires(!std::same_as<host_type, router>);
    host_type& clear_static_root() & RUVIA_LIFETIMEBOUND;

    // The rate limit every request of the host passes, matched or not, keyed
    // on the client address; replaces an earlier rule. A route may add its own
    // with ruvia::rate_limit<max, window_ms>; both then apply, so the stricter
    // is what a caller actually meets -- the same "narrower scope may only
    // tighten" rule server_config::max_buffered_body_bytes_ follows.
    //
    // Worker-local: each worker counts independently, so an application with
    // N workers admits up to N times this rule. Size it accordingly.
    host_type& set_rate_limit(rate_limit_config config) & RUVIA_LIFETIMEBOUND;
    host_type& clear_rate_limit() & RUVIA_LIFETIMEBOUND;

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
