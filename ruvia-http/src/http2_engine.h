#pragma once

#include <nghttp2/nghttp2.h>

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
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "http2_stream_state.h"
#include "http_binary_fields.h"
#include "http_binary_message.h"
#include "http_c_library_memory.h"
#include "http_field_kind.h"
#include "http_field_text.h"
#include "http_field_validation.h"
#include "http_message_framing_fields.h"
#include "http_response_framing.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http2_connection.h"
#include "ruvia/http2_frame.h"
#include "ruvia/http_client_response_head.h"
#include "ruvia/http_header.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_stream.h"
#include "ruvia/websocket_handshake.h"

namespace ruvia::detail {

using http2_field_list = http_binary_field_section<nghttp2_nv, NGHTTP2_NV_FLAG_NO_INDEX, NGHTTP2_NV_FLAG_NONE>;

// SETTINGS_MAX_HEADER_LIST_SIZE limits the decoded field section, not the
// serialized HPACK block. Huffman coding can spend up to 30 bits per decoded
// octet, so four encoded bytes per decoded-budget byte bound a valid block while
// keeping a hard memory limit for incomplete CONTINUATION sequences.
inline constexpr std::size_t max_http2_encoded_header_block_bytes = 4 * max_http_header_bytes;

// Request TE values are validated with the other request-field semantics
// (validate_request_field: only "trailers", RFC 9113 Section 8.2.2).
[[nodiscard]] inline bool http2_is_valid_regular_header(std::string_view name, std::string_view value) noexcept {
    return is_valid_binary_field_name(name) && is_valid_http_header_value(value) && !is_forbidden_http_binary_connection_field(name);
}

struct http2_header_decode_context final {
    http2_header_decode_context(http2_stream_state& stream_value, std::size_t max_header_list_size = max_http_header_bytes) noexcept :
        stream_(stream_value),
        decoded_header_list_size_(max_header_list_size) {}

    http2_stream_state& stream_;
    binary_field_section_size decoded_header_list_size_;
    request_field_state request_fields_{request_field_framing::binary};
};

// Call only after authority admission (or validated local push submission).
// HTTP(S) already uses Host syntax; other schemes can contain URI userinfo.
[[nodiscard]] inline bool http2_request_synthesizes_host(const http2_stream_state& stream) noexcept {
    return binary_request_synthesizes_host(stream.has_host(), stream.has_authority(), stream.request_scheme(), stream.request_authority());
}

[[nodiscard]] inline std::string_view http2_request_host_field(const http2_stream_state& stream) noexcept {
    if (!stream.has_host()) {
        return {};
    }
    const auto index = stream.host_header_index();
    if (index < stream.remote_header_count()) {
        const auto header_value = stream.remote_header_at(index);
        if (header_value.kind_ == http_field_kind::host) {
            return header_value.value_;
        }
    }
    return {};
}

// Wire :authority if present; otherwise the Host field of a translated
// origin-form request (RFC 9113 §8.3.1).
[[nodiscard]] inline std::string_view http2_effective_request_authority(const http2_stream_state& stream) noexcept {
    return stream.has_authority() ? stream.request_authority() : http2_request_host_field(stream);
}

[[nodiscard]] inline bool http2_has_required_request_authority(const http2_stream_state& stream) noexcept {
    if (!binary_regular_request_requires_authority(stream.request_scheme(), stream.request_path())) {
        return true;
    }
    if (stream.has_authority()) {
        return true;
    }
    return is_valid_binary_request_authority(stream.request_scheme(), http2_request_host_field(stream));
}

[[nodiscard]] inline bool http2_accumulate_header_list_bytes(http2_header_decode_context& context_value, std::string_view name, std::string_view value) noexcept {
    return context_value.decoded_header_list_size_.add(name, value);
}

[[nodiscard]] inline bool http2_append_cookie_header_value(http2_stream_state& stream, std::string_view value) {
    // RFC 9113 section 8.2.3 joins cookie-pairs with "; ". An empty crumb is
    // not a cookie-pair (RFC 6265 section 4.2.1) and would leave a leading or
    // trailing separator in the joined value, so it contributes nothing.
    if (value.empty()) {
        return true;
    }
    if (!stream.append_request_cookie_header_value(value, stream.has_cookie())) {
        return false;
    }
    stream.mark_cookie();
    return true;
}

[[nodiscard]] inline bool http2_on_decoded_initial_header(http2_header_decode_context& context_value, std::string_view name, std::string_view value, http_request_target_policy target_policy = http_request_target_policy::strict_rfc3986) {
    if (!http2_accumulate_header_list_bytes(context_value, name, value)) {
        return false;
    }

    auto& stream = context_value.stream_;
    if (name.empty()) {
        return false;
    }

    if (name.front() == ':') {
        if (stream.regular_header_seen()) {
            return false;
        }
        if (name == ":method") {
            if (stream.has_method() || !is_valid_http_method_token(value)) {
                return false;
            }
            stream.assign_request_method(value);
            stream.record_request_pseudo_header(http2_request_pseudo_header::method);
            return true;
        }
        if (name == ":protocol") {
            if (stream.has_protocol() || !is_valid_http_header_name(value)) {
                return false;
            }
            stream.set_protocol(value);
            stream.record_request_pseudo_header(http2_request_pseudo_header::protocol);
            return true;
        }
        if (name == ":scheme") {
            if (stream.has_scheme() || !is_valid_uri_scheme(value)) {
                return false;
            }
            stream.assign_request_scheme(value);
            stream.mark_scheme(http_uri_scheme_default_port(value));
            stream.record_request_pseudo_header(http2_request_pseudo_header::scheme);
            return true;
        }
        if (name == ":authority") {
            if (stream.has_authority() || !is_valid_uri_authority(value)) {
                return false;
            }
            stream.assign_request_authority(value);
            stream.mark_authority();
            stream.record_request_pseudo_header(http2_request_pseudo_header::authority);
            return true;
        }
        if (name == ":path") {
            // The completed head checks whether its scheme permits an empty path.
            if (stream.has_path() || (!value.empty() && value != "*" && !is_valid_binary_request_path_components(value, target_policy))) {
                return false;
            }
            stream.assign_request_path(value);
            stream.mark_path();
            stream.record_request_pseudo_header(http2_request_pseudo_header::path);
            return true;
        }
        return false;
    }

    if (!http2_is_valid_regular_header(name, value)) {
        return false;
    }
    stream.mark_regular_header_seen();
    const auto kind = classify_http_field(name);
    if (validate_request_field(kind, value, http_field_list_role::recipient, context_value.request_fields_) != request_field_status::ok) {
        return false;
    }
    switch (kind) {
        case http_field_kind::host:
            if (stream.has_authority() && !authority_matches_host(stream.request_authority(), value, stream.scheme_default_port())) {
                return false;
            }
            stream.mark_host(stream.remote_header_count());
            break;
        case http_field_kind::cookie:
            return http2_append_cookie_header_value(stream, value);
        case http_field_kind::expect:
            // Expect is an extensible semantic list. Preserve unsupported but
            // syntactically valid members for the Web product's 417 policy.
            stream.parse_request_expectation_field(value);
            break;
        case http_field_kind::content_length: {
            http_content_length_state content_length;
            if (content_length.parse_field(value) != http_content_length_parse_status::ok || !stream.declare_remote_content_length(*content_length.value())) {
                return false;
            }
            break;
        }
        default:
            break;
    }
    return stream.append_remote_header(name, value, kind);
}

[[nodiscard]] inline bool http2_on_decoded_request_trailer(http2_header_decode_context& context_value, std::string_view name, std::string_view value) {
    if (!http2_accumulate_header_list_bytes(context_value, name, value)) {
        return false;
    }

    // Pseudo-header and connection-specific fields, including a TE value other
    // than "trailers", are malformed (RFC 9113 sections 8.1 and 8.2.2). A field
    // merely not permitted as a trailer binds only the sender (RFC 9110 section
    // 6.5.1) and is discarded.
    if (!http2_is_valid_regular_header(name, value) || (name == "te" && !is_valid_binary_http_te_field_value(value, http_field_list_role::recipient))) {
        return false;
    }
    return is_forbidden_http_request_trailer_name(name) || context_value.stream_.append_remote_trailer(name, value);
}

[[nodiscard]] inline bool http2_is_pending_websocket_connect(const http2_stream_state& stream) noexcept {
    const auto* pending = stream.tunnel().pending();
    return pending != nullptr && pending->form() == http2_connect_form::extended && stream.protocol_is_websocket();
}

[[nodiscard]] inline bool http2_websocket_connect_remote_head_ended(const http2_stream_state& stream) noexcept {
    const auto& remote = stream.remote_receive();
    const auto* pending_end = remote.connect_pending_end_stream();
    return remote.head_end_stream_pending() != nullptr || (pending_end != nullptr && pending_end->ended_without_tunnel_data());
}

[[nodiscard]] inline bool http2_websocket_connect_content_acceptable(const http2_stream_state& stream) noexcept {
    const auto* known = stream.remote_content().allowed_known_length();
    return stream.remote_content().allowed_without_length() != nullptr || (known != nullptr && known->declared_length() == 0);
}

// The stream state an RFC 8441 extended CONNECT must be in before its
// WebSocket request fields are validated.
[[nodiscard]] inline bool http2_websocket_connect_ready(const http2_stream_state& stream) noexcept {
    return http2_is_pending_websocket_connect(stream) && http2_remote_final_head_decoded(stream) && !http2_websocket_connect_remote_head_ended(stream) && http2_websocket_connect_content_acceptable(stream);
}

// Queue record for DATA events whose public form binds receive flow-control
// credit to the connection owner endpoint when the event is taken.
// The bytes borrow the accepted feed() input until the next consuming feed().
struct http2_data_record final {
    http_stream_id stream_id_{0};
    http_stream_data_kind kind_{http_stream_data_kind::message};
    std::string_view bytes_;
    std::uint32_t flow_control_bytes_{0};
};

// One queued protocol event. Events that need no owner binding are stored in
// their public form and moved out unchanged. There is deliberately no none
// alternative: an empty queue is represented by peek_event() returning null.
class http2_queued_event final {
public:
    using value_type = std::variant<http_stream_informational_head_event, http2_request_head_event, http_stream_response_head_event, http2_data_record, http_stream_message_end_event, http2_tunnel_end_event, http_stream_closed_event, http_stream_request_unprocessed_event, http2_goaway_event, http2_push_promise_event, http_priority_update, http_origin_advertisement, http_alternative_service_advertisement, http2_received_settings, http2_received_window_update, http2_received_priority>;

    template <typename event_type>
        requires(!std::is_same_v<event_type, http2_queued_event>)
    explicit http2_queued_event(event_type event) noexcept :
        value_(std::move(event)) {}
    http2_queued_event(const http2_queued_event&) = delete;
    http2_queued_event& operator=(const http2_queued_event&) = delete;
    http2_queued_event(http2_queued_event&&) noexcept = default;
    http2_queued_event& operator=(http2_queued_event&&) = delete;

    [[nodiscard]] value_type& value() & noexcept {
        return value_;
    }
    value_type& value() && = delete;

private:
    value_type value_;
};

// Sole owner of HTTP/2 outbound bytes and their consumed prefix. nghttp2
// serializes frames; the connection appends each frame it emits as one segment
// so batches stay frame-aligned and DATA payload bytes stay attributable.
// DATA frames arrive through nghttp2's NO_COPY path as header and payload
// pieces, every other frame as one serialized piece.
class http2_output_buffer final {
public:
    struct segment_type final {
        // DATA payload spans [begin + http2_frame_header_bytes, end). Raw byte
        // segments have no DATA metadata.
        std::size_t begin_;
        std::size_t end_;
        std::uint32_t stream_id_;
        bool is_data_;
    };
    http2_output_buffer() noexcept = default;

    [[nodiscard]] bool wants_write() const noexcept {
        return consumed_ < bytes_.size();
    }

    // Appends one complete frame (or the client connection preface), given as
    // consecutive pieces, as a single segment. Both reservations precede the
    // first copy, so a throwing allocation leaves the pending output unchanged.
    void append_segment(std::span<const std::string_view> pieces, std::uint32_t stream_id, bool is_data) {
        // Reclaim an amortizable prefix before new frames grow the live suffix.
        compact_consumed_prefix();
        std::size_t size = 0;
        for (const auto piece : pieces) {
            if (piece.size() > bytes_.max_size() - bytes_.size() - size) {
                throw std::length_error("HTTP/2 output buffer size overflow");
            }
            size += piece.size();
        }
        if (size == 0) {
            return;
        }
        reserve_segment();
        reserve_geometric(bytes_, bytes_.size() + size);
        const auto begin = bytes_.size();
        for (const auto piece : pieces) {
            bytes_.append(piece.data(), piece.size());
        }
        segments_.push_back(segment_type{begin, bytes_.size(), stream_id, is_data});
    }

    [[nodiscard]] http2_output_batch_result drain_batch(std::size_t max_bytes, std::string& into, http2_data_output_observer_type observer, void* observer_context) {
        if (consumed_ == bytes_.size()) {
            return {http2_output_batch_status::empty, 0};
        }
        // Every append records a segment, and the cursor only advances by whole
        // segments, so the first pending segment always begins at consumed_.
        std::size_t end = consumed_;
        std::size_t segment_count = 0;
        for (std::size_t index = segment_offset_; index < segments_.size(); ++index) {
            const auto& segment = segments_[index];
            if (segment_count != 0 && segment.end_ - consumed_ > max_bytes) {
                break;
            }
            end = segment.end_;
            ++segment_count;
            if (end - consumed_ >= max_bytes) {
                break;
            }
        }
        // Only a storage handoff benefits from compacting this batch in place.
        const auto batch_bytes = end - consumed_;
        const bool complete_batch = end == bytes_.size();
        const bool transferable = into.empty();
        if (complete_batch && transferable) {
            compact_consumed_prefix();
        }
        const auto first_segment = segment_offset_;
        const bool transfer_storage = consumed_ == 0 && complete_batch && transferable;
        if (transfer_storage) {
            into.swap(bytes_);
        } else {
            into.append(bytes_.data() + consumed_, batch_bytes);
        }
        if (observer != nullptr) {
            ++observer_depth_;
        }
        struct observer_depth_guard final {
            http2_output_buffer& buffer_;
            bool active_;
            ~observer_depth_guard() {
                if (!active_) {
                    return;
                }
                --buffer_.observer_depth_;
                if (buffer_.observer_depth_ == 0 && buffer_.segment_offset_ == buffer_.segments_.size()) {
                    buffer_.segments_.clear();
                    buffer_.segment_offset_ = 0;
                }
            }
        } guard{*this, observer != nullptr};
        if (transfer_storage) {
            reset_after_drain();
        } else {
            consume_batch(batch_bytes, segment_count);
        }
        if (observer != nullptr) {
            // A callback may append or drain more frames. Their vector may
            // reallocate, so retain indices and snapshot each entry by value.
            for (std::size_t i = 0; i < segment_count; ++i) {
                const auto segment = segments_[first_segment + i];
                if (segment.is_data_) {
                    observer(observer_context, segment.stream_id_, segment.end_ - segment.begin_ - http2_frame_header_bytes);
                }
            }
        }
        return {http2_output_batch_status::drained, batch_bytes};
    }

    [[nodiscard]] std::size_t pending_data_bytes(std::uint32_t stream_id) const noexcept {
        std::size_t total = 0;
        for (std::size_t index = segment_offset_; index < segments_.size(); ++index) {
            const auto& segment = segments_[index];
            if (segment.is_data_ && segment.stream_id_ == stream_id) {
                total += segment.end_ - segment.begin_ - http2_frame_header_bytes;
            }
        }
        return total;
    }

private:
    // Advances the cursor past whole segments; the cursor always stays on a
    // segment boundary, so no partial-segment bookkeeping exists.
    void consume_batch(std::size_t bytes_value, std::size_t segment_count) noexcept {
        if (bytes_value == bytes_.size() - consumed_) {
            reset_after_drain();
            return;
        }
        consumed_ += bytes_value;
        segment_offset_ += segment_count;
    }

    void reset_after_drain() noexcept {
        bytes_.clear();
        if (observer_depth_ == 0) {
            segments_.clear();
            segment_offset_ = 0;
        } else {
            segment_offset_ = segments_.size();
        }
        consumed_ = 0;
    }

    void compact_consumed_prefix() noexcept {
        if (observer_depth_ != 0 || consumed_ < 64 * 1024 || consumed_ < bytes_.size() - consumed_) {
            return;
        }
        const auto prefix = consumed_;
        bytes_.erase(0, prefix);
        for (std::size_t index = segment_offset_; index < segments_.size(); ++index) {
            auto& segment = segments_[index];
            segment.begin_ = segment.begin_ > prefix ? segment.begin_ - prefix : 0;
            segment.end_ -= prefix;
        }
        segments_.erase(segments_.begin(), segments_.begin() + static_cast<std::ptrdiff_t>(segment_offset_));
        segment_offset_ = 0;
        consumed_ = 0;
    }

    void reserve_segment() {
        if (observer_depth_ == 0 && segment_offset_ >= 32 && segment_offset_ >= segments_.size() - segment_offset_) {
            const auto remaining = segments_.size() - segment_offset_;
            std::move(segments_.begin() + static_cast<std::ptrdiff_t>(segment_offset_), segments_.end(), segments_.begin());
            segments_.resize(remaining);
            segment_offset_ = 0;
        }
        // A burst of frames shares one geometric growth policy.
        reserve_geometric(segments_, segments_.size() + 1);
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
        return size_;
    }

    [[nodiscard]] http2_stream_state* find(std::uint32_t stream_id) & noexcept {
        if (stream_id == 0) {
            return nullptr;
        }
        for (auto mask = inline_active_mask_; mask != 0; mask &= static_cast<std::uint8_t>(mask - 1U)) {
            const auto slot_index = static_cast<std::size_t>(std::countr_zero(mask));
            if (inline_ids_[slot_index] == stream_id) {
                return &*inline_[slot_index];
            }
        }
        if (const auto idx = find_overflow_index(stream_id); idx != no_overflow_index) {
            return overflow_[idx].get();
        }
        return nullptr;
    }
    [[nodiscard]] http2_stream_state* find(std::uint32_t) && = delete;

    [[nodiscard]] const http2_stream_state* find(std::uint32_t stream_id) const& noexcept {
        if (stream_id == 0) {
            return nullptr;
        }
        for (auto mask = inline_active_mask_; mask != 0; mask &= static_cast<std::uint8_t>(mask - 1U)) {
            const auto slot_index = static_cast<std::size_t>(std::countr_zero(mask));
            if (inline_ids_[slot_index] == stream_id) {
                return &*inline_[slot_index];
            }
        }
        if (const auto idx = find_overflow_index(stream_id); idx != no_overflow_index) {
            return overflow_[idx].get();
        }
        return nullptr;
    }
    [[nodiscard]] const http2_stream_state* find(std::uint32_t) const&& = delete;

    // NOTE on slot reuse: a closed stream's http2_stream_state is destroyed here (inline
    // slot .reset() / overflow erase), freeing its per-stream strings. We do NOT
    // pool the storage and reset-in-place to retain capacity, deliberately. A correct
    // reset_for_reuse would have to reinitialise ~85 fields across 8 sub-objects, and a
    // single missed field would leak one request's decoded headers / routing / body
    // into the next reused slot -- a cross-request data-disclosure risk not worth taking
    // for a micro-optimisation off the measured hot path.
    [[nodiscard]] http2_stream_state* create(std::uint32_t stream_id) & {
        if (auto* existing = find(stream_id); existing != nullptr) {
            return existing;
        }
        const bool is_push = (stream_id & 1U) == 0;
        if (size_ >= max_streams_ || (is_push && push_size_ >= max_push_streams_)) {
            return nullptr;
        }
        if (inline_active_mask_ != 0xFFU) {
            const auto slot_index = static_cast<std::size_t>(std::countr_one(inline_active_mask_));
            inline_[slot_index].emplace(stream_id);
            inline_ids_[slot_index] = stream_id;
            inline_active_mask_ |= static_cast<std::uint8_t>(1U << slot_index);
            ++size_;
            if (is_push) {
                ++push_size_;
            }
            return &*inline_[slot_index];
        }
        auto stream = std::make_unique<http2_stream_state>(stream_id);
        reserve_geometric(overflow_ids_, overflow_ids_.size() + 1);
        reserve_geometric(overflow_, overflow_.size() + 1);
        auto* result_value = stream.get();
        const auto new_index = overflow_ids_.size();
        overflow_ids_.push_back(stream_id);
        overflow_.push_back(std::move(stream));
        ++size_;
        if (is_push) {
            ++push_size_;
        }
        insert_overflow_hash(stream_id, new_index);
        return result_value;
    }
    [[nodiscard]] http2_stream_state* create(std::uint32_t) && = delete;

    bool remove(std::uint32_t stream_id) noexcept {
        if (stream_id == 0) {
            return false;
        }
        for (auto mask = inline_active_mask_; mask != 0; mask &= static_cast<std::uint8_t>(mask - 1U)) {
            const auto slot_index = static_cast<std::size_t>(std::countr_zero(mask));
            if (inline_ids_[slot_index] == stream_id) {
                inline_active_mask_ &= static_cast<std::uint8_t>(~(1U << slot_index));
                inline_ids_[slot_index] = 0;
                inline_[slot_index].reset();
                --size_;
                if ((stream_id & 1U) == 0) {
                    --push_size_;
                }
                return true;
            }
        }
        if (const auto idx = find_overflow_index(stream_id); idx != no_overflow_index) {
            erase_overflow_at(idx);
            --size_;
            if ((stream_id & 1U) == 0) {
                --push_size_;
            }
            return true;
        }
        return false;
    }

    template <typename callback>
    void for_each(callback&& callback_value) {
        snapshot_iteration_guard_type guard_value(*this);
        for (auto mask = inline_active_mask_; mask != 0; mask &= static_cast<std::uint8_t>(mask - 1U)) {
            const auto slot_index = static_cast<std::size_t>(std::countr_zero(mask));
            if (inline_[slot_index]) {
                callback_value(*inline_[slot_index]);
            }
        }
        const auto overflow_end = overflow_.size();
        for (std::size_t i = 0; i < overflow_end; ++i) {
            auto& stream = overflow_[i];
            if (stream != nullptr) {
                callback_value(*stream);
            }
        }
    }

private:
    static constexpr std::size_t inline_capacity = 8;
    static_assert(inline_capacity == 8);
    static constexpr std::size_t no_overflow_index = static_cast<std::size_t>(-1);
    static constexpr std::uint32_t overflow_hash_tombstone = (std::numeric_limits<std::uint32_t>::max)();
    static constexpr std::size_t overflow_hash_threshold = 8;
    using overflow_stream_type = std::unique_ptr<http2_stream_state>;

    [[nodiscard]] static constexpr std::size_t hash_stream_id(std::uint32_t stream_id) noexcept {
        std::uint32_t x = stream_id ^ (stream_id >> 16);
        x *= 0x45d9f3bU;
        x ^= x >> 16;
        return static_cast<std::size_t>(x);
    }

    [[nodiscard]] std::size_t find_overflow_index(std::uint32_t stream_id) const noexcept {
        if (!overflow_hash_.empty()) {
            const std::size_t mask = overflow_hash_.size() - 1;
            for (std::size_t probe = hash_stream_id(stream_id) & mask;; probe = (probe + 1) & mask) {
                const auto slot = overflow_hash_[probe];
                if (slot == 0) {
                    return no_overflow_index;
                }
                if (slot != overflow_hash_tombstone && overflow_ids_[slot - 1] == stream_id) {
                    return static_cast<std::size_t>(slot - 1);
                }
            }
        }
        const auto* const ids = overflow_ids_.data();
        const auto count = overflow_ids_.size();
        for (std::size_t i = 0; i < count; ++i) {
            if (ids[i] == stream_id) {
                return i;
            }
        }
        return no_overflow_index;
    }

    void rebuild_overflow_hash() noexcept {
        const auto count = overflow_ids_.size();
        if (count < overflow_hash_threshold) {
            overflow_hash_.clear();
            overflow_tombstones_ = 0;
            return;
        }
        const std::size_t desired = std::bit_ceil((std::max)(std::size_t{16}, count * 2));
        try {
            overflow_hash_.assign(desired, 0);
        } catch (...) {
            overflow_hash_.clear();
            overflow_tombstones_ = 0;
            return;
        }
        overflow_tombstones_ = 0;
        const std::size_t mask = desired - 1;
        for (std::size_t i = 0; i < count; ++i) {
            const auto id = overflow_ids_[i];
            if (id == 0) {
                continue;
            }
            for (std::size_t probe = hash_stream_id(id) & mask;; probe = (probe + 1) & mask) {
                if (overflow_hash_[probe] == 0) {
                    overflow_hash_[probe] = static_cast<std::uint32_t>(i + 1);
                    break;
                }
            }
        }
    }

    void insert_overflow_hash(std::uint32_t stream_id, std::size_t index) noexcept {
        if (overflow_hash_.empty()) {
            if (overflow_ids_.size() >= overflow_hash_threshold) {
                rebuild_overflow_hash();
            }
            return;
        }
        if ((overflow_ids_.size() + overflow_tombstones_) * 2 > overflow_hash_.size()) {
            rebuild_overflow_hash();
            return;
        }
        const std::size_t mask = overflow_hash_.size() - 1;
        for (std::size_t probe = hash_stream_id(stream_id) & mask;; probe = (probe + 1) & mask) {
            auto& slot = overflow_hash_[probe];
            if (slot == 0 || slot == overflow_hash_tombstone) {
                if (slot == overflow_hash_tombstone) {
                    --overflow_tombstones_;
                }
                slot = static_cast<std::uint32_t>(index + 1);
                return;
            }
        }
    }

    void mark_overflow_hash_erased(std::uint32_t stream_id) noexcept {
        if (overflow_hash_.empty() || stream_id == 0) {
            return;
        }
        const std::size_t mask = overflow_hash_.size() - 1;
        for (std::size_t probe = hash_stream_id(stream_id) & mask;; probe = (probe + 1) & mask) {
            auto& slot = overflow_hash_[probe];
            if (slot == 0) {
                return;
            }
            if (slot != overflow_hash_tombstone && overflow_ids_[slot - 1] == stream_id) {
                slot = overflow_hash_tombstone;
                ++overflow_tombstones_;
                return;
            }
        }
    }

    void update_overflow_hash_index(std::uint32_t stream_id, std::size_t old_index, std::size_t new_index) noexcept {
        if (overflow_hash_.empty() || stream_id == 0) {
            return;
        }
        const std::size_t mask = overflow_hash_.size() - 1;
        for (std::size_t probe = hash_stream_id(stream_id) & mask;; probe = (probe + 1) & mask) {
            auto& slot = overflow_hash_[probe];
            if (slot == 0) {
                return;
            }
            if (slot == static_cast<std::uint32_t>(old_index + 1)) {
                slot = static_cast<std::uint32_t>(new_index + 1);
                return;
            }
        }
    }

    class snapshot_iteration_guard_type final {
    public:
        explicit snapshot_iteration_guard_type(http2_stream_table& table_value) noexcept :
            table_(table_value) {
            ++table_.snapshot_iteration_depth_;
        }

        snapshot_iteration_guard_type(const snapshot_iteration_guard_type&) = delete;
        snapshot_iteration_guard_type& operator=(const snapshot_iteration_guard_type&) = delete;

        ~snapshot_iteration_guard_type() {
            --table_.snapshot_iteration_depth_;
            table_.compact_overflow_if_idle();
        }

    private:
        http2_stream_table& table_;
    };

    void erase_overflow_at(std::size_t index) noexcept {
        const auto removed_id = overflow_ids_[index];
        mark_overflow_hash_erased(removed_id);
        if (snapshot_iteration_depth_ != 0) {
            overflow_ids_[index] = 0;
            overflow_[index].reset();
            overflow_needs_compact_ = true;
            return;
        }
        const auto last_index = overflow_.size() - 1;
        if (index != last_index) {
            const auto moved_id = overflow_ids_[last_index];
            update_overflow_hash_index(moved_id, last_index, index);
            overflow_ids_[index] = moved_id;
            overflow_[index] = std::move(overflow_[last_index]);
        }
        overflow_ids_.pop_back();
        overflow_.pop_back();
        if (overflow_.empty()) {
            overflow_tombstones_ = 0;
            if (overflow_hash_.capacity() > 64) {
                std::vector<std::uint32_t>().swap(overflow_hash_);
            } else {
                overflow_hash_.clear();
            }
        }
    }

    void compact_overflow_if_idle() noexcept {
        if (snapshot_iteration_depth_ != 0 || !overflow_needs_compact_) {
            return;
        }
        for (std::size_t i = 0; i < overflow_.size();) {
            if (overflow_[i] == nullptr) {
                if (i + 1 != overflow_.size()) {
                    overflow_ids_[i] = overflow_ids_.back();
                    overflow_[i] = std::move(overflow_.back());
                }
                overflow_ids_.pop_back();
                overflow_.pop_back();
                continue;
            }
            ++i;
        }
        overflow_needs_compact_ = false;
        rebuild_overflow_hash();
    }

    std::array<std::uint32_t, inline_capacity> inline_ids_{};
    std::uint8_t inline_active_mask_{0};
    std::array<std::optional<http2_stream_state>, inline_capacity> inline_{};
    std::vector<std::uint32_t> overflow_ids_;
    std::vector<overflow_stream_type> overflow_;
    std::vector<std::uint32_t> overflow_hash_;
    std::size_t overflow_tombstones_{0};
    std::size_t max_streams_{512};
    std::size_t max_push_streams_{384};
    std::size_t size_{0};
    std::size_t push_size_{0};
    std::size_t snapshot_iteration_depth_{0};
    bool overflow_needs_compact_{false};
};

// The local SETTINGS frame of the connection preface. Only a client may
// advertise ENABLE_PUSH=1 (RFC 9113 §6.5.2).
[[nodiscard]] inline std::array<nghttp2_settings_entry, 8> http2_local_settings_entries(bool enable_push, const http2_local_settings& settings) noexcept {
    return {{
        {NGHTTP2_SETTINGS_HEADER_TABLE_SIZE, settings.header_table_size_},
        {NGHTTP2_SETTINGS_ENABLE_PUSH, enable_push ? 1U : 0U},
        {NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS, settings.max_concurrent_streams_},
        {NGHTTP2_SETTINGS_INITIAL_WINDOW_SIZE, settings.initial_window_size_},
        {NGHTTP2_SETTINGS_MAX_FRAME_SIZE, settings.max_frame_size_},
        {NGHTTP2_SETTINGS_MAX_HEADER_LIST_SIZE, settings.max_header_list_size_},
        {NGHTTP2_SETTINGS_ENABLE_CONNECT_PROTOCOL, settings.enable_connect_protocol_},
        {NGHTTP2_SETTINGS_NO_RFC7540_PRIORITIES, 1},
    }};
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

private:
    friend class http2_local_connection_state;

    constexpr http2_local_connection_graceful_drain(std::uint32_t last_stream_id, bool awaiting_round_trip, std::uint32_t round_trip_stream_limit) noexcept :
        last_stream_id_(last_stream_id),
        round_trip_stream_limit_(round_trip_stream_limit),
        awaiting_round_trip_(awaiting_round_trip) {}

    std::uint32_t last_stream_id_;
    std::uint32_t round_trip_stream_limit_;
    bool awaiting_round_trip_;
};

class http2_local_connection_fatal_failure final {
public:
    [[nodiscard]] constexpr http2_error_code error() const noexcept {
        return error_;
    }

private:
    friend class http2_local_connection_state;

    explicit constexpr http2_local_connection_fatal_failure(http2_error_code error) noexcept :
        error_(error) {}

    http2_error_code error_;
};

// The locally initiated connection lifecycle owns its GOAWAY meaning. A graceful
// drain alone carries the advertised stream boundary; a fatal protocol failure
// alone carries an error code and atomically supersedes any earlier drain.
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

    [[nodiscard]] bool begin_graceful_drain(std::uint32_t last_stream_id) noexcept {
        if (open() == nullptr) {
            return false;
        }
        state_ = state_type(http2_local_connection_graceful_drain(last_stream_id, false, last_stream_id));
        return true;
    }

    [[nodiscard]] bool begin_round_trip_drain(std::uint32_t advertised_stream_id, std::uint32_t round_trip_stream_limit) noexcept {
        if (open() == nullptr) {
            return false;
        }
        state_ = state_type(http2_local_connection_graceful_drain(advertised_stream_id, true, round_trip_stream_limit));
        return true;
    }

    [[nodiscard]] bool finish_round_trip_drain(std::uint32_t last_stream_id) noexcept {
        const auto* drain = graceful_drain();
        if (drain == nullptr || !drain->awaiting_round_trip()) {
            return false;
        }
        state_ = state_type(http2_local_connection_graceful_drain(last_stream_id, false, last_stream_id));
        return true;
    }

    void fail(http2_error_code error) noexcept {
        state_ = state_type(http2_local_connection_fatal_failure(error));
    }

private:
    using state_type = std::variant<http2_local_connection_open, http2_local_connection_graceful_drain, http2_local_connection_fatal_failure>;

    state_type state_;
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

class http2_engine final {
public:
    http2_engine(http_connection_role role, const http2_connection_options& options);
    ~http2_engine();
    http2_engine(const http2_engine&) = delete;
    http2_engine& operator=(const http2_engine&) = delete;

    [[nodiscard]] http_connection_role role() const noexcept {
        return role_;
    }

    // --- inbound ---------------------------------------------------------------
    // Feed raw bytes read from the peer. nghttp2 consumes the whole span and
    // buffers any incomplete frame itself. Calling while events remain returns
    // events_pending and consumes nothing; drain peek_event()/consume_event()
    // first. protocol_failure is terminal. DATA events borrow the accepted span
    // until the next consuming feed().
    [[nodiscard]] http2_feed_status feed(std::string_view in);
    template <http_temporary_owning_char_string input_type>
    http2_feed_status feed(input_type&&) = delete;
    // The owner materializes the front event before consuming it, so an exception
    // never consumes the only protocol notification for a stream.
    [[nodiscard]] http2_queued_event* peek_event() & noexcept;
    [[nodiscard]] http2_queued_event* peek_event() && = delete;
    void consume_event() noexcept;

    // Access a tracked stream for validation or snapshot refresh.
    [[nodiscard]] http2_stream_state* stream(std::uint32_t stream_id) & noexcept;
    [[nodiscard]] http2_stream_state* stream(std::uint32_t) && = delete;
    // New outbound work is closed after a fatal connection error.
    [[nodiscard]] http2_stream_state* find_outbound_stream(std::uint32_t stream_id) noexcept;
    [[nodiscard]] http2_stream_receive_status stream_receive_status(std::uint32_t stream_id) const noexcept;

    // --- outbound --------------------------------------------------------------
    [[nodiscard]] http2_output_batch_result drain_output_batch(std::size_t max_bytes, std::string& into, http2_data_output_observer_type observer, void* observer_context);
    [[nodiscard]] bool wants_write() const noexcept {
        return output_.wants_write();
    }

    // A stale/mismatched plan is rejected distinctly before any field or stream
    // mutation. Informational status codes and HTTP/2-unrepresentable control
    // semantics are rejected as well.
    [[nodiscard]] std::variant<http_buffered_response_write_plan, http_response_head_error> submit_response_head(std::uint32_t stream_id, const http_response& response, http_buffered_response_write_plan write_plan);
    [[nodiscard]] std::variant<http_response_stream_commit_plan, http_response_head_error> submit_streaming_response_head(std::uint32_t stream_id, http_response head, http_response_trailer_intent trailer_intent);
    [[nodiscard]] http_data_submit_result submit_data(std::uint32_t stream_id, std::string_view chunk, http2_end_stream end_stream, std::size_t max_payload_bytes);
    [[nodiscard]] http_submit_status submit_interim_response_head(std::uint32_t stream_id, const http_interim_response_head& response);
    [[nodiscard]] std::variant<websocket_extended_connect_negotiation, http_response_head_error> submit_websocket_handshake(std::uint32_t stream_id, const http_request& request, const websocket_handshake_validation_result& validation, websocket_server_handshake_options options);
    [[nodiscard]] http_submit_status submit_connect_response_head(std::uint32_t stream_id, const http_response& response);
    [[nodiscard]] std::variant<http2_request_head_event, http2_push_submit_error> submit_push_promise(std::uint32_t associated_stream_id, const http_request_head_view& request);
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
        return local_draining_;
    }
    [[nodiscard]] bool peer_draining() const noexcept {
        return peer_goaway_.has_value();
    }
    [[nodiscard]] bool draining() const noexcept {
        return local_draining_ || peer_goaway_.has_value();
    }
    [[nodiscard]] bool drain_final() const noexcept {
        return local_drain_final_ || peer_goaway_.has_value();
    }
    [[nodiscard]] bool drained() const noexcept {
        return drain_final() && streams_.size() == 0;
    }
    [[nodiscard]] bool header_block_in_progress() const noexcept {
        return header_block_in_progress_ || header_block_.has_value();
    }
    // Queues the role-specific connection preface (client magic, SETTINGS and the
    // connection WINDOW_UPDATE) exactly once.
    void begin_connection();

    // --- client role -------------------------------------------------------------
    [[nodiscard]] std::size_t available_local_request_streams(std::size_t local_limit) const noexcept;
    [[nodiscard]] std::variant<std::uint32_t, http_submit_status> submit_request_head(const http_request_head_view& request);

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

    // The field block nghttp2 is currently delivering through on_header.
    enum class header_block_kind : std::uint8_t {
        request,
        response,
        request_trailers,
        response_trailers,
        push_promise,
    };
    struct header_block_type final {
        header_block_type(header_block_kind kind, http2_stream_state& stream, std::size_t max_header_list_size) noexcept :
            kind_(kind),
            context_(stream, max_header_list_size) {}

        header_block_kind kind_;
        http2_header_decode_context context_;
        // Response heads: a 1xx keeps its fields separately from the final head.
        std::vector<http_header> informational_fields_;
        std::optional<http_received_status> status_;
        http_response_content_semantics content_semantics_{http_response_content_semantics::with_content};
        bool saw_regular_{false};
        // PUSH_PROMISE on a connected tunnel (RFC 9113 §8.5): decoded, then refused.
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
    void record_callback_failure() noexcept;

    int on_begin_frame(const nghttp2_frame_hd& header);
    // The non-progress frame budget (http2_connection_options::max_non_progress_frames_).
    void charge_non_progress_frame();
    void refund_non_progress_frames(std::size_t data_bytes) noexcept;
    nghttp2_ssize receive_observed(std::string_view input);
    void observe_frame_payload(std::string_view input) noexcept;
    void observe_header(http2_header_observation_phase phase, std::string_view name = {}, std::string_view value = {}) noexcept;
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
    // Validates one decoded field against the active block; false is malformed.
    [[nodiscard]] bool accept_header_field(std::string_view name, std::string_view value);
    void finish_header_block(const nghttp2_frame& frame);
    [[nodiscard]] bool finish_request_head(http2_stream_state& stream);
    [[nodiscard]] bool finish_response_head(http2_stream_state& stream, header_block_type& block);
    [[nodiscard]] bool finish_trailers(http2_stream_state& stream);
    void finish_push_promise(const nghttp2_frame& frame, header_block_type& block);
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

    // Emit message_head (and message_end when the peer already ended the stream).
    void emit_request_headers(http2_stream_state& stream);

    // --- stream lifecycle -------------------------------------------------------
    [[nodiscard]] http2_stream_state* create_stream(std::uint32_t stream_id);
    [[nodiscard]] std::optional<http_submit_status> local_request_admission_error() const noexcept;
    // Queues the staged request fields as the next client stream's HEADERS.
    // A failure consumes neither a stream identifier nor a concurrency slot.
    template <typename prepare_type>
    [[nodiscard]] std::variant<std::uint32_t, http_submit_status> submit_local_request_head(http2_end_stream end_stream, const prepare_type& prepare);
    [[nodiscard]] std::variant<std::uint32_t, http_submit_status> submit_regular_request_head(std::string_view method, std::string_view scheme, std::optional<std::string_view> authority, std::string_view path, std::span<const http_header_view> headers, http_request_content_plan content, http_client_request_expectation expectation, http_request_field_source source);
    [[nodiscard]] std::variant<std::uint32_t, http_submit_status> submit_connect_request_head(std::string_view authority, std::span<const http_header_view> headers, http_request_field_source source);
    [[nodiscard]] std::variant<std::uint32_t, http_submit_status> submit_extended_connect_request_head(std::string_view protocol, std::string_view scheme, std::string_view authority, std::string_view path, std::span<const http_header_view> headers, http_request_field_source source);
    void release_local_request_stream_if_closed(http2_stream_state& stream) noexcept;
    void release_local_request_stream(http2_stream_state& stream) noexcept;
    void retire_stream_if_complete(std::uint32_t stream_id) noexcept;
    [[nodiscard]] bool release_received_data(std::uint32_t stream_id, std::uint32_t bytes);
    // Return consumed receive credit to nghttp2's WINDOW_UPDATE accounting.
    void consume_received(std::uint32_t stream_id, std::size_t bytes);

    // Submits HEADERS for `stream` from the staged field list.
    void submit_header_frames(http2_stream_state& stream, http2_end_stream end_stream);
    [[nodiscard]] std::optional<http_response_head_error> response_head_admission_error(const http2_stream_state* stream, http_status_code status) const noexcept;
    [[nodiscard]] bool commit_final_response_head(http2_stream_state& stream, const http_response& response, const http_framed_response_head_plan& head_plan, http2_end_stream end_stream, std::optional<std::uint64_t> content_length);
    void commit_connect_response_head(http2_stream_state& stream, bool terminal_remote_half);
    void apply_response_priority(http2_stream_state& stream, const http_response_headers& headers);
    // Sends `bytes` (already clamped to both send windows) as DATA within this
    // call; the session drain copies them into output_ before it returns.
    void send_data(std::uint32_t stream_id, std::string_view bytes, http2_end_stream end_stream);
    // Commits the local END_STREAM, then sends it as empty DATA or with the
    // staged trailer fields.
    void end_local_stream(http2_stream_state& stream, bool empty_data);
    [[nodiscard]] http_submit_status submit_extension_frame(http2_frame_type type, std::uint32_t stream_id, http2_extension_payload& payload);
    // nghttp2 DATA source: sizes the next frame from the submitting call's
    // bytes and selects NO_COPY, so append_data_frame copies the payload once,
    // straight into output_. A null source is the empty END_STREAM a rejected
    // client CONNECT owes, which may wait for flow-control credit inside nghttp2.
    static nghttp2_ssize read_outbound_data(nghttp2_session* session, std::int32_t stream_id, std::uint8_t* buffer, std::size_t length, std::uint32_t* data_flags, nghttp2_data_source* source, void* user_data) noexcept;
    // An empty END_STREAM DATA frame needs positive connection and stream send
    // windows (nghttp2 defers zero-window DATA).
    [[nodiscard]] bool can_send_empty_end_stream(std::uint32_t stream_id) const noexcept;
    [[nodiscard]] std::int32_t connection_send_window() const noexcept;
    [[nodiscard]] std::uint32_t peer_setting(nghttp2_settings_id id) const noexcept;

    // Appends an event into reserved capacity and counts it on every stream it names.
    void publish_event(http2_queued_event event);

    // Peer-induced output is bounded without a clock; every limit ends in
    // GOAWAY(ENHANCE_YOUR_CALM). PING ACK, SETTINGS ACK and each RST_STREAM that
    // answers a peer frame count until output fully drains (Go x/net/http2
    // maxQueuedControlFrames); such resets also consume a lifetime budget, as h2
    // max_local_error_reset_streams.
    static constexpr std::uint32_t max_undrained_control_frames = 1000;
    static constexpr std::uint32_t max_peer_error_resets = 1024;
    // Pingora's lifetime bound on malformed server request heads.
    static constexpr std::uint32_t max_malformed_request_streams = 32;
    // CONTINUATION frames following one HEADERS/PUSH_PROMISE (CVE-2024-27316).
    static constexpr std::size_t max_continuation_frames = 1024;
    // Units one stream-advancing frame returns to the non-progress budget, plus
    // one per KiB of its DATA payload: WINDOW_UPDATE traffic scales with the
    // bytes delivered (Go x/net/http2 refreshes per 4 KiB, Envoy allows 10
    // WINDOW_UPDATEs per DATA frame sent).
    static constexpr std::uint32_t non_progress_frame_refund = 16;
    static constexpr std::size_t non_progress_refund_data_bytes = 1024;

    // Owner/local resets do not count against peer-induced budgets.
    void submit_owner_reset(std::uint32_t stream_id, http2_error_code error);
    // A stream error found in Ruvia's semantics: RST_STREAM and a local close event.
    void reset_stream_for_peer_error(std::uint32_t stream_id, http2_error_code error);

    enum class close_notification_type : std::uint8_t { emit_event,
        owner_already_knows };
    bool close_stream_impl(std::uint32_t stream_id, http_stream_close_source source, http2_error_code error, close_notification_type notification);
    bool close_stream(std::uint32_t stream_id, http_stream_close_source source, http2_error_code error);
    void finish_drain_round_trip();
    void begin_final_drain();
    void submit_goaway(std::uint32_t last_stream_id);

    http_c_library_memory memory_;
    nghttp2_mem memory_table_;
    std::unique_ptr<nghttp2_session, session_deleter> session_;
    http2_output_buffer output_;
    outbound_data_type outbound_data_;
    http2_field_list fields_;
    http2_stream_table streams_;
    // RFC 9218 priority signals received for streams the peer has not opened yet.
    struct idle_priority_entry final {
        std::uint32_t stream_id_{0};
        http_priority_fields fields_{};
    };
    std::vector<idle_priority_entry> priorities_;
    std::vector<http2_queued_event> events_;
    std::size_t event_offset_{0};
    std::vector<std::uint32_t> owner_resets_;
    std::string extension_payload_;
    std::optional<header_block_type> header_block_;
    // A PUSH_PROMISE's request decodes into scratch storage; the promised
    // stream's own receive state awaits the pushed response.
    std::optional<http2_stream_state> push_scratch_;
    std::uint32_t push_associated_stream_id_{0};
    std::exception_ptr callback_failure_;

    http2_local_connection_state local_connection_state_;
    http2_local_settings local_settings_{};
    http_connection_role role_{http_connection_role::server};
    http_request_target_policy request_target_policy_{http_request_target_policy::strict_rfc3986};
    bool enable_push_{false};
    bool receive_origin_advertisements_{false};
    bool receive_frame_metadata_{false};
    http2_frame_observer_type frame_observer_{nullptr};
    http2_header_observer_type header_observer_{nullptr};
    void* observer_context_{nullptr};
    http2_frame_metadata observed_frame_{};
    std::uint64_t observed_next_sequence_{0};
    std::uint64_t observed_header_sequence_{0};
    std::size_t observed_field_index_{0};
    std::uint32_t observed_header_stream_{0};
    std::size_t observed_payload_remaining_{0};
    std::size_t observed_payload_offset_{0};
    std::array<unsigned char, 6> observed_scalar_{};
    std::size_t observed_scalar_size_{0};
    bool observed_headers_padding_{false};
    bool started_{false};
    // The peer's SETTINGS in force, captured when each SETTINGS frame is
    // applied; empty until the first one.
    std::optional<http2_peer_settings> peer_settings_{};
    bool header_block_in_progress_{false};
    bool liveness_ping_outstanding_{false};
    bool local_draining_{false};
    bool local_drain_final_{false};
    std::uint32_t last_peer_stream_id_{0};
    std::uint32_t highest_peer_stream_id_{0};
    std::uint32_t active_local_request_streams_{0};
    std::optional<http2_goaway_event> peer_goaway_;
    std::size_t header_block_bytes_{0};

    std::uint32_t malformed_request_streams_{0};
    std::uint64_t peer_reset_streams_{0};
    std::uint64_t completed_responses_{0};
    std::uint32_t undrained_control_frames_{0};
    std::uint32_t max_non_progress_frames_{0};
    std::uint32_t non_progress_frames_{0};
    std::uint64_t received_stream_progress_{0};
    std::uint32_t peer_error_resets_{0};
};

}  // namespace ruvia::detail
