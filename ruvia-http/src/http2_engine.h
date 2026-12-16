#pragma once

#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <nghttp2/nghttp2.h>

#include "http2_stream_state.h"
#include "http_binary_message.h"
#include "http_c_library_memory.h"
#include "http_field_kind.h"
#include "http_field_text.h"
#include "http_field_validation.h"
#include "http_message_framing_fields.h"
#include "http_multiplexed_stream_access.h"
#include "http_received_data_target.h"
#include "http_response_framing.h"
#include "http_stream_event_queue.h"
#include "indexed_stream_table.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http2_connection.h"
#include "ruvia/http2_frame.h"
#include "ruvia/http_client_response_head.h"
#include "ruvia/http_field_section_budget.h"
#include "ruvia/http_header.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_stream.h"
#include "ruvia/websocket_handshake.h"

namespace ruvia::detail {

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
// so batches stay frame-aligned and DATA payload bytes stay attributable.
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
        return consumed_ < bytes_.size();
    }

    // `prefix` is the complete control frame or preface, or just the DATA
    // header. Both reservations precede the first copy.
    void append_segment(std::string_view prefix, data_payload data) {
        compact_consumed_prefix();
        const auto size = prefix.size() + data.bytes_.size() + data.padding_;
        if (!std::in_range<std::uint32_t>(size) || size > bytes_.max_size() - bytes_.size()) {
            throw std::length_error("HTTP/2 output buffer size overflow");
        }
        if (segments_.size() == segments_.capacity()) {
            // Only observers borrow segment indices. Byte compaction is independent.
            if (observer_depth_ == 0 && segment_offset_ != 0 && segment_offset_ >= segments_.size() - segment_offset_) {
                segments_.erase(segments_.begin(), segments_.begin() + static_cast<std::ptrdiff_t>(segment_offset_));
                segment_offset_ = 0;
            } else {
                reserve_geometric(segments_, segments_.size() + 1);
            }
        }
        reserve_geometric(bytes_, bytes_.size() + size);
        bytes_.append(prefix);
        if (data.padding_ != 0) {
            bytes_.push_back(static_cast<char>(data.padding_ - 1));
        }
        if (!data.bytes_.empty()) {
            bytes_.append(data.bytes_);
        }
        if (data.padding_ > 1) {
            bytes_.append(data.padding_ - 1, '\0');
        }
        segments_.push_back({static_cast<std::uint32_t>(size), data.stream_id_});
    }

    [[nodiscard]] http2_output_batch_result drain_batch(std::size_t max_bytes, std::string& into, http2_data_output_observer observer, void* observer_context) {
        if (!wants_write()) {
            return {http2_output_batch_status::empty, 0};
        }
        const auto first = segment_offset_;
        auto last = segments_.size();
        auto batch_bytes = bytes_.size() - consumed_;
        if (batch_bytes > max_bytes) {
            // Even a zero budget takes the first whole segment. Every sum is
            // bounded by the live suffix, not by the caller's budget.
            batch_bytes = segments_[first].wire_bytes_;
            last = first + 1;
            while (last < segments_.size() && batch_bytes + segments_[last].wire_bytes_ <= max_bytes) {
                batch_bytes += segments_[last].wire_bytes_;
                ++last;
            }
        }
        const bool transferable = last == segments_.size() && into.empty();
        if (transferable) {
            compact_consumed_prefix();
        }
        if (transferable && consumed_ == 0) {
            into.swap(bytes_);
        } else {
            into.append(bytes_.data() + consumed_, batch_bytes);
            consumed_ += batch_bytes;
            if (consumed_ == bytes_.size()) {
                bytes_.clear();
                consumed_ = 0;
            }
        }
        // Commit before notifying. A nested drain can consume the remainder
        // and an append may reallocate, so keep only indices across callbacks.
        segment_offset_ = last;
        if (observer != nullptr) {
            ++observer_depth_;
            for (auto index = first; index < last; ++index) {
                const auto segment = segments_[index];
                if (segment.data_stream_id_ != 0) {
                    observer(observer_context, segment.data_stream_id_, segment.wire_bytes_ - http2_frame_header_bytes);
                }
            }
            --observer_depth_;
        }
        if (observer_depth_ == 0 && segment_offset_ == segments_.size()) {
            segments_.clear();
            segment_offset_ = 0;
        }
        return {http2_output_batch_status::drained, batch_bytes};
    }

    [[nodiscard]] std::size_t pending_data_bytes(std::uint32_t stream_id) const noexcept {
        if (stream_id == 0) {
            return 0;
        }
        std::size_t total = 0;
        for (std::size_t index = segment_offset_; index < segments_.size(); ++index) {
            const auto& segment = segments_[index];
            if (segment.data_stream_id_ == stream_id) {
                total += segment.wire_bytes_ - http2_frame_header_bytes;
            }
        }
        return total;
    }

private:
    // RFC 9113 §§4.1, 6.1: one 24-bit payload plus its header fits in 32 bits;
    // stream zero can never carry DATA and marks all other segments.
    struct segment_type final {
        std::uint32_t wire_bytes_;
        std::uint32_t data_stream_id_;
    };

    void compact_consumed_prefix() noexcept {
        if (consumed_ >= 64 * 1024 && consumed_ >= bytes_.size() - consumed_) {
            bytes_.erase(0, consumed_);
            consumed_ = 0;
        }
    }

    std::string bytes_;
    std::vector<segment_type> segments_;
    std::size_t segment_offset_{0};
    std::size_t consumed_{0};
    std::size_t observer_depth_{0};
};

struct http2_local_settings final {
    std::uint32_t header_table_size_{4096};
    std::uint32_t max_concurrent_streams_{128};
    std::uint32_t initial_window_size_{1024 * 1024};
    std::uint32_t max_frame_size_{http2_default_max_frame_size};
    std::uint32_t max_header_list_size_{static_cast<std::uint32_t>(max_http_header_bytes)};
    std::uint32_t enable_connect_protocol_{1};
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
// advertise ENABLE_PUSH=1 (RFC 9113 §6.5.2), and only a server may advertise
// ENABLE_CONNECT_PROTOCOL (RFC 8441 §3).
[[nodiscard]] inline std::size_t http2_local_settings_entries(http_connection_role role, bool enable_push, const http2_local_settings& settings, std::array<nghttp2_settings_entry, 8>& out) noexcept {
    std::size_t count = 0;
    out[count++] = {NGHTTP2_SETTINGS_HEADER_TABLE_SIZE, settings.header_table_size_};
    out[count++] = {NGHTTP2_SETTINGS_ENABLE_PUSH, enable_push ? 1U : 0U};
    out[count++] = {NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS, settings.max_concurrent_streams_};
    out[count++] = {NGHTTP2_SETTINGS_INITIAL_WINDOW_SIZE, settings.initial_window_size_};
    out[count++] = {NGHTTP2_SETTINGS_MAX_FRAME_SIZE, settings.max_frame_size_};
    out[count++] = {NGHTTP2_SETTINGS_MAX_HEADER_LIST_SIZE, settings.max_header_list_size_};
    if (role == http_connection_role::server) {
        out[count++] = {NGHTTP2_SETTINGS_ENABLE_CONNECT_PROTOCOL, settings.enable_connect_protocol_};
    }
    out[count++] = {NGHTTP2_SETTINGS_NO_RFC7540_PRIORITIES, 1};
    return count;
}

class http2_local_connection_open final {};

// A server drains in two phases (RFC 9113 section 6.8). During the round trip the
// advertised boundary is 2^31-1 and peer streams are still admitted up to
// round_trip_stream_limit(); after the PING ACK (or that limit) the boundary is the
// real last peer stream id and is final. A client drains in the final phase at once.
class http2_local_connection_graceful_drain final {
public:
    [[nodiscard]] constexpr std::uint32_t last_stream_id() const noexcept {
        return last_stream_id_;
    }
    [[nodiscard]] constexpr bool awaiting_round_trip() const noexcept {
        return awaiting_round_trip_;
    }
    // Highest peer stream id still admitted while awaiting the round trip.
    [[nodiscard]] constexpr std::uint32_t round_trip_stream_limit() const noexcept {
        return round_trip_stream_limit_;
    }
    [[nodiscard]] constexpr bool locally_initiated() const noexcept {
        return locally_initiated_;
    }

private:
    friend class http2_local_connection_state;

    constexpr http2_local_connection_graceful_drain(std::uint32_t last_stream_id, bool awaiting_round_trip, std::uint32_t round_trip_stream_limit, bool locally_initiated) noexcept :
        last_stream_id_(last_stream_id),
        round_trip_stream_limit_(round_trip_stream_limit),
        awaiting_round_trip_(awaiting_round_trip),
        locally_initiated_(locally_initiated) {}

    std::uint32_t last_stream_id_;
    std::uint32_t round_trip_stream_limit_;
    bool awaiting_round_trip_;
    bool locally_initiated_;
};

class http2_local_connection_fatal_failure final {
public:
    [[nodiscard]] constexpr http2_error_code error() const noexcept {
        return error_;
    }

private:
    friend class http2_local_connection_state;

    constexpr http2_local_connection_fatal_failure(http2_error_code error, bool prior_local_draining, bool prior_local_drain_final) noexcept :
        error_(error),
        prior_local_draining_(prior_local_draining),
        prior_local_drain_final_(prior_local_drain_final) {}

    http2_error_code error_;
    bool prior_local_draining_;
    bool prior_local_drain_final_;
};

// The locally initiated connection lifecycle owns its GOAWAY meaning and
// monotonic drain history. A graceful drain alone carries the advertised stream
// boundary; a fatal protocol failure alone carries an error code, atomically
// supersedes any earlier drain, and remembers prior drain milestones so
// local_draining() / drain_final() remain monotonic.
// Peer GOAWAY and preface progress are directional/orthogonal state elsewhere.
class http2_local_connection_state final {
public:
    [[nodiscard]] constexpr const http2_local_connection_open* open() const& noexcept {
        return std::get_if<http2_local_connection_open>(&state_);
    }
    const http2_local_connection_open* open() const&& = delete;

    [[nodiscard]] constexpr const http2_local_connection_graceful_drain* graceful_drain() const& noexcept {
        return std::get_if<http2_local_connection_graceful_drain>(&state_);
    }
    const http2_local_connection_graceful_drain* graceful_drain() const&& = delete;

    [[nodiscard]] constexpr const http2_local_connection_fatal_failure* fatal_failure() const& noexcept {
        return std::get_if<http2_local_connection_fatal_failure>(&state_);
    }
    const http2_local_connection_fatal_failure* fatal_failure() const&& = delete;

    [[nodiscard]] constexpr bool local_draining() const noexcept {
        if (const auto* drain = graceful_drain()) {
            return drain->locally_initiated();
        }
        if (const auto* failure = fatal_failure()) {
            return failure->prior_local_draining_;
        }
        return false;
    }

    [[nodiscard]] constexpr bool local_drain_final() const noexcept {
        if (const auto* drain = graceful_drain()) {
            return !drain->awaiting_round_trip();
        }
        if (const auto* failure = fatal_failure()) {
            return failure->prior_local_drain_final_;
        }
        return false;
    }

    void mark_local_drain_requested() noexcept {
        if (auto* drain = std::get_if<http2_local_connection_graceful_drain>(&state_)) {
            drain->locally_initiated_ = true;
        }
    }

    [[nodiscard]] bool begin_graceful_drain(std::uint32_t last_stream_id, bool locally_initiated) noexcept {
        if (open() == nullptr) {
            return false;
        }
        state_ = state_type(http2_local_connection_graceful_drain(last_stream_id, false, last_stream_id, locally_initiated));
        return true;
    }

    [[nodiscard]] bool begin_round_trip_drain(std::uint32_t advertised_stream_id, std::uint32_t round_trip_stream_limit) noexcept {
        if (open() == nullptr) {
            return false;
        }
        state_ = state_type(http2_local_connection_graceful_drain(advertised_stream_id, true, round_trip_stream_limit, true));
        return true;
    }

    [[nodiscard]] bool finish_round_trip_drain(std::uint32_t last_stream_id) noexcept {
        const auto* drain = graceful_drain();
        if (drain == nullptr || !drain->awaiting_round_trip()) {
            return false;
        }
        state_ = state_type(http2_local_connection_graceful_drain(last_stream_id, false, last_stream_id, drain->locally_initiated()));
        return true;
    }

    void fail(http2_error_code error) noexcept {
        const bool was_local_draining = local_draining();
        const bool was_local_drain_final = local_drain_final();
        state_ = state_type(http2_local_connection_fatal_failure(error, was_local_draining, was_local_drain_final));
    }

private:
    using state_type = std::variant<http2_local_connection_open, http2_local_connection_graceful_drain, http2_local_connection_fatal_failure>;

    state_type state_;
};

// Sniffs wire-order HTTP/2 frame and header metadata for diagnostic and
// fingerprinting observers without coupling the core engine to payload parsing.
class http2_wire_observer final {
public:
    http2_wire_observer(http2_frame_observer frame_observer, http2_header_observer header_observer, void* context) noexcept :
        frame_observer_(frame_observer),
        header_observer_(header_observer),
        context_(context) {}

    [[nodiscard]] bool observes_frames() const noexcept {
        return frame_observer_ != nullptr;
    }

    void on_begin_frame(const nghttp2_frame_hd& header) noexcept;
    void on_frame_payload_chunk(std::string_view chunk, bool complete) noexcept;
    void on_begin_headers(std::uint32_t stream_id) noexcept;
    void on_header(std::string_view name, std::string_view value) noexcept;
    void on_end_headers() noexcept;

private:
    void observe_frame_payload(std::string_view input) noexcept;
    void emit_header(http2_header_observation_phase phase, std::string_view name = {}, std::string_view value = {}) noexcept;

    http2_frame_observer frame_observer_{nullptr};
    http2_header_observer header_observer_{nullptr};
    void* context_{nullptr};
    http2_frame_metadata frame_{};
    std::uint64_t next_sequence_{0};
    std::uint64_t header_sequence_{0};
    std::size_t field_index_{0};
    std::uint32_t header_stream_{0};
    bool observe_inbound_payload_{false};
    std::size_t payload_offset_{0};
    std::array<unsigned char, 6> scalar_{};
    std::size_t scalar_size_{0};
    bool headers_padding_{false};
};

// Clockless deterministic DoS budgets for one HTTP/2 connection. Every limit
// exhaustion ends the connection with GOAWAY(ENHANCE_YOUR_CALM):
// 1. Non-progress frames (refundable on stream-advancing frames and DATA).
// 2. Rapid-reset debt (CVE-2023-44487; refunded on cleanly completed streams).
// 3. Peer-induced outbound control frames (PING/SETTINGS ACK, error RST_STREAM)
//    until output drains (Go x/net/http2 maxQueuedControlFrames) plus a
//    lifetime cap on peer-error resets (h2 max_local_error_reset_streams).
// 4. Lifetime cap on malformed server request heads (Pingora bound).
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

    [[nodiscard]] constexpr bool charge_peer_reset() noexcept {
        return ++unprocessed_reset_debt_ <= max_unprocessed_stream_resets;
    }

    constexpr void refund_completed_stream() noexcept {
        if (unprocessed_reset_debt_ > 0) {
            --unprocessed_reset_debt_;
        }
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
    std::uint64_t unprocessed_reset_debt_{0};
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

struct http2_engine_options final {
    bool enable_push_{false};
    bool receive_origin_advertisements_{false};
    bool receive_frame_metadata_{false};
    http2_frame_observer frame_observer_{nullptr};
    http2_header_observer header_observer_{nullptr};
    void* observer_context_{nullptr};
    std::uint32_t max_non_progress_frames_{1000};
    std::uint32_t header_table_size_{4096};
    std::uint32_t max_concurrent_streams_{128};
    std::uint32_t initial_window_size_{1024 * 1024};
    std::uint32_t max_frame_size_{http2_default_max_frame_size};
    std::uint32_t max_header_list_size_{static_cast<std::uint32_t>(max_http_header_bytes)};
    bool enable_connect_protocol_{true};
    http_request_target_policy request_target_policy_{http_request_target_policy::strict_rfc3986};
    http_codec_memory* memory_{nullptr};
    std::size_t max_native_memory_bytes_{(std::numeric_limits<std::size_t>::max)()};
};

class http2_engine final {
public:
    http2_engine(http_connection_role role, const http2_engine_options& options);
    ~http2_engine();
    http2_engine(const http2_engine&) = delete;
    http2_engine& operator=(const http2_engine&) = delete;

    [[nodiscard]] http_connection_role role() const noexcept {
        return role_;
    }

    // --- inbound ---------------------------------------------------------------
    // Feed raw bytes read from the peer. nghttp2 consumes the whole span and
    // buffers any incomplete frame itself. Calling while events remain returns
    // events_pending and consumes nothing; drain next_event() first.
    // protocol_failure is terminal. DATA events borrow the accepted span
    // until the next consuming feed().
    [[nodiscard]] http2_feed_status feed(std::string_view in);
    template <http_temporary_owning_char_string input_type>
    http2_feed_status feed(input_type&&) = delete;
    [[nodiscard]] std::optional<http2_event> next_event() &;

    [[nodiscard]] bool websocket_connect_ready(std::uint32_t stream_id) const noexcept;
    [[nodiscard]] http2_stream_receive_status stream_receive_status(std::uint32_t stream_id) const noexcept;

    // --- outbound --------------------------------------------------------------
    [[nodiscard]] http2_output_batch_result drain_output_batch(std::size_t max_bytes, std::string& into, http2_data_output_observer observer, void* observer_context);
    [[nodiscard]] bool wants_write() const noexcept {
        return output_.wants_write();
    }

    // A stale/mismatched plan is rejected distinctly before any field or stream
    // mutation. Informational status codes and HTTP/2-unrepresentable control
    // semantics are rejected as well.
    [[nodiscard]] tl::expected<http_buffered_response_write_plan, http_response_head_error> submit_response_head(std::uint32_t stream_id, const http_response& response, http_buffered_response_write_plan write_plan, std::optional<std::time_t> generated_date);
    [[nodiscard]] tl::expected<http_response_stream_commit_plan, http_response_head_error> submit_streaming_response_head(std::uint32_t stream_id, http_response head, http_response_trailer_intent trailer_intent, std::optional<std::time_t> generated_date);
    [[nodiscard]] http_data_submit_result submit_data(std::uint32_t stream_id, std::string_view chunk, http_stream_end end_stream, std::size_t max_payload_bytes);
    [[nodiscard]] http_submit_status submit_interim_response_head(std::uint32_t stream_id, const http_interim_response_head& response);
    [[nodiscard]] tl::expected<websocket_extended_connect_negotiation, http_response_head_error> submit_websocket_handshake(std::uint32_t stream_id, const http_request& request, const websocket_handshake_validation_result& validation, websocket_server_handshake_options options, std::optional<std::time_t> generated_date);
    [[nodiscard]] http_submit_status submit_connect_response_head(std::uint32_t stream_id, const http_response& response, std::optional<std::time_t> generated_date);
    [[nodiscard]] tl::expected<http_stream_request_head_event, http2_push_submit_error> submit_push_promise(std::uint32_t associated_stream_id, const http_request_head_view& request);
    [[nodiscard]] http_finish_status finish_request(std::uint32_t stream_id, std::span<const http_header_view> trailers = {});
    [[nodiscard]] http_finish_status finish_response(std::uint32_t stream_id, const http_response_trailer_section& trailers);
    [[nodiscard]] http_finish_status finish_stream(std::uint32_t stream_id);
    [[nodiscard]] http_submit_status submit_origin_advertisement(std::span<const std::string_view> origins);
    [[nodiscard]] http_submit_status submit_alternative_service_advertisement(std::uint32_t stream_id, std::string_view origin, std::string_view field_value);
    [[nodiscard]] http_submit_status submit_priority_update(std::uint32_t stream_id, http_priority_fields fields);

    [[nodiscard]] http_submit_status submit_reset(std::uint32_t stream_id, http2_error_code error);
    [[nodiscard]] http_submit_status submit_ping();
    [[nodiscard]] http_submit_status submit_max_concurrent_streams(std::uint32_t limit);

    // --- lifecycle -------------------------------------------------------------
    // A connection error is terminal: its GOAWAY has been queued (unless the
    // failure was an allocation failure that left no room for it) and the I/O
    // owner must close the transport after flushing it. Graceful local/peer
    // GOAWAY is deliberately absent from this value.
    [[nodiscard]] std::optional<http2_error_code> connection_error() const noexcept {
        const auto* failure = local_connection_state_.fatal_failure();
        return failure != nullptr ? std::optional<http2_error_code>(failure->error()) : std::nullopt;
    }
    [[nodiscard]] http_submit_status begin_drain();
    [[nodiscard]] http_submit_status finish_drain();
    void terminate(http2_error_code error);
    [[nodiscard]] bool local_draining() const noexcept {
        return local_connection_state_.local_draining();
    }
    [[nodiscard]] bool peer_draining() const noexcept {
        return peer_goaway_.has_value();
    }
    [[nodiscard]] bool draining() const noexcept {
        return local_connection_state_.local_draining() || peer_goaway_.has_value();
    }
    [[nodiscard]] bool drain_final() const noexcept {
        return local_connection_state_.local_drain_final() || peer_goaway_.has_value();
    }
    [[nodiscard]] bool drained() const noexcept {
        return drain_final() && streams_.size() == 0;
    }
    [[nodiscard]] std::size_t live_native_memory_bytes() const noexcept {
        return memory_.live_bytes();
    }
    [[nodiscard]] bool header_block_in_progress() const noexcept {
        return inbound_header_block_bytes_.has_value();
    }
    // Queues the role-specific connection preface (client magic, SETTINGS and the
    // connection WINDOW_UPDATE) exactly once.
    void begin_connection();

    // --- client role -------------------------------------------------------------
    [[nodiscard]] std::size_t available_local_request_streams(std::size_t local_limit) const noexcept;
    [[nodiscard]] tl::expected<http_stream_id, http_submit_status> submit_request_head(const http_request_head_view& request, std::span<const http_header> offer = {});

    // A DATA event borrows bytes from the accepted input and retains the matching
    // receive-window debt; destroying its credit hands the bytes to
    // nghttp2_session_consume() and retires the stream once closed and debt-free.
    // Never throws.
    void return_received_data(std::uint32_t stream_id, std::uint32_t bytes) noexcept;
    [[nodiscard]] http_request_content_release_status release_request_content(std::uint32_t stream_id) noexcept;
    [[nodiscard]] std::size_t pending_data_output_bytes(std::uint32_t stream_id) const noexcept;
    [[nodiscard]] std::optional<http2_send_window_state> send_window_state(std::uint32_t stream_id) const noexcept;
    [[nodiscard]] bool stream_aborted(std::uint32_t stream_id) const noexcept;
    [[nodiscard]] const std::optional<http2_peer_settings>& peer_settings() const& noexcept {
        return peer_settings_;
    }
    [[nodiscard]] std::uint64_t received_stream_progress() const noexcept {
        return received_stream_progress_;
    }
    [[nodiscard]] const http_multiplex_progress_tracker& progress() const& noexcept {
        return progress_;
    }
    const http_multiplex_progress_tracker& progress() const&& = delete;
    void clear_progress() noexcept {
        progress_.clear();
    }

    // Sends whatever nghttp2 queued outside a flushing operation (WINDOW_UPDATE
    // after a returned credit). Failures have already failed the connection and
    // are observed by the next operation.
    void flush_output() noexcept;

private:
    friend struct http2_session_callbacks;

    struct session_deleter final {
        void operator()(nghttp2_session* session) const noexcept {
            nghttp2_session_del(session);
        }
    };

    // A PUSH_PROMISE has no bound stream until the entire block is accepted.
    struct header_block_type final {
        header_block_type(http2_stream_state* stream, std::size_t max_header_list_size) noexcept :
            stream_(stream),
            decoded_size_(max_header_list_size) {}

        http2_stream_state* stream_;
        binary_field_section_size decoded_size_;
        binary_header_decoder decoder_;
        std::uint32_t associated_stream_id_{0};
        std::uint32_t promised_stream_id_{0};
        bool reject_connected_tunnel_{false};
    };

    // The DATA source every send_data() hands nghttp2. It borrows the caller's
    // bytes only while that call drains the session: each DATA frame's payload
    // is copied straight into output_, and `bytes_` advances only past payload
    // a frame actually appended. On every exit the borrow ends; a failed drain
    // is fatal, so later callbacks abort instead of reading released storage.
    // One source suffices: callbacks never re-enter send_data(), and failure
    // closes all outbound work.
    struct outbound_data_type final {
        std::string_view bytes_;
        bool borrowed_{false};
        bool finished_{false};
    };

    // --- nghttp2 plumbing (callbacks run inside mem_recv2/mem_send2) ----------
    void create_session();
    // Drains every frame nghttp2 is ready to send into the output buffer and
    // surfaces any failure recorded by a callback.
    void flush_session();
    // Fails the connection for a negative nghttp2 return code and rethrows a
    // recorded callback exception or allocation failure.
    void fail_on_nghttp2_error(int error);
    // Submission results: fatal codes fail the connection and throw; any other
    // rejection is a caller contract violation (std::logic_error).
    void check_nghttp2(int result);
    // A local connection error: GOAWAY(error) through nghttp2, then terminal state.
    void fail_connection(http2_error_code error);
    void discard_inbound_header_block() noexcept;
    void record_callback_failure() noexcept;

    int on_begin_frame(const nghttp2_frame_hd& header);
    void charge_non_progress_frame();
    int receive_input(std::string_view input);
    [[nodiscard]] bool account_inbound_header_fragment(const http2_frame_header& header) noexcept;
    int on_begin_headers(const nghttp2_frame& frame);
    int on_header(const nghttp2_frame& frame, std::string_view name, std::string_view value);
    int on_frame_recv(const nghttp2_frame& frame);
    int on_data_chunk_recv(std::uint8_t flags, std::uint32_t stream_id, std::string_view data);
    int on_stream_close(std::uint32_t stream_id, std::uint32_t error_code);
    int before_frame_send(const nghttp2_frame& frame);
    int on_frame_send(const nghttp2_frame& frame);
    // nghttp2 NO_COPY send: appends one DATA frame (header, Pad Length,
    // payload borrowed from `source`, zero padding) to output_ as one segment.
    int append_data_frame(const nghttp2_frame& frame, std::string_view header, std::size_t payload_bytes, const nghttp2_data_source& source);
    int on_extension_chunk(const nghttp2_frame_hd& header, std::string_view data);

    int begin_request_headers(const nghttp2_frame& frame);
    int begin_response_headers(const nghttp2_frame& frame);
    int begin_push_promise(const nghttp2_frame& frame);
    void finish_header_block();
    [[nodiscard]] bool finish_response_head(http2_stream_state& stream, binary_response_head_decoder& decoder);
    [[nodiscard]] bool finish_trailers(http2_stream_state& stream, binary_trailer_decoder& decoder);
    void finish_push_promise(header_block_type& block);
    // nghttp2 discards a PUSH_PROMISE whose associated stream closes before the
    // block ends; the promised stream it already reserved is cancelled here.
    void cancel_push_promise_on(std::uint32_t associated_stream_id);
    void finish_data_frame(http2_stream_state& stream);
    void on_rst_stream_frame(const nghttp2_frame& frame);
    void on_goaway_frame(const nghttp2_frame& frame);
    void on_settings_frame(const nghttp2_frame& frame);
    void on_ping_frame(const nghttp2_frame& frame);
    void on_priority_update_frame(const nghttp2_frame& frame);
    void on_advertisement_frame(const nghttp2_frame_hd& header);
    // A malformed field block: RST_STREAM(PROTOCOL_ERROR), plus the malformed
    // request-head budget for a server's initial head.
    void reject_header_block(std::uint32_t stream_id, bool malformed_request_head);

    void discard_idle_priorities_before(std::uint32_t stream_id) noexcept {
        while (!idle_priorities_.empty() && idle_priorities_.back().stream_id_ < stream_id) {
            idle_priorities_.pop_back();
        }
    }

    // Emit message_head (and message_end when the peer already ended the stream).
    void emit_request_headers(http2_stream_state& stream, http_stream_request_head_event head_event);
    void emit_final_response_head(http2_stream_state& stream, http_client_response_head head);

    // --- stream lifecycle -------------------------------------------------------
    [[nodiscard]] http2_stream_state* find_outbound_stream(std::uint32_t stream_id) noexcept;
    [[nodiscard]] std::optional<http_submit_status> local_request_admission_error() const noexcept;
    // Called on a half-close or abort, never on credit return. Can erase stream.
    void retire_stream_if_complete(http2_stream_state& stream) noexcept;
    // Return consumed receive credit to nghttp2's WINDOW_UPDATE accounting.
    void consume_received(std::uint32_t stream_id, std::size_t bytes);

    void submit_header_frames(http2_stream_state& stream, std::span<const nghttp2_nv> fields, http_stream_end end_stream);
    [[nodiscard]] std::optional<http_response_head_error> response_head_admission_error(const http2_stream_state* stream, http_status_code status) const noexcept;
    [[nodiscard]] bool commit_final_response_head(http2_stream_state& stream, const http_response& response, const http_binary_response_head_plan& plan, std::optional<std::time_t> generated_date);
    void commit_connect_response_head(http2_stream_state& stream, std::span<const nghttp2_nv> fields, const http_response_headers* headers);
    void apply_response_priority(http2_stream_state& stream, const http_response_headers& headers);
    // Sends `bytes` (already clamped to both send windows) as DATA within this
    // call; the session drain copies them into output_ before it returns.
    void send_data(std::uint32_t stream_id, std::string_view bytes, http_stream_end end_stream);
    template <typename trailers_type>
    [[nodiscard]] http_finish_status end_local_stream(http2_stream_state& stream, const trailers_type& trailers);
    [[nodiscard]] http_submit_status submit_extension_frame(http2_frame_type type, std::uint32_t stream_id, http2_extension_payload& payload);
    // nghttp2 DATA source: sizes the next frame from the submitting call's
    // bytes and selects NO_COPY, so append_data_frame copies the payload once,
    // straight into output_. A null source is the empty END_STREAM a rejected
    // client CONNECT owes, which may wait for flow-control credit inside nghttp2.
    static nghttp2_ssize read_outbound_data(nghttp2_session* session, std::int32_t stream_id, std::uint8_t* buffer, std::size_t length, std::uint32_t* data_flags, nghttp2_data_source* source, void* user_data) noexcept;
    // Submission has already admitted the stream; only query nghttp2's windows.
    [[nodiscard]] http2_send_window_state native_send_window(std::uint32_t stream_id) const noexcept;
    [[nodiscard]] std::uint32_t peer_setting(nghttp2_settings_id id) const noexcept;

    static void return_credit(void* context, http_stream_id stream_id, std::size_t bytes) noexcept;

    // Owner/local resets do not count against peer-induced budgets.
    void submit_owner_reset(std::uint32_t stream_id, http2_error_code error);
    // A stream error found in Ruvia's semantics: RST_STREAM and a local close event.
    void reset_stream_for_peer_error(std::uint32_t stream_id, http2_error_code error);

    enum class close_notification_type : std::uint8_t { emit_event,
        owner_already_knows };
    bool close_stream(http2_stream_state* stream, http_stream_close_source source, http2_error_code error, close_notification_type notification = close_notification_type::emit_event);
    void finish_drain_round_trip();
    void begin_final_drain(bool locally_initiated);
    void submit_goaway(std::uint32_t last_stream_id);

    http_c_library_memory memory_;
    nghttp2_mem memory_table_;
    std::unique_ptr<nghttp2_session, session_deleter> session_;
    http2_output_buffer output_;
    outbound_data_type outbound_data_;
    http2_stream_table streams_;
    // Descending ID: opening a request consumes the smallest pending IDs
    // from the back, including skipped streams (RFC 9113 §5.1.1).
    struct idle_priority_entry final {
        std::uint32_t stream_id_;
        http_priority_fields fields_;
    };
    std::vector<idle_priority_entry> idle_priorities_;
    http_stream_event_queue<http2_event, http2_data_record, http2_goaway_event, http_priority_update, http2_received_window_update, http2_received_priority> events_;
    std::vector<std::uint32_t> owner_resets_;
    std::string extension_payload_;
    std::optional<header_block_type> header_block_;
    std::exception_ptr callback_failure_;

    http2_local_connection_state local_connection_state_;
    http2_local_settings local_settings_{};
    http_connection_role role_{http_connection_role::server};
    http_request_target_policy request_target_policy_{http_request_target_policy::strict_rfc3986};
    bool enable_push_{false};
    bool receive_origin_advertisements_{false};
    bool receive_frame_metadata_{false};
    // The wire cursor is independent of callbacks: nghttp2 can consume frame
    // payloads (including HPACK fragments) without exposing those frames.
    std::size_t inbound_preface_remaining_{0};
    std::array<char, http2_frame_header_bytes> inbound_frame_header_{};
    std::size_t inbound_frame_header_size_{0};
    std::size_t inbound_payload_remaining_{0};
    std::optional<std::uint64_t> inbound_header_block_bytes_;
    std::uint32_t inbound_header_block_stream_id_{0};
    bool end_header_block_on_payload_end_{false};
    http2_wire_observer wire_observer_;
    bool started_{false};
    // The peer's SETTINGS in force, captured when each SETTINGS frame is
    // applied; empty until the first one.
    std::optional<http2_peer_settings> peer_settings_{};
    bool liveness_ping_outstanding_{false};
    std::uint32_t last_peer_stream_id_{0};
    std::uint32_t highest_peer_stream_id_{0};
    std::uint32_t active_local_request_streams_{0};
    std::optional<http2_goaway_event> peer_goaway_;

    http2_abuse_budgets abuse_budgets_;
    std::uint64_t received_stream_progress_{0};
    http_multiplex_progress_tracker progress_;
    http_received_data_target::owner credit_target_;
};

}  // namespace ruvia::detail
