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
#include "ruvia/crypto.h"
#include "ruvia/detail/response_header_batch.h"
#include "ruvia/http_content_negotiation.h"
#include "ruvia/http_cookie.h"
#include "ruvia/http_header.h"
#include "ruvia/http_priority.h"
#include "ruvia/http_protocol.h"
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

[[nodiscard]] task<detail::error_handler_outcome> make_error_response_outcome_owned(context& context_value, http_error_value owned_info, http_response_headers extra_headers = {}) {
    detail::error_handler_outcome outcome;
    const auto* routes = detail::context_access::services(context_value).routes();
    const auto handler = routes == nullptr ? detail::http_error_handler_ref{nullptr} : routes->error_handler_for(context_value.request().path());
    if (handler != nullptr) {
        outcome = co_await detail::invoke_error_handler_outcome(context_value, owned_info.view(), handler);
    } else {
        outcome.response_ = detail::make_default_error_response(owned_info.view());
    }
    if (!outcome.handler_failed_) {
        if (!extra_headers.empty()) {
            detail::http_response_header_batch_access::apply_owned(outcome.response_, std::move(extra_headers));
        }
        if (!owned_info.accepted_codings().empty() && !outcome.response_.header("Accept-Encoding")) {
            outcome.response_.header("Accept-Encoding", owned_info.accepted_codings());
        }
        if (outcome.response_.status() == http_status::method_not_allowed && owned_info.has_allowed_methods() && !outcome.response_.header("Allow")) {
            outcome.response_.allow_methods(owned_info.allowed_methods(), owned_info.extension_methods());
        }
    }
    co_return outcome;
}

[[nodiscard]] task<http_response> make_error_response_owned(context& context_value, http_error_value owned_info, http_response_headers extra_headers = {}) {
    auto outcome = co_await make_error_response_outcome_owned(context_value, std::move(owned_info), std::move(extra_headers));
    co_return std::move(outcome.response_);
}

[[nodiscard]] task<bool> respond_error_owned_outcome(context& context_value, http_error_value owned_info) {
    auto outcome = co_await make_error_response_outcome_owned(context_value, std::move(owned_info));
    context_value.respond(std::move(outcome.response_));
    co_return !outcome.handler_failed_;
}

[[nodiscard]] task<void> respond_error_owned(context& context_value, http_error_value owned_info, http_response_headers extra_headers) {
    auto outcome = co_await make_error_response_outcome_owned(context_value, std::move(owned_info), std::move(extra_headers));
    context_value.respond(std::move(outcome.response_));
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
    if (target_ == target_type::policy) {
        return owner_->response_state().policy().edit();
    }
    auto* response = owner_->response_state().final();
    if (response == nullptr) {
        throw std::logic_error("no selected response to edit");
    }
    return *response;
}

void context_response_editor::status(http_status_code status_code) {
    target().status(status_code);
    if (target_ == target_type::policy) {
        owner_->response_state().policy_status(status_code);
    }
}

bool context::committed() const noexcept {
    return response_output().committed();
}

void context_response_editor::remove_header(std::string_view name) {
    target().remove_header(name);
}

void context_response_editor::header(std::string_view name, std::string_view value, http_response_header_mode mode) {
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

const http_response* context::response() const& noexcept {
    return response_state().final();
}

bool context::has_response() const noexcept {
    return response_state().final() != nullptr;
}

void context::respond(http_response&& response) & {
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

template <typename host_type>
context& request_exchange<host_type>::exchange() noexcept {
    return static_cast<host_type&>(*this).exchange_context();
}

template <typename host_type>
const context& request_exchange<host_type>::exchange() const noexcept {
    return static_cast<const host_type&>(*this).exchange_context();
}

template <typename host_type>
http_response request_exchange<host_type>::response_body(response_options options) const {
    return detail::make_response(options);
}

template <typename host_type>
http_response request_exchange<host_type>::response_body(outbound_bytes body, response_options options) const {
    auto response = detail::make_response(options);
    response.body(std::move(body));
    return response;
}

template <typename host_type>
http_response request_exchange<host_type>::response_body(static_text body, response_options options) const {
    auto response = detail::make_response(options);
    response.static_body(body);
    return response;
}

template <typename host_type>
http_response request_exchange<host_type>::text(outbound_bytes body, response_options options) const {
    auto response = detail::make_response(options, http_content_type::text_plain_utf8);
    response.body(std::move(body));
    return response;
}

template <typename host_type>
http_response request_exchange<host_type>::text(static_text body, response_options options) const {
    auto response = detail::make_response(options, http_content_type::text_plain_utf8);
    response.static_body(body);
    return response;
}

template <typename host_type>
context_response_editor request_exchange<host_type>::response_overrides() & noexcept {
    return context_response_editor(exchange(), context_response_editor::target_type::policy);
}

template <typename host_type>
response_send_progress stream_response_access<host_type>::send_progress() const noexcept {
    const auto* channel = static_cast<const host_type&>(*this).exchange_context().response_output().response_stream();
    return channel ? channel->send_progress() : response_send_progress{};
}

template <typename host_type>
task<response_send_result> stream_response_access<host_type>::send(http_response&& response, operation_options operation) & {
    auto& context_value = static_cast<host_type&>(*this).exchange_context();
    return context_value.stage_stream_head({}).send(std::move(response), std::move(operation));
}

template <typename host_type>
task<response_send_result> stream_response_access<host_type>::send_file(file_response_options options, response_options head, operation_options operation) & {
    auto& context_value = static_cast<host_type&>(*this).exchange_context();
    return context_value.stage_stream_head({}).send(detail::context_access::file(context_value, options, head), std::move(operation));
}

template <typename host_type>
response_stream_head stream_response_access<host_type>::stream(response_options head) & {
    auto& context_value = static_cast<host_type&>(*this).exchange_context();
    return response_stream_head(context_value.stage_stream_head(head));
}

template <typename host_type>
response_stream_head stream_response_access<host_type>::stream_text(response_options head) & {
    auto& context_value = static_cast<host_type&>(*this).exchange_context();
    auto& channel = context_value.stage_stream_head(head);
    detail::http_response_header_batch_access::set_plain_text(context_value.response_state().stream_head());
    return response_stream_head(channel);
}

template <typename host_type>
sse_head stream_response_access<host_type>::stream_sse(response_options head) & {
    if (detail::response_options_carry_header(head, "Content-Type")) {
        throw std::invalid_argument("stream_sse() owns the Content-Type field");
    }
    auto& context_value = static_cast<host_type&>(*this).exchange_context();
    auto& channel = context_value.stage_stream_head(head);
    auto& staged = context_value.response_state().stream_head();
    staged.header("Content-Type", sse_media_type);
    if (!staged.header("Cache-Control")) {
        staged.header("Cache-Control", "no-cache");
    }
    return sse_head(channel);
}

template <typename host_type>
http_response request_exchange<host_type>::json_serialized(std::string&& body, const response_options& options) {
    return make_owned_json_response(std::move(body), options);
}

template <typename host_type>
http_response request_exchange<host_type>::json_raw(outbound_bytes body, response_options options) const {
    return make_owned_json_response(std::move(body), options);
}

template <typename host_type>
http_response request_exchange<host_type>::json_raw(static_text body, response_options options) const {
    return make_static_json_response(body, options);
}

template <typename host_type>
http_response request_exchange<host_type>::html(outbound_bytes body, response_options options) const {
    auto response = detail::make_response(options, http_content_type::text_html_utf8);
    response.body(std::move(body));
    return response;
}

template <typename host_type>
http_response request_exchange<host_type>::html(static_text body, response_options options) const {
    auto response = detail::make_response(options, http_content_type::text_html_utf8);
    response.static_body(body);
    return response;
}

// The cold task joins the host's request scope, which discards it unstarted.
template <typename host_type>
task<http_response> request_exchange<host_type>::file(file_response_options options, response_options head) & {
    return static_cast<host_type&>(*this).operation_scope().attach(detail::context_access::file(exchange(), options, head));
}

template <typename host_type>
task<http_response> request_exchange<host_type>::static_file(const static_root_snapshot& root, static_file_response_options options, response_options head) & {
    return static_cast<host_type&>(*this).operation_scope().attach(detail::context_access::static_file(exchange(), root, options, head));
}

template <typename host_type>
http_response request_exchange<host_type>::error_response(http_error_view info, response_options extra) const {
    validate_error_response_options(extra);
    auto response = detail::make_default_error_response(info);
    apply_response_options(response, extra);
    return response;
}

template <typename host_type>
http_response request_exchange<host_type>::error_response(http_status_code status, response_options extra) const {
    return error_response(http_error_view{.status_ = status}, extra);
}

template <typename host_type>
task<http_response> request_exchange<host_type>::invoke_error(http_error_view info, response_options extra) & {
    auto& context_value = exchange();
    validate_error_response_options(extra);
    return static_cast<host_type&>(*this).operation_scope().attach(make_error_response_owned(context_value, info.to_owned(), detail::make_response(extra).take_headers()));
}

template <typename host_type>
task<http_response> request_exchange<host_type>::invoke_error(http_status_code status, response_options extra) & {
    return invoke_error(http_error_view{.status_ = status}, extra);
}

template <typename host_type>
task<void> request_exchange<host_type>::respond_error(http_error_view info, response_options extra) & {
    auto& context_value = exchange();
    validate_error_response_options(extra);
    if (context_value.committed()) {
        throw std::logic_error("response is already committed");
    }
    return static_cast<host_type&>(*this).operation_scope().attach(respond_error_owned(context_value, info.to_owned(), detail::make_response(extra).take_headers()));
}

template <typename host_type>
task<void> request_exchange<host_type>::respond_error(http_status_code status, response_options extra) & {
    return respond_error(http_error_view{.status_ = status}, extra);
}

task<http_response> detail::context_access::make_error_response(context& context_value, http_error_view info) {
    return make_error_response_owned(context_value, info.to_owned());
}

task<void> detail::context_access::respond_error(context& context_value, http_error_view info, response_options extra) {
    return context_value.respond_error(info, extra);
}

task<bool> detail::context_access::respond_error_outcome(context& context_value, http_error_view info) {
    if (context_value.committed()) {
        throw std::logic_error("response is already committed");
    }
    return context_value.operation_scope().attach(respond_error_owned_outcome(context_value, info.to_owned()));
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
    if (channel == nullptr || channel->committed()) {
        throw std::logic_error("response stream head is unavailable");
    }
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
    response.header("Priority", std::string_view(value.data(), *encoded));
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

template <typename host_type>
http_response request_exchange<host_type>::redirect(redirect_response_options options, response_options extra) const {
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
    auto response = detail::make_response(extra);
    response.status(status_code);
    std::string encoded_location;
    response.header("Location", percent_encode_uri_reference(location, encoded_location));
    return response;
}

namespace {

void require_probe_status(const response_options& extra) {
    if (extra.status_) {
        throw std::invalid_argument("health and readiness responses own their status");
    }
}

}  // namespace

http_response make_health_response(response_options extra) {
    require_probe_status(extra);
    return make_static_json_response(static_text{R"({"status":"ok"})"}, extra);
}

http_response make_readiness_response(readiness_response_options options, response_options extra) {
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
        auto response = make_static_json_response(static_text{R"({"status":"not_ready"})"}, extra);
        response.status(http_status::service_unavailable);
        return response;
    }

    static constexpr std::string_view prefix = R"({"status":"not_ready","reason":)";
    std::string body;
    body.reserve(prefix.size() + json_string_size_hint(reason) + 1U);
    body.append(prefix);
    append_json_string(body, reason);
    body.push_back('}');
    auto response = make_owned_json_response(std::move(body), extra);
    response.status(http_status::service_unavailable);
    return response;
}

template <typename host_type>
bool request_exchange<host_type>::advertise_origins(argument_list<std::string_view> origins) {
    auto& services = exchange().runtime_services();
    if (services.io().connection_advertisements() == nullptr || connection().tls() == nullptr) {
        return false;
    }
    return services.io().connection_advertisements()->advertise_origins(origins.span());
}

template <typename host_type>
bool request_exchange<host_type>::advertise_alternative_service(std::string_view value) {
    auto& services = exchange().runtime_services();
    if (services.io().connection_advertisements() == nullptr) {
        return false;
    }
    return services.io().connection_advertisements()->advertise_alternative_service(value);
}

template <typename host_type>
bool request_exchange<host_type>::push(http_request_head_view request) {
    auto& services = exchange().runtime_services();
    if (services.io().push_output() == nullptr) {
        return false;
    }
    return services.io().push_output()->push(request);
}

template <typename host_type>
task<void> request_exchange<host_type>::inform(const http_interim_response_head& response, operation_options operation) & {
    auto& context_value = exchange();
    if (context_value.runtime_services().io().interim_output() == nullptr) {
        throw std::logic_error("this dispatch has no transport response output");
    }
    return context_value.runtime_services().io().interim_output()->inform(response, std::move(operation), context_value);
}

template <typename host_type>
const connection_info& request_exchange<host_type>::connection() const& noexcept {
    return exchange().runtime_services().get_connection_info();
}

template <typename host_type>
std::shared_ptr<void> request_exchange<host_type>::connection_state() const noexcept {
    return exchange().runtime_services().connection_state();
}

template <typename host_type>
void request_exchange<host_type>::abort_connection() noexcept {
    exchange().runtime_services().abort_connection();
}

template <typename host_type>
bool request_exchange<host_type>::early_data() const noexcept {
    return exchange().runtime_services().early_data();
}

template <typename host_type>
const worker_ref& request_exchange<host_type>::worker() const& noexcept {
    return exchange().runtime_services().worker();
}

template <typename host_type>
ruvia::stop_token request_exchange<host_type>::stop_token() const noexcept {
    return exchange().runtime_services().stop_token();
}

template <typename host_type>
ruvia::stop_token request_exchange<host_type>::worker_stop_token() const noexcept {
    return exchange().runtime_services().worker_stop_token();
}

template <typename host_type>
const http_header_block& request_exchange<host_type>::trailers() const& noexcept {
    if (const auto* trailers = exchange().runtime_services().io().request_trailers()) {
        return trailers->fields();
    }
    static const http_header_block empty;
    return empty;
}

template <typename host_type>
std::optional<std::string_view> request_exchange<host_type>::trailer(std::string_view name) const& noexcept {
    const auto* trailers = exchange().runtime_services().io().request_trailers();
    return trailers != nullptr ? trailers->field(name) : std::nullopt;
}

template <typename host_type>
http_unique_field_lookup request_exchange<host_type>::unique_trailer(std::string_view name) const& noexcept {
    http_unique_field_lookup result;
    for (const auto field : trailers()) {
        if (http_ascii_equals_ignore_case(field.name(), name)) {
            result.add_occurrence(field.value());
            if (result.status_ == unique_lookup_status::repeated) {
                break;
            }
        }
    }
    return result;
}

template <typename host_type>
multipart_reader request_exchange<host_type>::multipart_stream() & {
    return detail::make_request_multipart_reader(detail::context_access::request(exchange()), static_cast<host_type&>(*this).body_stream());
}

template class request_exchange<context>;
template class request_exchange<request_stream>;
template class stream_response_access<stream_context>;
template class stream_response_access<request_stream>;

}  // namespace ruvia
