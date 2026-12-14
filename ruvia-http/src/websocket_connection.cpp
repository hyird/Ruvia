#include "ruvia/websocket_connection.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "ruvia/byte_view.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/http_protocol.h"
#include "ruvia/utf8.h"
#include "ruvia/websocket_frame.h"
#include "websocket_deflate.h"

namespace ruvia {

namespace {

enum class websocket_payload_storage : std::uint8_t {
    copy,
    borrow,
};

// RFC 6455 §7.4.1 uses 1010 only for a client reporting an extension that
// was not negotiated; a server can fail the opening handshake instead.
[[nodiscard]] constexpr bool can_send_websocket_close_code(websocket_connection_role role, std::uint16_t code) noexcept {
    return role != websocket_connection_role::server || code != 1010;
}

[[nodiscard]] constexpr websocket_termination websocket_failure_termination(websocket_protocol_failure failure) noexcept {
    switch (failure) {
        case websocket_protocol_failure::protocol_error:
            break;
        case websocket_protocol_failure::invalid_payload_data:
            return websocket_termination::invalid_payload_data;
        case websocket_protocol_failure::message_too_large:
            return websocket_termination::message_too_large;
    }
    return websocket_termination::protocol_error;
}

using detail::websocket_deflate;
using detail::websocket_fragment_position;

// UTF-8 of a text message submitted in fragments: a code point may straddle
// fragments, so the bytes of one left incomplete wait for the next fragment.
class websocket_utf8_fragments final {
public:
    [[nodiscard]] bool append(std::string_view fragment) noexcept {
        std::size_t index = 0;
        if (pending_size_ != 0) {
            const auto lead = static_cast<unsigned char>(pending_[0]);
            const std::size_t length = lead >= 0xF0 ? 4 : (lead >= 0xE0 ? 3 : 2);
            while (pending_size_ < length && index < fragment.size()) {
                pending_[pending_size_++] = fragment[index++];
            }
            const auto sequence = scan_utf8_sequence(std::string_view(pending_.data(), pending_size_), 0);
            if (pending_size_ < length) {
                return sequence.length_ == pending_size_;
            }
            if (!sequence.well_formed_) {
                return false;
            }
            pending_size_ = 0;
        }
        while (index < fragment.size()) {
            index = detail::advance_ascii_utf8(fragment, index, fragment.size());
            if (index == fragment.size()) {
                break;
            }
            const auto lead = static_cast<unsigned char>(fragment[index]);
            if (lead < 0x80) {
                ++index;
                continue;
            }
            const auto sequence = scan_utf8_sequence(fragment, index);
            if (sequence.well_formed_) {
                index += sequence.length_;
                continue;
            }
            // A valid lead and continuation bytes cut off by the fragment end.
            if (index + sequence.length_ != fragment.size() || lead < 0xC2 || lead > 0xF4) {
                return false;
            }
            for (; index < fragment.size(); ++index) {
                pending_[pending_size_++] = fragment[index];
            }
        }
        return true;
    }

    [[nodiscard]] bool complete() const noexcept {
        return pending_size_ == 0;
    }

private:
    std::array<char, 4> pending_{};
    std::uint8_t pending_size_{0};
};

// RFC 6455 §5.4 and RFC 7692 §6.1: only the first frame carries these.
struct websocket_inbound_fragments final {
    websocket_opcode opcode_;
    bool compressed_;
};

// The data message being submitted as fragments.
struct websocket_outbound_fragments final {
    websocket_opcode opcode_;
    // RSV1 went out on the first frame: every fragment continues one
    // permessage-deflate stream.
    bool compressed_;
    websocket_utf8_fragments utf8_;
    std::size_t size_;
};

}  // namespace

class websocket_connection::impl_type final {
public:
    enum class close_phase_type : std::uint8_t {
        open,
        // A locally initiated Close is at the tail of pending output. Once
        // flushed, the connection keeps receiving until the peer Close.
        local_close_queued,
        awaiting_peer_close,
        // A peer Close was received (or the connection failed) and the final
        // queued output still needs to be flushed before transport end. It may
        // be a Pong queued for an earlier Ping, not another Close.
        final_output_queued,
        // Client only (RFC 6455 section 7.1.1): the close handshake is complete
        // and the final output is still queued; once flushed, the server is
        // expected to close the transport first.
        handshake_output_queued,
        awaiting_peer_eof,
        transport_end_ready,
        closed,
    };

    // A null `input` gives the connection an input buffer of its own.
    impl_type(http_io_buffer* input, const websocket_connection_options& options) :
        input_(input != nullptr ? *input : owned_input_),
        max_buffered_input_bytes_(options.max_buffered_input_bytes_),
        message_limit_(options.message_limit_),
        receive_message_limit_(options.receive_message_limit_.read_ceiling() < options.message_limit_.read_ceiling() ? options.receive_message_limit_ : options.message_limit_),
        receive_storage_(options.receive_storage_),
        mask_key_generator_(options.mask_key_generator_),
        mask_key_context_(options.mask_key_context_),
        role_(options.role_) {
        initialize_codecs(options);
    }

    void initialize_codecs(const websocket_connection_options& options) {
        const auto& compression = options.compression_;
        if (max_buffered_input_bytes_ == 0) {
            throw std::invalid_argument("WebSocket input buffer limit must be greater than zero");
        }
        if (role_ != websocket_connection_role::server && role_ != websocket_connection_role::client) {
            throw std::invalid_argument("invalid WebSocket connection role");
        }
        const websocket_deflate::direction_options server{
            .context_takeover_ = !compression.server_no_context_takeover_,
            .window_bits_ = compression.server_max_window_bits_.value_or(websocket_deflate::max_window_bits),
        };
        const websocket_deflate::direction_options client{
            .context_takeover_ = !compression.client_no_context_takeover_,
            .window_bits_ = compression.client_max_window_bits_.value_or(websocket_deflate::max_window_bits),
        };
        if (server.window_bits_ < websocket_deflate::min_window_bits || server.window_bits_ > websocket_deflate::max_window_bits || client.window_bits_ < websocket_deflate::min_window_bits || client.window_bits_ > websocket_deflate::max_window_bits) {
            throw std::invalid_argument("invalid WebSocket compression window");
        }
        if (role_ == websocket_connection_role::client && mask_key_generator_ == nullptr) {
            throw std::invalid_argument("WebSocket client connection requires a mask key generator");
        }
        validate_websocket_zlib_options(options.deflater_);
        if (compression.enabled_) {
            const bool local_is_server = role_ == websocket_connection_role::server;
            deflate_.emplace(websocket_deflate::options{
                .shared_ = options.shared_deflate_,
                .deflater_ = options.deflater_,
                .send_ = local_is_server ? server : client,
                .receive_ = local_is_server ? client : server,
            });
        }
    }

    [[nodiscard]] std::size_t pending_input_bytes() const noexcept {
        return input_.size() - pending_consume_;
    }

    [[nodiscard]] bool can_read_frames() const noexcept {
        return close_phase_ == close_phase_type::open || close_phase_ == close_phase_type::local_close_queued || close_phase_ == close_phase_type::awaiting_peer_close;
    }

    [[nodiscard]] websocket_liveness_mode liveness_mode() const noexcept {
        if (eof_received_) {
            return websocket_liveness_mode::inactive;
        }
        switch (close_phase_) {
            case close_phase_type::open:
                return websocket_liveness_mode::open;
            case close_phase_type::local_close_queued:
            case close_phase_type::awaiting_peer_close:
                return websocket_liveness_mode::awaiting_peer_close;
            case close_phase_type::handshake_output_queued:
            case close_phase_type::awaiting_peer_eof:
                return websocket_liveness_mode::awaiting_peer_eof;
            case close_phase_type::final_output_queued:
            case close_phase_type::transport_end_ready:
            case close_phase_type::closed:
                return websocket_liveness_mode::inactive;
        }
        return websocket_liveness_mode::inactive;
    }

    void append_frame(websocket_opcode opcode, std::string_view payload_value, bool rsv1 = false, websocket_payload_storage storage = websocket_payload_storage::copy, websocket_fragment_position position = websocket_fragment_position::whole) {
        const bool masked = role_ == websocket_connection_role::client;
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

    void fail(websocket_close_code code) {
        if (eof_received_) {
            close_phase_ = close_phase_type::transport_end_ready;
            return;
        }
        if (close_phase_ == close_phase_type::open) {
            // Every protocol failure code is a valid Close code, so encoding succeeds.
            const auto payload_value = encode_websocket_close_payload(code, {});
            append_frame(websocket_opcode::close, payload_value->text());
            close_phase_ = close_phase_type::final_output_queued;
            return;
        }
        if (close_phase_ == close_phase_type::local_close_queued) {
            close_phase_ = close_phase_type::final_output_queued;
        } else if (close_phase_ == close_phase_type::awaiting_peer_close) {
            close_phase_ = !out_buffer_.empty() || !borrowed_output_.empty() ? close_phase_type::final_output_queued : close_phase_type::transport_end_ready;
        }
    }

    // Both Close frames have been exchanged once the queued output (which may
    // end with a Close echo) is flushed. A server then ends the transport; a
    // client waits for the server to do so.
    [[nodiscard]] close_phase_type handshake_complete_phase() const noexcept {
        const bool output_queued = !out_buffer_.empty() || !borrowed_output_.empty();
        if (role_ == websocket_connection_role::client) {
            return output_queued ? close_phase_type::handshake_output_queued : close_phase_type::awaiting_peer_eof;
        }
        return output_queued ? close_phase_type::final_output_queued : close_phase_type::transport_end_ready;
    }

    void receive_peer_close() noexcept {
        if (close_phase_ == close_phase_type::local_close_queued || close_phase_ == close_phase_type::awaiting_peer_close) {
            close_phase_ = handshake_complete_phase();
        }
    }

    void record_termination(websocket_termination cause) noexcept {
        if (termination_ == websocket_termination::none) {
            termination_ = cause;
        }
    }

    void finish_at_eof() noexcept {
        if (close_phase_ != close_phase_type::closed) {
            close_phase_ = close_phase_type::transport_end_ready;
        }
        record_termination(websocket_termination::eof);
    }

    void discard_received_message() noexcept {
        inbound_fragments_.reset();
        receive_storage_.clear(reassembly_, 0);
        receive_storage_.clear(inbound_inflated_, 0);
    }

    void release_completed_message() noexcept {
        if (!reassembly_.empty()) {
            receive_storage_.clear(reassembly_, websocket_retained_buffer_bytes);
        }
        if (!inbound_inflated_.empty()) {
            receive_storage_.clear(inbound_inflated_, websocket_retained_buffer_bytes);
        }
    }

    [[nodiscard]] bool retain_fragments(std::span<char>& batch, std::string_view tail = {}) {
        if (!receive_storage_.reserve(reassembly_, reassembly_.size() + batch.size() + tail.size())) {
            return false;
        }
        if (!batch.empty()) {
            reassembly_.append(batch.data(), batch.size());
            batch = {};
        }
        if (!tail.empty()) {
            reassembly_.append(tail);
        }
        return true;
    }

    // The prefix lives either in reassembly_ across polls or in this poll's
    // input window. consume() never moves that window, but the frame reader
    // releases a drained allocation, so spill before it can do so.
    [[nodiscard]] bool collect_fragment(const websocket_frame_view& frame, std::span<char>& batch) {
        const auto bytes = frame.text();
        if (inbound_fragments_ && receive_message_limit_.addition_exceeds(reassembly_.size() + batch.size(), bytes.size())) {
            return false;
        }
        if (!reassembly_.empty() || (!frame.final() && pending_consume_ == input_.size())) {
            return retain_fragments(batch, bytes);
        }
        if (batch.empty()) {
            batch = std::span(input_.data(), pending_consume_).last(bytes.size());
        } else if (!bytes.empty()) {
            // Close the gaps left by frame headers and masks. The source may
            // overlap the destination, but unread frames are always beyond it.
            std::memmove(batch.data() + batch.size(), bytes.data(), bytes.size());
            batch = {batch.data(), batch.size() + bytes.size()};
        }
        return true;
    }

    [[nodiscard]] websocket_event receive_control(const websocket_frame_view& frame) {
        const auto payload = frame.text();
        if (frame.kind() == websocket_frame_kind::ping) {
            // A locally initiated Close still permits a Pong until peer Close.
            if (!eof_received_) {
                append_frame(websocket_opcode::pong, payload);
            }
            return websocket_event::ping(payload);
        }
        if (frame.kind() == websocket_frame_kind::pong) {
            return websocket_event::pong(payload);
        }

        // The frame reader has already validated the Close payload.
        std::optional<websocket_close_code> code;
        if (payload.size() >= 2) {
            code = websocket_close_code(detail::read_websocket_uint16(frame.bytes()));
        }
        const auto reason = payload.size() > 2 ? payload.substr(2) : std::string_view{};
        if (eof_received_) {
            record_termination(close_phase_ == close_phase_type::open ? websocket_termination::peer_close : websocket_termination::local_close);
            close_phase_ = close_phase_type::transport_end_ready;
        } else if (close_phase_ == close_phase_type::open) {
            // Echo only a status valid for our role; otherwise send an empty Close.
            const auto reply = code && can_send_websocket_close_code(role_, code->value()) ? payload : std::string_view{};
            append_frame(websocket_opcode::close, reply);
            close_phase_ = handshake_complete_phase();
            record_termination(websocket_termination::peer_close);
        } else {
            receive_peer_close();
            record_termination(websocket_termination::local_close);
        }
        discard_received_message();
        return websocket_event::close(code, reason);
    }

    [[nodiscard]] bool rollback_compressed_frame(bool first, byte_view history) noexcept {
        http_clear_string_retaining_small(outbound_deflated_, websocket_retained_buffer_bytes);
        if (first && deflate_->restore_compression(history)) {
            return true;
        }
        // The peer has already consumed earlier fragments, or we cannot
        // restore the first frame's context to a known message boundary.
        close_phase_ = close_phase_type::transport_end_ready;
        record_termination(websocket_termination::aborted);
        return false;
    }

    [[nodiscard]] bool try_append_compressed_frame(websocket_opcode opcode, std::string_view payload_value, websocket_fragment_position position, byte_view history = {}) {
        const bool whole = position == websocket_fragment_position::whole;
        const bool first = whole || position == websocket_fragment_position::first;
        try {
            if (deflate_->compress(payload_value, position, outbound_deflated_) && (!whole || outbound_deflated_.size() < payload_value.size())) {
                // The next call reuses the deflate scratch, so the frame owns a copy.
                append_frame(opcode, outbound_deflated_, first, websocket_payload_storage::copy, position);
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

    [[nodiscard]] bool try_append_takeover_frame(websocket_opcode opcode, std::string_view payload_value, websocket_fragment_position position) {
        // Snapshot only at a takeover message boundary, where a whole
        // trial or a failed first-fragment submission can be rolled back.
        std::array<std::byte, websocket_deflate::max_history_bytes> history;
        return try_append_compressed_frame(opcode, payload_value, position, deflate_->save_compression_history(history));
    }

    // The one submission behind both submit_frame() payload forms.
    [[nodiscard]] websocket_frame_submit_status submit_frame(websocket_opcode opcode, std::string_view payload_value, websocket_frame_options options, websocket_payload_storage storage) {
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
        // A whole message is only sent compressed if it shrinks. Inputs of
        // at most four bytes cannot shrink and need no speculative deflate.
        const bool try_deflate = first ? options.compress_ && deflate_.has_value() && (!final || uncompressed_size > 4) : outbound_fragments_->compressed_;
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

    http_io_buffer owned_input_;
    http_io_buffer& input_;
    const std::size_t max_buffered_input_bytes_;
    protocol_byte_limit message_limit_;
    protocol_byte_limit receive_message_limit_;
    // Bytes of the last returned frame, consumed by the next next_event().
    std::size_t pending_consume_{0};
    std::size_t needed_input_bytes_{0};
    // Buffered bytes already examined by the last poll, which needed input.
    std::size_t stalled_input_size_{0};

    http_io_buffer out_buffer_;
    // An unmasked, uncompressed payload that follows out_buffer_ on the wire
    // without being copied into it. Only the newest frame can borrow; queuing
    // more output first appends it to out_buffer_.
    std::string_view borrowed_output_;

    std::string reassembly_;
    detail::websocket_receive_storage receive_storage_;

    std::optional<websocket_deflate> deflate_;
    std::string inbound_inflated_;
    std::string outbound_deflated_;
    std::optional<websocket_outbound_fragments> outbound_fragments_;

    websocket_mask_key_generator mask_key_generator_{nullptr};
    void* mask_key_context_{nullptr};

    std::optional<websocket_inbound_fragments> inbound_fragments_;
    const websocket_connection_role role_;
    close_phase_type close_phase_{close_phase_type::open};
    bool eof_received_{false};
    websocket_termination termination_{websocket_termination::none};
    std::uint64_t bytes_received_{0};
    std::uint64_t bytes_sent_{0};
};

websocket_connection::websocket_connection(websocket_connection_options options) :
    impl_(std::make_unique<impl_type>(nullptr, options)) {}

websocket_connection::websocket_connection(http_io_buffer& input, websocket_connection_options options) :
    impl_(std::make_unique<impl_type>(&input, options)) {}

websocket_connection::~websocket_connection() = default;
websocket_connection::websocket_connection(websocket_connection&&) noexcept = default;
websocket_connection& websocket_connection::operator=(websocket_connection&&) noexcept = default;

websocket_feed_status websocket_connection::feed(std::string_view input) & {
    const auto liveness = impl_->liveness_mode();
    if (liveness == websocket_liveness_mode::inactive) {
        return websocket_feed_status::inactive;
    }
    if (liveness == websocket_liveness_mode::awaiting_peer_eof) {
        // Bytes after the close handshake carry nothing; the client keeps
        // reading only to observe the server's EOF.
        return websocket_feed_status::accepted;
    }
    if (input.size() > impl_->max_buffered_input_bytes_) {
        return websocket_feed_status::backpressured;
    }
    const auto remaining = impl_->max_buffered_input_bytes_ - input.size();
    if (impl_->input_.size() > remaining) {
        if (impl_->pending_input_bytes() > remaining) {
            return websocket_feed_status::backpressured;
        }
        // Only unread bytes count. consume() keeps a previous event's payload
        // valid until append() has copied it, even across compaction.
        impl_->input_.consume(std::exchange(impl_->pending_consume_, 0));
    }
    impl_->input_.append(input);
    return websocket_feed_status::accepted;
}

std::optional<websocket_event> websocket_connection::next_event() & {
    using close_phase_type = impl_type::close_phase_type;
    try {
        impl_->needed_input_bytes_ = 0;
        impl_->stalled_input_size_ = 0;
        if (impl_->close_phase_ == close_phase_type::final_output_queued || impl_->close_phase_ == close_phase_type::transport_end_ready || impl_->close_phase_ == close_phase_type::closed) {
            impl_->discard_received_message();
            return websocket_event::make_transport_end();
        }
        if (impl_->close_phase_ == close_phase_type::handshake_output_queued) {
            // Queued output may still borrow input bytes: drop them once flushed.
            return std::nullopt;
        }
        if (impl_->close_phase_ == close_phase_type::awaiting_peer_eof) {
            impl_->discard_received_message();
            impl_->pending_consume_ = 0;
            impl_->input_.clear_retaining_small(websocket_retained_buffer_bytes);
            return std::nullopt;
        }

        if (!impl_->inbound_fragments_) {
            impl_->release_completed_message();
        }

        const auto protocol_failure_event = [this](websocket_protocol_failure failure) {
            impl_->discard_received_message();
            const websocket_close_code close_code(websocket_protocol_failure_close_code(failure));
            impl_->fail(close_code);
            impl_->record_termination(websocket_failure_termination(failure));
            return websocket_event::protocol_error(close_code);
        };
        const websocket_frame_read_options frame_options{
            .permessage_deflate_ = impl_->deflate_.has_value(),
            .masking_ = impl_->role_ == websocket_connection_role::server ? websocket_frame_masking::masked : websocket_frame_masking::unmasked,
        };
        std::span<char> batch;
        std::size_t missing = 0;
        do {
            const auto read = websocket_try_read_frame(impl_->input_, impl_->pending_consume_, impl_->receive_message_limit_, frame_options);
            if (const auto* need_input = read.get_if<websocket_frame_need_input>()) {
                missing = need_input->missing_bytes();
                break;
            }
            if (const auto* failure = read.get_if<websocket_frame_read_failure>()) {
                return protocol_failure_event(failure->error());
            }

            impl_->bytes_received_ = saturating_add<std::uint64_t>(impl_->bytes_received_, impl_->pending_consume_);
            const auto& frame = *read.get_if<websocket_frame_view>();
            if (is_websocket_control_frame_kind(frame.kind())) {
                if (!batch.empty() && frame.kind() != websocket_frame_kind::close && !impl_->retain_fragments(batch)) {
                    return protocol_failure_event(websocket_protocol_failure::message_too_large);
                }
                return impl_->receive_control(frame);
            }

            const bool continuation = frame.kind() == websocket_frame_kind::continuation;
            if (continuation != impl_->inbound_fragments_.has_value()) {
                return protocol_failure_event(websocket_protocol_failure::protocol_error);
            }
            const auto message = continuation ? *impl_->inbound_fragments_ : websocket_inbound_fragments{static_cast<websocket_opcode>(frame.kind()), frame.compressed()};
            auto payload = frame.text();
            if (continuation || !frame.final()) {
                if (!impl_->collect_fragment(frame, batch)) {
                    return protocol_failure_event(websocket_protocol_failure::message_too_large);
                }
                if (!frame.final()) {
                    if (!continuation) {
                        impl_->inbound_fragments_ = message;
                    }
                    continue;
                }
                payload = batch.empty() ? std::string_view(impl_->reassembly_) : std::string_view(batch.data(), batch.size());
                batch = {};
                impl_->inbound_fragments_.reset();
            }
            if (message.compressed_) {
                // The frame reader accepts RSV1 only after deflate negotiation.
                const auto inflate_result = impl_->deflate_->decompress(payload, impl_->inbound_inflated_, impl_->receive_message_limit_, impl_->receive_storage_);
                if (inflate_result == websocket_inflate_status::too_large) {
                    return protocol_failure_event(websocket_protocol_failure::message_too_large);
                }
                if (inflate_result != websocket_inflate_status::ok) {
                    return protocol_failure_event(websocket_protocol_failure::protocol_error);
                }
                if (!impl_->reassembly_.empty()) {
                    impl_->receive_storage_.clear(impl_->reassembly_, websocket_retained_buffer_bytes);
                }
                payload = impl_->inbound_inflated_;
            }
            if (message.opcode_ == websocket_opcode::text && !is_valid_utf8(payload)) {
                return protocol_failure_event(websocket_protocol_failure::invalid_payload_data);
            }
            if (impl_->close_phase_ != close_phase_type::open) {
                impl_->release_completed_message();
                continue;
            }
            return websocket_event::message(message.opcode_, payload);
        } while (impl_->pending_input_bytes() != 0);

        // A drained fragment needs no further header parse. A partial next
        // frame, on the other hand, still pins the current input window.
        consume_websocket_read_frame(impl_->input_, impl_->pending_consume_);
        if (impl_->eof_received_) {
            impl_->finish_at_eof();
            impl_->discard_received_message();
            return websocket_event::make_transport_end();
        }
        if (!batch.empty() && !impl_->retain_fragments(batch)) {
            return protocol_failure_event(websocket_protocol_failure::message_too_large);
        }
        impl_->stalled_input_size_ = impl_->input_.size();
        impl_->needed_input_bytes_ = missing;
        return std::nullopt;
    } catch (...) {
        // Frame reading unmasks in place and advances the input cursor. If any
        // later assembler/deflate/output operation fails, retrying that frame is
        // no longer well-defined. The transport has not ended yet, so the plan
        // and abort() must still tell the driver to end it, as after EOF.
        impl_->discard_received_message();
        if (impl_->close_phase_ != close_phase_type::closed) {
            impl_->close_phase_ = close_phase_type::transport_end_ready;
        }
        impl_->record_termination(websocket_termination::aborted);
        throw;
    }
}

std::size_t websocket_connection::needed_input_bytes() const noexcept {
    return impl_->needed_input_bytes_;
}

bool websocket_connection::message_pending() const noexcept {
    return impl_->can_read_frames() &&
        (impl_->inbound_fragments_.has_value() || impl_->pending_input_bytes() != 0);
}

websocket_output_plan websocket_connection::output_plan() const& noexcept {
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

websocket_output_consume_status websocket_connection::consume_output(std::size_t bytes_value) noexcept {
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

void websocket_connection::commit_transport_end() noexcept {
    if (impl_->close_phase_ == impl_type::close_phase_type::transport_end_ready) {
        impl_->close_phase_ = impl_type::close_phase_type::closed;
    }
}

void websocket_connection::notify_transport_eof() noexcept {
    if (impl_->eof_received_) {
        return;
    }
    impl_->eof_received_ = true;
    // A transport read can deliver final bytes before the driver polls them.
    // Give those frames, including a normal Close, precedence over EOF.
    if (!impl_->can_read_frames() || impl_->pending_input_bytes() <= impl_->stalled_input_size_) {
        impl_->finish_at_eof();
    }
}

websocket_abort_disposition websocket_connection::abort(websocket_termination cause) noexcept {
    if (impl_->eof_received_) {
        impl_->record_termination(websocket_termination::eof);
    }
    impl_->record_termination(cause == websocket_termination::none ? websocket_termination::aborted : cause);
    if (impl_->close_phase_ == impl_type::close_phase_type::closed) {
        return websocket_abort_disposition::no_transport_action;
    }
    impl_->close_phase_ = impl_type::close_phase_type::closed;
    return websocket_abort_disposition::abort_transport;
}

websocket_liveness_mode websocket_connection::liveness_mode() const noexcept {
    return impl_->liveness_mode();
}

websocket_termination websocket_connection::termination() const noexcept {
    return impl_->termination_;
}

std::uint64_t websocket_connection::bytes_received() const noexcept {
    return impl_->bytes_received_;
}

std::uint64_t websocket_connection::bytes_sent() const noexcept {
    return impl_->bytes_sent_;
}

websocket_frame_submit_status websocket_connection::submit_frame(websocket_opcode opcode, std::string_view payload_value, websocket_frame_options options) {
    return impl_->submit_frame(opcode, payload_value, options, websocket_payload_storage::copy);
}

websocket_frame_submit_status websocket_connection::submit_frame(websocket_opcode opcode, websocket_borrowed_payload payload_value, websocket_frame_options options) {
    return impl_->submit_frame(opcode, payload_value.text(), options, websocket_payload_storage::borrow);
}

websocket_close_submit_status websocket_connection::submit_close(websocket_close_code code, std::string_view reason) {
    using close_phase_type = impl_type::close_phase_type;
    if (impl_->close_phase_ == close_phase_type::closed) {
        return websocket_close_submit_status::closed;
    }
    if (impl_->close_phase_ != close_phase_type::open || impl_->eof_received_) {
        return websocket_close_submit_status::already_closing;
    }
    if (!can_send_websocket_close_code(impl_->role_, code.value())) {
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
