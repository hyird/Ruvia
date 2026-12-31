#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nghttp2/nghttp2.h>

#include "fields/http_field_text.h"
#include "http2/http2_stream_state.h"
#include "ruvia/detail/indexed_stream_table.h"
#include "ruvia/http2_connection.h"
#include "ruvia/http2_frame.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/http_protocol.h"
#include "uri/http_uri_syntax.h"

namespace ruvia::detail {

[[nodiscard]] constexpr std::optional<std::uint32_t> try_http2_stream_id(http_stream_id stream_id) noexcept {
    if (!std::in_range<std::int32_t>(stream_id)) {
        return std::nullopt;
    }
    return static_cast<std::uint32_t>(stream_id);
}

// Queue record for DATA events whose public form binds receive flow-control
// credit to the connection owner endpoint when the event is taken.
// The bytes borrow the accepted feed() input until the next consuming feed().
struct http2_data_record final {
    const std::byte* bytes_;
    std::uint32_t stream_id_;
    // nghttp2 delivers at most one frame's payload per callback (RFC 9113 §4.1).
    std::uint32_t size_ : 24;
    http_stream_data_kind kind_;
};

// Sole owner of HTTP/2 outbound bytes and their consumed prefix. nghttp2
// serializes frames; the connection appends each frame it emits as one segment
// so batches stay frame-aligned and DATA payload bytes stay attributable in O(1).
// DATA frames arrive through nghttp2's NO_COPY path as header and payload
// pieces, every other frame as one serialized piece.
class http2_output_buffer final {
public:
    struct data_payload final {
        std::uint32_t stream_id_{0};
        std::string_view bytes_;
        std::size_t padding_{0};
    };

    [[nodiscard]] bool wants_write() const noexcept {
        return !bytes_.empty();
    }

    [[nodiscard]] std::size_t pending_bytes() const noexcept {
        return bytes_.size();
    }

    // `prefix` is the complete control frame or preface, or just the DATA
    // header. Reservations precede mutation so failures leave state intact.
    void append_segment(std::string_view prefix, data_payload data);

    [[nodiscard]] http2_output_batch_result drain_batch(std::size_t max_bytes, std::string& into, http2_data_output_observer observer, void* observer_context);

    [[nodiscard]] std::size_t pending_data_bytes(std::uint32_t stream_id) const noexcept {
        if (stream_id == 0) {
            return 0;
        }
        const auto* counter = pending_data_by_stream_.find(stream_id);
        return counter != nullptr ? *counter : 0;
    }

private:
    // RFC 9113 §§4.1, 6.1: one 24-bit payload plus its header fits in 32 bits;
    // stream zero can never carry DATA and marks all other segments.
    struct segment_type final {
        std::uint32_t wire_bytes_;
        std::uint32_t data_stream_id_;
    };

    http_io_buffer bytes_;
    std::vector<segment_type> segments_;
    indexed_stream_table<std::uint32_t, std::size_t> pending_data_by_stream_;
    std::size_t segment_offset_{0};
    std::size_t observer_depth_{0};
};

// Synchronous factory view. Role-only capabilities cannot be supplied to
// the other public factory; the engine never retains the borrowed options.
struct http2_engine_options final {
    http_connection_role role_;
    const http2_settings& settings_;
    const http2_observers& observers_;
    const http_codec_memory_options& memory_;
    bool enable_connect_protocol_{false};
    bool enable_push_{false};
    bool receive_origin_advertisements_{false};
    bool receive_frame_metadata_{false};
};

class http2_stream_table final {
public:
    explicit http2_stream_table(std::size_t max_concurrent_streams = 128) noexcept :
        max_streams_(max_concurrent_streams * 4),
        max_push_streams_(max_concurrent_streams * 3) {}

    [[nodiscard]] std::size_t max_streams() const noexcept {
        return max_streams_;
    }
    [[nodiscard]] std::size_t max_push_streams() const noexcept {
        return max_push_streams_;
    }

    [[nodiscard]] std::size_t size() const noexcept {
        return table_.size();
    }

    [[nodiscard]] http2_stream_state* find(std::uint32_t stream_id) & noexcept {
        return stream_id == 0 ? nullptr : table_.find(stream_id);
    }
    [[nodiscard]] http2_stream_state* find(std::uint32_t) && = delete;

    [[nodiscard]] const http2_stream_state* find(std::uint32_t stream_id) const& noexcept {
        return stream_id == 0 ? nullptr : table_.find(stream_id);
    }
    [[nodiscard]] const http2_stream_state* find(std::uint32_t) const&& = delete;

    // Closed streams destroy their http2_stream_state rather than pooling and
    // resetting fields in place across requests.
    [[nodiscard]] http2_stream_state* create(std::uint32_t stream_id) & {
        if (stream_id == 0) {
            return nullptr;
        }
        const bool is_push = (stream_id & 1U) == 0;
        if (table_.size() >= max_streams_ || (is_push && push_size_ >= max_push_streams_)) {
            return table_.find(stream_id);
        }
        auto [created, inserted] = table_.try_emplace(stream_id, stream_id);
        if (inserted && is_push) {
            ++push_size_;
        }
        return created;
    }
    [[nodiscard]] http2_stream_state* create(std::uint32_t) && = delete;

    bool remove(std::uint32_t stream_id) noexcept {
        if (stream_id == 0) {
            return false;
        }
        const bool removed = table_.erase(stream_id);
        if (removed && (stream_id & 1U) == 0) {
            --push_size_;
        }
        return removed;
    }

    template <typename callback>
    void for_each(callback&& callback_value) {
        table_.for_each(std::forward<callback>(callback_value));
    }

private:
    indexed_stream_table<std::uint32_t, http2_stream_state> table_;
    std::size_t max_streams_{512};
    std::size_t max_push_streams_{384};
    std::size_t push_size_{0};
};

// The local SETTINGS frame of the connection preface. Only a client may
// advertise ENABLE_PUSH=1 (RFC 9113 §6.5.2), and only a server's
// ENABLE_CONNECT_PROTOCOL takes effect (RFC 8441 §3).
[[nodiscard]] inline std::size_t http2_local_settings_entries(http_connection_role role, bool enable_push, bool enable_connect, const http2_settings& settings, std::array<nghttp2_settings_entry, 8>& out) noexcept {
    std::size_t count = 0;
    out[count++] = {NGHTTP2_SETTINGS_HEADER_TABLE_SIZE, settings.header_table_size_};
    out[count++] = {NGHTTP2_SETTINGS_ENABLE_PUSH, enable_push ? 1U : 0U};
    out[count++] = {NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS, settings.max_concurrent_streams_};
    out[count++] = {NGHTTP2_SETTINGS_INITIAL_WINDOW_SIZE, settings.initial_window_size_};
    out[count++] = {NGHTTP2_SETTINGS_MAX_FRAME_SIZE, settings.max_frame_size_};
    out[count++] = {NGHTTP2_SETTINGS_MAX_HEADER_LIST_SIZE, settings.max_header_list_size_};
    if (role == http_connection_role::server) {
        out[count++] = {NGHTTP2_SETTINGS_ENABLE_CONNECT_PROTOCOL, enable_connect ? 1U : 0U};
    }
    out[count++] = {NGHTTP2_SETTINGS_NO_RFC7540_PRIORITIES, 1};
    return count;
}

// Keep wire-order metadata for observers and SETTINGS entries that nghttp2
// would otherwise coalesce before validation.
class http2_wire_observer final {
public:
    explicit http2_wire_observer(const http2_observers& observers) noexcept :
        frame_observer_(observers.frame_observer_),
        field_observer_(observers.field_observer_),
        context_(observers.context_) {}

    [[nodiscard]] bool observes_frames(std::uint8_t type, std::size_t length) const noexcept {
        return frame_observer_ != nullptr || (type == NGHTTP2_SETTINGS && length >= 12);
    }

    void on_begin_frame(const nghttp2_frame_hd& header) noexcept;
    [[nodiscard]] std::span<const http2_setting_entry> on_frame_payload_chunk(std::string_view chunk, bool complete) noexcept;
    void on_begin_headers(std::uint32_t stream_id, http_field_section section) noexcept;
    void on_header(std::string_view name, std::string_view value) noexcept;
    void on_end_headers() noexcept;

private:
    void observe_frame_payload(std::string_view input) noexcept;
    void emit_field(http_field_observation_phase phase, std::string_view name = {}, std::string_view value = {}) noexcept;

    http2_frame_observer frame_observer_{nullptr};
    http2_field_observer field_observer_{nullptr};
    void* context_{nullptr};
    http2_frame_metadata frame_{};
    std::uint64_t next_sequence_{0};
    std::uint64_t header_sequence_{0};
    std::size_t field_index_{0};
    std::uint32_t header_stream_{0};
    http_field_section header_section_{http_field_section::header};
    bool observe_inbound_payload_{false};
    std::size_t payload_offset_{0};
    std::array<unsigned char, 6> scalar_{};
    std::size_t scalar_size_{0};
    bool headers_padding_{false};
};

// Clockless deterministic DoS budgets for one HTTP/2 connection. Every limit
// exhaustion ends the connection with GOAWAY(ENHANCE_YOUR_CALM):
// 1. Non-progress frames (refundable on stream-advancing frames and DATA).
// 2. Peer-induced outbound control frames (PING/SETTINGS ACK, error RST_STREAM)
//    until output drains (Go x/net/http2 maxQueuedControlFrames) plus a
//    lifetime cap on peer-error resets (h2 max_local_error_reset_streams).
// 3. Lifetime cap on malformed server request heads (Pingora bound).
class http2_abuse_budgets final {
public:
    static constexpr std::uint32_t max_undrained_control_frames = 1000;
    static constexpr std::uint32_t max_peer_error_resets = 1024;
    static constexpr std::uint32_t max_malformed_request_streams = 32;
    // CONTINUATION frames following one HEADERS/PUSH_PROMISE (CVE-2024-27316).
    static constexpr std::size_t max_continuation_frames = 1024;
    // Units one stream-advancing frame returns to the non-progress budget, plus
    // one per KiB of its DATA payload: WINDOW_UPDATE traffic scales with the
    // bytes delivered (Go x/net/http2 refreshes per 4 KiB, Envoy allows 10
    // WINDOW_UPDATEs per DATA frame sent).
    static constexpr std::uint32_t non_progress_frame_refund = 16;
    static constexpr std::size_t non_progress_refund_data_bytes = 1024;

    explicit constexpr http2_abuse_budgets(std::uint32_t max_non_progress_frames) noexcept :
        max_non_progress_frames_(max_non_progress_frames) {}

    [[nodiscard]] constexpr bool charge_non_progress_frame() noexcept {
        if (non_progress_frames_ >= max_non_progress_frames_) {
            return false;
        }
        ++non_progress_frames_;
        return true;
    }

    constexpr void refund_non_progress_frames(std::size_t data_bytes = 0) noexcept {
        const auto refund = std::size_t{non_progress_frame_refund} + data_bytes / non_progress_refund_data_bytes;
        non_progress_frames_ = refund >= non_progress_frames_ ? 0 : non_progress_frames_ - static_cast<std::uint32_t>(refund);
    }

    [[nodiscard]] constexpr bool charge_outbound_control_ack() noexcept {
        if (undrained_control_frames_ >= max_undrained_control_frames) {
            return false;
        }
        ++undrained_control_frames_;
        return true;
    }

    [[nodiscard]] constexpr bool charge_peer_error_reset() noexcept {
        if (peer_error_resets_ >= max_peer_error_resets || undrained_control_frames_ >= max_undrained_control_frames) {
            return false;
        }
        ++peer_error_resets_;
        ++undrained_control_frames_;
        return true;
    }

    constexpr void reset_undrained_control_frames() noexcept {
        undrained_control_frames_ = 0;
    }

    [[nodiscard]] constexpr bool charge_malformed_request_stream() noexcept {
        return ++malformed_request_streams_ < max_malformed_request_streams;
    }

private:
    std::uint32_t max_non_progress_frames_{0};
    std::uint32_t non_progress_frames_{0};
    std::uint32_t undrained_control_frames_{0};
    std::uint32_t peer_error_resets_{0};
    std::uint32_t malformed_request_streams_{0};
};

// An ORIGIN or ALTSVC payload handed to nghttp2_submit_extension(). It lives on
// the submitting call's stack; nghttp2 packs it while that call drains the
// session, and the single in-tree payload encoder writes exactly size_ bytes.
struct http2_extension_payload final {
    std::size_t size_{0};
    void (*write_)(const http2_extension_payload&, std::span<char>) noexcept {nullptr};
    std::span<const std::string_view> origins_{};
    std::string_view origin_{};
    std::string_view field_value_{};
};

}  // namespace ruvia::detail
