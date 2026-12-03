#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

#include "borrowed_text.h"
#include "http2_connection.h"
#include "http2_engine.h"
#include "http2_frame.h"
#include "http2_push.h"
#include "http2_stream_state.h"
#include "http_binary_message.h"
#include "http_field_kind.h"
#include "http_header.h"
#include "http_message.h"
#include "http_multiplexed_stream.h"
#include "http_priority.h"
#include "http_request.h"
#include "http_request_head_view.h"
#include "http_response.h"
#include "http_response_body.h"
#include "http_response_stream.h"
#include "websocket_client_handshake.h"
#include "websocket_handshake.h"
#include "websocket_negotiation.h"

namespace ruvia {

http2_setting_entry http2_received_settings::at(std::size_t index) const {
    if (index >= size_) {
        throw std::out_of_range("HTTP/2 received SETTINGS index out of range");
    }
    return entries_[index];
}

// Intrusively reference-counted so escaped DATA credits can safely return
// flow-control credit or outlive the public http2_connection facade.
namespace detail {

class http2_connection_owner_endpoint final : public detail::http_received_data_target {
public:
    http2_connection_owner_endpoint(http_connection_role role, const http2_connection_options& options) :
        connection_(role, options) {}

    void return_credit(std::uint64_t stream_id, std::size_t bytes) noexcept override {
        while (bytes != 0) {
            const auto chunk = static_cast<std::uint32_t>(bytes < UINT32_MAX ? bytes : UINT32_MAX);
            connection_.return_received_data(static_cast<std::uint32_t>(stream_id), chunk);
            bytes -= chunk;
        }
    }

    template <typename event_record_type>
    [[nodiscard]] ::ruvia::http2_event materialize_public_http2_event(event_record_type& value) {
        using value_type = std::decay_t<event_record_type>;
        if constexpr (std::is_same_v<value_type, http2_request_head_event>) {
            auto* stream = connection_.stream(value.stream_id());
            value.refresh_content(stream != nullptr ? stream->request_content_indication() : http_request_content_indication::no_content);
            return ::ruvia::http2_event(std::move(value));
        } else if constexpr (std::is_same_v<value_type, detail::http2_message_data_record>) {
            return ::ruvia::http2_event(detail::http_stream_event_access::make<http2_data_event>(value.stream_id_, value.bytes_, false, detail::http_received_data_credit_access::make(this, value.stream_id_, value.flow_control_bytes_)));
        } else if constexpr (std::is_same_v<value_type, detail::http2_tunnel_data_record>) {
            return ::ruvia::http2_event(detail::http_stream_event_access::make<http2_tunnel_data_event>(value.stream_id_, value.bytes_, false, detail::http_received_data_credit_access::make(this, value.stream_id_, value.flow_control_bytes_)));
        } else {
            return ::ruvia::http2_event(std::move(value));
        }
    }

    detail::http2_engine connection_;
};

}  // namespace detail

http2_request_head_event::http2_request_head_event(http2_request_head_event&& other) noexcept :
    storage_(std::move(other.storage_)),
    headers_(std::move(other.headers_)),
    pseudo_header_order_(other.pseudo_header_order_),
    pseudo_header_count_(std::exchange(other.pseudo_header_count_, 0)),
    stream_id_(std::exchange(other.stream_id_, 0)),
    method_(other.method_),
    scheme_(other.scheme_),
    authority_(other.authority_),
    host_(other.host_),
    path_(other.path_),
    protocol_(other.protocol_),
    cookie_(other.cookie_),
    snapshot_(other.snapshot_),
    expectations_(other.expectations_),
    content_(other.content_),
    has_authority_(other.has_authority_),
    has_host_(other.has_host_),
    has_path_(other.has_path_),
    has_cookie_(other.has_cookie_),
    standard_connect_(other.standard_connect_) {}

http2_request_head_event http2_request_head_event::from_stream(const detail::http2_stream_state& stream, http2_server_request_snapshot snapshot) {
    http2_request_head_event event;
    event.stream_id_ = stream.id();
    event.snapshot_ = snapshot;
    event.expectations_ = stream.request_expectations();
    event.content_ = snapshot.content_;
    const auto pseudo_order = stream.request_pseudo_header_order();
    event.pseudo_header_count_ = static_cast<std::uint8_t>(pseudo_order.size());
    for (std::size_t index = 0; index < pseudo_order.size(); ++index) {
        event.pseudo_header_order_[index] = pseudo_order[index];
    }

    const auto method = stream.request_method();
    const auto scheme = stream.request_scheme();
    const auto authority = stream.request_authority();
    const auto path = stream.request_path();
    const auto protocol = stream.request_protocol();
    const auto cookie = stream.request_cookie();
    const auto header_count = stream.remote_header_count();

    std::size_t total_bytes = method.size() + scheme.size() + authority.size() + path.size() + protocol.size() + cookie.size();
    for (std::size_t index = 0; index < header_count; ++index) {
        const auto field = stream.remote_header_at(index);
        total_bytes += field.name_.size() + field.value_.size();
    }
    if (total_bytes > (std::numeric_limits<std::uint32_t>::max)()) {
        throw std::length_error("HTTP/2 request head storage exceeds uint32_t range");
    }

    event.storage_.reserve(total_bytes);
    const auto append_text = [&event](std::string_view text) noexcept -> text_slice {
        const auto offset = static_cast<std::uint32_t>(event.storage_.size());
        event.storage_.append(text.data(), text.size());
        return text_slice{.offset_ = offset, .size_ = static_cast<std::uint32_t>(text.size())};
    };

    event.method_ = append_text(method);
    event.scheme_ = append_text(scheme);
    event.authority_ = append_text(authority);
    event.path_ = append_text(path);
    event.protocol_ = append_text(protocol);
    event.cookie_ = append_text(cookie);
    event.has_authority_ = stream.has_authority();
    event.has_host_ = stream.has_host();
    event.has_path_ = stream.has_path();
    event.has_cookie_ = stream.has_cookie();
    const auto* pending = stream.tunnel().pending();
    event.standard_connect_ = pending != nullptr && pending->form() == detail::http2_connect_form::standard;

    if (header_count != 0) {
        event.headers_.reserve(header_count);
        const auto host_index = stream.host_header_index();
        for (std::size_t index = 0; index < header_count; ++index) {
            const auto field = stream.remote_header_at(index);
            const auto name_slice = append_text(field.name_);
            const auto value_slice = append_text(field.value_);
            if (event.has_host_ && index == host_index && field.kind_ == detail::http_field_kind::host) {
                event.host_ = value_slice;
            }
            event.headers_.push_back(header_slice{
                .name_offset_ = name_slice.offset_,
                .name_size_ = name_slice.size_,
                .value_offset_ = value_slice.offset_,
                .value_size_ = value_slice.size_,
                .kind_ = field.kind_,
            });
        }
    }
    return event;
}

http2_server_request_view http2_request_head_event::request_view() const& noexcept {
    if (stream_id_ == 0 || method_.size_ == 0) {
        return {};
    }
    const auto effective_authority = has_authority_ ? slice(authority_) : (has_host_ ? slice(host_) : std::string_view{});
    return http2_server_request_view{
        .method_ = slice(method_),
        .scheme_ = slice(scheme_),
        .path_ = slice(path_),
        .authority_ = effective_authority,
        .protocol_ = slice(protocol_),
        .pseudo_header_order_ = {pseudo_header_order_.data(), pseudo_header_count_},
    };
}

http_request http2_request_head_event::build_request(borrowed_text body) const& {
    if (stream_id_ == 0) {
        throw std::logic_error("HTTP/2 request head event is not active");
    }
    const detail::binary_request_materialization_spec spec{
        .version_ = http_protocol_version::http2,
        .target_form_ = http_request_target_form::http2,
        .method_ = slice(method_),
        .scheme_ = slice(scheme_),
        .authority_ = slice(authority_),
        .host_ = has_host_ ? slice(host_) : std::string_view{},
        .path_ = slice(path_),
        .protocol_ = slice(protocol_),
        .cookie_ = has_cookie_ ? slice(cookie_) : std::string_view{},
        .body_ = body.view(),
        .regular_header_count_ = headers_.size(),
        .has_authority_ = has_authority_,
        .has_host_ = has_host_,
        .has_path_ = has_path_,
        .has_cookie_ = has_cookie_,
        .standard_connect_ = standard_connect_,
        .failure_message_ = "validated HTTP/2 request cannot be materialized",
    };
    return detail::materialize_binary_http_request(spec, [this](std::size_t index) noexcept {
        const auto& header_value = headers_[index];
        return std::pair{
            http_header_view{
                std::string_view(storage_).substr(header_value.name_offset_, header_value.name_size_),
                std::string_view(storage_).substr(header_value.value_offset_, header_value.value_size_),
            },
            header_value.kind_,
        };
    });
}

void http2_connection::impl_deleter_type::operator()(detail::http2_connection_owner_endpoint* value) const noexcept {
    if (value != nullptr) {
        value->release();
    }
}

http2_connection::http2_connection(http_connection_role role, const http2_connection_options& options) {
    // Even a peer's first WINDOW_UPDATE would end a connection without budget.
    if (options.max_non_progress_frames_ == 0) {
        throw std::invalid_argument("HTTP/2 non-progress frame budget must be positive");
    }
    if (options.max_concurrent_streams_ == 0 || options.max_concurrent_streams_ > 65536 || options.initial_window_size_ > 0x7fffffffU || options.max_frame_size_ < http2_default_max_frame_size || options.max_frame_size_ > http2_max_frame_size || options.max_header_list_size_ == 0 || !detail::is_valid_http_request_target_policy(options.request_target_policy_)) {
        throw std::invalid_argument("invalid HTTP/2 local SETTINGS options");
    }
    impl_.reset(new detail::http2_connection_owner_endpoint(role, options));
    impl_->connection_.begin_connection();
}

http2_connection http2_connection::server(http2_connection_options options) {
    // Server push (RFC 9113 section 8.4) and ORIGIN receipt (RFC 8336 section 2)
    // are client roles; a server configured with them would silently ignore them.
    if (options.enable_push_ || options.receive_origin_advertisements_) {
        throw std::invalid_argument("HTTP/2 server connection does not accept client-only options");
    }
    return http2_connection(http_connection_role::server, options);
}

http2_connection http2_connection::client(http2_connection_options options) {
    return http2_connection(http_connection_role::client, options);
}

http2_connection::~http2_connection() = default;
http2_connection::http2_connection(http2_connection&&) noexcept = default;
http2_connection& http2_connection::operator=(http2_connection&&) noexcept = default;

websocket_handshake_validation_result http2_connection::validate_websocket_handshake(std::uint32_t stream_id, const http_request& request, websocket_handshake_validation_options options) const noexcept {
    const auto* stream = impl_->connection_.stream(stream_id);
    if (stream == nullptr || !detail::http2_websocket_connect_ready(*stream)) {
        return websocket_handshake_error::invalid_request;
    }
    // RFC 8441 section 5: :protocol supersedes the RFC 6455 key exchange, so
    // Sec-WebSocket-Key and Sec-WebSocket-Accept are not processed here.
    return detail::validate_extended_connect_websocket_headers(request, options);
}

std::variant<websocket_extended_connect_negotiation, http_response_head_error> http2_connection::submit_websocket_handshake(std::uint32_t stream_id, const http_request& request, const websocket_handshake_validation_result& validation, websocket_server_handshake_options options) {
    return impl_->connection_.submit_websocket_handshake(stream_id, request, validation, options);
}

http_connection_role http2_connection::role() const noexcept {
    return impl_->connection_.role();
}

bool http2_connection::header_block_in_progress() const noexcept {
    return impl_->connection_.header_block_in_progress();
}

const std::optional<http2_peer_settings>& http2_connection::peer_settings() const& noexcept {
    return impl_->connection_.peer_settings();
}

std::uint64_t http2_connection::received_stream_progress() const noexcept {
    return impl_->connection_.received_stream_progress();
}

http2_feed_status http2_connection::feed(borrowed_text input) & {
    return impl_->connection_.feed(input.view());
}

std::optional<http2_event> http2_connection::next_event() & {
    auto& connection = impl_->connection_;
    auto* event = connection.peek_event();
    if (event == nullptr) {
        return std::nullopt;
    }
    auto result_value = std::visit([this](auto& value) {
        return impl_->materialize_public_http2_event(value);
    }, event->value());
    connection.consume_event();
    return std::optional<http2_event>(std::move(result_value));
}

http2_output_batch_result http2_connection::drain_output_batch(std::size_t max_bytes, std::string& output, http2_data_output_observer_type observer, void* observer_context) {
    return impl_->connection_.drain_output_batch(max_bytes, output, observer, observer_context);
}

bool http2_connection::wants_write() const noexcept {
    return impl_->connection_.wants_write();
}

std::variant<std::uint32_t, http_submit_status> http2_connection::submit_request_head(const http_request_head_view& request) {
    return impl_->connection_.submit_request_head(request);
}

std::variant<std::uint32_t, http_submit_status> http2_connection::submit_websocket_request_head(const websocket_client_negotiation& negotiation, std::string_view scheme, std::string_view authority, std::string_view target, borrowed_http_headers headers, http_request_field_source source) {
    const auto staged_headers = detail::stage_websocket_extended_connect_fields(negotiation, headers.view());
    return submit_request_head({
        .method_ = "CONNECT",
        .protocol_ = "websocket",
        .scheme_ = scheme,
        .authority_ = authority,
        .target_ = target,
        .headers_ = staged_headers.view(),
        .field_source_ = source,
    });
}

http_data_submit_result http2_connection::submit_data(std::uint32_t stream_id, std::string_view bytes_value, http2_end_stream end_stream, std::size_t max_payload_bytes) {
    return impl_->connection_.submit_data(stream_id, bytes_value, end_stream, max_payload_bytes);
}

http_request_content_release_status http2_connection::release_request_content(std::uint32_t stream_id) noexcept {
    return impl_->connection_.release_request_content(stream_id);
}

http_submit_status http2_connection::submit_connect_response_head(std::uint32_t stream_id, const http_response& response) {
    return impl_->connection_.submit_connect_response_head(stream_id, response);
}

http_submit_status http2_connection::submit_interim_response_head(std::uint32_t stream_id, const http_interim_response_head& response) {
    return impl_->connection_.submit_interim_response_head(stream_id, response);
}

std::variant<http_buffered_response_write_plan, http_response_head_error> http2_connection::submit_response_head(std::uint32_t stream_id, const http_response& response, http_buffered_response_write_plan write_plan) {
    return impl_->connection_.submit_response_head(stream_id, response, std::move(write_plan));
}

std::variant<http_response_stream_commit_plan, http_response_head_error> http2_connection::submit_streaming_response_head(std::uint32_t stream_id, http_response response, http_response_trailer_intent trailer_intent) {
    return impl_->connection_.submit_streaming_response_head(stream_id, std::move(response), trailer_intent);
}

http_finish_status http2_connection::finish_request(std::uint32_t stream_id, std::span<const http_header_view> trailers) {
    return impl_->connection_.finish_request(stream_id, trailers);
}

http_finish_status http2_connection::finish_response(std::uint32_t stream_id, const http_response_trailer_section& trailers) {
    return impl_->connection_.finish_response(stream_id, trailers);
}

http_finish_status http2_connection::finish_stream(std::uint32_t stream_id) {
    return impl_->connection_.finish_stream(stream_id);
}

std::variant<http2_request_head_event, http2_push_submit_error> http2_connection::submit_push_request(std::uint32_t associated_stream_id, const http_request_head_view& request) {
    return impl_->connection_.submit_push_promise(associated_stream_id, request);
}

http_submit_status http2_connection::submit_origin_advertisement(std::span<const std::string_view> origins) {
    return impl_->connection_.submit_origin_advertisement(origins);
}

http_submit_status http2_connection::submit_alternative_service_advertisement(std::uint32_t stream_id, std::string_view origin, std::string_view field_value) {
    return impl_->connection_.submit_alternative_service_advertisement(stream_id, origin, field_value);
}

http_submit_status http2_connection::submit_priority_update(std::uint32_t stream_id, http_priority_fields fields_value) {
    return impl_->connection_.submit_priority_update(stream_id, fields_value);
}

http_submit_status http2_connection::submit_reset(std::uint32_t stream_id, http2_error_code error) {
    return impl_->connection_.submit_reset(stream_id, error);
}

http_submit_status http2_connection::submit_ping() {
    return impl_->connection_.submit_ping();
}

http_submit_status http2_connection::submit_max_concurrent_streams(std::uint32_t limit) {
    return impl_->connection_.submit_max_concurrent_streams(limit);
}

std::size_t http2_connection::available_request_streams(std::size_t local_limit) const noexcept {
    return impl_->connection_.available_local_request_streams(local_limit);
}

std::size_t http2_connection::pending_data_output_bytes(std::uint32_t stream_id) const noexcept {
    return impl_->connection_.pending_data_output_bytes(stream_id);
}

std::optional<http2_send_window_state> http2_connection::send_window_state(std::uint32_t stream_id) const noexcept {
    return impl_->connection_.send_window_state(stream_id);
}

bool http2_connection::stream_aborted(std::uint32_t stream_id) const noexcept {
    return impl_->connection_.stream_aborted(stream_id);
}

http2_stream_receive_status http2_connection::stream_receive_status(std::uint32_t stream_id) const noexcept {
    return impl_->connection_.stream_receive_status(stream_id);
}

http_submit_status http2_connection::begin_drain() {
    return impl_->connection_.begin_drain();
}

http_submit_status http2_connection::finish_drain() {
    return impl_->connection_.finish_drain();
}

void http2_connection::terminate(http2_error_code error) {
    impl_->connection_.terminate(error);
}

bool http2_connection::draining() const noexcept {
    return impl_->connection_.draining();
}

bool http2_connection::drain_final() const noexcept {
    return impl_->connection_.drain_final();
}

bool http2_connection::drained() const noexcept {
    return impl_->connection_.drained();
}

std::optional<http2_error_code> http2_connection::connection_error() const noexcept {
    return impl_->connection_.connection_error();
}

}  // namespace ruvia
