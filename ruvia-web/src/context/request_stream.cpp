#include "ruvia/request_stream.h"

#include <exception>
#include <stdexcept>
#include <utility>

#include "context/context_access.h"
#include "routing/route_table.h"
#include "ruvia/capability_scope.h"
#include "ruvia/context.h"
#include "ruvia/http1_server_response.h"
#include "ruvia/http_error.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"
#include "ruvia/http_tunnel.h"
#include "ruvia/lane_lease.h"
#include "ruvia/operation_abort.h"
#include "ruvia/server_observation.h"
#include "ruvia/streaming.h"
#include "ruvia/websocket.h"

namespace ruvia::detail {

namespace {

// After the callback: a committed response or tunnel stands, and a failure
// past it propagates to the transport, which aborts the stream and reports it.
// Otherwise nothing reached the peer: an explicit connection abort is terminal;
// without it the request gets the framework's answer to the failure, and a
// callback that selected nothing is a fault. Unexpected failures reach the sink.
// No application error handler takes part.
void complete_request_stream(context& context_value, std::exception_ptr failure) {
    const auto& services = context_access::services(context_value);
    if (services.handler_timed_out()) {
        return;
    }
    rethrow_if_inbound_request_cancellation(failure, services);
    if (services.connection_aborted() || services.io().request_reset() || context_access::output_committed(context_value)) {
        if (failure != nullptr) {
            std::rethrow_exception(failure);
        }
        return;
    }
    if (failure == nullptr) {
        if (context_access::has_response(context_value)) {
            return;
        }
        failure = std::make_exception_ptr(std::logic_error("request stream callback completed without a response"));
    }
    auto answer = make_default_exception_response(failure);
    if (answer.unexpected_) {
        services.connection_failure().invoke(services.remote_address(), failure);
    }
    context_access::set_response(context_value, std::move(answer.response_));
}

}  // namespace

struct request_stream_access final {
    static task<void> run(stream_context& context_value, const request_stream_tunnel_accept* accept_tunnel = nullptr, const request_stream_websocket_accept* accept_websocket = nullptr) {
        std::exception_ptr failure;
        auto& base_context = context_access::middleware(context_value);
        {
            auto& services = context_access::services(base_context);
            request_stream stream(context_value, *services.response_output().response_stream(), accept_tunnel, accept_websocket);
            const auto callback = services.request_stream();
            try {
                co_await callback(stream);
            } catch (...) {
                failure = std::current_exception();
            }
            co_await stream.operation_scope_.close_and_join();
        }
        complete_request_stream(base_context, std::move(failure));
    }
};

namespace {

// The response route of a request stream connection: the callback writes
// through the transport's response stream, bound to the context.
task<void> serve_request_stream(void*, stream_context& context_value) {
    return request_stream_access::run(context_value);
}

[[nodiscard]] const route_entry& request_stream_response_route() noexcept {
    // Process-invariant and allocation-free: no route path, method token or
    // protocol to own.
    static const route_entry route({.method_ = http_known_method::unknown, .path_ = {}, .endpoint_ = route_endpoint::response_stream(&serve_request_stream)});
    return route;
}

[[nodiscard]] const route_entry& request_stream_tunnel_route() noexcept {
    // The tunnel upgrade runs serve_request_stream_tunnel() for this route
    // instead of its handler.
    static const route_entry route({.method_ = http_known_method::unknown, .path_ = {}, .endpoint_ = route_endpoint::tunnel(&serve_request_stream, {}, {})});
    return route;
}

}  // namespace

route_resolution resolve_request_stream_route(bool tunnel) noexcept {
    return route_resolution::resolved(tunnel ? request_stream_tunnel_route() : request_stream_response_route(), nullptr);
}

bool is_request_stream_tunnel_route(const route_entry& route) noexcept {
    return &route == &request_stream_tunnel_route();
}

bool http1_request_stream_tunnel(const http_request& request, bool content) noexcept {
    return request.known_method() == http_known_method::connect || (!content && http1_request_offers_upgrade(request));
}

task<void> serve_request_stream_tunnel(stream_context& context_value, const request_stream_tunnel_accept& accept, const request_stream_websocket_accept* accept_websocket) {
    return request_stream_access::run(context_value, &accept, accept_websocket);
}

}  // namespace ruvia::detail

namespace ruvia {

const worker_ref& request_stream::worker() const& noexcept {
    return context_.worker();
}

::ruvia::stop_token request_stream::stop_token() const noexcept {
    return context_.stop_token();
}

::ruvia::stop_token request_stream::worker_stop_token() const noexcept {
    return context_.worker_stop_token();
}

void request_stream_response::set(http_response&& response_value) const {
    owner_->require_unselected_response();
    if (owner_->tunnel_requested() && owner_->request().known_method() == http_known_method::connect && response_value.status().is_successful()) {
        throw std::logic_error("a 2xx response to CONNECT establishes the tunnel; use accept_tunnel()");
    }
    if (response_value.status() == http_status::switching_protocols) {
        throw std::logic_error("a 101 response requires accept_tunnel() or accept_websocket()");
    }
    owner_->exchange_context().response().set(std::move(response_value));
}

context_response_overrides request_stream_response::overrides() const noexcept {
    return owner_->context_.response().overrides();
}

bool request_stream_response::committed() const noexcept {
    return owner_->context_.response().committed();
}

task<http_response> request_stream_response::file(file_response_options options, response_options head) const {
    return owner_->operation_scope_.attach(detail::context_access::file(owner_->exchange_context(), options, head));
}

task<http_response> request_stream_response::static_file(const static_root_snapshot& root, static_file_response_options options, response_options head) const {
    return owner_->operation_scope_.attach(detail::context_access::static_file(owner_->exchange_context(), root, options, head));
}

task<response_send_result> request_stream_response::send(http_response&& response_value, operation_options operation) const {
    owner_->require_unselected_response();
    return owner_->context_.response().send(std::move(response_value), std::move(operation));
}

task<response_send_result> request_stream_response::send_file(file_response_options options, response_options head, operation_options operation) const {
    owner_->require_unselected_response();
    return owner_->context_.response().send_file(options, head, std::move(operation));
}

task<response_send_result> request_stream_response::send_static_file(const static_root_snapshot& root, static_file_response_options options, response_options head, operation_options operation) const {
    owner_->require_unselected_response();
    return owner_->context_.response().send_static_file(root, options, head, std::move(operation));
}

response_send_progress request_stream_response::send_progress() const noexcept {
    return owner_->context_.response().send_progress();
}

response_stream_head request_stream_response::stream(response_options head) const {
    return owner_->context_.response().stream(head);
}

response_stream_head request_stream_response::stream_text(response_options head) const {
    return owner_->context_.response().stream_text(head);
}

sse_head request_stream_response::stream_sse(response_options head) const {
    return owner_->context_.response().stream_sse(head);
}

bool request_stream::tunnel_requested() const noexcept {
    return accept_tunnel_ != nullptr;
}

bool request_stream::websocket_requested() const noexcept {
    if (accept_websocket_ == nullptr) {
        return false;
    }
    const auto& raw = detail::context_access::request(exchange_context());
    const auto version = raw.protocol_version();
    if (version == http_protocol_version::http2 || version == http_protocol_version::http3) {
        return raw.known_method() == http_known_method::connect && http_canonical_extended_connect_protocol(raw.protocol()) == "websocket";
    }
    if (raw.known_method() != http_known_method::get || !http1_request_offers_upgrade(raw)) {
        return false;
    }
    bool offered_websocket = false;
    for (const auto& field : raw.headers()) {
        if (!http_ascii_equals_ignore_case(field.name(), "Upgrade")) {
            continue;
        }
        http_upgrade_protocols parsed;
        if (parsed.parse_field(field.value(), http_field_list_role::recipient, [&offered_websocket](const http_upgrade_protocol& protocol) noexcept {
            if (protocol.version_.empty() && http_ascii_equals_ignore_case(protocol.name_, "websocket")) {
                offered_websocket = true;
            }
            return true;
        }) != http_field_list_parse_status::ok) {
            return false;
        }
    }
    return offered_websocket;
}

task<http_tunnel_accept_result> request_stream::accept_tunnel(http_status_code status, http_tunnel_route_config config) & {
    return operation_scope_.attach(accept_tunnel_impl(status, config));
}

task<http_tunnel_accept_result> request_stream::accept_tunnel_impl(http_status_code status, http_tunnel_route_config config) {
    auto lease = ruvia::acquire_lane(detail::streaming_access::output_lane(response_), "response stream output operation is already in progress");
    if (accept_tunnel_ == nullptr) {
        throw std::logic_error("accept_tunnel() requires a CONNECT or HTTP/1.1 Upgrade request");
    }
    require_unselected_response();
    if (request().known_method() == http_known_method::connect) {
        if (!status.is_successful()) {
            throw std::invalid_argument("a CONNECT tunnel is accepted with a 2xx status");
        }
        detail::context_access::stream_head(exchange_context()).status(status);
    } else if (status != http_status::switching_protocols) {
        throw std::invalid_argument("an HTTP/1.1 Upgrade is accepted with 101 (Switching Protocols)");
    }
    co_return co_await (*accept_tunnel_)(status, config);
}

task<websocket_accept_result> request_stream::accept_websocket(websocket_route_config config) & {
    return operation_scope_.attach(accept_websocket_impl(std::move(config)));
}

task<websocket_accept_result> request_stream::accept_websocket_impl(websocket_route_config config) {
    // Validated before any state check so an invalid configuration selects nothing.
    const detail::websocket_route_endpoint endpoint(nullptr, std::move(config));
    auto lease = claim_websocket_accept();
    co_return co_await (*accept_websocket_)(endpoint);
}

lane_lease request_stream::claim_websocket_accept() {
    auto lease = ruvia::acquire_lane(detail::streaming_access::output_lane(response_), "response stream output operation is already in progress");
    if (accept_websocket_ == nullptr) {
        throw std::logic_error("accept_websocket() requires an Upgrade or extended CONNECT request");
    }
    require_unselected_response();
    return lease;
}

void request_stream::require_unselected_response() const {
    auto& base = exchange_context();
    if (detail::context_access::services(base).io().request_reset() || detail::context_access::services(base).connection_aborted() || response_.committed() || detail::context_access::output_committed(base) || detail::context_access::has_response(base)) {
        throw std::logic_error("the request's response is already selected or committed");
    }
}

}  // namespace ruvia
