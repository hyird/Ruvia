#include "ruvia/context_dispatch.h"

#include <array>
#include <cstddef>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <asio/error.hpp>

#include "context/context_access.h"
#include "context/http_field_snapshot.h"
#include "context/http_request_admission.h"
#include "context/inline_storage.h"
#include "context/response_coding_policy.h"
#include "routing/route_table.h"
#include "ruvia/context.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http_header.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"
#include "ruvia/outbound_bytes.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"

namespace ruvia {

std::string context::url_for(std::string_view pattern, argument_list<std::string_view> values) const {
    if (runtime_services().routes() == nullptr) {
        throw std::logic_error("url_for requires a route table bound to this context");
    }
    return runtime_services().routes()->url_for(pattern, values.span());
}

namespace {

[[nodiscard]] task<void> respond_not_found_owned(context& owner) {
    auto response = co_await owner.response().invoke_not_found();
    owner.response().set(std::move(response));
}

}  // namespace

task<http_response> context_response::invoke_not_found() const {
    // Selected only here, on demand: every matched request carries the table,
    // and few of them ever ask for a not-found answer.
    const auto* routes = owner_->runtime_services().routes();
    const auto handler = routes == nullptr ? detail::http_not_found_handler_ref{nullptr} : routes->not_found_handler_for(owner_->request().path());
    if (handler != nullptr) {
        return owner_->operation_scope().attach(handler(*owner_));
    }
    return owner_->not_found_task();
}

task<void> context_response::respond_not_found() const {
    if (committed()) {
        throw std::logic_error("response is already committed");
    }
    return owner_->operation_scope().attach(respond_not_found_owned(*owner_));
}

task<http_response> buffered_context_response::invoke_not_found() const {
    return owner_->response().invoke_not_found();
}

task<http_response> stream_context_response::invoke_not_found() const {
    return owner_->response().invoke_not_found();
}

task<http_response> context::not_found_task() {
    co_return detail::make_route_not_found_response();
}

bool context::is_subrequest() const noexcept {
    return runtime_services().dispatch_depth() != 0;
}

namespace {

// Subrequest framing headers are owned by dispatch, as on the wire.
constexpr std::size_t max_subrequest_header_bytes = 64 * 1024;
}  // namespace

dispatch_response::dispatch_response(http_response&& response) noexcept :
    status_(response.status()),
    headers_(std::move(response).take_headers()) {}

std::optional<std::string_view> dispatch_response::header(std::string_view name) const& noexcept {
    return headers_.header(name);
}

task<dispatch_response> context::dispatch(dispatch_options options) & {
    if (!runtime_services().routes() || !worker().is_current()) {
        throw std::logic_error("dispatch requires a routed context on its owning worker");
    }
    if (runtime_services().dispatch_depth() >= 8) {
        throw std::logic_error("subrequest nesting limit exceeded");
    }
    const auto method_view = options.method_.view();
    const auto target_view = options.target_.view();
    if (!is_valid_http_method_token(method_view) || classify_http_method(method_view) == http_known_method::connect || !is_valid_http_origin_form_target(target_view, runtime_services().worker_policy().request_target_policy_)) {
        throw std::invalid_argument("dispatch requires a valid method and origin-form target");
    }
    if (options.body_.size() > runtime_services().worker_policy().max_decoded_body_bytes_) {
        throw std::invalid_argument("subrequest body exceeds the configured limit");
    }
    if (method_view.size() > max_subrequest_header_bytes || target_view.size() > max_subrequest_header_bytes - method_view.size()) {
        throw std::invalid_argument("subrequest headers exceed the configured limit");
    }
    // Freeze all borrowed slices before moving the body they may refer to.
    const auto field_limit = max_subrequest_header_bytes - method_view.size() - target_view.size();
    auto headers = detail::http_field_snapshot::subrequest(options.headers_.view(), field_limit);
    std::string method(method_view);
    std::string target(target_view);
    return operation_scope().attach(dispatch_task(std::move(method), std::move(target), std::move(options.body_), std::move(headers), {.timeout_ = options.timeout_, .stop_token_ = std::move(options.stop_token_)}));
}

task<dispatch_response> context::dispatch_task(std::string method, std::string target, outbound_bytes body, detail::http_field_snapshot headers, operation_options options) {
    const auto deadline = runtime_services().handler_deadline().constrained_by(options.timeout_);
    std::array<char, max_decimal_size> content_length_text;
    const auto parsed = [&] {
        const auto content_length = format_decimal(content_length_text, body.size());
        detail::inline_http_header_views<16> active_headers(2U + headers.view().size());
        active_headers.push_back(http_header_view("Host", "localhost"));
        for (const auto& header : headers.view()) {
            active_headers.push_back(header);
        }
        active_headers.push_back(http_header_view("Content-Length", content_length));
        // The parsed request stores its own descriptors but borrows the bytes.
        return make_http_request({
            .method_ = method,
            .target_ = target,
            .headers_ = active_headers.view(),
            .body_ = body.bytes(),
            .request_target_policy_ = runtime_services().worker_policy().request_target_policy_,
        });
    }();
    if (!parsed) {
        throw std::invalid_argument("invalid subrequest");
    }
    const auto& request = *parsed;
    const auto& routes = *runtime_services().routes();
    const auto resolution = routes.resolve(request);
    if (const auto* resolved = resolution.resolved()) {
        const auto& endpoint = resolved->route().endpoint();
        if (endpoint.buffered() == nullptr) {
            throw std::logic_error("dispatch requires a buffered route");
        }
    }
    const stop_group stop_owner{runtime_services().stop_token(), std::move(options.stop_token_)};
    const auto stop = stop_owner.token();
    if (stop.stop_requested()) {
        throw std::system_error(asio::error::operation_aborted);
    }
    // The parent request already passed the application rate limit and the
    // target-origin check of its connection.
    const detail::http_request_admission_policy policy{
        .max_buffered_body_bytes_ = runtime_services().worker_policy().max_decoded_body_bytes_,
        .apply_rate_limit_ = false,
        .verify_target_origin_ = false,
    };
    detail::http_response_tail tail(request, {}, runtime_services().cors().host());
    auto services = tail.bind_subrequest(runtime_services(), stop, deadline);
    http_response response;
    const detail::http_request_admission_input input{.resolution_ = resolution};
    co_await tail.dispatch_buffered(routes, input, policy, services, response);
    if (!services.handler_timed_out() && detail::http_response_needs_not_acceptable(tail.coding_policy(), request, response) && !response.status().is_error()) {
        // Finish constructing the error arguments before suspension so MSVC LTCG can tail-transfer.
        const auto recovery_services = tail.effective_services(services);
        auto recovery = tail.effective_routes(routes).respond_error(request, detail::http_not_acceptable_coding_error(), recovery_services);
        response = co_await std::move(recovery);
    }
    if (!services.finish_handler()) {
        response = detail::make_handler_timeout_response();
    }
    // The error handler answers the 406 with any response shape, so the file
    // check covers whichever response is final.
    if (response.has_segmented_body()) {
        throw std::logic_error("dispatch requires a buffered response");
    }
    services.cors().apply(response);
    const auto known_method = request.known_method();
    {
        const auto discarded_method = std::move(method);
        const auto discarded_target = std::move(target);
        const auto discarded_body = std::move(body);
        const auto discarded_headers = std::move(headers);
    }
    const auto response_status = response.status();
    auto response_body = !plan_http_response_body(known_method, response_status).body_suppressed() ? std::move(response).take_body() : std::string{};
    dispatch_response result(std::move(response));
    result.body_ = std::move(response_body);
    co_return result;
}

}  // namespace ruvia
