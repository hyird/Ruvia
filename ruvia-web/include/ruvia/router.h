#pragma once

#include <concepts>
#include <cstddef>
#include <memory>
#include <span>
#include <string>
#include <string_view>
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
#include "ruvia/route_handler.h"
#include "ruvia/routes.h"
#include "ruvia/static_root.h"
#include "ruvia/task.h"
#include "ruvia/websocket.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_services.h"

namespace ruvia {

class request_stream;
class http_client;
class static_root_publisher;

namespace detail {
class router_state;
}  // namespace detail

// An explicitly owned, worker-local route engine, independent of application.
// Configure and freeze on its owner worker, then await dispatch(stream) from a
// request_stream callback on that same worker. Handlers, controllers, and
// middleware instances belong to this router; concurrent requests interleave
// only on its worker. Use one router per worker, not shared mutable handlers
// across workers. Captured references must outlive all dispatches.
// The worker is retained. Configuration, freezing and destruction of the last
// owner run on that worker. A dispatch task retains the frozen state, so the
// facade need not outlive that task; the request still must.
class router final
    : public dispatch_configuration<router>,
      public detail::route_registration_api<router, detail::route_model_arguments<false>> {
public:
    explicit router(worker_ref worker);
    ~router();
    router(const router&) = delete;
    router& operator=(const router&) = delete;
    router(router&&) = delete;
    router& operator=(router&&) = delete;

    // Assembles domain route declarations (`void(ruvia::routes&)`) onto this
    // standalone worker-local router before freeze().
    template <detail::route_configurator_callable fn_type>
    router& routes(fn_type&& configure) & RUVIA_LIFETIMEBOUND {
        auto&& ref = configure;
        return apply_routes(detail::bind_route_configurator(ref));
    }

    // Lend caller-owned clients and per-worker state to the requests this
    // router dispatches.
    template <typename client_type>
    router& bind_client_extension(const worker_ref& client_worker, borrowed_text alias, const client_type& client RUVIA_LIFETIMEBOUND) & RUVIA_LIFETIMEBOUND {
        return bind_erased_client_extension(type_key<client_type>(), client_worker, alias.view(), std::addressof(client));
    }
    template <typename client_type>
    router& bind_client_extension(const worker_ref&, borrowed_text, const client_type&&) = delete;

    template <typename state_type>
    router& bind_worker_state(state_type& state RUVIA_LIFETIMEBOUND) & RUVIA_LIFETIMEBOUND {
        return add_worker_state(detail::worker_state_definition::borrow(state));
    }

    router& set_static_root(static_root_publisher publisher) & RUVIA_LIFETIMEBOUND;
    router& set_static_root(static_root_publisher_config config) & RUVIA_LIFETIMEBOUND;
    router& clear_static_root() & RUVIA_LIFETIMEBOUND;

    // Compiles the shared route/method/parameter/middleware engine and creates
    // this worker's controller and middleware instances once. Failure leaves
    // configuration editable; success seals every registration. Repeated freeze
    // is a logic error.
    void freeze() &;

    [[nodiscard]] task<void> dispatch(request_stream& stream) &;

private:
    friend class dispatch_configuration<router>;
    template <typename, typename>
    friend class detail::route_registration_api;

    using descriptor_view = std::span<const detail::controller_middleware_descriptor>;

    [[nodiscard]] detail::route_registration_sink registration_sink() noexcept;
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
    router& bind_erased_client_extension(const void* kind_key, const worker_ref& client_worker, std::string_view alias, const void* client) &;
    router& apply_routes(route_configurator configure) &;
    void edit_configuration(function_ref<void(detail::app_configuration&)> edit);

    std::shared_ptr<detail::router_state> state_;
};

}  // namespace ruvia
