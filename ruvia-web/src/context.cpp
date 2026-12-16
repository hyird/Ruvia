#include "ruvia/context.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <cstring>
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
#include "http_content_decode.h"
#include "http_field_snapshot.h"
#include "http_request_admission.h"
#include "inline_storage.h"
#include "request_cookie.h"
#include "request_negotiation.h"
#include "response_coding_policy.h"
#include "response_header_batch.h"
#include "route_table.h"
#include "ruvia/binary_text_encoding.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/crypto.h"
#include "ruvia/decimal_text.h"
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
#include "ruvia/lane_lease.h"
#include "ruvia/middleware.h"
#include "ruvia/operation_abort.h"
#include "ruvia/operation_options.h"
#include "ruvia/outbound_bytes.h"
#include "ruvia/server_observation.h"
#include "ruvia/stop_token.h"
#include "ruvia/streaming.h"
#include "ruvia/task.h"
#include "ruvia/url_encoding.h"
#include "ruvia/worker_ref.h"
#include "transport_stream_end.h"

namespace ruvia {

namespace {

void apply_response_options(http_response& response, const response_options& options, std::optional<http_content_type> default_type = std::nullopt);

constexpr std::string_view sse_media_type = "text/event-stream";

[[nodiscard]] http_response make_owned_json_response(std::string&& body, const response_options& options) {
    auto response = detail::make_response(options, http_content_type::application_json);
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
    }
    co_return outcome;
}

[[nodiscard]] task<http_response> make_error_response_owned(context& context_value, http_error_value owned_info) {
    auto outcome = co_await make_error_response_outcome_owned(context_value, std::move(owned_info));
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
http_response request_exchange<host_type>::response_body(response_options options) const {
    return detail::make_response(options);
}

template <typename host_type>
http_response request_exchange<host_type>::response_body(outbound_bytes body, response_options options) const {
    auto response = detail::make_response(options);
    response.body(std::move(body).take_text());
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
    response.body(std::move(body).take_text());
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
        detail::http_response_header_batch_access::set_plain_text(context_value.response_state().stream_head());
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
    auto response = detail::make_response(options, http_content_type::text_html_utf8);
    response.body(std::move(body).take_text());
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
    return static_cast<host_type&>(*this).operation_scope_.attach(detail::context_access::file(exchange(), options, head));
}

template <typename host_type>
task<http_response> request_exchange<host_type>::static_file(const static_root_snapshot& root, static_file_response_options options, response_options head) & {
    return static_cast<host_type&>(*this).operation_scope_.attach(detail::context_access::static_file(exchange(), root, options, head));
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
task<void> request_exchange<host_type>::respond_error(http_error_view info, response_options extra) & {
    auto& context_value = exchange();
    validate_error_response_options(extra);
    if (context_value.committed()) {
        throw std::logic_error("response is already committed");
    }
    return static_cast<host_type&>(*this).operation_scope_.attach(respond_error_owned(context_value, info.to_owned(), detail::make_response(extra).take_headers()));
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
    return context_value.operation_scope_.attach(respond_error_owned_outcome(context_value, info.to_owned()));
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
    auto candidate = detail::make_response(head);
    auto& staged = stream_head();
    if (!candidate.headers().empty()) {
        detail::http_response_header_batch_access::apply_owned(staged, std::move(candidate).take_headers());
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
    return scope_.attach(write_owned(response.status(), http_field_snapshot::interim(response.headers()), std::move(operation), context_value));
}
task<void> http_interim_response_output::write_owned(http_status_code status, http_field_snapshot fields, operation_options operation, context& context_value) {
    auto lease = acquire_lane(output_active_, "interim response output is already active");
    if (final_committed_) {
        throw std::logic_error("the final response has already started");
    }
    const http_interim_response_head head(status, fields.view());
    operation_abort_guard interrupt(interrupts_, context_value.worker(), operation, &context_value, &context_access::reset_interrupted_request, "interim response write");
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
    auto lease = acquire_lane(output_active_, "interim response output is already active");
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
    // Freeze all borrowed slices before moving the body they may refer to.
    const auto field_limit = max_subrequest_header_bytes - options.method_.size() - options.target_.size();
    auto headers = detail::http_field_snapshot::subrequest(options.headers_.view(), field_limit);
    std::string method(options.method_);
    std::string target(options.target_);
    return operation_scope_.attach(dispatch_task(std::move(method), std::move(target), std::move(options.body_), std::move(headers), std::move(options.stop_token_)));
}

task<dispatch_response> context::dispatch_task(std::string method, std::string target, outbound_bytes body, detail::http_field_snapshot headers, ::ruvia::stop_token stop_token_value) {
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
    detail::http_response_tail tail(request, {});
    auto services = runtime_services().for_subrequest(stop);
    tail.bind_services(services);
    http_response response;
    const detail::http_request_admission_input input{.resolution_ = resolution};
    co_await tail.dispatch_buffered(routes, input, policy, services, response);
    if (detail::http_response_needs_not_acceptable(tail.coding_policy(), request, response) && !response.status().is_error()) {
        // Finish constructing the error arguments before suspension so MSVC LTCG can tail-transfer.
        const auto recovery_services = tail.effective_services(services);
        auto recovery = tail.effective_routes(routes).respond_error(request, detail::http_not_acceptable_coding_error(), recovery_services);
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

[[nodiscard]] bool form_query_name_matches(std::string_view raw_name, std::string_view name) noexcept {
    if (raw_name.size() < name.size()) {
        return false;
    }
    for (const char byte : name) {
        if (raw_name.empty() || consume_query_byte(raw_name) != byte) {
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

// All sparse lookups count the same nonempty wire pairs as enumeration.
template <typename visitor_type>
bool visit_query_matches(std::string_view raw_query, std::string_view name, const visitor_type& visit) {
    constexpr std::size_t probe_threshold = 64;
    if (raw_query.size() >= probe_threshold && !query_may_contain(raw_query, name)) {
        return true;
    }
    std::size_t index = 0;
    return visit_url_encoded_pairs(raw_query, [&](std::string_view key, std::string_view value) {
        const auto current = index++;
        return !form_query_name_matches(key, name) || visit(current, key, value);
    });
}

// The private permutation groups by length before comparing key bytes.
[[nodiscard]] std::strong_ordering compare_query_names(std::string_view left, std::string_view right) noexcept {
    return left.size() == right.size() ? left <=> right : left.size() <=> right.size();
}

[[nodiscard]] bool query_name_less(std::string_view left, std::string_view right) noexcept {
    return compare_query_names(left, right) < 0;
}

// Literal slices borrow the wire. Only percent triplets shrink.
[[nodiscard]] std::size_t query_decode_bytes(std::string_view input) noexcept {
    std::size_t escapes = 0;
    bool plus = false;
    for (const char byte : input) {
        escapes += static_cast<std::size_t>(byte == '%');
        plus |= byte == '+';
    }
    return plus || escapes != 0 ? input.size() - 2 * escapes : 0;
}

[[nodiscard]] http_unique_field_lookup lookup_query(std::string_view raw_query, std::string_view name, context_request_storage& storage, query_lookup mode) {
    auto& cache = storage.query_;
    if (cache) {
        if (const auto group = cache->cached_values(name)) {
            if (group->empty()) {
                return {};
            }
            if (mode == query_lookup::unique && group->size() != 1) {
                return {.status_ = unique_lookup_status::repeated, .value_ = {}};
            }
            return {.status_ = unique_lookup_status::found, .value_ = group->front()};
        }
        if (const auto* fields = cache->materialized()) {
            if (mode == query_lookup::unique) {
                return fields->unique(name);
            }
            if (const auto value = fields->get(name)) {
                return {.status_ = unique_lookup_status::found, .value_ = *value};
            }
            return {};
        }
    }

    http_unique_field_lookup field;
    std::size_t index = 0;
    // Resolve multiplicity first: a repeated unique lookup never decodes a value.
    visit_query_matches(raw_query, name, [&](std::size_t current, std::string_view, std::string_view value) noexcept {
        field.add_occurrence(value);
        index = current;
        return mode == query_lookup::unique && field.status_ != unique_lookup_status::repeated;
    });
    if (field.status_ == unique_lookup_status::found) {
        if (const auto bytes = query_decode_bytes(field.value_)) {
            field.value_ = (cache ? *cache : cache.emplace()).decode_value(raw_query, index, field.value_, bytes);
        }
    }
    return field;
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

[[nodiscard]] std::string_view decode_query_component(std::string_view input, char*& cursor) noexcept {
    const auto* begin = cursor;
    while (!input.empty()) {
        *cursor++ = consume_query_byte(input);
    }
    return {begin, cursor};
}

}  // namespace

char* request_query_cache::reserve_decoded(std::size_t size, std::unique_ptr<char[]>& spill) {
    auto& used = std::get<sparse_fields>(fields_).inline_used_;
    if (size > inline_bytes_.size() - used) {
        spill = std::make_unique_for_overwrite<char[]>(size);
        return spill.get();
    }
    auto* const start = inline_bytes_.data() + used;
    used += size;
    return start;
}

std::string_view request_query_cache::decode_value(std::string_view raw_query, std::size_t index, std::string_view value, std::size_t bytes) & {
    auto& sparse = std::get<sparse_fields>(fields_);
    if (sparse.decoded_index_ != std::string_view::npos) {
        return sparse.decoded_index_ == index ? sparse.decoded_value_ : fields(raw_query)[index].value();
    }
    auto* cursor = reserve_decoded(bytes, scalar_bytes_);
    sparse.decoded_index_ = index;
    sparse.decoded_value_ = decode_query_component(value, cursor);
    return sparse.decoded_value_;
}

const request_name_value_list& request_query_cache::fields(std::string_view raw_query) & {
    if (const auto* list = materialized()) {
        return *list;
    }
    const auto& sparse = std::get<sparse_fields>(fields_);
    const auto decoded_index = sparse.decoded_index_;
    std::unique_ptr<char[]> bytes;
    std::vector<http_header_view> fields;
    const auto pair_count = query_field_count(raw_query);
    fields.reserve(pair_count);
    // For short lists, inspecting components directly is cheaper than
    // probing the whole query before splitting it.
    constexpr std::size_t probe_threshold = 4;
    const bool measure_components = pair_count < probe_threshold || raw_query.find('%') != std::string_view::npos || raw_query.find('+') != std::string_view::npos;
    std::size_t capacity = 0;
    std::size_t first_encoded = 0;
    std::size_t end_encoded = 0;
    const auto measure = [&](std::string_view input) noexcept {
        if (const auto size = query_decode_bytes(input)) {
            if (capacity == 0) {
                first_encoded = fields.size();
            }
            end_encoded = fields.size() + 1;
            capacity += size;
        }
    };
    (void)visit_url_encoded_pairs(raw_query, [&](std::string_view key, std::string_view value) {
        if (measure_components) {
            measure(key);
            if (fields.size() == decoded_index) {
                value = sparse.decoded_value_;
            } else {
                measure(value);
            }
        }
        fields.emplace_back(key, value);
    });
    if (capacity != 0) {
        auto* cursor = reserve_decoded(capacity - sparse.group_bytes_, bytes);
        const auto decode_form = [&](std::string_view input) noexcept {
            return has_url_encoding(input, url_decode_mode::form) ? decode_query_component(input, cursor) : input;
        };
        // Start at each selected group's first occurrence, even if literal.
        // Its views are already decoded and must never be interpreted as wire.
        std::span<const std::string_view> first;
        std::span<const std::string_view> second;
        if (sparse.group_bytes_ != 0) {
            first = first_.view();
            first_encoded = (std::min)(first_encoded, first_.first_field_);
            if (more_) {
                second = more_->second_.view();
                first_encoded = (std::min)(first_encoded, more_->second_.first_field_);
            }
        }
        for (std::size_t i = first_encoded; i < end_encoded; ++i) {
            auto& field = fields[i];
            const auto key = decode_form(field.name());
            const auto reuse = [&](const value_group& group, std::span<const std::string_view>& pending) {
                if (pending.empty() || i < group.first_field_ || (i != group.first_field_ && key != fields[group.first_field_].name())) {
                    return false;
                }
                field = http_header_view{key, pending.front()};
                pending = pending.subspan(1);
                return true;
            };
            if (!reuse(first_, first) && !(more_ && reuse(more_->second_, second))) {
                field = http_header_view{key, i == decoded_index ? field.value() : decode_form(field.value())};
            }
        }
    }
    return fields_.emplace<expanded_fields>(std::move(bytes), request_name_value_list_access::make(std::move(fields))).list_;
}

std::span<const std::string_view> request_query_cache::value_group::view() const& noexcept {
    if (const auto* single = std::get_if<std::string_view>(&items_)) {
        return {single, 1};
    }
    if (const auto* pair = std::get_if<value_pair>(&items_)) {
        return *pair;
    }
    return std::get<std::vector<std::string_view>>(items_);
}

std::optional<std::span<const std::string_view>> request_query_cache::cached_values(std::string_view name) const& noexcept {
    if (first_.first_field_ == std::string_view::npos) {
        return std::nullopt;
    }
    if (const auto* sparse = std::get_if<sparse_fields>(&fields_)) {
        if (form_query_name_matches(sparse->first_name_, name)) {
            return first_.view();
        }
        if (more_ && form_query_name_matches(std::get<std::string_view>(more_->remaining_), name)) {
            return more_->second_.view();
        }
        return std::nullopt;
    }

    const auto fields = std::get<expanded_fields>(fields_).list_.entries();
    if (fields[first_.first_field_].name() == name) {
        return first_.view();
    }
    if (!more_) {
        return std::nullopt;
    }
    if (fields[more_->second_.first_field_].name() == name) {
        return more_->second_.view();
    }
    if (const auto* single = std::get_if<single_field>(&more_->remaining_)) {
        return std::span(&single->value_, fields[single->index_].name() == name ? 1U : 0U);
    }
    if (const auto* index = std::get_if<value_index>(&more_->remaining_)) {
        return indexed_values(*index, fields, name);
    }
    return std::nullopt;
}

std::span<const std::string_view> request_query_cache::collect_group(std::string_view raw_query, std::string_view name) & {
    // Gather wire views before publishing any pointers. The key always
    // borrows the request, never the caller's lookup argument.
    std::array<std::string_view, 16> prefix;
    std::size_t count = 0;
    std::size_t first_field = 0;
    std::string_view first_name;
    std::vector<std::string_view> overflow;
    std::size_t bytes = 0;
    bool all_encoded = true;
    auto* const sparse = std::get_if<sparse_fields>(&fields_);
    const auto collect = [&](std::size_t index, std::string_view key, std::string_view value) {
        if (count == 0) {
            first_field = index;
            first_name = key;
        }
        if (sparse && index != sparse->decoded_index_) {
            const auto size = query_decode_bytes(value);
            bytes += size;
            all_encoded &= size != 0;
        }
        if (count < prefix.size()) {
            prefix[count] = value;
        } else {
            if (count == prefix.size()) {
                constexpr std::size_t max_reserve = 4096 / sizeof(std::string_view);
                const auto remaining = sparse
                    ? query_field_count(raw_query.substr(static_cast<std::size_t>(key.data() - raw_query.data())))
                    : std::get<expanded_fields>(fields_).list_.size() - index;
                overflow.reserve((std::min)(max_reserve, count + remaining));
                overflow.assign(prefix.begin(), prefix.end());
            }
            overflow.push_back(value);
        }
        ++count;
        return true;
    };
    if (sparse) {
        visit_query_matches(raw_query, name, collect);
    } else {
        const auto fields = std::get<expanded_fields>(fields_).list_.entries();
        for (std::size_t i = 0; i < fields.size(); ++i) {
            if (fields[i].name() == name) {
                collect(i, fields[i].name(), fields[i].value());
            }
        }
    }
    if (count == 0) {
        return {};
    }
    if (count > 2 && count <= prefix.size()) {
        overflow.assign(prefix.data(), prefix.data() + count);
    }

    std::unique_ptr<additional_groups> more;
    if (first_.first_field_ != std::string_view::npos) {
        more = std::make_unique<additional_groups>();
        more->remaining_ = first_name;
    }
    auto& group = more ? more->second_ : first_;
    if (sparse) {
        auto values = count <= 2 ? std::span(prefix).first(count) : std::span(overflow);
        if (sparse->decoded_index_ == first_field) {
            values.front() = sparse->decoded_value_;
            values = values.subspan(1);
        }
        if (bytes != 0) {
            auto* cursor = reserve_decoded(bytes, group.bytes_);
            for (auto& value : values) {
                if (all_encoded || has_url_encoding(value, url_decode_mode::form)) {
                    value = decode_query_component(value, cursor);
                }
            }
            sparse->group_bytes_ += bytes;
        }
        if (!more) {
            sparse->first_name_ = first_name;
        }
    }
    // All allocations have succeeded. Publish into address-stable storage.
    if (more) {
        more_ = std::move(more);
    }
    group.first_field_ = first_field;
    if (count == 1) {
        return {&group.items_.emplace<std::string_view>(prefix.front()), 1};
    }
    if (count == 2) {
        return group.items_.emplace<value_pair>(value_pair{prefix[0], prefix[1]});
    }
    return group.items_.emplace<std::vector<std::string_view>>(std::move(overflow));
}

const request_query_cache::value_index& request_query_cache::index_remaining_values(std::span<const http_header_view> fields, std::size_t remaining) & {
    const auto& second = more_->second_;
    value_index index;
    index.values_ = std::make_unique_for_overwrite<std::string_view[]>(remaining);
    if (std::ranges::is_sorted(fields, {}, &http_header_view::name)) {
        // Both selected groups are contiguous. Skip their runs in wire order.
        std::size_t out = 0;
        for (std::size_t i = 0; i < fields.size();) {
            if (i == first_.first_field_) {
                i += first_.view().size();
            } else if (i == second.first_field_) {
                i += second.view().size();
            } else {
                index.values_[out++] = fields[i++].value();
            }
        }
    } else {
        index.order_ = std::make_unique_for_overwrite<std::size_t[]>(remaining);
        const auto key = [fields](std::size_t position) noexcept {
            return fields[position].name();
        };
        const auto first_name = key(first_.first_field_);
        const auto second_name = key(second.first_field_);
        std::size_t count = 0;
        for (std::size_t i = 0; i < fields.size(); ++i) {
            if (key(i) != first_name && key(i) != second_name) {
                index.order_[count++] = i;
            }
        }
        const std::span indices(index.order_.get(), remaining);
        if (!std::ranges::is_sorted(indices, query_name_less, key)) {
            std::ranges::sort(indices, [key](std::size_t left, std::size_t right) noexcept {
                const auto comparison = compare_query_names(key(left), key(right));
                return comparison == 0 ? left < right : comparison < 0;
            });
        }
        for (std::size_t i = 0; i < remaining; ++i) {
            index.values_[i] = fields[indices[i]].value();
        }
    }
    return more_->remaining_.emplace<value_index>(std::move(index));
}

std::span<const std::string_view> request_query_cache::indexed_values(const value_index& index, std::span<const http_header_view> fields, std::string_view name) const& noexcept {
    const auto& second = more_->second_;
    const auto first_size = first_.view().size();
    const auto second_size = second.view().size();
    if (index.order_) {
        const std::span order(index.order_.get(), fields.size() - first_size - second_size);
        const auto range = std::ranges::equal_range(order, name, query_name_less, [fields](std::size_t i) noexcept {
            return fields[i].name();
        });
        return {index.values_.get() + (range.begin() - order.begin()), range.size()};
    }
    const auto range = std::ranges::equal_range(fields, name, {}, &http_header_view::name);
    const auto begin = static_cast<std::size_t>(range.begin() - fields.begin());
    const auto skip = (begin > first_.first_field_ ? first_size : 0) + (begin > second.first_field_ ? second_size : 0);
    return {index.values_.get() + (begin - skip), range.size()};
}

std::span<const std::string_view> request_query_cache::values(std::string_view raw_query, std::string_view name) & {
    if (first_.first_field_ == std::string_view::npos) {
        return collect_group(raw_query, name);
    }
    if (const auto group = cached_values(name)) {
        return *group;
    }
    if (!more_) {
        return collect_group(raw_query, name);
    }
    // A miss must not decode unrelated fields or build a sorted index.
    std::size_t match = 0;
    if (const auto* list = materialized()) {
        const auto it = std::ranges::find(*list, name, &http_header_view::name);
        if (it == list->end()) {
            return {};
        }
        match = static_cast<std::size_t>(it - list->begin());
    } else if (visit_query_matches(raw_query, name, [&match](std::size_t index, std::string_view, std::string_view) noexcept {
        match = index;
        return false;
    })) {
        return {};
    }
    const auto entries = fields(raw_query).entries();
    const auto remaining = entries.size() - first_.view().size() - more_->second_.view().size();
    if (remaining == 1) {
        auto& single = more_->remaining_.emplace<single_field>(match, entries[match].value());
        return {&single.value_, 1};
    }
    return indexed_values(index_remaining_values(entries, remaining), entries, name);
}

}  // namespace detail

namespace {

[[nodiscard]] const request_name_value_list& empty_request_fields() noexcept {
    static const request_name_value_list empty = detail::request_name_value_list_access::make();
    return empty;
}

// Validate all captures together, including a wildcard not selected by the
// caller. Only multiple escaped values need descriptors to delimit their bytes.
[[nodiscard]] bool decode_route_params(std::span<const std::string_view> names, std::span<const std::string_view> values, detail::context_request_storage& storage) {
    auto& cache = storage.route_params_;
    std::bitset<detail::max_route_params> encoded;
    std::size_t capacity = 0;
    std::size_t decoded_index = values.size();
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (has_url_encoding(values[i], url_decode_mode::percent)) {
            encoded.set(i);
            decoded_index = i;
            // Captures are disjoint slices of the same request path.
            capacity += values[i].size();
        }
    }
    if (capacity == 0) {
        cache.emplace<std::size_t>(values.size());
        return true;
    }
    const bool multiple = encoded.count() > 1;
    auto fields = detail::request_name_value_list_access::make();
    if (multiple) {
        detail::request_name_value_list_access::reserve(fields, values.size());
    }
    auto& bytes = storage.decoded_route_params_;
    bytes.resize(capacity);
    std::size_t cursor = 0;
    for (std::size_t i = 0; i < values.size(); ++i) {
        auto value = values[i];
        if (encoded[i]) {
            const auto out = std::span<char>(bytes).subspan(cursor);
            const auto size = decode_url_bytes(value, out, names[i] == "*" ? url_decode_mode::path : url_decode_mode::percent);
            if (!size) {
                bytes.clear();
                cache.emplace<detail::route_param_status>(detail::route_param_status::invalid);
                return false;
            }
            value = std::string_view(out.data(), *size);
            cursor += *size;
        }
        if (multiple) {
            detail::request_name_value_list_access::push_back(fields, http_header_view{names[i], value});
        }
    }
    if (multiple) {
        cache.emplace<request_name_value_list>(std::move(fields));
    } else {
        bytes.resize(cursor);
        cache.emplace<std::size_t>(decoded_index);
    }
    return true;
}

// The route binding supplies two parallel spans. Keep the current binding
// separate from the request-owned bytes that survive materialization.
struct route_param_view final {
    std::span<const std::string_view> names_;
    std::span<const std::string_view> values_;
    detail::context_request_storage& storage_;

    [[nodiscard]] bool prepare() const {
        const auto* status = std::get_if<detail::route_param_status>(&storage_.route_params_);
        return !status || (*status == detail::route_param_status::unread && decode_route_params(names_, values_, storage_));
    }

    [[nodiscard]] std::string_view value_at(std::size_t index) const noexcept {
        if (const auto* decoded = std::get_if<std::size_t>(&storage_.route_params_)) {
            return index == *decoded ? std::string_view(storage_.decoded_route_params_) : values_[index];
        }
        return std::get<request_name_value_list>(storage_.route_params_)[index].value();
    }

    [[nodiscard]] std::optional<std::string_view> get(std::string_view name) const noexcept {
        for (std::size_t i = 0; i < names_.size(); ++i) {
            if (names_[i] == name) {
                return value_at(i);
            }
        }
        return std::nullopt;
    }
};

[[nodiscard]] multipart_boundary get_multipart_boundary(const http_request& request) {
    const auto boundary = parse_multipart_boundary(request.header("Content-Type").value_or(std::string_view{}));
    if (boundary) {
        return *boundary;
    }
    throw make_http_protocol_error(boundary.error());
}

inline constexpr std::size_t inline_request_decode_bytes = 64 * 1024;

// The field parser already omits identity tokens.
[[nodiscard]] http_content_coding_field_result parse_non_identity_codings(const http_request& request, detail::unsupported_request_content_coding::read_type read) {
    const auto parsed_coding = parse_http_request_content_coding(request);
    if (const auto* invalid = parsed_coding.invalid()) {
        throw http_protocol_error(invalid->status(), static_text{"invalid_content_encoding"}, "invalid request Content-Encoding");
    }
    if (parsed_coding.unsupported() != nullptr) {
        throw detail::unsupported_request_content_coding(read);
    }
    return parsed_coding;
}

void require_streaming_identity_request_coding(const http_request& request) {
    const auto parsed = parse_non_identity_codings(request, detail::unsupported_request_content_coding::read_type::streaming);
    if (!parsed.codings().empty()) {
        throw detail::unsupported_request_content_coding(detail::unsupported_request_content_coding::read_type::streaming);
    }
}

void require_request_body_read(const operation_steps& steps) {
    if (steps.interrupted_by(ruvia::operation_abort_cause::cancelled)) {
        ruvia::operation_abort_guard::throw_cause(ruvia::operation_abort_cause::cancelled, "request body read");
    }
    if (steps.interrupted_by(ruvia::operation_abort_cause::timed_out)) {
        ruvia::operation_abort_guard::throw_cause(ruvia::operation_abort_cause::timed_out, "request body read");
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
        // A layer can still own its dictionary while the next consumes its window.
        codec_peak = saturating_add(codec_peak, stage_codec);
    }
    return saturating_add(codec_peak, saturating_add(saturating_size_mul(max_decoded_bytes, 3), inline_request_decode_bytes));
}

// parse_non_identity_codings already produced a nonempty stack of supported codecs.
[[nodiscard]] tl::expected<std::string, http_content_decode_error> decode_accounted_http_content(std::span<const http_content_coding> codings, std::string_view input, std::size_t max_decoded_bytes, inbound_buffer_account* account) {
    if (input.empty()) {
        return std::string{};
    }
    request_codec_memory memory(account);
    inbound_buffer_reservation edges(account);
    edges.resize_to((codings.size() - 1) * detail::decode_edge_bytes);
    struct accounted_output final {
        inbound_buffer_reservation reservation_;
        std::string text_;
    } output{inbound_buffer_reservation(account), {}};
    const detail::decoded_content_sink sink{&output, [](void* raw, std::string_view chunk) {
        auto& target = *static_cast<accounted_output*>(raw);
        detail::inbound_append(target.text_, target.reservation_, chunk);
    }};
    const http_content_decode_options options{.max_decoded_bytes_ = max_decoded_bytes, .memory_ = memory.get()};
    if (const auto error = detail::decode_content_layers(codings, input, options, sink)) {
        return tl::unexpected(*error);
    }
    return std::move(output.text_);
}

}  // namespace

namespace detail {

class decoded_request_body_pipeline final {
public:
    decoded_request_body_pipeline(const context_services& services, std::span<const http_content_coding> codings) :
        codec_memory_(services.inbound_buffers()),
        windows_(services.inbound_buffers()),
        decoder_(codings, {.max_decoded_bytes_ = services.max_decoded_request_body_bytes(), .memory_ = codec_memory_.get()}, windows_),
        window_limit_(std::clamp(services.max_decoded_request_body_bytes(), std::size_t{1}, streamed_content_decoder::chunk_bytes)) {
        if (auto* account = services.inbound_buffers()) {
            window_limit_ = (std::min)(window_limit_, (std::max)(std::size_t{256}, account->available()));
        }
    }

    // Scratch never crosses a suspension. A small first chunk need not pin
    // a full output window until the next body read.
    [[nodiscard]] http_content_decode_result decode() {
        std::array<char, streamed_content_decoder::chunk_bytes> scratch;
        const auto target = output_.prepare(std::span(scratch).first(window_limit_));
        const auto step = decoder_.decode(pending_, target, window_limit_);
        if (const auto* chunk = step.get_if<decode_output>()) {
            return {step.consumed_bytes(), decode_output(output_.retain(chunk->text(), window_limit_, decoder_))};
        }
        return step;
    }

    request_codec_memory codec_memory_;
    inbound_buffer_reservation windows_;
    streamed_content_decoder decoder_;
    std::size_t window_limit_;
    streamed_content_decoder::window output_;
    // Borrows the request or raw_encoded_ between reads, never a live I/O buffer.
    std::string_view pending_;
};

decoded_request_body_stream::decoded_request_body_stream(context_request_storage& storage) noexcept :
    storage_(storage),
    facade_(make_body_reader_facade(storage.services_.worker(), *this)),
    raw_encoded_reservation_(storage.services_.inbound_buffers()) {}

decoded_request_body_stream::~decoded_request_body_stream() {
    inbound_discard(raw_encoded_, raw_encoded_reservation_);
}

void decoded_request_body_stream::ensure_initialized() {
    if (!content_coding_) {
        content_coding_.emplace(parse_non_identity_codings(*request_, unsupported_request_content_coding::read_type::decoded));
    }
}

void decoded_request_body_stream::commit_decoded_body(std::string decoded_value) {
    // Retire raw_encoded_ before charging storage_.decoded_body_ to avoid
    // transient double counting against the worker's inbound buffer budget.
    inbound_discard(raw_encoded_, raw_encoded_reservation_);
    content_coding_.reset();
    raw_encoded_eof_ = false;
    offload_needed_ = false;
    borrowed_body_.reset();
    const auto needed_bytes = inbound_string_heap_bytes(decoded_value);
    storage_.decoded_body_reservation_.resize_to(needed_bytes);
    storage_.decoded_body_ = std::move(decoded_value);
    storage_.decoded_body_reservation_.shrink_to(inbound_string_heap_bytes(storage_.decoded_body_));
    total_decoded_bytes_ = storage_.decoded_body_.size();
    eof_reached_ = true;
    phase_ = stream_phase::buffered;
}

void decoded_request_body_stream::clear_staged_buffers() noexcept {
    pipeline_.reset();
    content_coding_.reset();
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
    auto lane = acquire_lane(operation_active_, "request body read is already in progress");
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
        ensure_initialized();
        co_return co_await read_chunk_unlocked(steps);
    } catch (...) {
        note_failure(steps);
        throw;
    }
}

task<std::optional<std::span<const std::byte>>> decoded_request_body_stream::read_chunk_unlocked(const operation_steps& steps) {
    auto* const wire = storage_.services_.wire_request_body();
    const auto codings = content_coding_->codings();
    for (;;) {
        if (!pipeline_ || (!pipeline_->decoder_.has_pending_work() && pipeline_->pending_.empty())) {
            std::optional<byte_view> chunk;
            if (!raw_encoded_.empty()) {
                // An interrupted buffered read may already own a prefix or the entire wire body.
                chunk = as_bytes(raw_encoded_);
            } else if (wire != nullptr && !raw_encoded_eof_) {
                chunk = co_await wire->read(next_step_or_timeout(steps, "request body read"));
            } else if (wire == nullptr && phase_ == stream_phase::fresh && !request_->body_bytes().empty()) {
                chunk = request_->body_bytes();
            }
            phase_ = stream_phase::streaming;
            if (!chunk) {
                if (pipeline_) {
                    if (const auto failure = pipeline_->decoder_.finish_input()) {
                        throw make_http_protocol_error(*failure, http_coding_field::content_encoding);
                    }
                    pipeline_.reset();
                }
                inbound_discard(raw_encoded_, raw_encoded_reservation_);
                eof_reached_ = true;
                co_return std::nullopt;
            }
            if (codings.empty()) {
                const auto wire_limit = storage_.services_.route_body_limit();
                if (wire_limit != 0 && chunk->size() > wire_limit - total_decoded_bytes_) {
                    throw make_http_protocol_error(http_request_body_failure::too_large);
                }
                total_decoded_bytes_ += chunk->size();
                co_return chunk;
            }
            if (!pipeline_) {
                pipeline_ = std::make_unique<decoded_request_body_pipeline>(storage_.services_, codings);
            }
            pipeline_->pending_ = as_chars(*chunk);
        }

        auto& pending = pipeline_->pending_;
        const auto step = pipeline_->decode();
        pending.remove_prefix(step.consumed_bytes());
        if (pending.empty()) {
            pending = {};
            if (!raw_encoded_.empty()) {
                inbound_clear_retaining_small(raw_encoded_, raw_encoded_reservation_);
            }
        }
        if (const auto* output = step.get_if<decode_output>()) {
            // Only unconsumed transport bytes need owning across suspension.
            if (wire != nullptr && !pending.empty() && raw_encoded_.empty()) {
                inbound_append(raw_encoded_, raw_encoded_reservation_, pending);
                pending = raw_encoded_;
            }
            total_decoded_bytes_ += output->text().size();
            co_return output->bytes();
        }
        if (const auto* failure = step.get_if<http_content_decode_failure>()) {
            throw make_http_protocol_error(failure->error(), http_coding_field::content_encoding);
        }
    }
}

task<std::string_view> decoded_request_body_stream::read_all_buffered(operation_options operation) {
    auto lane = acquire_lane(operation_active_, "buffered request body operation is already active");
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
        ensure_initialized();
        if (content_coding_->codings().empty()) {
            if (phase_ == stream_phase::fresh && storage_.services_.wire_request_body() == nullptr && storage_.decoded_body_.empty()) {
                const auto raw = request_->body_bytes();
                if (raw.size() > effective_limit) {
                    throw make_http_protocol_error(http_request_body_failure::too_large);
                }
                borrowed_body_ = as_chars(raw);
                total_decoded_bytes_ = raw.size();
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
                eof_reached_ = true;
                phase_ = stream_phase::buffered;
                co_return borrowed_body_ ? *borrowed_body_ : std::string_view(storage_.decoded_body_);
            }
        } else if (phase_ == stream_phase::fresh && storage_.services_.worker().blocking_pool() != nullptr && effective_limit > inline_request_decode_bytes) {
            std::string_view raw_encoded_view;
            if (!raw_encoded_eof_) {
                if (storage_.services_.wire_request_body() == nullptr) {
                    raw_encoded_view = as_chars(request_->body_bytes());
                    raw_encoded_eof_ = true;
                } else if (storage_.services_.has_wire_read_all()) {
                    const auto max_wire_bytes = wire_limit != 0 ? wire_limit : (std::numeric_limits<std::size_t>::max)();
                    raw_encoded_view = co_await storage_.services_.read_all_wire_request_body(
                        raw_encoded_,
                        raw_encoded_reservation_,
                        max_wire_bytes,
                        next_step_or_timeout(steps, "request body read"));
                    raw_encoded_eof_ = true;
                } else {
                    for (;;) {
                        const auto chunk = co_await storage_.services_.wire_request_body()->read(next_step_or_timeout(steps, "request body read"));
                        if (!chunk) {
                            raw_encoded_eof_ = true;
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
            const auto& codings = *content_coding_;
            const auto coding_span = codings.codings();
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
                operation_abort_guard::throw_cause(operation_abort_cause::cancelled, "request body read");
            }
            if (offload_deadline.expired()) {
                operation_abort_guard::throw_cause(operation_abort_cause::timed_out, "request body read");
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
                const auto span = codings.codings();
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
                operation_abort_guard::throw_cause(operation_abort_cause::timed_out, "request body read");
            }
            if (result.status() == blocking_status::cancelled) {
                operation_abort_guard::throw_cause(operation_abort_cause::cancelled, "request body read");
            }
            auto outcome = std::move(result).take_value();
            if (moved_raw_encoded) {
                // Restore retry input before observing cancellation or timeout.
                raw_encoded_ = std::move(outcome.encoded_);
            }
            if (offload_options.options().stop_token_.stop_requested()) {
                operation_abort_guard::throw_cause(operation_abort_cause::cancelled, "request body read");
            }
            if (offload_deadline.expired()) {
                operation_abort_guard::throw_cause(operation_abort_cause::timed_out, "request body read");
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
    auto lane = acquire_lane(operation_active_, "buffered request body operation is already active");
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
    if (const auto priority = context_->runtime_services().request_priority()) {
        return *priority;
    }
    const auto parsed_value = parse_http_priority(context_->request_.headers());
    return parsed_value ? parsed_value->request_priority() : http_priority{};
}

std::optional<std::string_view> context_request::header(std::string_view name) const {
    return context_->request_.header(name);
}

template <typename host_type>
const http_header_block& request_exchange<host_type>::trailers() const& noexcept {
    if (const auto* trailers = exchange().runtime_services().request_trailers()) {
        return trailers->fields();
    }
    static const http_header_block empty;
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
    return (cache ? *cache : cache.emplace()).fields(raw_query);
}

std::optional<std::string_view> context_request::query(std::string_view name) const {
    const auto raw_query = context_->request_.query_string();
    if (raw_query.empty()) {
        return std::nullopt;
    }
    const auto result = detail::lookup_query(raw_query, name, context_->request_storage(), detail::query_lookup::first);
    return result.status_ == unique_lookup_status::found ? std::optional(result.value_) : std::nullopt;
}

std::span<const std::string_view> context_request::queries(std::string_view name) const {
    const auto raw_query = context_->request_.query_string();
    if (raw_query.empty()) {
        return {};
    }
    auto& cache = context_->request_storage().query_;
    return (cache ? *cache : cache.emplace()).values(raw_query, name);
}

http_unique_field_lookup context_request::unique_query(std::string_view name) const {
    const auto raw_query = context_->request_.query_string();
    if (raw_query.empty()) {
        return {};
    }
    return detail::lookup_query(raw_query, name, context_->request_storage(), detail::query_lookup::unique);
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
    auto& storage = context_->request_storage();
    const route_param_view params{{context_->param_names_, context_->param_count_}, {context_->param_values_, context_->param_count_}, storage};
    if (!params.prepare()) {
        throw http_protocol_error(http_status::bad_request, static_text{"invalid_param"}, "invalid route parameter");
    }
    if (const auto* fields = std::get_if<request_name_value_list>(&storage.route_params_)) {
        return *fields;
    }
    auto fields = detail::request_name_value_list_access::make();
    detail::request_name_value_list_access::reserve(fields, params.values_.size());
    for (std::size_t i = 0; i < params.values_.size(); ++i) {
        detail::request_name_value_list_access::push_back(fields, http_header_view{params.names_[i], params.value_at(i)});
    }
    return storage.route_params_.emplace<request_name_value_list>(std::move(fields));
}

std::optional<std::string_view> context_request::param(std::string_view name) const {
    if (context_->param_count_ == 0) {
        return std::nullopt;
    }
    const route_param_view params{{context_->param_names_, context_->param_count_}, {context_->param_values_, context_->param_count_}, context_->request_storage()};
    if (!params.prepare()) {
        throw http_protocol_error(http_status::bad_request, static_text{"invalid_param"}, "invalid route parameter");
    }
    return params.get(name);
}

std::optional<std::string_view> context_request::negotiate(negotiable_field field, argument_list<std::string_view> offers) const noexcept {
    if (offers.empty()) {
        return std::nullopt;
    }
    switch (field) {
        case negotiable_field::media_type:
            return detail::negotiate_request_media_type(context_->request_, offers.span());
        case negotiable_field::encoding:
            return detail::negotiate_request_encoding(context_->request_, offers.span());
        case negotiable_field::language:
            return detail::negotiate_request_token(context_->request_, offers.span(), http_accept_token_match_mode::language_prefix);
        case negotiable_field::charset:
            return detail::negotiate_request_token(context_->request_, offers.span(), http_accept_token_match_mode::charset);
    }
    return std::nullopt;
}

namespace detail {

tl::expected<std::optional<std::string_view>, request_param_error> try_request_param(const context& context_value, std::string_view name) {
    if (context_value.param_count_ == 0) {
        return std::optional<std::string_view>{};
    }
    const route_param_view params{{context_value.param_names_, context_value.param_count_}, {context_value.param_values_, context_value.param_count_}, context_value.request_storage()};
    if (!params.prepare()) {
        return tl::unexpected(request_param_error(request_param_error_code::invalid_value, std::string(name), "invalid_param", "invalid route parameter"));
    }
    return params.get(name);
}

task<tl::expected<std::string_view, request_bind_error>> try_read_unscoped_request_body_text(context& context_value, operation_options operation) {
    try {
        co_return co_await read_unscoped_request_body_text(context_value, std::move(operation));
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
    return context_access::request_body_stream(context_value).read_all_buffered(std::move(operation));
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

task<std::string_view> context::read_body_text_view(operation_options operation) & {
    return operation_scope_.attach(detail::read_unscoped_request_body_text(*this, std::move(operation)));
}

task<std::span<const std::byte>> context::read_body_bytes_view(operation_options operation) & {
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
    return operation_scope_.attach(request_storage_.body_stream_.discard(std::move(operation)));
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
