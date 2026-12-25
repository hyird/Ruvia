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
#include "ruvia/http3_observation.h"
#include "ruvia/http_multiplexed_stream.h"

namespace ruvia::detail {

// Reads HTTP/3 frame headers (RFC 9114 §7.1) and optional frame/QPACK-encoder
// payload slices off one stream without buffering: a varint split
// across inputs is accumulated in place. Unidirectional streams other than
// control (0x00, when observed) and QPACK encoder (0x02) are ignored after
// their stream type.
class http3_frame_scanner final {
public:
    enum class mode : std::uint8_t {
        bidirectional,
        unidirectional_observe_control,
        unidirectional_qpack_only,
        ignored,
    };

    static constexpr std::uint64_t qpack_encoder_payload_type = (~std::uint64_t{0});

    explicit http3_frame_scanner(mode scan_mode = mode::bidirectional) noexcept :
        phase_(scan_mode == mode::bidirectional ? phase::frame_type : (scan_mode == mode::ignored ? phase::ignored : phase::stream_type)),
        observe_control_(scan_mode == mode::unidirectional_observe_control) {}

    [[nodiscard]] bool is_qpack_encoder() const noexcept {
        return phase_ == phase::qpack_encoder;
    }

    template <typename observe_frame_type, typename observe_payload_type>
    void scan(std::span<const std::byte> bytes, observe_frame_type&& observe_frame, observe_payload_type&& observe_payload) {
        std::size_t offset = 0;
        while (offset < bytes.size() && phase_ != phase::ignored) {
            if (phase_ == phase::qpack_encoder) {
                observe_payload(qpack_encoder_payload_type, bytes.subspan(offset), false);
                return;
            }
            if (phase_ == phase::payload) {
                const auto take = static_cast<std::size_t>((std::min)(remaining_, static_cast<std::uint64_t>(bytes.size() - offset)));
                const auto slice = bytes.subspan(offset, take);
                offset += take;
                remaining_ -= take;
                const bool ended = remaining_ == 0;
                if (ended) {
                    phase_ = phase::frame_type;
                }
                observe_payload(type_, slice, ended);
                continue;
            }
            const auto byte = static_cast<std::uint8_t>(bytes[offset++]);
            if (varint_size_ == 0) {
                varint_size_ = static_cast<std::uint8_t>(1U << (byte >> 6));
                value_ = byte & 0x3fU;
                varint_read_ = 1;
            } else {
                value_ = (value_ << 8) | byte;
                ++varint_read_;
            }
            if (varint_read_ != varint_size_) {
                continue;
            }
            varint_size_ = 0;
            if (phase_ == phase::stream_type) {
                // RFC 9114 §6.2.1 / RFC 9204 §4.2: track control (0x00) frames
                // only when frame observation is active, and QPACK encoder (0x02)
                // stream bytes.
                if (value_ == 0) {
                    phase_ = observe_control_ ? phase::frame_type : phase::ignored;
                } else if (value_ == 2) {
                    phase_ = phase::qpack_encoder;
                } else {
                    phase_ = phase::ignored;
                }
            } else if (phase_ == phase::frame_type) {
                type_ = value_;
                phase_ = phase::frame_length;
            } else {
                remaining_ = value_;
                observe_frame(type_, value_);
                if (remaining_ == 0) {
                    phase_ = phase::frame_type;
                    observe_payload(type_, {}, true);
                } else {
                    phase_ = phase::payload;
                }
            }
        }
    }

private:
    enum class phase : std::uint8_t {
        stream_type,
        frame_type,
        frame_length,
        payload,
        qpack_encoder,
        ignored,
    };

    phase phase_;
    bool observe_control_{false};
    std::uint8_t varint_size_{0};
    std::uint8_t varint_read_{0};
    std::uint64_t value_{0};
    std::uint64_t type_{0};
    std::uint64_t remaining_{0};
};

struct http3_raw_header_inspector_config final {
    http_connection_role role_{http_connection_role::server};
    std::uint64_t max_field_section_size_{0};
    std::size_t qpack_max_dtable_capacity_{0};
    std::size_t qpack_blocked_streams_{0};
    http3_frame_observer frame_observer_{nullptr};
    http3_field_observer field_observer_{nullptr};
    void* observer_context_{nullptr};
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
        rcbuf_owner connect_length_;
    };

    http3_raw_header_inspector(const http3_raw_header_inspector_config& config, http_c_library_memory& memory, const nghttp3_mem& memory_table) noexcept;
    ~http3_raw_header_inspector() = default;
    http3_raw_header_inspector(const http3_raw_header_inspector&) = delete;
    http3_raw_header_inspector& operator=(const http3_raw_header_inspector&) = delete;
    http3_raw_header_inspector(http3_raw_header_inspector&&) = delete;
    http3_raw_header_inspector& operator=(http3_raw_header_inspector&&) = delete;

    // Returns 0 or a negative nghttp3 error code if the shadow QPACK decoder
    // encountered a non-NOMEM protocol/fatal failure.
    [[nodiscard]] int inspect_stream(std::int64_t stream_id, std::span<const std::byte> bytes, bool track_bidi_stream, bool read_aborted);
    void abort_stream_read(std::int64_t stream_id) noexcept;
    void erase_unidirectional(std::int64_t stream_id) noexcept;
    void erase_bidirectional(std::int64_t stream_id) noexcept;
    [[nodiscard]] section_report take_section(std::int64_t stream_id) noexcept;

private:
    using uni_scanner_table = indexed_stream_table<std::int64_t, http3_frame_scanner>;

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

    struct bidi_stream_state final {
        bidi_stream_state(std::int64_t id, std::uint64_t field_limit) noexcept :
            id_(id),
            field_size_(field_limit) {}

        const std::int64_t id_;
        http3_frame_scanner frame_scanner_{http3_frame_scanner::mode::bidirectional};
        std::unique_ptr<nghttp3_qpack_stream_context, qpack_sctx_deleter> qpack_sctx_;
        std::string blocked_headers_;
        // Boundaries between queued HEADERS; a single blocked section needs no index.
        std::vector<std::size_t> blocked_boundaries_;
        binary_field_section_size field_size_;
        std::size_t field_count_{0};
        std::size_t accepted_sections_{0};
        rcbuf_owner connect_length_;
        section_phase phase_{section_phase::head};
        bool rejected_{false};
        bool blocked_{false};
        bool blocked_fin_{false};
        bool read_aborted_{false};
    };

    [[nodiscard]] nghttp3_qpack_decoder* ensure_decoder();
    void discard_decoder_stream();
    void record_protocol_error(int error) noexcept {
        if (protocol_error_ == 0 && error < 0) {
            protocol_error_ = error;
        }
    }
    void observe_frame(std::int64_t stream_id, std::uint64_t type, std::uint64_t length) noexcept;
    void inspect_unidirectional(std::int64_t stream_id, std::span<const std::byte> bytes);
    void feed_qpack_encoder(std::span<const std::byte> payload);
    void observe_field(bidi_stream_state& stream, http3_field_observation_phase phase, std::string_view name = {}, std::string_view value = {}) const noexcept;
    void check_raw_qpack_field(bidi_stream_state& stream, std::string_view name, rcbuf_owner value_buffer) noexcept;
    [[nodiscard]] bool decode_qpack_span(bidi_stream_state& stream, std::span<const std::byte> input, bool fin, std::size_t& consumed);
    void inspect_qpack_headers(bidi_stream_state& stream, std::span<const std::byte> bytes, bool frame_ended);
    void drain_blocked_streams();
    void clear_blocked(bidi_stream_state& stream) noexcept;

    http_connection_role role_;
    std::uint64_t max_field_section_size_;
    std::size_t qpack_max_dtable_capacity_;
    std::size_t qpack_blocked_streams_;
    http_c_library_memory* memory_;
    const nghttp3_mem* memory_table_;
    http3_frame_observer frame_observer_;
    http3_field_observer field_observer_;
    void* observer_context_;
    int protocol_error_{0};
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
