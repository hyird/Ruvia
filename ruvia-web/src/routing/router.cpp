#include "ruvia/router.h"

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "capability/worker_capabilities.h"
#include "context/context_access.h"
#include "context/http_request_admission.h"
#include "file/static_root_index.h"
#include "file/static_root_publisher.h"
#include "routing/rate_limit.h"
#include "routing/route_table.h"
#include "ruvia/context.h"
#include "ruvia/function_ref.h"
#include "ruvia/http_error.h"
#include "ruvia/http_message.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_body_failure.h"
#include "ruvia/http_response.h"
#include "ruvia/http_status.h"
#include "ruvia/http_tunnel.h"
#include "ruvia/rate_limiting.h"
#include "ruvia/request_stream.h"
#include "ruvia/static_root.h"
#include "ruvia/streaming.h"
#include "ruvia/task.h"
#include "ruvia/websocket.h"
#include "ruvia/websocket_handshake_common.h"
#include "ruvia/worker_ref.h"

namespace ruvia::detail {
namespace {

struct scoped_response_output final {
    context_response_output& slot_;
    context_response_output previous_;

    explicit scoped_response_output(context_response_output& slot, context_response_output replacement = {}) noexcept :
        slot_(slot),
        previous_(std::exchange(slot, replacement)) {}

    scoped_response_output(const scoped_response_output&) = delete;
    scoped_response_output& operator=(const scoped_response_output&) = delete;

    ~scoped_response_output() {
        slot_ = previous_;
    }
};

// A router's resolution of the request it dispatches. HTTP/2 and HTTP/3 name
// a CONNECT target in :authority and an extended CONNECT protocol in
// :protocol (RFC 8441, RFC 9220); HTTP/1 routes by its request line.
[[nodiscard]] route_resolution resolve_dispatched_request(const route_table& table, const http_request& request) noexcept {
    const auto version = request.protocol_version();
    if (version != http_protocol_version::http2 && version != http_protocol_version::http3) {
        return table.resolve(request);
    }
    const auto protocol = request.protocol();
    return table.resolve(route_request_view{
        .known_method_ = request.known_method(),
        .method_ = request.method(),
        .path_ = request.path(),
        .connect_target_ = request.authority(),
        .extended_protocol_ = http_canonical_extended_connect_protocol(protocol),
    });
}

}  // namespace

class router_state final {
public:
    explicit router_state(worker_ref worker) :
        worker_(std::move(worker)) {
        if (!worker_.valid()) {
            throw std::invalid_argument("router requires a valid worker");
        }
    }

    router_state(const router_state&) = delete;
    router_state& operator=(const router_state&) = delete;

    void require_current() const {
        if (!worker_.is_current()) {
            throw std::logic_error("router operation must run on its owner worker");
        }
    }

    void require_editable() const {
        require_current();
        if (phase_ != phase::editable) {
            throw std::logic_error("router configuration is sealed or being modified");
        }
    }

    void freeze() {
        require_editable();
        phase_ = phase::freezing;
        try {
            auto plan = compile_route_plan(routes_, configuration_, /*multi_worker=*/false);
            controller_store controllers(*plan, /*multi_worker=*/false);
            const auto route_limits = plan->has_route_rate_limit() ? route_rate_limit_presence::present : route_rate_limit_presence::absent;
            const auto& rate_limit = configuration_.rate_limit();
            auto limiter = rate_limit || route_limits == route_rate_limit_presence::present ? std::make_unique<rate_limiter>(rate_limit ? std::optional<rate_limit_rule>(rate_limit->rule_) : std::nullopt, route_limits, rate_limit ? rate_limit->capacity_per_worker_ : default_rate_limit_capacity_per_worker) : std::unique_ptr<rate_limiter>{};
            std::unique_ptr<document_root_generation> initial_document_root;
            std::uint64_t initial_document_root_generation = 0;
            if (document_root_) {
                initial_document_root_generation = document_root_->generation();
                initial_document_root = std::make_unique<document_root_generation>(document_root_->snapshot());
            }
            if (!configuration_.worker_states().empty()) {
                worker_states_.emplace(configuration_.worker_states());
            }
            auto table = std::make_unique<route_table>(*plan, controllers);
            controllers_ = std::move(controllers);
            plan_ = std::move(plan);
            table_ = std::move(table);
            limiter_ = std::move(limiter);
            current_document_root_ = std::move(initial_document_root);
            adopted_document_root_generation_ = initial_document_root_generation;
            phase_ = phase::frozen;
        } catch (...) {
            worker_states_.reset();
            phase_ = phase::editable;
            throw;
        }
    }

    static task<void> dispatch(std::shared_ptr<router_state> self, request_stream& stream) {
        self->require_current();
        if (self->phase_ != phase::frozen || stream.worker().id() != self->worker_.id()) {
            throw std::logic_error("dispatch requires a frozen router on the request's worker");
        }
        auto& context_value = stream.context_;
        auto& base_context = context_access::middleware(context_value);
        if (stream.routed_) {
            throw std::logic_error("request routing has already begun");
        }
        stream.require_unselected_response();
        stream.routed_ = true;
        const auto& table = *self->table_;
        const auto& request = stream.request().raw();
        const auto resolution = resolve_dispatched_request(table, request);
        const auto* resolved = resolution.resolved();
        context_access::route_binding binding(base_context, resolved ? resolved->context_match() : context_route_match{});
        auto& services = context_access::services(base_context);
        const auto* const clients = self->clients_.empty() ? nullptr : &self->clients_;
        const auto* const states = self->worker_states_ ? &*self->worker_states_ : nullptr;
        services.dispatch_router(self, {&table, self->limiter_.get(), clients, states});
        if (resolved != nullptr) {
            services.set_route_pattern(resolved->route().path());
        }
        // Only this router's own rule: the host's application-wide rule never
        // covers a request stream.
        if (const auto rejection = decide_request_rate_limit(self->limiter_.get(), context_value.transport().connection().client().address(), services.pinned_arrival())) {
            services.disable_response_coding();
            // Retire the by-value call arguments before the symmetric transfer.
            auto pending_response = respond_http_request_rejection(table, request, http_request_rejection::rate_limited(*rejection), services);
            context_access::set_response(base_context, co_await std::move(pending_response));
            co_return;
        }
        if (resolved == nullptr) {
            http_response response;
            const auto static_mode = services.precompressed_static_files() ? static_file_selection_mode::precompressed : static_file_selection_mode::identity_only;
            {
                const scoped_response_output buffered_output(services.response_output());
                auto pending_response = table.dispatch_buffered_response(request, resolution, self->bind_document_root(), services, static_mode, response);
                co_await std::move(pending_response);
            }
            stream.response().set(std::move(response));
            co_return;
        }

        const auto& route = resolved->route();
        if (route.endpoint().websocket() != nullptr || route.endpoint().tunnel() != nullptr) {
            co_await dispatch_upgrade(table, stream, *resolved, services);
            co_return;
        }
        services.bind_route_body_limit(route.max_request_body_bytes());
        const auto* buffered = route.endpoint().buffered();
        const auto limit = route.max_request_body_bytes() != 0
            ? std::optional<std::size_t>(route.max_request_body_bytes())
            : std::nullopt;
        // The transport already validated and published the declared length
        // in body_state(). Reject oversized bodies before sending 100 Continue,
        // matching application admission so unmatched middleware runs and
        // response coding stays disabled.
        if (limit) {
            const auto declared = services.io().body_state().content_length_;
            const bool declared_too_large = declared.has_value() && *declared > static_cast<std::uint64_t>(*limit);
            const bool buffered_too_large = services.io().wire_request_body() == nullptr && !stream.tunnel_requested() && request.body_bytes().size() > *limit;
            if (declared_too_large || buffered_too_large) {
                services.disable_response_coding();
                auto pending_response = respond_http_request_rejection(table, request, http_request_rejection::error(make_http_protocol_error(http_request_body_failure::too_large)), services);
                context_access::set_response(base_context, co_await std::move(pending_response));
                co_return;
            }
        }
        if (request.known_method() == http_known_method::options) {
            services.cors().select_options_handler(true);
        }
        std::exception_ptr failure;
        try {
            if (buffered != nullptr) {
                http_response response;
                {
                    const scoped_response_output buffered_output(services.response_output());
                    response = co_await table.dispatch_bound_buffered(*resolved, context_access::buffered(base_context));
                }
                context_access::set_response(base_context, std::move(response));
            } else {
                auto response = co_await table.dispatch_bound_stream(*resolved, context_value, resolved->stream_handler());
                if (response) {
                    context_access::set_response(base_context, std::move(*response));
                }
            }
            co_return;
        } catch (...) {
            failure = std::current_exception();
        }
        if (stream.response_.committed() || context_access::output_committed(base_context)) {
            std::rethrow_exception(failure);
        }
        auto response = co_await table.respond_exception(request, failure, services);
        context_access::set_response(base_context, std::move(response));
    }

    worker_ref worker_;
    app_configuration configuration_;
    route_collection routes_;
    borrowed_clients clients_;
    std::shared_ptr<standalone_document_root_publisher_state> document_root_;

private:
    void sync_document_root() {
        if (!document_root_) {
            return;
        }
        if (!retired_document_roots_.empty()) {
            std::erase_if(retired_document_roots_, [](const std::unique_ptr<document_root_generation>& generation) {
                return !generation->leased();
            });
        }
        const auto latest = document_root_->generation();
        if (current_document_root_ != nullptr && latest == adopted_document_root_generation_) {
            return;
        }
        auto next = std::make_unique<document_root_generation>(document_root_->snapshot());
        if (current_document_root_ != nullptr && current_document_root_->leased()) {
            retired_document_roots_.push_back(std::move(current_document_root_));
        }
        current_document_root_ = std::move(next);
        adopted_document_root_generation_ = latest;
    }

    [[nodiscard]] document_root_binding bind_document_root() {
        sync_document_root();
        return current_document_root_ == nullptr ? document_root_binding::none() : document_root_binding::configured(*current_document_root_);
    }

    friend class ::ruvia::router;
    enum class phase : std::uint8_t { editable,
        registering,
        freezing,
        frozen };

    // The route's middleware runs before its terminal accepts the upgrade
    // through the request stream, binds the session to the context and runs
    // the handler on it; the transport finishes the session afterwards.
    static task<void> run_upgrade_terminal(request_stream& stream, const resolved_route& resolved, stream_context& context_value) {
        auto& base_context = context_access::middleware(context_value);
        const auto& endpoint = resolved.route().endpoint();
        if (const auto* websocket_endpoint = endpoint.websocket()) {
            std::optional<websocket_accept_result> accepted;
            {
                auto lease = stream.claim_websocket_accept();
                accepted.emplace(co_await (*stream.accept_websocket_)(*websocket_endpoint));
            }
            auto* session = accepted->session();
            // A rejected handshake already selected its error response, whose
            // status the access log records when the server sends it.
            if (session == nullptr) {
                co_return;
            }
            context_upgrade_binding session_binding(base_context, *session);
            co_await resolved.stream_handler()(context_value);
            co_return;
        }
        const auto status = stream.request().known_method() == http_known_method::connect ? http_status::ok : http_status::switching_protocols;
        auto accepted_tunnel = co_await stream.accept_tunnel_impl(status, endpoint.tunnel()->config());
        context_upgrade_binding tunnel_binding(base_context, accepted_tunnel.tunnel());
        co_await resolved.stream_handler()(context_value);
    }

    static task<void> dispatch_upgrade(const route_table& table, request_stream& stream, const resolved_route& resolved, const context_services& services) {
        auto& context_value = stream.context_;
        auto& base_context = context_access::middleware(context_value);
        const auto& request = stream.request().raw();
        const bool websocket_route = resolved.route().endpoint().websocket() != nullptr;
        // The route exists only for the upgrade its endpoint names: a plain
        // GET, or an upgrade request carrying content, cannot reach it.
        if (websocket_route ? stream.accept_websocket_ == nullptr : !stream.tunnel_requested()) {
            services.disable_response_coding();
            if (websocket_route) {
                const auto protocol_error = make_http_protocol_error(websocket_handshake_error::invalid_request);
                auto response = co_await table.respond_error(
                    request,
                    http_error_view{.status_ = protocol_error.status(), .code_ = protocol_error.code(), .message_ = std::string_view(protocol_error.what())},
                    services);
                apply_websocket_handshake_error_headers(websocket_handshake_error::invalid_request, response);
                context_access::set_response(base_context, std::move(response));
                co_return;
            }
            auto response = co_await table.respond_error(
                request,
                http_error_view{.status_ = http_status::bad_request, .message_ = "tunnel route requires a CONNECT or upgrade request without content"},
                services);
            context_access::set_response(base_context, std::move(response));
            co_return;
        }
        auto terminal = [&stream, &resolved](stream_context& terminal_context) {
            return run_upgrade_terminal(stream, resolved, terminal_context);
        };
        std::exception_ptr failure;
        try {
            auto response = co_await table.dispatch_bound_stream(resolved, context_value, route_stream_handler(terminal));
            if (response) {
                context_access::set_response(base_context, std::move(*response));
            }
            co_return;
        } catch (...) {
            failure = std::current_exception();
        }
        // A failure after the upgrade head ends the established session; the
        // transport reports it.
        if (stream.response_.committed() || context_access::output_committed(base_context)) {
            std::rethrow_exception(failure);
        }
        auto response = co_await table.respond_exception(request, failure, services);
        context_access::set_response(base_context, std::move(response));
    }

    phase phase_{phase::editable};
    compiled_route_plan_ptr_type plan_;
    controller_store controllers_;
    std::unique_ptr<route_table> table_;
    std::unique_ptr<rate_limiter> limiter_;
    std::uint64_t adopted_document_root_generation_{0};
    std::unique_ptr<document_root_generation> current_document_root_;
    std::vector<std::unique_ptr<document_root_generation>> retired_document_roots_;
    // The last owner releases worker states first, on the router's worker.
    std::optional<worker_state_registry> worker_states_;
};

}  // namespace ruvia::detail

namespace ruvia {

::ruvia::router::router(worker_ref worker) :
    state_(std::make_shared<detail::router_state>(std::move(worker))) {}
::ruvia::router::~router() = default;

detail::router_state& router::editable_state() {
    state_->require_editable();
    return *state_;
}

detail::route_registration_sink router::registration_sink() noexcept {
    return detail::route_registration_sink(
        state_->routes_,
        detail::route_registration_hooks{
            .context_ = state_.get(),
            .require_editable_ =
                [](void* raw) {
        static_cast<detail::router_state*>(raw)->require_editable();
    },
            .begin_register_ =
                [](void* raw) {
        auto& state = *static_cast<detail::router_state*>(raw);
        state.require_editable();
        state.phase_ = detail::router_state::phase::registering;
    },
            .end_register_ =
                [](void* raw) noexcept {
        static_cast<detail::router_state*>(raw)->phase_ = detail::router_state::phase::editable;
    },
        });
}

::ruvia::router& ::ruvia::router::apply_routes(route_configurator configure) & {
    auto& state = editable_state();
    if (!configure) {
        throw std::invalid_argument("route configurator must not be empty");
    }
    detail::route_collection staged;
    {
        [[maybe_unused]] auto guard = registration_sink().make_guard();
        auto builder = detail::routes_access::make(staged);
        configure(builder);
    }
    state.routes_.merge_from(std::move(staged));
    return *this;
}

::ruvia::router& ::ruvia::router::bind_erased_client_extension(const void* kind_key, const worker_ref& client_worker, std::string_view alias, const void* client) & {
    auto& state = editable_state();
    state.clients_.bind_extension(kind_key, state.worker_, client_worker, alias, client);
    return *this;
}

::ruvia::router& ::ruvia::router::set_static_root(static_root_publisher publisher) & {
    auto& state = editable_state();
    auto publisher_state = detail::document_root_publisher_access::state(publisher);
    if (!publisher_state) {
        throw std::invalid_argument("static root publisher must be valid");
    }
    state.document_root_ = std::move(publisher_state);
    return *this;
}

::ruvia::router& ::ruvia::router::clear_static_root() & {
    editable_state().document_root_.reset();
    return *this;
}

void ::ruvia::router::edit_configuration(function_ref<void(detail::app_configuration&)> edit) {
    edit(editable_state().configuration_);
}

void ::ruvia::router::freeze() & {
    state_->freeze();
}

task<void> ruvia::router::dispatch(request_stream& stream) & {
    return stream.operation_scope_.attach(detail::router_state::dispatch(state_, stream));
}

}  // namespace ruvia
