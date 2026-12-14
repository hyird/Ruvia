#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

#include "http2_engine.h"
#include "http2_stream_state.h"
#include "http_binary_message.h"
#include "http_field_kind.h"
#include "http_received_data_target.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http2_connection.h"
#include "ruvia/http2_frame.h"
#include "ruvia/http2_push.h"
#include "ruvia/http_header.h"
#include "ruvia/http_message.h"
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/http_priority.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_body.h"
#include "ruvia/http_response_stream.h"
#include "ruvia/websocket_client_handshake.h"
#include "ruvia/websocket_handshake.h"
#include "websocket_negotiation.h"

namespace ruvia {

http2_setting_entry http2_received_settings::at(std::size_t index) const {
    if (index >= size_) {
        throw std::out_of_range("HTTP/2 received SETTINGS index out of range");
    }
    return entries_[index];
}

struct http2_connection::engine_options final {
    detail::http2_engine_options value_{};
};

// Intrusively reference-counted so escaped DATA credits can safely return
// flow-control credit or outlive the public http2_connection facade.
namespace detail {

[[nodiscard]] constexpr std::optional<std::uint32_t> try_http2_stream_id(http_stream_id stream_id) noexcept {
    if (!std::in_range<std::int32_t>(stream_id)) {
        return std::nullopt;
    }
    return static_cast<std::uint32_t>(stream_id);
}

class http2_credit_target final : public detail::http_received_data_target {
public:
    explicit http2_credit_target(detail::http2_engine* engine) noexcept :
        detail::http_received_data_target(detail::http_received_data_target::ops_for<http2_credit_target>()),
        engine_(engine) {}

    void return_credit(http_stream_id stream_id, std::size_t bytes) noexcept {
        if (engine_ == nullptr || bytes == 0) {
            return;
        }
        const auto native_id = try_http2_stream_id(stream_id);
        if (!native_id) {
            return;
        }
        while (bytes != 0) {
            const auto chunk = static_cast<std::uint32_t>(bytes < UINT32_MAX ? bytes : UINT32_MAX);
            engine_->return_received_data(*native_id, chunk);
            bytes -= chunk;
        }
    }

    void detach() noexcept {
        engine_ = nullptr;
    }

private:
    detail::http2_engine* engine_;
};

class http2_connection_owner_endpoint final {
public:
    struct credit_target_reference final {
        explicit credit_target_reference(http2_credit_target& target) noexcept :
            target_(target) {}
        credit_target_reference(const credit_target_reference&) = delete;
        credit_target_reference& operator=(const credit_target_reference&) = delete;
        ~credit_target_reference() {
            target_.detach();
            target_.release();
        }

        http2_credit_target& target_;
    };

    http2_connection_owner_endpoint(http_connection_role role, const http2_engine_options& options) :
        connection_(role, options),
        credit_target_(*detail::http_received_data_target::create<http2_credit_target>(&connection_)) {}

    void detach_credit_target() noexcept {
        credit_target_.target_.detach();
    }

    template <typename event_record_type>
    [[nodiscard]] ::ruvia::http2_event materialize_public_http2_event(event_record_type& value) {
        using value_type = std::decay_t<event_record_type>;
        if constexpr (std::is_same_v<value_type, http_stream_request_head_event>) {
            // DATA in the same feed can satisfy an upload before the owner
            // sees HEADERS. An initially bodyless request needs no stream lookup.
            if (value.content() == http_request_content_indication::will_follow) {
                const auto* stream = connection_.stream(static_cast<std::uint32_t>(value.stream_id()));
                if (stream == nullptr || !stream->request_content_pending()) {
                    http_stream_request_head_access::mark_content_complete(value);
                }
            }
            return ::ruvia::http2_event(std::move(value));
        } else if constexpr (std::is_same_v<value_type, detail::http2_data_record>) {
            return ::ruvia::http2_event(detail::http_stream_event_access::make<http_stream_data_event>(value.stream_id_, value.kind_, as_bytes(value.bytes_), false, detail::http_received_data_credit_access::make(&credit_target_.target_, value.stream_id_, value.bytes_.size())));
        } else {
            return ::ruvia::http2_event(std::move(value));
        }
    }

    detail::http2_engine connection_;
    credit_target_reference credit_target_;
};

http_multiplex_progress_view http_multiplex_progress_access::peek(const http2_connection& connection) noexcept {
    const auto& tracker = connection.impl_->connection_.progress();
    return {.dirty_streams_ = tracker.dirty_streams(), .wake_all_ = tracker.wake_all()};
}

void http_multiplex_progress_access::clear(http2_connection& connection) noexcept {
    connection.impl_->connection_.clear_progress();
}

}  // namespace detail

http2_connection::http2_connection(http_connection_role role, const engine_options& wrapped_options) {
    const auto& options = wrapped_options.value_;
    // Even a peer's first WINDOW_UPDATE would end a connection without budget.
    if (options.max_non_progress_frames_ == 0) {
        throw std::invalid_argument("HTTP/2 non-progress frame budget must be positive");
    }
    if (options.max_native_memory_bytes_ == 0) {
        throw std::invalid_argument("HTTP/2 native memory budget must be positive");
    }
    if (options.max_concurrent_streams_ == 0 || options.max_concurrent_streams_ > 65536 || options.initial_window_size_ > 0x7fffffffU || options.max_frame_size_ < http2_default_max_frame_size || options.max_frame_size_ > http2_max_frame_size || options.max_header_list_size_ == 0 || !detail::is_valid_http_request_target_policy(options.request_target_policy_)) {
        throw std::invalid_argument("invalid HTTP/2 local SETTINGS options");
    }
    impl_ = std::make_unique<detail::http2_connection_owner_endpoint>(role, options);
    impl_->connection_.begin_connection();
}

http2_connection http2_connection::server(http2_server_options options) {
    return http2_connection(http_connection_role::server,
        engine_options{.value_ = {
                           .receive_frame_metadata_ = options.receive_frame_metadata_,
                           .frame_observer_ = options.frame_observer_,
                           .header_observer_ = options.header_observer_,
                           .observer_context_ = options.observer_context_,
                           .max_non_progress_frames_ = options.max_non_progress_frames_,
                           .header_table_size_ = options.header_table_size_,
                           .max_concurrent_streams_ = options.max_concurrent_streams_,
                           .initial_window_size_ = options.initial_window_size_,
                           .max_frame_size_ = options.max_frame_size_,
                           .max_header_list_size_ = options.max_header_list_size_,
                           .enable_connect_protocol_ = options.enable_connect_protocol_,
                           .request_target_policy_ = options.request_target_policy_,
                           .memory_ = options.memory_,
                           .max_native_memory_bytes_ = options.max_native_memory_bytes_,
                       }});
}

http2_connection http2_connection::client(http2_client_options options) {
    return http2_connection(http_connection_role::client,
        engine_options{.value_ = {
                           .enable_push_ = options.enable_push_,
                           .receive_origin_advertisements_ = options.receive_origin_advertisements_,
                           .receive_frame_metadata_ = options.receive_frame_metadata_,
                           .frame_observer_ = options.frame_observer_,
                           .header_observer_ = options.header_observer_,
                           .observer_context_ = options.observer_context_,
                           .max_non_progress_frames_ = options.max_non_progress_frames_,
                           .header_table_size_ = options.header_table_size_,
                           .max_concurrent_streams_ = options.max_concurrent_streams_,
                           .initial_window_size_ = options.initial_window_size_,
                           .max_frame_size_ = options.max_frame_size_,
                           .max_header_list_size_ = options.max_header_list_size_,
                           .enable_connect_protocol_ = false,
                           .request_target_policy_ = options.request_target_policy_,
                           .memory_ = options.memory_,
                           .max_native_memory_bytes_ = options.max_native_memory_bytes_,
                       }});
}

http2_connection::~http2_connection() {
    if (impl_ != nullptr) {
        impl_->detach_credit_target();
    }
}
http2_connection::http2_connection(http2_connection&&) noexcept = default;
http2_connection& http2_connection::operator=(http2_connection&&) noexcept = default;

websocket_handshake_validation_result http2_connection::validate_websocket_handshake(http_stream_id stream_id, const http_request& request, websocket_handshake_validation_options options) const noexcept {
    const auto native_id = detail::try_http2_stream_id(stream_id);
    const auto* stream = native_id ? impl_->connection_.stream(*native_id) : nullptr;
    if (stream == nullptr || !detail::http2_websocket_connect_ready(*stream)) {
        return tl::unexpected(websocket_handshake_error::invalid_request);
    }
    // RFC 8441 section 5: :protocol supersedes the RFC 6455 key exchange, so
    // Sec-WebSocket-Key and Sec-WebSocket-Accept are not processed here.
    return detail::validate_extended_connect_websocket_headers(request, options);
}

tl::expected<websocket_extended_connect_negotiation, http_response_head_error> http2_connection::submit_websocket_handshake(http_stream_id stream_id, const http_request& request, const websocket_handshake_validation_result& validation, websocket_server_handshake_options options, std::optional<std::time_t> generated_date) {
    const auto native_id = detail::try_http2_stream_id(stream_id);
    if (!native_id) {
        return tl::unexpected(http_response_head_error::closed);
    }
    return impl_->connection_.submit_websocket_handshake(*native_id, request, validation, options, generated_date);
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
    }, *event);
    connection.consume_event();
    return std::optional<http2_event>(std::move(result_value));
}

http2_output_batch_result http2_connection::drain_output_batch(std::size_t max_bytes, std::string& output, http2_data_output_observer observer, void* observer_context) {
    return impl_->connection_.drain_output_batch(max_bytes, output, observer, observer_context);
}

bool http2_connection::wants_write() const noexcept {
    return impl_->connection_.wants_write();
}

tl::expected<http_stream_id, http_submit_status> http2_connection::submit_request_head(const http_request_head_view& request) {
    const auto result = impl_->connection_.submit_request_head(request);
    if (result) {
        return static_cast<http_stream_id>(*result);
    }
    return tl::unexpected(result.error());
}

tl::expected<http_stream_id, http_submit_status> http2_connection::submit_websocket_request_head(const websocket_client_negotiation& negotiation, std::string_view scheme, std::string_view authority, std::string_view target, borrowed_http_headers headers, http_request_field_source source) {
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

http_data_submit_result http2_connection::submit_data(http_stream_id stream_id, std::string_view bytes_value, http_stream_end end_stream, std::size_t max_payload_bytes) {
    const auto native_id = detail::try_http2_stream_id(stream_id);
    if (!native_id) {
        return {0, http_data_submit_status::closed};
    }
    return impl_->connection_.submit_data(*native_id, bytes_value, end_stream, max_payload_bytes);
}

http_request_content_release_status http2_connection::release_request_content(http_stream_id stream_id) noexcept {
    const auto native_id = detail::try_http2_stream_id(stream_id);
    if (!native_id) {
        return http_request_content_release_status::closed;
    }
    return impl_->connection_.release_request_content(*native_id);
}

http_submit_status http2_connection::submit_connect_response_head(http_stream_id stream_id, const http_response& response, std::optional<std::time_t> generated_date) {
    const auto native_id = detail::try_http2_stream_id(stream_id);
    if (!native_id) {
        return http_submit_status::closed;
    }
    return impl_->connection_.submit_connect_response_head(*native_id, response, generated_date);
}

http_submit_status http2_connection::submit_interim_response_head(http_stream_id stream_id, const http_interim_response_head& response) {
    const auto native_id = detail::try_http2_stream_id(stream_id);
    if (!native_id) {
        return http_submit_status::closed;
    }
    return impl_->connection_.submit_interim_response_head(*native_id, response);
}

tl::expected<http_buffered_response_write_plan, http_response_head_error> http2_connection::submit_response_head(http_stream_id stream_id, const http_response& response, http_buffered_response_write_plan write_plan, std::optional<std::time_t> generated_date) {
    const auto native_id = detail::try_http2_stream_id(stream_id);
    if (!native_id) {
        return tl::unexpected(http_response_head_error::closed);
    }
    return impl_->connection_.submit_response_head(*native_id, response, std::move(write_plan), generated_date);
}

tl::expected<http_response_stream_commit_plan, http_response_head_error> http2_connection::submit_streaming_response_head(http_stream_id stream_id, http_response response, http_response_trailer_intent trailer_intent, std::optional<std::time_t> generated_date) {
    const auto native_id = detail::try_http2_stream_id(stream_id);
    if (!native_id) {
        return tl::unexpected(http_response_head_error::closed);
    }
    return impl_->connection_.submit_streaming_response_head(*native_id, std::move(response), trailer_intent, generated_date);
}

http_finish_status http2_connection::finish_request(http_stream_id stream_id, argument_list<http_header_view> trailers) {
    const auto native_id = detail::try_http2_stream_id(stream_id);
    if (!native_id) {
        return http_finish_status::closed;
    }
    return impl_->connection_.finish_request(*native_id, trailers.span());
}

http_finish_status http2_connection::finish_response(http_stream_id stream_id, const http_response_trailer_section& trailers) {
    const auto native_id = detail::try_http2_stream_id(stream_id);
    if (!native_id) {
        return http_finish_status::closed;
    }
    return impl_->connection_.finish_response(*native_id, trailers);
}

http_finish_status http2_connection::finish_stream(http_stream_id stream_id) {
    const auto native_id = detail::try_http2_stream_id(stream_id);
    if (!native_id) {
        return http_finish_status::closed;
    }
    return impl_->connection_.finish_stream(*native_id);
}

tl::expected<http_stream_request_head_event, http2_push_submit_error> http2_connection::submit_push_request(http_stream_id associated_stream_id, const http_request_head_view& request) {
    const auto native_id = detail::try_http2_stream_id(associated_stream_id);
    if (!native_id) {
        return tl::unexpected(http2_push_submit_error::invalid_state);
    }
    return impl_->connection_.submit_push_promise(*native_id, request);
}

http_submit_status http2_connection::submit_origin_advertisement(argument_list<std::string_view> origins) {
    return impl_->connection_.submit_origin_advertisement(origins.span());
}

http_submit_status http2_connection::submit_alternative_service_advertisement(http_stream_id stream_id, std::string_view origin, std::string_view field_value) {
    const auto native_id = detail::try_http2_stream_id(stream_id);
    if (!native_id) {
        return http_submit_status::invalid_state;
    }
    return impl_->connection_.submit_alternative_service_advertisement(*native_id, origin, field_value);
}

http_submit_status http2_connection::submit_priority_update(http_stream_id stream_id, http_priority_fields fields_value) {
    const auto native_id = detail::try_http2_stream_id(stream_id);
    if (!native_id) {
        return http_submit_status::invalid_state;
    }
    return impl_->connection_.submit_priority_update(*native_id, fields_value);
}

http_submit_status http2_connection::submit_reset(http_stream_id stream_id, http2_error_code error) {
    const auto native_id = detail::try_http2_stream_id(stream_id);
    if (!native_id) {
        return http_submit_status::closed;
    }
    return impl_->connection_.submit_reset(*native_id, error);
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

std::size_t http2_connection::pending_data_output_bytes(http_stream_id stream_id) const noexcept {
    const auto native_id = detail::try_http2_stream_id(stream_id);
    return native_id ? impl_->connection_.pending_data_output_bytes(*native_id) : 0;
}

std::optional<http2_send_window_state> http2_connection::send_window_state(http_stream_id stream_id) const noexcept {
    const auto native_id = detail::try_http2_stream_id(stream_id);
    return native_id ? impl_->connection_.send_window_state(*native_id) : std::nullopt;
}

bool http2_connection::stream_aborted(http_stream_id stream_id) const noexcept {
    const auto native_id = detail::try_http2_stream_id(stream_id);
    return !native_id || impl_->connection_.stream_aborted(*native_id);
}

http2_stream_receive_status http2_connection::stream_receive_status(http_stream_id stream_id) const noexcept {
    const auto native_id = detail::try_http2_stream_id(stream_id);
    return native_id ? impl_->connection_.stream_receive_status(*native_id) : http2_stream_receive_status::closed;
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

bool http2_connection::local_draining() const noexcept {
    return impl_->connection_.local_draining();
}

bool http2_connection::peer_draining() const noexcept {
    return impl_->connection_.peer_draining();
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

std::size_t http2_connection::live_native_memory_bytes() const noexcept {
    return impl_->connection_.live_native_memory_bytes();
}

}  // namespace ruvia
