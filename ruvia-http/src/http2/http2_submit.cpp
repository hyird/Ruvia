#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <nghttp2/nghttp2.h>

#include "fields/http_advertisement_payload.h"
#include "http2/http2_engine.h"
#include "http2/http2_stream_state.h"
#include "multiplexed/http_binary_fields.h"
#include "multiplexed/http_binary_message.h"
#include "multiplexed/http_binary_submission.h"
#include "ruvia/byte_view.h"
#include "ruvia/http2_connection.h"
#include "ruvia/http2_frame.h"
#include "ruvia/http2_push.h"
#include "ruvia/http_connection_advertisement.h"
#include "ruvia/http_header.h"
#include "ruvia/http_message.h"
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/http_priority.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_response_head_error.h"
#include "ruvia/websocket_client_handshake.h"

namespace ruvia::detail {
namespace {

[[nodiscard]] std::uint32_t extension_payload_limit(std::uint32_t peer_max_frame_size) noexcept {
    return (std::min)(peer_max_frame_size, http2_default_max_frame_size);
}

}  // namespace

std::uint64_t http2_engine::outbound_field_limit() const noexcept {
    // Our advertised SETTINGS limit applies only to incoming sections.
    return peer_settings_ ? (std::min<std::uint64_t>)(max_http_header_bytes, peer_settings_->max_header_list_size_) : max_http_header_bytes;
}

tl::expected<http2_stream_state*, http_response_head_error> http2_engine::response_submission_stream(http_stream_id stream_id) noexcept {
    auto* stream = find_outbound_stream(stream_id);
    if (stream == nullptr) {
        return tl::unexpected(http_response_head_error::closed);
    }
    if (stream->push_reservation() == http2_push_reservation::local && active_local_request_streams_ >= peer_setting(NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS)) {
        return tl::unexpected(http_response_head_error::peer_stream_limit_reached);
    }
    return stream;
}

tl::expected<void, http_response_head_error> http2_engine::submit_response_fields(http2_stream_state& stream, std::span<const nghttp2_nv> fields, http_stream_end end_stream) {
    check_nghttp2(nghttp2_submit_headers(session_.get(), static_cast<std::uint8_t>(http_stream_ends(end_stream) ? NGHTTP2_FLAG_END_STREAM : NGHTTP2_FLAG_NONE), static_cast<std::int32_t>(stream.id()), nullptr, fields.data(), fields.size(), nullptr));
    stream.mark_request_processed();
    if (stream.push_reservation() == http2_push_reservation::local && stream.hold_peer_concurrency_slot()) {
        ++active_local_request_streams_;
    }
    stream.activate_push();
    return {};
}

tl::expected<void, http_response_head_error> http2_engine::submit_interim_fields(http2_stream_state& stream, std::span<const nghttp2_nv> fields) {
    auto submitted = submit_response_fields(stream, fields, http_stream_end::keep_open);
    flush_session();
    return submitted;
}

void http2_engine::schedule_response(http2_stream_state& stream, const std::optional<http_priority_fields>& overrides) {
    if (overrides) {
        const auto id = static_cast<std::int32_t>(stream.id());
        nghttp2_extpri priority{NGHTTP2_EXTPRI_DEFAULT_URGENCY, 0};
        if (nghttp2_session_get_extpri_stream_priority(session_.get(), &priority, id) == 0) {
            apply_http_binary_response_priority(priority, *overrides);
            check_nghttp2(nghttp2_session_change_extpri_stream_priority(session_.get(), id, &priority, 0));
        }
    }
    if (stream.message_.send_ended()) {
        retire_stream_if_complete(stream);
    }
    flush_session();
}

void http2_engine::send_data(http2_stream_state& stream, std::string_view bytes, http_stream_end end_stream) {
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
    check_nghttp2(nghttp2_submit_data2(session_.get(), static_cast<std::uint8_t>(http_stream_ends(end_stream) ? NGHTTP2_FLAG_END_STREAM : NGHTTP2_FLAG_NONE), static_cast<std::int32_t>(stream.id()), &provider));
    stream.message_.commit_data(bytes.size(), end_stream);
    if (http_stream_ends(end_stream)) {
        retire_stream_if_complete(stream);
    }
    flush_session();
    if (!outbound_data_.finished_) {
        fail_connection(http2_error_code::internal_error);
        flush_output();
        throw std::logic_error("nghttp2 did not send DATA within its send window");
    }
}

http_finish_status http2_engine::end_body_stream(http2_stream_state& stream, std::span<const nghttp2_nv> trailers) {
    const auto id = stream.id();
    if (trailers.empty()) {
        if (native_send_window(id).available_ == 0) {
            return http_finish_status::backpressured;
        }
        send_data(stream, {}, http_stream_end::end_stream);
    } else {
        check_nghttp2(nghttp2_submit_trailer(session_.get(), static_cast<std::int32_t>(id), trailers.data(), trailers.size()));
        stream.message_.commit_data(0, http_stream_end::end_stream);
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
    binary_request_plan plan(request, http_protocol_version::http2, offer);
    if (const auto status = plan.prepare(outbound_field_limit(), local_settings_.request_target_policy_, extended_connect); status != http_submit_status::accepted) {
        return tl::unexpected(status);
    }
    if (active_local_request_streams_ >= local_settings_.max_concurrent_streams_) {
        return tl::unexpected(http_submit_status::local_stream_capacity_reached);
    }
    const auto next_id = nghttp2_session_get_next_stream_id(session_.get());
    auto stream_id = next_id;
    if (!idle_priorities_.empty()) {
        // With no free priority slot, open a prioritized stream rather than
        // exceeding the combined limit. Skipping lower idle IDs closes them
        // (RFC 9113 §5.1.1), including after a reduction of the peer's limit.
        const auto slots = peer_setting(NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS) - active_local_request_streams_;
        if (slots <= idle_priorities_.size()) {
            stream_id = idle_priorities_[slots - 1].stream_id_;
        }
    }
    auto* stream = streams_.create(stream_id);
    if (stream == nullptr) {
        return tl::unexpected(http_submit_status::local_stream_capacity_reached);
    }
    std::int32_t submitted = 0;
    try {
        outbound_fields section;
        section.prepare_request(plan);
        const auto fields = section.nv();
        const auto flags = plan.ends_with_head_ ? NGHTTP2_FLAG_END_STREAM : NGHTTP2_FLAG_NONE;
        if (stream_id != next_id) {
            check_nghttp2(nghttp2_session_set_next_stream_id(session_.get(), static_cast<std::int32_t>(stream_id)));
        }
        submitted = nghttp2_submit_headers(session_.get(), static_cast<std::uint8_t>(flags), -1, nullptr, fields.data(), fields.size(), nullptr);
        check_nghttp2(submitted);
    } catch (...) {
        (void)streams_.remove(stream_id);
        throw;
    }
    if (static_cast<std::uint32_t>(submitted) != stream_id) {
        std::terminate();
    }
    discard_idle_priorities_before(stream_id + 1U);
    stream->message_.send_request_head(plan);
    if (stream->hold_peer_concurrency_slot()) {
        ++active_local_request_streams_;
    }
    flush_session();
    return stream_id;
}

}  // namespace ruvia::detail

namespace ruvia {

template class detail::http_stream_submission<http2_connection>;

tl::expected<http_stream_id, http_submit_status> http2_connection::submit_request_head(const http_request_head_view& request) {
    return impl_->submit_request_head(request);
}

tl::expected<http_stream_id, http_submit_status> http2_connection::submit_websocket_request_head(const websocket_client_negotiation& negotiation, std::string_view scheme, std::string_view authority, std::string_view target, borrowed_http_headers headers, http_request_field_source source) {
    return impl_->submit_request_head(detail::make_websocket_connect_head_view(scheme, authority, target, headers, source), negotiation.request_fields());
}

http_data_submit_result http2_connection::submit_data(http_stream_id stream_id, std::string_view chunk, http_stream_end end_stream, std::size_t max_payload_bytes) {
    auto& engine = *impl_;
    auto* stream = engine.find_outbound_stream(stream_id);
    if (stream == nullptr) {
        return {0, http_data_submit_status::closed};
    }
    const auto status = stream->message_.check_data(chunk.size(), end_stream);
    if (status != http_data_submit_status::complete) {
        return {0, status};
    }
    if (chunk.empty()) {
        if (!http_stream_ends(end_stream)) {
            return {0, http_data_submit_status::complete};
        }
    } else if (max_payload_bytes == 0) {
        return {0, http_data_submit_status::backpressured};
    }
    const std::size_t available = engine.native_send_window(stream->id()).available_;
    if (available == 0) {
        return {0, http_data_submit_status::backpressured};
    }
    const auto consumed = (std::min)({chunk.size(), max_payload_bytes, available});
    const bool complete = consumed == chunk.size();
    engine.send_data(*stream, chunk.substr(0, consumed), complete ? end_stream : http_stream_end::keep_open);
    return {consumed, complete ? http_data_submit_status::complete : http_data_submit_status::backpressured};
}

tl::expected<http_stream_request_head_event, http_submit_status> http2_connection::submit_push_request(http_stream_id associated_stream_id, const http_request_head_view& request) {
    auto& engine = *impl_;
    const auto native_id = detail::try_http2_stream_id(associated_stream_id);
    auto* parent_value = native_id ? engine.streams_.find(*native_id) : nullptr;
    const auto promised_id = static_cast<std::uint32_t>(nghttp2_session_get_next_stream_id(engine.session_.get()));
    // RFC 9113 §§8.4.1, 8.5: only a successful CONNECT switches the parent to a tunnel.
    if (!native_id || engine.role_ != http_connection_role::server || !engine.peer_settings_.has_value() || engine.connection_error_ || engine.drain_.draining() || !parent_value || parent_value->is_aborted() || (*native_id & 1U) == 0 || !parent_value->message_.received_head() || parent_value->message_.tunnel_established() || parent_value->message_.send_ended() || promised_id > detail::http2_max_stream_id) {
        return tl::unexpected(http_submit_status::invalid_state);
    }
    if (engine.peer_setting(NGHTTP2_SETTINGS_ENABLE_PUSH) == 0) {
        return tl::unexpected(http_submit_status::peer_capability_unavailable);
    }
    detail::binary_request_plan plan(request, http_protocol_version::http2);
    if (!plan.prepare_push(engine.outbound_field_limit(), engine.local_settings_.request_target_policy_)) {
        return tl::unexpected(http_submit_status::invalid_message);
    }
    auto* stream = engine.streams_.create(promised_id);
    if (stream == nullptr) {
        return tl::unexpected(http_submit_status::peer_stream_limit_reached);
    }
    std::optional<http_stream_request_head_event> head_event;
    try {
        stream->reserve_push(detail::http2_push_reservation::local, plan.method_);
        head_event.emplace(detail::http_stream_request_head_access::build_outbound_push(promised_id, plan));
        detail::http2_engine::outbound_fields section;
        section.prepare_request(plan);
        const auto fields = section.nv();
        const auto submitted = nghttp2_submit_push_promise(engine.session_.get(), NGHTTP2_FLAG_NONE, static_cast<std::int32_t>(*native_id), fields.data(), fields.size(), nullptr);
        engine.check_nghttp2(submitted);
        if (static_cast<std::uint32_t>(submitted) != promised_id) {
            std::terminate();
        }
        parent_value->mark_request_processed();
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
    if (engine.connection_error_ || engine.drain_.peer_draining()) {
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
    if (engine.connection_error_ || engine.peer_goaway_failed_ || (*native_id == 0 && engine.drain_.peer_draining())) {
        return http_submit_status::closed;
    }
    // RFC 9113 §5.1: an upload can outlive the response, but the server
    // cannot send stream-scoped ALTSVC after its END_STREAM.
    const auto* stream = *native_id != 0 ? engine.find_outbound_stream(*native_id) : nullptr;
    if (!engine.peer_settings_.has_value() || (*native_id != 0 && (stream == nullptr || stream->message_.send_ended() || stream->push_reservation() == detail::http2_push_reservation::local || !stream->message_.received_head() || stream->message_.is_connect()))) {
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
    if (engine.connection_error_) {
        return engine.close_stream(stream, http_stream_close_source::local, http2_error_code::no_error, detail::http2_engine::close_notification_type::owner_already_knows) ? http_submit_status::accepted : http_submit_status::closed;
    }
    if ((engine.role_ == http_connection_role::server && !stream->message_.received_head()) || (stream->closed() && error != http2_error_code::protocol_error)) {
        return http_submit_status::invalid_state;
    }
    // RFC 9113 §8.7: an interim or final response or an associated push
    // already demonstrates processing. A refusal would invite a replay.
    if (error == http2_error_code::refused_stream && stream->request_processed()) {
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
        if (auto* current = engine.streams_.find(*native_id); current != nullptr && current->take_owner_reset_pending() && current->closed() && current->window_debt() == 0) {
            engine.streams_.remove(*native_id);
        }
        engine.fail_connection(http2_error_code::internal_error);
        throw;
    }
    if (auto* current = engine.streams_.find(*native_id); current != nullptr && current->take_owner_reset_pending() && current->closed() && current->window_debt() == 0) {
        engine.streams_.remove(*native_id);
    }
    return http_submit_status::accepted;
}

}  // namespace ruvia
