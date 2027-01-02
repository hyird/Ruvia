#include "context/http_request_admission.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <variant>

#include "context/context_access.h"
#include "context/response_coding_policy.h"
#include "routing/rate_limit.h"
#include "routing/route_table.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http_connect_udp.h"
#include "ruvia/http_content_negotiation.h"
#include "ruvia/http_cors.h"
#include "ruvia/http_error.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_message.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_body_failure.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_body.h"
#include "ruvia/http_status.h"
#include "ruvia/http_target_origin.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"
#include "server/http1/http1_session_state.h"
#include "server/server_options.h"
#include "transport/tls/tls.h"

namespace ruvia::detail {

namespace {

[[nodiscard]] protocol_byte_limit request_body_byte_limit(const std::optional<std::size_t>& max_stream_body_bytes, std::size_t route_limit) noexcept {
    if (!max_stream_body_bytes.has_value()) {
        return route_limit != 0 ? protocol_byte_limit::limited(route_limit) : protocol_byte_limit::unlimited();
    }
    const auto limit = route_limit != 0 && route_limit < *max_stream_body_bytes ? route_limit : *max_stream_body_bytes;
    return protocol_byte_limit::limited(limit);
}

// RFC 9110 §7.4 against the transport connection's facts. A secured
// connection without a recorded certificate cannot vouch for any host.
[[nodiscard]] bool connection_carries_target(const http_request& request, const context_services& services, target_origin_check check) noexcept {
    if (check == target_origin_check::inherited) {
        return true;
    }
    // test_app models a certificate for any eligible host, not a trusted gateway.
    const bool simulated = check == target_origin_check::simulated_https;
    const auto origin = plan_http_target_origin(request, {.secured_ = simulated || services.get_connection_info().tls() != nullptr, .trusted_gateway_ = services.peer_trusted()});
    switch (origin.action()) {
        case http_target_origin_action::accept:
            return true;
        case http_target_origin_action::verify_certificate: {
            auto* certificate = services.served_certificate();
            return simulated || (certificate != nullptr && certificate->covers(origin));
        }
        case http_target_origin_action::misdirected:
            break;
    }
    return false;
}

// One synchronous representation pass: apply CORS and the
// listener's Alt-Svc, and run the compression policy up to its offload
// boundary, which only a worker with a blocking pool can cross.
[[nodiscard]] http_buffered_compression_step prepare_representation(const http_request& request, const http_response_coding_policy& policy, std::string_view alternative_service, const context_cors_policy& cors, http_response& response, const http_server_options& options, const worker_ref& worker) {
    cors.apply(response);
    apply_alternative_service(response, alternative_service);
    if (const auto* selection = policy.selection()) {
        const auto* compression = options.compression();
        const auto availability = compression ? http_response_coding_availability::identity_and_compression : http_response_coding_availability::identity_only;
        if (prepare_response_compression(*selection, request.known_method(), response, http_response_compression_source::buffered, availability) == http_response_compression_decision::encode) {
            return apply_response_compression(*selection, request.known_method(), response, *compression, *options.codecs_, worker.blocking_pool() != nullptr);
        }
    }
    return {http_response_compression_status::not_applicable, false};
}

}  // namespace

void context_cors_policy::automatic_options(http_methods_view methods) noexcept {
    // Preserve the route's decision even if middleware later replaces Allow.
    // The protocol plan also checks duplicate fields and the final Allow.
    const auto field = request_.header("Access-Control-Request-Method");
    if (!field) {
        resource_options_ = true;
        return;
    }
    resource_options_ = methods.contains(http_trim_ows(*field));
}

void context_cors_policy::decide(const http_cors_policy& policy) const {
    // Start closed so even a throwing callback leaves a reusable denial.
    plan_.emplace(request_);
    if (request_.known_method() != http_known_method::options || resource_options_) {
        *plan_ = http_cors_response_plan(request_, policy);
    }
}

void context_cors_policy::bind(const std::shared_ptr<const http_cors_policy>& policy) {
    if (owner_ && owner_ != policy) {
        // Never combine grants from independent policies. Re-entry of the
        // original middleware during error recovery cannot undo this denial.
        plan_.emplace(request_);
    } else if (!owner_) {
        owner_ = policy;
        decide(*owner_);
    }
}

void context_cors_policy::apply(http_response& response) const {
    if (plan_) {
        (void)plan_->apply(response);
    }
}

http_request_admission_policy http_request_admission_policy::server(const http_server_options& options) noexcept {
    return {
        .max_stream_body_bytes_ = options.server_.max_stream_body_bytes_,
    };
}

protocol_byte_limit http_request_body_limit(const route_resolution& resolution, const http_request_admission_policy& policy) noexcept {
    const auto* resolved = resolution.resolved();
    return request_body_byte_limit(policy.max_stream_body_bytes_, resolved != nullptr ? resolved->route().max_request_body_bytes() : 0);
}

http_request_rejection http_request_rejection::rate_limited(rate_limit_decision rejection) noexcept {
    // The shared 429 metadata names static storage; its message is copied.
    const auto error = rate_limit_rejection_error();
    return http_request_rejection(http_protocol_error(error.status(), rate_limit_error_code, error.message()), rejection);
}

task<http_response> respond_http_request_rejection(const route_table& routes, const http_request& request, http_request_rejection rejection, const context_services& services) {
    // A body rejection can follow head admission. The error handler is not
    // the selected OPTIONS endpoint, even if it answers with a 2xx status.
    if (request.known_method() == http_known_method::options) {
        services.cors().select_options_handler(false);
    }
    auto outcome = co_await routes.respond_error_outcome(request, rejection.error(), services);
    if (!outcome.handler_failed_) {
        if (const auto* rate_limit = rejection.rate_limit()) {
            apply_rate_limit_headers(outcome.response_, *rate_limit);
        }
    }
    co_return std::move(outcome.response_);
}

void http_response_tail::record_access(const access_log_sink& access_log, http_status_code status) const noexcept {
    if (!access_log.callback_) {
        return;
    }
    const auto attributes = tail_state_.log_attributes_ ? tail_state_.log_attributes_->entries() : std::span<const access_log_attribute>{};
    access_log.invoke(access_log_record_access::make({
        .method_ = request_->method(),
        .known_method_ = request_->known_method(),
        .path_ = request_->path(),
        .protocol_version_ = request_->protocol_version(),
        .remote_address_ = remote_address_,
        .client_address_ = client_address_,
        .status_ = status,
        .duration_micros_ = access_log_record_access::duration_since(start_),
        .outbound_io_ = io_metrics_.entries(),
        .send_progress_ = send_tracker_.snapshot(),
        .route_pattern_ = tail_state_.route_pattern_,
        .attributes_ = attributes,
    }));
}

void http_response_tail::defer_access(const access_log_sink& access_log, http1_deferred_access_log& deferred, std::size_t head_end, http_status_code status) const {
    if (!access_log.callback_) {
        return;
    }
    const auto attributes = tail_state_.log_attributes_ ? tail_state_.log_attributes_->entries() : std::span<const access_log_attribute>{};
    deferred.defer(head_end, *request_, client_address_, start_, status, io_metrics_, send_tracker_, tail_state_.route_pattern_, attributes);
}

void http_response_tail::bind_services(context_services& services) & noexcept {
    tail_state_.lineage_.io_metrics_ = &io_metrics_;
    tail_state_.router_scope_ = &router_scope_;
    tail_state_.cors_ = &cors_policy_;
    services.tail_ = &tail_state_;
    remote_address_ = services.get_connection_info().remote().address();
    client_address_ = remote_address_;
}

context_services http_response_tail::bind_subrequest(const context_services& parent, const stop_token& stop, operation_deadline deadline) & {
    context_services child(parent, stop);
    bind_services(child);
    // Charge outbound work to the parent without exposing its response
    // negotiation or router recovery scope to the child, even transiently.
    tail_state_.lineage_ = parent.tail_->lineage_;
    tail_state_.handler_deadline_ = deadline;
    // The parent token already carries its timer. Only a shorter deadline
    // needs a new cancellation source, isolated from the parent transport.
    if (deadline.deadline() != parent.handler_deadline().deadline()) {
        tail_state_.handler_timeout_ = std::make_unique<handler_timeout>(child, *deadline.deadline());
    }
    return child;
}

http_request_admission http_response_tail::admit(const http_request_admission_input& input, const http_request_admission_policy& policy, context_services& services) & {
    const auto& request = *request_;
    // The host's compression and CORS policies cover request stream responses
    // too; the application-wide rate limit belongs to the routes alone, and a
    // router applies its own.
    const bool request_stream = static_cast<bool>(services.request_stream());
    // Negotiate against every coding. A document root or context::static_file
    // may serve an indexed precompressed sidecar even when this worker has no
    // runtime encoder; the encoder capability travels to representation
    // preparation instead of pruning the client's choices here. A failed
    // negotiation stays in the selection until the response status is known: a
    // buffered 204/205/304 carries no representation and must not become 406.
    const auto coding = http_response_coding_selection_for(request);
    coding_policy_ = http_response_coding_policy::selected(coding);
    // Keyed on the client, not the hop: behind a trusted proxy every request
    // would otherwise share the proxy's single key. Resolved once per request
    // and bound to the services every context of this request is created from.
    const auto* resolved = input.resolution_.resolved();
    http_request_admission admission;
    if (services.peer_trusted()) {
        resolved_connection_info_.emplace(services.resolve_connection_info(request));
        tail_state_.lineage_.connection_info_ = &*resolved_connection_info_;
    }
    client_address_ = services.get_connection_info().client().address();
    alternative_service_ = services.alternative_service();
    tail_state_.response_coding_ = coding;
    if (input.pinned_arrival_.has_value()) {
        tail_state_.lineage_.pinned_arrival_ = *input.pinned_arrival_;
    }
    if (resolved != nullptr) {
        services.bind_route_body_limit(resolved->route().max_request_body_bytes());
        tail_state_.route_pattern_ = resolved->route().path();
    }
    admission.resolved_ = resolved;
    const auto* endpoint = resolved != nullptr ? &resolved->route().endpoint() : nullptr;
    admission.body_limit_ = http_request_body_limit(input.resolution_, policy);

    const auto mark_rejected = [&](http_request_rejection rejection) noexcept {
        admission.endpoint_ = http_request_endpoint::rejection;
        admission.rejection_ = std::move(rejection);
    };

    // Before any expectation, limit or endpoint decision: a request this
    // connection cannot carry is not this server's to evaluate.
    if (!connection_carries_target(request, services, policy.verify_target_origin_)) {
        mark_rejected(http_request_rejection::error(http_status::misdirected_request, {}, "misdirected request"));
        return admission;
    }

    // RFC 8470 §5.1: even malformed or repeated markers mean a previous
    // hop used early data. Completing this hop's handshake cannot clear it.
    if (request.header("Early-Data")) {
        services.bind_early_data(true);
    }
    if (services.early_data() && !is_http_method_safe(request.method())) {
        admission.endpoint_ = http_request_endpoint::too_early;
        return admission;
    }

    // RFC 10008 §§2–2.1: even an empty QUERY needs a media type. The
    // resource, not the transport, checks the query against that type.
    if (request.method() == "QUERY") {
        const auto type = request.header("Content-Type");
        if (!type || !is_valid_http_content_type_field_value(*type)) {
            mark_rejected(http_request_rejection::error(http_status::bad_request, {}, "QUERY requires a valid Content-Type"));
            return admission;
        }
    }

    // Expect extensions are valid HTTP syntax. The protocol reports the
    // semantic fact; this product implements only 100-continue and chooses the
    // RFC 9110-permitted 417 before reading request content.
    if (input.expectation_ != nullptr && *input.expectation_ == http_server_expectation_plan::reject_unsupported) {
        mark_rejected(http_request_rejection::error(make_http_unsupported_expectation_error()));
        return admission;
    }
    if (policy.apply_rate_limit_ && !request_stream) {
        if (const auto rejection = decide_request_rate_limit(services.routes()->limiter(), client_address_, input.pinned_arrival_)) {
            mark_rejected(http_request_rejection::rate_limited(*rejection));
            return admission;
        }
    }
    // Content already in hand (buffered bodies and subrequests) is held
    // to the same ceiling a streaming protocol enforces while reading.
    if (admission.body_limit_.exceeds(request.body_bytes().size())) {
        mark_rejected(http_request_rejection::error(make_http_protocol_error(http_request_body_failure::too_large)));
        return admission;
    }
    if (endpoint == nullptr) {
        admission.endpoint_ = http_request_endpoint::buffered;
        return admission;
    }
    if (request.known_method() == http_known_method::options) {
        // An explicit handler (including a direct request_stream callback)
        // answers for its resource. Automatic OPTIONS is selected later.
        cors_policy_.select_options_handler(true);
    }
    if (const auto* tunnel = endpoint->tunnel()) {
        admission.tunnel_kind_ = tunnel->kind();
        if (request_stream) {
            // Unlike a registered CONNECT route, the callback can also
            // accept an HTTP/1 Upgrade; its protocol is carried in headers.
            const auto connect_kind = classify_connect_tunnel(http_canonical_extended_connect_protocol(request.protocol()));
            if (connect_kind == tunnel_request_kind::connect_udp || is_http_connect_udp_upgrade_request(request)) {
                admission.tunnel_kind_ = tunnel_request_kind::connect_udp;
            } else if (request.known_method() != http_known_method::connect) {
                admission.tunnel_kind_ = tunnel_request_kind::protocol_upgrade;
            } else {
                admission.tunnel_kind_ = connect_kind;
            }
        }
        if (admission.tunnel_kind_ == tunnel_request_kind::connect_udp && !validate_http_connect_udp_request(request).has_value()) {
            mark_rejected(http_request_rejection::error(http_status::bad_request, {}, "invalid CONNECT-UDP request head"));
            return admission;
        }
        admission.endpoint_ = http_request_endpoint::tunnel;
        return admission;
    }
    if (endpoint->websocket() != nullptr) {
        // An upgrade selects no HTTP response representation.
        admission.endpoint_ = http_request_endpoint::websocket;
        return admission;
    }
    if (endpoint->response_stream() != nullptr) {
        admission.endpoint_ = http_request_endpoint::response_stream;
        return admission;
    }
    admission.endpoint_ = http_request_endpoint::buffered;
    return admission;
}

void http_response_tail::respond_too_early(http_response& response) & {
    // Replay rejection bypasses application and error handlers alike.
    disable_response_coding();
    response.status(http_status::too_early);
    response.static_body(static_text{"Replay-unsafe request requires a completed handshake"});
}

task<void> http_response_tail::dispatch_buffered(const route_table& routes, const http_request_admission_input& input, const http_request_admission_policy& policy, context_services& services, http_response& response) & {
    const auto admission = admit(input, policy, services);
    if (services.handler_timed_out()) {
        co_return;
    }
    if (admission.endpoint() == http_request_endpoint::too_early) {
        respond_too_early(response);
    } else if (const auto* rejection = admission.rejection()) {
        // As in the server: a rejection does not inherit the coding promise.
        disable_response_coding();
        response = co_await respond_http_request_rejection(routes, *request_, *rejection, services);
    } else {
        co_await routes.dispatch_buffered_response(*request_, input.resolution_, services, response);
    }
}

http_response_preparation http_response_tail::prepare(http_response& response, const http_server_options& options, const worker_ref& worker) const {
    const auto& request = *request_;
    const auto& active_policy = coding_policy();
    const auto first_pass = prepare_representation(request, active_policy, alternative_service_, cors_policy_, response, options, worker);
    if (!first_pass.offload_) {
        auto policy = active_policy;
        buffered_response_recovery recovery;
        const auto step = recovery.advance(policy, request, response, first_pass.status_);
        if (step.action_ == buffered_response_recovery_action::ready) {
            return http_response_preparation(prepared_application_response{plan_buffered_http_response_write(request.known_method(), response), false});
        }
        return http_response_preparation(policy, recovery, step);
    }
    return http_response_preparation(active_policy);
}

task<prepared_application_response> http_response_tail::finish_prepare(const http_response_preparation& preparation, http_response& response, const http_server_options& options, const route_table& routes, const context_services& services) const {
    const auto& request = *request_;
    const auto& deferred = std::get<http_response_preparation::deferred_type>(preparation.state_);
    auto policy = deferred.policy_;
    auto recovery = deferred.recovery_;
    const auto* pending_step = deferred.pending_step_ ? &*deferred.pending_step_ : nullptr;
    http_buffered_compression_step pass{http_response_compression_status::not_applicable, true};
    for (;;) {
        buffered_response_recovery_step step;
        if (pending_step != nullptr) {
            step = *pending_step;
            pending_step = nullptr;
        } else {
            auto compression = pass.status_;
            if (pass.offload_) {
                compression = co_await compress_response_offloaded(*policy.selection(), response, services.worker(), services.stop_token());
            }
            step = recovery.advance(policy, request, response, compression);
        }
        if (step.action_ == buffered_response_recovery_action::ready) {
            co_return prepared_application_response{plan_buffered_http_response_write(request.known_method(), response), recovery.recovered()};
        }
        if (step.action_ == buffered_response_recovery_action::respond_error) {
            response = co_await effective_routes(routes).respond_error(request, *step.error_, effective_services(services));
        }
        pass = prepare_representation(request, policy, alternative_service_, cors_policy_, response, options, services.worker());
    }
}

}  // namespace ruvia::detail
