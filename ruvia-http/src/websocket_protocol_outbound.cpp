#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

#include "ruvia/byte_view.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/websocket_frame.h"
#include "ruvia/websocket_protocol.h"
#include "websocket_deflate.h"
#include "websocket_protocol_impl.h"

namespace ruvia {

void websocket_protocol::impl_type::append_frame(websocket_opcode opcode, std::string_view payload_value, bool rsv1, detail::websocket_payload_storage storage, detail::websocket_fragment_position position) {
    using detail::websocket_fragment_position;
    using detail::websocket_payload_storage;
    const bool masked = role_ == websocket_protocol_role::client;
    const auto queued = out_buffer_.view();
    auto offset = std::string_view::npos;
    std::optional<std::string> snapshot;
    if (!payload_value.empty() && detail::address_within_range(payload_value.data(), queued.data(), queued.size())) {
        // Only the readable window is exposed. Its offsets survive prepare(),
        // but a client must preserve the bytes across the mask callback.
        if (masked) {
            payload_value = snapshot.emplace(payload_value);
        } else {
            offset = static_cast<std::size_t>(payload_value.data() - queued.data());
        }
    }
    websocket_mask_key mask{};
    if (masked && !mask_key_generator_(mask_key_context_, mask)) {
        throw std::runtime_error("failed to generate WebSocket client mask key");
    }
    const bool borrow = !masked && storage == websocket_payload_storage::borrow && offset == std::string_view::npos;
    const bool continuation = position == websocket_fragment_position::middle || position == websocket_fragment_position::last;
    const websocket_frame_header_options options{
        .final_ = position == websocket_fragment_position::whole || position == websocket_fragment_position::last,
        .rsv1_ = rsv1,
        .masking_ = masked ? websocket_frame_masking::masked : websocket_frame_masking::unmasked,
    };
    websocket_frame_header_bytes header{};
    const auto header_size = encode_websocket_frame_header(header, continuation ? std::uint8_t{0} : static_cast<std::uint8_t>(opcode), payload_value.size(), options);
    const auto copied_size = borrow ? 0 : payload_value.size();
    auto additional_size = header_size + (masked ? mask.size() : 0);
    for (const auto size : {borrowed_output_.size(), copied_size}) {
        if (size > (std::numeric_limits<std::size_t>::max)() - additional_size) {
            throw std::length_error("WebSocket output frame size overflow");
        }
        additional_size += size;
    }

    // Publish the previous borrowed tail and the new frame in one commit.
    auto* cursor = out_buffer_.prepare_bytes(additional_size).data();
    if (!borrowed_output_.empty()) {
        std::memcpy(cursor, borrowed_output_.data(), borrowed_output_.size());
        cursor += borrowed_output_.size();
    }
    std::memcpy(cursor, header.data(), header_size);
    cursor += header_size;
    if (masked) {
        std::memcpy(cursor, mask.data(), mask.size());
        if (copied_size != 0) {
            detail::mask_websocket_payload_to(cursor + mask.size(), as_bytes(payload_value).data(), copied_size, mask);
        }
    } else if (copied_size != 0) {
        const auto* const source = offset == std::string_view::npos ? payload_value.data() : out_buffer_.data() + offset;
        std::memcpy(cursor, source, copied_size);
    }
    out_buffer_.commit(additional_size);
    borrowed_output_ = borrow ? payload_value : std::string_view{};
}

bool websocket_protocol::impl_type::rollback_compressed_frame(bool first, byte_view history) noexcept {
    http_clear_string_retaining_small(outbound_deflated_, websocket_retained_buffer_bytes);
    if (first && deflate_->reset_deflater(history)) {
        return true;
    }
    // The peer has already consumed earlier fragments, or we cannot
    // restore the first frame's context to a known message boundary.
    close_phase_ = close_phase_type::transport_end_ready;
    record_termination(websocket_termination::aborted);
    return false;
}

bool websocket_protocol::impl_type::try_append_compressed_frame(websocket_opcode opcode, std::string_view payload_value, detail::websocket_fragment_position position, byte_view history) {
    using detail::websocket_deflate;
    using detail::websocket_fragment_position;
    using detail::websocket_payload_storage;
    const bool whole = position == websocket_fragment_position::whole;
    const bool first = whole || position == websocket_fragment_position::first;
    try {
        websocket_deflate::output_block scratch;
        if (const auto compressed = deflate_->compress(payload_value, position, scratch, outbound_deflated_)) {
            append_frame(opcode, *compressed, first, websocket_payload_storage::copy, position);
            http_clear_string_retaining_small(outbound_deflated_, websocket_retained_buffer_bytes);
            return true;
        }
    } catch (...) {
        (void)rollback_compressed_frame(first, history);
        throw;
    }
    if (!rollback_compressed_frame(first, history)) {
        throw std::runtime_error("failed to compress a WebSocket message");
    }
    return false;
}

bool websocket_protocol::impl_type::try_append_takeover_frame(websocket_opcode opcode, std::string_view payload_value, detail::websocket_fragment_position position) {
    // Snapshot only at a takeover message boundary, where a whole
    // trial or a failed first-fragment submission can be rolled back.
    std::array<std::byte, detail::websocket_deflate::max_history_bytes> history;
    return try_append_compressed_frame(opcode, payload_value, position, deflate_->save_compression_history(history));
}

// The one submission behind both submit_frame() payload forms.
websocket_frame_submit_status websocket_protocol::impl_type::submit_frame(websocket_opcode opcode, std::string_view payload_value, websocket_frame_options options, detail::websocket_payload_storage storage) {
    using detail::websocket_fragment_position;
    using detail::websocket_outbound_fragments;
    using detail::websocket_utf8_fragments;
    if (close_phase_ != close_phase_type::open || eof_received_) {
        return websocket_frame_submit_status::not_open;
    }
    if (opcode == websocket_opcode::ping || opcode == websocket_opcode::pong) {
        // Control frames are never fragmented (RFC 6455 section 5.5).
        if (!options.final_) {
            return websocket_frame_submit_status::invalid_opcode;
        }
        if (payload_value.size() > 125) {
            return websocket_frame_submit_status::control_frame_too_large;
        }
        append_frame(opcode, payload_value, false, storage);
        return websocket_frame_submit_status::accepted;
    }
    if (opcode != websocket_opcode::text && opcode != websocket_opcode::binary) {
        return websocket_frame_submit_status::invalid_opcode;
    }
    if (outbound_fragments_.has_value() && outbound_fragments_->opcode_ != opcode) {
        return websocket_frame_submit_status::message_in_progress;
    }
    const bool first = !outbound_fragments_.has_value();
    const bool final = options.final_;
    const std::size_t uncompressed_size = payload_value.size();
    const std::size_t sent = first ? 0 : outbound_fragments_->size_;
    if (message_limit_.addition_exceeds(sent, uncompressed_size)) {
        return websocket_frame_submit_status::message_too_large;
    }
    auto utf8 = first ? websocket_utf8_fragments{} : outbound_fragments_->utf8_;
    if (opcode == websocket_opcode::text && (!utf8.append(payload_value) || (final && !utf8.complete()))) {
        return websocket_frame_submit_status::invalid_text_payload;
    }
    const auto position = first ? (final ? websocket_fragment_position::whole : websocket_fragment_position::first) : (final ? websocket_fragment_position::last : websocket_fragment_position::middle);
    // A stored block cannot shrink a whole message. Fragmented messages
    // still use the negotiated stream, even at compression level zero.
    const bool try_deflate = first ? options.compress_ && deflate_ && (!final || deflate_->can_shrink(uncompressed_size)) : outbound_fragments_->compressed_;
    const bool compressed = try_deflate && (first && deflate_->has_compression_history() ? try_append_takeover_frame(opcode, payload_value, position) : try_append_compressed_frame(opcode, payload_value, position));
    if (!compressed) {
        append_frame(opcode, payload_value, false, storage, position);
    }
    if (final) {
        outbound_fragments_.reset();
    } else if (first) {
        outbound_fragments_.emplace(websocket_outbound_fragments{.opcode_ = opcode, .compressed_ = compressed, .utf8_ = utf8, .size_ = uncompressed_size});
    } else {
        outbound_fragments_->size_ = sent + uncompressed_size;
        outbound_fragments_->utf8_ = utf8;
    }
    return websocket_frame_submit_status::accepted;
}

websocket_output_plan websocket_protocol::output_plan() const& noexcept {
    using close_phase_type = impl_type::close_phase_type;
    // EOF/abort may race an async transport write. Keep the backing allocation
    // untouched until destruction, but make discarded bytes unreachable from the
    // protocol driver once transport termination has become authoritative.
    if (impl_->eof_received_ || impl_->close_phase_ == close_phase_type::transport_end_ready || impl_->close_phase_ == close_phase_type::closed) {
        return websocket_output_plan({}, {}, impl_->close_phase_ == close_phase_type::transport_end_ready ? websocket_transport_disposition::end_transport : websocket_transport_disposition::keep_open);
    }
    const auto bytes_value = impl_->out_buffer_.view();
    const auto disposition = impl_->close_phase_ == close_phase_type::final_output_queued ? websocket_transport_disposition::end_transport : websocket_transport_disposition::keep_open;
    return websocket_output_plan(bytes_value, impl_->borrowed_output_, disposition);
}

websocket_output_consume_status websocket_protocol::consume_output(std::size_t bytes_value) noexcept {
    using close_phase_type = impl_type::close_phase_type;
    // EOF/abort makes unsent bytes unreachable without clearing their storage:
    // an async write may still borrow it. A zero-byte transport-end write has
    // no output left to consume, regardless of those discarded backing bytes.
    if (bytes_value == 0 && (impl_->eof_received_ || impl_->close_phase_ == close_phase_type::transport_end_ready || impl_->close_phase_ == close_phase_type::closed)) {
        return websocket_output_consume_status::drained;
    }
    const auto owned = impl_->out_buffer_.size();
    if (bytes_value > owned && bytes_value - owned > impl_->borrowed_output_.size()) {
        return websocket_output_consume_status::out_of_range;
    }
    impl_->bytes_sent_ = saturating_add<std::uint64_t>(impl_->bytes_sent_, bytes_value);
    if (bytes_value < owned) {
        impl_->out_buffer_.consume(bytes_value);
        return websocket_output_consume_status::pending;
    }
    // The transport has written every owned byte, so a large frame's storage
    // can go back to the resource instead of staying with the connection.
    impl_->out_buffer_.clear_retaining_small(websocket_retained_buffer_bytes);
    if (bytes_value - owned < impl_->borrowed_output_.size()) {
        impl_->borrowed_output_.remove_prefix(bytes_value - owned);
        return websocket_output_consume_status::pending;
    }
    impl_->borrowed_output_ = {};
    if (impl_->close_phase_ == close_phase_type::local_close_queued) {
        impl_->close_phase_ = close_phase_type::awaiting_peer_close;
    } else if (impl_->close_phase_ == close_phase_type::final_output_queued) {
        impl_->close_phase_ = close_phase_type::transport_end_ready;
    } else if (impl_->close_phase_ == close_phase_type::handshake_output_queued) {
        impl_->close_phase_ = close_phase_type::awaiting_peer_eof;
    }
    return websocket_output_consume_status::drained;
}

void websocket_protocol::commit_transport_end() noexcept {
    if (impl_->close_phase_ == impl_type::close_phase_type::transport_end_ready) {
        impl_->close_phase_ = impl_type::close_phase_type::closed;
    }
}

websocket_frame_submit_status websocket_protocol::submit_frame(websocket_opcode opcode, std::string_view payload_value, websocket_frame_options options) {
    return impl_->submit_frame(opcode, payload_value, options, detail::websocket_payload_storage::copy);
}

websocket_frame_submit_status websocket_protocol::submit_frame(websocket_opcode opcode, websocket_borrowed_payload payload_value, websocket_frame_options options) {
    return impl_->submit_frame(opcode, payload_value.text(), options, detail::websocket_payload_storage::borrow);
}

websocket_close_submit_status websocket_protocol::submit_close(websocket_close_code code, std::string_view reason) {
    using close_phase_type = impl_type::close_phase_type;
    if (impl_->close_phase_ == close_phase_type::closed) {
        return websocket_close_submit_status::closed;
    }
    if (impl_->close_phase_ != close_phase_type::open || impl_->eof_received_) {
        return websocket_close_submit_status::already_closing;
    }
    if (!detail::can_send_websocket_close_code(impl_->role_, code.value())) {
        return websocket_close_submit_status::invalid_code;
    }
    const auto payload_value = encode_websocket_close_payload(code, reason);
    if (!payload_value) {
        switch (payload_value.error()) {
            case websocket_close_payload_encode_error::invalid_reason:
                return websocket_close_submit_status::invalid_reason;
            case websocket_close_payload_encode_error::reason_too_large:
                return websocket_close_submit_status::reason_too_large;
        }
    }
    impl_->append_frame(websocket_opcode::close, payload_value->text());
    impl_->close_phase_ = close_phase_type::local_close_queued;
    return websocket_close_submit_status::accepted;
}

}  // namespace ruvia
