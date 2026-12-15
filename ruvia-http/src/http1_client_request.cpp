#include "ruvia/http1_client_request.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include "http1_client_output.h"
#include "http1_client_request_fields.h"
#include "http_connection_fields.h"
#include "http_field_kind.h"
#include "http_field_text.h"
#include "http_field_validation.h"
#include "http_message_framing_fields.h"
#include "http_uri_syntax.h"
#include "http_wire_writer.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http1_chunked_body.h"
#include "ruvia/http1_connection_plan.h"
#include "ruvia/http_authority.h"
#include "ruvia/http_connect_udp.h"
#include "ruvia/http_header.h"
#include "ruvia/http_message.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_expectation.h"
#include "ruvia/http_request_head_view.h"

namespace ruvia::detail {

// Validate every field and collect the facts the encoder needs. Returns false
// with `error` set on the first field that cannot be sent.
[[nodiscard]] bool analyze_http1_client_request_fields(std::span<const http_header_view> headers, http1_client_request_field_facts& facts, http1_client_request_prepare_error& error, http_request_field_source source) noexcept;

struct http1_client_request_prepare_result_access final {
    using result_type = http1_client_request_prepare_result;

    [[nodiscard]] static http1_client_exchange_state exchange_state(http_known_method method, http1_close_policy close_policy, http1_client_initial_content_state content_state, std::string offered_upgrade_protocols) noexcept {
        return http1_client_exchange_state(method, close_policy, content_state, std::move(offered_upgrade_protocols));
    }

    [[nodiscard]] static constexpr result_type buffer_too_small(std::size_t required_head_bytes) noexcept {
        return result_type(http1_client_request_buffer_too_small(required_head_bytes));
    }

    [[nodiscard]] static constexpr result_type failure(http1_client_request_prepare_error error) noexcept {
        return result_type(error);
    }

    [[nodiscard]] static result_type prepared(std::string_view head, http_request_content_plan content, bool continue_gated, http1_client_exchange_state state_value) noexcept {
        return result_type(prepared_http1_client_request(head, content, continue_gated, std::move(state_value)));
    }
};

}  // namespace ruvia::detail

namespace ruvia {
namespace {

constexpr std::string_view crlf = "\r\n";
constexpr std::string_view http11_request_line_suffix = " HTTP/1.1\r\n";
constexpr std::string_view host_prefix = "Host: ";
constexpr std::string_view content_length_prefix = "Content-Length: ";
constexpr std::string_view expect_prefix = "Expect: ";
constexpr std::string_view connection_close = "Connection: close\r\n";
constexpr std::string_view chunked_header = "Transfer-Encoding: chunked\r\n";

void append_authority(detail::http_raw_wire_sink& sink, std::string_view host, std::string_view port) noexcept {
    sink.append(host);
    if (!port.empty()) {
        sink.append(':');
        sink.append(port);
    }
}

struct request_head_write_plan final {
    std::string_view host_;
    std::string_view port_;
    std::string_view method_;
    // "http://" or "https://" ahead of the authority for absolute-form;
    // empty for origin-form.
    std::string_view absolute_scheme_;
    std::string_view target_;
    std::span<const http_header_view> headers_;
    std::string_view content_length_;
    bool connect_;
    bool explicit_content_;
    bool expect_continue_;
    bool generate_connection_close_;
};

[[nodiscard]] char* write_request_head(char* output, const request_head_write_plan& plan) noexcept {
    detail::http_raw_wire_sink sink(output);
    sink.append(plan.method_);
    sink.append(' ');
    if (plan.connect_) {
        append_authority(sink, plan.host_, plan.port_);
    } else {
        if (!plan.absolute_scheme_.empty()) {
            sink.append(plan.absolute_scheme_);
            append_authority(sink, plan.host_, plan.port_);
        }
        sink.append(plan.target_);
    }
    sink.append(http11_request_line_suffix);
    sink.append(host_prefix);
    append_authority(sink, plan.host_, plan.port_);
    sink.append(crlf);
    for (const auto& header : plan.headers_) {
        detail::emit_http1_field_line(sink, header.name(), header.value());
    }
    if (plan.explicit_content_ && plan.content_length_.empty()) {
        sink.append(chunked_header);
    } else if (plan.explicit_content_) {
        sink.append(content_length_prefix);
        sink.append(plan.content_length_);
        sink.append(crlf);
    }
    if (plan.expect_continue_) {
        sink.append(expect_prefix);
        sink.append(detail::http_continue_expectation_token);
        sink.append(crlf);
    }
    if (plan.generate_connection_close_) {
        sink.append(connection_close);
    }
    sink.append(crlf);
    return sink.position();
}

[[nodiscard]] bool is_valid_http1_close_policy(http1_close_policy policy) noexcept {
    switch (policy) {
        case http1_close_policy::allow_reuse:
        case http1_close_policy::close_after_response:
            return true;
    }
    return false;
}

[[nodiscard]] bool is_valid_http_client_request_expectation(http_client_request_expectation expectation) noexcept {
    switch (expectation) {
        case http_client_request_expectation::none:
        case http_client_request_expectation::continue_:
            return true;
    }
    return false;
}

[[nodiscard]] std::string own_offered_upgrade_protocols(std::span<const http_header_view> headers, const detail::http1_client_request_field_facts& facts) {
    if (facts.upgrade_field_count_ == 0) {
        return {};
    }
    if (facts.upgrade_field_count_ == 1) {
        return std::string(facts.first_upgrade_value_);
    }
    std::string result;
    result.reserve(facts.upgrade_value_bytes_);
    for (const auto& header : headers) {
        if (!http_ascii_equals_ignore_case(header.name(), "Upgrade")) {
            continue;
        }
        if (!result.empty()) {
            result.push_back(',');
        }
        result.append(header.value());
    }
    return result;
}

// Every request line, CONNECT included, rejects these wire policies first.
// CONNECT is always authority-form (RFC 9112 section 3.2.3).
[[nodiscard]] std::optional<http1_client_request_prepare_error> validate_wire_policy(http1_client_request_wire_policy policy, http_client_request_expectation expectation, bool connect) noexcept {
    if (!is_valid_http1_close_policy(policy.close_policy_)) {
        return http1_client_request_prepare_error::invalid_close_policy;
    }
    if (!is_valid_http_client_request_expectation(expectation)) {
        return http1_client_request_prepare_error::invalid_expectation;
    }
    if (!detail::is_valid_http_request_target_policy(policy.request_target_policy_)) {
        return http1_client_request_prepare_error::invalid_target;
    }
    switch (policy.target_form_) {
        case http1_request_target_form::origin:
            return std::nullopt;
        case http1_request_target_form::absolute:
            if (!connect) {
                return std::nullopt;
            }
            break;
    }
    return http1_client_request_prepare_error::invalid_target_form;
}

[[nodiscard]] std::optional<http1_client_request_prepare_error> validate_non_connect_request_line(std::string_view method, std::string_view target, http_known_method& known_method, http_request_target_policy target_policy = http_request_target_policy::strict_rfc3986) noexcept {
    if (!is_valid_http_method_token(method)) {
        return http1_client_request_prepare_error::invalid_method;
    }
    known_method = classify_http_method(method);
    if (!detail::is_valid_origin_or_asterisk_form_target(known_method, target, target_policy)) {
        return http1_client_request_prepare_error::invalid_target;
    }
    return std::nullopt;
}

// Normalizes the request's content plan to what the HTTP/1 wire carries:
// none, known length with borrowed bytes (Content-Length), or streaming
// (Content-Length when known, chunked otherwise). known_length(n) without
// bytes streams n bytes; known_length(0) is explicit empty content.
[[nodiscard]] constexpr http_request_content_plan http1_wire_content(const http_request_content_plan& content) noexcept {
    if (const auto* known = content.known_length_content()) {
        if (known->text()) {
            return content;
        }
        return known->length().value() == 0 ? http_request_content_plan::bytes(std::string_view{}) : http_request_content_plan::streaming(known->length());
    }
    return content;
}

[[nodiscard]] http1_client_request_prepare_result prepare_request(const http_origin_view& origin, std::string_view method, http_known_method known_method, std::string_view target, std::span<const http_header_view> headers, const http_request_content_plan& requested_content, http_client_request_expectation expectation, http_request_field_source field_source, const detail::http1_client_head_output& destination, http1_client_request_wire_policy policy, std::span<const http_header_view> connect_udp_headers = {}) {
    if (!detail::is_valid_http_request_field_source(field_source)) {
        return detail::http1_client_request_prepare_result_access::failure(http1_client_request_prepare_error::invalid_header);
    }
    const bool connect = known_method == http_known_method::connect;
    detail::http1_client_request_field_facts header_facts;
    http1_client_request_prepare_error error = http1_client_request_prepare_error::invalid_header;
    const auto content = http1_wire_content(requested_content);
    const bool explicit_content = content.without_content() == nullptr;
    const auto declared = content.declared_length();
    const bool has_declared_length = declared.has_value();
    const std::uint64_t declared_bytes = has_declared_length ? declared->value() : 0;
    const bool chunked = explicit_content && !has_declared_length;
    if (!detail::analyze_http1_client_request_fields(headers, header_facts, error, field_source)) {
        return detail::http1_client_request_prepare_result_access::failure(error);
    }
    // A sender that will generate trailer fields SHOULD declare them (RFC 9110
    // section 6.6.2); only chunked content has a trailer section.
    if (header_facts.has_trailer_ && !chunked) {
        return detail::http1_client_request_prepare_result_access::failure(http1_client_request_prepare_error::trailer_requires_chunked_content);
    }
    const bool expect_continue = expectation == http_client_request_expectation::continue_;
    const auto content_indication = explicit_content && (!has_declared_length || declared_bytes != 0) ? http_request_content_indication::will_follow : http_request_content_indication::no_content;
    if (!is_valid_http_client_expectation(expectation, content_indication)) {
        return detail::http1_client_request_prepare_result_access::failure(http1_client_request_prepare_error::expectation_without_content);
    }
    if (content_indication == http_request_content_indication::will_follow) {
        const auto content_semantics = classify_http_request_content_semantics(method);
        if (content_semantics == http_request_content_semantics::forbidden) {
            return detail::http1_client_request_prepare_result_access::failure(http1_client_request_prepare_error::content_forbidden_for_method);
        }
        // RFC 9110 section 9.3.7 requires the media description when generating
        // OPTIONS content, not when forwarding an already received request.
        if (field_source == http_request_field_source::generated && content_semantics == http_request_content_semantics::content_type_required && !header_facts.fields_.seen(detail::http_field_kind::content_type)) {
            return detail::http1_client_request_prepare_result_access::failure(http1_client_request_prepare_error::options_content_type_required);
        }
    }

    const bool generate_connection_close = policy.close_policy_ == http1_close_policy::close_after_response && !header_facts.connection_options_.close();
    const auto effective_close_policy = header_facts.connection_options_.close() || generate_connection_close ? http1_close_policy::close_after_response : http1_close_policy::allow_reuse;

    // Reuse each decimal token in measurement and emission. CONNECT uses the
    // same port token for both its authority target and generated Host field.
    std::array<char, max_decimal_size> port_buffer;
    const auto port_value = connect || origin.port() != (origin.scheme() == http_scheme::https ? std::uint16_t{443} : std::uint16_t{80}) ? format_decimal(port_buffer, origin.port().value()) : std::string_view{};
    const auto authority_bytes = origin.host().size() + (port_value.empty() ? 0 : 1 + port_value.size());
    std::array<char, max_decimal_size> content_length_buffer;
    const auto content_length_value = explicit_content && has_declared_length ? format_decimal(content_length_buffer, declared_bytes) : std::string_view{};
    // absolute-form names the origin as the generated Host does, so the two
    // authorities agree (RFC 9112 section 3.2); OPTIONS * keeps only the
    // authority, with an empty path (section 3.2.4).
    const auto absolute_scheme = connect || policy.target_form_ != http1_request_target_form::absolute
        ? std::string_view{}
        : origin.scheme() == http_scheme::https
        ? std::string_view{"https://"}
        : std::string_view{"http://"};
    const auto emitted_target = !absolute_scheme.empty() && target == "*" ? std::string_view{} : target;
    const std::size_t target_bytes = connect ? authority_bytes : (absolute_scheme.empty() ? 0 : absolute_scheme.size() + authority_bytes) + emitted_target.size();
    // The caller's fields are already charged; add the request line and the
    // generated fields to the same section budget.
    auto head_budget = header_facts.section_;
    const bool request_line_fits = head_budget.add(method.size()) && head_budget.add(1) && head_budget.add(target_bytes) && head_budget.add(http11_request_line_suffix.size());
    if (!request_line_fits ||
        !detail::charge_http1_wire_field(head_budget, host_prefix.size() + authority_bytes + crlf.size()) ||
        (chunked && !detail::charge_http1_wire_field(head_budget, chunked_header.size())) ||
        (explicit_content && !chunked && !detail::charge_http1_wire_field(head_budget, content_length_prefix.size() + content_length_value.size() + crlf.size())) ||
        (expect_continue && !detail::charge_http1_wire_field(head_budget, expect_prefix.size() + detail::http_continue_expectation_token.size() + crlf.size())) ||
        (generate_connection_close && !detail::charge_http1_wire_field(head_budget, connection_close.size())) ||
        !head_budget.add(crlf.size())) {
        return detail::http1_client_request_prepare_result_access::failure(http1_client_request_prepare_error::header_too_large);
    }
    if (!connect_udp_headers.empty() && !validate_http_connect_udp_request_to_send(http_protocol_version::http11, {.method_ = "GET", .protocol_ = "connect-udp", .authority_ = origin.host(), .target_ = target, .headers_ = connect_udp_headers}, policy.request_target_policy_)) {
        return detail::http1_client_request_prepare_result_access::failure(http1_client_request_prepare_error::invalid_header);
    }
    const auto head_bytes = head_budget.bytes();
    const auto* fixed = std::get_if<std::span<char>>(&destination);
    if (fixed != nullptr && fixed->size() < head_bytes) {
        return detail::http1_client_request_prepare_result_access::buffer_too_small(head_bytes);
    }

    // Upgrade is the only response-planning fact that cannot be reduced to a
    // fixed-size value. Own it before mutating the caller's output buffer so an
    // allocation failure leaves request preparation transactional.
    auto offered_upgrade_protocols = header_facts.upgrade_protocols_.has_protocol() ? own_offered_upgrade_protocols(headers, header_facts) : std::string();

    const auto content_state = expect_continue ? detail::http1_client_initial_content_state::awaiting_continue : (content_indication == http_request_content_indication::will_follow ? detail::http1_client_initial_content_state::pending : detail::http1_client_initial_content_state::complete);
    auto exchange_state = detail::http1_client_request_prepare_result_access::exchange_state(known_method, effective_close_policy, content_state, std::move(offered_upgrade_protocols));
    const request_head_write_plan write_plan{origin.host(), port_value, method, absolute_scheme, emitted_target, headers, content_length_value, connect, explicit_content, expect_continue, generate_connection_close};
    std::string_view head;
    if (fixed != nullptr) {
        const auto output = fixed->first(head_bytes);
        head = std::string_view(output.data(), head_bytes);
        detail::write_http_wire(output, detail::http_wire_inputs_overlap(head, headers, {method, target, origin.host()}), [&write_plan](char* cursor) noexcept {
            return write_request_head(cursor, write_plan);
        });
    } else {
        // The driver can allocate once, after measurement. No request view
        // borrows its buffer, so growth cannot invalidate an encoder input.
        const auto& [buffer, limit] = std::get<detail::http1_client_send_buffer>(destination);
        std::string_view tail;
        if (head_bytes < limit) {
            const auto bytes = detail::http1_immediate_content(content, expect_continue);
            if (bytes.size() <= limit - head_bytes) {
                tail = bytes;
            }
        }
        const auto output = detail::prepare_http1_client_write(buffer, head_bytes + tail.size());
        auto* const end = write_request_head(output.data(), write_plan);
        detail::check_http_wire_end(end, output.data() + head_bytes);
        detail::http_raw_wire_sink(end).append(tail);
        buffer.commit(output.size());
        head = std::string_view(output.data(), head_bytes);
    }
    return detail::http1_client_request_prepare_result_access::prepared(head, content, expect_continue, std::move(exchange_state));
}

// CONNECT (RFC 9110 section 9.3.6): the tunnel destination is the head's
// authority, which needs a non-empty, nonzero port, emitted in authority-form
// as both the request-target and the generated Host.
[[nodiscard]] http1_client_request_prepare_result prepare_connect_request(const http_request_head_view& request, const detail::http1_client_head_output& head_buffer, http1_client_request_wire_policy policy) {
    if (request.content_.without_content() == nullptr) {
        return detail::http1_client_request_prepare_result_access::failure(http1_client_request_prepare_error::content_forbidden_for_method);
    }
    if (!request.authority_.has_value()) {
        return detail::http1_client_request_prepare_result_access::failure(http1_client_request_prepare_error::invalid_connect_authority);
    }
    const auto parsed_value = parse_http_authority(*request.authority_);
    if (!parsed_value || parsed_value->port_kind() != http_authority_port_kind::value) {
        return detail::http1_client_request_prepare_result_access::failure(http1_client_request_prepare_error::invalid_connect_authority);
    }
    const auto tunnel_origin = http_origin_view::http({.host_ = parsed_value->host(), .port_ = *parsed_value->port()});
    if (tunnel_origin.port() == 0) {
        return detail::http1_client_request_prepare_result_access::failure(http1_client_request_prepare_error::invalid_connect_authority);
    }
    return prepare_request(tunnel_origin, "CONNECT", http_known_method::connect, {}, static_cast<std::span<const http_header_view>>(request.headers_), http_request_content_plan::none(), request.expectation_, request.field_source_, head_buffer, policy);
}

// RFC 9298 section 3.2: GET with Connection: Upgrade and Upgrade: connect-udp.
// The caller's fields may not carry either; Host remains owned by the writer
// and joins only the CONNECT-UDP validation.
[[nodiscard]] http1_client_request_prepare_result prepare_connect_udp_request(const http_origin_view& origin, const http_request_head_view& request, const detail::http1_client_head_output& head_buffer, http1_client_request_wire_policy policy) {
    if (request.content_.without_content() == nullptr) {
        return detail::http1_client_request_prepare_result_access::failure(http1_client_request_prepare_error::content_forbidden_for_method);
    }
    http_known_method known_method = http_known_method::unknown;
    if (const auto error = validate_non_connect_request_line("GET", request.target_, known_method, policy.request_target_policy_)) {
        return detail::http1_client_request_prepare_result_access::failure(*error);
    }
    const auto headers = static_cast<std::span<const http_header_view>>(request.headers_);
    const std::array upgrade_fields{
        http_header_view{detail::http_connection_field_name, detail::http_connection_upgrade_option},
        http_header_view{"Upgrade", "connect-udp"},
    };
    if (headers.size() > max_http_header_fields - upgrade_fields.size()) {
        return detail::http1_client_request_prepare_result_access::failure(http1_client_request_prepare_error::header_too_large);
    }
    for (const auto& field : headers) {
        if (http_ascii_equals_ignore_case(field.name(), "connection")) {
            return detail::http1_client_request_prepare_result_access::failure(http1_client_request_prepare_error::invalid_connection);
        }
        if (http_ascii_equals_ignore_case(field.name(), "upgrade")) {
            return detail::http1_client_request_prepare_result_access::failure(http1_client_request_prepare_error::invalid_upgrade);
        }
    }
    detail::http_header_descriptor_storage<http_header_view> staged_fields;
    staged_fields.reserve(headers.size() + upgrade_fields.size() + 1U);
    for (const auto& field : headers) {
        staged_fields.append(field);
    }
    for (const auto& field : upgrade_fields) {
        staged_fields.append(field);
    }
    staged_fields.append(http_header_view{"Host", origin.host()});
    const auto all_fields = staged_fields.view();
    const auto emitted_headers = all_fields.first(all_fields.size() - 1U);
    return prepare_request(origin, "GET", known_method, request.target_, emitted_headers, http_request_content_plan::none(), request.expectation_, request.field_source_, head_buffer, policy, all_fields);
}

}  // namespace

std::string_view http1_client_request_prepare_error_message(http1_client_request_prepare_error error) noexcept {
    switch (error) {
        case http1_client_request_prepare_error::invalid_method:
            return "invalid HTTP/1 client request method";
        case http1_client_request_prepare_error::invalid_target:
            return "invalid HTTP/1 client request target";
        case http1_client_request_prepare_error::invalid_connect_authority:
            return "invalid HTTP/1 CONNECT authority";
        case http1_client_request_prepare_error::unsupported_protocol:
            return "HTTP/1 client request protocol is unsupported";
        case http1_client_request_prepare_error::invalid_header:
            return "invalid HTTP/1 client request header";
        case http1_client_request_prepare_error::host_header_managed_by_writer:
            return "HTTP/1 client Host is managed by the writer";
        case http1_client_request_prepare_error::content_length_managed_by_writer:
            return "HTTP/1 client Content-Length is managed by the writer";
        case http1_client_request_prepare_error::transfer_encoding_unsupported:
            return "HTTP/1 client Transfer-Encoding is unsupported";
        case http1_client_request_prepare_error::trailer_requires_chunked_content:
            return "HTTP/1 client Trailer requires chunked request content";
        case http1_client_request_prepare_error::expect_header_managed_by_writer:
            return "HTTP/1 client Expect is managed by the writer";
        case http1_client_request_prepare_error::invalid_connection:
            return "invalid HTTP/1 client Connection header";
        case http1_client_request_prepare_error::invalid_upgrade:
            return "invalid HTTP/1 client Upgrade header";
        case http1_client_request_prepare_error::upgrade_connection_option_required:
            return "HTTP/1 Upgrade requires Connection: Upgrade";
        case http1_client_request_prepare_error::te_connection_option_required:
            return "HTTP/1 TE requires Connection: TE";
        case http1_client_request_prepare_error::expectation_without_content:
            return "Continue expectation requires non-empty request content";
        case http1_client_request_prepare_error::content_forbidden_for_method:
            return "request method forbids content";
        case http1_client_request_prepare_error::options_content_type_required:
            return "OPTIONS content requires Content-Type";
        case http1_client_request_prepare_error::header_too_large:
            return "HTTP/1 client request header is too large";
        case http1_client_request_prepare_error::invalid_close_policy:
            return "invalid HTTP/1 client close policy";
        case http1_client_request_prepare_error::invalid_expectation:
            return "invalid HTTP/1 client request expectation";
        case http1_client_request_prepare_error::invalid_target_form:
            return "invalid HTTP/1 client request target form";
    }
    return "invalid HTTP/1 client request";
}

http1_client_request_prepare_result prepare_http1_client_request(const http_origin_view& origin, const http_request_head_view& request, std::span<char> head_buffer, http1_client_request_wire_policy policy) {
    return detail::encode_http1_client_request(origin, request, head_buffer, policy);
}

http1_client_request_prepare_result detail::encode_http1_client_request(const http_origin_view& origin, const http_request_head_view& request, const http1_client_head_output& head_buffer, http1_client_request_wire_policy policy) {
    const auto kind = request.kind();
    if (const auto error = validate_wire_policy(policy, request.expectation_, kind == http_request_head_kind::connect)) {
        return detail::http1_client_request_prepare_result_access::failure(*error);
    }
    if (!kind.has_value()) {
        return detail::http1_client_request_prepare_result_access::failure(http1_client_request_prepare_error::unsupported_protocol);
    }
    switch (*kind) {
        case http_request_head_kind::regular: {
            http_known_method known_method = http_known_method::unknown;
            if (const auto error = validate_non_connect_request_line(request.method_, request.target_, known_method, policy.request_target_policy_)) {
                return detail::http1_client_request_prepare_result_access::failure(*error);
            }
            return prepare_request(origin, request.method_, known_method, request.target_, static_cast<std::span<const http_header_view>>(request.headers_), request.content_, request.expectation_, request.field_source_, head_buffer, policy);
        }
        case http_request_head_kind::connect:
            return prepare_connect_request(request, head_buffer, policy);
        case http_request_head_kind::protocol_upgrade:
            if (http_ascii_equals_ignore_case(*request.protocol_, "connect-udp")) {
                return prepare_connect_udp_request(origin, request, head_buffer, policy);
            }
            break;
        case http_request_head_kind::extended_connect:
            break;
    }
    return detail::http1_client_request_prepare_result_access::failure(http1_client_request_prepare_error::unsupported_protocol);
}

}  // namespace ruvia

namespace ruvia::detail {

bool analyze_http1_client_request_field(http_header_view header, detail::http_field_kind kind, http1_client_request_field_facts& facts, http1_client_request_prepare_error& error, http_request_field_source source) noexcept {
    const auto name = header.name();
    const auto value = header.value();
    if (!is_valid_http_header_name(name) || !is_valid_http_header_value(value)) {
        error = http1_client_request_prepare_error::invalid_header;
        return false;
    }
    // The HTTP/1 writer owns Host and refuses message framing it does not
    // generate; the remaining semantics are version-independent.
    switch (kind) {
        case detail::http_field_kind::host:
            error = http1_client_request_prepare_error::host_header_managed_by_writer;
            return false;
        case detail::http_field_kind::transfer_encoding:
            error = http1_client_request_prepare_error::transfer_encoding_unsupported;
            return false;
        default:
            break;
    }
    switch (detail::validate_request_field(kind, value, http_field_list_role::sender, facts.fields_, source)) {
        case detail::request_field_status::ok:
            break;
        case detail::request_field_status::invalid:
            error = http1_client_request_prepare_error::invalid_header;
            return false;
        case detail::request_field_status::managed_by_sender:
            error = kind == detail::http_field_kind::expect ? http1_client_request_prepare_error::expect_header_managed_by_writer : http1_client_request_prepare_error::content_length_managed_by_writer;
            return false;
    }
    if (kind == detail::http_field_kind::connection) {
        if (facts.connection_options_.parse_field(value, detail::http_connection_field_role::sender) != http_field_list_parse_status::ok) {
            error = http1_client_request_prepare_error::invalid_connection;
            return false;
        }
    } else if (kind == detail::http_field_kind::upgrade) {
        const auto role = source == http_request_field_source::forwarded ? http_field_list_role::recipient : http_field_list_role::sender;
        if (facts.upgrade_protocols_.parse_field(value, role) != http_field_list_parse_status::ok) {
            error = http1_client_request_prepare_error::invalid_upgrade;
            return false;
        }
        if (facts.upgrade_field_count_ == 0) {
            facts.first_upgrade_value_ = value;
        } else {
            ++facts.upgrade_value_bytes_;
        }
        facts.upgrade_value_bytes_ += value.size();
        ++facts.upgrade_field_count_;
    } else if (kind == detail::http_field_kind::te) {
        facts.has_te_ = true;
    } else if (kind == detail::http_field_kind::trailer) {
        facts.has_trailer_ = true;
    }

    if (!facts.section_.add_field(name, value)) {
        error = http1_client_request_prepare_error::header_too_large;
        return false;
    }
    return true;
}

bool finish_http1_client_request_fields(const http1_client_request_field_facts& facts, http1_client_request_prepare_error& error) noexcept {
    if (facts.upgrade_protocols_.has_field() && !facts.connection_options_.upgrade()) {
        error = http1_client_request_prepare_error::upgrade_connection_option_required;
        return false;
    }
    if (facts.has_te_ && !facts.connection_options_.te()) {
        error = http1_client_request_prepare_error::te_connection_option_required;
        return false;
    }
    return true;
}

bool analyze_http1_client_request_fields(std::span<const http_header_view> headers, http1_client_request_field_facts& facts, http1_client_request_prepare_error& error, http_request_field_source source) noexcept {
    for (const auto& header : headers) {
        if (!analyze_http1_client_request_field(header, detail::classify_http_field_name(header.name()).kind_, facts, error, source)) {
            return false;
        }
    }
    return finish_http1_client_request_fields(facts, error);
}

}  // namespace ruvia::detail

namespace ruvia {
namespace {

[[nodiscard]] char* write_request_trailer_section(char* output, std::span<const http_header_view> trailers) noexcept {
    detail::http_raw_wire_sink sink(output);
    for (const auto& field : trailers) {
        detail::emit_http1_field_line(sink, field.name(), field.value());
    }
    sink.append(http1_trailer_section_terminator);
    return sink.position();
}

}  // namespace

using error_type = http1_request_content_write_error;
http1_request_content_writer::http1_request_content_writer(const prepared_http1_client_request& prepared) noexcept :
    gated_(prepared.continue_gated()) {
    const auto* streaming = prepared.content().streaming_content();
    stopped_ = streaming == nullptr;
    if (streaming != nullptr && streaming->expected_length()) {
        length_ = streaming->expected_length()->value();
    }
}
void http1_request_content_writer::release_content() noexcept {
    gated_ = false;
}
void http1_request_content_writer::abort() noexcept {
    stopped_ = true;
    writing_ = false;
    finishing_ = false;
}
tl::expected<http1_request_content_writer::chunk, error_type> http1_request_content_writer::plan_chunk(std::span<const char> payload_value) noexcept {
    if (stopped_ || finished_) {
        return tl::unexpected(error_type::stopped);
    }
    if (gated_) {
        return tl::unexpected(error_type::awaiting_continue);
    }
    if (writing_ || finishing_) {
        return tl::unexpected(error_type::write_pending);
    }
    if (payload_value.size() > (std::numeric_limits<std::uint64_t>::max)() - committed_) {
        return tl::unexpected(error_type::length_overflow);
    }
    if (length_ && payload_value.size() > *length_ - committed_) {
        return tl::unexpected(error_type::length_mismatch);
    }
    chunk result;
    result.payload_ = payload_value;
    if (!length_ && !payload_value.empty()) {
        http1_chunk_header header_value(payload_value.size());
        auto prefix = header_value.view();
        std::copy(prefix.begin(), prefix.end(), result.prefix_.begin());
        result.prefix_size_ = prefix.size();
        result.suffix_ = http1_chunk_data_terminator;
    }
    writing_ = true;
    pending_ = payload_value.size();
    return result;
}
void http1_request_content_writer::commit_chunk() {
    if (stopped_ || finished_ || !writing_) {
        throw std::logic_error("HTTP/1 request content chunk commit requires a pending chunk write");
    }
    committed_ += pending_;
    pending_ = 0;
    writing_ = false;
}
tl::expected<std::string_view, error_type> http1_request_content_writer::plan_finish(std::span<char> buffer, argument_list<http_header_view> trailers) noexcept {
    if (stopped_ || finished_) {
        return tl::unexpected(error_type::stopped);
    }
    if (gated_) {
        return tl::unexpected(error_type::awaiting_continue);
    }
    if (writing_ || finishing_) {
        return tl::unexpected(error_type::write_pending);
    }
    if (length_ && committed_ != *length_) {
        return tl::unexpected(error_type::length_mismatch);
    }
    if (length_ && !trailers.empty()) {
        return tl::unexpected(error_type::trailers_require_chunked);
    }
    auto section = http_trailer_section_budget();
    const auto trailer_span = trailers.span();
    for (const auto& field : trailer_span) {
        if (const auto status = detail::charge_http_request_trailer_field(section, field.name(), field.value()); status != http_request_trailer_status::accepted) {
            return tl::unexpected(status == http_request_trailer_status::section_too_large ? error_type::header_too_large : error_type::invalid_trailer);
        }
    }
    const auto required = length_ ? std::size_t{0} : http1_last_chunk_prefix.size() + section.bytes();
    if (buffer.size() < required) {
        return tl::unexpected(error_type::output_too_small);
    }
    if (!length_) {
        const auto output = buffer.first(required);
        const auto fields_output = output.subspan(http1_last_chunk_prefix.size());
        detail::write_http_wire(fields_output, detail::http_wire_inputs_overlap(std::string_view(fields_output.data(), fields_output.size()), trailer_span), [trailer_span](char* destination) noexcept {
            return write_request_trailer_section(destination, trailer_span);
        });
        // Trailer inputs may borrow the last-chunk prefix's output bytes.
        std::ranges::copy(http1_last_chunk_prefix, output.begin());
    }
    finishing_ = true;
    return required ? std::string_view(buffer.data(), required) : std::string_view{};
}
void http1_request_content_writer::commit_finish() {
    if (stopped_ || finished_ || !finishing_) {
        throw std::logic_error("HTTP/1 request content finish commit requires a pending finish write");
    }
    finishing_ = false;
    finished_ = true;
}
}  // namespace ruvia
