#pragma once

#include <stdexcept>
#include <string_view>
#include <utility>

#include "context/context_access.h"
#include "context/http_request_admission.h"
#include "context/response_stream_state.h"
#include "routing/route_stream_dispatch.h"
#include "routing/route_table.h"
#include "ruvia/http_error.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_stream.h"
#include "ruvia/task.h"
#include "ruvia/websocket_handshake_common.h"

// Shared streaming response and WebSocket rejection paths for HTTP/1, HTTP/2,
// and HTTP/3 server sessions.
namespace ruvia::detail {

// Builds the error response for a failed WebSocket handshake across HTTP/1,
// HTTP/2, and HTTP/3. A generated rejection does not inherit the negotiated
// coding promise.
[[nodiscard]] inline task<http_response> respond_websocket_handshake_failure(const route_table& routes, const http_request& request, websocket_handshake_error failure, const context_services& services, http_response_tail& tail) {
    tail.disable_response_coding();
    const auto protocol_error = make_http_protocol_error(failure);
    auto response = co_await routes.respond_error(request, http_error_view{.status_ = protocol_error.status(), .code_ = protocol_error.code(), .message_ = std::string_view(protocol_error.what())}, services);
    apply_websocket_handshake_error_headers(failure, response);
    co_return response;
}

// Single pre-wire streaming response head transaction shared by HTTP/1 and
// multiplexed (HTTP/2, HTTP/3) response stream sinks:
//   1. Reject if the context already established a tunnel/upgrade.
//   2. Commit session state and snapshot the streaming response head.
//   3. Validate streaming response status rules (no raw 2xx CONNECT / 101).
//   4. Re-check transport/stream liveness after suspension (`check_live`).
//   5. Apply CORS response headers, then negotiate streaming compression.
//   6. Run protocol head planning/activation/submission (`submit_head`).
//   7. Seal interim responses and commit the plan on `state`.
// A rejected candidate has not published HEADERS. Drop its encoder and ETag
// before the caller tries another response. Transport failures remain terminal.
template <typename check_live_type, typename submit_head_type>
[[nodiscard]] task<void> commit_streaming_response_head(response_stream_state& state, http_streaming_response_compression& compression, check_live_type&& check_live, submit_head_type&& submit_head) {
    try {
        auto& context_value = state.bound_context();
        if (context_access::output_committed(context_value)) {
            throw std::logic_error("the request's tunnel is already established");
        }
        state.tracker().begin();
        auto* const interim_output = context_access::interim_output(context_value);
        co_await context_access::prepare_stream_commit(context_value);
        auto response = context_access::streaming_head(context_value);
        const auto& request = context_access::request(context_value);
        validate_response_stream_status(request, response.status());
        check_live();
        // Same final-representation order as a buffered response: application
        // CORS policy first, then content coding.
        const auto& services = context_access::services(context_value);
        services.cors().apply(response);
        apply_alternative_service(response, services.alternative_service());
        compression.prepare(request, response);
        if (response.header("ETag")) {
            state.record_etag();
        }
        const auto length = declared_content_length(response);
        const auto commit_plan = submit_head(std::move(response));
        if (interim_output != nullptr) {
            interim_output->commit_final();
        }
        state.mark_committed(commit_plan);
        state.begin_stream(length);
    } catch (const std::invalid_argument&) {
        if (!state.committed()) {
            compression.reject_head();
            state.reject_head();
        }
        throw;
    } catch (...) {
        if (!state.committed()) {
            compression.abort();
            state.mark_aborted();
        }
        throw;
    }
}

// Requires active compression. Delivers the final encoded bytes through
// `write_encoded`, releases codec scratch, and aborts `state` on codec failure.
template <typename write_encoded_type>
[[nodiscard]] task<void> finish_streaming_response_compression(http_streaming_response_compression& compression, response_stream_state& state, write_encoded_type&& write_encoded) {
    try {
        compression.finish();
    } catch (...) {
        state.mark_aborted();
        throw;
    }
    co_await write_encoded(compression.output());
    compression.release_output();
}

}  // namespace ruvia::detail
