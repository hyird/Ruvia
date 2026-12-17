#pragma once

#ifdef RUVIA_ENABLE_HTTP2

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "ruvia/byte_view.h"
#include "ruvia/http2_frame.h"
#include "ruvia/http_observation.h"
#include "ruvia/http_protocol.h"

namespace ruvia {

inline constexpr std::size_t http2_max_frame_settings_entries = 32;

struct http2_setting_entry final {
    http2_setting_id id_{http2_setting_id::header_table_size};
    std::uint32_t value_{0};
};

// Raw RFC 9113 §5.3.2 dependency/weight (1..256) metadata from a HEADERS frame
// carrying the PRIORITY flag; informational only and does not imply a
// scheduling policy. Standalone PRIORITY frames (deprecated in RFC 9113 §6.3)
// do not produce this event.
struct http2_received_priority final {
    http_stream_id stream_id_{0};
    http_stream_id stream_dependency_{0};
    std::uint16_t weight_{0};
    bool exclusive_{false};
};

// A complete received frame, before its final payload fragment is processed.
// observation_sequence_ starts at zero after the preface and counts frame
// headers exposed by nghttp2, in wire order (including ACK, unknown extensions,
// PRIORITY and CONTINUATION). Frames discarded before nghttp2's begin-frame
// callback (for example DATA on an already reset stream) are not exposed or
// counted. Neither transport reads nor
// the preface are counted. Observation does not imply acceptance: protocol
// validation and mandatory rejection still run unchanged afterwards.
struct http2_frame_metadata final {
    std::uint64_t observation_sequence_{0};
    std::uint32_t payload_length_{0};
    http_stream_id stream_id_{0};
    http2_frame_type type_{http2_frame_type::data};
    // Protocol flags exposed by nghttp2; undefined/reserved flag bits may have
    // been removed by that parser. Not a second interpretation of wire bytes.
    std::uint8_t flags_{0};
    // Raw SETTINGS entries in wire order, including unknown and duplicate IDs.
    // ACK SETTINGS have no entries. Oversize SETTINGS are still rejected by the
    // protocol core; settings_complete_ is false if the fixed observation budget
    // cannot represent the payload, or its size is not a multiple of six.
    std::array<http2_setting_entry, http2_max_frame_settings_entries> settings_{};
    std::size_t settings_count_{0};
    bool settings_complete_{true};
    std::optional<std::uint32_t> window_increment_{};
    // HEADERS with PRIORITY and standalone PRIORITY, never a scheduling policy.
    std::optional<http2_received_priority> priority_{};

    [[nodiscard]] std::span<const http2_setting_entry> settings() const& noexcept RUVIA_LIFETIMEBOUND {
        return {settings_.data(), settings_count_};
    }
    std::span<const http2_setting_entry> settings() const&& = delete;
};

enum class http2_header_observation_phase : std::uint8_t {
    begin,
    field,
    end,
};

// HPACK decoder facts, not reconstructed request fields. begin is delivered
// before HTTP field validation; field follows HPACK emission and precedes HTTP
// validation, including for a field that causes rejection. end means HPACK
// completed (not that HTTP semantics accepted the section). Rejected sections
// may have no end and nghttp2 may suppress their remaining field callbacks.
// HEADERS/PUSH_PROMISE starts a section; CONTINUATION does not start a new one.
// name_/value_ borrow decoder storage only for this callback. Empty on begin/end.
struct http2_header_metadata final {
    std::uint64_t first_frame_observation_sequence_{0};
    std::uint64_t frame_observation_sequence_{0};
    http_stream_id stream_id_{0};
    std::size_t field_index_{0};
    http2_header_observation_phase phase_{http2_header_observation_phase::begin};
    std::string_view name_{};
    std::string_view value_{};
};

// Invoked synchronously inside feed(), never from next_event(). Observers must
// not mutate, re-enter, move or destroy this connection until feed() returns.
// The context is borrowed for the lifetime of the connection. nullptr disables
// its observer with no input retention, extra allocation or framing work.
using http2_frame_observer = void (*)(void*, const http2_frame_metadata&) noexcept;
using http2_header_observer = void (*)(void*, const http2_header_metadata&) noexcept;

// Collects HTTP/2 frame and HPACK header observations up to the end of the
// client's first request header block and builds the standard Akamai HTTP/2
// fingerprint string: "SETTINGS|WINDOW_UPDATE|PRIORITY|PSEUDO_HEADER_ORDER".
class http2_fingerprint_collector final {
public:
    explicit http2_fingerprint_collector(http_fingerprint_options options = {}) noexcept;

    void observe_frame(const http2_frame_metadata& frame) noexcept;
    void observe_header(const http2_header_metadata& header) noexcept;
    void reset() noexcept;

    static void on_frame(void* context, const http2_frame_metadata& frame) noexcept {
        static_cast<http2_fingerprint_collector*>(context)->observe_frame(frame);
    }
    static void on_header(void* context, const http2_header_metadata& header) noexcept {
        static_cast<http2_fingerprint_collector*>(context)->observe_header(header);
    }

    [[nodiscard]] constexpr bool complete() const noexcept {
        return phase_ == phase::complete;
    }
    [[nodiscard]] constexpr bool failed() const noexcept {
        return phase_ == phase::failed;
    }
    [[nodiscard]] std::string_view fingerprint() const& noexcept RUVIA_LIFETIMEBOUND {
        return phase_ == phase::complete ? fingerprint_.view() : std::string_view{};
    }
    std::string_view fingerprint() const&& = delete;
    [[nodiscard]] std::string take_fingerprint() && {
        if (phase_ != phase::complete) {
            return {};
        }
        std::string result(fingerprint_.view());
        fingerprint_.clear();
        return result;
    }

private:
    enum class phase : std::uint8_t {
        collecting,
        complete,
        failed,
    };

    detail::bounded_fingerprint_text<1024> settings_{};
    detail::bounded_fingerprint_text<1024> priorities_{};
    detail::bounded_fingerprint_text<128> pseudo_headers_{};
    detail::bounded_fingerprint_text<2240> fingerprint_{};
    std::size_t max_frames_{32};
    std::size_t max_bytes_{16384};
    std::size_t frames_seen_{0};
    std::size_t bytes_seen_{0};
    std::uint32_t window_update_{0};
    http_stream_id first_request_stream_id_{0};
    bool has_window_update_{false};
    bool saw_regular_header_{false};
    phase phase_{phase::collecting};
};

}  // namespace ruvia

#endif  // RUVIA_ENABLE_HTTP2
