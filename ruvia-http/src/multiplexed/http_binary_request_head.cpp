#include <cassert>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "fields/http_field_kind.h"
#include "fields/http_field_text.h"
#include "fields/http_field_validation.h"
#include "message/http_message_access.h"
#include "message/http_message_framing_fields.h"
#include "multiplexed/http_binary_message.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http_cache.h"
#include "ruvia/http_content_negotiation.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_message.h"
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_content_plan.h"
#include "ruvia/http_request_expectation.h"
#include "ruvia/http_request_head_view.h"
#include "uri/http_uri_syntax.h"
#include "websocket/websocket_negotiation.h"

namespace ruvia {

http_stream_request_head_event::http_stream_request_head_event(http_stream_request_head_event&& other) noexcept :
    stream_id_(std::exchange(other.stream_id_, http_stream_id{0})),
    method_(std::move(other.method_)),
    scheme_(std::move(other.scheme_)),
    authority_(std::move(other.authority_)),
    path_(std::move(other.path_)),
    protocol_(std::move(other.protocol_)),
    cookie_(std::move(other.cookie_)),
    headers_(std::move(other.headers_)),
    host_index_(std::exchange(other.host_index_, static_cast<std::uint16_t>(max_http_header_fields))),
    pseudo_header_order_(other.pseudo_header_order_),
    pseudo_header_count_(std::exchange(other.pseudo_header_count_, std::uint8_t{0})),
    protocol_version_(other.protocol_version_),
    snapshot_(std::exchange(other.snapshot_, http_stream_request_snapshot{})),
    expectations_(std::exchange(other.expectations_, http_request_expectations{})),
    has_authority_(std::exchange(other.has_authority_, false)),
    known_method_(std::exchange(other.known_method_, http_known_method::unknown)),
    synthesize_host_(std::exchange(other.synthesize_host_, false)),
    early_data_(std::exchange(other.early_data_, false)) {
    other.method_.clear();
    other.scheme_.clear();
    other.authority_.clear();
    other.path_.clear();
    other.protocol_.clear();
    other.cookie_.clear();
}

http_stream_request_view http_stream_request_head_event::request_view() const& noexcept {
    if (method_.empty()) {
        return {};
    }
    return http_stream_request_view{
        .method_ = method_,
        .scheme_ = scheme_,
        .path_ = path_,
        .authority_ = authority(),
        .protocol_ = protocol_,
        .pseudo_header_order_ = pseudo_header_order(),
    };
}

http_request http_stream_request_head_event::build_request(borrowed_text body) const& {
    if (method_.empty()) {
        throw std::logic_error("multiplexed request head event is not active");
    }
    using detail::http_field_kind;
    using detail::http_request_access;
    auto request = http_request_access::make();
    const bool standard_connect = connect() && protocol_.empty();
    const std::string_view target = standard_connect ? std::string_view(authority_) : std::string_view(path_);
    const auto query = standard_connect ? std::string_view::npos : target.find('?');
    http_request_access::set_method(request, method_, known_method_);
    http_request_access::set_protocol_version(request, protocol_version_);
    http_request_access::set_target(request, target);
    http_request_access::set_scheme(request, scheme_);
    http_request_access::set_authority(request, authority());
    http_request_access::set_protocol(request, protocol_);
    http_request_access::set_target_form(request, protocol_version_ == http_protocol_version::http3 ? http_request_target_form::http3 : http_request_target_form::http2);
    http_request_access::set_path(request, target.substr(0, query));
    if (query != std::string_view::npos) {
        http_request_access::set_query_string(request, target.substr(query + 1));
    }
    http_request_access::set_body(request, as_bytes(body.view()));

    http_request_access::header_writer writer(request, headers_.size() + static_cast<std::size_t>(synthesize_host_) + static_cast<std::size_t>(!cookie_.empty()));
    for (const auto field : headers_) {
        writer.append(field, detail::classify_http_field_name(field.name()).kind_);
    }
    if (synthesize_host_) {
        writer.append(http_header_view{"host", authority_}, http_field_kind::host);
    }
    if (!cookie_.empty()) {
        writer.append(http_header_view{"cookie", cookie_}, http_field_kind::cookie);
    }
    return request;
}

namespace detail {
namespace {

// RFC 9113 §8.3.1 and RFC 9114 §4.3.1 (EID 7014). Validate the effective
// authority after Host fallback, regardless of pseudo-field order.
[[nodiscard]] bool valid_binary_target(http_protocol_version version, http_known_method method, std::string_view scheme, std::string_view path, std::optional<std::string_view> authority) noexcept {
    if (version == http_protocol_version::http3 && authority && authority->empty()) {
        return false;
    }
    if (path == "*") {
        return method == http_known_method::options && (authority ? is_valid_uri_authority_for_scheme(scheme, *authority) : version == http_protocol_version::http2 || !requires_host_authority(scheme));
    }
    if (!path.starts_with('/') && (is_http_request_scheme(scheme) || (!path.empty() && !path.starts_with('?')))) {
        return false;
    }
    // RFC 8089 §2 restricts both file-auth and path-absolute and has no query.
    if (http_ascii_equals_ignore_case(scheme, "file")) {
        const auto component = path.substr(0, path.find('?'));
        return is_valid_uri_reference_for_scheme({scheme, authority, {component, path.substr(component.size())}, false});
    }
    return authority ? is_valid_uri_authority_for_scheme(scheme, *authority) : !requires_host_authority(scheme) && !path.starts_with("//");
}

[[nodiscard]] bool binary_authority_can_supply_host(std::string_view scheme, std::string_view authority) noexcept {
    return requires_http_authority(scheme) || is_valid_host_header(authority);
}

}  // namespace

http_submit_status binary_request_plan::prepare(std::uint64_t limit, http_request_target_policy target_policy, http_submit_status extended_connect) noexcept {
    constexpr auto invalid = http_submit_status::invalid_message;
    const auto method = request_.method_.view();
    const auto scheme = request_.scheme_.view();
    const auto path = request_.target_.view();
    binary_field_section_size budget(limit);
    auto content = http_request_content_indication::no_content;
    if (method_ == http_known_method::connect) {
        if (!request_.content_.without_content() || request_.expectation_ != http_client_request_expectation::none) {
            return invalid;
        }
        ends_with_head_ = false;
        if (request_.protocol_ && extended_connect != http_submit_status::accepted) {
            return extended_connect;
        }
        if (!authority_) {
            return invalid;
        }
        if (!request_.protocol_) {
            if (!is_valid_http_connect_authority(*authority_) || !budget.add(":method", method) || !budget.add(":authority", *authority_)) {
                return invalid;
            }
            return prepare_fields(budget, content) ? http_submit_status::accepted : invalid;
        }
        protocol_ = http_canonical_extended_connect_protocol(*request_.protocol_);
        if (!is_valid_http_header_name(*request_.protocol_) || (protocol_ == "websocket" && !is_http_request_scheme(scheme)) || !budget.add(":protocol", protocol_)) {
            return invalid;
        }
    } else {
        if (request_.protocol_ || (method_ == http_known_method::unknown && !is_valid_http_method_token(method))) {
            return invalid;
        }
        if (const auto length = request_.content_.declared_length()) {
            declared_length_ = length->value();
            if (method != "TRACE") {
                length_size_ = format_decimal(length_, *declared_length_).size();
            }
        }
        ends_with_head_ = !request_.content_.streaming_content() && declared_length_.value_or(0) == 0;
        if (declared_length_ ? *declared_length_ != 0 : !ends_with_head_) {
            content = http_request_content_indication::will_follow;
        }
        if (!is_valid_http_client_expectation(request_.expectation_, content) || (request_.expectation_ == http_client_request_expectation::continue_ && !budget.add("expect", http_continue_expectation_token)) || (length_size_ != 0 && !budget.add("content-length", content_length()))) {
            return invalid;
        }
    }

    if (!is_valid_uri_scheme(scheme) || (!path.empty() && path != "*" && !is_valid_binary_request_path_components(path, target_policy))) {
        return invalid;
    }
    if (!budget.add(":method", method) || !budget.add(":scheme", scheme) || (authority_ && !budget.add(":authority", *authority_)) || !budget.add(":path", path)) {
        return invalid;
    }
    return prepare_fields(budget, content) ? http_submit_status::accepted : invalid;
}

namespace {

// RFC 9113 §8.4 requires a safe, cacheable request with explicit
// :authority. A request's no-store precludes storage (RFC 9111 §5.2.1.5).
[[nodiscard]] bool can_promise_request(std::string_view method, std::string_view authority, const http_header_range_view& headers, http_field_list_role application_role) noexcept {
    // RFC 9113 §8.4.1, RFC 10008 §§2, 2.7: even an empty QUERY needs a
    // valid media type. Only generated requests proved this in prepare_fields.
    const bool query = method == "QUERY" && (application_role == http_field_list_role::sender || is_valid_http_content_type_field_value(find_first_http_header(headers, "content-type").value_or("")));
    return !authority.empty() && (method == "GET" || method == "HEAD" || query) && !parse_cache_control(headers).no_store();
}

}  // namespace

bool binary_request_plan::prepare_push(std::uint64_t limit, http_request_target_policy target_policy) noexcept {
    // RFC 9113 §8.4: a promise has neither content nor trailers. An
    // explicit zero length ends with the head, unlike streaming(0).
    return authority_ && !request_.protocol_ &&
        prepare(limit, target_policy, http_submit_status::accepted) == http_submit_status::accepted && ends_with_head_ &&
        can_promise_request(request_.method_.view(), *authority_, request_.headers_, request_.field_source_ == http_request_field_source::generated ? http_field_list_role::sender : http_field_list_role::recipient);
}

bool binary_request_plan::prepare_fields(binary_field_section_size& budget, http_request_content_indication content) noexcept {
    const auto source = request_.field_source_;
    if (!is_valid_http_request_field_source(source)) {
        return false;
    }
    const bool connect = method_ == http_known_method::connect;
    // A forwarded plain CONNECT can retain the Host materialized from
    // :authority (RFC 9113 §§8.3.1, 8.5; RFC 9114 §§4.3.1, 4.4).
    const bool allow_host = !connect || (protocol_.empty() ? source == http_request_field_source::forwarded : protocol_ != "websocket");
    const auto scheme = connect && protocol_.empty() ? std::string_view{} : request_.scheme_.view();
    std::optional<websocket_request_header_validator> websocket;
    if (protocol_ == "websocket") {
        websocket.emplace(http_field_list_role::sender);
    }
    request_field_state fields{request_field_framing::binary, http_field_list_role::sender, source, request_.method_.view()};
    std::size_t materialized = static_cast<std::size_t>(request_.expectation_ == http_client_request_expectation::continue_) + static_cast<std::size_t>(length_size_ != 0);
    bool has_cookie = false;
    auto authority = authority_;
    const auto accept = [&](const auto& line) noexcept {
        const auto name = line.name();
        const auto value = line.value();
        const auto& field = classify_http_field_name(name);
        const auto kind = field.kind_;
        if (!budget.add(name, wire_value(kind, value)) || field.connection_specific() || !field.valid_name(name) || !is_valid_http_header_value(value)) {
            return false;
        }
        if ((connect && kind == http_field_kind::trailer) || (!allow_host && kind == http_field_kind::host) || fields.validate(field, value) != request_field_status::ok) {
            return false;
        }
        if (kind == http_field_kind::host) {
            // RFC 9113 §8.3.1: direct and forwarded requests convey authority
            // in :authority. Never infer it from a retained Host field.
            // OPTIONS * has a method-specific target without an authority.
            if (version_ == http_protocol_version::http2 && !authority_ && !value.empty() && request_.target_ != "*") {
                return false;
            }
            if (!valid_binary_host(version_, scheme, authority_, value)) {
                return false;
            }
            if (!authority && !value.empty()) {
                authority = value;
            }
            if (source == http_request_field_source::generated) {
                generated_host_ = value;
                host_forwarded_ = line.forwarded();
            }
        }
        if (websocket && (kind == http_field_kind::sec_websocket_key || (kind == http_field_kind::other && http_ascii_equals_ignore_case(name, "sec-websocket-accept")) || !websocket->observe_header(kind, value))) {
            return false;
        }
        if (websocket && source == http_request_field_source::generated && (has_websocket_origin_list(kind, value) || conflicts_with_websocket_framing(kind, value))) {
            return false;
        }
        if (kind == http_field_kind::cookie) {
            has_cookie = has_cookie || !value.empty();
        } else if (++materialized > max_http_header_fields) {
            return false;
        }
        names_.record(field);
        return true;
    };
    for (const auto& field : offer_) {
        if (!accept(field)) {
            return false;
        }
    }
    // The typed WebSocket handshake must validate the server's selection
    // against exactly the offer sent. Generic CONNECT owns its own fields.
    for (const auto& field : request_.headers_) {
        if ((!offer_.empty() && is_sec_websocket_header(field.name())) || !accept(field)) {
            return false;
        }
    }
    if (!fields.complete(request_.headers_)) {
        return false;
    }
    has_etag_ = fields.seen(http_field_kind::etag);
    if (!scheme.empty() && !valid_binary_target(version_, method_, scheme, request_.target_, authority)) {
        return false;
    }
    const bool has_host = fields.seen(http_field_kind::host);
    // RFC 9110 §7.2: a user agent still sends Host when no :authority
    // carries it. HTTP/3 explicitly omits both for authority-less URIs.
    emit_empty_host_ = version_ == http_protocol_version::http2 && source == http_request_field_source::generated && !authority_ && !has_host;
    if (emit_empty_host_) {
        if (!budget.add("host", {})) {
            return false;
        }
        generated_host_ = std::string_view{};
    }
    if (connect) {
        connect_protocol_ = classify_binary_connect(protocol_, *authority_, request_.target_, request_.headers_);
        if (connect_protocol_ == binary_connect_protocol::invalid) {
            return false;
        }
    }
    materialized += static_cast<std::size_t>(has_cookie) + static_cast<std::size_t>(emit_empty_host_);
    if (materialized > max_http_header_fields || (materialized == max_http_header_fields && !has_host && authority_ && binary_authority_can_supply_host(scheme, *authority_)) || (websocket && !websocket->client_offers_valid())) {
        return false;
    }
    const auto semantics = classify_http_request_content_semantics(request_.method_, content);
    return semantics != http_request_content_semantics::forbidden && (source == http_request_field_source::forwarded || semantics != http_request_content_semantics::content_type_required || fields.seen(http_field_kind::content_type));
}

http_stream_request_head_event http_stream_request_head_access::build_outbound_push(http_stream_id stream_id, const binary_request_plan& plan) {
    const auto& request = plan.request_;
    const auto authority = *plan.authority_;
    http_stream_request_head_event event;
    event.stream_id_ = stream_id;
    event.protocol_version_ = http_protocol_version::http2;
    event.snapshot_.initial_end_stream_ = true;
    event.method_ = request.method_.view();
    event.scheme_ = request.scheme_.view();
    event.authority_ = authority;
    event.path_ = request.target_.view();
    event.known_method_ = plan.method_;
    event.has_authority_ = true;
    if (plan.generated_host_) {
        event.headers_.append("host", *plan.generated_host_);
        event.host_index_ = 0;
    }

    std::size_t index = 0;
    for (const auto& header : request.headers_) {
        const auto& field = plan.names_.at(index++, header.name());
        const auto kind = field.kind_;
        if (kind == http_field_kind::host && plan.generated_host_) {
            continue;
        }
        if (kind == http_field_kind::cookie) {
            if (!header.value().empty()) {
                if (!event.cookie_.empty()) {
                    event.cookie_.append("; ");
                }
                event.cookie_.append(header.value());
            }
            continue;
        }
        const auto value = plan.wire_value(kind, header.value());
        if (field.name_.empty()) {
            event.headers_.append_lowercase(header.name(), value);
        } else {
            event.headers_.append(field.name_, value);
        }
        if (kind == http_field_kind::host) {
            event.host_index_ = static_cast<std::uint16_t>(event.headers_.size() - 1);
        }
    }
    if (plan.declared_length_) {
        event.snapshot_.declared_content_length_ = plan.declared_length_;
        event.headers_.append("content-length", plan.content_length());
    }
    event.synthesize_host_ = !event.has_host() && !authority.empty() && binary_authority_can_supply_host(request.scheme_, authority);
    return event;
}

binary_request_head_decoder::binary_request_head_decoder(http_stream_id stream_id, http_protocol_version version, bool early_data) noexcept {
    event_.stream_id_ = stream_id;
    event_.protocol_version_ = version;
    event_.early_data_ = early_data;
}

bool binary_request_head_decoder::append_cookie(std::string_view value) {
    if (value.empty()) {
        return true;
    }
    constexpr std::string_view separator = "; ";
    const std::size_t sep = event_.cookie_.empty() ? 0U : separator.size();
    if (event_.cookie_.size() > max_http_header_bytes - sep || value.size() > max_http_header_bytes - sep - event_.cookie_.size()) {
        return false;
    }
    if (sep != 0) {
        event_.cookie_.append(separator);
    }
    event_.cookie_.append(value);
    return true;
}

bool binary_request_head_decoder::accept_header(std::string_view name, std::string_view value, http_request_target_policy target_policy) {
    if (name.empty()) {
        return false;
    }
    const auto record_pseudo = [&](http_request_pseudo_header pseudo) noexcept {
        assert(event_.pseudo_header_count_ < event_.pseudo_header_order_.size());
        event_.pseudo_header_order_[event_.pseudo_header_count_++] = pseudo;
    };

    if (name.front() == ':') {
        if (regular_seen_) {
            return false;
        }
        if (name == ":method") {
            if (!event_.method_.empty() || !is_valid_http_method_token(value)) {
                return false;
            }
            event_.method_ = value;
            event_.known_method_ = classify_http_method(value);
            record_pseudo(http_request_pseudo_header::method);
            return true;
        }
        if (name == ":protocol") {
            if (!event_.protocol_.empty() || !is_valid_http_header_name(value)) {
                return false;
            }
            event_.protocol_ = value;
            record_pseudo(http_request_pseudo_header::protocol);
            return true;
        }
        if (name == ":scheme") {
            if (!event_.scheme_.empty() || !is_valid_uri_scheme(value)) {
                return false;
            }
            event_.scheme_ = value;
            record_pseudo(http_request_pseudo_header::scheme);
            return true;
        }
        if (name == ":authority") {
            if (event_.has_authority_) {
                return false;
            }
            event_.authority_ = value;
            event_.has_authority_ = true;
            record_pseudo(http_request_pseudo_header::authority);
            return true;
        }
        if (name == ":path") {
            if (has_path_ || (!value.empty() && value != "*" && !is_valid_binary_request_path_components(value, target_policy))) {
                return false;
            }
            event_.path_ = value;
            has_path_ = true;
            record_pseudo(http_request_pseudo_header::path);
            return true;
        }
        return false;
    }

    const auto field = parse_binary_field_name(name);
    if (!field || field->connection_specific() || !is_valid_http_header_value(value)) {
        return false;
    }
    regular_seen_ = true;
    const auto kind = field->kind_;
    if (request_fields_.validate(*field, value) != request_field_status::ok) {
        return false;
    }
    switch (kind) {
        case http_field_kind::host:
            if (!valid_binary_host(event_.protocol_version_, event_.scheme_, event_.has_authority_ ? std::optional<std::string_view>(event_.authority_) : std::nullopt, value)) {
                return false;
            }
            break;
        case http_field_kind::cookie:
            return append_cookie(value);
        case http_field_kind::expect:
            event_.expectations_.update(value);
            break;
        case http_field_kind::content_length:
            if (content_length_.parse_field(value) != http_content_length_parse_status::ok) {
                return false;
            }
            break;
        default:
            break;
    }

    if (event_.headers_.size() >= max_http_header_fields) {
        return false;
    }
    event_.headers_.append(name, value);
    if (kind == http_field_kind::host) {
        event_.host_index_ = static_cast<std::uint16_t>(event_.headers_.size() - 1);
    }
    return true;
}

bool binary_request_head_decoder::finalize(completion_options options) {
    if (event_.method_.empty()) {
        return false;
    }
    const bool connect_method = event_.connect();
    const bool extended = !event_.protocol_.empty();
    const std::string_view scheme_value = event_.scheme_;
    const std::string_view path_value = event_.path_;
    const std::string_view authority_value = event_.authority_;

    if (connect_method && !extended) {
        if (!event_.has_authority_ || !scheme_value.empty() || has_path_ || !is_valid_http_connect_authority(authority_value)) {
            return false;
        }
    } else {
        const auto authority = event_.has_authority_ || !event_.host_value().empty() ? std::optional(event_.authority()) : std::nullopt;
        if (scheme_value.empty() || !has_path_ || !valid_binary_target(event_.protocol_version_, event_.known_method_, scheme_value, path_value, authority)) {
            return false;
        }
        if (extended && (!options.enable_connect_protocol_ || !connect_method || !event_.has_authority_ || !is_valid_extended_connect_scheme(event_.protocol_, scheme_value))) {
            return false;
        }
    }

    const auto declared_length = content_length_.value();
    if ((options.stream_ended_ || connect_method) && declared_length.value_or(0) != 0) {
        return false;
    }
    if (connect_method) {
        connect_protocol_ = classify_binary_connect(event_.connect_protocol(), authority_value, path_value, event_.headers_);
        if (connect_protocol_ == binary_connect_protocol::invalid) {
            return false;
        }
    }
    event_.synthesize_host_ = !event_.has_host() && event_.has_authority_ && binary_authority_can_supply_host(scheme_value, authority_value);
    if (event_.headers_.size() + static_cast<std::size_t>(event_.synthesize_host_) + static_cast<std::size_t>(!event_.cookie_.empty()) > max_http_header_fields) {
        return false;
    }

    const auto content = (options.stream_ended_ || declared_length == std::uint64_t{0} || connect_method)
        ? http_request_content_indication::no_content
        : http_request_content_indication::will_follow;
    event_.snapshot_ = {
        .content_ = content,
        .declared_content_length_ = declared_length,
        .body_open_ = !options.stream_ended_ && !connect_method,
        .connect_pending_ = connect_method,
        .initial_end_stream_ = options.stream_ended_,
    };
    return true;
}

bool binary_request_head_decoder::finalize_push() {
    // 100-continue indicates forthcoming content (RFC 9110 §10.1.1),
    // which a promised request cannot signal (RFC 9113 §8.4).
    return !event_.expectations_.has_continue() && can_promise_request(event_.method_, event_.authority_, event_.headers_, request_fields_.application_role()) && finalize({.stream_ended_ = true, .enable_connect_protocol_ = false});
}

}  // namespace detail
}  // namespace ruvia
