#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <nghttp3/nghttp3.h>

#include "multiplexed/http_binary_message.h"
#include "multiplexed/http_c_library_memory.h"
#include "ruvia/detail/indexed_stream_table.h"
#include "ruvia/http3_connection.h"
#include "ruvia/http3_observation.h"
#include "ruvia/http_connection_advertisement.h"
#include "ruvia/http_field_section_budget.h"
#include "ruvia/http_multiplexed_stream.h"

namespace ruvia::detail {

class binary_stream_state;

// The stream type and both frame header integers can each span several reads.
class http3_varint_reader final {
public:
    [[nodiscard]] bool partial() const noexcept {
        return remaining_ != 0;
    }

    [[nodiscard]] unsigned remaining_bytes() const noexcept {
        return remaining_;
    }

    [[nodiscard]] std::optional<std::uint64_t> take(std::span<const std::byte>& bytes) noexcept {
        while (!bytes.empty()) {
            const auto byte = std::to_integer<unsigned>(bytes.front());
            bytes = bytes.subspan(1);
            if (!partial()) {
                remaining_ = 1U << (byte >> 6);
                value_ = byte & 0x3fU;
            } else {
                value_ = (value_ << 8) | byte;
            }
            if (--remaining_ == 0) {
                return value_;
            }
        }
        return std::nullopt;
    }

private:
    std::uint64_t value_{0};
    unsigned remaining_{0};
};

// RFC 9114 §7.1: consume frame headers and pass through payload slices without buffering.
class http3_frame_scanner final {
public:
    [[nodiscard]] bool receiving_headers() const noexcept {
        return phase_ != phase::frame_type && type_ == static_cast<std::uint64_t>(http3_frame_type::headers);
    }

    [[nodiscard]] bool partial_frame() const noexcept {
        return phase_ != phase::frame_type || integer_.partial();
    }

    [[nodiscard]] std::uint64_t remaining_payload() const noexcept {
        return remaining_;
    }

    // nghttp3 rejects unsupported push as soon as it sees a complete
    // length. Keep its last byte until the push ID is complete.
    std::optional<std::byte> deferred_push_length_;

    [[nodiscard]] int push_id_error(std::span<const std::byte> payload) noexcept {
        if (!integer_.partial()) {
            const auto width = 1U << (std::to_integer<unsigned>(payload.front()) >> 6);
            const auto length = remaining_ + payload.size();
            if (width > length || (type_ == static_cast<std::uint64_t>(http3_frame_type::cancel_push) && width != length)) {
                return NGHTTP3_ERR_H3_FRAME_ERROR;
            }
        }
        // No push ID is allowed, but FIN within an otherwise well-sized
        // ID truncates the frame (RFC 9114 §7.1), not an ID we received.
        return integer_.take(payload) ? NGHTTP3_ERR_H3_ID_ERROR : 0;
    }

    // A payload consumer can stop at a frame boundary by returning false.
    // The result is the number of bytes left for the next scan.
    template <typename observe_frame_type, typename observe_payload_type>
    std::size_t scan(std::span<const std::byte> bytes, observe_frame_type&& observe_frame, observe_payload_type&& observe_payload) {
        while (!bytes.empty()) {
            if (phase_ == phase::payload) {
                const auto take = static_cast<std::size_t>((std::min)(remaining_, static_cast<std::uint64_t>(bytes.size())));
                const auto slice = bytes.first(take);
                bytes = bytes.subspan(take);
                remaining_ -= take;
                const bool ended = remaining_ == 0;
                if (ended) {
                    phase_ = phase::frame_type;
                }
                if (!observe_payload(type_, slice, ended)) {
                    return bytes.size();
                }
                continue;
            }
            const auto value = integer_.take(bytes);
            if (!value) {
                return 0;
            }
            if (phase_ == phase::frame_type) {
                type_ = *value;
                phase_ = phase::frame_length;
            } else {
                remaining_ = *value;
                observe_frame(type_, remaining_);
                if (remaining_ == 0) {
                    phase_ = phase::frame_type;
                    if (!observe_payload(type_, {}, true)) {
                        return bytes.size();
                    }
                } else {
                    phase_ = phase::payload;
                }
            }
        }
        return 0;
    }

private:
    enum class phase : std::uint8_t {
        frame_type,
        frame_length,
        payload,
    };

    http3_varint_reader integer_;
    std::uint64_t type_{0};
    std::uint64_t remaining_{0};
    phase phase_{phase::frame_type};
};

// Charge and observe QPACK fields before nghttp3's HTTP validator can drop
// them. Keep only the information the HTTP callbacks cannot reconstruct.
class http3_raw_header_inspector final {
    struct rcbuf_deleter final {
        void operator()(nghttp3_rcbuf* buffer) const noexcept {
            nghttp3_rcbuf_decref(buffer);
        }
    };
    using rcbuf_owner = std::unique_ptr<nghttp3_rcbuf, rcbuf_deleter>;

public:
    struct section_report final {
        bool rejected_{false};
        bool final_response_has_length_{false};
        rcbuf_owner connect_length_;
        http_field_section_budget trailer_budget_{http_trailer_section_budget()};
    };

    http3_raw_header_inspector(http_connection_role role, const http3_settings& settings, const http3_observers& observers, bool receive_origin_advertisements, http_c_library_memory& memory, const nghttp3_mem& memory_table) noexcept;
    ~http3_raw_header_inspector() = default;
    http3_raw_header_inspector(const http3_raw_header_inspector&) = delete;
    http3_raw_header_inspector& operator=(const http3_raw_header_inspector&) = delete;
    http3_raw_header_inspector(http3_raw_header_inspector&&) = delete;
    http3_raw_header_inspector& operator=(http3_raw_header_inspector&&) = delete;

    struct stream_input final {
        bool saw_headers_{false};
        std::optional<std::byte> resume_;
        std::size_t deferred_bytes_{0};
        std::size_t trailing_bytes_{0};
        std::optional<http_origin_advertisement> origin_;
        std::vector<std::int64_t> resumed_interims_;
    };

    void extend_client_stream_limit(std::uint64_t limit) noexcept {
        client_stream_limit_ = (std::max)(client_stream_limit_, limit);
    }

    [[nodiscard]] std::uint64_t client_stream_limit() const noexcept {
        return client_stream_limit_;
    }

    [[nodiscard]] bool field_limit_present() const noexcept {
        return (setting_ids_ & setting_bit(0x06)) != 0;
    }

    // Returns 0 or a negative nghttp3 error code from frame or QPACK inspection.
    [[nodiscard]] int inspect_stream(std::int64_t stream_id, std::span<const std::byte> bytes, const binary_stream_state* message, bool awaiting_response, stream_input& input);
    [[nodiscard]] bool unidirectional_finished(std::int64_t stream_id) const noexcept;
    [[nodiscard]] bool finish_before_stream_type(std::int64_t stream_id);
    [[nodiscard]] bool fin_before_final_headers(std::int64_t stream_id) const noexcept;
    [[nodiscard]] int inspect_fin(std::int64_t stream_id) const noexcept;
    [[nodiscard]] bool has_request_streams() const noexcept {
        return !bidi_streams_.empty();
    }
    [[nodiscard]] bool receiving_headers(std::int64_t stream_id) const noexcept;
    [[nodiscard]] bool qpack_blocked(std::int64_t stream_id) const noexcept;
    void abort_stream_read(std::int64_t stream_id) noexcept;
    void erase_unidirectional(std::int64_t stream_id) noexcept;
    void erase_bidirectional(std::int64_t stream_id) noexcept;
    [[nodiscard]] section_report take_section(std::int64_t stream_id) noexcept;

private:
    struct uni_stream_state final {
        http3_varint_reader type_;
        bool finished_{false};
    };
    using uni_scanner_table = indexed_stream_table<std::int64_t, uni_stream_state>;

    struct qpack_decoder_deleter final {
        void operator()(nghttp3_qpack_decoder* decoder) const noexcept {
            nghttp3_qpack_decoder_del(decoder);
        }
    };

    struct qpack_sctx_deleter final {
        void operator()(nghttp3_qpack_stream_context* context) const noexcept {
            nghttp3_qpack_stream_context_del(context);
        }
    };

    enum class section_phase : std::uint8_t {
        head,
        head_1xx,
        connect_head,
        trailers,
    };

    // Frame ordering can advance even while QPACK is blocked on an earlier section.
    enum class wire_phase : std::uint8_t {
        heads,
        content,
        trailers,
    };

    enum class connect_phase : std::uint8_t {
        none,
        awaiting_response,
        tunnel,
    };

    struct bidi_stream_state final {
        bidi_stream_state(std::int64_t id, std::uint64_t field_limit) noexcept :
            id_(id),
            field_size_(field_limit) {}

        const std::int64_t id_;
        http3_frame_scanner frame_scanner_;
        std::unique_ptr<nghttp3_qpack_stream_context, qpack_sctx_deleter> qpack_sctx_;
        std::string blocked_headers_;
        // Boundaries between queued HEADERS; a single blocked section needs no index.
        std::vector<std::size_t> blocked_boundaries_;
        binary_field_section_size field_size_;
        http_field_section_budget trailer_budget_{http_trailer_section_budget()};
        std::size_t field_count_{0};
        std::size_t accepted_sections_{0};
        // Before DATA, a blocked response HEADERS might be interim, final or trailers.
        std::size_t unresolved_response_heads_{0};
        rcbuf_owner connect_length_;
        section_phase phase_{section_phase::head};
        wire_phase wire_phase_{wire_phase::heads};
        connect_phase connect_{connect_phase::none};
        bool rejected_{false};
        bool final_response_has_length_{false};
        bool blocked_{false};
        bool blocked_fin_{false};
        bool read_aborted_{false};

        [[nodiscard]] bool awaiting_final_headers() const noexcept {
            return phase_ == section_phase::head && wire_phase_ == wire_phase::heads && !blocked_ && !rejected_ && !read_aborted_ && !frame_scanner_.partial_frame();
        }
    };

    [[nodiscard]] nghttp3_qpack_decoder* ensure_decoder();
    void discard_decoder_stream();
    void record_protocol_error(int error) noexcept {
        if (protocol_error_ == 0 && error < 0) {
            protocol_error_ = error;
        }
    }
    void observe_frame(std::int64_t stream_id, std::uint64_t type, std::uint64_t length) noexcept;
    void inspect_push_id(http3_frame_scanner& scanner, std::span<const std::byte> payload, stream_input& input) noexcept;
    void inspect_unidirectional(std::int64_t stream_id, std::span<const std::byte> bytes, stream_input& input);
    // Track only understood identifiers. Unknown settings are ignored even
    // if repeated; retaining arbitrary extension IDs would need unbounded space.
    [[nodiscard]] static constexpr std::uint64_t setting_bit(std::uint64_t id) noexcept {
        switch (id) {
            case 0x01:  // QPACK_MAX_TABLE_CAPACITY
            case 0x06:  // MAX_FIELD_SECTION_SIZE
            case 0x07:  // QPACK_BLOCKED_STREAMS
            case 0x08:  // ENABLE_CONNECT_PROTOCOL
            case 0x33:  // H3_DATAGRAM
                return std::uint64_t{1} << id;
            default:
                return 0;
        }
    }
    enum class settings_phase : std::uint8_t {
        identifier,
        value,
        boolean_value,
        rejected_value,
        complete,
    };
    void inspect_settings(std::span<const std::byte> payload, bool ended) noexcept;
    void inspect_origin(std::span<const std::byte> bytes, bool ended, stream_input& input);
    void feed_qpack_encoder(std::span<const std::byte> payload, stream_input& input);
    void observe_field(bidi_stream_state& stream, http_field_observation_phase phase, std::string_view name = {}, std::string_view value = {}) const noexcept;
    void check_raw_qpack_field(bidi_stream_state& stream, std::string_view name, rcbuf_owner value_buffer) noexcept;
    [[nodiscard]] bool decode_qpack_span(bidi_stream_state& stream, std::span<const std::byte> input, bool fin, std::size_t& consumed);
    void inspect_qpack_headers(bidi_stream_state& stream, std::span<const std::byte> bytes, bool frame_ended);
    void drain_blocked_streams(stream_input& input);
    void clear_blocked(bidi_stream_state& stream) noexcept;

    http_connection_role role_;
    const http3_settings& settings_;
    const http3_observers& observers_;
    bool receive_origin_advertisements_;
    http_c_library_memory* memory_;
    const nghttp3_mem* memory_table_;
    int protocol_error_{0};
    http3_frame_scanner control_scanner_;
    http3_varint_reader control_integer_;
    std::uint64_t max_push_id_{0};
    std::uint64_t client_stream_limit_{0};
    std::uint64_t setting_ids_{0};
    settings_phase settings_phase_{settings_phase::identifier};
    bool priority_id_pending_{false};
    struct origin_state final {
        http_origin_advertisement advertisement_;
        std::string partial_;
        std::uint64_t total_{0};
        std::size_t length_{0};
        unsigned prefix_bytes_{0};
    };
    origin_state origin_;
    std::optional<std::int64_t> peer_control_stream_id_;
    std::optional<std::int64_t> qpack_encoder_stream_id_;
    std::optional<std::int64_t> peer_qpack_decoder_stream_id_;
    // Destroy bidi_streams_ (which own qpack_sctx_) before decoder_.
    std::unique_ptr<nghttp3_qpack_decoder, qpack_decoder_deleter> decoder_;
    indexed_stream_table<std::int64_t, bidi_stream_state> bidi_streams_;
    std::unique_ptr<uni_scanner_table> uni_scanners_;
    std::vector<http_stream_id> blocked_streams_;
    std::uint64_t frame_observation_sequence_{0};
};

}  // namespace ruvia::detail
