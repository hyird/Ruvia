#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <nghttp2/nghttp2.h>

#include "http2_engine.h"
#include "http2_stream_state.h"
#include "http_binary_message.h"
#include "http_field_kind.h"
#include "http_field_validation.h"
#include "http_message_access.h"
#include "http_message_framing_fields.h"
#include "ruvia/http2_connection.h"
#include "ruvia/http2_frame.h"
#include "ruvia/http2_push.h"
#include "ruvia/http_client_response_head.h"
#include "ruvia/http_header.h"
#include "ruvia/http_message.h"
#include "ruvia/http_response_body.h"
#include "ruvia/http_status.h"

namespace ruvia::detail {

// Inbound HEADERS, PUSH_PROMISE and DATA as nghttp2 delivers them: one field
// block per on_begin_headers/on_header/on_frame_recv sequence, DATA payload in
// chunks borrowed from the fed input. nghttp2 has already enforced framing,
// stream states and flow control; this layer applies HTTP message semantics.

// --- HEADERS / PUSH_PROMISE ---------------------------------------------------

int http2_engine::on_begin_headers(const nghttp2_frame& frame) {
    header_block_.reset();
    if (local_connection_state_.fatal_failure() != nullptr) {
        return 0;
    }
    if (header_observer_ != nullptr) {
        observed_header_sequence_ = observed_frame_.observation_sequence_;
        observed_header_stream_ = static_cast<std::uint32_t>(frame.hd.stream_id);
        observed_field_index_ = 0;
        observe_header(http2_header_observation_phase::begin);
    }
    if (frame.hd.type == NGHTTP2_HEADERS && receive_frame_metadata_ && (frame.hd.flags & NGHTTP2_FLAG_PRIORITY) != 0) {
        // RFC 9113 §5.3.2 priority fields are advisory metadata, queued ahead
        // of every event the frame produces.
        publish_event(http2_queued_event(http2_received_priority{.stream_id_ = static_cast<std::uint32_t>(frame.hd.stream_id), .stream_dependency_ = static_cast<std::uint32_t>(frame.headers.pri_spec.stream_id), .weight_ = static_cast<std::uint16_t>(frame.headers.pri_spec.weight), .exclusive_ = frame.headers.pri_spec.exclusive != 0}));
    }
    if (role_ == http_connection_role::server) {
        return begin_request_headers(frame);
    }
    return frame.hd.type == NGHTTP2_PUSH_PROMISE ? begin_push_promise(frame) : begin_response_headers(frame);
}

int http2_engine::begin_request_headers(const nghttp2_frame& frame) {
    const auto stream_id = static_cast<std::uint32_t>(frame.hd.stream_id);
    const bool end_stream = (frame.hd.flags & NGHTTP2_FLAG_END_STREAM) != 0;
    if (frame.headers.cat == NGHTTP2_HCAT_REQUEST) {
        const auto* drain = local_connection_state_.graceful_drain();
        const bool beyond_round_trip = drain != nullptr && drain->awaiting_round_trip() && stream_id > drain->round_trip_stream_limit();
        auto* stream = beyond_round_trip || (drain != nullptr && stream_id > drain->last_stream_id()) ? nullptr : create_stream(stream_id);
        if (stream == nullptr) {
            // RFC 9113 §8.7: refused before any processing; the client may
            // retry. The refusal is queued ahead of a final GOAWAY because
            // sending that GOAWAY closes every stream above its boundary.
            check_nghttp2(nghttp2_submit_rst_stream(session_.get(), NGHTTP2_FLAG_NONE, frame.hd.stream_id, NGHTTP2_REFUSED_STREAM));
            if (beyond_round_trip) {
                // The final boundary is the high-water mark before this stream.
                finish_drain_round_trip();
            }
            return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
        }
        last_peer_stream_id_ = stream_id;
        highest_peer_stream_id_ = (std::max)(highest_peer_stream_id_, stream_id);
        if (end_stream) {
            (void)stream->record_remote_head_end_stream();
        }
        auto& block = header_block_.emplace(stream, local_settings_.max_header_list_size_);
        block.decoder_.emplace<binary_request_head_decoder>(stream_id, http_protocol_version::http2);
        return 0;
    }

    auto* stream = streams_.find(stream_id);
    if (stream == nullptr || stream->is_aborted()) {
        // A locally reset stream: nghttp2 still decodes the block for HPACK.
        return 0;
    }
    // CONNECT has no trailers, and a second initial head or a trailer section
    // without END_STREAM is malformed (RFC 9113 §8.1, §8.5).
    if (stream->tunnel().open() != nullptr || stream->tunnel().pending() != nullptr || stream->remote_receive().content_open() == nullptr || !end_stream) {
        reset_stream_for_peer_error(stream_id, http2_error_code::protocol_error);
        return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
    }
    header_block_.emplace(stream, local_settings_.max_header_list_size_).decoder_.emplace<binary_trailer_decoder>();
    return 0;
}

int http2_engine::begin_response_headers(const nghttp2_frame& frame) {
    const auto stream_id = static_cast<std::uint32_t>(frame.hd.stream_id);
    const bool end_stream = (frame.hd.flags & NGHTTP2_FLAG_END_STREAM) != 0;
    auto* stream = streams_.find(stream_id);
    if (stream == nullptr || stream->is_aborted()) {
        return 0;
    }
    if (!http2_remote_final_head_decoded(*stream)) {
        // nghttp2 already enforced SETTINGS_MAX_CONCURRENT_STREAMS for a pushed
        // response opening its stream (RFC 9113 §5.1.2).
        if (end_stream) {
            (void)stream->record_remote_head_end_stream();
        }
        auto& block = header_block_.emplace(stream, local_settings_.max_header_list_size_);
        block.decoder_.emplace<binary_response_head_decoder>(http_protocol_version::http2, stream->request_known_method());
        return 0;
    }
    if (stream->tunnel().open() != nullptr || stream->remote_receive().content_open() == nullptr || !end_stream) {
        reset_stream_for_peer_error(stream_id, http2_error_code::protocol_error);
        return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
    }
    header_block_.emplace(stream, local_settings_.max_header_list_size_).decoder_.emplace<binary_trailer_decoder>();
    return 0;
}

int http2_engine::begin_push_promise(const nghttp2_frame& frame) {
    // RFC 9113 §8.4: push is only accepted when this client enabled it.
    if (!enable_push_) {
        fail_connection(http2_error_code::protocol_error);
        return 0;
    }
    const auto associated_id = static_cast<std::uint32_t>(frame.hd.stream_id);
    const auto promised_id = static_cast<std::uint32_t>(frame.push_promise.promised_stream_id);
    last_peer_stream_id_ = promised_id;
    highest_peer_stream_id_ = (std::max)(highest_peer_stream_id_, promised_id);
    const auto* parent = streams_.find(associated_id);
    auto& block = header_block_.emplace(nullptr, local_settings_.max_header_list_size_);
    block.associated_stream_id_ = associated_id;
    block.promised_stream_id_ = promised_id;
    block.decoder_.emplace<binary_request_head_decoder>(promised_id, http_protocol_version::http2);
    block.reject_connected_tunnel_ = parent != nullptr && parent->tunnel().open() != nullptr;
    return 0;
}

int http2_engine::on_header(const nghttp2_frame& frame, std::string_view name, std::string_view value) {
    if (!header_block_.has_value() || local_connection_state_.fatal_failure() != nullptr) {
        return 0;
    }
    observe_header(http2_header_observation_phase::field, name, value);
    auto& block = *header_block_;
    if (block.decoded_size_.add(name, value) && accept_binary_header(block.decoder_, role_, name, value, request_target_policy_)) {
        return 0;
    }
    // Malformed: reset now; nghttp2 decodes the rest of the block for HPACK
    // without further callbacks.
    const auto promised_id = block.promised_stream_id_;
    const bool request_head = std::holds_alternative<binary_request_head_decoder>(block.decoder_);
    header_block_.reset();
    if (promised_id != 0) {
        reset_stream_for_peer_error(promised_id, http2_error_code::protocol_error);
    } else {
        reject_header_block(static_cast<std::uint32_t>(frame.hd.stream_id), request_head);
    }
    return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
}

void http2_engine::reject_header_block(std::uint32_t stream_id, bool malformed_request_head) {
    reset_stream_for_peer_error(stream_id, http2_error_code::protocol_error);
    if (!malformed_request_head) {
        return;
    }
    // A peer can otherwise keep one connection alive while forcing the server to
    // decode and reset malformed request heads across almost the whole stream-id
    // space. Valid exchanges do not refill this budget.
    if (++malformed_request_streams_ >= max_malformed_request_streams) {
        fail_connection(http2_error_code::enhance_your_calm);
    }
}

void http2_engine::finish_header_block() {
    observe_header(http2_header_observation_phase::end);
    if (!header_block_.has_value()) {
        return;
    }
    // Detach before any stream transition can close or reset the owner.
    auto block = std::move(*header_block_);
    header_block_.reset();
    if (block.stream_ == nullptr) {
        finish_push_promise(block);
        return;
    }
    auto& stream = *block.stream_;
    if (auto* request = std::get_if<binary_request_head_decoder>(&block.decoder_)) {
        if (!finish_request_head(stream, *request)) {
            reject_header_block(stream.id(), true);
            return;
        }
        ++received_stream_progress_;
        refund_non_progress_frames(0);
        emit_request_headers(stream, std::move(*request).take_event());
        return;
    }
    if (auto* response = std::get_if<binary_response_head_decoder>(&block.decoder_)) {
        if (!finish_response_head(stream, *response)) {
            reject_header_block(stream.id(), false);
            return;
        }
        ++received_stream_progress_;
        if (!response->is_informational()) {
            refund_non_progress_frames(0);
        }
        return;
    }
    if (!finish_trailers(stream, std::get<binary_trailer_decoder>(block.decoder_))) {
        reject_header_block(stream.id(), false);
        return;
    }
    ++received_stream_progress_;
    refund_non_progress_frames(0);
}

bool http2_engine::finish_request_head(http2_stream_state& stream, binary_request_head_decoder& decoder) {
    if (!decoder.finalize({.stream_ended_ = stream.remote_receive().head_end_stream_pending() != nullptr, .enable_connect_protocol_ = local_settings_.enable_connect_protocol_ != 0 && peer_settings_.has_value()})) {
        return false;
    }
    const auto& head = decoder.head();
    stream.set_request_known_method(decoder.known_method());
    stream.set_websocket_requested(head.connect_protocol() == "websocket");
    if (head.connect()) {
        const bool connected = head.protocol().empty() ? stream.begin_standard_connect() : stream.begin_extended_connect();
        if (!connected || !stream.finalize_remote_connect_head()) {
            return false;
        }
    } else {
        if (const auto length = head.declared_content_length(); length && !stream.declare_remote_content_length(*length)) {
            return false;
        }
        if (!stream.finalize_remote_content_head()) {
            return false;
        }
    }
    return !http2_remote_peer_half_closed(stream) || stream.remote_content().terminal_length_valid();
}

bool http2_engine::finish_response_head(http2_stream_state& stream, binary_response_head_decoder& decoder) {
    const bool head_ended = stream.remote_receive().head_end_stream_pending() != nullptr;
    if (decoder.is_informational()) {
        // A 1xx cannot carry END_STREAM. The remote state stays head-pending so
        // the next HEADERS decodes as another head.
        auto head = decoder.finalize_informational(head_ended);
        if (!head) {
            return false;
        }
        stream.mark_informational_response();
        stream.activate_push();
        const auto signal = stream.request_continue_gate().on_informational(decoder.status()->status());
        if (signal.has_value()) {
            progress_.mark_stream(stream.id());
        }
        publish_event(http2_queued_event(http_stream_event_access::make<http_stream_informational_head_event>(stream.id(), std::move(*head), signal)));
        return true;
    }
    // A 205 sender MUST NOT generate content (RFC 9110 §15.3.6), but DATA
    // framing stays unambiguous: Content-Length still binds the DATA sum and any
    // content is consumed and discarded by the DATA path.
    auto head = decoder.finalize_final(stream.mutable_remote_content(), head_ended);
    if (!head || !stream.set_response_status(*decoder.status())) {
        return false;
    }
    if (stream.tunnel().pending() != nullptr) {
        if (decoder.content_semantics() == http_response_content_semantics::connect_tunnel) {
            if (!stream.accept_connect()) {
                return false;
            }
            stream.begin_local_content_unbounded();
            (void)stream.open_local_connect_tunnel();
        } else {
            if (!stream.reject_connect()) {
                return false;
            }
            if (http2_remote_peer_half_closed(stream) && !stream.remote_content().terminal_length_valid()) {
                return false;
            }
            // A rejected CONNECT ends the client's send half with an empty
            // DATA(END_STREAM); nghttp2 holds it until flow control admits it.
            nghttp2_data_provider2 provider{};
            provider.source.ptr = nullptr;
            provider.read_callback = &http2_engine::read_outbound_data;
            check_nghttp2(nghttp2_submit_data2(session_.get(), NGHTTP2_FLAG_END_STREAM, static_cast<std::int32_t>(stream.id()), &provider));
            if (can_send_empty_end_stream(stream.id())) {
                (void)stream.reject_local_connect();
            }
        }
    } else if (!stream.finalize_remote_content_head()) {
        return false;
    }
    if (http2_remote_peer_half_closed(stream) && !stream.remote_content().terminal_length_valid()) {
        return false;
    }
    stream.activate_push();
    progress_.mark_stream(stream.id());
    emit_final_response_head(stream, std::move(*head));
    return true;
}

bool http2_engine::finish_trailers(http2_stream_state& stream, binary_trailer_decoder& decoder) {
    if (!stream.remote_content().terminal_length_valid() || !stream.finish_remote_content()) {
        return false;
    }
    const auto stream_id = stream.id();
    publish_event(http2_queued_event(http_stream_event_access::make<http_stream_message_end_event>(stream_id, std::move(decoder.fields_), stream.remote_content().message_content_semantics(), decoder.budget_)));
    retire_stream_if_complete(&stream);
    return true;
}

void http2_engine::finish_push_promise(header_block_type& block) {
    const auto promised_id = block.promised_stream_id_;
    const auto associated_id = block.associated_stream_id_;
    auto& decoder = std::get<binary_request_head_decoder>(block.decoder_);
    std::optional<http2_error_code> refusal;
    if (block.reject_connected_tunnel_) {
        // RFC 9113 §8.5: on a connected stream only DATA, RST_STREAM,
        // WINDOW_UPDATE and PRIORITY are allowed. The promised stream is
        // reserved by the frame (§6.6), so it is cancelled explicitly.
        refusal = http2_error_code::cancel;
    } else if (!decoder.finalize({.stream_ended_ = true, .enable_connect_protocol_ = false}) || (decoder.known_method() != http_known_method::get && decoder.known_method() != http_known_method::head)) {
        refusal = http2_error_code::protocol_error;
    }
    auto* stream = refusal ? nullptr : create_stream(promised_id);
    if (stream == nullptr) {
        if (block.reject_connected_tunnel_) {
            reset_stream_for_peer_error(associated_id, http2_error_code::protocol_error);
        }
        check_nghttp2(nghttp2_submit_rst_stream(session_.get(), NGHTTP2_FLAG_NONE, static_cast<std::int32_t>(promised_id), static_cast<std::uint32_t>(refusal.value_or(http2_error_code::enhance_your_calm))));
        return;
    }
    const auto& head = decoder.head();
    http2_push_request request;
    request.method_ = head.method();
    request.scheme_ = head.scheme();
    request.authority_ = http_stream_request_head_access::raw_authority(head);
    request.target_ = head.path();
    request.headers_ = decoder.extract_push_headers();
    stream->set_request_known_method(decoder.known_method());
    stream->begin_local_content_forbidden();
    (void)stream->commit_local_head_end_stream();
    stream->reserve_push(http2_push_reservation::remote);
    ++received_stream_progress_;
    refund_non_progress_frames(0);
    publish_event(http2_queued_event(http2_push_promise_event{associated_id, promised_id, std::move(request)}));
}

void http2_engine::cancel_push_promise_on(std::uint32_t associated_stream_id) {
    if (!header_block_ || header_block_->stream_ != nullptr || header_block_->associated_stream_id_ != associated_stream_id) {
        return;
    }
    const auto promised_id = header_block_->promised_stream_id_;
    header_block_.reset();
    // RFC 9113 §8.4: a client may cancel a promise it will not use.
    submit_owner_reset(promised_id, http2_error_code::cancel);
}

void http2_engine::emit_request_headers(http2_stream_state& stream, http_stream_request_head_event head_event) {
    const auto stream_id = stream.id();
    const bool remote_closed = http2_remote_peer_half_closed(stream);
    if (!priorities_.empty()) {
        const auto priority = std::ranges::find_if(priorities_, [stream_id](const auto& entry_value) noexcept {
            return entry_value.stream_id_ == stream_id;
        });
        if (priority != priorities_.end()) {
            http_stream_request_head_access::set_priority_update(head_event, priority->fields_);
            priorities_.erase(priority);
        }
    }
    if (auto stream_priority = stream.take_priority_update()) {
        http_stream_request_head_access::set_priority_update(head_event, *stream_priority);
    }
    publish_event(http2_queued_event(std::move(head_event)));
    if (stream.tunnel().pending() != nullptr) {
        // CONNECT has no request content; the typed remote state owns any later
        // tunnel-end signal, so a generic message_end would be misleading.
        return;
    }
    if (remote_closed) {
        publish_event(http2_queued_event(http_stream_event_access::make<http_stream_message_end_event>(stream_id, http_field_block{}, stream.remote_content().message_content_semantics())));
    }
    retire_stream_if_complete(&stream);
}

void http2_engine::emit_final_response_head(http2_stream_state& stream, http_client_response_head head) {
    const auto stream_id = stream.id();
    const bool remote_closed = http2_remote_peer_half_closed(stream);
    const auto request_content_signal = stream.request_continue_gate().on_final();
    publish_event(http2_queued_event(http_stream_event_access::make<http_stream_response_head_event>(stream_id, std::move(head), request_content_signal, remote_closed)));
    if (stream.tunnel().open() != nullptr) {
        if (remote_closed) {
            publish_event(http2_queued_event(http_stream_event_access::make<http_stream_tunnel_end_event>(stream_id)));
        }
        retire_stream_if_complete(&stream);
        return;
    }
    if (remote_closed) {
        publish_event(http2_queued_event(http_stream_event_access::make<http_stream_message_end_event>(stream_id, http_field_block{}, stream.remote_content().message_content_semantics())));
    }
    retire_stream_if_complete(&stream);
}

// --- DATA ----------------------------------------------------------------------

int http2_engine::on_data_chunk_recv(std::uint8_t, std::uint32_t stream_id, std::string_view data) {
    // Chunks of one DATA frame each renew the owner's clock; the budget refund
    // is per frame (on_frame_recv) so splitting a frame earns nothing.
    if (!data.empty()) {
        ++received_stream_progress_;
    }
    auto* stream = streams_.find(stream_id);
    if (local_connection_state_.fatal_failure() != nullptr || stream == nullptr || stream->is_aborted()) {
        // DATA already in flight when this endpoint reset the stream still
        // consumed flow-control credit; return it at once.
        consume_received(stream_id, data.size());
        return 0;
    }
    const auto drop = [this, stream_id, &data](http2_error_code error) {
        reset_stream_for_peer_error(stream_id, error);
        consume_received(stream_id, data.size());
        return 0;
    };
    const auto& remote = stream->remote_receive();
    if (remote.head_pending() != nullptr || remote.head_end_stream_pending() != nullptr) {
        return drop(http2_error_code::protocol_error);
    }
    if (remote.connect_pending() != nullptr) {
        // RFC 9113 §8.5 makes every DATA after a CONNECT request tunnel data, and
        // RFC 9298 §5 (as updated by RFC 9931 §6.3) lets a client send it before
        // the 2xx. The owner holds the credit until it consumes the bytes after
        // accepting.
        (void)stream->mark_remote_connect_tunnel_data();
        stream->add_window_debt(static_cast<std::uint32_t>(data.size()));
        publish_event(http2_queued_event(http2_data_record{stream_id, http_stream_data_kind::tunnel, data, static_cast<std::uint32_t>(data.size())}));
        return 0;
    }
    if (remote.connect_rejected_awaiting_end_stream() != nullptr) {
        // A rejected CONNECT's further DATA is discarded and its credit returned.
        consume_received(stream_id, data.size());
        return 0;
    }
    if (remote.tunnel_open() != nullptr) {
        stream->add_window_debt(static_cast<std::uint32_t>(data.size()));
        publish_event(http2_queued_event(http2_data_record{stream_id, http_stream_data_kind::tunnel, data, static_cast<std::uint32_t>(data.size())}));
        return 0;
    }
    if (remote.content_open() == nullptr) {
        return drop(http2_error_code::stream_closed);
    }
    switch (stream->account_remote_content(data.size())) {
        case http_remote_content_accounting_result::accepted:
            break;
        case http_remote_content_accounting_result::counter_overflow:
            return drop(http2_error_code::cancel);
        default:
            return drop(http2_error_code::protocol_error);
    }
    // HEAD-like responses carry metadata only; a 205 response's content is
    // consumed and discarded because its sender MUST NOT generate any (RFC 9110
    // §15.3.6). Both keep flow control and Content-Length accounting intact.
    const auto* response_status = stream->response_status();
    const bool discarded = stream->remote_content().metadata_only_without_length() != nullptr || stream->remote_content().metadata_only_known_length() != nullptr || (response_status != nullptr && response_status->status() == http_status::reset_content);
    if (discarded) {
        consume_received(stream_id, data.size());
        return 0;
    }
    // New capacity is advertised only after the owner consumed or copied the
    // borrowed bytes, preserving backpressure.
    stream->add_window_debt(static_cast<std::uint32_t>(data.size()));
    publish_event(http2_queued_event(http2_data_record{stream_id, http_stream_data_kind::message, data, static_cast<std::uint32_t>(data.size())}));
    return 0;
}

void http2_engine::finish_data_frame(http2_stream_state& stream) {
    const auto stream_id = stream.id();
    const auto& remote = stream.remote_receive();
    if (remote.connect_pending() != nullptr) {
        (void)stream.finish_remote_pending_connect();
    } else if (remote.connect_rejected_awaiting_end_stream() != nullptr) {
        (void)stream.finish_remote_rejected_connect();
    } else if (remote.tunnel_open() != nullptr) {
        (void)stream.finish_remote_tunnel();
        publish_event(http2_queued_event(http_stream_event_access::make<http_stream_tunnel_end_event>(stream_id)));
    } else if (remote.content_open() != nullptr) {
        if (!stream.remote_content().terminal_length_valid()) {
            // Content-Length mismatch (RFC 9113 §8.1.1): the delivered chunks
            // stand, the stream is malformed.
            reset_stream_for_peer_error(stream_id, http2_error_code::protocol_error);
            return;
        }
        (void)stream.finish_remote_content();
        publish_event(http2_queued_event(http_stream_event_access::make<http_stream_message_end_event>(stream_id, http_field_block{}, stream.remote_content().message_content_semantics())));
    } else {
        reset_stream_for_peer_error(stream_id, http2_error_code::protocol_error);
        return;
    }
    retire_stream_if_complete(&stream);
}

}  // namespace ruvia::detail
