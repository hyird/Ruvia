#pragma once

#ifdef RUVIA_ENABLE_HTTP3

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "ruvia/byte_view.h"
#include "ruvia/http_observation.h"
#include "ruvia/http_protocol.h"

namespace ruvia {

// HTTP/3 frame types (RFC 9114 §7.2, RFC 9412 §2, RFC 9218 §7.2). A frame
// type outside this list, including the reserved ones of §7.2.8, keeps its
// exact value.
enum class http3_frame_type : std::uint64_t {
    data = 0x0,
    headers = 0x1,
    cancel_push = 0x3,
    settings = 0x4,
    push_promise = 0x5,
    goaway = 0x7,
    origin = 0xc,
    max_push_id = 0xd,
    priority_update_request = 0xf0700,
    priority_update_push = 0xf0701,
};

// A frame header the codec read on a request stream or on the peer's control
// stream (RFC 9114 §7.1), before the frame's payload is processed.
// observation_sequence_ counts the observed frame headers of the connection
// from zero, in the order read_stream() received them. Unknown and reserved
// types are observed with their exact value. Observation does not imply
// acceptance: validation and the mandatory error handling still run.
struct http3_frame_metadata final {
    std::uint64_t observation_sequence_{0};
    http_stream_id stream_id_{0};
    http3_frame_type type_{http3_frame_type::data};
    std::uint64_t payload_length_{0};
};

enum class http3_field_section_kind : std::uint8_t {
    header,
    trailer,
};

// QPACK decoder facts for one received field section (RFC 9204), not
// validated request or response fields. begin precedes the first field;
// field follows QPACK decoding and precedes HTTP validation, including for a
// field that causes rejection; end means the section decoded completely, not
// that HTTP semantics accepted it. A blocked section (RFC 9204 §2.1.2) is
// observed once its dynamic table references resolve. name_/value_ borrow
// decoder storage only for this callback; both are empty on begin and end.
struct http3_field_metadata final {
    http_stream_id stream_id_{0};
    http3_field_section_kind section_{http3_field_section_kind::header};
    std::size_t field_index_{0};
    http_field_observation_phase phase_{http_field_observation_phase::begin};
    std::string_view name_{};
    std::string_view value_{};
};

// Invoked synchronously inside read_stream(), never from next_event().
// Observers must not mutate, re-enter, move or destroy the connection until
// read_stream() returns. The context is borrowed for the lifetime of the
// connection. nullptr disables an observer with no extra work or allocation.
using http3_frame_observer = void (*)(void*, const http3_frame_metadata&) noexcept;
using http3_field_observer = void (*)(void*, const http3_field_metadata&) noexcept;

struct http3_observers final {
    http3_frame_observer frame_observer_{nullptr};
    http3_field_observer field_observer_{nullptr};
    void* context_{nullptr};
};

// Collects HTTP/3 frame and QPACK field observations up to the end of the
// client's first request header block and builds a deterministic HTTP/3
// fingerprint string: "CONTROL_FRAMES|FIRST_STREAM_ID|PSEUDO_HEADER_ORDER".
class http3_fingerprint_collector final : public detail::fingerprint_capture<1216> {
public:
    explicit http3_fingerprint_collector(http_fingerprint_options options = {}) noexcept;

    void observe_frame(const http3_frame_metadata& frame) noexcept;
    void observe_field(const http3_field_metadata& field) noexcept;
    void reset() noexcept;

    // Borrows this collector for the lifetime of the observing connection.
    [[nodiscard]] http3_observers observers() & noexcept RUVIA_LIFETIMEBOUND;
    http3_observers observers() && = delete;
};

}  // namespace ruvia

#endif  // RUVIA_ENABLE_HTTP3
