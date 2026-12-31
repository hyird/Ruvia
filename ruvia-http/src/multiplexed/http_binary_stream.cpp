#include "multiplexed/http_binary_stream.h"

#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <utility>

#include <tl/expected.hpp>

#include "fields/http_field_validation.h"
#include "message/http_response_framing.h"
#include "multiplexed/http_binary_message.h"
#include "ruvia/http_capsule.h"
#include "ruvia/http_client_response_head.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_message.h"
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/http_request_expectation.h"
#include "ruvia/http_status.h"

namespace ruvia::detail {

void binary_stream_state::open_content(std::optional<std::uint64_t> length) noexcept {
    send_ = send_phase::content;
    if (length) {
        remaining_ = *length;
        exact_ = true;
    }
}

namespace {

[[nodiscard]] bool indicates_capsules(const http_header_range_view& headers) noexcept {
    // RFC 9297 §3.4: a repeated field is not a Boolean Item.
    const auto field = find_unique_http_header(headers, "capsule-protocol");
    return field.status_ == unique_lookup_status::found && parse_http_capsule_protocol(field.value_) == true;
}

[[nodiscard]] bool has_capsule_content_fields(const http_header_range_view& headers) noexcept {
    // Transfer-Encoding is already forbidden on binary messages.
    return find_first_http_header(headers, "content-length") || find_first_http_header(headers, "content-type");
}

}  // namespace

binary_connect_protocol classify_binary_connect(std::string_view protocol, std::string_view authority, std::string_view path, const http_header_range_view& headers) noexcept {
    if (protocol.empty()) {
        return binary_connect_protocol::plain;
    }
    if (protocol == "websocket") {
        return binary_connect_protocol::websocket;
    }
    // RFC 9298 §3.4 and RFC 9484 §4.4: these tokens define Datagram
    // semantics even without the optional Capsule-Protocol indication.
    const bool masque = protocol == "connect-udp" || protocol == "connect-ip";
    // A query alone does not supply the mandatory absolute path of the
    // expanded proxy URI, even for other schemes (RFC 9298 §2, RFC 9484 §3).
    if (masque && (authority.empty() || !path.starts_with('/'))) {
        return binary_connect_protocol::invalid;
    }
    const bool incompatible = has_capsule_content_fields(headers);
    if (masque) {
        return incompatible ? binary_connect_protocol::invalid : binary_connect_protocol::masque;
    }
    if (indicates_capsules(headers)) {
        return incompatible ? binary_connect_protocol::invalid : binary_connect_protocol::datagrams;
    }
    return incompatible ? binary_connect_protocol::extension_with_content_fields : binary_connect_protocol::extension;
}

binary_connect_protocol binary_stream_state::connect_response_protocol(http_status_code status, const http_header_range_view& headers, bool wire_content_length) const noexcept {
    if (protocol_ == binary_connect_protocol::plain || protocol_ == binary_connect_protocol::websocket || (!supports_datagrams() && !indicates_capsules(headers))) {
        return protocol_;
    }
    // The response can be the first indication for a custom extension.
    // RFC 9297 §3.2 applies to both heads when the tunnel is accepted.
    if (protocol_ == binary_connect_protocol::extension_with_content_fields || forbids_capsule_protocol(status) || wire_content_length || has_capsule_content_fields(headers)) {
        return binary_connect_protocol::invalid;
    }
    return binary_connect_protocol::datagrams;
}

void binary_stream_state::send_request_head(const binary_request_plan& plan) noexcept {
    method_ = plan.method_;
    if (is_connect()) {
        protocol_ = plan.connect_protocol_;
        send_ = send_phase::connect_pending;
    } else if (plan.ends_with_head_) {
        send_ = send_phase::ended;
    } else {
        open_content(plan.declared_length_);
        if (plan.request_.expectation_ == http_client_request_expectation::continue_) {
            send_ = send_phase::awaiting_continue;
        }
    }
}

bool binary_stream_state::receive_request_head(binary_request_head_decoder& decoder, binary_request_head_decoder::completion_options options) {
    if (received_head() || !decoder.finalize(options)) {
        return false;
    }
    const auto& head = decoder.head();
    const auto length = head.declared_content_length();
    if (length && !std::in_range<std::size_t>(*length)) {
        return false;
    }
    method_ = decoder.known_method();
    if (is_connect()) {
        receive_ = receive_phase::connect_pending;
        protocol_ = decoder.connect_protocol();
    } else {
        receive_ = receive_phase::content;
        if (length) {
            remote_content_ = http_remote_content_state(length);
        }
    }
    return true;
}

void binary_stream_state::promise_request(http_known_method method, http_connection_role role) noexcept {
    method_ = method;
    if (role == http_connection_role::server) {
        receive_ = receive_phase::content;
        read_ = read_state::ended;
    } else {
        send_ = send_phase::ended;
    }
}

void binary_stream_state::send_response_head(const http_binary_response_head_plan& plan, bool has_etag) noexcept {
    sent_etag_ = has_etag;
    if (receive_ == receive_phase::connect_pending) {
        receive_ = receive_phase::rejected_connect;
    }
    if (http_stream_ends(plan.end_stream_)) {
        send_ = send_phase::ended;
    } else {
        open_content(plan.data_length());
    }
}

void binary_stream_state::accept_connect(binary_connect_protocol protocol) noexcept {
    protocol_ = protocol;
    receive_ = receive_phase::tunnel;
    // The client may have already sent FIN while waiting for the 2xx.
    if (!send_ended()) {
        send_ = send_phase::tunnel;
    }
}

std::optional<http_client_request_content_signal> binary_stream_state::content_signal(http_status_code status) const noexcept {
    if (send_ == send_phase::awaiting_continue) {
        if (status == http_status::continue_) {
            return http_client_request_content_signal::continue_;
        }
        if (status.is_final()) {
            return http_client_request_content_signal::exchange_complete;
        }
    }
    return std::nullopt;
}

void binary_stream_state::receive_informational(std::optional<http_client_request_content_signal> signal) noexcept {
    receive_ = receive_phase::informational;
    if (signal) {
        send_ = send_phase::content;
    }
}

binary_response_result binary_stream_state::receive_final_response(const http_remote_content_state& content, binary_connect_protocol protocol) noexcept {
    if (protocol != binary_connect_protocol::none) {
        accept_connect(protocol);
    } else {
        receive_ = receive_phase::content;
        // RFC 9298 §3.5 and RFC 9484 §4.5 require aborting a failed
        // proxy request, not draining its response as for ordinary CONNECT.
        if (protocol_ == binary_connect_protocol::masque) {
            return binary_response_result::cancel_request;
        }
        remote_content_ = content;
        if (send_ == send_phase::connect_pending) {
            send_ = send_phase::ended;
            return binary_response_result::submit_empty_fin;
        }
        if (send_ == send_phase::awaiting_continue) {
            send_ = send_phase::canceled;
        }
    }
    return binary_response_result::final_head;
}

http_request_content_release_status binary_stream_state::release_request_content() noexcept {
    if (send_ != send_phase::awaiting_continue) {
        return http_request_content_release_status::not_pending;
    }
    send_ = send_phase::content;
    return http_request_content_release_status::released;
}

http_data_submit_status binary_stream_state::check_data(std::size_t bytes, http_stream_end end) const {
    if (send_ == send_phase::awaiting_continue) {
        return http_data_submit_status::expectation_pending;
    }
    if (send_ == send_phase::canceled) {
        return http_data_submit_status::closed;
    }
    if (!data_allowed() && !(send_ == send_phase::connect_pending && bytes == 0)) {
        throw std::logic_error("HTTP stream is not open for DATA submission");
    }
    if (bytes > remaining_ || (exact_ && http_stream_ends(end) && bytes != remaining_)) {
        return http_data_submit_status::invalid_message;
    }
    return http_data_submit_status::complete;
}

http_finish_status binary_stream_state::check_finish(bool with_trailers) const {
    const auto status = check_data(0, http_stream_end::end_stream);
    if (status == http_data_submit_status::expectation_pending) {
        throw std::logic_error("HTTP stream is awaiting 100-continue");
    }
    if (status == http_data_submit_status::closed) {
        return http_finish_status::closed;
    }
    if (status == http_data_submit_status::invalid_message || (with_trailers && send_ != send_phase::content)) {
        return http_finish_status::invalid_message;
    }
    return http_finish_status::accepted;
}

binary_data_delivery binary_stream_state::receive_data(std::size_t bytes) noexcept {
    if (!read_open()) {
        return tl::unexpected(binary_data_rejection::stream_closed);
    }
    switch (receive_) {
        case receive_phase::content:
            return remote_content_.account(bytes);
        case receive_phase::connect_pending:
            // Optimistic DATA is delivered in wire order, not charged against
            // the CONNECT request's (absent or zero) Content-Length.
            saw_tunnel_data_ = saw_tunnel_data_ || bytes != 0;
            [[fallthrough]];
        case receive_phase::tunnel:
            return http_stream_data_kind::tunnel;
        case receive_phase::rejected_connect:
            return tl::unexpected(binary_data_rejection::discard);
        case receive_phase::head_pending:
        case receive_phase::informational:
        case receive_phase::trailers:
            return tl::unexpected(binary_data_rejection::invalid_message);
    }
    std::terminate();
}

bool binary_stream_state::receive_trailers() noexcept {
    if (!receiving_content() || !remote_content_.can_receive_trailers()) {
        return false;
    }
    receive_ = receive_phase::trailers;
    return true;
}

binary_read_end binary_stream_state::finish_read() noexcept {
    if (!read_open() || !received_head() || (receive_ == receive_phase::content && !remote_content_.terminal_length_valid())) {
        return binary_read_end::invalid_message;
    }
    read_ = read_state::ended;
    if (receive_ == receive_phase::connect_pending || receive_ == receive_phase::rejected_connect) {
        // Acceptance publishes the deferred FIN; rejection never does.
        return binary_read_end::silent;
    }
    return tunnel_established() ? binary_read_end::tunnel : binary_read_end::message;
}

}  // namespace ruvia::detail
