#include "ruvia/websocket_protocol.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>

#include "ruvia/decimal_text.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/utf8.h"
#include "ruvia/websocket_frame.h"
#include "websocket_deflate.h"
#include "websocket_protocol_impl.h"

namespace ruvia {

websocket_protocol::impl_type::impl_type(http_io_buffer* input, const websocket_protocol_options& options) :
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

void websocket_protocol::impl_type::initialize_codecs(const websocket_protocol_options& options) {
    using detail::websocket_deflate;
    const auto& compression = options.compression_;
    if (max_buffered_input_bytes_ == 0) {
        throw std::invalid_argument("WebSocket input buffer limit must be greater than zero");
    }
    if (role_ != websocket_protocol_role::server && role_ != websocket_protocol_role::client) {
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
    if (role_ == websocket_protocol_role::client && mask_key_generator_ == nullptr) {
        throw std::invalid_argument("WebSocket client connection requires a mask key generator");
    }
    validate_websocket_zlib_options(options.deflater_);
    if (compression.enabled_) {
        const bool local_is_server = role_ == websocket_protocol_role::server;
        deflate_.emplace(websocket_deflate::options{
            .shared_ = options.shared_deflate_,
            .deflater_ = options.deflater_,
            .send_ = local_is_server ? server : client,
            .receive_ = local_is_server ? client : server,
        });
    }
}

void websocket_protocol::impl_type::fail(websocket_close_code code) {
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

bool websocket_protocol::impl_type::retain_fragments(std::span<char>& batch, std::string_view tail) {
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
bool websocket_protocol::impl_type::collect_fragment(const websocket_frame_view& frame, std::span<char>& batch) {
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

websocket_event websocket_protocol::impl_type::receive_control(const websocket_frame_view& frame) {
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
        const auto reply = code && detail::can_send_websocket_close_code(role_, code->value()) ? payload : std::string_view{};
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

websocket_protocol::websocket_protocol(websocket_protocol_options options) :
    impl_(std::make_unique<impl_type>(nullptr, options)) {}

websocket_protocol::websocket_protocol(http_io_buffer& input, websocket_protocol_options options) :
    impl_(std::make_unique<impl_type>(&input, options)) {}

websocket_protocol::~websocket_protocol() = default;
websocket_protocol::websocket_protocol(websocket_protocol&&) noexcept = default;
websocket_protocol& websocket_protocol::operator=(websocket_protocol&&) noexcept = default;

websocket_feed_status websocket_protocol::feed(std::string_view input) & {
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

std::optional<websocket_event> websocket_protocol::next_event() & {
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
            impl_->record_termination(detail::websocket_failure_termination(failure));
            return websocket_event::protocol_error(close_code);
        };
        const websocket_frame_read_options frame_options{
            .permessage_deflate_ = impl_->deflate_.has_value(),
            .masking_ = impl_->role_ == websocket_protocol_role::server ? websocket_frame_masking::masked : websocket_frame_masking::unmasked,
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
            const auto message = continuation ? *impl_->inbound_fragments_ : detail::websocket_inbound_fragments{static_cast<websocket_opcode>(frame.kind()), frame.compressed()};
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

std::size_t websocket_protocol::needed_input_bytes() const noexcept {
    return impl_->needed_input_bytes_;
}

bool websocket_protocol::message_pending() const noexcept {
    return impl_->can_read_frames() &&
        (impl_->inbound_fragments_.has_value() || impl_->pending_input_bytes() != 0);
}

void websocket_protocol::notify_transport_eof() noexcept {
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

websocket_abort_disposition websocket_protocol::abort(websocket_termination cause) noexcept {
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

websocket_liveness_mode websocket_protocol::liveness_mode() const noexcept {
    return impl_->liveness_mode();
}

websocket_termination websocket_protocol::termination() const noexcept {
    return impl_->termination_;
}

std::uint64_t websocket_protocol::bytes_received() const noexcept {
    return impl_->bytes_received_;
}

std::uint64_t websocket_protocol::bytes_sent() const noexcept {
    return impl_->bytes_sent_;
}

}  // namespace ruvia
