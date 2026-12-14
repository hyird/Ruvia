#include "http3_control_extension.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include <nghttp3/nghttp3.h>

#include "http_advertisement_payload.h"
#include "ruvia/byte_view.h"
#include "ruvia/quic_varint.h"

namespace ruvia::detail {

http_submit_status http3_control_extension_output::queue(std::span<const std::string_view> origins, std::size_t limit) {
    const auto payload_size = http_origin_payload_size(origins);
    if (!payload_size) {
        return http_submit_status::invalid_message;
    }
    const auto length = *payload_size;
    const auto length_varint_bytes = quic_varint_size(length);
    const auto total_bytes = 1 + length_varint_bytes + length;
    if (total_bytes > limit - pending_bytes_) {
        return http_submit_status::backpressured;
    }

    // All allocation precedes publication of counters. Appending never
    // relocates another frame's bytes already borrowed by QUIC.
    const auto dst = frames_.emplace_back(total_bytes).bytes();
    dst[0] = std::byte{0x0c};
    (void)encode_quic_varint(dst.subspan(1, length_varint_bytes), length);
    write_http_origin_payload(dst.subspan(1 + length_varint_bytes), origins);
    pending_bytes_ += total_bytes;
    return http_submit_status::accepted;
}

byte_view http3_control_extension_output::peek(const nghttp3_conn* connection, std::int64_t control_id) noexcept {
    if (blocked_ || (!writing_batch_ && nghttp3_conn_is_stream_flushed(connection, control_id) == 0)) {
        return {};
    }
    return frames_.next_to_provide().bytes().subspan(written_);
}

void http3_control_extension_output::commit(std::size_t bytes, std::uint64_t committed_unacked) noexcept {
    auto& current = frames_.next_to_provide();
    if (written_ == 0) {
        current.wire_begin_ = ack_offset_ + committed_unacked;
    }
    written_ += bytes;
    if (written_ == current.size_) {
        frames_.advance_provide_cursor();
        written_ = 0;
    }
    writing_batch_ = frames_.has_unprovided();
}

int http3_control_extension_output::acknowledge(nghttp3_conn* connection, std::int64_t id, std::uint64_t bytes) noexcept {
    // QUIC offsets fit in 62 bits (RFC 9000 §19.8). The caller already
    // bounded the ACK by committed bytes, including any partial last frame.
    const auto end = ack_offset_ + bytes;
    while (frames_.has_provided() || written_ != 0) {
        const auto& current = frames_.front();
        if (current.wire_begin_ >= end) {
            break;
        }
        const auto frame_end = current.wire_begin_ + current.size_;
        const auto covered = (std::min)(frame_end, end) - (std::max)(current.wire_begin_, ack_offset_);
        pending_bytes_ -= static_cast<std::size_t>(covered);
        bytes -= covered;
        if (frame_end > end) {
            break;
        }
        frames_.pop_front();
    }
    ack_offset_ = end;
    return bytes == 0 ? 0 : nghttp3_conn_add_ack_offset(connection, id, bytes);
}

}  // namespace ruvia::detail
