#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "ruvia/byte_view.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/http_protocol.h"
#include "ruvia/utf8.h"
#include "ruvia/websocket_frame.h"
#include "ruvia/websocket_protocol.h"
#include "websocket_deflate.h"

namespace ruvia::detail {

enum class websocket_payload_storage : std::uint8_t {
    copy,
    borrow,
};

// RFC 6455 §7.4.1 uses 1010 only for a client reporting an extension that
// was not negotiated; a server can fail the opening handshake instead.
[[nodiscard]] constexpr bool can_send_websocket_close_code(websocket_protocol_role role, std::uint16_t code) noexcept {
    return role != websocket_protocol_role::server || code != 1010;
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
            index = advance_ascii_utf8(fragment, index, fragment.size());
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

}  // namespace ruvia::detail

namespace ruvia {

class websocket_protocol::impl_type final {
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
    impl_type(http_io_buffer* input, const websocket_protocol_options& options);

    void initialize_codecs(const websocket_protocol_options& options);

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

    void append_frame(websocket_opcode opcode, std::string_view payload_value, bool rsv1 = false, detail::websocket_payload_storage storage = detail::websocket_payload_storage::copy, detail::websocket_fragment_position position = detail::websocket_fragment_position::whole);
    void fail(websocket_close_code code);

    // Both Close frames have been exchanged once the queued output (which may
    // end with a Close echo) is flushed. A server then ends the transport; a
    // client waits for the server to do so.
    [[nodiscard]] close_phase_type handshake_complete_phase() const noexcept {
        const bool output_queued = !out_buffer_.empty() || !borrowed_output_.empty();
        if (role_ == websocket_protocol_role::client) {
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

    [[nodiscard]] bool retain_fragments(std::span<char>& batch, std::string_view tail = {});
    [[nodiscard]] bool collect_fragment(const websocket_frame_view& frame, std::span<char>& batch);
    [[nodiscard]] websocket_event receive_control(const websocket_frame_view& frame);

    [[nodiscard]] bool rollback_compressed_frame(bool first, byte_view history) noexcept;
    [[nodiscard]] bool try_append_compressed_frame(websocket_opcode opcode, std::string_view payload_value, detail::websocket_fragment_position position, byte_view history = {});
    [[nodiscard]] bool try_append_takeover_frame(websocket_opcode opcode, std::string_view payload_value, detail::websocket_fragment_position position);
    [[nodiscard]] websocket_frame_submit_status submit_frame(websocket_opcode opcode, std::string_view payload_value, websocket_frame_options options, detail::websocket_payload_storage storage);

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

    std::optional<detail::websocket_deflate> deflate_;
    std::string inbound_inflated_;
    std::string outbound_deflated_;
    std::optional<detail::websocket_outbound_fragments> outbound_fragments_;

    websocket_mask_key_generator mask_key_generator_{nullptr};
    void* mask_key_context_{nullptr};

    std::optional<detail::websocket_inbound_fragments> inbound_fragments_;
    const websocket_protocol_role role_;
    close_phase_type close_phase_{close_phase_type::open};
    bool eof_received_{false};
    websocket_termination termination_{websocket_termination::none};
    std::uint64_t bytes_received_{0};
    std::uint64_t bytes_sent_{0};
};

}  // namespace ruvia
