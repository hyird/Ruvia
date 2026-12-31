#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>
#include <utility>
#include <variant>

#include <nghttp2/nghttp2.h>

#include "http2/http2_engine.h"
#include "http2/http2_stream_state.h"
#include "multiplexed/http_binary_message.h"
#include "multiplexed/http_binary_stream.h"
#include "ruvia/byte_view.h"
#include "ruvia/http2_connection.h"
#include "ruvia/http2_frame.h"
#include "ruvia/http2_push.h"
#include "ruvia/http_message.h"

namespace ruvia::detail {

// Inbound HEADERS, PUSH_PROMISE and DATA as nghttp2 delivers them: one field
// block per on_begin_headers/on_header/on_frame_recv sequence, DATA payload in
// chunks borrowed from the fed input. nghttp2 has already enforced framing,
// stream states and flow control; this layer applies HTTP message semantics.

// --- HEADERS / PUSH_PROMISE ---------------------------------------------------

int http2_engine::on_begin_headers(const nghttp2_frame& frame) {
    header_block_.reset();
    if (connection_error_) {
        return 0;
    }
    const auto stream_id = static_cast<std::uint32_t>(frame.hd.stream_id);
    const auto section = [&]() noexcept {
        if (frame.hd.type == NGHTTP2_PUSH_PROMISE) {
            return http_field_section::header;
        }
        if (role_ == http_connection_role::server) {
            return frame.headers.cat == NGHTTP2_HCAT_REQUEST ? http_field_section::header : http_field_section::trailer;
        }
        const auto* stream = streams_.find(stream_id);
        return stream != nullptr && stream->message_.received_head() ? http_field_section::trailer : http_field_section::header;
    }();
    wire_observer_.on_begin_headers(stream_id, section);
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
        // nghttp2 counts active streams only. RFC 9218 §7.1 also counts
        // prioritized idle requests. Opening this ID retires all lower IDs
        // and moves its own priority, if any, into the active slot.
        discard_idle_priorities_before(stream_id);
        const auto still_idle = idle_priorities_.size() - static_cast<std::size_t>(!idle_priorities_.empty() && idle_priorities_.back().stream_id_ == stream_id);
        const bool priority_limit = still_idle != 0 && active_peer_request_streams_ + still_idle >= local_setting(NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS);
        const bool beyond_round_trip = drain_.awaiting_round_trip() && stream_id > round_trip_stream_limit_;
        auto* stream = beyond_round_trip || drain_.drain_final() || priority_limit ? nullptr : streams_.create(stream_id);
        if (stream == nullptr) {
            // RFC 9113 §8.7: refused before any processing; the client may
            // retry. The refusal is queued ahead of a final GOAWAY because
            // sending that GOAWAY closes every stream above its boundary.
            check_nghttp2(nghttp2_submit_rst_stream(session_.get(), NGHTTP2_FLAG_NONE, frame.hd.stream_id, NGHTTP2_REFUSED_STREAM));
            if (beyond_round_trip) {
                // The final boundary is the high-water mark before this stream.
                submit_final_goaway();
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
    if (!stream->message_.receiving_content() || !end_stream) {
        reset_stream_for_peer_error(stream_id, http2_error_code::protocol_error);
        return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
    }
    stream->record_remote_head_end_stream();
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
    if (!stream->message_.received_head()) {
        // nghttp2 already enforced SETTINGS_MAX_CONCURRENT_STREAMS for a pushed
        // response opening its stream (RFC 9113 §5.1.2). The first HEADERS
        // opens it even when more CONTINUATION frames will follow.
        stream->activate_push();
        if (end_stream) {
            stream->record_remote_head_end_stream();
        }
        auto& block = header_block_.emplace(stream, local_settings_.max_header_list_size_);
        block.decoder_.emplace<binary_response_head_decoder>(http_protocol_version::http2, stream->message_.request_method());
        return 0;
    }
    if (!stream->message_.receiving_content() || !end_stream) {
        reset_stream_for_peer_error(stream_id, http2_error_code::protocol_error);
        return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
    }
    stream->record_remote_head_end_stream();
    header_block_.emplace(stream, local_settings_.max_header_list_size_).decoder_.emplace<binary_trailer_decoder>();
    return 0;
}

int http2_engine::begin_push_promise(const nghttp2_frame& frame) {
    if (drain_.drain_final()) {
        // A GOAWAY reply queued earlier in this feed already fixed the
        // boundary. Let nghttp2 maintain HPACK without publishing the promise.
        return 0;
    }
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
    block.reject_connected_tunnel_ = parent != nullptr && parent->message_.tunnel_established();
    return 0;
}

int http2_engine::on_header(const nghttp2_frame& frame, std::string_view name, std::string_view value) {
    if (!header_block_.has_value() || connection_error_) {
        return 0;
    }
    wire_observer_.on_header(name, value);
    auto& block = *header_block_;
    if (block.decoded_size_.add(name, value) && accept_binary_header(block.decoder_, role_, name, value, local_settings_.request_target_policy_)) {
        return 0;
    }
    // Malformed: reset now; nghttp2 decodes the rest of the block for HPACK
    // without further callbacks.
    const auto promised_id = block.promised_stream_id_;
    if (block.reject_connected_tunnel_) {
        reset_stream_for_peer_error(block.associated_stream_id_, http2_error_code::protocol_error);
    }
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
    const bool ended = stream.take_remote_head_end_stream();
    if (auto* request = std::get_if<binary_request_head_decoder>(&block.decoder_)) {
        if (!stream.message_.receive_request_head(*request, {.stream_ended_ = ended, .enable_connect_protocol_ = enable_connect_protocol_ && peer_settings_.has_value()})) {
            reject_header_block(stream.id(), true);
            return;
        }
        emit_request_headers(stream, std::move(*request).take_event());
    } else if (auto* response = std::get_if<binary_response_head_decoder>(&block.decoder_)) {
        const auto result = events_.receive_response_head(stream.id(), stream.message_, *response, ended, progress_);
        if (result == binary_response_result::invalid_message) {
            reject_header_block(stream.id(), false);
            return;
        }
        if ((stream.id() & 1U) != 0) {
            highest_processed_request_id_ = (std::max)(highest_processed_request_id_, stream.id());
        }
        if (result == binary_response_result::informational) {
            ++received_stream_progress_;
            return;
        }
        if (result == binary_response_result::cancel_request) {
            ++received_stream_progress_;
            abuse_budgets_.refund_non_progress_frames();
            submit_owner_reset(&stream, stream.id(), http2_error_code::cancel);
            (void)close_stream(&stream, http_stream_close_source::local, http2_error_code::cancel);
            return;
        }
        if (result == binary_response_result::submit_empty_fin) {
            submit_rejected_connect_fin(stream);
        }
    } else if (!stream.message_.receive_trailers()) {
        reject_header_block(stream.id(), false);
        return;
    }
    ++received_stream_progress_;
    abuse_budgets_.refund_non_progress_frames();
    if (ended) {
        finish_remote_stream(stream, std::get_if<binary_trailer_decoder>(&block.decoder_));
    }
}

void http2_engine::submit_rejected_connect_fin(http2_stream_state& stream) {
    nghttp2_data_provider2 provider{};
    provider.read_callback = &http2_engine::read_outbound_data;
    check_nghttp2(nghttp2_submit_data2(session_.get(), NGHTTP2_FLAG_END_STREAM, static_cast<std::int32_t>(stream.id()), &provider));
    // A later SETTINGS in this feed can still shrink the window before
    // nghttp2 sends the FIN. Keep the concurrency slot until on_frame_send.
    stream.defer_fin();
}

void http2_engine::finish_push_promise(header_block_type& block) {
    const auto promised_id = block.promised_stream_id_;
    const auto associated_id = block.associated_stream_id_;
    auto& decoder = std::get<binary_request_head_decoder>(block.decoder_);
    // RFC 9113 §8.5 forbids the frame on a tunnel, independently of
    // whether the promised request itself is malformed (§8.4.1).
    if (block.reject_connected_tunnel_) {
        reset_stream_for_peer_error(associated_id, http2_error_code::protocol_error);
    }
    if (!decoder.finalize_push()) {
        reset_stream_for_peer_error(promised_id, http2_error_code::protocol_error);
        return;
    }
    auto* stream = block.reject_connected_tunnel_ ? nullptr : streams_.create(promised_id);
    if (stream == nullptr) {
        reset_stream_for_peer_error(promised_id, block.reject_connected_tunnel_ ? http2_error_code::cancel : http2_error_code::enhance_your_calm);
        return;
    }
    const auto& head = decoder.head();
    http2_push_request request;
    request.method_ = head.method();
    request.scheme_ = head.scheme();
    request.authority_ = head.authority();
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
    if (!idle_priorities_.empty() && idle_priorities_.back().stream_id_ == stream_id) {
        apply_priority(stream_id, idle_priorities_.back().fields_);
        http_stream_request_head_access::set_priority_update(head_event, idle_priorities_.back().fields_);
        idle_priorities_.pop_back();
    }
    events_.push(http2_event(std::move(head_event)));
}

// --- DATA ----------------------------------------------------------------------

int http2_engine::on_data_chunk_recv(std::uint8_t, std::uint32_t stream_id, std::string_view data) {
    // Chunks of one DATA frame each renew the owner's clock; the budget refund
    // is per frame (on_frame_recv) so splitting a frame earns nothing.
    if (!data.empty()) {
        ++received_stream_progress_;
    }
    auto* stream = streams_.find(stream_id);
    if (connection_error_ || stream == nullptr || stream->is_aborted()) {
        // DATA already in flight when this endpoint reset the stream still
        // consumed flow-control credit; return it at once.
        consume_received(stream_id, data.size());
        return 0;
    }
    const auto delivery = stream->message_.receive_data(data.size());
    if (!delivery) {
        switch (delivery.error()) {
            case binary_data_rejection::discard:
                break;
            case binary_data_rejection::counter_overflow:
                reset_stream_for_peer_error(stream_id, http2_error_code::cancel);
                break;
            case binary_data_rejection::invalid_message:
                reset_stream_for_peer_error(stream_id, http2_error_code::protocol_error);
                break;
            case binary_data_rejection::stream_closed:
                reset_stream_for_peer_error(stream_id, http2_error_code::stream_closed);
                break;
        }
        consume_received(stream_id, data.size());
        return 0;
    }
    // Only a queued chunk can return credit. nghttp2 accounts for padding
    // separately; the debt is exactly the borrowed payload's length.
    const auto size = static_cast<std::uint32_t>(data.size());
    events_.push_data(http2_data_record{.bytes_ = as_bytes(data).data(), .stream_id_ = stream_id, .size_ = size, .kind_ = *delivery});
    stream->add_window_debt(size);
    return 0;
}

void http2_engine::finish_remote_stream(http2_stream_state& stream, binary_trailer_decoder* trailers) {
    if (!events_.finish_read(stream.id(), stream.message_, trailers)) {
        reset_stream_for_peer_error(stream.id(), http2_error_code::protocol_error);
        return;
    }
    retire_stream_if_complete(stream);
}

}  // namespace ruvia::detail
