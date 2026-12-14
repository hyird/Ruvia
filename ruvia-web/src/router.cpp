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

#include "context_access.h"
#include "document_root_publisher.h"
#include "inbound_buffer_ops.h"
#include "rate_limit.h"
#include "route_table.h"
#include "ruvia/byte_view.h"
#include "ruvia/context.h"
#include "ruvia/controller.h"
#include "ruvia/function_ref.h"
#include "ruvia/http_error.h"
#include "ruvia/http_message.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_body_failure.h"
#include "ruvia/http_response.h"
#include "ruvia/http_status.h"
#include "ruvia/http_tunnel.h"
#include "ruvia/inbound_buffer.h"
#include "ruvia/operation_interrupt.h"
#include "ruvia/operation_options.h"
#include "ruvia/rate_limiting.h"
#include "ruvia/request_stream.h"
#include "ruvia/static_root.h"
#include "ruvia/streaming.h"
#include "ruvia/task.h"
#include "ruvia/websocket.h"
#include "ruvia/worker_ref.h"
#include "static_root_index.h"
#include "transport_stream_end.h"
#include "worker_capabilities.h"

namespace ruvia::detail {
namespace {

// The transport still owns framing, timeouts and the stream limit. This view
// can only tighten its wire-byte budget and buffers lazily, never from a peer's
// advertised length. Storage counts against the same inbound budget.
class routed_body final {
public:
    routed_body(body_reader* source, void* upstream_read_all_target, context_request_services::wire_read_all_fn_type upstream_read_all_fn, std::optional<std::size_t> limit) :
        source_(source),
        upstream_read_all_target_(upstream_read_all_target),
        upstream_read_all_fn_(upstream_read_all_fn),
        limit_(limit) {}

    [[nodiscard]] static task<std::string_view> read_all_body(void* target, std::string& body, inbound_buffer_reservation& reservation, std::size_t max_bytes, operation_options operation) {
        return static_cast<routed_body*>(target)->read_all(body, reservation, max_bytes, std::move(operation));
    }

    task<std::optional<std::span<const std::byte>>> read(operation_options operation = {}) {
        if (failure_) {
            std::rethrow_exception(failure_);
        }
        // An Upgrade/CONNECT request has no HTTP content; subsequent bytes
        // belong exclusively to the transport's tunnel acceptance operation.
        if (source_ == nullptr) {
            co_return std::nullopt;
        }
        const operation_steps steps(operation);
        try {
            auto chunk = co_await source_->read(std::move(operation));
            if (chunk && limit_) {
                if (chunk->size() > *limit_ - consumed_) {
                    throw make_http_protocol_error(http_request_body_failure::too_large);
                }
                consumed_ += chunk->size();
            }
            co_return chunk;
        } catch (const std::system_error& error) {
            // An interrupted read leaves the underlying stream readable.
            if (!steps.interrupted(error)) {
                failure_ = std::current_exception();
            }
            throw;
        } catch (...) {
            failure_ = std::current_exception();
            throw;
        }
    }

    task<std::string_view> read_all(std::string& body, inbound_buffer_reservation& reservation, std::size_t max_bytes, operation_options operation = {}) {
        if (failure_) {
            std::rethrow_exception(failure_);
        }
        // An Upgrade/CONNECT request has no HTTP content; subsequent bytes
        // belong exclusively to the transport's tunnel acceptance operation.
        if (source_ == nullptr) {
            co_return std::string_view(body);
        }
        const operation_steps steps(operation);
        try {
            if (upstream_read_all_fn_ != nullptr && consumed_ == 0) {
                const auto effective_limit = limit_ ? (std::min)(max_bytes, *limit_) : max_bytes;
                const auto before = body.size();
                struct account_partial_read final {
                    const std::string& body_;
                    std::size_t before_;
                    std::size_t& consumed_;
                    bool committed_{false};
                    ~account_partial_read() {
                        if (!committed_ && body_.size() > before_) {
                            consumed_ += body_.size() - before_;
                        }
                    }
                } guard{body, before, consumed_};
                auto result = co_await upstream_read_all_fn_(upstream_read_all_target_, body, reservation, effective_limit, std::move(operation));
                guard.committed_ = true;
                consumed_ = body.size() > before ? body.size() - before : result.size();
                co_return result;
            }
            if (body.size() > max_bytes) {
                throw make_http_protocol_error(http_request_body_failure::too_large);
            }
            for (;;) {
                auto chunk = co_await read(next_step_or_timeout(steps, "request body read"));
                if (!chunk) {
                    break;
                }
                if (chunk->size() > max_bytes - body.size()) {
                    throw make_http_protocol_error(http_request_body_failure::too_large);
                }
                inbound_append(body, reservation, as_chars(*chunk));
            }
            co_return std::string_view(body);
        } catch (const std::system_error& error) {
            // An interrupted read leaves the underlying stream readable.
            if (!steps.interrupted(error)) {
                failure_ = std::current_exception();
            }
            throw;
        } catch (...) {
            failure_ = std::current_exception();
            throw;
        }
    }

private:
    body_reader* source_;
    void* upstream_read_all_target_{nullptr};
    context_request_services::wire_read_all_fn_type upstream_read_all_fn_{nullptr};
    std::optional<std::size_t> limit_;
    std::size_t consumed_{0};
    std::exception_ptr failure_;
};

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

    struct tunnel_upgrade final {
        std::string protocol_;
        http_tunnel_route_config config_;
    };

    struct registration final {
        std::string method_;
        std::string path_;
        std::variant<router_handler, router_stream_handler> handler_;
        // A WebSocket or tunnel route keeps the configuration its endpoint is
        // validated and built from at freeze.
        std::variant<std::monostate, websocket_route_config, tunnel_upgrade> upgrade_;
        std::vector<controller_middleware_descriptor> modifiers_;

        template <typename handler_type, typename upgrade_type = std::monostate>
        registration(std::string&& method, std::string&& path, handler_type&& handler, std::vector<controller_middleware_descriptor>&& modifiers, upgrade_type&& upgrade = {}) :
            method_(std::move(method)),
            path_(std::move(path)),
            handler_(std::forward<handler_type>(handler)),
            upgrade_(std::forward<upgrade_type>(upgrade)),
            modifiers_(std::move(modifiers)) {
            if (!is_valid_http_method_token(method_)) {
                throw std::invalid_argument("route method must be a valid HTTP token");
            }
            if (!std::visit([](const auto& value) {
                return static_cast<bool>(value);
            }, handler_)) {
                throw std::invalid_argument("route handler must not be empty");
            }
        }
    };

    [[nodiscard]] static route_endpoint make_endpoint(const registration& route, route_stream_handler::invoke_type invoke) {
        if (const auto* websocket = std::get_if<websocket_route_config>(&route.upgrade_)) {
            return route_endpoint::websocket(invoke, *websocket);
        }
        if (const auto* tunnel = std::get_if<tunnel_upgrade>(&route.upgrade_)) {
            return route_endpoint::tunnel(invoke, tunnel->protocol_, tunnel->config_);
        }
        return route_endpoint::response_stream(invoke);
    }

    void freeze() {
        require_editable();
        phase_ = phase::freezing;
        try {
            detail::router builder;
            controller_store controllers(controller_registrars_);
            if (!controller_registrars_.empty()) {
                builder.declare_controllers(controller_registrars_, controllers);
            }
            std::vector<void*> targets;
            targets.reserve(controller_registrars_.size() + registrations_.size());
            for (std::size_t slot = 0; slot < controller_registrars_.size(); ++slot) {
                targets.push_back(controllers.instance(slot));
            }
            for (auto& route : registrations_) {
                const auto method = classify_http_method(route.method_);
                const auto token = method == http_known_method::unknown ? std::string_view(route.method_) : std::string_view{};
                std::visit([&](auto& handler) {
                    using view_type = std::conditional_t<std::same_as<std::remove_cvref_t<decltype(handler)>, router_handler>, route_handler, route_stream_handler>;
                    const view_type view(handler);
                    auto endpoint = [&] {
                        if constexpr (std::same_as<std::remove_cvref_t<decltype(handler)>, router_handler>) {
                            return route_endpoint::buffered(view.raw_invoke());
                        } else {
                            return make_endpoint(route, view.raw_invoke());
                        }
                    }();
                    builder.register_owned_endpoint(targets.size(), method, token, route.path_, std::move(endpoint), {}, route.modifiers_);
                    targets.push_back(view.raw_target());
                }, route.handler_);
            }
            auto plan = builder.compile(configuration_);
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
            auto table = std::make_unique<route_table>(*plan, std::span<void* const>(targets));
            controllers_ = std::move(controllers);
            plan_ = std::move(plan);
            table_ = std::move(table);
            limiter_ = std::move(limiter);
            current_document_root_ = std::move(initial_document_root);
            adopted_document_root_generation_ = initial_document_root_generation;
            // Keep the staged options for retries until the plan owns them and
            // every fallible step has succeeded. Handler addresses stay bound.
            for (auto& route : registrations_) {
                route.upgrade_ = std::monostate{};
            }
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
        if (stream.routed_) {
            throw std::logic_error("request routing has already begun");
        }
        stream.require_unselected_response();
        stream.routed_ = true;
        const auto& table = *self->table_;
        const auto& request = stream.request();
        const auto resolution = resolve_dispatched_request(table, request);
        const auto* resolved = resolution.resolved();
        context_access::route_binding binding(context_value, resolved ? resolved->route().path() : std::string_view{}, resolved ? resolved->route().param_names() : std::span<const std::string_view>{}, resolved ? resolved->match().values() : std::span<const std::string_view>{}, resolved ? reinterpret_cast<std::uintptr_t>(&resolved->route()) : 0);
        auto& services = context_access::services(context_value);
        const auto* const clients = self->clients_.empty() ? nullptr : &self->clients_;
        const auto* const states = self->worker_states_ ? &*self->worker_states_ : nullptr;
        if (auto* const router_scope = services.router_scope()) {
            *router_scope = dispatched_router_scope{
                .owner_ = self,
                .routes_ = &table,
                .rate_limiter_ = self->limiter_.get(),
                .clients_ = clients,
                .states_ = states,
            };
        }
        services.clear_request_stream();
        services.bind_routes(table);
        if (self->limiter_) {
            services.bind_route_rate_limiter(*self->limiter_);
        }
        services.bind_router_capabilities(clients, states);
        // Only this router's own rule: the host's application-wide rule never
        // covers a request stream.
        if (const auto rejection = decide_request_rate_limit(self->limiter_.get(), context_value.connection().client().address(), services.pinned_arrival())) {
            // Retire the by-value call arguments before the symmetric transfer.
            auto pending_response = table.respond_error_outcome(request, rate_limit_rejection_error(), services);
            auto outcome = co_await std::move(pending_response);
            if (!outcome.handler_failed_) {
                apply_rate_limit_headers(outcome.response_, *rejection);
            }
            context_access::set_response(context_value, std::move(outcome.response_));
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
            stream.respond(std::move(response));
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
        const auto saved_body = services.save_request_body();
        auto* const body_source = stream.tunnel_requested() ? nullptr : saved_body.wire_body_reader_;
        auto* const read_all_target = stream.tunnel_requested() ? nullptr : saved_body.wire_read_all_target_;
        const auto read_all_fn = stream.tunnel_requested() ? nullptr : saved_body.wire_read_all_fn_;
        std::exception_ptr failure;
        try {
            // The transport already validated and published the declared length
            // in body_state(). Reject oversized bodies before sending 100 Continue.
            if (limit) {
                if (const auto declared = services.body_state().content_length_; declared.has_value() && *declared > static_cast<std::uint64_t>(*limit)) {
                    throw make_http_protocol_error(http_request_body_failure::too_large);
                }
            }
            if (limit && body_source == nullptr && !stream.tunnel_requested() && request.body_bytes().size() > *limit) {
                throw make_http_protocol_error(http_request_body_failure::too_large);
            }
            routed_body body(body_source, read_all_target, read_all_fn, limit);
            auto reader = make_body_reader_facade(services.worker(), body);
            // Retire the borrowed body and output bindings before their owners,
            // even when dispatch throws or this coroutine frame is destroyed.
            struct restore_body_binding final {
                context_services& current_;
                context_request_body_binding previous_;
                ~restore_body_binding() {
                    current_.restore_request_body(previous_);
                }
            } restore_body{services, saved_body};
            if (body_source != nullptr || stream.tunnel_requested()) {
                services.bind_request_body(reader, &body, &routed_body::read_all_body);
            }
            if (buffered != nullptr) {
                http_response response;
                {
                    const scoped_response_output buffered_output(services.response_output());
                    response = co_await table.dispatch_bound_buffered(*resolved, context_value);
                }
                context_access::set_response(context_value, std::move(response));
            } else {
                auto response = co_await table.dispatch_bound_stream(*resolved, context_value, resolved->stream_handler());
                if (response) {
                    context_access::set_response(context_value, std::move(*response));
                }
            }
            co_return;
        } catch (...) {
            failure = std::current_exception();
        }
        if (stream.response_.committed() || context_access::output_committed(context_value)) {
            std::rethrow_exception(failure);
        }
        auto response = co_await table.respond_exception(request, failure, services);
        context_access::set_response(context_value, std::move(response));
    }

    worker_ref worker_;
    app_configuration configuration_;
    std::vector<controller_registrar> controller_registrars_{};
    std::vector<registration> registrations_{};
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
    static task<void> run_upgrade_terminal(request_stream& stream, const resolved_route& resolved, context& context_value) {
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
            context_websocket_binding session_binding(context_value, *session);
            co_await resolved.stream_handler()(context_value);
            co_return;
        }
        const auto status = stream.request().known_method() == http_known_method::connect ? http_status::ok : http_status::switching_protocols;
        auto& tunnel = *(co_await stream.accept_tunnel_impl(status, endpoint.tunnel()->config()));
        context_tunnel_binding tunnel_binding(context_value, tunnel);
        co_await resolved.stream_handler()(context_value);
    }

    static task<void> dispatch_upgrade(const route_table& table, request_stream& stream, const resolved_route& resolved, const context_services& services) {
        auto& context_value = stream.context_;
        const auto& request = stream.request();
        const bool websocket_route = resolved.route().endpoint().websocket() != nullptr;
        // The route exists only for the upgrade its endpoint names: a plain
        // GET, or an upgrade request carrying content, cannot reach it.
        if (websocket_route ? stream.accept_websocket_ == nullptr : !stream.tunnel_requested()) {
            auto response = co_await table.respond_error(
                request,
                websocket_route
                    ? http_error_view{.status_ = http_status::bad_request, .code_ = "invalid_websocket_handshake", .message_ = "invalid WebSocket handshake"}
                    : http_error_view{.status_ = http_status::bad_request, .message_ = "tunnel route requires a CONNECT or upgrade request without content"},
                services);
            context_access::set_response(context_value, std::move(response));
            co_return;
        }
        auto terminal = [&stream, &resolved](context& terminal_context) {
            return run_upgrade_terminal(stream, resolved, terminal_context);
        };
        std::exception_ptr failure;
        try {
            auto response = co_await table.dispatch_bound_stream(resolved, context_value, route_stream_handler(terminal));
            if (response) {
                context_access::set_response(context_value, std::move(*response));
            }
            co_return;
        } catch (...) {
            failure = std::current_exception();
        }
        // A failure after the upgrade head ends the established session; the
        // transport reports it.
        if (stream.response_.committed() || context_access::output_committed(context_value)) {
            std::rethrow_exception(failure);
        }
        auto response = co_await table.respond_exception(request, failure, services);
        context_access::set_response(context_value, std::move(response));
    }

    phase phase_{phase::editable};
    controller_store controllers_;
    compiled_route_plan_ptr_type plan_;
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

router::registration_guard::registration_guard(router& owner) :
    state_(owner.editable_state()) {
    state_.phase_ = detail::router_state::phase::registering;
}

router::registration_guard::~registration_guard() {
    state_.phase_ = detail::router_state::phase::editable;
}

::ruvia::router& ::ruvia::router::add_controllers(std::span<const detail::controller_registrar> registrars) {
    auto& controllers = editable_state().controller_registrars_;
    controllers.insert(controllers.end(), registrars.begin(), registrars.end());
    return *this;
}

::ruvia::router& ::ruvia::router::add_http(std::string&& method, std::string&& path, router_handler&& handler, descriptor_list&& modifiers) {
    state_->registrations_.emplace_back(std::move(method), std::move(path), std::move(handler), std::move(modifiers));
    return *this;
}

::ruvia::router& ::ruvia::router::add_http(std::string&& method, std::string&& path, router_stream_handler&& handler, descriptor_list&& modifiers) {
    state_->registrations_.emplace_back(std::move(method), std::move(path), std::move(handler), std::move(modifiers));
    return *this;
}

::ruvia::router& ::ruvia::router::add_websocket(std::string&& path, router_stream_handler&& handler, websocket_route_config&& config, descriptor_list&& modifiers) {
    state_->registrations_.emplace_back("GET", std::move(path), std::move(handler), std::move(modifiers), std::move(config));
    return *this;
}

::ruvia::router& ::ruvia::router::add_tunnel(std::string&& protocol, std::string&& target, router_stream_handler&& handler, http_tunnel_route_config config, descriptor_list&& modifiers) {
    state_->registrations_.emplace_back("CONNECT", std::move(target), std::move(handler), std::move(modifiers), detail::router_state::tunnel_upgrade{std::move(protocol), config});
    return *this;
}

::ruvia::router& ::ruvia::router::bind_erased_client_extension(const void* kind_key, const worker_ref& client_worker, std::string_view alias, const void* client) & {
    auto& state = editable_state();
    state.clients_.bind_extension(kind_key, state.worker_, client_worker, alias, client);
    return *this;
}

::ruvia::router& ::ruvia::router::bind_http_client(std::string_view alias, const http_client& clients) & {
    auto& state = editable_state();
    state.clients_.bind_http_client(state.worker_, alias, clients);
    return *this;
}

::ruvia::router& ::ruvia::router::set_document_root(document_root_publisher publisher) & {
    auto& state = editable_state();
    auto publisher_state = detail::document_root_publisher_access::state(publisher);
    if (!publisher_state) {
        throw std::invalid_argument("document root publisher must be valid");
    }
    state.document_root_ = std::move(publisher_state);
    return *this;
}

::ruvia::router& ::ruvia::router::set_document_root(std::nullptr_t) & {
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
