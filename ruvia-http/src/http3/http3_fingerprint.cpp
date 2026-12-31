#include <cstdint>

#include "multiplexed/http_fingerprint.h"
#include "ruvia/http3_observation.h"

namespace ruvia {

http3_fingerprint_collector::http3_fingerprint_collector(http_fingerprint_options options) noexcept :
    fingerprint_capture(options) {}

http3_observers http3_fingerprint_collector::observers() & noexcept {
    return {
        .frame_observer_ = [](void* context, const http3_frame_metadata& frame) noexcept {
        static_cast<http3_fingerprint_collector*>(context)->observe_frame(frame);
    },
        .field_observer_ = [](void* context, const http3_field_metadata& field) noexcept {
        static_cast<http3_fingerprint_collector*>(context)->observe_field(field);
    },
        .context_ = this,
    };
}

void http3_fingerprint_collector::reset() noexcept {
    reset_capture();
}

void http3_fingerprint_collector::observe_frame(const http3_frame_metadata& frame) noexcept {
    // Count every frame, but only client unidirectional streams form the prefix.
    if (charge_frame(frame.payload_length_, 0) && frame.stream_id_ % 4 == 2) {
        (void)append_prefix(static_cast<std::uint64_t>(frame.type_), frame.payload_length_);
    }
}

void http3_fingerprint_collector::observe_field(const http3_field_metadata& field) noexcept {
    if (field.section_ == http3_field_section_kind::header && finish_section(field, field.stream_id_ % 4 == 0, "pr")) {
        finish(fingerprint_.push_back('|') && detail::append_fingerprint_decimal(fingerprint_, *first_stream_) && fingerprint_.push_back('|') && fingerprint_.append(pseudo_headers_.view()));
    }
}

}  // namespace ruvia
