#include "ruvia/request_stream.h"

#include <exception>
#include <stdexcept>
#include <utility>

#include "context/context_access.h"
#include "routing/route_table.h"
#include "ruvia/capability_scope.h"
#include "ruvia/context.h"
#include "ruvia/detail/response_header_batch.h"
#include "ruvia/http1_server_response.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_request.h"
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
    if (failure != nullptr) {
        rethrow_if_request_terminated(failure, services);
        if (context_access::output_committed(context_value)) {
            std::rethrow_exception(failure);
        }
    } else {
        if (services.connection_aborted() || services.io().request_reset() || context_access::output_committed(context_value) || context_access::has_response(context_value)) {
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
    owner_->response_.require_unselected();
    detail::validate_response_stream_status(detail::context_access::request(owner_->exchange_context()), response_value.status());
    owner_->exchange_context().response().set(std::move(response_value));
}

context_response_overrides request_stream_response::overrides() const noexcept {
    return owner_->context_.response().overrides();
}

bool request_stream_response::committed() const noexcept {
    return owner_->context_.response().committed();
}

task<http_response> request_stream_response::file(file_response_options options, response_options head) const {
    return owner_->operation_scope_.attach(detail::response_builder(*owner_).file(options, head));
}

task<http_response> request_stream_response::static_file(const static_root_snapshot& root, static_file_response_options options, response_options head) const {
    return owner_->operation_scope_.attach(detail::response_builder(*owner_).static_file(root, options, head));
}

namespace {

template <typename build_type>
tl::expected<http_response, http_response_head_error> build_candidate(context& context_value, build_type build) {
    try {
        auto response = build();
        detail::context_access::apply_stream_policy(context_value, response);
        return response;
    } catch (const std::invalid_argument&) {
        return tl::unexpected(http_response_head_error::invalid_message);
    } catch (const std::length_error&) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
}

// A peer can reduce its field-section limit after preparation. Only a rejection
// before HEADERS is recoverable. Never reinterpret an I/O failure as bad input.
template <typename result_type>
task<tl::expected<result_type, http_response_head_error>> checked_submission(context& context_value, task<result_type> submit) {
    try {
        co_return co_await std::move(submit);
    } catch (const std::invalid_argument&) {
        if (detail::context_access::output_committed(context_value)) {
            throw;
        }
        co_return tl::unexpected(http_response_head_error::invalid_message);
    }
}

task<tl::expected<std::optional<response_stream_writer>, http_response_head_error>> commit_candidate(
    context& context_value, detail::response_stream_channel& channel, http_response response, operation_options operation) {
    auto stage = [&context_value, &response] {
        detail::context_access::response_state(context_value).stage_prepared_head(std::move(response));
    };
    co_return co_await checked_submission(context_value, channel.commit<response_stream_writer>(std::move(operation), stage));
}

}  // namespace

template <bool streaming, typename... body_type>
tl::expected<prepared_response<streaming>, http_response_head_error> request_stream_response::prepare_impl(response_options options, body_type&&... body) const {
    owner_->response_.require_unselected();
    auto& exchange = owner_->exchange_context();
    auto candidate = build_candidate(exchange, [&] {
        return response::body(std::forward<body_type>(body)..., options);
    });
    if (!candidate || !detail::http_response_header_batch_access::prepare(*candidate, detail::context_access::request(exchange), streaming)) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    return prepared_response<streaming>(*owner_, std::move(*candidate));
}

tl::expected<prepared_response<false>, http_response_head_error> request_stream_response::prepare(response_options options) const {
    return prepare_impl<false>(options);
}

tl::expected<prepared_response<false>, http_response_head_error> request_stream_response::prepare(outbound_bytes body, response_options options) const {
    return prepare_impl<false>(options, std::move(body));
}

tl::expected<prepared_response<false>, http_response_head_error> request_stream_response::prepare(response_body_sequence&& body, response_options options) const {
    return prepare_impl<false>(options, std::move(body));
}

tl::expected<prepared_response<true>, http_response_head_error> request_stream_response::prepare_stream(response_options options) const {
    return prepare_impl<true>(options);
}

task<tl::expected<response_send_result, http_response_head_error>> request_stream_response::send(prepared_response<false>&& candidate, operation_options operation) const {
    if (candidate.owner_ != owner_) {
        throw std::logic_error("prepared response is consumed or belongs to a different request");
    }
    candidate.owner_ = nullptr;
    auto send = owner_->response_.send(std::move(candidate.response_), std::move(operation), detail::response_stream_channel::policy_state::applied);
    return owner_->operation_scope_.attach(checked_submission(owner_->exchange_context(), std::move(send)));
}

task<tl::expected<std::optional<response_stream_writer>, http_response_head_error>> request_stream_response::commit(prepared_response<true>&& candidate, operation_options operation) const {
    if (candidate.owner_ != owner_) {
        throw std::logic_error("prepared response is consumed or belongs to a different request");
    }
    candidate.owner_ = nullptr;
    return owner_->operation_scope_.attach(commit_candidate(owner_->exchange_context(), owner_->response_, std::move(candidate.response_), std::move(operation)));
}

task<response_send_result> request_stream_response::send(http_response&& response_value, operation_options operation) const {
    return owner_->context_.response().send(std::move(response_value), std::move(operation));
}

task<response_send_result> request_stream_response::send_file(file_response_options options, response_options head, operation_options operation) const {
    return detail::context_access::stage_stream_head(owner_->context_, {}).send(detail::response_builder(*owner_).file(options, head), std::move(operation));
}

task<response_send_result> request_stream_response::send_static_file(const static_root_snapshot& root, static_file_response_options options, response_options head, operation_options operation) const {
    return detail::context_access::stage_stream_head(owner_->context_, {}).send(detail::response_builder(*owner_).static_file(root, options, head), std::move(operation));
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

task<tl::expected<http_tunnel_accept_result, http_response_head_error>> request_stream::try_accept_tunnel(response_options head, http_tunnel_route_config config) & {
    const bool connect = request().known_method() == http_known_method::connect;
    const auto status = head.status_.value_or(connect ? http_status::ok : http_status::switching_protocols);
    if (!connect) {
        head.status_.reset();  // The Upgrade planner, not a generic response, owns 101.
    }
    auto candidate = build_candidate(exchange_context(), [&head] {
        return response::body(head);
    });
    return operation_scope_.attach(try_accept_tunnel_impl(status, config, std::move(candidate)));
}

task<tl::expected<http_tunnel_accept_result, http_response_head_error>> request_stream::try_accept_tunnel_impl(http_status_code status, http_tunnel_route_config config, tl::expected<http_response, http_response_head_error> head) {
    auto lease = acquire_lane(detail::streaming_access::output_lane(response_), "response stream output operation is already in progress");
    if (!accept_tunnel_) {
        throw std::logic_error("a tunnel request is required");
    }
    response_.require_unselected();
    if (!head || (request().known_method() == http_known_method::connect ? !status.is_successful() : status != http_status::switching_protocols)) {
        co_return tl::unexpected(http_response_head_error::invalid_message);
    }
    detail::context_access::response_state(exchange_context()).stage_prepared_head(std::move(*head));
    co_return co_await checked_submission(exchange_context(), (*accept_tunnel_)(status, config));
}

task<http_tunnel_accept_result> request_stream::accept_tunnel(http_status_code status, http_tunnel_route_config config) & {
    return operation_scope_.attach(accept_tunnel_impl(status, config));
}

task<http_tunnel_accept_result> request_stream::accept_tunnel_impl(http_status_code status, http_tunnel_route_config config) {
    auto lease = ruvia::acquire_lane(detail::streaming_access::output_lane(response_), "response stream output operation is already in progress");
    if (accept_tunnel_ == nullptr) {
        throw std::logic_error("accept_tunnel() requires a CONNECT or HTTP/1.1 Upgrade request");
    }
    response_.require_unselected();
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
    response_.require_unselected();
    return lease;
}

}  // namespace ruvia
