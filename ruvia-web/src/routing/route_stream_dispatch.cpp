#include "routing/route_stream_dispatch.h"

#include <exception>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "context/http_request_admission.h"
#include "context/response_stream_state.h"
#include "ruvia/http_connect_udp.h"

namespace ruvia::detail {

http_status_code committed_response_stream_status(const response_stream_state& state) {
    return state.commit_plan()->body_plan().response_status();
}

namespace {

[[nodiscard]] response_stream_dispatch_result aborted_stream(const response_stream_state& state) {
    if (!state.committed()) {
        return response_stream_aborted_before_commit{};
    }
    return response_stream_aborted_after_commit{committed_response_stream_status(state)};
}

// Classify the terminal value against the wire plan, independently of the
// transport. A buffered fallback and a committed head are mutually exclusive.
[[nodiscard]] response_stream_dispatch_result settle_stream_response(const response_stream_state& state, bool aborted, std::optional<http_response>&& response) {
    if (aborted || (state.committed() && state.aborted())) {
        return aborted_stream(state);
    }
    if (response) {
        if (state.committed()) {
            throw std::logic_error("buffered stream result followed a committed response head");
        }
        return response_stream_route_response{std::move(*response)};
    }
    if (!state.committed()) {
        throw std::logic_error("handled response stream has no committed protocol plan");
    }
    return response_stream_completed{committed_response_stream_status(state)};
}

}  // namespace

task<response_stream_dispatch_result> dispatch_response_stream_with(response_stream_channel& response_stream, const response_stream_state& state, const route_table& routes_value, const http_request& request, const resolved_route& route, const context_services& services, function_ref<bool() noexcept> peer_aborted) {
    std::exception_ptr exception;
    try {
        auto response = co_await routes_value.dispatch_response_stream(request, route, response_stream, services);
        const bool aborted = services.connection_aborted() || services.io().request_reset() || peer_aborted();
        co_return settle_stream_response(state, aborted, std::move(response));
    } catch (const inbound_transport_error&) {
        if (!services.io().request_reset() && (services.connection_aborted() || peer_aborted())) {
            co_return aborted_stream(state);
        }
        exception = std::current_exception();
    } catch (...) {
        exception = std::current_exception();
    }
    if (services.connection_aborted() || services.io().request_reset()) {
        auto result = aborted_stream(state);
        // The transport is already closed, but a real callback failure still
        // belongs to its configured outlet. Snapshot before invoking user code.
        if (!is_inbound_request_cancellation(exception, services)) {
            const auto failure = services.connection_failure();
            const auto remote = services.remote_address();
            failure.invoke(remote, exception);
        }
        co_return result;
    }
    rethrow_if_inbound_request_cancellation(exception, services);
    if (state.committed()) {
        // A committed head cannot be replaced by an error response.
        co_return response_stream_failed_after_commit{committed_response_stream_status(state), std::move(exception)};
    }
    auto response = co_await routes_value.respond_exception(request, exception, services);
    co_return response_stream_recovered_failure{std::move(response)};
}

websocket_runtime_options make_server_websocket_session_options(const http_server_options& options, const websocket_route_endpoint& endpoint, websocket_compression negotiated, std::string&& subprotocol, std::string_view initial_bytes, inbound_buffer_account& inbound) {
    const auto server_limit = options.server_.max_websocket_message_bytes_;
    return websocket_runtime_options{
        .protocol_ = {
            .receive_message_limit_ = endpoint.message_limit(server_limit),
            .send_message_limit_ = endpoint.send_message_limit(server_limit),
            .compression_ = negotiated,
            .deflater_ = endpoint.deflate().deflater_,
            .shared_deflate_ = options.codecs_->websocket_deflate().provider(),
        },
        .subprotocol_ = std::move(subprotocol),
        .lifecycle_ = endpoint.lifecycle(),
        .initial_bytes_ = initial_bytes,
        .inbound_ = &inbound,
    };
}

task<websocket_rejection> reject_request_stream_websocket(context& context_value, websocket_handshake_error failure, http_response_tail& tail) {
    tail.disable_response_coding();
    const auto error = make_http_protocol_error(failure);
    auto response = co_await response_builder(context_value).error(borrow_http_protocol_error_info(error));
    apply_websocket_handshake_error_headers(failure, response);
    const websocket_rejection rejection{response.status(), error.code()};
    context_access::set_response(context_value, std::move(response));
    co_return rejection;
}

http_response prepare_tunnel_upgrade_response_head(context& context_value, http_protocol_version version, tunnel_request_kind kind, const http_tunnel_route_config& config) {
    auto head_response = context_access::streaming_head(context_value);
    if (kind == tunnel_request_kind::connect_udp) {
        if (version != http_protocol_version::http11) {
            auto negotiated = prepare_http_connect_udp_response(std::move(head_response), version);
            if (!negotiated) {
                throw std::invalid_argument("invalid CONNECT-UDP response metadata");
            }
            head_response = std::move(*negotiated);
        }
    } else if (config.datagrams_ && head_response.status().is_successful()) {
        // RFC 9297 section 3.4: the route's protocol uses the Capsule Protocol,
        // so its successful response says so with exactly one ?1.
        head_response.header("Capsule-Protocol", "?1");
    }
    return head_response;
}

}  // namespace ruvia::detail
