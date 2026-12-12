#include "ruvia/context.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <exception>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <asio/error.hpp>

#include "connection_lifecycle.h"
#include "context_access.h"
#include "http_request_admission.h"
#include "inline_storage.h"
#include "request_cookie.h"
#include "response_coding_policy.h"
#include "route_table.h"
#include "ruvia/binary_text_encoding.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/crypto.h"
#include "ruvia/http_client.h"
#include "ruvia/http_codec_memory.h"
#include "ruvia/http_content_codec.h"
#include "ruvia/http_content_coding.h"
#include "ruvia/http_content_negotiation.h"
#include "ruvia/http_cookie.h"
#include "ruvia/http_header.h"
#include "ruvia/http_multipart.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_representation.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_body_failure.h"
#include "ruvia/http_response.h"
#include "ruvia/json_codec.h"
#include "ruvia/middleware.h"
#include "ruvia/operation_interrupt.h"
#include "ruvia/operation_options.h"
#include "ruvia/server_observation.h"
#include "ruvia/stop_token.h"
#include "ruvia/streaming.h"
#include "ruvia/task.h"
#include "ruvia/url_encoding.h"
#include "ruvia/worker_ref.h"
#include "transport_stream_end.h"

namespace ruvia {

namespace {

void apply_response_options(http_response& response, const response_options& options);

constexpr std::string_view sse_media_type = "text/event-stream";

// text() and stream_text(): plain UTF-8 text plus nosniff, so a browser never
// sniffs application text into an active content type. An
// X-Content-Type-Options the application set keeps its value.
void set_default_content_type(http_response& response, http_content_type content_type) {
    detail::http_response_default_headers_access::set_content_type(response, content_type);
}

void mark_plain_text_defaults(http_response& response) {
    detail::http_response_default_headers_access::set_plain_text(response);
}

[[nodiscard]] http_response make_owned_json_response(std::string&& body, const response_options& options) {
    auto response = detail::make_response(options);
    set_default_content_type(response, http_content_type::application_json);
    response.body(std::move(body));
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

[[nodiscard]] task<detail::error_handler_outcome> make_error_response_outcome_owned(context& context_value, http_error_value owned_info, http_response extra_headers) {
    detail::error_handler_outcome outcome;
    const auto* routes = detail::context_access::services(context_value).routes();
    const auto handler = routes == nullptr ? detail::http_error_handler_ref{nullptr} : routes->error_handler_for(context_value.request().path());
    if (handler != nullptr) {
        outcome = co_await detail::invoke_error_handler_outcome(context_value, owned_info.view(), handler);
    } else {
        outcome.response_ = detail::make_default_error_response(owned_info.view());
    }
    if (!outcome.handler_failed_) {
        if (!extra_headers.headers().empty()) {
            outcome.response_.transfer_headers_from(extra_headers, http_response_header_transfer::apply);
        }
        if (!owned_info.accepted_codings().empty() && !outcome.response_.header("Accept-Encoding")) {
            outcome.response_.header("Accept-Encoding", owned_info.accepted_codings());
        }
    }
    co_return outcome;
}

[[nodiscard]] task<http_response> make_error_response_owned(context& context_value, http_error_value owned_info, http_response extra_headers) {
    auto outcome = co_await make_error_response_outcome_owned(context_value, std::move(owned_info), std::move(extra_headers));
    co_return std::move(outcome.response_);
}

[[nodiscard]] task<bool> respond_error_owned_outcome(context& context_value, http_error_value owned_info, http_response extra_headers) {
    auto outcome = co_await make_error_response_outcome_owned(context_value, std::move(owned_info), std::move(extra_headers));
    context_value.respond(std::move(outcome.response_));
    co_return !outcome.handler_failed_;
}

[[nodiscard]] task<void> respond_error_owned(context& context_value, http_error_value owned_info, http_response extra_headers) {
    (void)co_await respond_error_owned_outcome(context_value, std::move(owned_info), std::move(extra_headers));
}

}  // namespace

http_response& context_response_editor::target() const {
    if (owner_->response_output().committed()) {
        throw std::logic_error("response metadata is already committed");
    }
    if (target_ == target_type::policy) {
        return owner_->response_state().policy();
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

std::string context::url_for(std::string_view pattern, argument_list<std::string_view> values) const {
    if (runtime_services().routes() == nullptr) {
        throw std::logic_error("url_for requires a route table bound to this context");
    }
    return runtime_services().routes()->url_for(pattern, values.span());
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

template <typename host_type>
context& request_exchange<host_type>::exchange() noexcept {
    return static_cast<host_type&>(*this).exchange_context();
}

template <typename host_type>
const context& request_exchange<host_type>::exchange() const noexcept {
    return static_cast<const host_type&>(*this).exchange_context();
}

template <typename host_type>
http_response request_exchange<host_type>::body(response_options options) const {
    return detail::make_response(options);
}

template <typename host_type>
http_response request_exchange<host_type>::body(outbound_bytes body, response_options options) const {
    auto response = detail::make_response(options);
    response.body(std::move(body).take_text());
    return response;
}

template <typename host_type>
http_response request_exchange<host_type>::body(static_text body, response_options options) const {
    auto response = detail::make_response(options);
    response.static_body(body);
    return response;
}

template <typename host_type>
http_response request_exchange<host_type>::text(outbound_bytes body, response_options options) const {
    auto response = detail::make_response(options);
    mark_plain_text_defaults(response);
    response.body(std::move(body).take_text());
    return response;
}

template <typename host_type>
http_response request_exchange<host_type>::text(static_text body, response_options options) const {
    auto response = detail::make_response(options);
    mark_plain_text_defaults(response);
    response.static_body(body);
    return response;
}

template <typename host_type>
context_response_editor request_exchange<host_type>::response_policy() & noexcept {
    return context_response_editor(exchange(), context_response_editor::target_type::policy);
}

template <typename host_type>
response_stream_writer& request_exchange<host_type>::stream(response_options head) & {
    auto& context_value = exchange();
    const auto* output = context_value.response_output().response_stream();
    if (output == nullptr) {
        throw std::logic_error("response body is not streamable");
    }
    auto& writer = output->writer();
    context_value.stage_stream_head(writer, head);
    return writer;
}

template <typename host_type>
response_stream_writer& request_exchange<host_type>::stream_text(response_options head) & {
    auto& writer = stream(head);
    auto& context_value = exchange();
    if (!writer.committed() && !context_value.response_output().committed()) {
        mark_plain_text_defaults(context_value.response_state().stream_head());
    }
    return writer;
}

template <typename host_type>
sse_writer request_exchange<host_type>::stream_sse(response_options head) & {
    if (detail::response_options_carry_header(head, "Content-Type")) {
        throw std::invalid_argument("stream_sse() owns the Content-Type field");
    }
    auto& writer = stream(head);
    if (!writer.committed()) {
        auto& staged = exchange().stream_head();
        staged.header("Content-Type", sse_media_type);
        if (!staged.header("Cache-Control")) {
            staged.header("Cache-Control", "no-cache");
        }
    } else if (!exchange().response_state().stream_is_sse()) {
        throw std::logic_error("response stream was already committed with a different Content-Type");
    }
    return sse_writer(writer);
}

template <typename host_type>
http_response request_exchange<host_type>::json_serialized(std::string&& body, const response_options& options) {
    return make_owned_json_response(std::move(body), options);
}

template <typename host_type>
http_response request_exchange<host_type>::json_raw(outbound_bytes body, response_options options) const {
    return make_owned_json_response(std::move(body).take_text(), options);
}

template <typename host_type>
http_response request_exchange<host_type>::json_raw(static_text body, response_options options) const {
    return detail::context_access::make_static_json_response(body, options);
}

template <typename host_type>
http_response request_exchange<host_type>::html(outbound_bytes body, response_options options) const {
    auto response = detail::make_response(options);
    set_default_content_type(response, http_content_type::text_html_utf8);
    response.body(std::move(body).take_text());
    return response;
}

template <typename host_type>
http_response request_exchange<host_type>::html(static_text body, response_options options) const {
    auto response = detail::make_response(options);
    set_default_content_type(response, http_content_type::text_html_utf8);
    response.static_body(body);
    return response;
}

// The cold task joins the host's request scope, which discards it unstarted.
template <typename host_type>
task<http_response> request_exchange<host_type>::file(file_response_options options, response_options head) & {
    return static_cast<host_type&>(*this).operation_scope_.attach(detail::context_access::file(exchange(), options, head));
}

template <typename host_type>
task<http_response> request_exchange<host_type>::static_file(const static_root& root, static_file_response_options options, response_options head) & {
    return static_cast<host_type&>(*this).operation_scope_.attach(detail::context_access::static_file(exchange(), root, options, head));
}

template <typename host_type>
http_response request_exchange<host_type>::error(http_error_view info, response_options extra) const {
    validate_error_response_options(extra);
    auto response = detail::make_default_error_response(info);
    apply_response_options(response, extra);
    return response;
}

template <typename host_type>
http_response request_exchange<host_type>::error(http_status_code status, response_options extra) const {
    return error(http_error_view{.status_ = status}, extra);
}

template <typename host_type>
task<void> request_exchange<host_type>::respond_error(http_error_view info, response_options extra) & {
    auto& context_value = exchange();
    validate_error_response_options(extra);
    if (context_value.committed()) {
        throw std::logic_error("response is already committed");
    }
    return static_cast<host_type&>(*this).operation_scope_.attach(respond_error_owned(context_value, info.to_owned(), detail::make_response(extra)));
}

template <typename host_type>
task<void> request_exchange<host_type>::respond_error(http_status_code status, response_options extra) & {
    return respond_error(http_error_view{.status_ = status}, extra);
}

task<http_response> detail::context_access::make_error_response(context& context_value, http_error_view info) {
    return make_error_response_owned(context_value, info.to_owned(), http_response{});
}

task<void> detail::context_access::respond_error(context& context_value, http_error_view info, response_options extra) {
    return context_value.respond_error(info, extra);
}

task<bool> detail::context_access::respond_error_outcome(context& context_value, http_error_view info) {
    if (context_value.committed()) {
        throw std::logic_error("response is already committed");
    }
    return context_value.operation_scope_.attach(respond_error_owned_outcome(context_value, info.to_owned(), http_response{}));
}

task<http_response> context::invoke_not_found() & {
    // Selected only here, on demand: every matched request carries the table,
    // and few of them ever ask for a not-found answer.
    const auto* routes = runtime_services().routes();
    const auto handler = routes == nullptr ? detail::http_not_found_handler_ref{nullptr} : routes->not_found_handler_for(request_.path());
    if (handler != nullptr) {
        return operation_scope_.attach(handler(*this));
    }
    return not_found_task();
}

task<http_response> context::not_found_task() {
    co_return detail::make_route_not_found_response();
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
void context::stage_stream_head(const response_stream_writer& writer, const response_options& head) {
    if (detail::is_default_response_options(head)) {
        return;
    }
    if (writer.committed()) {
        throw std::logic_error("response headers are already committed");
    }
    const auto candidate = detail::make_response(head);
    auto& staged = stream_head();
    if (!candidate.headers().empty()) {
        staged.transfer_headers_from(candidate, http_response_header_transfer::apply);
    }
    if (head.status_) {
        staged.status(*head.status_);
    }
}

task<http_response> detail::context_access::commit_streaming_head(context& context_value) {
    if (context_access::has_response(context_value)) {
        throw std::logic_error("a complete response is already selected");
    }
    if (!context_access::try_before_commit_sync(context_value)) {
        co_await context_access::run_before_commit(context_value);
    }
    auto response = context_value.streaming_head();
    detail::apply_alternative_service(response, context_value.runtime_services().alternative_service());
    // The staged head has been consumed. Keep only the effective media type
    // decision for subsequent stream_sse() calls once output is committed.
    const auto content_type = response.header("Content-Type");
    context_value.response_state().set_stream_is_sse(content_type && http_ascii_equals_ignore_case(http_media_type_only(*content_type), sse_media_type));
    co_return response;
}

namespace {

// secret_ selects the signed value context_request::signed_cookie() verifies.
void write_cookie(http_response& response, const set_cookie_options& options) {
    const auto name = options.name_.view();
    const auto value = options.value_.view();
    const auto secret = options.secret_.view();
    if (secret.empty()) {
        const set_cookie_plan plan(name, value, options.attributes_);
        response.set_cookie(plan);
        return;
    }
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

void apply_response_options(http_response& response, const response_options& options) {
    if (options.status_) {
        response.status(*options.status_);
    }
    const auto fields = options.headers_.view();
    for (auto field = fields.begin(); field != fields.end(); ++field) {
        const bool repeated = std::any_of(fields.begin(), field, [&](const http_header_view& previous) {
            return http_ascii_equals_ignore_case(previous.name(), field->name());
        });
        response.header(field->name(), field->value(), repeated ? http_response_header_mode::append : http_response_header_mode::replace);
    }
    for (const auto& cookie : options.cookies_) {
        write_cookie(response, cookie);
    }
    if (options.priority_) {
        write_priority(response, *options.priority_);
    }
}

}  // namespace

http_response detail::make_response(const response_options& options) {
    http_response response;
    apply_response_options(response, options);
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
    return detail::context_access::make_static_json_response(static_text{R"({"status":"ok"})"}, extra);
}

http_response make_readiness_response(readiness_response_options options, response_options extra) {
    require_probe_status(extra);
    switch (options.state_) {
        case readiness_state::ready:
            return detail::context_access::make_static_json_response(static_text{R"({"status":"ready"})"}, extra);
        case readiness_state::unavailable:
            break;
        default:
            throw std::invalid_argument("readiness state is invalid");
    }

    const auto reason = options.unavailable_reason_.view();
    if (reason.empty()) {
        auto response = detail::context_access::make_static_json_response(static_text{R"({"status":"not_ready"})"}, extra);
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
    if (services.connection_advertisements() == nullptr || connection().tls() == nullptr) {
        return false;
    }
    return services.connection_advertisements()->advertise_origins(origins.span());
}

template <typename host_type>
bool request_exchange<host_type>::advertise_alternative_service(std::string_view value) {
    auto& services = exchange().runtime_services();
    if (services.connection_advertisements() == nullptr) {
        return false;
    }
    return services.connection_advertisements()->advertise_alternative_service(value);
}

template <typename host_type>
bool request_exchange<host_type>::push(http_request_head_view request) {
    auto& services = exchange().runtime_services();
    if (services.push_output() == nullptr) {
        return false;
    }
    return services.push_output()->push(request);
}

template <typename host_type>
task<void> request_exchange<host_type>::inform(const http_interim_response_head& response, operation_options operation) & {
    auto& context_value = exchange();
    if (context_value.runtime_services().interim_output() == nullptr) {
        throw std::logic_error("this dispatch has no transport response output");
    }
    return context_value.runtime_services().interim_output()->inform(response, std::move(operation), context_value);
}

}  // namespace ruvia

namespace ruvia::detail {
bool http_connection_advertisement_output::advertise_origins(std::span<const std::string_view> origins) {
    if (origins_ == nullptr) {
        return false;
    }
    if (origins.size() > max_http_header_bytes / 2) {
        throw std::length_error("too many advertised origins");
    }
    auto bytes_value = origins.size() * 2;
    for (const auto origin : origins) {
        if (origin.size() > max_http_header_bytes - (std::min)(bytes_value, max_http_header_bytes)) {
            throw std::length_error("origin advertisement exceeds its byte bound");
        }
        bytes_value += origin.size();
    }
    return origins_(target_, origins);
}
bool http_connection_advertisement_output::advertise_alternative_service(std::string_view value) {
    if (service_ == nullptr) {
        return false;
    }
    if (value.size() > max_http_header_bytes) {
        throw std::length_error("alternative service advertisement exceeds its byte bound");
    }
    return service_(target_, value);
}
task<void> http_interim_response_output::inform(const http_interim_response_head& response, operation_options operation, context& context_value) {
    if (final_committed_) {
        throw std::logic_error("the final response has already started");
    }
    std::vector<http_header> owned;
    owned.reserve(response.headers().size());
    for (const auto& field : response.headers()) {
        owned.emplace_back(field.name(), field.value());
    }
    return scope_.attach(write_owned(response.status(), std::move(owned), std::move(operation), context_value));
}
task<void> http_interim_response_output::write_owned(http_status_code status, std::vector<http_header> fields_value, operation_options operation, context& context_value) {
    auto lease = acquire_operation_lane(output_active_, "interim response output is already active");
    if (final_committed_) {
        throw std::logic_error("the final response has already started");
    }
    const detail::inline_http_header_views<16> active_views(fields_value);
    const http_interim_response_head head(status, active_views.view());
    operation_interrupt interrupt(interrupts_, context_value.worker(), operation, &context_value, &context_access::reset_interrupted_request, "interim response write");
    if (write_sync_ != nullptr) {
        interrupt.throw_if_interrupted();
        write_sync_(target_, head);
        co_return;
    }
    try {
        co_await write_(target_, head);
    } catch (...) {
        interrupt.throw_if_interrupted();
        throw;
    }
    interrupt.throw_if_interrupted();
}
task<void> http_interim_response_output::send_continue() {
    if (try_send_continue_sync() || final_committed_) {
        co_return;
    }
    auto lease = acquire_operation_lane(output_active_, "interim response output is already active");
    co_await write_(target_, http_interim_response_head(http_status::continue_));
}
}  // namespace ruvia::detail

namespace ruvia {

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
    if (!is_valid_http_method_token(options.method_) || classify_http_method(options.method_) == http_known_method::connect || !is_valid_http_origin_form_target(options.target_, runtime_services().request_target_policy())) {
        throw std::invalid_argument("dispatch requires a valid method and origin-form target");
    }
    if (options.body_.size() > runtime_services().max_decoded_body_bytes()) {
        throw std::invalid_argument("subrequest body exceeds the configured limit");
    }
    if (options.method_.size() > max_subrequest_header_bytes || options.target_.size() > max_subrequest_header_bytes - options.method_.size()) {
        throw std::invalid_argument("subrequest headers exceed the configured limit");
    }
    std::size_t header_bytes = options.method_.size() + options.target_.size();
    for (const auto& header : options.headers_) {
        if (!is_valid_http_header_name(header.name()) || !is_valid_http_header_value(header.value())) {
            throw std::invalid_argument("invalid subrequest header");
        }
        if (is_http_protocol_managed_request_field(header.name())) {
            throw std::invalid_argument("subrequest framing headers are owned by dispatch");
        }
        if (header.name().size() > max_subrequest_header_bytes - header_bytes || header.value().size() > max_subrequest_header_bytes - header_bytes - header.name().size()) {
            throw std::invalid_argument("subrequest headers exceed the configured limit");
        }
        header_bytes += header.name().size() + header.value().size();
    }
    // The operation is lazy and the options borrow caller storage: take owned
    // copies now. The subrequest is built directly as a parsed request; it
    // never round-trips through a wire format.
    std::string method(options.method_);
    std::string target(options.target_);
    std::string body(std::move(options.body_).take_text());
    std::vector<http_header> headers;
    if (!options.headers_.empty()) {
        headers.reserve(options.headers_.size());
        for (const auto& header : options.headers_) {
            headers.emplace_back(header.name(), header.value());
        }
    }
    return operation_scope_.attach(dispatch_task(std::move(method), std::move(target), std::move(body), std::move(headers), std::move(options.stop_token_)));
}

task<dispatch_response> context::dispatch_task(std::string method, std::string target, std::string body_storage, std::vector<http_header> headers, ::ruvia::stop_token stop_token_value) {
    std::array<char, max_decimal_size> content_length_text;
    const auto parsed = [&] {
        const std::string_view body = body_storage;
        const auto content_length = format_decimal(content_length_text, body.size());
        detail::inline_http_header_views<16> active_headers(2U + headers.size());
        active_headers.push_back(http_header_view("Host", "localhost"));
        for (const auto& header : headers) {
            active_headers.push_back(http_header_view(header.name(), header.value()));
        }
        active_headers.push_back(http_header_view("Content-Length", content_length));
        // The parsed request stores its own descriptors but borrows the bytes.
        return make_http_request({
            .method_ = method,
            .target_ = target,
            .headers_ = active_headers.view(),
            .body_ = std::as_bytes(std::span(body.data(), body.size())),
            .request_target_policy_ = runtime_services().request_target_policy(),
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
    const stop_group stop_owner{runtime_services().stop_token(), std::move(stop_token_value)};
    const auto stop = stop_owner.token();
    if (stop.stop_requested()) {
        throw std::system_error(asio::error::operation_aborted);
    }
    // The parent request already passed the application rate limit and the
    // target-origin check of its connection.
    const detail::http_request_admission_policy policy{
        .max_buffered_body_bytes_ = runtime_services().max_decoded_body_bytes(),
        .apply_rate_limit_ = false,
        .verify_target_origin_ = false,
    };
    http_response response;
    // Admission borrows the input and services across suspension.
    const detail::http_request_admission_input input{
        .request_ = request,
        .resolution_ = resolution,
        .coding_ = http_response_coding_selection_for(request),
    };
    const auto services = runtime_services().for_subrequest(stop);
    auto admission = co_await detail::admit_and_dispatch_buffered_request(routes, input, policy, services, response);
    if (detail::http_response_needs_not_acceptable(admission.tail().coding_policy(), request, response) && !response.status().is_error()) {
        // Finish constructing the error arguments before suspension so MSVC LTCG can tail-transfer.
        auto recovery = routes.respond_error(request, detail::http_not_acceptable_coding_error(), admission.services());
        response = co_await std::move(recovery);
    }
    // The error handler answers the 406 with any response shape, so the file
    // check covers whichever response is final.
    if (response.file_body() || response.has_multipart_file_body()) {
        throw std::logic_error("dispatch requires a buffered response");
    }
    const auto known_method = request.known_method();
    {
        const auto discarded_method = std::move(method);
        const auto discarded_target = std::move(target);
        const auto discarded_body = std::move(body_storage);
        const auto discarded_headers = std::move(headers);
    }
    const auto response_status = response.status();
    auto response_body = !plan_http_response_body(known_method, response_status).body_suppressed() ? std::move(response).take_body() : std::string{};
    dispatch_response result(std::move(response));
    result.body_ = std::move(response_body);
    co_return result;
}

}  // namespace ruvia

namespace ruvia {

context::context(const http_request& request, std::string_view route_path, const std::string_view* param_names, const std::string_view* param_values, std::size_t param_count, std::uintptr_t route_rate_limit_scope, detail::context_request_storage& borrowed_storage) :
    request_(request),
    route_path_(route_path),
    param_names_(param_names),
    param_values_(param_values),
    param_count_(param_count < detail::max_route_params ? param_count : detail::max_route_params),
    route_rate_limit_scope_(route_rate_limit_scope),
    request_storage_(borrowed_storage),
    operation_scope_(borrowed_storage.services_.worker()) {
    request_storage_.body_stream_.bind_request(request_);
}
context::~context() = default;

ruvia::request_state& context::state() & noexcept {
    return request_storage_.state_;
}

const ruvia::request_state& context::state() const& noexcept {
    return request_storage_.state_;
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

bool context::is_subrequest() const noexcept {
    return runtime_services().dispatch_depth() != 0;
}

template <typename host_type>
bool request_exchange<host_type>::early_data() const noexcept {
    return exchange().runtime_services().early_data();
}

detail::context_services& context::runtime_services() noexcept {
    return request_storage().services_;
}

const detail::context_services& context::runtime_services() const noexcept {
    return request_storage().services_;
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

worker_services context::services() const noexcept {
    const auto& runtime = runtime_services();
    const auto base = ::ruvia::worker_services(runtime.worker(), runtime.stop_token(), runtime.worker_stop_token(), runtime.base_worker_states(), runtime.base_client_registries(), operation_scope_, runtime.io_metrics(), runtime.env());
    return base.overlay(runtime.router_clients(), runtime.router_states());
}

ruvia::request_state& upgraded_context::state() & noexcept {
    return context_->state();
}

const ruvia::request_state& upgraded_context::state() const& noexcept {
    return context_->state();
}

const worker_ref& upgraded_context::worker() const& noexcept {
    return context_->worker();
}

::ruvia::stop_token upgraded_context::stop_token() const noexcept {
    return context_->stop_token();
}

::ruvia::stop_token upgraded_context::worker_stop_token() const noexcept {
    return context_->worker_stop_token();
}

ruvia::worker_services upgraded_context::services() const noexcept {
    return context_->services();
}

const connection_info& upgraded_context::connection() const& noexcept {
    return context_->connection();
}

std::shared_ptr<void> upgraded_context::connection_state() const noexcept {
    return context_->connection_state();
}

void upgraded_context::abort_connection() noexcept {
    context_->abort_connection();
}

bool upgraded_context::early_data() const noexcept {
    return context_->early_data();
}

std::string upgraded_context::url_for(std::string_view pattern, argument_list<std::string_view> values) const {
    return context_->url_for(pattern, values.span());
}

detail::context_request_storage& context::request_storage() const noexcept {
    return request_storage_;
}

detail::context_response_output& context::response_output() noexcept {
    return runtime_services().response_output();
}

const detail::context_response_output& context::response_output() const noexcept {
    return runtime_services().response_output();
}

detail::context_response_state& context::response_state() noexcept {
    return request_storage().response_state_;
}

const detail::context_response_state& context::response_state() const noexcept {
    return request_storage().response_state_;
}

detail::request_bindings& context::request_bindings() noexcept {
    return request_storage().request_bindings_;
}

const detail::request_bindings& context::request_bindings() const noexcept {
    return request_storage().request_bindings_;
}

const http_response* context::response() const& noexcept {
    const auto* final = response_state().final();
    return final;
}

bool context::has_response() const noexcept {
    return response_state().final() != nullptr;
}

void context::respond(http_response&& response) & {
    store_response(std::move(response));
}

bool detail::context_response_output::committed() const noexcept {
    if (buffered() != nullptr) {
        return false;
    }
    if (const auto* stream = response_stream()) {
        return stream->writer().committed();
    }
    return true;
}

connection_info detail::context_services::resolve_connection_info(
    const http_request& request) const noexcept {
    auto resolved = connection_services_.info_;
    if (!connection_services_.peer_trusted_ || worker_services_->trusted_proxies_ == nullptr) {
        return resolved;
    }
    const auto forwarded = worker_services_->trusted_proxies_->resolve(resolved.remote().address(), request);
    if (forwarded.from_forwarded_header()) {
        resolved.apply_forwarded(forwarded.address(), forwarded.scheme());
    }
    return resolved;
}

namespace detail {

std::optional<bool> parse_request_bool(std::string_view decoded) noexcept {
    if (decoded == "true" || decoded == "1") {
        return true;
    }
    if (decoded == "false" || decoded == "0") {
        return false;
    }
    return std::nullopt;
}

namespace {

// The request target has already been validated. Raw '&' and '=' never
// split a percent triplet, so both lookup and materialization can consume it whole.
[[nodiscard]] char consume_query_byte(std::string_view& input) noexcept {
    const auto byte = input.front();
    if (byte != '%') {
        input.remove_prefix(1);
        return byte == '+' ? ' ' : byte;
    }
    static constexpr auto hex = [] {
        std::array<unsigned char, 128> digits{};
        for (std::size_t i = 0; i < digits.size(); ++i) {
            digits[i] = static_cast<unsigned char>(decode_hex_nibble(static_cast<char>(i)));
        }
        return digits;
    }();
    const auto high = hex[static_cast<unsigned char>(input[1])];
    const auto low = hex[static_cast<unsigned char>(input[2])];
    input.remove_prefix(3);
    return static_cast<char>((high << 4) | low);
}

[[nodiscard]] std::size_t query_field_count(std::string_view raw_query) noexcept {
    // Count nonempty segments, not separators: "&&" cannot inflate the reservation.
    std::size_t pair_count = !raw_query.empty() && raw_query.front() != '&';
    // Skip long runs of text with find; count nearby separators in one pass.
    constexpr std::size_t scan_window = 64;
    auto remaining = raw_query;
    while (remaining.size() > 1) {
        const auto first = remaining.find('&');
        if (first == std::string_view::npos) {
            break;
        }
        remaining.remove_prefix(first);
        const auto count = (std::min)(remaining.size() - 1, scan_window);
        for (std::size_t i = 0; i < count; ++i) {
            pair_count += static_cast<std::size_t>(remaining[i] == '&') & static_cast<std::size_t>(remaining[i + 1] != '&');
        }
        remaining.remove_prefix(count);
    }
    return pair_count;
}

[[nodiscard]] std::vector<http_header_view> collect_query_fields(std::string_view raw_query, std::string& decoded_bytes) {
    std::vector<http_header_view> fields;
    const auto pair_count = query_field_count(raw_query);
    if (pair_count == 0) {
        return fields;
    }
    fields.reserve(pair_count);
    // For short lists, inspecting components directly is cheaper than
    // probing the whole query before splitting it.
    constexpr std::size_t probe_threshold = 4;
    const bool measure_components = pair_count < probe_threshold || raw_query.find('%') != std::string_view::npos || raw_query.find('+') != std::string_view::npos;
    std::size_t capacity = 0;
    std::size_t first_encoded = 0;
    std::size_t end_encoded = 0;
    const auto measure = [&](std::string_view input) noexcept {
        if (has_url_encoding(input, url_decode_mode::form)) {
            if (capacity == 0) {
                first_encoded = fields.size();
            }
            end_encoded = fields.size() + 1;
            // Only percent triplets shrink; '+' keeps its width.
            const auto escapes = static_cast<std::size_t>(std::ranges::count(input, '%'));
            capacity += input.size() - 2 * escapes;
        }
    };
    (void)visit_url_encoded_pairs(raw_query, [&](std::string_view key, std::string_view value) {
        if (measure_components) {
            measure(key);
            measure(value);
        }
        fields.emplace_back(key, value);
    });
    if (capacity == 0) {
        return fields;
    }

    // Publish views only after the backing string has reached its final size.
    decoded_bytes.resize(capacity);
    auto* cursor = decoded_bytes.data();
    const auto decode_form = [&](std::string_view input) noexcept -> std::string_view {
        if (!has_url_encoding(input, url_decode_mode::form)) {
            return input;
        }
        const auto* begin = cursor;
        while (!input.empty()) {
            *cursor++ = consume_query_byte(input);
        }
        return {begin, cursor};
    };
    for (auto& field : std::span(fields).subspan(first_encoded, end_encoded - first_encoded)) {
        field = http_header_view{decode_form(field.name()), decode_form(field.value())};
    }
    return fields;
}

}  // namespace

request_query_cache::request_query_cache(std::string_view raw_query) :
    fields_(request_name_value_list_access::make(collect_query_fields(raw_query, decoded_bytes_))) {}

std::span<const std::string_view> request_query_cache::first_values() const& noexcept {
    if (const auto* single = std::get_if<std::string_view>(&first_)) {
        return {single, 1};
    }
    if (const auto* repeated = std::get_if<repeated_values>(&first_)) {
        return {repeated->items_.get(), repeated->size_};
    }
    return {};
}

void request_query_cache::index_remaining_values(std::size_t skip) {
    const auto fields = fields_.entries();
    const auto remaining = fields.size() - skip;
    auto values = std::make_unique_for_overwrite<std::string_view[]>(remaining);
    if (std::ranges::is_sorted(fields, {}, &http_header_view::name)) {
        // All occurrences of the first key form one run.
        for (std::size_t i = 0; i < remaining; ++i) {
            values[i] = fields[i < first_field_ ? i : i + skip].value();
        }
    } else {
        auto order = std::make_unique_for_overwrite<std::size_t[]>(remaining);
        const auto key = [fields](std::size_t index) noexcept {
            return fields[index].name();
        };
        std::size_t count = 0;
        for (std::size_t i = 0; i < fields.size(); ++i) {
            if (i < first_field_ || key(i) != key(first_field_)) {
                order[count++] = i;
            }
        }
        const std::span indices(order.get(), remaining);
        if (!std::ranges::is_sorted(indices, {}, key)) {
            std::ranges::sort(indices, [key](std::size_t left, std::size_t right) noexcept {
                const auto comparison = key(left).compare(key(right));
                return comparison == 0 ? left < right : comparison < 0;
            });
        }
        for (std::size_t i = 0; i < remaining; ++i) {
            values[i] = fields[order[i]].value();
        }
        order_ = std::move(order);
    }
    values_ = std::move(values);
}

request_query_cache::repeated_values request_query_cache::collect_repeated(std::string_view first_value, std::span<const http_header_view> from_second) {
    const auto name = from_second.front().name();
    const auto tail = from_second.subspan(1);
    // Remember the first window's matches while sizing the array. Byte
    // offsets keep scratch space bounded even for large request targets.
    std::array<std::uint8_t, (std::numeric_limits<std::uint8_t>::max)() + 1> offsets;
    const auto window = (std::min)(offsets.size(), tail.size());
    std::size_t found = 0;
    for (std::size_t i = 0; i < window; ++i) {
        if (tail[i].name() == name) {
            offsets[found++] = static_cast<std::uint8_t>(i);
        }
    }
    const auto rest = tail.subspan(window);
    const auto extra = static_cast<std::size_t>(std::ranges::count(rest, name, &http_header_view::name));
    const auto size = 2 + found + extra;
    repeated_values result{std::make_unique_for_overwrite<std::string_view[]>(size), size};
    auto* out = result.items_.get();
    *out++ = first_value;
    *out++ = from_second.front().value();
    if (found + extra == tail.size()) {
        std::ranges::transform(tail, out, &http_header_view::value);
        return result;
    }
    for (const auto offset : std::span(offsets).first(found)) {
        *out++ = tail[offset].value();
    }
    if (extra != 0) {
        for (const auto& field : rest) {
            if (field.name() == name) {
                *out++ = field.value();
            }
        }
    }
    return result;
}

std::span<const std::string_view> request_query_cache::values(std::string_view name) & {
    if (first_field_ < fields_.size()) {
        if (std::holds_alternative<std::monostate>(first_)) {
            const auto fields = fields_.entries();
            const auto first = std::ranges::find(fields, name, &http_header_view::name);
            if (first == fields.end()) {
                first_field_ = fields.size();
                return {};
            }
            const auto second = std::ranges::find(first + 1, fields.end(), name, &http_header_view::name);
            const auto index = static_cast<std::size_t>(first - fields.begin());
            if (second == fields.end()) {
                first_field_ = index;
                return {&first_.emplace<std::string_view>(first->value()), 1};
            }
            const auto& result = first_.emplace<repeated_values>(collect_repeated(first->value(), {second, fields.end()}));
            first_field_ = index;
            return {result.items_.get(), result.size_};
        }
        if (fields_[first_field_].name() == name) {
            return first_values();
        }
    }
    const auto skip = first_values().size();
    const auto remaining = fields_.size() - skip;
    if (remaining == 0) {
        return {};
    }
    if (!values_) {
        index_remaining_values(skip);
    }
    const auto fields = fields_.entries();
    if (order_) {
        const std::span order(order_.get(), remaining);
        const auto range = std::ranges::equal_range(order, name, {}, [fields](std::size_t i) noexcept {
            return fields[i].name();
        });
        return {values_.get() + (range.begin() - order.begin()), range.size()};
    }
    const auto range = std::ranges::equal_range(fields, name, {}, &http_header_view::name);
    const auto begin = static_cast<std::size_t>(range.begin() - fields.begin());
    return {values_.get() + (begin > first_field_ ? begin - skip : begin), range.size()};
}

}  // namespace detail

namespace {

[[nodiscard]] const request_name_value_list& empty_request_fields() noexcept {
    static const request_name_value_list empty = detail::request_name_value_list_access::make();
    return empty;
}

[[nodiscard]] bool form_query_name_matches(std::string_view raw_name, std::string_view name) noexcept {
    if (raw_name.size() < name.size()) {
        return false;
    }
    for (const char byte : name) {
        if (raw_name.empty() || detail::consume_query_byte(raw_name) != byte) {
            return false;
        }
    }
    return raw_name.empty();
}

// A missing literal byte rules out the key only if it cannot be encoded.
// When the first byte already matches, probe the other end of the key.
[[nodiscard]] bool query_may_contain(std::string_view raw_query, std::string_view name) noexcept {
    if (name.empty() || raw_query.front() == '%') {
        return true;
    }
    const char probe = raw_query.front() == name.front() ? name.back() : name.front();
    return raw_query.find(probe) != std::string_view::npos || raw_query.find('%') != std::string_view::npos || (probe == ' ' && raw_query.find('+') != std::string_view::npos);
}

enum class query_lookup { first,
    unique };

// Resolve multiplicity before decoding: a repeated unique lookup never
// returns a value. The cache uses the same pair traversal and skips empty
// segments identically, so the matching ordinal survives materialization.
[[nodiscard]] http_unique_field_lookup lookup_raw_query(std::string_view raw_query, std::string_view name, detail::context_request_storage& storage, query_lookup lookup) {
    // For short queries a direct scan is cheaper than a separate probe.
    constexpr std::size_t probe_threshold = 64;
    if (raw_query.size() >= probe_threshold && !query_may_contain(raw_query, name)) {
        return {};
    }
    http_unique_field_lookup result;
    std::size_t index = 0;
    std::size_t matched = 0;
    (void)visit_url_encoded_pairs(raw_query, [&](std::string_view key, std::string_view value) noexcept {
        if (form_query_name_matches(key, name)) {
            result.add_occurrence(value);
            if (result.status_ == unique_lookup_status::repeated) {
                return false;
            }
            matched = index;
            if (lookup == query_lookup::first) {
                return false;
            }
        }
        ++index;
        return true;
    });
    if (result.status_ == unique_lookup_status::found && has_url_encoding(result.value_, url_decode_mode::form)) {
        result.value_ = storage.query_.emplace(raw_query).fields()[matched].value();
    }
    return result;
}

enum class route_param_cache_mode {
    decoded_only,
    field_list,
};

// A scalar lookup can borrow directly when no capture needs decoding.
// Otherwise, record encoded captures while sizing their shared storage.
[[nodiscard]] const request_name_value_list* try_ensure_route_params(const std::string_view* param_names, const std::string_view* param_values, std::size_t param_count, detail::context_request_storage& request_storage, route_param_cache_mode mode, bool& invalid_out) {
    invalid_out = false;
    auto& cache = request_storage.route_params_;
    if (cache) {
        return &*cache;
    }
    if (request_storage.route_params_invalid_) {
        invalid_out = true;
        return nullptr;
    }
    if (request_storage.route_params_unencoded_ && mode == route_param_cache_mode::decoded_only) {
        return nullptr;
    }
    std::size_t decoded_capacity = 0;
    std::bitset<detail::max_route_params> encoded;
    if (!request_storage.route_params_unencoded_) {
        for (std::size_t i = 0; i < param_count; ++i) {
            if (has_url_encoding(param_values[i], url_decode_mode::percent)) {
                encoded[i] = true;
                decoded_capacity += param_values[i].size();
            }
        }
        request_storage.route_params_unencoded_ = decoded_capacity == 0;
        if (request_storage.route_params_unencoded_ && mode == route_param_cache_mode::decoded_only) {
            return nullptr;
        }
    }
    auto& decoded_bytes = request_storage.decoded_route_params_;
    decoded_bytes.clear();
    decoded_bytes.resize(decoded_capacity);
    std::size_t cursor = 0;
    auto params = detail::request_name_value_list_access::make();
    detail::request_name_value_list_access::reserve(params, param_count);
    for (std::size_t i = 0; i < param_count; ++i) {
        std::string_view decoded_value = param_values[i];
        if (encoded[i]) {
            char* const out = decoded_bytes.data() + cursor;
            const auto size = decode_url_bytes(decoded_value, std::span<char>(out, decoded_bytes.size() - cursor), param_names[i] == "*" ? url_decode_mode::path : url_decode_mode::percent);
            if (!size) {
                decoded_bytes.clear();
                request_storage.route_params_invalid_ = true;
                invalid_out = true;
                return nullptr;
            }
            decoded_value = std::string_view(out, *size);
            cursor += *size;
        }
        detail::request_name_value_list_access::push_back(params, http_header_view{param_names[i], decoded_value});
    }
    return &cache.emplace(std::move(params));
}

[[nodiscard]] const request_name_value_list* ensure_route_params(const std::string_view* param_names, const std::string_view* param_values, std::size_t param_count, detail::context_request_storage& request_storage, route_param_cache_mode mode) {
    bool invalid = false;
    const auto* list = try_ensure_route_params(param_names, param_values, param_count, request_storage, mode, invalid);
    if (invalid) {
        throw http_protocol_error(http_status::bad_request, static_text{"invalid_param"}, "invalid route parameter");
    }
    return list;
}

[[nodiscard]] std::string_view negotiation_header_name(context_request::negotiable_field field) noexcept {
    switch (field) {
        case context_request::negotiable_field::language:
            return "Accept-Language";
        case context_request::negotiable_field::encoding:
            return "Accept-Encoding";
        case context_request::negotiable_field::charset:
            return "Accept-Charset";
        case context_request::negotiable_field::media_type:
            break;
    }
    return "Accept";
}

[[nodiscard]] multipart_boundary get_multipart_boundary(const http_request& request) {
    const auto boundary = parse_multipart_boundary(request.header("Content-Type").value_or(std::string_view{}));
    if (boundary) {
        return *boundary;
    }
    throw make_http_protocol_error(boundary.error());
}

inline constexpr std::size_t inline_request_decode_bytes = 64 * 1024;

// Rejects an invalid or unsupported Content-Encoding and strips explicit identity tokens.
[[nodiscard]] http_content_codings parse_non_identity_codings(const http_request& request, detail::unsupported_request_content_coding::read_type read) {
    const auto parsed_coding = parse_http_request_content_coding(request);
    if (const auto* invalid = parsed_coding.invalid()) {
        throw http_protocol_error(invalid->status(), static_text{"invalid_content_encoding"}, "invalid request Content-Encoding");
    }
    if (parsed_coding.unsupported() != nullptr) {
        throw detail::unsupported_request_content_coding(read);
    }
    http_content_codings active;
    for (const auto coding : parsed_coding.codings()) {
        if (coding != http_content_coding::identity) {
            active.push_back(coding);
        }
    }
    return active;
}

void require_streaming_identity_request_coding(const http_request& request) {
    if (!parse_non_identity_codings(request, detail::unsupported_request_content_coding::read_type::streaming).empty()) {
        throw detail::unsupported_request_content_coding(detail::unsupported_request_content_coding::read_type::streaming);
    }
}

void require_request_body_read(const operation_steps& steps) {
    if (steps.interrupted_by(ruvia::operation_interrupt_cause::cancelled)) {
        ruvia::operation_interrupt::throw_cause(ruvia::operation_interrupt_cause::cancelled, "request body read");
    }
    if (steps.interrupted_by(ruvia::operation_interrupt_cause::timed_out)) {
        ruvia::operation_interrupt::throw_cause(ruvia::operation_interrupt_cause::timed_out, "request body read");
    }
}

void* allocate_codec_memory(std::size_t bytes, std::size_t alignment, void* raw_context) {
    auto& reservation = *static_cast<inbound_buffer_reservation*>(raw_context);
    const auto previous = reservation.bytes();
    if (bytes > (std::numeric_limits<std::size_t>::max)() - previous) {
        throw inbound_buffer_limit_error();
    }
    reservation.resize_to(previous + bytes);
    try {
        if (alignment > __STDCPP_DEFAULT_NEW_ALIGNMENT__) {
            return ::operator new(bytes, std::align_val_t(alignment));
        }
        return ::operator new(bytes);
    } catch (...) {
        reservation.shrink_to(previous);
        throw;
    }
}

void deallocate_codec_memory(void* pointer, std::size_t bytes, std::size_t alignment, void* raw_context) noexcept {
    if (pointer == nullptr) {
        return;
    }
    if (alignment > __STDCPP_DEFAULT_NEW_ALIGNMENT__) {
        ::operator delete(pointer, std::align_val_t(alignment));
    } else {
        ::operator delete(pointer);
    }
    auto& reservation = *static_cast<inbound_buffer_reservation*>(raw_context);
    reservation.shrink_to(reservation.bytes() - bytes);
}

// Native callbacks retain the reservation's address until the last decoder is gone.
class request_codec_memory final {
public:
    explicit request_codec_memory(inbound_buffer_account* account) :
        reservation_(account) {
        if (account != nullptr) {
            const http_codec_allocation_callbacks callbacks{
                .context_ = &reservation_,
                .allocate_ = &allocate_codec_memory,
                .deallocate_ = &deallocate_codec_memory,
            };
            memory_.emplace((std::numeric_limits<std::size_t>::max)(), callbacks);
        }
    }

    [[nodiscard]] http_codec_memory* get() & noexcept RUVIA_LIFETIMEBOUND {
        return memory_ ? &*memory_ : nullptr;
    }

private:
    inbound_buffer_reservation reservation_;
    std::optional<http_codec_memory> memory_;
};

[[nodiscard]] std::size_t saturating_size_add(std::size_t left, std::size_t right) noexcept {
    constexpr auto max_value = (std::numeric_limits<std::size_t>::max)();
    return right > max_value - left ? max_value : left + right;
}

[[nodiscard]] std::size_t saturating_size_mul(std::size_t left, std::size_t right) noexcept {
    if (left == 0 || right == 0) {
        return 0;
    }
    constexpr auto max_value = (std::numeric_limits<std::size_t>::max)();
    return left > max_value / right ? max_value : left * right;
}

[[nodiscard]] std::size_t estimate_offload_decode_budget(std::span<const http_content_coding> codings, std::size_t max_decoded_bytes) noexcept {
    std::size_t codec_peak = 0;
    for (const auto coding : codings) {
        std::size_t stage_codec = 256 * 1024;
        if (coding == http_content_coding::zstd) {
            stage_codec = 9 * 1024 * 1024;
        } else if (coding == http_content_coding::brotli) {
            stage_codec = 1024 * 1024;
        }
        codec_peak = (std::max)(codec_peak, stage_codec);
    }
    const std::size_t string_copies = codings.size() > 1 ? 4 : 3;
    return saturating_size_add(codec_peak, saturating_size_add(saturating_size_mul(max_decoded_bytes, string_copies), 64 * 1024));
}

[[nodiscard]] tl::expected<std::string, http_content_decode_error> decode_accounted_content_stage(http_content_coding coding, std::string_view input, http_content_decode_options options, inbound_buffer_reservation& reservation) {
    http_content_decoder decoder(coding, options);
    std::string output;
    std::array<char, 16384> scratch;
    for (;;) {
        const auto step = decoder.decode(input, scratch);
        input.remove_prefix(step.consumed_bytes());
        if (const auto* chunk = step.get_if<decode_output>()) {
            detail::inbound_append(output, reservation, chunk->text());
            continue;
        }
        if (const auto* failure = step.get_if<http_content_decode_failure>()) {
            return tl::unexpected(failure->error());
        }
        if (step.holds<decode_complete>()) {
            return output;
        }
        const auto end = decoder.finish_input();
        if (const auto* failure = end.get_if<http_content_decode_failure>()) {
            return tl::unexpected(failure->error());
        }
        return output;
    }
}

// parse_non_identity_codings already produced a nonempty stack of supported codecs.
[[nodiscard]] tl::expected<std::string, http_content_decode_error> decode_accounted_http_content(std::span<const http_content_coding> codings, std::string_view input, std::size_t max_decoded_bytes, inbound_buffer_account* account) {
    if (input.empty()) {
        return std::string{};
    }
    if (account == nullptr) {
        return decode_http_content(codings, input, {.max_decoded_bytes_ = max_decoded_bytes});
    }
    request_codec_memory memory(account);
    const http_content_decode_options options{.max_decoded_bytes_ = max_decoded_bytes, .memory_ = memory.get()};
    inbound_buffer_reservation current_reservation(account);
    std::string current;
    for (auto coding = codings.rbegin(); coding != codings.rend(); ++coding) {
        if (input.empty()) {
            // Only an empty wire body may omit a compressed layer's frame.
            return tl::unexpected(http_content_decode_error::invalid_content);
        }
        inbound_buffer_reservation stage_reservation(account);
        auto stage = decode_accounted_content_stage(*coding, input, options, stage_reservation);
        if (!stage) {
            return tl::unexpected(stage.error());
        }
        current.swap(*stage);
        current_reservation.swap(stage_reservation);
        input = current;
    }
    return current;
}

void store_owned_input(std::string& storage, inbound_buffer_reservation& reservation, std::string_view bytes) {
    storage.clear();
    reservation.shrink_to(detail::inbound_string_heap_bytes(storage));
    detail::inbound_append(storage, reservation, bytes);
}

}  // namespace

namespace detail {

class decoded_request_body_pipeline final {
public:
    decoded_request_body_pipeline(const context_services& services, std::span<const http_content_coding> codings, std::size_t decoded_limit) :
        codec_memory_(services.inbound_buffers()),
        output_reservation_(services.inbound_buffers()) {
        const http_content_decode_options options{.max_decoded_bytes_ = decoded_limit, .memory_ = codec_memory_.get()};
        for (auto coding = codings.rbegin(); coding != codings.rend(); ++coding) {
            stages_.emplace_back(*coding, options, services.inbound_buffers());
        }
        std::size_t scratch_bytes = 16 * 1024;
        if (auto* account = services.inbound_buffers()) {
            scratch_bytes = (std::min)(scratch_bytes, (std::max)(std::size_t{256}, account->available()));
        }
        inbound_resize(output_scratch_, output_reservation_, scratch_bytes);
    }

    // Drain downstream first so each edge stores at most one pending chunk.
    [[nodiscard]] std::optional<std::size_t> ready_stage() const noexcept {
        for (std::size_t i = stages_.size(); i > 0; --i) {
            const auto& stage = stages_[i - 1];
            const bool upstream_eof = i == 1 ? wire_eof_ : stages_[i - 2].finished_;
            if (!stage.finished_ && (stage.needs_drain_ || !stage.pending_input_.empty() || upstream_eof)) {
                return i - 1;
            }
        }
        return std::nullopt;
    }

    struct stage_type final {
        stage_type(http_content_coding coding, http_content_decode_options options, inbound_buffer_account* account) :
            decoder_(coding, options),
            input_reservation_(account) {}
        http_content_decoder decoder_;
        inbound_buffer_reservation input_reservation_;
        std::string owned_input_;
        std::string_view pending_input_;
        bool received_input_{false};
        bool needs_drain_{false};
        bool finished_{false};  // Both the codec and its upstream reached EOF.
    };

    request_codec_memory codec_memory_;
    std::deque<stage_type> stages_;
    inbound_buffer_reservation output_reservation_;
    std::string output_scratch_;
    bool wire_eof_{false};
};

decoded_request_body_stream::decoded_request_body_stream(context_request_storage& storage) noexcept :
    storage_(storage),
    facade_(make_body_reader_facade(storage.services_.worker(), *this)),
    raw_encoded_reservation_(storage.services_.inbound_buffers()) {}

decoded_request_body_stream::~decoded_request_body_stream() {
    inbound_discard(raw_encoded_, raw_encoded_reservation_);
}

void decoded_request_body_stream::ensure_initialized() {
    if (initialized_) {
        return;
    }
    if (!offload_coding_) {
        offload_coding_.emplace(parse_non_identity_codings(*request_, unsupported_request_content_coding::read_type::decoded));
    }
    if (offload_coding_->empty()) {
        identity_passthrough_ = true;
        offload_coding_.reset();
        initialized_ = true;
        return;
    }
    const auto limit = storage_.services_.max_decoded_request_body_bytes();
    pipeline_ = std::make_unique<decoded_request_body_pipeline>(storage_.services_, std::span<const http_content_coding>(offload_coding_->data(), offload_coding_->size()), limit);
    if (!raw_encoded_.empty()) {
        pipeline_->stages_[0].owned_input_ = std::move(raw_encoded_);
        std::swap(pipeline_->stages_[0].input_reservation_, raw_encoded_reservation_);
        pipeline_->stages_[0].pending_input_ = pipeline_->stages_[0].owned_input_;
        if (raw_encoded_eof_) {
            pipeline_->wire_eof_ = true;
        }
    } else if (storage_.services_.wire_request_body() != nullptr && raw_encoded_eof_) {
        pipeline_->wire_eof_ = true;
    } else if (storage_.services_.wire_request_body() == nullptr && raw_encoded_eof_) {
        in_memory_consumed_ = false;
    }
    raw_encoded_eof_ = false;
    offload_coding_.reset();
    offload_needed_ = false;
    initialized_ = true;
}

void decoded_request_body_stream::commit_decoded_body(std::string decoded_value) {
    // Retire raw_encoded_ before charging storage_.decoded_body_ to avoid
    // transient double counting against the worker's inbound buffer budget.
    inbound_discard(raw_encoded_, raw_encoded_reservation_);
    offload_coding_.reset();
    raw_encoded_eof_ = false;
    offload_needed_ = false;
    borrowed_body_.reset();
    const auto needed_bytes = inbound_string_heap_bytes(decoded_value);
    storage_.decoded_body_reservation_.resize_to(needed_bytes);
    storage_.decoded_body_ = std::move(decoded_value);
    storage_.decoded_body_reservation_.shrink_to(inbound_string_heap_bytes(storage_.decoded_body_));
    total_decoded_bytes_ = storage_.decoded_body_.size();
    in_memory_consumed_ = true;
    eof_reached_ = true;
    phase_ = stream_phase::buffered;
}

void decoded_request_body_stream::clear_staged_buffers() noexcept {
    pipeline_.reset();
    offload_coding_.reset();
    raw_encoded_eof_ = false;
    offload_needed_ = false;
    borrowed_body_.reset();
    inbound_discard(raw_encoded_, raw_encoded_reservation_);
    inbound_discard(storage_.decoded_body_, storage_.decoded_body_reservation_);
}

void decoded_request_body_stream::note_failure(const operation_steps& steps) noexcept {
    phase_ = stream_phase::failed;
    try {
        throw;
    } catch (const std::system_error& error) {
        if (steps.interrupted(error)) {
            phase_ = (total_decoded_bytes_ == 0 && pipeline_ == nullptr) ? stream_phase::fresh : stream_phase::streaming;
            return;
        }
    } catch (...) {
    }
    clear_staged_buffers();
}

task<std::optional<std::span<const std::byte>>> decoded_request_body_stream::read(operation_options operation) {
    auto lane = acquire_operation_lane(operation_active_, "request body read is already in progress");
    if (phase_ == stream_phase::discarded) {
        throw std::logic_error("request body was discarded");
    }
    if (phase_ == stream_phase::failed) {
        throw std::logic_error("request body consumption previously failed");
    }
    const operation_steps steps(std::move(operation));
    require_request_body_read(steps);
    if (eof_reached_) {
        co_return std::nullopt;
    }
    try {
        co_return co_await read_chunk_unlocked(steps);
    } catch (...) {
        note_failure(steps);
        throw;
    }
}

task<std::optional<std::span<const std::byte>>> decoded_request_body_stream::read_chunk_unlocked(const operation_steps& steps) {
    ensure_initialized();
    phase_ = stream_phase::streaming;
    for (;;) {
        const auto ready_stage = identity_passthrough_ ? std::nullopt : pipeline_->ready_stage();
        if (!ready_stage) {
            std::optional<std::span<const std::byte>> chunk;
            if (auto* wire = storage_.services_.wire_request_body()) {
                chunk = co_await wire->read(next_step_or_timeout(steps, "request body read"));
            } else if (!in_memory_consumed_) {
                in_memory_consumed_ = true;
                if (!request_->body_bytes().empty()) {
                    chunk = request_->body_bytes();
                }
            }
            if (identity_passthrough_) {
                if (!chunk) {
                    eof_reached_ = true;
                    co_return std::nullopt;
                }
                const auto wire_limit = storage_.services_.route_body_limit();
                if (wire_limit != 0 && chunk->size() > wire_limit - total_decoded_bytes_) {
                    throw make_http_protocol_error(http_request_body_failure::too_large);
                }
                total_decoded_bytes_ += chunk->size();
                co_return chunk;
            }
            if (chunk) {
                pipeline_->stages_.front().pending_input_ = as_chars(*chunk);
            } else {
                pipeline_->wire_eof_ = true;
            }
            continue;
        }
        auto& stages = pipeline_->stages_;
        const std::size_t idx = *ready_stage;
        auto& stage = stages[idx];
        const bool is_final = (idx + 1U == stages.size());
        const bool upstream_eof = idx == 0 ? pipeline_->wire_eof_ : stages[idx - 1].finished_;
        const std::span<char> target_scratch(pipeline_->output_scratch_);
        stage.received_input_ |= !stage.pending_input_.empty();
        const auto step = stage.decoder_.decode(stage.pending_input_, target_scratch);
        stage.pending_input_.remove_prefix(step.consumed_bytes());
        if (stage.pending_input_.empty() && !stage.owned_input_.empty()) {
            stage.owned_input_.clear();
            stage.input_reservation_.shrink_to(inbound_string_heap_bytes(stage.owned_input_));
        }
        if (const auto* output = step.get_if<decode_output>()) {
            stage.needs_drain_ = true;
            if (is_final) {
                const auto out_bytes = output->bytes();
                // Each decoder enforces the cumulative request limit, including the route ceiling.
                total_decoded_bytes_ += out_bytes.size();
                // Retain any unconsumed borrowed wire bytes in stages[0] before returning across suspension.
                if (!stages[0].pending_input_.empty() && stages[0].owned_input_.empty()) {
                    store_owned_input(stages[0].owned_input_, stages[0].input_reservation_, stages[0].pending_input_);
                    stages[0].pending_input_ = stages[0].owned_input_;
                }
                co_return out_bytes;
            }
            auto& downstream = stages[idx + 1];
            store_owned_input(downstream.owned_input_, downstream.input_reservation_, output->text());
            downstream.pending_input_ = downstream.owned_input_;
            continue;
        }
        stage.needs_drain_ = false;
        if (const auto* failure = step.get_if<http_content_decode_failure>()) {
            throw make_http_protocol_error(failure->error(), http_coding_field::content_encoding);
        }
        if (step.holds<decode_complete>() && !stage.pending_input_.empty()) {
            // A terminal codec replays completion without consuming later bytes.
            throw make_http_protocol_error(http_content_decode_error::invalid_content, http_coding_field::content_encoding);
        }
        if (!upstream_eof || !stage.pending_input_.empty()) {
            continue;
        }
        if (!stage.received_input_ && stages.front().received_input_) {
            // Only an empty wire body may omit the frames of a compressed layer.
            throw make_http_protocol_error(http_content_decode_error::invalid_content, http_coding_field::content_encoding);
        }
        if (step.holds<decode_need_input>()) {
            const auto end = stage.decoder_.finish_input();
            if (const auto* failure = end.get_if<http_content_decode_failure>()) {
                throw make_http_protocol_error(failure->error(), http_coding_field::content_encoding);
            }
        }
        stage.finished_ = true;
        if (is_final) {
            eof_reached_ = true;
            co_return std::nullopt;
        }
    }
}

task<std::string_view> decoded_request_body_stream::read_all_buffered(operation_options operation) {
    auto lane = acquire_operation_lane(operation_active_, "buffered request body operation is already active");
    if (phase_ == stream_phase::discarded) {
        throw std::logic_error("request body was discarded");
    }
    if (phase_ == stream_phase::failed) {
        throw std::logic_error("request body consumption previously failed");
    }
    const operation_steps steps(std::move(operation));
    require_request_body_read(steps);
    if (phase_ == stream_phase::buffered) {
        co_return borrowed_body_ ? *borrowed_body_ : std::string_view(storage_.decoded_body_);
    }
    try {
        const auto effective_limit = storage_.services_.max_decoded_request_body_bytes();
        const auto wire_limit = storage_.services_.route_body_limit();
        if (!initialized_ && !offload_coding_) {
            auto codings = parse_non_identity_codings(*request_, unsupported_request_content_coding::read_type::decoded);
            if (codings.empty()) {
                identity_passthrough_ = true;
                initialized_ = true;
            } else {
                offload_coding_.emplace(std::move(codings));
            }
        }
        if (identity_passthrough_) {
            if (phase_ == stream_phase::fresh && storage_.services_.wire_request_body() == nullptr && storage_.decoded_body_.empty()) {
                const auto raw = request_->body_bytes();
                if (raw.size() > effective_limit) {
                    throw make_http_protocol_error(http_request_body_failure::too_large);
                }
                borrowed_body_ = as_chars(raw);
                total_decoded_bytes_ = raw.size();
                in_memory_consumed_ = true;
                eof_reached_ = true;
                phase_ = stream_phase::buffered;
                co_return *borrowed_body_;
            }
            if (phase_ == stream_phase::fresh && storage_.services_.has_wire_read_all()) {
                const auto body_view = co_await storage_.services_.read_all_wire_request_body(
                    storage_.decoded_body_,
                    storage_.decoded_body_reservation_,
                    effective_limit,
                    next_step_or_timeout(steps, "request body read"));
                if (body_view.size() > effective_limit) {
                    throw make_http_protocol_error(http_request_body_failure::too_large);
                }
                if (storage_.decoded_body_.empty() && !body_view.empty()) {
                    borrowed_body_ = body_view;
                } else {
                    borrowed_body_.reset();
                }
                total_decoded_bytes_ = body_view.size();
                in_memory_consumed_ = true;
                eof_reached_ = true;
                phase_ = stream_phase::buffered;
                co_return borrowed_body_ ? *borrowed_body_ : std::string_view(storage_.decoded_body_);
            }
        } else if (phase_ == stream_phase::fresh && !initialized_ && storage_.services_.worker().blocking_pool() != nullptr && effective_limit > inline_request_decode_bytes) {
            std::string_view raw_encoded_view;
            if (!raw_encoded_eof_) {
                if (storage_.services_.wire_request_body() == nullptr) {
                    raw_encoded_view = as_chars(request_->body_bytes());
                    raw_encoded_eof_ = true;
                    in_memory_consumed_ = true;
                } else if (storage_.services_.has_wire_read_all()) {
                    const auto max_wire_bytes = wire_limit != 0 ? wire_limit : (std::numeric_limits<std::size_t>::max)();
                    raw_encoded_view = co_await storage_.services_.read_all_wire_request_body(
                        raw_encoded_,
                        raw_encoded_reservation_,
                        max_wire_bytes,
                        next_step_or_timeout(steps, "request body read"));
                    raw_encoded_eof_ = true;
                    in_memory_consumed_ = true;
                } else {
                    for (;;) {
                        const auto chunk = co_await storage_.services_.wire_request_body()->read(next_step_or_timeout(steps, "request body read"));
                        if (!chunk) {
                            raw_encoded_eof_ = true;
                            in_memory_consumed_ = true;
                            break;
                        }
                        if (wire_limit != 0 && chunk->size() > wire_limit - raw_encoded_.size()) {
                            throw make_http_protocol_error(http_request_body_failure::too_large);
                        }
                        inbound_append(raw_encoded_, raw_encoded_reservation_, as_chars(*chunk));
                    }
                    raw_encoded_view = raw_encoded_;
                }
            } else {
                raw_encoded_view = raw_encoded_.empty() && storage_.services_.wire_request_body() == nullptr
                    ? as_chars(request_->body_bytes())
                    : std::string_view(raw_encoded_);
            }
            const auto& codings = *offload_coding_;
            const std::span<const http_content_coding> coding_span(codings.data(), codings.size());
            auto* const account = storage_.services_.inbound_buffers();
            if (!offload_needed_ && raw_encoded_view.size() <= inline_request_decode_bytes) {
                auto inline_decoded = decode_accounted_http_content(coding_span, raw_encoded_view, inline_request_decode_bytes, account);
                if (inline_decoded.has_value()) {
                    commit_decoded_body(std::move(*inline_decoded));
                    co_return std::string_view(storage_.decoded_body_);
                }
                if (inline_decoded.error() != http_content_decode_error::decoded_size_exceeded) {
                    throw make_http_protocol_error(inline_decoded.error(), http_coding_field::content_encoding);
                }
                offload_needed_ = true;
            }
            // Retain or charge the encoded payload in owned storage so no
            // uncharged duplicate buffer crosses the blocking-pool boundary.
            if (raw_encoded_.empty() && !raw_encoded_view.empty()) {
                inbound_append(raw_encoded_, raw_encoded_reservation_, raw_encoded_view);
            }
            const auto step_options = next_step_or_timeout(steps, "request body read");
            const operation_deadline offload_deadline(step_options.timeout_);
            const linked_operation_options offload_options(step_options, storage_.services_.stop_token());
            if (offload_options.options().stop_token_.stop_requested()) {
                operation_interrupt::throw_cause(operation_interrupt_cause::cancelled, "request body read");
            }
            if (offload_deadline.expired()) {
                operation_interrupt::throw_cause(operation_interrupt_cause::timed_out, "request body read");
            }
            std::string offload_encoded;
            inbound_buffer_reservation offload_copy_reservation(account);
            const bool moved_raw_encoded = !step_options.timeout_.has_value() && !step_options.stop_token_.has_state();
            if (moved_raw_encoded) {
                offload_encoded = std::move(raw_encoded_);
            } else if (!raw_encoded_.empty()) {
                inbound_append(offload_encoded, offload_copy_reservation, raw_encoded_);
            }
            std::size_t offload_budget_bytes = 0;
            inbound_buffer_reservation offload_work_reservation(account);
            if (account != nullptr) {
                offload_budget_bytes = (std::min)(estimate_offload_decode_budget(coding_span, effective_limit), account->available());
                if (offload_budget_bytes == 0) {
                    if (moved_raw_encoded) {
                        raw_encoded_ = std::move(offload_encoded);
                    }
                    throw inbound_buffer_limit_error();
                }
                offload_work_reservation.resize_to(offload_budget_bytes);
            }
            struct offload_decode_outcome final {
                std::string encoded_;
                tl::expected<std::string, http_content_decode_error> decoded_;
            };
            auto result = co_await run_blocking_joined(
                storage_.services_.worker(),
                [codings, encoded = std::move(offload_encoded), effective_limit, offload_budget_bytes]() mutable {
                const std::span<const http_content_coding> span(codings.data(), codings.size());
                if (offload_budget_bytes == 0) {
                    auto decoded = decode_accounted_http_content(span, encoded, effective_limit, nullptr);
                    return offload_decode_outcome{std::move(encoded), std::move(decoded)};
                }
                inbound_buffer_budget local_budget(offload_budget_bytes);
                inbound_buffer_account local_account(local_budget, offload_budget_bytes);
                auto decoded = decode_accounted_http_content(span, encoded, effective_limit, &local_account);
                return offload_decode_outcome{std::move(encoded), std::move(decoded)};
            },
                offload_options.options());
            offload_work_reservation.clear();
            offload_copy_reservation.clear();
            if (moved_raw_encoded && !result.completed()) {
                inbound_discard(raw_encoded_, raw_encoded_reservation_);
            }
            if (result.status() == blocking_status::timed_out) {
                operation_interrupt::throw_cause(operation_interrupt_cause::timed_out, "request body read");
            }
            if (result.status() == blocking_status::cancelled) {
                operation_interrupt::throw_cause(operation_interrupt_cause::cancelled, "request body read");
            }
            auto outcome = std::move(result).take_value();
            if (moved_raw_encoded) {
                // Restore retry input before observing cancellation or timeout.
                raw_encoded_ = std::move(outcome.encoded_);
            }
            if (offload_options.options().stop_token_.stop_requested()) {
                operation_interrupt::throw_cause(operation_interrupt_cause::cancelled, "request body read");
            }
            if (offload_deadline.expired()) {
                operation_interrupt::throw_cause(operation_interrupt_cause::timed_out, "request body read");
            }
            if (!outcome.decoded_.has_value()) {
                throw make_http_protocol_error(outcome.decoded_.error(), http_coding_field::content_encoding);
            }
            commit_decoded_body(std::move(*outcome.decoded_));
            co_return std::string_view(storage_.decoded_body_);
        }
        while (!eof_reached_) {
            require_request_body_read(steps);
            const auto chunk = co_await read_chunk_unlocked(steps);
            if (!chunk) {
                break;
            }
            if (chunk->size() > effective_limit - storage_.decoded_body_.size()) {
                throw make_http_protocol_error(http_request_body_failure::too_large);
            }
            inbound_append(storage_.decoded_body_, storage_.decoded_body_reservation_, as_chars(*chunk));
        }
        phase_ = stream_phase::buffered;
        co_return std::string_view(storage_.decoded_body_);
    } catch (...) {
        note_failure(steps);
        throw;
    }
}

task<void> decoded_request_body_stream::discard(operation_options operation) {
    auto lane = acquire_operation_lane(operation_active_, "buffered request body operation is already active");
    if (phase_ == stream_phase::failed) {
        throw std::logic_error("request body consumption previously failed");
    }
    const operation_steps steps(std::move(operation));
    require_request_body_read(steps);
    if (phase_ == stream_phase::buffered || phase_ == stream_phase::discarded) {
        co_return;
    }
    try {
        if (auto* wire = storage_.services_.wire_request_body()) {
            while (co_await wire->read(next_step_or_timeout(steps, "request body read"))) {
            }
        }
        clear_staged_buffers();
        in_memory_consumed_ = true;
        eof_reached_ = true;
        phase_ = stream_phase::discarded;
    } catch (...) {
        note_failure(steps);
        throw;
    }
}

}  // namespace detail

namespace {

template <typename result_type>
task<result_type> read_request_body(const context& context_value, operation_options operation) {
    const auto view = co_await detail::context_access::request_body_stream(context_value).read_all_buffered(std::move(operation));
    if constexpr (std::is_same_v<result_type, std::span<const std::byte>>) {
        co_return as_bytes(view);
    } else {
        co_return result_type(view);
    }
}

task<std::vector<multipart_part>> read_request_multipart(const context& context_value, operation_options operation) {
    const auto boundary = get_multipart_boundary(detail::context_access::request(context_value));
    const auto request_body = co_await detail::context_access::request_body_stream(context_value).read_all_buffered(std::move(operation));
    auto parsed = parse_multipart_body(request_body, {.boundary_ = boundary});
    if (!parsed) {
        throw make_http_protocol_error(parsed.error());
    }
    co_return std::move(*parsed);
}

task<void> discard_request_body(const context& context_value, operation_options operation) {
    return detail::context_access::request_body_stream(context_value).discard(std::move(operation));
}

}  // namespace

std::string_view context_request::method() const noexcept {
    return context_->request_.method();
}

http_known_method context_request::known_method() const noexcept {
    return context_->request_.known_method();
}

std::string_view context_request::path() const noexcept {
    return context_->request_.path();
}

std::string_view context_request::scheme() const noexcept {
    return context_->request_.scheme();
}

std::string_view context_request::authority() const noexcept {
    return context_->request_.authority();
}

std::string_view context_request::target() const noexcept {
    return context_->request_.target();
}

http_protocol_version context_request::protocol_version() const noexcept {
    return context_->request_.protocol_version();
}

http_request_target_form context_request::target_form() const noexcept {
    return context_->request_.target_form();
}

std::string_view context_request::route_path() const noexcept {
    return context_->route_path_;
}

http_priority context_request::priority() const noexcept {
    if (const auto* update = context_->runtime_services().request_priority_update(); update != nullptr && *update) {
        return **update;
    }
    const auto parsed_value = parse_http_priority(context_->request_.headers());
    return parsed_value ? parsed_value->request_priority() : http_priority{};
}

std::optional<std::string_view> context_request::header(std::string_view name) const {
    return context_->request_.header(name);
}

template <typename host_type>
const http_field_block& request_exchange<host_type>::trailers() const& noexcept {
    if (const auto* trailers = exchange().runtime_services().request_trailers()) {
        return trailers->fields();
    }
    static const http_field_block empty;
    return empty;
}

template <typename host_type>
std::optional<std::string_view> request_exchange<host_type>::trailer(std::string_view name) const& noexcept {
    const auto* trailers = exchange().runtime_services().request_trailers();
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

const request_name_value_list& context_request::header_fields() const {
    auto& cache = context_->request_storage().headers_;
    if (!cache) {
        cache.emplace(detail::request_name_value_list_access::borrow_headers(context_->request_.headers()));
    }
    return *cache;
}

const request_name_value_list& context_request::query_fields() const {
    const auto raw_query = context_->request_.query_string();
    if (raw_query.empty()) {
        return empty_request_fields();
    }
    auto& cache = context_->request_storage().query_;
    return (cache ? *cache : cache.emplace(raw_query)).fields();
}

std::optional<std::string_view> context_request::query(std::string_view name) const {
    const auto raw_query = context_->request_.query_string();
    if (raw_query.empty()) {
        return std::nullopt;
    }
    auto& storage = context_->request_storage();
    if (storage.query_) {
        return storage.query_->fields().get(name);
    }
    const auto result = lookup_raw_query(raw_query, name, storage, query_lookup::first);
    return result.status_ == unique_lookup_status::found ? std::optional(result.value_) : std::nullopt;
}

std::span<const std::string_view> context_request::queries(std::string_view name) const {
    auto& cache = context_->request_storage().query_;
    if (cache) {
        return cache->values(name);
    }
    const auto raw_query = context_->request_.query_string();
    if (raw_query.empty() || !query_may_contain(raw_query, name)) {
        return {};
    }
    return cache.emplace(raw_query).values(name);
}

http_unique_field_lookup context_request::unique_query(std::string_view name) const {
    const auto raw_query = context_->request_.query_string();
    if (raw_query.empty()) {
        return {};
    }
    auto& storage = context_->request_storage();
    if (storage.query_) {
        return storage.query_->fields().unique(name);
    }
    return lookup_raw_query(raw_query, name, storage, query_lookup::unique);
}

std::optional<std::string_view> context_request::cookie(std::string_view name) const {
    if (const auto& cache = context_->request_storage().cookies_) {
        return cache->get(name);
    }
    return context_->request_.cookie(name);
}

http_unique_field_lookup context_request::unique_cookie(std::string_view name) const {
    if (const auto& cache = context_->request_storage().cookies_) {
        return cache->unique(name);
    }
    return detail::unique_request_cookie(context_->request_, name);
}

http_unique_field_lookup context_request::unique_header(std::string_view name) const {
    return context_->request_.unique_header(name);
}

const request_name_value_list& context_request::cookie_fields() const {
    auto& cache = context_->request_storage().cookies_;
    if (cache) {
        return *cache;
    }
    return cache.emplace(detail::request_name_value_list_access::make(detail::request_cookie_fields(context_->request_)));
}

const request_name_value_list& context_request::param_fields() const {
    if (context_->param_count_ == 0) {
        return empty_request_fields();
    }
    return *ensure_route_params(context_->param_names_, context_->param_values_, context_->param_count_, context_->request_storage(), route_param_cache_mode::field_list);
}

std::optional<std::string_view> context_request::param(std::string_view name) const {
    if (context_->param_count_ == 0) {
        return std::nullopt;
    }
    if (const auto* fields = ensure_route_params(context_->param_names_, context_->param_values_, context_->param_count_, context_->request_storage(), route_param_cache_mode::decoded_only)) {
        return fields->get(name);
    }
    for (std::size_t i = context_->param_count_; i > 0; --i) {
        if (context_->param_names_[i - 1] == name) {
            return context_->param_values_[i - 1];
        }
    }
    return std::nullopt;
}

namespace {

template <typename offer_type>
std::optional<std::string_view> select_offer(context_request::negotiable_field field, std::span<const offer_type> supported, std::span<const http_header_view> headers) noexcept {
    using negotiable_field = context_request::negotiable_field;
    if (supported.empty()) {
        return std::nullopt;
    }

    const bool media_type = field == negotiable_field::media_type;
    const bool encoding = field == negotiable_field::encoding;
    const auto header_name = negotiation_header_name(field);
    const auto token_mode = field == negotiable_field::language ? http_accept_token_match_mode::language_prefix : http_accept_token_match_mode::charset;

    static constexpr std::size_t inline_value_capacity = 8;
    std::array<std::string_view, inline_value_capacity> inline_values{};
    std::size_t matching_count = 0;
    bool saw_header = false;
    for (const auto& header_field : headers) {
        if (!http_ascii_equals_ignore_case(header_field.name(), header_name)) {
            continue;
        }
        saw_header = true;
        if (header_field.value().empty()) {
            continue;
        }
        if (matching_count < inline_values.size()) {
            inline_values[matching_count] = header_field.value();
        }
        ++matching_count;
    }
    if (!saw_header) {
        return supported.front();
    }
    if (matching_count == 0 && !encoding) {
        return std::nullopt;
    }
    std::optional<std::string_view> best;
    int best_quality = 0;
    const bool use_inline_values = matching_count <= inline_values.size();
    for (const std::string_view offered : supported) {
        http_accept_match match;
        http_accepted_encoding_quality encoding_quality;
        const auto accumulate = [&](std::string_view field_value) noexcept {
            if (media_type) {
                match.update_media_type(field_value, offered);
            } else if (encoding) {
                encoding_quality.update(field_value, offered);
            } else {
                match.update_token(field_value, offered, token_mode);
            }
        };
        if (use_inline_values) {
            for (std::size_t i = 0; i < matching_count; ++i) {
                accumulate(inline_values[i]);
            }
        } else {
            for (const auto& header_field : headers) {
                if (http_ascii_equals_ignore_case(header_field.name(), header_name) && !header_field.value().empty()) {
                    accumulate(header_field.value());
                }
            }
        }
        const auto quality = encoding ? encoding_quality.quality(http_ascii_equals_ignore_case(offered, "identity")) : match.quality();
        if (quality == 0) {
            continue;
        }
        // Strictly greater, so `supported` order breaks the client's ties and
        // reads as the server's own preference.
        if (quality > best_quality) {
            best_quality = quality;
            best = offered;
        }
    }

    // An empty Accept-Encoding accepts identity; other empty negotiation fields
    // match no representation.
    return best;
}

}  // namespace

std::optional<std::string_view> context_request::negotiate(negotiable_field field, argument_list<std::string_view> offers) const noexcept {
    return select_offer(field, offers.span(), context_->request_.headers());
}

namespace detail {

tl::expected<std::optional<std::string_view>, request_param_error> try_request_param(const context& context_value, std::string_view name) {
    if (context_value.param_count_ == 0) {
        return std::optional<std::string_view>{};
    }
    bool invalid = false;
    if (const auto* fields = try_ensure_route_params(context_value.param_names_, context_value.param_values_, context_value.param_count_, context_value.request_storage(), route_param_cache_mode::decoded_only, invalid)) {
        return fields->get(name);
    }
    if (invalid) {
        return tl::unexpected(request_param_error(request_param_error_code::invalid_value, std::string(name), "invalid_param", "invalid route parameter"));
    }
    for (std::size_t i = context_value.param_count_; i > 0; --i) {
        if (context_value.param_names_[i - 1] == name) {
            return std::optional<std::string_view>{context_value.param_values_[i - 1]};
        }
    }
    return std::optional<std::string_view>{};
}

task<tl::expected<std::string_view, request_bind_error>> try_read_unscoped_request_body_text(context& context_value, operation_options operation) {
    try {
        co_return co_await read_request_body<std::string_view>(context_value, std::move(operation));
    } catch (const unsupported_request_content_coding& error) {
        co_return tl::unexpected(request_bind_error(http_status::unsupported_media_type, request_bind_error_code::unsupported_content_coding, "unsupported_content_coding", error.what(), {}, {}, std::string(error.accepted_codings())));
    } catch (const http_protocol_error& error) {
        const auto error_code = error.status() == http_status::content_too_large ? request_bind_error_code::payload_too_large : request_bind_error_code::invalid_format;
        co_return tl::unexpected(request_bind_error(error.status(), error_code, std::string(error.code()), std::string(error.what())));
    } catch (const inbound_buffer_limit_error& error) {
        co_return tl::unexpected(request_bind_error(http_status::service_unavailable, request_bind_error_code::buffer_limit_exceeded, "buffer_limit_exceeded", error.what()));
    } catch (const http_content_codec_error& error) {
        co_return tl::unexpected(request_bind_error(http_status::bad_request, request_bind_error_code::read_failed, "content_decoding_failed", error.what()));
    }
}

task<std::string_view> read_unscoped_request_body_text(context& context_value, operation_options operation) {
    return read_request_body<std::string_view>(context_value, std::move(operation));
}

upgraded_context& require_route_websocket_context(context& context_value) {
    return context_access::require_websocket_context(context_value);
}

websocket& require_route_websocket(context& context_value) {
    auto* ws = context_access::active_websocket(context_value);
    if (ws == nullptr) {
        throw std::logic_error("websocket session is not bound for this route");
    }
    return *ws;
}

upgraded_context& require_route_tunnel_context(context& context_value) {
    return context_access::require_tunnel_context(context_value);
}

http_tunnel& require_route_tunnel(context& context_value) {
    auto* tunnel = context_access::active_tunnel(context_value);
    if (tunnel == nullptr) {
        throw std::logic_error("tunnel session is not bound for this route");
    }
    return *tunnel;
}

}  // namespace detail

task<std::string_view> context::read_body_text(operation_options operation) & {
    return operation_scope_.attach(read_request_body<std::string_view>(*this, std::move(operation)));
}

task<std::span<const std::byte>> context::read_body_bytes(operation_options operation) & {
    return operation_scope_.attach(read_request_body<std::span<const std::byte>>(*this, std::move(operation)));
}

task<std::string> context::read_body(operation_options operation) & {
    return operation_scope_.attach(read_request_body<std::string>(*this, std::move(operation)));
}

std::optional<std::string_view> context_request::signed_cookie(signed_cookie_lookup_options options) const {
    const auto name = options.name_.view();
    const auto secret = options.secret_.view();
    // A missing or repeated name has no verifiable value. Still pass it
    // through the verifier so the local configuration is always checked.
    const auto stored = unique_cookie(name);
    return verify_signed_cookie_value(secret, name, stored.status_ == unique_lookup_status::found ? stored.value_ : std::string_view{});
}

task<std::vector<multipart_part>> context::read_multipart(operation_options operation) & {
    return operation_scope_.attach(read_request_multipart(*this, std::move(operation)));
}

task<void> context::discard_body(operation_options operation) & {
    return operation_scope_.attach(discard_request_body(*this, std::move(operation)));
}

body_reader& context::body_stream() & {
    return request_storage().body_stream_.facade();
}

template <typename host_type>
multipart_reader request_exchange<host_type>::multipart_stream() & {
    const auto& request = exchange().request_;
    require_streaming_identity_request_coding(request);
    const auto boundary = get_multipart_boundary(request);
    return multipart_reader(static_cast<host_type&>(*this).body_stream(), {.boundary_ = boundary});
}

template class request_exchange<context>;
template class request_exchange<request_stream>;

}  // namespace ruvia
