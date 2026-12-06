#pragma once

#include <optional>
#include <stdexcept>
#include <string_view>
#include <utility>

#include "context_access.h"
#include "http_request_admission.h"
#include "response_stream_state.h"
#include "route_stream_dispatch.h"
#include "route_table.h"
#include "ruvia/http_cors.h"
#include "ruvia/http_error.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_body_failure.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_stream.h"
#include "ruvia/task.h"
#include "ruvia/websocket_handshake.h"

// Request dispatch and streaming response commit/compression pipelines shared
// across HTTP/1, HTTP/2, and HTTP/3 server sessions.
namespace ruvia::detail {

// Dispatches a resolved buffered or stream-body route through the single
// route_table::dispatch_resolved_route() implementation, returning whether the
// produced response already accounts for `*body_failure`. Plain forwarding
// avoids adding an extra coroutine frame.
[[nodiscard]] inline task<bool> dispatch_resolved_buffered_route(const route_table& routes, const http_request& request, const resolved_route& resolved, const context_services& services, const std::optional<http_request_body_failure>* body_failure, http_response& response) {
    return routes.dispatch_resolved_route(request, resolved, services, body_failure, response);
}

// Builds the error response for a failed WebSocket handshake across HTTP/1,
// HTTP/2, and HTTP/3. A generated rejection does not inherit the negotiated
// coding promise.
[[nodiscard]] inline task<http_response> respond_websocket_handshake_failure(const route_table& routes, const http_request& request, websocket_handshake_error failure, const context_services& services, http_response_tail& tail) {
    tail.disable_response_coding();
    const auto protocol_error = make_http_protocol_error(failure);
    auto response = co_await routes.respond_error(request, http_error_info({.status_ = protocol_error.status(), .code_ = protocol_error.code(), .message_ = std::string_view(protocol_error.what())}), services);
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
// Any exception before `state.committed()` aborts both compression and state
// so no handler retry can manufacture a second head from half-prepared state.
template <typename check_live_type, typename submit_head_type>
[[nodiscard]] task<void> commit_streaming_response_head(response_stream_state& state, http_streaming_response_compression& compression, const http_cors_policy* cors, check_live_type&& check_live, submit_head_type&& submit_head) {
    try {
        auto& context_value = state.bound_context();
        if (context_access::output_committed(context_value)) {
            throw std::logic_error("the request's tunnel is already established");
        }
        auto* const interim_output = context_access::interim_output(context_value);
        auto response = co_await context_access::commit_streaming_head(context_value);
        const auto& request = context_access::request(context_value);
        validate_response_stream_status(request, response);
        check_live();
        // Same final-representation order as a buffered response: application
        // CORS policy first, then content coding.
        if (cors != nullptr) {
            (void)cors->apply_response_headers(request, response);
        }
        apply_alternative_service(response, context_access::services(context_value).alternative_service());
        compression.prepare(request, response);
        const auto commit_plan = submit_head(std::move(response));
        if (interim_output != nullptr) {
            interim_output->commit_final();
        }
        state.mark_committed(commit_plan);
    } catch (...) {
        if (!state.committed()) {
            compression.abort();
            state.mark_aborted();
        }
        throw;
    }
}

// Finishes active streaming compression, delivers the final encoded bytes
// through `write_encoded`, and releases the codec scratch buffer. Marks
// `state` aborted if codec finalization throws.
template <typename write_encoded_type>
[[nodiscard]] task<void> finish_streaming_response_compression(http_streaming_response_compression& compression, response_stream_state& state, write_encoded_type&& write_encoded) {
    if (!compression.active()) {
        co_return;
    }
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
