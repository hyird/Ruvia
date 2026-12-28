#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <nghttp2/nghttp2.h>

#include "http2/http2_engine.h"
#include "http2/http2_stream_state.h"
#include "multiplexed/http_binary_message.h"
#include "ruvia/byte_view.h"
#include "ruvia/http2_connection.h"
#include "ruvia/http2_frame.h"
#include "ruvia/http2_push.h"
#include "ruvia/http_client_response_head.h"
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
    wire_observer_.on_begin_headers(static_cast<std::uint32_t>(frame.hd.stream_id));
    if (frame.hd.type == NGHTTP2_HEADERS && receive_frame_metadata_ && (frame.hd.flags & NGHTTP2_FLAG_PRIORITY) != 0) {
        // RFC 9113 §5.3.2 priority fields are advisory metadata, queued ahead
        // of every event the frame produces.
        events_.push(http2_received_priority{.stream_id_ = static_cast<std::uint32_t>(frame.hd.stream_id), .stream_dependency_ = static_cast<std::uint32_t>(frame.headers.pri_spec.stream_id), .weight_ = static_cast<std::uint16_t>(frame.headers.pri_spec.weight), .exclusive_ = frame.headers.pri_spec.exclusive != 0});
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
        auto* stream = beyond_round_trip || (drain != nullptr && stream_id > drain->last_stream_id()) ? nullptr : streams_.create(stream_id);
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
        if (stream->hold_local_concurrency_slot()) {
            ++active_peer_request_streams_;
        }
        if (end_stream) {
            stream->record_remote_head_end_stream();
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
    if (stream->remote_receive() != http2_receive_phase::content || !end_stream) {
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
    if (stream->remote_head_pending()) {
        // nghttp2 already enforced SETTINGS_MAX_CONCURRENT_STREAMS for a pushed
        // response opening its stream (RFC 9113 §5.1.2).
        if (end_stream) {
            stream->record_remote_head_end_stream();
        }
        auto& block = header_block_.emplace(stream, local_settings_.max_header_list_size_);
        block.decoder_.emplace<binary_response_head_decoder>(http_protocol_version::http2, stream->request_known_method());
        return 0;
    }
    if (stream->remote_receive() != http2_receive_phase::content || !end_stream) {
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
    block.reject_connected_tunnel_ = parent != nullptr && parent->tunnel_established();
    return 0;
}

int http2_engine::on_header(const nghttp2_frame& frame, std::string_view name, std::string_view value) {
    if (!header_block_.has_value() || local_connection_state_.fatal_failure() != nullptr) {
        return 0;
    }
    wire_observer_.on_header(name, value);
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
    if (!abuse_budgets_.charge_malformed_request_stream()) {
        fail_connection(http2_error_code::enhance_your_calm);
    }
}

void http2_engine::finish_header_block() {
    wire_observer_.on_end_headers();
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
        if (!request->finalize({.stream_ended_ = stream.peer_half_closed(), .enable_connect_protocol_ = local_settings_.enable_connect_protocol_ != 0 && peer_settings_.has_value()}) || !stream.receive_request_head(*request)) {
            reject_header_block(stream.id(), true);
            return;
        }
        ++received_stream_progress_;
        abuse_budgets_.refund_non_progress_frames();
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
            abuse_budgets_.refund_non_progress_frames();
        }
        return;
    }
    if (!finish_trailers(stream, std::get<binary_trailer_decoder>(block.decoder_))) {
        reject_header_block(stream.id(), false);
        return;
    }
    ++received_stream_progress_;
    abuse_budgets_.refund_non_progress_frames();
}

bool http2_engine::finish_response_head(http2_stream_state& stream, binary_response_head_decoder& decoder) {
    const bool head_ended = stream.peer_half_closed();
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
        events_.push(http2_event(http_stream_event_access::make<http_stream_informational_head_event>(stream.id(), std::move(*head), signal)));
        return true;
    }
    auto response = decoder.finalize_final(head_ended);
    if (!response) {
        return false;
    }
    if (decoder.content_semantics() == http_response_content_semantics::connect_tunnel) {
        stream.accept_connect();
    } else {
        stream.receive_response_content(response->content_);
        if (stream.local_send() == http2_send_phase::connect_fin_pending) {
            // A rejected CONNECT ends the client's send half with an empty
            // DATA(END_STREAM); nghttp2 holds it until flow control admits it.
            nghttp2_data_provider2 provider{};
            provider.source.ptr = nullptr;
            provider.read_callback = &http2_engine::read_outbound_data;
            check_nghttp2(nghttp2_submit_data2(session_.get(), NGHTTP2_FLAG_END_STREAM, static_cast<std::int32_t>(stream.id()), &provider));
            if (native_send_window(stream.id()).available_ != 0) {
                stream.commit_local_end_stream();
            }
        }
    }
    stream.activate_push();
    progress_.mark_stream(stream.id());
    emit_final_response_head(stream, std::move(response->head_));
    return true;
}

bool http2_engine::finish_trailers(http2_stream_state& stream, binary_trailer_decoder& decoder) {
    if (!stream.remote_content().terminal_length_valid()) {
        return false;
    }
    stream.finish_remote_data();
    const auto stream_id = stream.id();
    events_.push(http2_event(http_stream_event_access::make<http_stream_message_end_event>(stream_id, std::move(decoder.fields_), stream.remote_content().message_content_semantics(), decoder.budget_)));
    retire_stream_if_complete(stream);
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
    auto* stream = refusal ? nullptr : streams_.create(promised_id);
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
    stream->reserve_push(http2_push_reservation::remote, decoder.known_method());
    ++received_stream_progress_;
    abuse_budgets_.refund_non_progress_frames();
    events_.push(http2_event(std::make_unique<http2_push_promise_event>(http2_push_promise_event{associated_id, promised_id, std::move(request)})));
}

void http2_engine::cancel_push_promise_on(std::uint32_t associated_stream_id) {
    if (!header_block_ || header_block_->stream_ != nullptr || header_block_->associated_stream_id_ != associated_stream_id) {
        return;
    }
    const auto promised_id = header_block_->promised_stream_id_;
    header_block_.reset();
    // RFC 9113 §8.4: a client may cancel a promise it will not use.
    submit_owner_reset(nullptr, promised_id, http2_error_code::cancel);
}

void http2_engine::emit_request_headers(http2_stream_state& stream, http_stream_request_head_event head_event) {
    const auto stream_id = stream.id();
    discard_idle_priorities_before(stream_id);
    if (!idle_priorities_.empty() && idle_priorities_.back().stream_id_ == stream_id) {
        const auto priority = idle_priorities_.back().fields_.request_priority();
        const nghttp2_extpri native_priority{priority.urgency_.value(), priority.incremental_ ? 1 : 0};
        check_nghttp2(nghttp2_session_change_extpri_stream_priority(session_.get(), static_cast<std::int32_t>(stream_id), &native_priority, 0));
        http_stream_request_head_access::set_priority_update(head_event, idle_priorities_.back().fields_);
        idle_priorities_.pop_back();
    }
    events_.push(http2_event(std::move(head_event)));
    // A CONNECT FIN is published as tunnel_end only after acceptance.
    if (stream.peer_half_closed() && !stream.is_connect()) {
        events_.push_message_end(stream_id, stream.remote_content().message_content_semantics());
    }
}

void http2_engine::emit_final_response_head(http2_stream_state& stream, http_client_response_head head) {
    const auto stream_id = stream.id();
    const bool remote_closed = stream.peer_half_closed();
    const auto request_content_signal = stream.request_continue_gate().on_final();
    events_.push(http2_event(http_stream_event_access::make<http_stream_response_head_event>(stream_id, std::move(head), request_content_signal, remote_closed)));
    if (!remote_closed) {
        return;
    }
    if (stream.tunnel_established()) {
        events_.push(http_stream_event_access::make<http_stream_tunnel_end_event>(stream_id));
    } else {
        events_.push_message_end(stream_id, stream.remote_content().message_content_semantics());
    }
    retire_stream_if_complete(stream);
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
    // Only a queued chunk can return credit. nghttp2 accounts for padding
    // separately; the debt is exactly the borrowed payload's length.
    const auto publish_data = [this, stream, stream_id, data](http_stream_data_kind kind) {
        const auto size = static_cast<std::uint32_t>(data.size());
        events_.push_data(http2_data_record{.bytes_ = as_bytes(data).data(), .stream_id_ = stream_id, .size_ = size, .kind_ = kind});
        stream->add_window_debt(size);
        return 0;
    };
    switch (stream->remote_receive()) {
        case http2_receive_phase::content:
            break;
        case http2_receive_phase::connect_pending:
            // Optimistic tunnel DATA (RFC 9298 §5, updated by RFC 9931 §6.3).
            stream->mark_remote_connect_tunnel_data();
            [[fallthrough]];
        case http2_receive_phase::tunnel:
            return publish_data(http_stream_data_kind::tunnel);
        case http2_receive_phase::rejected_connect:
            consume_received(stream_id, data.size());
            return 0;
        case http2_receive_phase::head_pending:
        case http2_receive_phase::head_end_pending:
            return drop(http2_error_code::protocol_error);
        case http2_receive_phase::ended:
        case http2_receive_phase::tunnel_ended:
            return drop(http2_error_code::stream_closed);
    }
    switch (stream->remote_content().account(data.size())) {
        case http_remote_content_accounting_result::deliver:
            return publish_data(http_stream_data_kind::message);
        case http_remote_content_accounting_result::discard:
            consume_received(stream_id, data.size());
            return 0;
        case http_remote_content_accounting_result::counter_overflow:
            return drop(http2_error_code::cancel);
        case http_remote_content_accounting_result::invalid_message:
            return drop(http2_error_code::protocol_error);
    }
    std::terminate();
}

void http2_engine::finish_data_frame(http2_stream_state& stream) {
    const auto stream_id = stream.id();
    const auto phase = stream.remote_receive();
    switch (phase) {
        case http2_receive_phase::content:
            // Content-Length mismatch invalidates the message, not the chunks
            // already delivered (RFC 9113 §8.1.1).
            if (!stream.remote_content().terminal_length_valid()) {
                reset_stream_for_peer_error(stream_id, http2_error_code::protocol_error);
                return;
            }
            break;
        case http2_receive_phase::connect_pending:
        case http2_receive_phase::rejected_connect:
        case http2_receive_phase::tunnel:
            break;
        default:
            reset_stream_for_peer_error(stream_id, http2_error_code::protocol_error);
            return;
    }
    stream.finish_remote_data();
    if (phase == http2_receive_phase::tunnel) {
        events_.push(http_stream_event_access::make<http_stream_tunnel_end_event>(stream_id));
    } else if (phase == http2_receive_phase::content) {
        events_.push_message_end(stream_id, stream.remote_content().message_content_semantics());
    }
    retire_stream_if_complete(stream);
}

}  // namespace ruvia::detail
