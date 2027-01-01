#include <array>
#include <cstddef>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include "context/context_access.h"
#include "context/context_services.h"
#include "context/inline_storage.h"
#include "routing/route_table.h"
#include "ruvia/connection_info.h"
#include "ruvia/context.h"
#include "ruvia/cookie_signing.h"
#include "ruvia/crypto.h"
#include "ruvia/detail/response_header_batch.h"
#include "ruvia/http_content_negotiation.h"
#include "ruvia/http_cookie.h"
#include "ruvia/http_header.h"
#include "ruvia/http_priority.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_proxy_forwarding.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_response.h"
#include "ruvia/json_codec.h"
#include "ruvia/lane_lease.h"
#include "ruvia/request_stream.h"
#include "ruvia/streaming.h"
#include "ruvia/url_encoding.h"

namespace ruvia {

namespace {

void apply_response_options(http_response& response, const response_options& options, std::optional<http_content_type> default_type = std::nullopt);

constexpr std::string_view sse_media_type = "text/event-stream";

[[nodiscard]] http_response make_owned_json_response(outbound_bytes&& body, const response_options& options) {
    auto response = detail::make_response(options, http_content_type::application_json);
    response.body(std::move(body));
    return response;
}

[[nodiscard]] http_response make_static_json_response(static_text body, const response_options& options) {
    auto response = detail::make_response(options, http_content_type::application_json);
    response.static_body(body);
    return response;
}

void validate_error_response_options(const response_options& extra) {
    if (extra.status_) {
        throw std::invalid_argument("error() takes its status from the error info");
    }
    if (detail::response_options_carry_header(extra, "Content-Type")) {
        throw std::invalid_argument("error() owns the Content-Type field");
    }
}

[[nodiscard]] task<http_response> render_error(detail::response_builder builder, http_error_value info, http_response_headers extra) {
    detail::error_handler_outcome outcome;
    if (const auto handler = builder.error_handler()) {
        outcome = co_await detail::invoke_error_handler_outcome(builder.context_, info.view(), handler);
    } else {
        outcome.response_ = detail::make_default_error_response(info.view());
    }
    // A nested handler failure owns its representation and all its metadata.
    if (!outcome.handler_failed_ && !extra.empty()) {
        detail::http_response_header_batch_access::apply_owned(outcome.response_, std::move(extra));
    }
    co_return std::move(outcome.response_);
}

[[nodiscard]] task<void> select_response(context_response target, task<http_response> rendering) {
    // The facet is a value, not a borrowed temporary. Selection after a
    // suspension has exactly the same authority as a synchronous set().
    target.set(co_await std::move(rendering));
}

[[nodiscard]] task<http_response> render_not_found(context& value, const detail::route_table* routes) {
    // Invoke user code inside the scoped task. Its result may already be
    // scoped (e.g. a handler returning response().file() directly).
    if (routes != nullptr) {
        if (const auto handler = routes->not_found_handler_for(value.request().path())) {
            co_return co_await handler(value);
        }
    }
    co_return detail::make_route_not_found_response();
}

}  // namespace

void detail::response_header_policy::overlay(std::shared_ptr<const http_response> snapshot) {
    if (snapshot->headers().empty()) {
        return;
    }
    if (!snapshot_ && !local_) {
        snapshot_ = std::move(snapshot);
        return;
    }
    // Within a layer even raw Set-Cookie replaces by field name. The scoped
    // cookie merge belongs to delivery, not to middleware registration order.
    auto& target = edit();
    for (const auto& field : snapshot->headers()) {
        target.header(field.name(), field.value());
    }
}

http_response& detail::response_header_policy::ensure_local() {
    if (!local_) {
        local_ = std::make_unique<http_response>();
    }
    return *local_;
}

http_response& detail::response_header_policy::edit() {
    auto& response = ensure_local();
    if (snapshot_) {
        commit(snapshot_->headers().clone());
    }
    return response;
}

http_response_headers detail::response_header_policy::stage(std::size_t additional_headers) {
    auto& response = ensure_local();
    return (snapshot_ ? *snapshot_ : response).headers().clone(additional_headers);
}

void detail::response_header_policy::commit(http_response_headers&& staged) noexcept {
    local_->commit_headers(std::move(staged));
    snapshot_.reset();
}

http_response& context_response_editor::target() const {
    if (owner_->response_output().committed()) {
        throw std::logic_error("response metadata is already committed");
    }
    auto* response = owner_->response_state().final();
    if (response == nullptr) {
        throw std::logic_error("no selected response to edit");
    }
    return *response;
}

void context_response_editor::status(http_status_code status_code) {
    target().status(status_code);
}

void context_response_editor::remove_header(std::string_view name) {
    target().remove_header(name);
}

void context_response_editor::header(std::string_view name, std::string_view value, http_response_header_mode mode) {
    target().header(name, value, mode);
}

http_response& context_response_overrides::target() const {
    if (owner_->response_output().committed()) {
        throw std::logic_error("response metadata is already committed");
    }
    return owner_->response_state().policy().edit();
}

void context_response_overrides::remove_header(std::string_view name) {
    target().remove_header(name);
}

void context_response_overrides::header(std::string_view name, std::string_view value, http_response_header_mode mode) {
    target().header(name, value, mode);
}

void context::store_response(http_response&& response) {
    if (response_output().committed()) {
        throw std::logic_error("response is already committed");
    }
    if (&response == response_state().final()) {
        return;
    }
    response_state().finalize(std::move(response));
}

detail::context_response_output& context::response_output() noexcept {
    return runtime_services().response_output();
}

const detail::context_response_output& context::response_output() const noexcept {
    return runtime_services().response_output();
}

detail::context_response_state& context::response_state() noexcept {
    return request_storage_.response_state_;
}

const detail::context_response_state& context::response_state() const noexcept {
    return request_storage_.response_state_;
}

bool context::has_response() const noexcept {
    return response_state().final() != nullptr;
}

void context::set_response_checked(http_response&& response) {
    if (auto* channel = response_output().response_stream()) {
        auto lease = acquire_lane(detail::streaming_access::output_lane(*channel), "response stream output operation is already in progress");
        store_response(std::move(response));
        return;
    }
    store_response(std::move(response));
}

bool detail::context_response_output::committed() const noexcept {
    if (std::holds_alternative<buffered>(value_)) {
        return false;
    }
    auto* writer = response_stream();
    return writer == nullptr || writer->committed();
}

http_response response::body(response_options options) {
    return detail::make_response(options);
}

http_response response::body(outbound_bytes content, response_options options) {
    auto result = detail::make_response(options);
    result.body(std::move(content));
    return result;
}

http_response response::body(static_text content, response_options options) {
    auto result = detail::make_response(options);
    result.static_body(content);
    return result;
}

http_response response::text(outbound_bytes content, response_options options) {
    auto result = detail::make_response(options, http_content_type::text_plain_utf8);
    result.body(std::move(content));
    return result;
}

http_response response::text(static_text content, response_options options) {
    auto result = detail::make_response(options, http_content_type::text_plain_utf8);
    result.static_body(content);
    return result;
}

http_response response::json_serialized(std::string&& body_text, const response_options& options) {
    return make_owned_json_response(std::move(body_text), options);
}

http_response response::json_raw(outbound_bytes content, response_options options) {
    return make_owned_json_response(std::move(content), options);
}

http_response response::json_raw(static_text content, response_options options) {
    return make_static_json_response(content, options);
}

http_response response::html(outbound_bytes content, response_options options) {
    auto result = detail::make_response(options, http_content_type::text_html_utf8);
    result.body(std::move(content));
    return result;
}

http_response response::html(static_text content, response_options options) {
    auto result = detail::make_response(options, http_content_type::text_html_utf8);
    result.static_body(content);
    return result;
}

http_response response::error(http_error_view info, response_options extra) {
    validate_error_response_options(extra);
    auto result = detail::make_default_error_response(info);
    apply_response_options(result, extra);
    return result;
}

http_response response::error(http_status_code status, response_options extra) {
    return error(http_error_view{.status_ = status}, extra);
}

detail::response_builder::response_builder(context& value) noexcept :
    context_(value),
    routes_(context_access::services(value).request_stream() ? nullptr : context_access::services(value).routes()) {}

detail::response_builder::response_builder(request_stream& stream) noexcept :
    context_(detail::exchange_context(stream.context_)),
    routes_(nullptr) {}

detail::http_error_handler_ref detail::response_builder::error_handler() const noexcept {
    return routes_ == nullptr ? http_error_handler_ref{nullptr} : routes_->error_handler_for(context_.request().path());
}

task<http_response> detail::response_builder::error(http_error_view info, response_options extra) const {
    if (is_default_response_options(extra)) {
        return render_error(*this, info.to_owned(), {});
    }
    validate_error_response_options(extra);
    return render_error(*this, info.to_owned(), detail::make_response(extra).take_headers());
}

void detail::validate_response_stream_status(const http_request& request, http_status_code status) {
    if (request.known_method() == http_known_method::connect && status.is_successful()) {
        throw std::logic_error("a 2xx response to CONNECT establishes the tunnel; use accept_tunnel()");
    }
    if (status == http_status::switching_protocols) {
        throw std::logic_error("a 101 response requires accept_tunnel() or accept_websocket()");
    }
}

void context_response::set(http_response&& response_value) const {
    owner_->set_response_checked(std::move(response_value));
}

const http_response* context_response::current() const noexcept {
    return owner_->response_state().final();
}

bool context_response::committed() const noexcept {
    return owner_->response_output().committed();
}

task<http_response> context_response::file(file_response_options options, response_options head) const {
    return owner_->operation_scope().attach(detail::response_builder(*owner_).file(options, head));
}

task<http_response> context_response::static_file(const static_root_snapshot& root, static_file_response_options options, response_options head) const {
    return owner_->operation_scope().attach(detail::response_builder(*owner_).static_file(root, options, head));
}

task<http_response> context_response::invoke_error(http_error_view info, response_options extra) const {
    return owner_->operation_scope().attach(detail::response_builder(*owner_).error(info, extra));
}

task<void> context_response::respond_error(http_error_view info, response_options extra) const {
    if (committed()) {
        throw std::logic_error("response is already committed");
    }
    return owner_->operation_scope().attach(select_response(*this, detail::response_builder(*owner_).error(info, extra)));
}

task<http_response> context_response::invoke_not_found() const {
    return owner_->operation_scope().attach(render_not_found(*owner_, owner_->runtime_services().routes()));
}

task<void> context_response::respond_not_found() const {
    if (committed()) {
        throw std::logic_error("response is already committed");
    }
    return owner_->operation_scope().attach(select_response(*this, render_not_found(*owner_, owner_->runtime_services().routes())));
}

task<http_response> buffered_context_response::file(file_response_options options, response_options head) const {
    return owner_->response().file(options, head);
}

task<http_response> buffered_context_response::static_file(const static_root_snapshot& root, static_file_response_options options, response_options head) const {
    return owner_->response().static_file(root, options, head);
}

task<http_response> buffered_context_response::invoke_error(http_error_view info, response_options extra) const {
    return owner_->response().invoke_error(info, extra);
}

task<http_response> buffered_context_response::invoke_error(http_status_code status, response_options extra) const {
    return owner_->response().invoke_error(status, extra);
}

task<http_response> buffered_context_response::invoke_not_found() const {
    return owner_->response().invoke_not_found();
}

bool stream_context_response::committed() const noexcept {
    return owner_->response().committed();
}

task<http_response> stream_context_response::file(file_response_options options, response_options head) const {
    return owner_->response().file(options, head);
}

task<http_response> stream_context_response::static_file(const static_root_snapshot& root, static_file_response_options options, response_options head) const {
    return owner_->response().static_file(root, options, head);
}

task<http_response> stream_context_response::invoke_error(http_error_view info, response_options extra) const {
    return owner_->response().invoke_error(info, extra);
}

task<http_response> stream_context_response::invoke_error(http_status_code status, response_options extra) const {
    return owner_->response().invoke_error(status, extra);
}

task<http_response> stream_context_response::invoke_not_found() const {
    return owner_->response().invoke_not_found();
}

response_send_progress stream_context_response::send_progress() const noexcept {
    const auto* channel = owner_->response_output().response_stream();
    return channel ? channel->send_progress() : response_send_progress{};
}

task<response_send_result> stream_context_response::send(http_response&& response_value, operation_options operation) const {
    return owner_->stage_stream_head({}).send(std::move(response_value), std::move(operation));
}

task<response_send_result> stream_context_response::send_file(file_response_options options, response_options head, operation_options operation) const {
    return owner_->stage_stream_head({}).send(detail::response_builder(*owner_).file(options, head), std::move(operation));
}

task<response_send_result> stream_context_response::send_static_file(const static_root_snapshot& root, static_file_response_options options, response_options head, operation_options operation) const {
    return owner_->stage_stream_head({}).send(detail::response_builder(*owner_).static_file(root, options, head), std::move(operation));
}

response_stream_head stream_context_response::stream(response_options head) const {
    return response_stream_head(owner_->stage_stream_head(head));
}

response_stream_head stream_context_response::stream_text(response_options head) const {
    auto& channel = owner_->stage_stream_head(head);
    detail::http_response_header_batch_access::set_plain_text(owner_->response_state().stream_head());
    return response_stream_head(channel);
}

sse_head stream_context_response::stream_sse(response_options head) const {
    if (detail::response_options_carry_header(head, "Content-Type")) {
        throw std::invalid_argument("stream_sse() owns the Content-Type field");
    }
    auto& channel = owner_->stage_stream_head(head);
    auto& staged = owner_->response_state().stream_head();
    staged.header("Content-Type", sse_media_type);
    if (!staged.header("Cache-Control")) {
        staged.header("Cache-Control", "no-cache");
    }
    return sse_head(channel);
}

http_response context::streaming_head() {
    auto response = response_state().take_stream_head();
    response_state().apply_policy(response);
    return response;
}

http_response& context::stream_head() {
    if (response_output().committed()) {
        throw std::logic_error("response headers are already committed");
    }
    return response_state().stream_head();
}

// Two phases: the candidate is built (and validated) first, so a failure
// leaves the staged head untouched.
detail::response_stream_channel& context::stage_stream_head(const response_options& head) {
    auto* channel = response_output().response_stream();
    if (channel == nullptr) {
        throw std::logic_error("response stream head is unavailable");
    }
    channel->require_unselected();
    if (!detail::is_default_response_options(head)) {
        auto candidate = detail::make_response(head);
        auto& staged = response_state().stream_head();
        if (!candidate.headers().empty()) {
            detail::http_response_header_batch_access::apply_owned(staged, std::move(candidate).take_headers());
        }
        if (head.status_) {
            staged.status(*head.status_);
        }
    }
    return *channel;
}

task<void> detail::context_access::prepare_stream_commit(context& context_value) {
    services(context_value).require_handler_time();
    if (context_access::has_response(context_value)) {
        throw std::logic_error("a complete response is already selected");
    }
    if (!context_access::try_before_commit_sync(context_value)) {
        co_await context_access::run_before_commit(context_value);
        services(context_value).require_handler_time();
    }
}

namespace {

// secret_ selects the signed value context_request::signed_cookie() verifies.
void write_cookie(http_response& response, const set_cookie_options& options) {
    const auto name = options.name_.view();
    const auto value = options.value_.view();
    if (!options.secret_.has_value()) {
        const set_cookie_plan plan(name, value, options.attributes_);
        response.set_cookie(plan);
        return;
    }
    const auto secret = options.secret_->view();
    const auto prefix = options.attributes_.prefix_ ? std::string_view(ruvia::http_cookie_prefix_text(*options.attributes_.prefix_)) : std::string_view{};
    const detail::inline_text_concat<128> wire_name({prefix, name});
    std::array<char, cookie_signature_size> signature;
    write_cookie_signature(signature, secret, wire_name.view(), value);
    const detail::inline_text_concat<256> signed_value({value, ".", std::string_view(signature.data(), signature.size())});
    const set_cookie_plan plan(name, signed_value.view(), options.attributes_);
    response.set_cookie(plan);
}

void write_priority(http_response& response, http_priority_fields fields_value) {
    std::array<char, 12> value{};
    const auto encoded = encode_http_priority(value, fields_value);
    if (!encoded) {
        throw std::invalid_argument("invalid HTTP priority parameters");
    }
    if (*encoded == 0) {
        // RFC 9651 §3.2 represents an empty Dictionary by omitting the field.
        response.remove_header("Priority");
    } else {
        response.header("Priority", std::string_view(value.data(), *encoded));
    }
}

[[nodiscard]] bool redirect_location_contains_line_break(std::string_view location) noexcept {
    for (const char ch : location) {
        if (ch == '\r' || ch == '\n') {
            return true;
        }
    }
    return false;
}

// RFC 3986 section 3.2 authority of an absolute or network-path reference:
// it follows "//" and ends at the first "/", "?" or "#". Browsers treat "\" as
// a path separator for http(s) (WHATWG URL), so a percent-encoded "\" inside
// the authority would move the host the browser contacts, e.g.
// "http://good.example\@evil.example/".
[[nodiscard]] bool redirect_authority_contains_backslash(std::string_view location) noexcept {
    std::size_t start = 0;
    if (!location.starts_with("//")) {
        const auto colon = location.find(':');
        if (colon == std::string_view::npos || colon == 0 || location.substr(colon + 1, 2) != "//") {
            return false;
        }
        for (std::size_t index = 0; index < colon; ++index) {
            const char ch = location[index];
            const bool alpha = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
            if (!alpha && (index == 0 || !((ch >= '0' && ch <= '9') || ch == '+' || ch == '-' || ch == '.'))) {
                return false;
            }
        }
        start = colon + 1;
    }
    const auto authority = location.substr(start + 2);
    return authority.substr(0, authority.find_first_of("/?#")).find('\\') != std::string_view::npos;
}

void apply_response_options(http_response& response, const response_options& options, std::optional<http_content_type> default_type) {
    if (options.status_) {
        response.status(*options.status_);
    }
    if (!options.forwarded_headers_.empty()) {
        for (const auto& field : options.forwarded_headers_) {
            if (is_http_hop_by_hop_field_name(field.name())) {
                throw std::invalid_argument("forwarded response options require end-to-end fields");
            }
        }
        response.commit_headers(detail::http_response_header_batch_access::forwarded_fields(response.headers(), options.forwarded_headers_.view()));
    }
    if (!options.headers_.empty()) {
        const auto defaults = static_cast<std::size_t>(default_type.has_value()) + static_cast<std::size_t>(default_type == http_content_type::text_plain_utf8);
        detail::http_response_header_batch_access::apply_fields(response, options.headers_.view(), defaults + static_cast<std::size_t>(options.priority_.has_value()));
    }
    for (const auto& cookie : options.cookies_) {
        write_cookie(response, cookie);
    }
    if (options.priority_) {
        write_priority(response, *options.priority_);
    }
    if (default_type == http_content_type::text_plain_utf8) {
        detail::http_response_header_batch_access::set_plain_text(response);
    } else if (default_type) {
        detail::http_response_header_batch_access::set_content_type(response, *default_type);
    }
}

}  // namespace

http_response detail::make_response(const response_options& options, std::optional<http_content_type> default_type) {
    http_response response;
    apply_response_options(response, options, default_type);
    return response;
}

void context_response_editor::set_cookie(set_cookie_options options) {
    write_cookie(target(), options);
}

void context_response_editor::priority(http_priority_fields fields_value) {
    write_priority(target(), fields_value);
}

void context_response_overrides::set_cookie(set_cookie_options options) {
    write_cookie(target(), options);
}

void context_response_overrides::priority(http_priority_fields fields_value) {
    write_priority(target(), fields_value);
}

http_response response::redirect(redirect_response_options options, response_options extra) {
    const auto location = options.location_.view();
    const auto status_code = options.status_;
    if (!is_http_redirect_status(status_code)) {
        throw std::invalid_argument("redirect status must be 301, 302, 303, 307, or 308");
    }
    if (redirect_location_contains_line_break(location)) {
        throw std::invalid_argument("redirect location must not contain CR or LF");
    }
    if (redirect_authority_contains_backslash(location)) {
        throw std::invalid_argument("redirect location authority must not contain a backslash");
    }
    if (extra.status_) {
        throw std::invalid_argument("redirect() takes its status from redirect_response_options");
    }
    if (detail::response_options_carry_header(extra, "Location")) {
        throw std::invalid_argument("redirect() owns the Location field");
    }
    auto result = detail::make_response(extra);
    result.status(status_code);
    std::string encoded_location;
    result.header("Location", percent_encode_uri_reference(location, encoded_location));
    return result;
}

namespace {

void require_probe_status(const response_options& extra) {
    if (extra.status_) {
        throw std::invalid_argument("health and readiness responses own their status");
    }
}

}  // namespace

http_response response::health(response_options extra) {
    require_probe_status(extra);
    return make_static_json_response(static_text{R"({"status":"ok"})"}, extra);
}

http_response response::readiness(readiness_response_options options, response_options extra) {
    require_probe_status(extra);
    switch (options.state_) {
        case readiness_state::ready:
            return make_static_json_response(static_text{R"({"status":"ready"})"}, extra);
        case readiness_state::unavailable:
            break;
        default:
            throw std::invalid_argument("readiness state is invalid");
    }

    const auto reason = options.unavailable_reason_.view();
    if (reason.empty()) {
        auto result = make_static_json_response(static_text{R"({"status":"not_ready"})"}, extra);
        result.status(http_status::service_unavailable);
        return result;
    }

    static constexpr std::string_view prefix = R"({"status":"not_ready","reason":)";
    std::string body_text;
    body_text.reserve(prefix.size() + json_string_size_hint(reason) + 1U);
    body_text.append(prefix);
    append_json_string(body_text, reason);
    body_text.push_back('}');
    auto result = make_owned_json_response(std::move(body_text), extra);
    result.status(http_status::service_unavailable);
    return result;
}

const connection_info& context_transport::connection() const noexcept {
    return owner_->runtime_services().get_connection_info();
}

std::shared_ptr<void> context_transport::connection_state() const noexcept {
    return owner_->runtime_services().connection_state();
}

bool context_transport::early_data() const noexcept {
    return owner_->runtime_services().early_data();
}

void context_transport::abort() const noexcept {
    owner_->runtime_services().abort_connection();
}

bool http_context_transport::advertise_origins(argument_list<std::string_view> origins) const {
    auto& services = owner_->runtime_services();
    if (services.io().connection_advertisements() == nullptr || connection().tls() == nullptr) {
        return false;
    }
    return services.io().connection_advertisements()->advertise_origins(origins.span());
}

bool http_context_transport::advertise_alternative_service(std::string_view value) const {
    auto& services = owner_->runtime_services();
    if (services.io().connection_advertisements() == nullptr) {
        return false;
    }
    return services.io().connection_advertisements()->advertise_alternative_service(value);
}

bool http_context_transport::push(http_request_head_view request) const {
    auto& services = owner_->runtime_services();
    if (services.io().push_output() == nullptr) {
        return false;
    }
    return services.io().push_output()->push(request);
}

task<void> http_context_transport::inform(const http_interim_response_head& response_head, operation_options operation) const {
    if (owner_->runtime_services().io().interim_output() == nullptr) {
        throw std::logic_error("this dispatch has no transport response output");
    }
    return owner_->runtime_services().io().interim_output()->inform(response_head, std::move(operation), *owner_);
}

void http_context_transport::reset_stream() const {
    owner_->runtime_services().reset_request({});
}

void http_context_transport::reset_stream(http2_error_code error) const {
    if (owner_->request().protocol_version() != http_protocol_version::http2) {
        throw std::invalid_argument("HTTP/2 reset code requires HTTP/2");
    }
    owner_->runtime_services().reset_request(error);
}

void http_context_transport::reset_stream(http3_error_code error) const {
    if (owner_->request().protocol_version() != http_protocol_version::http3) {
        throw std::invalid_argument("HTTP/3 reset code requires HTTP/3");
    }
    owner_->runtime_services().reset_request(error);
}

}  // namespace ruvia
