#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include <nghttp3/nghttp3.h>

#include "http3_control_extension.h"
#include "http_c_library_memory.h"
#include "indexed_stream_table.h"
#include "ruvia/http3_observation.h"
#include "ruvia/http_multiplexed_stream.h"

namespace ruvia::detail {

struct http3_raw_header_inspector_config final {
    http_connection_role role_{http_connection_role::server};
    std::uint64_t max_field_section_size_{0};
    std::size_t qpack_max_dtable_capacity_{0};
    std::size_t qpack_blocked_streams_{0};
    http3_frame_observer frame_observer_{nullptr};
    void* observer_context_{nullptr};
    bool capture_rejected_field_{false};
};

// Isolates the parallel shadow QPACK decoder and HTTP/3 frame scanner from the
// core connection engine. nghttp3's internal HTTP validator silently strips
// some malformed header fields via NGHTTP3_ERR_REMOVE_HTTP_HEADER instead of
// surfacing them; this component scans raw frames, feeds a shadow QPACK
// decoder, reports wire-order frame observations, and flags malformed headers
// so the connection rejects them fail-closed at section end.
class http3_raw_header_inspector final {
public:
    struct rejection_report final {
        bool rejected_{false};
        std::optional<std::pair<std::string, std::string>> observed_field_{};
    };

    http3_raw_header_inspector(const http3_raw_header_inspector_config& config, http_c_library_memory& memory, const nghttp3_mem& memory_table);
    ~http3_raw_header_inspector() = default;
    http3_raw_header_inspector(const http3_raw_header_inspector&) = delete;
    http3_raw_header_inspector& operator=(const http3_raw_header_inspector&) = delete;
    http3_raw_header_inspector(http3_raw_header_inspector&&) = delete;
    http3_raw_header_inspector& operator=(http3_raw_header_inspector&&) = delete;

    void inspect_stream(std::int64_t stream_id, std::span<const std::byte> bytes, bool track_bidi_stream, bool read_aborted);
    void abort_stream_read(std::int64_t stream_id) noexcept;
    void erase_unidirectional(std::int64_t stream_id) noexcept;
    void erase_bidirectional(std::int64_t stream_id) noexcept;
    [[nodiscard]] rejection_report consume_rejection(std::int64_t stream_id) noexcept;

private:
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
        trailers,
    };

    struct bidi_stream_state final {
        explicit bidi_stream_state(std::int64_t id) noexcept :
            id_(id) {}

        const std::int64_t id_;
        http3_received_frame_scanner frame_scanner_{true};
        std::unique_ptr<nghttp3_qpack_stream_context, qpack_sctx_deleter> qpack_sctx_;
        std::string blocked_headers_;
        std::optional<std::pair<std::string, std::string>> rejected_field_;
        section_phase phase_{section_phase::head};
        bool rejected_{false};
        bool blocked_{false};
        bool blocked_fin_{false};
        bool read_aborted_{false};
    };

    void observe_frame(std::int64_t stream_id, std::uint64_t type, std::uint64_t length) noexcept;
    void check_raw_qpack_field(bidi_stream_state& stream, std::string_view name, std::string_view value);
    void inspect_qpack_headers(bidi_stream_state& stream, std::span<const std::byte> bytes, bool frame_ended);
    void drain_blocked_streams();
    void clear_blocked(bidi_stream_state& stream) noexcept;

    http_connection_role role_;
    std::uint64_t max_field_section_size_;
    http_c_library_memory* memory_;
    const nghttp3_mem* memory_table_;
    http3_frame_observer frame_observer_;
    void* observer_context_;
    bool capture_rejected_field_;
    // Destroy bidi_streams_ (which own qpack_sctx_) before decoder_.
    std::unique_ptr<nghttp3_qpack_decoder, qpack_decoder_deleter> decoder_;
    indexed_stream_table<std::int64_t, bidi_stream_state> bidi_streams_;
    indexed_stream_table<std::int64_t, http3_received_frame_scanner> uni_scanners_;
    std::size_t blocked_stream_count_{0};
    std::uint64_t frame_observation_sequence_{0};
};

}  // namespace ruvia::detail
