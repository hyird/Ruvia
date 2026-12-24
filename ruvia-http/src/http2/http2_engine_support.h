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
#include <variant>
#include <vector>

#include <nghttp2/nghttp2.h>

#include "fields/http_field_text.h"
#include "http2/http2_stream_state.h"
#include "indexed_stream_table.h"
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
    void append_segment(std::string_view prefix, data_payload data) {
        const auto size = prefix.size() + data.bytes_.size() + data.padding_;
        if (!std::in_range<std::uint32_t>(size)) {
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
        const std::size_t data_payload_bytes = data.stream_id_ != 0 ? size - http2_frame_header_bytes : 0;
        std::size_t* pending_counter = nullptr;
        bool inserted_counter = false;
        if (data_payload_bytes != 0) {
            auto [counter, inserted] = pending_data_by_stream_.try_emplace(data.stream_id_, std::size_t{0});
            pending_counter = counter;
            inserted_counter = inserted;
        }
        std::span<char> dst;
        try {
            dst = bytes_.prepare(size);
        } catch (...) {
            if (inserted_counter) {
                pending_data_by_stream_.erase(data.stream_id_);
            }
            throw;
        }
        char* cursor = dst.data();
        if (!prefix.empty()) {
            std::memcpy(cursor, prefix.data(), prefix.size());
            cursor += prefix.size();
        }
        if (data.padding_ != 0) {
            *cursor++ = static_cast<char>(data.padding_ - 1);
        }
        if (!data.bytes_.empty()) {
            std::memcpy(cursor, data.bytes_.data(), data.bytes_.size());
            cursor += data.bytes_.size();
        }
        if (data.padding_ > 1) {
            std::memset(cursor, 0, data.padding_ - 1);
        }
        bytes_.commit(size);
        segments_.push_back({static_cast<std::uint32_t>(size), data.stream_id_});
        if (pending_counter != nullptr) {
            *pending_counter += data_payload_bytes;
        }
    }

    [[nodiscard]] http2_output_batch_result drain_batch(std::size_t max_bytes, std::string& into, http2_data_output_observer observer, void* observer_context) {
        if (!wants_write()) {
            return {http2_output_batch_status::empty, 0};
        }
        const auto first = segment_offset_;
        auto last = segments_.size();
        auto batch_bytes = bytes_.size();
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
        into.append(bytes_.data(), batch_bytes);
        bytes_.consume(batch_bytes);
        if (bytes_.empty()) {
            bytes_.clear_retaining_small();
        }
        // Commit cursor and per-stream DATA totals before notifying. A nested
        // drain can consume the remainder and an append may reallocate, so keep
        // only indices across callbacks.
        segment_offset_ = last;
        for (auto index = first; index < last; ++index) {
            const auto segment = segments_[index];
            if (segment.data_stream_id_ != 0) {
                const auto payload_bytes = segment.wire_bytes_ - http2_frame_header_bytes;
                if (payload_bytes != 0) {
                    if (auto* counter = pending_data_by_stream_.find(segment.data_stream_id_)) {
                        *counter -= payload_bytes;
                        if (*counter == 0) {
                            pending_data_by_stream_.erase(segment.data_stream_id_);
                        }
                    }
                }
            }
        }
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

struct http2_local_settings final {
    std::uint32_t header_table_size_{4096};
    std::uint32_t max_concurrent_streams_{128};
    std::uint32_t initial_window_size_{1024 * 1024};
    std::uint32_t max_frame_size_{http2_default_max_frame_size};
    std::uint32_t max_header_list_size_{static_cast<std::uint32_t>(max_http_header_bytes)};
    std::uint32_t enable_connect_protocol_{1};
};

struct http2_observer_options final {
    http2_frame_observer frame_observer_{nullptr};
    http2_header_observer header_observer_{nullptr};
    void* observer_context_{nullptr};
};

struct http2_engine_options final {
    http2_local_settings settings_{};
    http2_observer_options observers_{};
    std::uint32_t max_non_progress_frames_{1000};
    http_request_target_policy request_target_policy_{http_request_target_policy::strict_rfc3986};
    http_codec_memory* memory_{nullptr};
    std::size_t max_native_memory_bytes_{(std::numeric_limits<std::size_t>::max)()};
    bool enable_push_{false};
    bool receive_origin_advertisements_{false};
    bool receive_frame_metadata_{false};
};

inline void validate_http2_engine_options(const http2_engine_options& options) {
    // Even a peer's first WINDOW_UPDATE would end a connection without budget.
    if (options.max_non_progress_frames_ == 0) {
        throw std::invalid_argument("HTTP/2 non-progress frame budget must be positive");
    }
    if (options.max_native_memory_bytes_ == 0) {
        throw std::invalid_argument("HTTP/2 native memory budget must be positive");
    }
    const auto& s = options.settings_;
    if (s.max_concurrent_streams_ == 0 || s.max_concurrent_streams_ > 65536 || s.initial_window_size_ > 0x7fffffffU || s.max_frame_size_ < http2_default_max_frame_size || s.max_frame_size_ > http2_max_frame_size || s.max_header_list_size_ == 0 || !is_valid_http_request_target_policy(options.request_target_policy_)) {
        throw std::invalid_argument("invalid HTTP/2 local SETTINGS options");
    }
}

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

}  // namespace ruvia::detail
