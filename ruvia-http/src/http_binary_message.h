#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>

#include "http_date_parts.h"
#include "http_field_kind.h"
#include "http_field_text.h"
#include "http_field_validation.h"
#include "http_message_access.h"
#include "http_message_framing_fields.h"
#include "http_response_framing.h"
#include "http_uri_syntax.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http_client_response_head.h"
#include "ruvia/http_field_section_budget.h"
#include "ruvia/http_header.h"
#include "ruvia/http_message.h"
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/http_priority.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_proxy_forwarding.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_content_plan.h"
#include "ruvia/http_request_expectation.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_response.h"
#include "ruvia/http_status.h"
#include "ruvia/websocket_client_handshake.h"
#include "websocket_negotiation.h"

// Message semantics shared by HTTP/2 and HTTP/3: binary field-section sizing,
// request materialization from decoded fields, outbound request validation,
// response field generation and local content accounting. HTTP/1 translation
// units never include this header.
namespace ruvia::detail {

[[nodiscard]] inline bool is_http_request_scheme(std::string_view scheme) noexcept {
    return http_ascii_equals_ignore_case(scheme, "http") || http_ascii_equals_ignore_case(scheme, "https");
}

// http(s) target URIs carry a mandatory, non-empty authority with Host
// syntax; other schemes may carry any RFC 3986 authority.
[[nodiscard]] inline bool is_valid_binary_request_authority(std::string_view scheme, std::string_view authority) noexcept {
    if (is_http_request_scheme(scheme)) {
        return !authority.empty() && is_valid_host_header(authority);
    }
    return is_valid_uri_authority(authority);
}

[[nodiscard]] inline bool binary_request_has_required_authority(std::string_view scheme, std::string_view path, bool has_authority_or_host) noexcept {
    return has_authority_or_host || path == "*" || !is_http_request_scheme(scheme);
}

struct binary_request_authority_fields final {
    std::optional<std::string_view> authority_;
    std::optional<std::string_view> host_;
};

// HTTP(S) already uses Host syntax; other schemes can contain URI userinfo.
[[nodiscard]] inline std::optional<std::string_view> synthesized_binary_request_host(std::string_view scheme, const binary_request_authority_fields& fields) noexcept {
    if (fields.host_ || !fields.authority_ || (!is_http_request_scheme(scheme) && !is_valid_host_header(*fields.authority_))) {
        return std::nullopt;
    }
    return fields.authority_;
}

// RFC 8441 §4 / RFC 9220 §3: websocket extended CONNECT requires an HTTP(S) URI
// scheme; other extended protocols retain the full RFC 3986 space.
[[nodiscard]] inline bool is_valid_extended_connect_scheme(std::string_view protocol, std::string_view scheme) noexcept {
    return http_canonical_extended_connect_protocol(protocol) != "websocket" || is_http_request_scheme(scheme);
}

// Join nonempty Cookie crumbs with "; " (RFC 9113 §8.2.3, RFC 9114 §4.2.1).
// The first crumb can remain borrowed until a second one needs owned storage.
[[nodiscard]] inline bool append_binary_cookie_crumb(std::string& joined, std::string_view value, std::string_view first_crumb = {}) {
    if (value.empty()) {
        return true;
    }
    const auto prefix_bytes = joined.empty() ? first_crumb.size() : joined.size();
    constexpr std::string_view cookie_separator = "; ";
    const auto separator_size = prefix_bytes == 0 ? std::size_t{0} : cookie_separator.size();
    if (prefix_bytes > max_http_header_bytes - separator_size || value.size() > max_http_header_bytes - separator_size - prefix_bytes) {
        return false;
    }
    reserve_geometric(joined, prefix_bytes + separator_size + value.size());
    if (prefix_bytes != 0) {
        if (joined.empty()) {
            joined.append(first_crumb);
        }
        joined.append(cookie_separator);
    }
    joined.append(value);
    return true;
}

// The one Extended CONNECT WebSocket bootstrap field list for HTTP/2 (RFC
// 8441) and HTTP/3 (RFC 9220): the negotiation's Sec-WebSocket-* request
// fields, then the application headers. The descriptors borrow both.
[[nodiscard]] inline http_header_descriptor_storage<http_header_view> stage_websocket_extended_connect_fields(const websocket_client_negotiation& negotiation, std::span<const http_header_view> headers) {
    const auto negotiation_fields = negotiation.request_fields();
    http_header_descriptor_storage<http_header_view> staged;
    staged.reserve(negotiation_fields.size() + headers.size());
    for (const auto& field : negotiation_fields) {
        staged.append(http_header_view{field.name(), field.value()});
    }
    for (const auto& field : headers) {
        staged.append(field);
    }
    return staged;
}

struct binary_request_materialization_spec final {
    http_protocol_version version_{http_protocol_version::http2};
    ::ruvia::http_request_target_form target_form_{::ruvia::http_request_target_form::http2};
    std::string_view method_{};
    std::optional<http_known_method> known_method_{};
    std::string_view scheme_{};
    binary_request_authority_fields authority_fields_{};
    std::optional<std::string_view> prevalidated_synthesized_host_{};
    std::string_view path_{};
    std::string_view protocol_{};
    std::string_view cookie_{};
    std::string_view body_{};
    std::size_t regular_header_count_{0};
    bool host_decision_precomputed_{false};
    bool has_path_{false};
    bool has_cookie_{false};
    bool standard_connect_{false};
    const char* failure_message_{"validated binary HTTP request cannot be materialized"};
};

template <typename header_accessor_type>
[[nodiscard]] inline http_request materialize_binary_http_request(const binary_request_materialization_spec& spec, header_accessor_type&& header_at) {
    auto request = http_request_access::make();
    if (spec.method_.empty()) {
        throw std::logic_error(spec.failure_message_);
    }
    const auto target = spec.standard_connect_ ? spec.authority_fields_.authority_.value_or(std::string_view{}) : spec.path_;
    if (target.empty() && (spec.standard_connect_ || !spec.has_path_)) {
        throw std::logic_error(spec.failure_message_);
    }
    std::string_view request_path = target;
    std::string_view query_string;
    if (!spec.standard_connect_ && target != "*") {
        if (const auto query = target.find('?'); query != std::string_view::npos) {
            request_path = target.substr(0, query);
            query_string = target.substr(query + 1);
        }
    }
    const auto& authorities = spec.authority_fields_;
    const auto effective_authority = authorities.authority_.value_or(authorities.host_.value_or(std::string_view{}));

    if (spec.known_method_.has_value()) {
        http_request_access::set_method(request, spec.method_, *spec.known_method_);
    } else {
        http_request_access::set_method(request, spec.method_);
    }
    http_request_access::set_protocol_version(request, spec.version_);
    http_request_access::set_target(request, target);
    http_request_access::set_scheme(request, spec.scheme_);
    http_request_access::set_authority(request, effective_authority);
    http_request_access::set_protocol(request, spec.protocol_);
    http_request_access::set_target_form(request, spec.target_form_);
    http_request_access::set_path(request, request_path);
    http_request_access::set_query_string(request, query_string);
    http_request_access::set_body(request, std::as_bytes(std::span(spec.body_.data(), spec.body_.size())));

    // A non-HTTP target can carry an authority that is not legal Host syntax;
    // never manufacture an invalid regular field from that distinct grammar.
    const auto synthesized_host = spec.host_decision_precomputed_ ? spec.prevalidated_synthesized_host_ : synthesized_binary_request_host(spec.scheme_, authorities);
    const auto header_count = spec.regular_header_count_ + static_cast<std::size_t>(synthesized_host.has_value()) + static_cast<std::size_t>(spec.has_cookie_);
    if (header_count > (std::numeric_limits<std::uint16_t>::max)()) {
        throw std::logic_error(spec.failure_message_);
    }
    http_request_access::reserve_headers(request, header_count);
    for (std::size_t index = 0; index < spec.regular_header_count_; ++index) {
        const auto [field, kind] = header_at(index);
        if (!http_request_access::add_header(request, field, kind)) {
            throw std::logic_error(spec.failure_message_);
        }
    }
    if (synthesized_host && !http_request_access::add_header(request, http_header_view{"host", *synthesized_host}, http_field_kind::host)) {
        throw std::logic_error(spec.failure_message_);
    }
    if (spec.has_cookie_ && !http_request_access::add_header(request, http_header_view{"cookie", spec.cookie_}, http_field_kind::cookie)) {
        throw std::logic_error(spec.failure_message_);
    }
    return request;
}

// RFC 9113 §6.5.2 / RFC 9114 §4.2.2: decoded fields, including
// pseudo-fields, cost their name and value lengths plus 32 bytes.
// Rejected additions leave the accumulated size unchanged.
class binary_field_section_size final {
public:
    explicit constexpr binary_field_section_size(std::uint64_t limit) noexcept :
        limit_(limit) {}

    [[nodiscard]] bool add(std::string_view name, std::string_view value) noexcept {
        constexpr std::uint64_t field_metadata_bytes = 32;
        const auto remaining = limit_ - bytes_;
        if (remaining < field_metadata_bytes || name.size() > remaining - field_metadata_bytes || value.size() > remaining - field_metadata_bytes - name.size()) {
            return false;
        }
        bytes_ += name.size() + value.size() + field_metadata_bytes;
        return true;
    }

private:
    std::uint64_t limit_;
    std::uint64_t bytes_{0};
};

enum class binary_trailer_field_disposition : std::uint8_t {
    retain,
    discard,
    reject,
};

// In addition to the protocol's decoded field-section byte limit, bound the
// trailer section by the shared byte and field-count quota before discarding
// anything. RFC 9110 §6.5.1 sender restrictions alone do not make a received
// message malformed. Wire syntax and connection-specific fields do (RFC 9113
// §§8.2.1–8.2.2 and RFC 9114 §4.2).
[[nodiscard]] inline binary_trailer_field_disposition classify_received_binary_trailer(http_field_section_budget& budget, http_connection_role receiver, std::string_view name, std::string_view value) noexcept {
    using disposition = binary_trailer_field_disposition;
    if (!budget.add_field(name, value) || !is_valid_binary_field_name(name) || !is_valid_http_header_value(value) || is_forbidden_http_binary_connection_field(name)) {
        return disposition::reject;
    }
    if (name == "te" && (receiver == http_connection_role::client || !is_valid_binary_http_te_field_value(value, http_field_list_role::recipient))) {
        return disposition::reject;
    }
    const bool discard = receiver == http_connection_role::server ? is_forbidden_http_request_trailer_field_name(name) : is_forbidden_http_response_trailer_field_name(name);
    return discard ? disposition::discard : disposition::retain;
}

// Borrow unchanged names; request writable storage only at the first uppercase
// byte. The provider must keep the input alive and return name.size() bytes.
template <typename prepare_type>
[[nodiscard]] inline std::string_view http_lower_header_name(std::string_view name, const prepare_type& prepare) {
    for (std::size_t i = 0; i < name.size(); ++i) {
        const auto byte = static_cast<unsigned char>(name[i]);
        if (byte < 'A' || byte > 'Z') {
            continue;
        }
        auto* target = prepare(name.size());
        if (i != 0) {
            std::memcpy(target, name.data(), i);
        }
        for (std::size_t index = i; index < name.size(); ++index) {
            target[index] = static_cast<char>(http_ascii_to_lower(static_cast<unsigned char>(name[index])));
        }
        return std::string_view(target, name.size());
    }
    return name;
}

// RFC 9110 §10.1.1: only 100 (or the caller's timeout) releases pending
// content. A final response closes the gate only if the content still waits.
class http_request_continue_gate final {
public:
    void begin(http_client_request_expectation expectation) noexcept {
        state_ = expectation == http_client_request_expectation::continue_ ? state_type::awaiting_continue : state_type::open;
    }

    [[nodiscard]] bool open() const noexcept {
        return state_ == state_type::open;
    }

    [[nodiscard]] bool pending() const noexcept {
        return state_ == state_type::awaiting_continue;
    }

    [[nodiscard]] bool canceled() const noexcept {
        return state_ == state_type::canceled;
    }

    [[nodiscard]] http_request_content_release_status release() noexcept {
        if (!pending()) {
            return http_request_content_release_status::not_pending;
        }
        state_ = state_type::open;
        return http_request_content_release_status::released;
    }

    [[nodiscard]] std::optional<http_client_request_content_signal> on_informational(http_status_code status) noexcept {
        if (status == http_status::continue_ && release() == http_request_content_release_status::released) {
            return http_client_request_content_signal::continue_;
        }
        return std::nullopt;
    }

    [[nodiscard]] std::optional<http_client_request_content_signal> on_final() noexcept {
        if (!pending()) {
            return std::nullopt;
        }
        state_ = state_type::canceled;
        return http_client_request_content_signal::exchange_complete;
    }

private:
    enum class state_type : std::uint8_t {
        open,
        awaiting_continue,
        canceled,
    };

    state_type state_{state_type::open};
};

// Local HTTP message content accounting is distinct from the peer-body accounting
// stored on the same bidirectional stream. In particular, a server receives request
// content while independently producing response content.
class http_local_content_known_length final {
public:
    [[nodiscard]] constexpr std::uint64_t declared_length() const noexcept {
        return declared_length_;
    }

private:
    friend class http_local_content_state;

    explicit constexpr http_local_content_known_length(std::uint64_t declared_length) noexcept :
        declared_length_(declared_length) {}

    std::uint64_t declared_length_;
};

enum class http_local_content_check : std::uint8_t { accepted,
    not_started,
    forbidden,
    length_exceeded,
    length_incomplete };

class http_local_content_state final {
    enum class phase_type : std::uint8_t { unset,
        forbidden,
        unbounded };

public:
    constexpr http_local_content_state() noexcept = default;

    void begin_forbidden() noexcept {
        reset(content_type(phase_type::forbidden));
    }

    void begin_unbounded() noexcept {
        reset(content_type(phase_type::unbounded));
    }

    void begin_known_length(std::uint64_t length) noexcept {
        reset(content_type(http_local_content_known_length(length)));
    }

    [[nodiscard]] constexpr const void* unset() const& noexcept {
        return has_phase(phase_type::unset) ? this : nullptr;
    }
    const void* unset() const&& = delete;

    [[nodiscard]] constexpr const void* forbidden() const& noexcept {
        return has_phase(phase_type::forbidden) ? this : nullptr;
    }
    const void* forbidden() const&& = delete;

    [[nodiscard]] constexpr const void* unbounded() const& noexcept {
        return has_phase(phase_type::unbounded) ? this : nullptr;
    }
    const void* unbounded() const&& = delete;

    [[nodiscard]] constexpr const http_local_content_known_length* known_length() const& noexcept {
        return std::get_if<http_local_content_known_length>(&content_);
    }
    const http_local_content_known_length* known_length() const&& = delete;

    // Transactional preflight for one submit_data input. No counters change here.
    // A terminal known-length submission must complete the declared length exactly;
    // callers can retry a rejected input with a corrected terminal flag or size.
    [[nodiscard]] http_local_content_check check_accept(std::size_t bytes_value, bool terminal) const noexcept {
        if (unset() != nullptr) {
            return http_local_content_check::not_started;
        }
        if (forbidden() != nullptr) {
            return http_local_content_check::forbidden;
        }

        const auto amount = static_cast<std::uint64_t>(bytes_value);
        if (amount > (std::numeric_limits<std::uint64_t>::max)() - accepted_bytes_) {
            return http_local_content_check::length_exceeded;
        }
        const auto* known_length_content = known_length();
        if (known_length_content == nullptr) {
            return http_local_content_check::accepted;
        }
        const auto declared_length = known_length_content->declared_length();
        if (accepted_bytes_ > declared_length || amount > declared_length - accepted_bytes_) {
            return http_local_content_check::length_exceeded;
        }
        if (terminal && accepted_bytes_ + amount != declared_length) {
            return http_local_content_check::length_incomplete;
        }
        return http_local_content_check::accepted;
    }

    void commit(std::size_t bytes_value) noexcept {
        accepted_bytes_ += static_cast<std::uint64_t>(bytes_value);
    }

    [[nodiscard]] bool length_complete() const noexcept {
        if (unset() != nullptr) {
            return false;
        }
        const auto* known_length_content = known_length();
        return known_length_content == nullptr || accepted_bytes_ == known_length_content->declared_length();
    }

private:
    using content_type = std::variant<phase_type, http_local_content_known_length>;

    [[nodiscard]] constexpr bool has_phase(phase_type phase) const noexcept {
        const auto* current = std::get_if<phase_type>(&content_);
        return current != nullptr && *current == phase;
    }

    void reset(content_type content) noexcept {
        content_ = content;
        accepted_bytes_ = 0;
    }

    content_type content_{phase_type::unset};
    std::uint64_t accepted_bytes_{0};
};

[[nodiscard]] inline bool http_binary_is_valid_outbound_regular_header(std::string_view name, std::string_view value) noexcept {
    return is_valid_http_header_name(name) && is_valid_http_header_value(value) && !is_forbidden_http_binary_connection_field(name);
}

// Cross-field constraints only. Decoded :path syntax is already checked;
// senders combine this predicate with the origin-form grammar below.
[[nodiscard]] inline bool http_binary_request_path_matches_method_and_scheme(http_known_method method, std::string_view scheme, std::string_view path) noexcept {
    if (path == "*") {
        return method == http_known_method::options;
    }
    return path.starts_with('/') || !is_http_request_scheme(scheme);
}

[[nodiscard]] inline bool http_binary_is_valid_regular_request_path(http_known_method method, std::string_view scheme, std::string_view path, http_request_target_policy target_policy = http_request_target_policy::strict_rfc3986) noexcept {
    if (!is_valid_http_request_target_policy(target_policy)) {
        return false;
    }
    return http_binary_request_path_matches_method_and_scheme(method, scheme, path) && (path.empty() || path == "*" || is_valid_http_origin_form_target(path, target_policy));
}

[[nodiscard]] inline bool http_binary_is_valid_extended_connect_path(std::string_view scheme, std::string_view path, http_request_target_policy target_policy = http_request_target_policy::strict_rfc3986) noexcept {
    if (!is_valid_http_request_target_policy(target_policy)) {
        return false;
    }
    return http_binary_request_path_matches_method_and_scheme(http_known_method::connect, scheme, path) && (path.empty() || is_valid_http_origin_form_target(path, target_policy));
}

[[nodiscard]] inline bool http_binary_is_valid_outbound_method(std::string_view method, http_known_method known_method) noexcept {
    if (known_method == http_known_method::connect) {
        return false;
    }
    return known_method != http_known_method::unknown || is_valid_http_method_token(method);
}

enum class binary_request_header_mode : std::uint8_t {
    regular,
    connect,
    extended_connect,
    websocket_connect,
};

[[nodiscard]] inline bool http_binary_are_valid_outbound_request_headers(std::optional<std::string_view> authority, std::string_view scheme, std::span<const http_header_view> headers, binary_request_header_mode mode, binary_field_section_size& section_size, request_field_state& fields, http_request_field_source source, std::size_t materialized_field_count = 0) noexcept {
    if (!is_valid_http_request_field_source(source)) {
        return false;
    }
    const bool allow_host = mode == binary_request_header_mode::regular || mode == binary_request_header_mode::extended_connect;
    const bool allow_trailers = mode == binary_request_header_mode::regular;
    const bool websocket_connect = mode == binary_request_header_mode::websocket_connect;
    websocket_request_header_validator websocket_headers(http_field_list_role::sender);
    bool has_cookie = false;
    for (std::size_t i = 0; i < headers.size(); ++i) {
        const auto& header = headers[i];
        if (!http_binary_is_valid_outbound_regular_header(header.name(), header.value()) || !section_size.add(header.name(), header.value())) {
            return false;
        }
        const auto kind = classify_http_field(header.name());
        // CONNECT has no request trailers, but TE describes the response.
        if ((!allow_trailers && kind == http_field_kind::trailer) || (!allow_host && kind == http_field_kind::host)) {
            return false;
        }
        // Content-Length and Expect belong exclusively to the typed request
        // content and expectation plans; the validator refuses raw fields.
        if (validate_request_field(kind, header.value(), http_field_list_role::sender, fields, source) != request_field_status::ok) {
            return false;
        }
        if (kind == http_field_kind::host && authority.has_value() && !authority_matches_host(*authority, header.value(), http_uri_scheme_default_port(scheme))) {
            return false;
        }
        // Host is already refused for websocket extended CONNECT by the outbound field
        // check (:authority is the sole target authority there).
        if (websocket_connect && (kind == http_field_kind::sec_websocket_key || (kind == http_field_kind::other && http_ascii_equals_ignore_case(header.name(), "sec-websocket-accept")) || !websocket_headers.observe_header(kind, header.value()))) {
            return false;
        }
        if (kind == http_field_kind::cookie) {
            has_cookie = has_cookie || !header.value().empty();
        } else {
            ++materialized_field_count;
        }
    }
    // Match the decoded request: Cookie crumbs become one field and Host may
    // be synthesized from :authority. Neither changes the wire byte budget.
    const bool synthesize_host = !fields.seen(http_field_kind::host) && synthesized_binary_request_host(scheme, {.authority_ = authority, .host_ = std::nullopt}).has_value();
    return materialized_field_count + static_cast<std::size_t>(has_cookie) + static_cast<std::size_t>(synthesize_host) <= max_http_header_fields &&
        (!websocket_connect || websocket_headers.client_offers_valid());
}

// The one outbound standard CONNECT request check for HTTP/2 (RFC 9113
// section 8.5) and HTTP/3 (RFC 9114 section 4.4): an authority-form target
// and application fields without Host or Trailer, sized against `limit`.
[[nodiscard]] inline bool http_binary_is_valid_outbound_connect_request(std::string_view authority, std::span<const http_header_view> headers, http_request_field_source source, std::uint64_t limit) noexcept {
    binary_field_section_size section_size(limit);
    request_field_state fields{request_field_framing::binary};
    return is_valid_http_connect_authority(authority) && section_size.add(":method", "CONNECT") && section_size.add(":authority", authority) &&
        http_binary_are_valid_outbound_request_headers(authority, {}, headers, binary_request_header_mode::connect, section_size, fields, source);
}

// The one outbound extended CONNECT request check for HTTP/2 (RFC 8441
// section 4) and HTTP/3 (RFC 9220 section 3): :protocol token, scheme,
// authority, path and application fields, with every field sized against
// `limit`. Returns the :protocol value to send, or no value for an invalid
// request. A websocket request needs an HTTP(S) scheme, carries no Host field
// and offers a valid WebSocket handshake.
[[nodiscard]] inline std::optional<std::string_view> http_binary_validate_extended_connect_request(std::string_view protocol, std::string_view scheme, std::string_view authority, std::string_view path, std::span<const http_header_view> headers, http_request_field_source source, std::uint64_t limit, http_request_target_policy target_policy = http_request_target_policy::strict_rfc3986) noexcept {
    const auto encoded_protocol = http_canonical_extended_connect_protocol(protocol);
    const bool websocket = encoded_protocol == "websocket";
    const auto header_mode = websocket ? binary_request_header_mode::websocket_connect : binary_request_header_mode::extended_connect;
    const auto default_port = http_uri_scheme_default_port(scheme);
    binary_field_section_size section_size(limit);
    request_field_state fields{request_field_framing::binary};
    if (!is_valid_http_header_name(protocol) || !is_valid_uri_scheme(scheme) || (websocket && default_port == 0) || !is_valid_binary_request_authority(scheme, authority) || !http_binary_is_valid_extended_connect_path(scheme, path, target_policy) || !section_size.add(":method", "CONNECT") || !section_size.add(":protocol", encoded_protocol) || !section_size.add(":scheme", scheme) || !section_size.add(":authority", authority) || !section_size.add(":path", path) ||
        !http_binary_are_valid_outbound_request_headers(authority, scheme, headers, header_mode, section_size, fields, source)) {
        return std::nullopt;
    }
    return encoded_protocol;
}

class http_binary_request_content final {
public:
    explicit http_binary_request_content(const http_request_content_plan& content) noexcept {
        if (const auto* fixed = content.known_length_content()) {
            declared_length_ = fixed->length().value();
            ends_with_head_ = *declared_length_ == 0;
        } else if (const auto* streaming = content.streaming_content()) {
            if (const auto length = streaming->expected_length()) {
                declared_length_ = length->value();
            }
            // Streaming zero has no DATA payload, but can still send trailers.
            ends_with_head_ = false;
        }
    }

    [[nodiscard]] bool ends_with_head() const noexcept {
        return ends_with_head_;
    }

    [[nodiscard]] std::optional<std::uint64_t> declared_length() const noexcept {
        return declared_length_;
    }

    [[nodiscard]] http_request_content_indication indication() const noexcept {
        const bool has_content = declared_length_ ? *declared_length_ != 0 : !ends_with_head_;
        return has_content ? http_request_content_indication::will_follow : http_request_content_indication::no_content;
    }

    [[nodiscard]] std::string_view content_length_field(std::string_view method, std::span<char, max_decimal_size> output RUVIA_LIFETIMEBOUND) const noexcept {
        return declared_length_ && method != "TRACE" ? format_decimal(output, *declared_length_) : std::string_view{};
    }

private:
    std::optional<std::uint64_t> declared_length_;
    bool ends_with_head_{true};
};

[[nodiscard]] inline bool http_binary_is_valid_outbound_regular_request_head(const http_request_head_view& request, http_known_method known_method, std::optional<std::string_view> authority, http_request_content_indication content_indication, std::string_view content_length_value, std::uint64_t limit, http_request_target_policy target_policy) noexcept {
    const auto method = request.method_.view();
    const auto scheme = request.scheme_.view();
    const auto path = request.target_.view();
    if (!http_binary_is_valid_outbound_method(method, known_method) || !is_valid_uri_scheme(scheme) || (authority.has_value() && !is_valid_binary_request_authority(scheme, *authority)) || !http_binary_is_valid_regular_request_path(known_method, scheme, path, target_policy) || !binary_request_has_required_authority(scheme, path, authority.has_value())) {
        return false;
    }
    // An asterisk-form target carries no authority information; binary senders
    // omit :authority (RFC 9113 §8.3.1 / RFC 9114 §4.3.1).
    if (path == "*" && authority.has_value()) {
        return false;
    }
    binary_field_section_size section_size(limit);
    const bool expect_continue = request.expectation_ == http_client_request_expectation::continue_;
    if (!is_valid_http_client_expectation(request.expectation_, content_indication) || !section_size.add(":method", method) || !section_size.add(":scheme", scheme) || (authority.has_value() && !section_size.add(":authority", *authority)) || !section_size.add(":path", path) || (expect_continue && !section_size.add("expect", http_continue_expectation_token))) {
        return false;
    }
    request_field_state fields{request_field_framing::binary};
    const auto generated_field_count = static_cast<std::size_t>(expect_continue) + static_cast<std::size_t>(!content_length_value.empty());
    if (!http_binary_are_valid_outbound_request_headers(authority, scheme, request.headers_, binary_request_header_mode::regular, section_size, fields, request.field_source_, generated_field_count)) {
        return false;
    }
    if (!content_length_value.empty() && !section_size.add("content-length", content_length_value)) {
        return false;
    }
    if (content_indication == http_request_content_indication::no_content) {
        return true;
    }
    const auto content_semantics = classify_http_request_content_semantics(method);
    // RFC 9110 section 9.3.7 applies the Content-Type requirement to generation.
    return content_semantics != http_request_content_semantics::forbidden && (request.field_source_ == http_request_field_source::forwarded || content_semantics != http_request_content_semantics::content_type_required || fields.seen(http_field_kind::content_type));
}

// Empty sinks expose reserve(count), add(lowercase_name, borrowed_value),
// add_lowercase(name, borrowed_value), and add_owned_value(lowercase_name, value).
// add_owned_value copies temporary formatting/date bytes; the other values must
// outlive submission. Each sink applies http_field_never_indexed to every field.
// Validation and size preflight complete before any sink mutation.
template <typename sink_type>
inline void append_http_binary_response_field(sink_type& fields, std::string_view name, std::string_view value, std::uint32_t known_bit) {
    const auto known_name = response_known_header_lowercase_name(known_bit);
    if (known_name.empty()) {
        fields.add_lowercase(name, value);
    } else {
        fields.add(known_name, value, known_bit == response_header_set_cookie);
    }
}

[[nodiscard]] inline bool validate_http_binary_interim_response_fields(const http_interim_response_head& response, std::uint64_t limit) noexcept {
    const auto headers = response.headers();
    const auto status_token = http_status_code_token(response.status());
    binary_field_section_size section_size(limit);
    if (headers.size() > max_http_header_fields || !section_size.add(":status", http_status_code_token_view(status_token))) {
        return false;
    }
    http_interim_response_sender_validator validator;
    for (std::size_t i = 0; i < headers.size(); ++i) {
        const auto name = headers[i].name();
        const auto value = headers[i].value();
        if (validator.validate(name, value) != http_interim_response_header_validation_status::ok || is_forbidden_http_binary_response_field(name) || !section_size.add(name, value)) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] consteval std::array<char, 500 * 3> make_binary_status_code_tokens() noexcept {
    std::array<char, 500 * 3> table{};
    for (unsigned code = 100; code <= 599; ++code) {
        const auto offset = (code - 100) * 3;
        table[offset] = static_cast<char>('0' + (code / 100));
        table[offset + 1] = static_cast<char>('0' + ((code / 10) % 10));
        table[offset + 2] = static_cast<char>('0' + (code % 10));
    }
    return table;
}

inline constexpr auto binary_status_code_tokens = make_binary_status_code_tokens();

[[nodiscard]] constexpr std::string_view http_static_status_code_token(http_status_code status) noexcept {
    const auto code = static_cast<unsigned>(status.value());
    return std::string_view(binary_status_code_tokens.data() + (code - 100U) * 3U, 3U);
}

[[nodiscard]] consteval std::array<char, 128 * 3> make_binary_small_decimal_tokens() noexcept {
    std::array<char, 128 * 3> table{};
    for (unsigned n = 0; n < 128; ++n) {
        const auto offset = n * 3;
        if (n < 10) {
            table[offset] = static_cast<char>('0' + n);
        } else if (n < 100) {
            table[offset] = static_cast<char>('0' + (n / 10));
            table[offset + 1] = static_cast<char>('0' + (n % 10));
        } else {
            table[offset] = '1';
            table[offset + 1] = static_cast<char>('0' + ((n / 10) % 10));
            table[offset + 2] = static_cast<char>('0' + (n % 10));
        }
    }
    return table;
}

inline constexpr auto binary_small_decimal_tokens = make_binary_small_decimal_tokens();

[[nodiscard]] constexpr std::string_view http_static_content_length_token(std::uint64_t length) noexcept {
    if (length < 128U) {
        const auto n = static_cast<std::size_t>(length);
        const std::size_t digits = n < 10U ? 1U : (n < 100U ? 2U : 3U);
        return std::string_view(binary_small_decimal_tokens.data() + n * 3U, digits);
    }
    if (length == 4096U) {
        return "4096";
    }
    if (length == 65536U) {
        return "65536";
    }
    return {};
}

template <typename sink_type>
[[nodiscard]] inline bool append_http_binary_interim_response_fields(sink_type& fields, const http_interim_response_head& response, std::uint64_t limit) {
    if (!validate_http_binary_interim_response_fields(response, limit)) {
        return false;
    }
    const auto headers = response.headers();
    fields.reserve(headers.size() + 1);
    fields.add(":status", http_static_status_code_token(response.status()));
    for (std::size_t i = 0; i < headers.size(); ++i) {
        append_http_binary_response_field(fields, headers[i].name(), headers[i].value(), classify_response_header_name(headers[i].name()));
    }
    return true;
}

template <typename sink_type>
[[nodiscard]] inline bool append_http_binary_response_fields(sink_type& fields, const http_response& response, const http_framed_response_head_plan& plan, std::uint64_t limit, std::optional<std::time_t> generated_date = std::nullopt) {
    // The owning header block already enforces syntax, sender metadata grammar
    // and singleton rules. Only binary framing and section limits remain here.
    const auto known_bits = response_known_header_bits(response);
    const auto status_value = http_static_status_code_token(plan.body_plan().response_status());
    binary_field_section_size section_size(limit);
    if (!section_size.add(":status", status_value)) {
        return false;
    }
    std::size_t field_count = 0;
    const auto& headers = response.headers();
    // A replaceable chunked hint has no binary-protocol form; Content-Length
    // comes exclusively from the prepared plan used for content accounting.
    constexpr auto writer_framed_bits = response_header_content_length | response_header_transfer_encoding;
    for (const auto& header : headers) {
        if ((http_response_header_access::known_bit(header) & writer_framed_bits) != 0) {
            continue;
        }
        if (!section_size.add(header.name(), header.value())) {
            return false;
        }
        ++field_count;
    }
    std::optional<std::array<char, http_imf_fixdate_size>> formatted_date;
    std::string_view generated_date_value;
    if ((known_bits & response_header_date) == 0 && generated_date) {
        formatted_date = format_http_date(*generated_date);
        if (formatted_date) {
            generated_date_value = std::string_view(formatted_date->data(), formatted_date->size());
            if (!section_size.add("date", generated_date_value)) {
                return false;
            }
            ++field_count;
        }
    }
    std::array<char, max_decimal_size> content_length_bytes;
    std::string_view content_length_value;
    bool static_content_length = false;
    if (const auto content_length = plan.content_length()) {
        content_length_value = http_static_content_length_token(*content_length);
        if (!content_length_value.empty()) {
            static_content_length = true;
        } else {
            content_length_value = format_decimal(content_length_bytes, *content_length);
        }
        if (!section_size.add("content-length", content_length_value)) {
            return false;
        }
        ++field_count;
    }
    if (field_count > max_http_header_fields) {
        return false;
    }

    fields.reserve(field_count + 1);
    fields.add(":status", status_value, false);
    for (const auto& header : headers) {
        const auto known_bit = http_response_header_access::known_bit(header);
        if ((known_bit & writer_framed_bits) != 0) {
            continue;
        }
        append_http_binary_response_field(fields, header.name(), header.value(), known_bit);
    }
    if (!generated_date_value.empty()) {
        fields.add_owned_value("date", generated_date_value, false);
    }
    if (!content_length_value.empty()) {
        if (static_content_length) {
            fields.add("content-length", content_length_value, false);
        } else {
            fields.add_owned_value("content-length", content_length_value, false);
        }
    }
    return true;
}

[[nodiscard]] inline std::optional<http_priority_fields> parse_http_binary_response_priority(const http_response_headers& headers) noexcept {
    const auto parsed = parse_http_priority(headers);
    if (!parsed || (!parsed->urgency_ && !parsed->incremental_)) {
        return std::nullopt;
    }
    return *parsed;
}

// RFC 9218: response parameters override only the corresponding request parameters.
template <typename native_priority_type>
void apply_http_binary_response_priority(native_priority_type& priority, const http_priority_fields& overrides) noexcept {
    if (overrides.urgency_) {
        priority.urgency = overrides.urgency_->value();
    }
    if (overrides.incremental_) {
        priority.inc = *overrides.incremental_;
    }
}

class binary_websocket_response_preparation final {
public:
    explicit binary_websocket_response_preparation(const http_request& request, const websocket_server_handshake_options& options) :
        subprotocol_(choose_websocket_subprotocol(request, options.supported_subprotocols_)),
        compression_(websocket_negotiate_permessage_deflate(request, options.deflate_)),
        extensions_(compression_),
        response_fields_(options.response_headers_) {}

    [[nodiscard]] std::string_view subprotocol() const noexcept {
        return subprotocol_;
    }
    [[nodiscard]] websocket_compression compression() const noexcept {
        return compression_;
    }
    [[nodiscard]] std::string_view extensions() const& noexcept RUVIA_LIFETIMEBOUND {
        return extensions_.view();
    }
    std::string_view extensions() const&& = delete;
    [[nodiscard]] std::span<const http_header_view> response_fields() const noexcept {
        return response_fields_;
    }

private:
    std::string_view subprotocol_;
    websocket_compression compression_;
    websocket_compression_extension extensions_;
    std::span<const http_header_view> response_fields_;
};

// The sink borrows the inline extension text; keep the preparation alive
// until the transport has consumed the fields.
template <typename sink_type>
[[nodiscard]] inline bool append_http_binary_websocket_response_fields(sink_type& fields, const binary_websocket_response_preparation& preparation, std::uint64_t limit, std::optional<std::time_t> generated_date = std::nullopt) {
    const auto subprotocol = preparation.subprotocol();
    const auto extensions = preparation.extensions();
    const auto response_fields = preparation.response_fields();
    binary_field_section_size section_size(limit);
    if (response_fields.size() > max_http_header_fields || !section_size.add(":status", "200") || (!subprotocol.empty() && !section_size.add("sec-websocket-protocol", subprotocol)) || (!extensions.empty() && !section_size.add("sec-websocket-extensions", extensions))) {
        return false;
    }
    bool has_date = false;
    for (const auto& field : response_fields) {
        validate_websocket_response_header(field);
        if (!section_size.add(field.name(), field.value())) {
            return false;
        }
        has_date = has_date || (generated_date && http_ascii_equals_ignore_case(field.name(), "date"));
    }

    std::optional<std::array<char, http_imf_fixdate_size>> formatted_date;
    std::string_view date;
    if (generated_date && !has_date) {
        formatted_date = format_http_date(*generated_date);
        if (formatted_date) {
            date = std::string_view(formatted_date->data(), formatted_date->size());
            if (!section_size.add("date", date)) {
                return false;
            }
        }
    }
    const auto field_count = response_fields.size() + static_cast<std::size_t>(!date.empty()) + static_cast<std::size_t>(!subprotocol.empty()) + static_cast<std::size_t>(!extensions.empty());
    if (field_count > max_http_header_fields) {
        return false;
    }

    fields.reserve(field_count + 1);
    fields.add(":status", "200");
    if (!date.empty()) {
        fields.add_owned_value("date", date);
    }
    if (!subprotocol.empty()) {
        fields.add("sec-websocket-protocol", subprotocol);
    }
    if (!extensions.empty()) {
        fields.add("sec-websocket-extensions", extensions);
    }
    for (const auto& field : response_fields) {
        fields.add_lowercase(field.name(), field.value());
    }
    return true;
}

struct http_stream_request_head_access final {
    [[nodiscard]] static http_stream_request_head_event make_empty() noexcept {
        return http_stream_request_head_event{};
    }

    static void refresh_content(http_stream_request_head_event& event, http_request_content_indication content) noexcept {
        event.content_ = content;
        event.snapshot_.content_ = content;
    }

    static void set_priority_update(http_stream_request_head_event& event, http_priority_fields fields) noexcept {
        event.snapshot_.priority_update_ = fields;
    }

    [[nodiscard]] static std::string_view raw_authority(const http_stream_request_head_event& event) noexcept {
        return event.has_authority_ ? event.slice(event.authority_) : std::string_view{};
    }

    [[nodiscard]] static http_stream_request_head_event build_outbound_push(http_stream_id stream_id, const http_request_head_view& request, std::string_view authority);
};

// Shared incremental decoder/validator for inbound HTTP/2 and HTTP/3 request heads.
// Writes field bytes directly into http_stream_request_head_event's single contiguous
// arena as fields arrive and validates syntax/semantics per field before buffering.
class binary_request_head_decoder final {
public:
    struct completion_options final {
        bool enable_connect_protocol_{true};
        bool peer_settings_known_{true};
        std::optional<http_priority_fields> priority_update_{};
        std::optional<bool> override_body_open_{};
        std::optional<bool> stream_ended_{};
    };

    binary_request_head_decoder(http_stream_id stream_id, http_protocol_version version, bool stream_ended, bool early_data, bool validate_connect_host_syntax = false) noexcept;

    [[nodiscard]] bool accept_header(std::string_view name, std::string_view value, http_request_target_policy target_policy = http_request_target_policy::strict_rfc3986);
    [[nodiscard]] bool finalize(const completion_options& options, http_request_target_policy target_policy = http_request_target_policy::strict_rfc3986);

    [[nodiscard]] bool has_method() const noexcept {
        return event_.has_method_;
    }
    [[nodiscard]] http_known_method known_method() const noexcept {
        return known_method_;
    }
    [[nodiscard]] std::string_view method() const noexcept {
        return event_.method();
    }
    [[nodiscard]] std::string_view scheme() const noexcept {
        return event_.scheme();
    }
    [[nodiscard]] std::string_view authority() const noexcept {
        return http_stream_request_head_access::raw_authority(event_);
    }
    [[nodiscard]] std::string_view path() const noexcept {
        return event_.path();
    }
    [[nodiscard]] bool connect() const noexcept {
        return event_.connect();
    }
    [[nodiscard]] bool extended_connect() const noexcept {
        return event_.has_protocol_;
    }
    [[nodiscard]] bool websocket_requested() const noexcept {
        return http_canonical_extended_connect_protocol(event_.protocol()) == "websocket";
    }
    [[nodiscard]] bool stream_ended() const noexcept {
        return event_.snapshot_.initial_end_stream_;
    }
    [[nodiscard]] bool saw_priority_field() const noexcept {
        return saw_priority_field_;
    }
    [[nodiscard]] std::optional<std::uint64_t> declared_content_length() const noexcept {
        return content_length_.value();
    }
    [[nodiscard]] http_field_block extract_push_headers() const;
    [[nodiscard]] http_stream_request_head_event take_event() && noexcept {
        return std::move(event_);
    }

private:
    friend struct http_stream_request_head_access;

    [[nodiscard]] bool append_storage_text(std::string_view text, http_stream_request_head_event::text_slice& slice);

    http_stream_request_head_event event_;
    request_field_state request_fields_{request_field_framing::binary};
    http_content_length_state content_length_;
    std::string joined_cookie_;
    http_stream_request_head_event::text_slice first_cookie_{};
    http_known_method known_method_{http_known_method::unknown};
    std::uint16_t scheme_default_port_{0};
    bool regular_seen_{false};
    bool saw_priority_field_{false};
    bool validate_connect_host_syntax_{false};
};

class http_remote_content_allowed_without_length final {
public:
    [[nodiscard]] constexpr std::uint64_t received_bytes() const noexcept {
        return received_bytes_;
    }

private:
    friend class http_remote_content_state;

    explicit constexpr http_remote_content_allowed_without_length(std::uint64_t received_bytes = 0) noexcept :
        received_bytes_(received_bytes) {}

    std::uint64_t received_bytes_{0};
};

class http_remote_content_allowed_known_length final {
public:
    [[nodiscard]] constexpr std::uint64_t declared_length() const noexcept {
        return declared_length_;
    }

    [[nodiscard]] constexpr std::uint64_t received_bytes() const noexcept {
        return received_bytes_;
    }

private:
    friend class http_remote_content_state;

    explicit constexpr http_remote_content_allowed_known_length(std::uint64_t declared_length, std::uint64_t received_bytes = 0) noexcept :
        declared_length_(declared_length),
        received_bytes_(received_bytes) {}

    std::uint64_t declared_length_;
    std::uint64_t received_bytes_{0};
};

class http_remote_content_metadata_only_known_length final {
public:
    [[nodiscard]] constexpr std::uint64_t declared_length() const noexcept {
        return declared_length_;
    }

private:
    friend class http_remote_content_state;

    explicit constexpr http_remote_content_metadata_only_known_length(std::uint64_t declared_length) noexcept :
        declared_length_(declared_length) {}

    std::uint64_t declared_length_;
};

enum class http_remote_content_accounting_result : std::uint8_t {
    accepted,
    counter_overflow,
    declared_length_exceeded,
    content_forbidden,
};

// Unified peer-content allowance, Content-Length ownership, and received-byte
// accounting shared by HTTP/2 and HTTP/3. HEAD/204/304 responses retain
// representation length metadata while rejecting non-empty DATA as content.
class http_remote_content_state final {
public:
    constexpr http_remote_content_state() noexcept = default;

    [[nodiscard]] bool declare_known_length(std::uint64_t length) noexcept {
        if (const auto* known = allowed_known_length(); known != nullptr) {
            return known->declared_length() == length;
        }
        if (const auto* known = metadata_only_known_length(); known != nullptr) {
            return known->declared_length() == length;
        }
        if (const auto* allowed = allowed_without_length(); allowed != nullptr) {
            if (allowed->received_bytes() != 0) {
                return false;
            }
            state_ = http_remote_content_allowed_known_length(length);
            return true;
        }
        if (metadata_only_without_length() != nullptr) {
            state_ = http_remote_content_metadata_only_known_length(length);
            return true;
        }
        return false;
    }

    [[nodiscard]] bool select_metadata_only() noexcept {
        if (metadata_only_without_length() != nullptr || metadata_only_known_length() != nullptr) {
            return true;
        }
        if (const auto* allowed = allowed_without_length(); allowed != nullptr) {
            if (allowed->received_bytes() != 0) {
                return false;
            }
            state_ = std::monostate{};
            return true;
        }
        if (const auto* allowed = allowed_known_length(); allowed != nullptr) {
            if (allowed->received_bytes() != 0) {
                return false;
            }
            state_ = http_remote_content_metadata_only_known_length(allowed->declared_length());
            return true;
        }
        return false;
    }

    [[nodiscard]] http_remote_content_accounting_result account(std::size_t bytes_value) noexcept {
        const auto amount = static_cast<std::uint64_t>(bytes_value);
        if (auto* allowed = std::get_if<http_remote_content_allowed_without_length>(&state_); allowed != nullptr) {
            if (amount > (std::numeric_limits<std::uint64_t>::max)() - allowed->received_bytes_) {
                return http_remote_content_accounting_result::counter_overflow;
            }
            allowed->received_bytes_ += amount;
            return http_remote_content_accounting_result::accepted;
        }
        if (auto* allowed = std::get_if<http_remote_content_allowed_known_length>(&state_); allowed != nullptr) {
            if (amount > (std::numeric_limits<std::uint64_t>::max)() - allowed->received_bytes_) {
                return http_remote_content_accounting_result::counter_overflow;
            }
            if (allowed->received_bytes_ > allowed->declared_length_ || amount > allowed->declared_length_ - allowed->received_bytes_) {
                return http_remote_content_accounting_result::declared_length_exceeded;
            }
            allowed->received_bytes_ += amount;
            return http_remote_content_accounting_result::accepted;
        }
        return bytes_value == 0 ? http_remote_content_accounting_result::accepted : http_remote_content_accounting_result::content_forbidden;
    }

    [[nodiscard]] constexpr const http_remote_content_allowed_without_length* allowed_without_length() const& noexcept {
        return std::get_if<http_remote_content_allowed_without_length>(&state_);
    }
    const http_remote_content_allowed_without_length* allowed_without_length() const&& = delete;

    [[nodiscard]] constexpr const http_remote_content_allowed_known_length* allowed_known_length() const& noexcept {
        return std::get_if<http_remote_content_allowed_known_length>(&state_);
    }
    const http_remote_content_allowed_known_length* allowed_known_length() const&& = delete;

    [[nodiscard]] constexpr const void* metadata_only_without_length() const& noexcept {
        return std::holds_alternative<std::monostate>(state_) ? this : nullptr;
    }
    const void* metadata_only_without_length() const&& = delete;

    [[nodiscard]] constexpr const http_remote_content_metadata_only_known_length* metadata_only_known_length() const& noexcept {
        return std::get_if<http_remote_content_metadata_only_known_length>(&state_);
    }
    const http_remote_content_metadata_only_known_length* metadata_only_known_length() const&& = delete;

    [[nodiscard]] constexpr std::optional<std::uint64_t> declared_length() const noexcept {
        if (const auto* known = allowed_known_length()) {
            return known->declared_length();
        }
        if (const auto* metadata = metadata_only_known_length()) {
            return metadata->declared_length();
        }
        return std::nullopt;
    }

    [[nodiscard]] constexpr http_message_content_semantics message_content_semantics() const noexcept {
        return metadata_only_without_length() != nullptr || metadata_only_known_length() != nullptr
            ? http_message_content_semantics::metadata_only
            : http_message_content_semantics::content;
    }

    [[nodiscard]] constexpr bool terminal_length_valid() const noexcept {
        const auto* known = allowed_known_length();
        return known == nullptr || known->received_bytes() == known->declared_length();
    }

private:
    std::variant<http_remote_content_allowed_without_length, http_remote_content_allowed_known_length, std::monostate, http_remote_content_metadata_only_known_length> state_{http_remote_content_allowed_without_length()};
};

// Shared incremental decoder/validator for inbound HTTP/2 and HTTP/3 response heads.
class binary_response_head_decoder final {
public:
    binary_response_head_decoder(http_protocol_version version, http_known_method request_method) noexcept :
        version_(version),
        request_method_(request_method) {}

    [[nodiscard]] bool accept_header(std::string_view name, std::string_view value) {
        if (name.empty()) {
            return false;
        }
        if (name.front() == ':') {
            if (name != ":status" || status_.has_value() || saw_regular_) {
                return false;
            }
            // RFC 9110 §15: a received 000..099 or 600..999 is processed as a 5xx response.
            const auto parsed = http_received_status::try_parse(value);
            if (!parsed || parsed->status() == http_status::switching_protocols) {
                return false;
            }
            status_ = *parsed;
            content_semantics_ = classify_http_response_content_semantics(request_method_, parsed->status());
            return true;
        }
        if (!status_.has_value() || !is_valid_binary_field_name(name) || !is_valid_http_header_value(value) || is_forbidden_http_binary_response_field(name)) {
            return false;
        }
        saw_regular_ = true;
        if (!status_->status().is_informational() && content_semantics_ != http_response_content_semantics::connect_tunnel && classify_http_field(name) == http_field_kind::content_length) {
            if (content_length_.parse_field(value) != http_content_length_parse_status::ok) {
                return false;
            }
        }
        if (fields_.size() >= max_http_header_fields) {
            return false;
        }
        if (fields_.empty()) {
            fields_.reserve(16, 256);
        }
        fields_.append(name, value);
        return true;
    }

    [[nodiscard]] std::optional<http_received_status> status() const noexcept {
        return status_;
    }
    [[nodiscard]] bool is_informational() const noexcept {
        return status_.has_value() && status_->status().is_informational();
    }
    [[nodiscard]] http_response_content_semantics content_semantics() const noexcept {
        return content_semantics_;
    }

    [[nodiscard]] std::optional<http_client_response_head> finalize_informational(bool stream_ended) {
        if (!is_informational() || stream_ended) {
            return std::nullopt;
        }
        auto head = http_client_response_head_access::make(*status_, version_);
        if (!fields_.empty()) {
            http_client_response_head_access::headers(head) = std::move(fields_);
        }
        return head;
    }

    [[nodiscard]] std::optional<http_client_response_head> finalize_final(http_remote_content_state& remote_content, bool stream_ended) {
        if (!status_.has_value() || status_->status().is_informational()) {
            return std::nullopt;
        }
        auto staged_content = remote_content;
        if (content_semantics_ != http_response_content_semantics::connect_tunnel) {
            if (const auto length = content_length_.value(); length.has_value() && !staged_content.declare_known_length(*length)) {
                return std::nullopt;
            }
            if (content_semantics_ == http_response_content_semantics::without_content && !staged_content.select_metadata_only()) {
                return std::nullopt;
            }
            if (stream_ended && !staged_content.terminal_length_valid()) {
                return std::nullopt;
            }
        }
        remote_content = staged_content;
        auto head = http_client_response_head_access::make(*status_, version_);
        if (const auto length = remote_content.declared_length()) {
            http_client_response_head_access::content_length(head, *length);
        }
        if (!fields_.empty()) {
            http_client_response_head_access::headers(head) = std::move(fields_);
        }
        return head;
    }

private:
    http_field_block fields_;
    http_content_length_state content_length_;
    std::optional<http_received_status> status_;
    http_protocol_version version_;
    http_known_method request_method_;
    http_response_content_semantics content_semantics_{http_response_content_semantics::with_content};
    bool saw_regular_{false};
};

}  // namespace ruvia::detail
