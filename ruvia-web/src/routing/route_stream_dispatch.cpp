#include "routing/route_stream_dispatch.h"

#include <exception>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include "context/http_request_admission.h"
#include "context/response_stream_state.h"
#include "ruvia/http_connect_udp.h"

namespace ruvia::detail {

void validate_response_stream_status(const http_request& request, const http_response& response) {
    if (request.known_method() == http_known_method::connect && response.status().is_successful()) {
        throw std::logic_error("a 2xx response to CONNECT establishes the tunnel; use accept_tunnel()");
    }
    if (response.status() == http_status::switching_protocols) {
        throw std::logic_error("a 101 response requires accept_tunnel() or accept_websocket()");
    }
}

response_stream_dispatch_result response_stream_dispatch_result::make_completed(http_status_code status) noexcept {
    return response_stream_dispatch_result(response_stream_completed(status));
}

response_stream_dispatch_result response_stream_dispatch_result::make_aborted_before_commit() noexcept {
    return response_stream_dispatch_result(response_stream_aborted_before_commit{});
}

response_stream_dispatch_result response_stream_dispatch_result::make_aborted_after_commit(http_status_code status) noexcept {
    return response_stream_dispatch_result(response_stream_aborted_after_commit(status));
}

response_stream_dispatch_result response_stream_dispatch_result::make_failed_after_commit(http_status_code status, std::exception_ptr exception) noexcept {
    return response_stream_dispatch_result(response_stream_failed_after_commit(status, std::move(exception)));
}

response_stream_dispatch_result response_stream_dispatch_result::make_route_response(http_response response) noexcept {
    return response_stream_dispatch_result(response_stream_route_response(std::move(response)));
}

response_stream_dispatch_result response_stream_dispatch_result::make_recovered_failure(http_response response) noexcept {
    return response_stream_dispatch_result(response_stream_recovered_failure(std::move(response)));
}

const response_stream_completed* response_stream_dispatch_result::completed() const& noexcept {
    return std::get_if<response_stream_completed>(&value_);
}

const response_stream_aborted_before_commit* response_stream_dispatch_result::aborted_before_commit() const& noexcept {
    return std::get_if<response_stream_aborted_before_commit>(&value_);
}

const response_stream_aborted_after_commit* response_stream_dispatch_result::aborted_after_commit() const& noexcept {
    return std::get_if<response_stream_aborted_after_commit>(&value_);
}

const response_stream_failed_after_commit* response_stream_dispatch_result::failed_after_commit() const& noexcept {
    return std::get_if<response_stream_failed_after_commit>(&value_);
}

response_stream_route_response* response_stream_dispatch_result::route_response() & noexcept {
    return std::get_if<response_stream_route_response>(&value_);
}

response_stream_recovered_failure* response_stream_dispatch_result::recovered_failure() & noexcept {
    return std::get_if<response_stream_recovered_failure>(&value_);
}

std::optional<http_status_code> response_stream_dispatch_result::committed_status() const noexcept {
    if (const auto* value = completed()) {
        return value->status();
    }
    if (const auto* value = aborted_after_commit()) {
        return value->status();
    }
    if (const auto* value = failed_after_commit()) {
        return value->status();
    }
    return std::nullopt;
}

http_status_code committed_response_stream_status(const response_stream_state& state) {
    return state.commit_plan()->body_plan().response_status();
}

task<response_stream_dispatch_result> dispatch_response_stream_with(response_stream_writer& response_stream, const response_stream_state& state, const route_table& routes_value, const http_request& request, const resolved_route& route, const context_services& services, function_ref<bool() noexcept> peer_aborted) {
    std::exception_ptr exception;
    try {
        auto result_value = co_await routes_value.dispatch_response_stream(request, route, response_stream, services);
        if (services.connection_aborted() || services.io().request_reset() || peer_aborted()) {
            if (!state.committed()) {
                co_return response_stream_dispatch_result::make_aborted_before_commit();
            }
            co_return response_stream_dispatch_result::make_aborted_after_commit(committed_response_stream_status(state));
        }
        if (!result_value.has_value()) {
            if (!state.committed()) {
                throw std::logic_error("handled response stream has no committed protocol plan");
            }
            co_return response_stream_dispatch_result::make_completed(committed_response_stream_status(state));
        }
        if (state.committed()) {
            throw std::logic_error("buffered stream result followed a committed response head");
        }
        co_return response_stream_dispatch_result::make_route_response(std::move(*result_value));
    } catch (const inbound_transport_error&) {
        if (!services.io().request_reset() && (services.connection_aborted() || peer_aborted())) {
            if (!state.committed()) {
                co_return response_stream_dispatch_result::make_aborted_before_commit();
            }
            co_return response_stream_dispatch_result::make_aborted_after_commit(committed_response_stream_status(state));
        }
        exception = std::current_exception();
    } catch (...) {
        exception = std::current_exception();
    }
    if (services.connection_aborted() || services.io().request_reset()) {
        auto result = state.committed() ? response_stream_dispatch_result::make_aborted_after_commit(committed_response_stream_status(state)) : response_stream_dispatch_result::make_aborted_before_commit();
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
        // Past the point of no return: the status cannot be changed and no
        // error body can be appended, so the exception is handed to the
        // transport rather than dropped with the connection.
        co_return response_stream_dispatch_result::make_failed_after_commit(committed_response_stream_status(state), std::move(exception));
    }
    auto response = co_await routes_value.respond_exception(request, exception, services);
    co_return response_stream_dispatch_result::make_recovered_failure(std::move(response));
}

websocket_runtime_options make_server_websocket_session_options(const http_server_options& options, const websocket_route_endpoint& endpoint, websocket_compression negotiated, std::string&& subprotocol, std::string_view initial_bytes, inbound_buffer_account& inbound) {
    const auto server_limit = options.server_.max_websocket_message_bytes_;
    return websocket_runtime_options{
        .protocol_ = {
            .message_limit_ = protocol_byte_limit::limited(server_limit),
            .receive_message_limit_ = endpoint.message_limit(server_limit),
            .compression_ = negotiated,
            .deflater_ = endpoint.deflate().deflater_,
            .shared_deflate_ = &options.codecs_->websocket_deflate(),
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
    const auto& services = context_access::services(context_value);
    http_response response = !services.request_stream() && services.routes() != nullptr
        ? co_await context_access::make_error_response(context_value, borrow_http_protocol_error_info(error))
        : context_value.error_response(borrow_http_protocol_error_info(error));
    apply_websocket_handshake_error_headers(failure, response);
    const websocket_rejection rejection{response.status(), error.code()};
    context_access::set_response(context_value, std::move(response));
    co_return rejection;
}

http_response prepare_tunnel_upgrade_response_head(context& context_value, http_protocol_version version, tunnel_request_kind kind, const http_tunnel_route_config& config) {
    auto head_response = context_access::streaming_head(context_value);
    if (kind == tunnel_request_kind::connect_udp) {
        auto negotiated = prepare_http_connect_udp_response(std::move(head_response), version);
        if (!negotiated) {
            throw std::invalid_argument("invalid CONNECT-UDP response metadata");
        }
        head_response = std::move(*negotiated);
    } else if (config.datagrams_ && head_response.status().is_successful()) {
        // RFC 9297 section 3.4: the route's protocol uses the Capsule Protocol,
        // so its successful response says so with exactly one ?1.
        head_response.header("Capsule-Protocol", "?1");
    }
    return head_response;
}

}  // namespace ruvia::detail
