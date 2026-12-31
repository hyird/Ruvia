#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include <nghttp2/nghttp2.h>

#include "fields/http_advertisement_payload.h"
#include "fields/http_field_kind.h"
#include "fields/http_field_validation.h"
#include "http2/http2_engine.h"
#include "http2/http2_stream_state.h"
#include "message/http_message_framing_fields.h"
#include "message/http_response_framing.h"
#include "multiplexed/http_binary_fields.h"
#include "multiplexed/http_binary_message.h"
#include "ruvia/http2_connection.h"
#include "ruvia/http2_frame.h"
#include "ruvia/http2_push.h"
#include "ruvia/http_header.h"
#include "ruvia/http_message.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_body.h"
#include "ruvia/http_response_stream.h"
#include "ruvia/http_status.h"
#include "ruvia/websocket_client_handshake.h"
#include "ruvia/websocket_handshake_common.h"
#include "websocket/websocket_negotiation.h"

namespace ruvia::detail {
namespace {

using http2_field_list = http_binary_field_section<nghttp2_nv, NGHTTP2_NV_FLAG_NO_INDEX, NGHTTP2_NV_FLAG_NO_COPY_NAME>;

[[nodiscard]] std::uint32_t extension_payload_limit(std::uint32_t peer_max_frame_size) noexcept {
    return (std::min)(peer_max_frame_size, http2_default_max_frame_size);
}

}  // namespace

void http2_engine::apply_response_priority(http2_stream_state& stream, const http_response_headers& headers) {
    const auto overrides = parse_http_binary_response_priority(headers);
    if (!overrides) {
        return;
    }
    nghttp2_extpri priority{NGHTTP2_EXTPRI_DEFAULT_URGENCY, 0};
    if (nghttp2_session_get_extpri_stream_priority(session_.get(), &priority, static_cast<std::int32_t>(stream.id())) != 0) {
        return;
    }
    apply_http_binary_response_priority(priority, *overrides);
    check_nghttp2(nghttp2_session_change_extpri_stream_priority(session_.get(), static_cast<std::int32_t>(stream.id()), &priority, 0));
}

void http2_engine::submit_header_frames(http2_stream_state& stream, std::span<const nghttp2_nv> fields, http_stream_end end_stream) {
    check_nghttp2(nghttp2_submit_headers(session_.get(), static_cast<std::uint8_t>(http_stream_ends(end_stream) ? NGHTTP2_FLAG_END_STREAM : NGHTTP2_FLAG_NONE), static_cast<std::int32_t>(stream.id()), nullptr, fields.data(), fields.size(), nullptr));
    if (stream.push_reservation() == http2_push_reservation::local && stream.hold_peer_concurrency_slot()) {
        ++active_local_request_streams_;
    }
    stream.activate_push();
}

void http2_engine::send_data(std::uint32_t stream_id, std::string_view bytes, http_stream_end end_stream) {
    struct borrow_guard final {
        outbound_data_type& data_;
        ~borrow_guard() {
            data_ = {};
        }
    } borrow{outbound_data_};
    outbound_data_ = {.bytes_ = bytes, .borrowed_ = true};
    nghttp2_data_provider2 provider{};
    provider.source.ptr = &outbound_data_;
    provider.read_callback = &http2_engine::read_outbound_data;
    check_nghttp2(nghttp2_submit_data2(session_.get(), static_cast<std::uint8_t>(http_stream_ends(end_stream) ? NGHTTP2_FLAG_END_STREAM : NGHTTP2_FLAG_NONE), static_cast<std::int32_t>(stream_id), &provider));
    flush_session();
    if (!outbound_data_.finished_) {
        fail_connection(http2_error_code::internal_error);
        flush_output();
        throw std::logic_error("nghttp2 did not send DATA within its send window");
    }
}

void http2_engine::commit_connect_response_head(http2_stream_state& stream, std::span<const nghttp2_nv> fields, const http_response_headers* headers) {
    const bool terminal_remote_half = stream.peer_half_closed();
    if (terminal_remote_half) {
        events_.reserve_signals(1);
    }
    if (headers != nullptr) {
        apply_response_priority(stream, *headers);
    }
    submit_header_frames(stream, fields, http_stream_end::keep_open);
    stream.accept_connect();
    if (terminal_remote_half) {
        events_.push(http_stream_event_access::make<http_stream_tunnel_end_event>(stream.id()));
    }
    flush_session();
}

std::optional<http_response_head_error> http2_engine::response_head_admission_error(const http2_stream_state* stream, http_status_code status) const noexcept {
    if (stream == nullptr) {
        return http_response_head_error::closed;
    }
    if (role_ != http_connection_role::server || stream->remote_head_pending() || stream->local_send() != http2_send_phase::head_pending || (status.is_successful() && stream->is_connect())) {
        return http_response_head_error::invalid_state;
    }
    if (stream->push_reservation() == http2_push_reservation::local && active_local_request_streams_ >= peer_setting(NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS)) {
        return http_response_head_error::peer_stream_limit_reached;
    }
    return std::nullopt;
}

bool http2_engine::commit_final_response_head(http2_stream_state& stream, const http_response& response, const http_binary_response_head_plan& plan, std::optional<std::time_t> generated_date) {
    http2_field_list fields;
    if (!fields.prepare_response(response, plan.fields_, max_http_header_bytes, generated_date)) {
        return false;
    }
    apply_response_priority(stream, response.headers());
    submit_header_frames(stream, fields.nv(), plan.end_stream_);
    stream.send_response_head(plan.end_stream_, plan.data_length());
    if (http_stream_ends(plan.end_stream_)) {
        retire_stream_if_complete(stream);
    }
    flush_session();
    return true;
}

template <typename trailers_type>
http_finish_status http2_engine::end_local_stream(http2_stream_state& stream, const trailers_type& trailers) {
    if (!stream.local_content().length_complete()) {
        return http_finish_status::invalid_message;
    }
    const auto stream_id = stream.id();
    if (trailers.empty()) {
        if (native_send_window(stream_id).available_ == 0) {
            return http_finish_status::backpressured;
        }
        stream.commit_local_end_stream();
        retire_stream_if_complete(stream);
        send_data(stream_id, {}, http_stream_end::end_stream);
    } else {
        http2_field_list fields;
        if (!fields.prepare_trailers(trailers, max_http_header_bytes)) {
            return http_finish_status::invalid_message;
        }
        submit_header_frames(stream, fields.nv(), http_stream_end::end_stream);
        stream.commit_local_end_stream();
        retire_stream_if_complete(stream);
        flush_session();
    }
    return http_finish_status::accepted;
}

http_submit_status http2_engine::submit_extension_frame(http2_frame_type type, std::uint32_t stream_id, http2_extension_payload& payload) {
    check_nghttp2(nghttp2_submit_extension(session_.get(), static_cast<std::uint8_t>(type), NGHTTP2_FLAG_NONE, static_cast<std::int32_t>(stream_id), &payload));
    flush_session();
    return http_submit_status::accepted;
}

tl::expected<http_stream_id, http_submit_status> http2_engine::submit_request_head(const http_request_head_view& request, std::span<const http_header> offer) {
    if (const auto error = local_request_admission_error()) {
        return tl::unexpected(*error);
    }
    const auto extended_connect = request.protocol_ && peer_setting(NGHTTP2_SETTINGS_ENABLE_CONNECT_PROTOCOL) != 1 ? http_submit_status::peer_capability_unavailable : http_submit_status::accepted;
    binary_request_plan plan(request, offer);
    if (const auto status = plan.prepare(max_http_header_bytes, request_target_policy_, extended_connect); status != http_submit_status::accepted) {
        return tl::unexpected(status);
    }
    if (active_local_request_streams_ >= local_settings_.max_concurrent_streams_) {
        return tl::unexpected(http_submit_status::local_stream_capacity_reached);
    }
    const auto stream_id = static_cast<std::uint32_t>(nghttp2_session_get_next_stream_id(session_.get()));
    auto* stream = streams_.create(stream_id);
    if (stream == nullptr) {
        return tl::unexpected(http_submit_status::local_stream_capacity_reached);
    }
    std::int32_t submitted = 0;
    try {
        http2_field_list section;
        section.prepare_request(plan);
        const auto fields = section.nv();
        const auto flags = plan.ends_with_head_ ? NGHTTP2_FLAG_END_STREAM : NGHTTP2_FLAG_NONE;
        submitted = nghttp2_submit_headers(session_.get(), static_cast<std::uint8_t>(flags), -1, nullptr, fields.data(), fields.size(), nullptr);
        check_nghttp2(submitted);
    } catch (...) {
        (void)streams_.remove(stream_id);
        throw;
    }
    if (static_cast<std::uint32_t>(submitted) != stream_id) {
        std::terminate();
    }
    stream->send_request_head(plan);
    if (stream->hold_peer_concurrency_slot()) {
        ++active_local_request_streams_;
    }
    flush_session();
    return stream_id;
}

}  // namespace ruvia::detail

namespace ruvia {

websocket_handshake_validation_result http2_connection::validate_websocket_handshake(http_stream_id stream_id, const http_request& request, websocket_handshake_validation_options options) const noexcept {
    const auto native_id = detail::try_http2_stream_id(stream_id);
    const auto* stream = native_id ? impl_->streams_.find(*native_id) : nullptr;
    if (stream == nullptr || !stream->websocket_connect_ready()) {
        return tl::unexpected(websocket_handshake_error::invalid_request);
    }
    return detail::validate_extended_connect_websocket_headers(request, options);
}

tl::expected<websocket_extended_connect_negotiation, http_response_head_error> http2_connection::submit_websocket_handshake(http_stream_id stream_id, const http_request& request, const websocket_handshake_validation_result& validation, websocket_server_handshake_options options, std::optional<std::time_t> generated_date) {
    auto& engine = *impl_;
    const auto native_id = detail::try_http2_stream_id(stream_id);
    auto* stream = native_id ? engine.find_outbound_stream(*native_id) : nullptr;
    if (stream == nullptr) {
        return tl::unexpected(http_response_head_error::closed);
    }
    if (engine.role_ != http_connection_role::server || !stream->websocket_connect_ready() || !validation.has_value()) {
        return tl::unexpected(http_response_head_error::invalid_state);
    }
    const detail::binary_websocket_response_preparation preparation(request, options);
    detail::http2_field_list fields;
    if (!fields.prepare_websocket_response(preparation, max_http_header_bytes, generated_date)) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    std::string owned_subprotocol(preparation.subprotocol());
    engine.commit_connect_response_head(*stream, fields.nv(), nullptr);
    return websocket_extended_connect_negotiation(std::move(owned_subprotocol), preparation.compression());
}

tl::expected<http_stream_id, http_submit_status> http2_connection::submit_request_head(const http_request_head_view& request) {
    return impl_->submit_request_head(request);
}

tl::expected<http_stream_id, http_submit_status> http2_connection::submit_websocket_request_head(const websocket_client_negotiation& negotiation, std::string_view scheme, std::string_view authority, std::string_view target, borrowed_http_headers headers, http_request_field_source source) {
    return impl_->submit_request_head(detail::make_websocket_connect_head_view(scheme, authority, target, headers, source), negotiation.request_fields());
}

http_data_submit_result http2_connection::submit_data(http_stream_id stream_id, std::string_view chunk, http_stream_end end_stream, std::size_t max_payload_bytes) {
    auto& engine = *impl_;
    const auto native_id = detail::try_http2_stream_id(stream_id);
    auto* stream = native_id ? engine.find_outbound_stream(*native_id) : nullptr;
    if (stream == nullptr) {
        return {0, http_data_submit_status::closed};
    }
    if (!stream->local_data_open()) {
        throw std::logic_error("HTTP/2 stream is not open for DATA submission");
    }
    if (stream->local_send() == detail::http2_send_phase::request_content) {
        if (stream->request_continue_gate().pending()) {
            return {0, http_data_submit_status::expectation_pending};
        }
        if (stream->request_continue_gate().canceled()) {
            return {0, http_data_submit_status::closed};
        }
    }
    if (!stream->local_content().accepts(chunk.size(), end_stream)) {
        return {0, http_data_submit_status::invalid_message};
    }
    if (chunk.empty()) {
        if (!http_stream_ends(end_stream)) {
            return {0, http_data_submit_status::complete};
        }
    } else if (max_payload_bytes == 0) {
        return {0, http_data_submit_status::backpressured};
    }
    const std::size_t available = engine.native_send_window(*native_id).available_;
    if (available == 0) {
        return {0, http_data_submit_status::backpressured};
    }
    const auto consumed = (std::min)({chunk.size(), max_payload_bytes, available});
    const bool complete = consumed == chunk.size();
    const auto terminal = complete ? end_stream : http_stream_end::keep_open;
    stream->local_content().commit(consumed);
    if (http_stream_ends(terminal)) {
        stream->commit_local_end_stream();
        engine.retire_stream_if_complete(*stream);
    }
    engine.send_data(*native_id, chunk.substr(0, consumed), terminal);
    return {consumed, complete ? http_data_submit_status::complete : http_data_submit_status::backpressured};
}

http_request_content_release_status http2_connection::release_request_content(http_stream_id stream_id) noexcept {
    const auto native_id = detail::try_http2_stream_id(stream_id);
    auto* stream = native_id ? impl_->find_outbound_stream(*native_id) : nullptr;
    return stream == nullptr ? http_request_content_release_status::closed : stream->request_continue_gate().release();
}

http_submit_status http2_connection::submit_connect_response_head(http_stream_id stream_id, const http_response& response, std::optional<std::time_t> generated_date) {
    auto& engine = *impl_;
    const auto native_id = detail::try_http2_stream_id(stream_id);
    auto* stream = native_id ? engine.find_outbound_stream(*native_id) : nullptr;
    if (stream == nullptr) {
        return http_submit_status::closed;
    }
    if (engine.role_ != http_connection_role::server || !stream->connect_response_pending()) {
        return http_submit_status::invalid_state;
    }
    const auto head_plan_result = detail::plan_http_binary_connect_response_head(response);
    detail::http2_field_list fields;
    if (!head_plan_result || !fields.prepare_response(response, *head_plan_result, max_http_header_bytes, generated_date)) {
        return http_submit_status::invalid_message;
    }
    engine.commit_connect_response_head(*stream, fields.nv(), &response.headers());
    return http_submit_status::accepted;
}

http_submit_status http2_connection::submit_interim_response_head(http_stream_id stream_id, const http_interim_response_head& response) {
    auto& engine = *impl_;
    const auto native_id = detail::try_http2_stream_id(stream_id);
    auto* stream = native_id ? engine.find_outbound_stream(*native_id) : nullptr;
    if (const auto error = engine.response_head_admission_error(stream, response.status())) {
        switch (*error) {
            case http_response_head_error::closed:
                return http_submit_status::closed;
            case http_response_head_error::peer_stream_limit_reached:
                return http_submit_status::peer_stream_limit_reached;
            default:
                return http_submit_status::invalid_state;
        }
    }
    detail::http2_field_list fields;
    if (!fields.prepare_interim_response(response, max_http_header_bytes)) {
        return http_submit_status::invalid_message;
    }
    engine.submit_header_frames(*stream, fields.nv(), http_stream_end::keep_open);
    engine.flush_session();
    return http_submit_status::accepted;
}

tl::expected<http_buffered_response_write_plan, http_response_head_error> http2_connection::submit_response_head(http_stream_id stream_id, const http_response& response, http_buffered_response_write_plan write_plan, std::optional<std::time_t> generated_date) {
    auto& engine = *impl_;
    const auto native_id = detail::try_http2_stream_id(stream_id);
    auto* stream = native_id ? engine.find_outbound_stream(*native_id) : nullptr;
    if (const auto error = engine.response_head_admission_error(stream, response.status())) {
        return tl::unexpected(*error);
    }
    const auto head_plan_result = detail::plan_http_binary_buffered_response_head(stream->request_known_method(), write_plan, response);
    if (!head_plan_result) {
        return tl::unexpected(head_plan_result.error());
    }
    if (!engine.commit_final_response_head(*stream, response, *head_plan_result, generated_date)) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    return write_plan;
}

tl::expected<http_response_stream_commit_plan, http_response_head_error> http2_connection::submit_streaming_response_head(http_stream_id stream_id, http_response response, http_response_trailer_intent trailer_intent, std::optional<std::time_t> generated_date) {
    auto& engine = *impl_;
    const auto native_id = detail::try_http2_stream_id(stream_id);
    auto* stream = native_id ? engine.find_outbound_stream(*native_id) : nullptr;
    if (const auto error = engine.response_head_admission_error(stream, response.status())) {
        return tl::unexpected(*error);
    }
    const auto prepared = detail::prepare_http_binary_streaming_response_head(stream->request_known_method(), std::move(response), trailer_intent);
    if (!prepared) {
        return tl::unexpected(prepared.error());
    }
    if (!engine.commit_final_response_head(*stream, prepared->head_.response(), prepared->plan_, generated_date)) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    return prepared->head_.commit_plan();
}

http_finish_status http2_connection::finish_request(http_stream_id stream_id, argument_list<http_header_view> trailers) {
    auto& engine = *impl_;
    if (engine.role_ != http_connection_role::client) {
        throw std::logic_error("HTTP/2 server stream has no request to finish");
    }
    const auto native_id = detail::try_http2_stream_id(stream_id);
    auto* stream = native_id ? engine.find_outbound_stream(*native_id) : nullptr;
    if (stream == nullptr || stream->request_continue_gate().canceled()) {
        return http_finish_status::closed;
    }
    if (stream->is_connect() || stream->local_send() != detail::http2_send_phase::request_content || !stream->request_continue_gate().open()) {
        throw std::logic_error("HTTP/2 stream is not open for finishing request");
    }
    return engine.end_local_stream(*stream, trailers.span());
}

http_finish_status http2_connection::finish_response(http_stream_id stream_id, const http_response_trailer_section& trailers) {
    auto& engine = *impl_;
    if (engine.role_ != http_connection_role::server) {
        throw std::logic_error("HTTP/2 client stream has no response to finish");
    }
    const auto native_id = detail::try_http2_stream_id(stream_id);
    auto* stream = native_id ? engine.find_outbound_stream(*native_id) : nullptr;
    if (stream == nullptr) {
        return http_finish_status::closed;
    }
    if (stream->local_send() != detail::http2_send_phase::response_content) {
        throw std::logic_error("HTTP/2 stream is not open for finishing response");
    }
    return engine.end_local_stream(*stream, trailers);
}

http_finish_status http2_connection::finish_stream(http_stream_id stream_id) {
    auto& engine = *impl_;
    const auto native_id = detail::try_http2_stream_id(stream_id);
    auto* stream = native_id ? engine.find_outbound_stream(*native_id) : nullptr;
    if (stream == nullptr) {
        return http_finish_status::closed;
    }
    const bool request_content = stream->local_send() == detail::http2_send_phase::request_content;
    if (request_content && stream->request_continue_gate().canceled()) {
        return http_finish_status::closed;
    }
    if (!stream->local_data_open() || (request_content && !stream->request_continue_gate().open())) {
        throw std::logic_error("HTTP/2 stream is not open for finishing");
    }
    return engine.end_local_stream(*stream, std::span<const http_header_view>{});
}

tl::expected<http_stream_request_head_event, http2_push_submit_error> http2_connection::submit_push_request(http_stream_id associated_stream_id, const http_request_head_view& request) {
    auto& engine = *impl_;
    const auto native_id = detail::try_http2_stream_id(associated_stream_id);
    const auto* parent_value = native_id ? engine.streams_.find(*native_id) : nullptr;
    const auto promised_id = static_cast<std::uint32_t>(nghttp2_session_get_next_stream_id(engine.session_.get()));
    if (!native_id || engine.role_ != http_connection_role::server || !engine.peer_settings_.has_value() || engine.local_connection_state_.open() == nullptr || engine.peer_goaway_ || !parent_value || parent_value->is_aborted() || (*native_id & 1U) == 0 || parent_value->remote_head_pending() || parent_value->is_connect() || parent_value->local_send() == detail::http2_send_phase::ended || promised_id > detail::http2_max_stream_id) {
        return tl::unexpected(http2_push_submit_error::invalid_state);
    }
    if (engine.peer_setting(NGHTTP2_SETTINGS_ENABLE_PUSH) == 0) {
        return tl::unexpected(http2_push_submit_error::push_disabled);
    }
    detail::binary_request_plan plan(request);
    if (!plan.prepare_push(engine.request_target_policy_)) {
        return tl::unexpected(http2_push_submit_error::invalid_request);
    }
    auto* stream = engine.streams_.create(promised_id);
    if (stream == nullptr) {
        return tl::unexpected(http2_push_submit_error::stream_limit);
    }
    std::optional<http_stream_request_head_event> head_event;
    try {
        stream->reserve_push(detail::http2_push_reservation::local, plan.method_);
        head_event.emplace(detail::http_stream_request_head_access::build_outbound_push(promised_id, plan));
        detail::http2_field_list section;
        section.prepare_request(plan);
        const auto fields = section.nv();
        const auto submitted = nghttp2_submit_push_promise(engine.session_.get(), NGHTTP2_FLAG_NONE, static_cast<std::int32_t>(*native_id), fields.data(), fields.size(), nullptr);
        engine.check_nghttp2(submitted);
        if (static_cast<std::uint32_t>(submitted) != promised_id) {
            std::terminate();
        }
    } catch (...) {
        engine.streams_.remove(promised_id);
        throw;
    }
    engine.flush_session();
    return std::move(*head_event);
}

http_submit_status http2_connection::submit_origin_advertisement(argument_list<std::string_view> origins_list) {
    auto& engine = *impl_;
    const auto origins = origins_list.span();
    if (engine.role_ != http_connection_role::server) {
        return http_submit_status::invalid_state;
    }
    if (engine.local_connection_state_.fatal_failure() != nullptr || engine.peer_goaway_) {
        return http_submit_status::closed;
    }
    if (!engine.peer_settings_.has_value()) {
        return http_submit_status::invalid_state;
    }
    const auto payload_size = http_origin_payload_size(origins, detail::extension_payload_limit(engine.peer_setting(NGHTTP2_SETTINGS_MAX_FRAME_SIZE)));
    if (!payload_size) {
        return http_submit_status::invalid_message;
    }
    detail::http2_extension_payload payload{
        .size_ = *payload_size,
        .write_ = [](const detail::http2_extension_payload& value, std::span<char> output) noexcept {
        (void)encode_http_origin_payload(as_writable_bytes(output), value.origins_);
    },
        .origins_ = origins,
    };
    return engine.submit_extension_frame(http2_frame_type::origin, 0, payload);
}

http_submit_status http2_connection::submit_alternative_service_advertisement(http_stream_id stream_id, std::string_view origin, std::string_view field_value) {
    auto& engine = *impl_;
    const auto native_id = detail::try_http2_stream_id(stream_id);
    if (!native_id || engine.role_ != http_connection_role::server) {
        return http_submit_status::invalid_state;
    }
    if (engine.local_connection_state_.fatal_failure() != nullptr || (engine.peer_goaway_ && (*native_id == 0 || engine.peer_goaway_->error() != http2_error_code::no_error))) {
        return http_submit_status::closed;
    }
    const auto* stream = *native_id != 0 ? engine.streams_.find(*native_id) : nullptr;
    if (!engine.peer_settings_.has_value() || (*native_id != 0 && (stream == nullptr || stream->closed() || stream->push_reservation() == detail::http2_push_reservation::local || stream->remote_head_pending() || stream->is_connect()))) {
        return http_submit_status::invalid_state;
    }
    const auto payload_size = http2_alternative_service_payload_size(*native_id, origin, field_value, detail::extension_payload_limit(engine.peer_setting(NGHTTP2_SETTINGS_MAX_FRAME_SIZE)));
    if (!payload_size) {
        return http_submit_status::invalid_message;
    }
    detail::http2_extension_payload payload{
        .size_ = *payload_size,
        .write_ = [](const detail::http2_extension_payload& value, std::span<char> output) noexcept {
        detail::http2_write_alternative_service_payload(as_writable_bytes(output), value.origin_, value.field_value_);
    },
        .origin_ = origin,
        .field_value_ = field_value,
    };
    return engine.submit_extension_frame(http2_frame_type::alternative_service, *native_id, payload);
}

http_submit_status http2_connection::submit_reset(http_stream_id stream_id, http2_error_code error) {
    auto& engine = *impl_;
    const auto native_id = detail::try_http2_stream_id(stream_id);
    if (!native_id) {
        return http_submit_status::closed;
    }
    if (*native_id == 0 || *native_id > detail::http2_max_stream_id) {
        return http_submit_status::invalid_state;
    }
    auto* stream = engine.streams_.find(*native_id);
    if (stream == nullptr) {
        const bool local_id = ((*native_id & 1U) != 0) == (engine.role_ == http_connection_role::client);
        const bool used = local_id ? *native_id < nghttp2_session_get_next_stream_id(engine.session_.get()) : *native_id <= engine.highest_peer_stream_id_;
        return used ? http_submit_status::closed : http_submit_status::invalid_state;
    }
    if (stream->is_aborted()) {
        return http_submit_status::closed;
    }
    if (engine.local_connection_state_.fatal_failure() != nullptr) {
        return engine.close_stream(stream, http_stream_close_source::local, http2_error_code::no_error, detail::http2_engine::close_notification_type::owner_already_knows) ? http_submit_status::accepted : http_submit_status::closed;
    }
    if ((engine.role_ == http_connection_role::server && stream->remote_head_pending()) || (stream->closed() && error != http2_error_code::protocol_error)) {
        return http_submit_status::invalid_state;
    }
    try {
        if (!stream->closed()) {
            engine.submit_owner_reset(stream, *native_id, error);
        }
        engine.cancel_push_promise_on(*native_id);
        (void)engine.close_stream(stream, http_stream_close_source::local, error, detail::http2_engine::close_notification_type::owner_already_knows);
        engine.flush_session();
    } catch (...) {
        engine.owner_reset_promised_stream_id_ = 0;
        if (auto* current = engine.streams_.find(*native_id); current != nullptr && current->take_owner_reset_pending() && current->closed() && current->window_debt() == 0) {
            engine.streams_.remove(*native_id);
        }
        engine.fail_connection(http2_error_code::internal_error);
        throw;
    }
    engine.owner_reset_promised_stream_id_ = 0;
    if (auto* current = engine.streams_.find(*native_id); current != nullptr && current->take_owner_reset_pending() && current->closed() && current->window_debt() == 0) {
        engine.streams_.remove(*native_id);
    }
    return http_submit_status::accepted;
}

}  // namespace ruvia
