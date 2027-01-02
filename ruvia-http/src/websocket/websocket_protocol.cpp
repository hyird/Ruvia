#include "ruvia/websocket_protocol.h"

#include <algorithm>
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

#include "fields/http_field_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/http_protocol.h"
#include "ruvia/utf8.h"
#include "ruvia/websocket_frame.h"
#include "websocket/websocket_close.h"
#include "websocket/websocket_deflate.h"

namespace ruvia::detail {
namespace {

enum class websocket_payload_storage : std::uint8_t {
    copy,
    borrow,
};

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

class websocket_utf8_fragments final {
public:
    [[nodiscard]] bool append(std::string_view fragment) noexcept {
        std::size_t index = 0;
        if (pending_size_ != 0) {
            const auto length = pending_size_ + missing_bytes();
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
            if (index + sequence.length_ != fragment.size() || lead < 0xC2 || lead > 0xF4) {
                return false;
            }
            for (; index < fragment.size(); ++index) {
                pending_[pending_size_++] = fragment[index];
            }
        }
        return true;
    }

    [[nodiscard]] std::size_t missing_bytes() const noexcept {
        if (pending_size_ == 0) {
            return 0;
        }
        const auto lead = static_cast<unsigned char>(pending_[0]);
        return (lead >= 0xF0 ? 4U : (lead >= 0xE0 ? 3U : 2U)) - pending_size_;
    }

private:
    std::array<char, 4> pending_{};
    std::uint8_t pending_size_{0};
};

struct websocket_fragments final {
    websocket_opcode opcode_;
    bool compressed_;
    websocket_utf8_fragments utf8_{};
    std::size_t size_{0};
};

}  // namespace
}  // namespace ruvia::detail

namespace ruvia {

class websocket_protocol::impl_type final {
public:
    enum class close_phase_type : std::uint8_t {
        open,
        local_close_queued,
        awaiting_peer_close,
        final_output_queued,
        handshake_output_queued,
        awaiting_peer_eof,
        transport_end_ready,
        closed,
    };

    [[nodiscard]] static std::size_t resolve_max_buffered_input_bytes(const websocket_protocol_options& options) noexcept {
        if (options.max_buffered_input_bytes_.has_value()) {
            return options.max_buffered_input_bytes_->value();
        }
        // Even between tiny data fragments, a complete control frame must fit
        // before next_event() can consume it (RFC 6455 §§5.4–5.5).
        const auto base = options.receive_message_limit_.maximum().value_or(default_max_websocket_message_bytes);
        return saturating_add((std::max)(base, std::size_t{125}), websocket_max_frame_header_bytes + websocket_mask_key{}.size());
    }

    impl_type(http_io_buffer* input, const websocket_protocol_options& options) :
        input_(input != nullptr ? *input : owned_input_),
        max_buffered_input_bytes_(resolve_max_buffered_input_bytes(options)),
        message_limit_(options.send_message_limit_),
        receive_message_limit_(options.receive_message_limit_),
        receive_storage_(options.receive_storage_),
        mask_key_generator_(options.mask_key_generator_),
        mask_key_context_(options.mask_key_context_),
        role_(options.role_) {
        using detail::websocket_deflate;
        const auto& compression = options.compression_;
        if (role_ != websocket_protocol_role::server && role_ != websocket_protocol_role::client) {
            throw std::invalid_argument("invalid WebSocket connection role");
        }
        if (!websocket_deflate::valid_windows(compression)) {
            throw std::invalid_argument("invalid WebSocket compression window");
        }
        if (role_ == websocket_protocol_role::client && mask_key_generator_ == nullptr) {
            throw std::invalid_argument("WebSocket client connection requires a mask key generator");
        }
        validate_websocket_zlib_options(options.deflater_);
        if (compression.enabled_) {
            const websocket_deflate::direction_options server{
                .context_takeover_ = !compression.server_no_context_takeover_,
                .window_bits_ = compression.server_max_window_bits_.value_or(websocket_deflate::max_window_bits),
            };
            const websocket_deflate::direction_options client{
                .context_takeover_ = !compression.client_no_context_takeover_,
                .window_bits_ = compression.client_max_window_bits_.value_or(websocket_deflate::max_window_bits),
            };
            const bool local_is_server = role_ == websocket_protocol_role::server;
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

    [[nodiscard]] close_phase_type handshake_complete_phase() const noexcept {
        const bool output_queued = required_output_bytes_ != 0;
        if (role_ == websocket_protocol_role::client && !eof_received_) {
            return output_queued ? close_phase_type::handshake_output_queued : close_phase_type::awaiting_peer_eof;
        }
        return output_queued ? close_phase_type::final_output_queued : close_phase_type::transport_end_ready;
    }

    void record_termination(websocket_termination cause) noexcept {
        if (termination_ == websocket_termination::none) {
            termination_ = cause;
        }
    }

    void finish_at_eof() noexcept {
        // A read half-close still allows us to finish a Close or a required
        // Pong (RFC 6455 §§5.5.1–2, 7.1.2, 7.1.7; RFC 8441 §5).
        if (close_phase_ != close_phase_type::closed && close_phase_ != close_phase_type::transport_end_ready) {
            close_phase_ = required_output_bytes_ != 0 ? close_phase_type::final_output_queued : close_phase_type::transport_end_ready;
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

    void append_frame(websocket_opcode opcode, std::string_view payload_value, bool rsv1 = false, detail::websocket_payload_storage storage = detail::websocket_payload_storage::copy, detail::websocket_fragment_position position = detail::websocket_fragment_position::whole) {
        using detail::websocket_fragment_position;
        using detail::websocket_payload_storage;
        const bool masked = role_ == websocket_protocol_role::client;
        const auto queued = out_buffer_.view();
        auto offset = std::string_view::npos;
        if (!payload_value.empty() && detail::address_within_range(payload_value.data(), queued.data(), queued.size())) {
            offset = static_cast<std::size_t>(payload_value.data() - queued.data());
        }
        websocket_mask_key mask{};
        if (masked && !mask_key_generator_(mask_key_context_, mask)) {
            throw std::runtime_error("failed to generate WebSocket client mask key");
        }
        // A previous output plan can retire on acknowledgement; event views
        // can retire even earlier, on the next feed() or next_event().
        const bool borrow = !masked && storage == websocket_payload_storage::borrow && offset == std::string_view::npos &&
            !detail::http_text_overlaps(payload_value, borrowed_output_) && !detail::http_text_overlaps(payload_value, input_.view()) &&
            !detail::http_text_overlaps(payload_value, reassembly_) && !detail::http_text_overlaps(payload_value, inbound_inflated_);
        const bool continuation = position == websocket_fragment_position::middle || position == websocket_fragment_position::last;
        const websocket_frame_header_options options{
            .final_ = position == websocket_fragment_position::whole || position == websocket_fragment_position::last,
            .rsv1_ = rsv1,
            .masking_ = masked ? websocket_frame_masking::masked : websocket_frame_masking::unmasked,
        };
        websocket_frame_header_bytes header{};
        const auto header_size = encode_websocket_frame_header(header, continuation ? std::uint8_t{0} : static_cast<std::uint8_t>(opcode), payload_value.size(), options);
        if (header_size == 0) {
            throw std::invalid_argument("invalid WebSocket output frame");
        }
        const auto copied_size = borrow ? 0 : payload_value.size();
        auto additional_size = header_size + (masked ? mask.size() : 0);
        for (const auto size : {borrowed_output_.size(), copied_size}) {
            if (size > (std::numeric_limits<std::size_t>::max)() - additional_size) {
                throw std::length_error("WebSocket output frame size overflow");
            }
            additional_size += size;
        }
        auto* cursor = out_buffer_.prepare_bytes(additional_size).data();
        // prepare_bytes may compact or relocate the readable prefix.
        if (offset != std::string_view::npos) {
            payload_value = {out_buffer_.data() + offset, copied_size};
        }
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
            std::memcpy(cursor, payload_value.data(), copied_size);
        }
        out_buffer_.commit(additional_size);
        borrowed_output_ = borrow ? payload_value : std::string_view{};
    }

    void append_required_control(websocket_opcode opcode, std::string_view payload) {
        append_frame(opcode, payload);
        // The control frame and everything ahead of it are now owned.
        // Later application frames need not be flushed on an abnormal EOF.
        required_output_bytes_ = out_buffer_.size();
    }

    [[nodiscard]] websocket_event fail(websocket_protocol_failure failure) {
        discard_received_message();
        const websocket_close_code code(websocket_protocol_failure_close_code(failure));
        if (close_phase_ == close_phase_type::open) {
            const auto payload_value = encode_websocket_close_payload(code, {});
            append_required_control(websocket_opcode::close, payload_value->text());
        }
        close_phase_ = required_output_bytes_ != 0 ? close_phase_type::final_output_queued : close_phase_type::transport_end_ready;
        record_termination(detail::websocket_failure_termination(failure));
        return websocket_event::protocol_error(code);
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

    [[nodiscard]] bool collect_fragment(const websocket_frame_view& frame, std::span<char>& batch) {
        const auto bytes = frame.text();
        // Keep intermediate fragments in this input batch even when an earlier
        // read supplied a prefix. A following Close or EOF can discard them;
        // a Ping must be answered before charging for retention across polls.
        if (frame.final() ? !reassembly_.empty() : pending_consume_ == input_.size()) {
            return retain_fragments(batch, bytes);
        }
        if (batch.empty()) {
            batch = std::span(input_.data(), pending_consume_).last(bytes.size());
        } else if (!bytes.empty()) {
            std::memmove(batch.data() + batch.size(), bytes.data(), bytes.size());
            batch = {batch.data(), batch.size() + bytes.size()};
        }
        return true;
    }

    [[nodiscard]] websocket_event receive_control(const websocket_frame_view& frame) {
        const auto payload = frame.text();
        if (frame.kind() == websocket_frame_kind::ping) {
            append_required_control(websocket_opcode::pong, payload);
            return websocket_event::ping(payload);
        }
        if (frame.kind() == websocket_frame_kind::pong) {
            return websocket_event::pong(payload);
        }
        std::optional<websocket_close_code> code;
        if (payload.size() >= 2) {
            code = websocket_close_code(detail::read_websocket_uint16(frame.bytes()));
        }
        const auto reason = payload.size() > 2 ? payload.substr(2) : std::string_view{};
        const bool peer_initiated = close_phase_ == close_phase_type::open;
        if (peer_initiated) {
            const auto reply = code && detail::can_send_websocket_close_code(role_, code->value()) ? payload : std::string_view{};
            append_required_control(websocket_opcode::close, reply);
        }
        close_phase_ = handshake_complete_phase();
        record_termination(peer_initiated ? websocket_termination::peer_close : websocket_termination::local_close);
        discard_received_message();
        return websocket_event::close(code, reason);
    }

    [[nodiscard]] bool rollback_compressed_frame(bool first, byte_view history) noexcept {
        http_clear_string_retaining_small(outbound_deflated_, websocket_retained_buffer_bytes);
        if (first && deflate_->reset_deflater(history)) {
            return true;
        }
        close_phase_ = close_phase_type::transport_end_ready;
        record_termination(websocket_termination::aborted);
        return false;
    }

    [[nodiscard]] bool try_append_compressed_frame(websocket_opcode opcode, std::string_view payload_value, detail::websocket_fragment_position position, byte_view history = {}) {
        using detail::websocket_deflate;
        using detail::websocket_fragment_position;
        using detail::websocket_payload_storage;
        const bool first = position == websocket_fragment_position::whole || position == websocket_fragment_position::first;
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

    [[nodiscard]] websocket_frame_submit_status submit_frame(websocket_opcode opcode, std::string_view payload_value, websocket_frame_options options, detail::websocket_payload_storage storage) {
        using detail::websocket_deflate;
        using detail::websocket_fragment_position;
        using detail::websocket_fragments;
        using detail::websocket_utf8_fragments;
        if (close_phase_ != close_phase_type::open || eof_received_) {
            return websocket_frame_submit_status::not_open;
        }
        if (opcode == websocket_opcode::ping || opcode == websocket_opcode::pong) {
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
        if (opcode == websocket_opcode::text) {
            if (!utf8.append(payload_value)) {
                return websocket_frame_submit_status::invalid_text_payload;
            }
            // A split scalar must still fit in the message. Reject before
            // committing a fragment that no valid continuation can finish.
            if (const auto missing = utf8.missing_bytes(); missing != 0) {
                if (final) {
                    return websocket_frame_submit_status::invalid_text_payload;
                }
                if (message_limit_.addition_exceeds(sent + uncompressed_size, missing)) {
                    return websocket_frame_submit_status::message_too_large;
                }
            }
        }
        const auto position = first ? (final ? websocket_fragment_position::whole : websocket_fragment_position::first) : (final ? websocket_fragment_position::last : websocket_fragment_position::middle);
        const bool try_deflate = first ? options.compress_ && deflate_ && (!final || deflate_->can_shrink(uncompressed_size)) : outbound_fragments_->compressed_;
        bool compressed = false;
        if (try_deflate) {
            if (first && deflate_->has_compression_history()) {
                std::array<std::byte, websocket_deflate::max_history_bytes> history;
                compressed = try_append_compressed_frame(opcode, payload_value, position, deflate_->save_compression_history(history));
            } else {
                compressed = try_append_compressed_frame(opcode, payload_value, position);
            }
        }
        if (!compressed) {
            append_frame(opcode, payload_value, false, storage, position);
        }
        if (final) {
            outbound_fragments_.reset();
        } else if (first) {
            outbound_fragments_.emplace(websocket_fragments{.opcode_ = opcode, .compressed_ = compressed, .utf8_ = utf8, .size_ = uncompressed_size});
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
    std::size_t pending_consume_{0};
    std::size_t eof_batch_size_{0};
    std::size_t needed_input_bytes_{0};
    std::size_t stalled_input_size_{0};
    http_io_buffer out_buffer_;
    std::size_t required_output_bytes_{0};
    std::string_view borrowed_output_;
    detail::websocket_receive_storage receive_storage_;
    std::string reassembly_;
    std::optional<detail::websocket_deflate> deflate_;
    std::string inbound_inflated_;
    std::string outbound_deflated_;
    std::optional<detail::websocket_fragments> outbound_fragments_;
    websocket_mask_key_generator mask_key_generator_{nullptr};
    void* mask_key_context_{nullptr};
    std::optional<detail::websocket_fragments> inbound_fragments_;
    const websocket_protocol_role role_;
    close_phase_type close_phase_{close_phase_type::open};
    bool eof_received_{false};
    websocket_termination termination_{websocket_termination::none};
    std::uint64_t bytes_received_{0};
    std::uint64_t bytes_sent_{0};
};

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
        if (impl_->eof_batch_size_ == 0) {
            consume_websocket_read_frame(impl_->input_, impl_->pending_consume_);
        }
        auto batch = std::span(impl_->input_.data(), std::exchange(impl_->eof_batch_size_, 0));
        std::size_t missing = 0;
        do {
            const websocket_frame_read_options frame_options{
                .permessage_deflate_ = impl_->deflate_.has_value(),
                .masking_ = impl_->role_ == websocket_protocol_role::server ? websocket_frame_masking::masked : websocket_frame_masking::unmasked,
                .next_data_frame_ = impl_->inbound_fragments_ ? websocket_next_data_frame::continuation : websocket_next_data_frame::first,
                .prior_payload_bytes_ = impl_->inbound_fragments_ ? impl_->inbound_fragments_->size_ : 0,
                .pending_utf8_bytes_ = impl_->inbound_fragments_ ? impl_->inbound_fragments_->utf8_.missing_bytes() : 0,
                .max_frame_bytes_ = &impl_->input_ == &impl_->owned_input_ ? impl_->max_buffered_input_bytes_ : (std::numeric_limits<std::size_t>::max)(),
            };
            const auto input = std::span(impl_->input_.data(), impl_->input_.size()).subspan(impl_->pending_consume_);
            const auto read = detail::read_websocket_frame(input, impl_->receive_message_limit_, frame_options);
            if (const auto* need_input = read.get_if<websocket_frame_need_input>()) {
                missing = need_input->missing_bytes();
                break;
            }
            if (const auto* failure = read.get_if<websocket_frame_read_failure>()) {
                return impl_->fail(failure->error());
            }
            impl_->pending_consume_ += read.consumed_bytes();
            impl_->bytes_received_ = saturating_add<std::uint64_t>(impl_->bytes_received_, read.consumed_bytes());
            const auto& frame = *read.get_if<websocket_frame_view>();
            const bool at_eof = impl_->eof_received_ && impl_->pending_input_bytes() == 0;
            if (is_websocket_control_frame_kind(frame.kind())) {
                // A received Ping already requires a Pong, even if saving the
                // interrupted message then fails (RFC 6455 §§5.4, 5.5.2).
                auto event = impl_->receive_control(frame);
                if (!batch.empty() && !at_eof && frame.kind() != websocket_frame_kind::close) {
                    if (impl_->eof_received_) {
                        // No more input can arrive. Keep the fragments in the
                        // readable prefix across control events, without charging
                        // reassembly for a message that may end in Close or EOF.
                        const auto prefix = static_cast<std::size_t>(batch.data() - impl_->input_.data());
                        impl_->input_.consume(prefix);
                        impl_->pending_consume_ -= prefix;
                        impl_->eof_batch_size_ = batch.size();
                    } else if (!impl_->retain_fragments(batch)) {
                        return impl_->fail(websocket_protocol_failure::message_too_large);
                    }
                }
                return event;
            }
            const bool continuation = frame.kind() == websocket_frame_kind::continuation;
            auto message = continuation ? *impl_->inbound_fragments_ : detail::websocket_fragments{static_cast<websocket_opcode>(frame.kind()), frame.compressed()};
            auto payload = frame.text();
            const bool fragmented = continuation || !frame.final();
            if (fragmented) {
                message.size_ += payload.size();
                // A partial UTF-8 sequence may span fragments, but an invalid
                // prefix must fail before any intervening control frame
                // (RFC 6455 §§5.6, 7.1.7, 8.1). Compressed text is checked after inflate.
                if (!message.compressed_ && message.opcode_ == websocket_opcode::text) {
                    if (!message.utf8_.append(payload)) {
                        return impl_->fail(websocket_protocol_failure::invalid_payload_data);
                    }
                    // A legal prefix still sets a lower bound on the reassembled
                    // size. Do not wait for a continuation that cannot fit.
                    if (const auto needed = message.utf8_.missing_bytes(); needed != 0) {
                        if (frame.final()) {
                            return impl_->fail(websocket_protocol_failure::invalid_payload_data);
                        }
                        if (impl_->receive_message_limit_.addition_exceeds(message.size_, needed)) {
                            return impl_->fail(websocket_protocol_failure::message_too_large);
                        }
                    }
                }
                // No continuation can arrive after EOF. Do not charge storage
                // for a partial message that must be discarded (§7.1.5).
                if (!frame.final() && at_eof) {
                    break;
                }
                // After local Close, uncompressed data needs only the length
                // and UTF-8 state. Retaining a discarded message could exhaust
                // the budget before the peer's Ping or Close (RFC 6455 §5.5).
                const bool collect = impl_->close_phase_ == close_phase_type::open || message.compressed_;
                if (collect && !impl_->collect_fragment(frame, batch)) {
                    return impl_->fail(websocket_protocol_failure::message_too_large);
                }
                if (!frame.final()) {
                    impl_->inbound_fragments_ = message;
                    continue;
                }
                impl_->inbound_fragments_.reset();
                if (!collect) {
                    continue;
                }
                payload = batch.empty() ? std::string_view(impl_->reassembly_) : std::string_view(batch.data(), batch.size());
                batch = {};
            }
            if (message.compressed_) {
                const auto inflate_result = impl_->deflate_->decompress(payload, impl_->inbound_inflated_, impl_->receive_message_limit_, impl_->receive_storage_);
                if (inflate_result == websocket_inflate_status::too_large) {
                    return impl_->fail(websocket_protocol_failure::message_too_large);
                }
                if (inflate_result != websocket_inflate_status::ok) {
                    return impl_->fail(websocket_protocol_failure::protocol_error);
                }
                if (!impl_->reassembly_.empty()) {
                    impl_->receive_storage_.clear(impl_->reassembly_, websocket_retained_buffer_bytes);
                }
                payload = impl_->inbound_inflated_;
            }
            if (message.opcode_ == websocket_opcode::text && (!fragmented || message.compressed_) && !is_valid_utf8(payload)) {
                return impl_->fail(websocket_protocol_failure::invalid_payload_data);
            }
            if (impl_->close_phase_ != close_phase_type::open) {
                impl_->release_completed_message();
                continue;
            }
            return websocket_event::message(message.opcode_, payload);
        } while (impl_->pending_input_bytes() != 0);

        consume_websocket_read_frame(impl_->input_, impl_->pending_consume_);
        if (impl_->eof_received_) {
            impl_->finish_at_eof();
            impl_->discard_received_message();
            return websocket_event::make_transport_end();
        }
        if (!batch.empty() && !impl_->retain_fragments(batch)) {
            return impl_->fail(websocket_protocol_failure::message_too_large);
        }
        impl_->stalled_input_size_ = impl_->input_.size();
        impl_->needed_input_bytes_ = missing;
        return std::nullopt;
    } catch (...) {
        impl_->discard_received_message();
        if (impl_->close_phase_ != close_phase_type::closed) {
            impl_->close_phase_ = close_phase_type::transport_end_ready;
        }
        impl_->record_termination(websocket_termination::aborted);
        throw;
    }
}

std::size_t websocket_protocol::needed_input_bytes() const noexcept {
    if (impl_->needed_input_bytes_ == 0 || impl_->eof_received_ || !impl_->can_read_frames()) {
        return 0;
    }
    // Either feed() or the owner of a borrowed input buffer can append
    // bytes since the last incomplete frame was inspected.
    const auto frame_size = impl_->stalled_input_size_ + impl_->needed_input_bytes_;
    const auto available = impl_->pending_input_bytes();
    return available < frame_size ? frame_size - available : 0;
}

bool websocket_protocol::message_pending() const noexcept {
    return impl_->can_read_frames() && (impl_->inbound_fragments_.has_value() || impl_->pending_input_bytes() != 0);
}

void websocket_protocol::notify_transport_eof() noexcept {
    if (impl_->eof_received_) {
        return;
    }
    impl_->eof_received_ = true;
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

websocket_output_plan websocket_protocol::output_plan() const& noexcept {
    using close_phase_type = impl_type::close_phase_type;
    if (impl_->close_phase_ == close_phase_type::transport_end_ready || impl_->close_phase_ == close_phase_type::closed) {
        return websocket_output_plan({}, {}, impl_->close_phase_ == close_phase_type::transport_end_ready ? websocket_transport_disposition::end_transport : websocket_transport_disposition::keep_open);
    }
    const auto bytes_value = impl_->out_buffer_.view();
    if (impl_->close_phase_ == close_phase_type::final_output_queued) {
        return websocket_output_plan(bytes_value.substr(0, impl_->required_output_bytes_), {}, websocket_transport_disposition::end_transport);
    }
    return websocket_output_plan(bytes_value, impl_->borrowed_output_, websocket_transport_disposition::keep_open);
}

websocket_output_consume_status websocket_protocol::consume_output(std::size_t bytes_value) noexcept {
    using close_phase_type = impl_type::close_phase_type;
    const bool terminal = impl_->close_phase_ == close_phase_type::transport_end_ready || impl_->close_phase_ == close_phase_type::closed;
    if (bytes_value == 0 && terminal) {
        return websocket_output_consume_status::drained;
    }
    const auto owned = impl_->out_buffer_.size();
    if (bytes_value > owned && bytes_value - owned > impl_->borrowed_output_.size()) {
        return websocket_output_consume_status::out_of_range;
    }
    impl_->bytes_sent_ = saturating_add<std::uint64_t>(impl_->bytes_sent_, bytes_value);
    impl_->required_output_bytes_ -= (std::min)(bytes_value, impl_->required_output_bytes_);
    if (impl_->close_phase_ == close_phase_type::final_output_queued && impl_->required_output_bytes_ == 0) {
        impl_->close_phase_ = close_phase_type::transport_end_ready;
    }
    // An in-flight write can acknowledge part of a plan withdrawn by EOF
    // or abort. Its unwritten suffix is no longer pending.
    const bool discard = terminal || impl_->close_phase_ == close_phase_type::transport_end_ready;
    if (!discard && bytes_value < owned) {
        impl_->out_buffer_.consume(bytes_value);
        return websocket_output_consume_status::pending;
    }
    impl_->out_buffer_.clear_retaining_small(websocket_retained_buffer_bytes);
    if (!discard && bytes_value - owned < impl_->borrowed_output_.size()) {
        impl_->borrowed_output_.remove_prefix(bytes_value - owned);
        return websocket_output_consume_status::pending;
    }
    impl_->borrowed_output_ = {};
    if (impl_->close_phase_ == close_phase_type::local_close_queued) {
        impl_->close_phase_ = close_phase_type::awaiting_peer_close;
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

websocket_frame_submit_status websocket_protocol::submit_borrowed_frame(websocket_opcode opcode, borrowed_text payload_value, websocket_frame_options options) {
    return impl_->submit_frame(opcode, payload_value.view(), options, detail::websocket_payload_storage::borrow);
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
    impl_->append_required_control(websocket_opcode::close, payload_value->text());
    impl_->close_phase_ = close_phase_type::local_close_queued;
    if (impl_->inbound_fragments_ && !impl_->inbound_fragments_->compressed_) {
        impl_->receive_storage_.clear(impl_->reassembly_, 0);
    }
    return websocket_close_submit_status::accepted;
}

}  // namespace ruvia
