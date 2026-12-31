#include <cstdint>

#include "multiplexed/http_fingerprint.h"
#include "ruvia/http2_frame.h"
#include "ruvia/http2_observation.h"

namespace ruvia {

http2_fingerprint_collector::http2_fingerprint_collector(http_fingerprint_options options) noexcept :
    fingerprint_capture(options) {}

http2_observers http2_fingerprint_collector::observers() & noexcept {
    return {
        .frame_observer_ = [](void* context, const http2_frame_metadata& frame) noexcept {
        static_cast<http2_fingerprint_collector*>(context)->observe_frame(frame);
    },
        .field_observer_ = [](void* context, const http2_field_metadata& field) noexcept {
        static_cast<http2_fingerprint_collector*>(context)->observe_field(field);
    },
        .context_ = this,
    };
}

void http2_fingerprint_collector::reset() noexcept {
    reset_capture();
    priorities_.clear();
    window_update_.reset();
}

void http2_fingerprint_collector::observe_frame(const http2_frame_metadata& frame) noexcept {
    if (!charge_frame(frame.payload_length_, http2_frame_header_bytes)) {
        return;
    }
    switch (frame.type_) {
        case http2_frame_type::settings:
            if ((frame.flags_ & 0x01U) != 0) {
                break;
            }
            if (!frame.settings_complete_ || frame.stream_id_ != 0) {
                finish(false);
                return;
            }
            for (const auto& entry : frame.settings()) {
                if (!append_prefix(static_cast<std::uint16_t>(entry.id_), entry.value_)) {
                    return;
                }
            }
            break;
        case http2_frame_type::window_update:
            if (frame.stream_id_ == 0 && frame.window_increment_) {
                window_update_ = frame.window_increment_;
            }
            break;
        case http2_frame_type::headers:
            if (first_stream_ && frame.stream_id_ != *first_stream_) {
                break;
            }
            [[fallthrough]];
        case http2_frame_type::priority:
            if (const auto& pri = frame.priority_) {
                if ((!priorities_.empty() && !priorities_.push_back(',')) || !detail::append_fingerprint_decimal(priorities_, pri->stream_id_) || !priorities_.push_back(':') || !priorities_.push_back(pri->exclusive_ ? '1' : '0') || !priorities_.push_back(':') || !detail::append_fingerprint_decimal(priorities_, pri->stream_dependency_) || !priorities_.push_back(':') || !detail::append_fingerprint_decimal(priorities_, pri->weight_)) {
                    finish(false);
                    return;
                }
            }
            break;
        default:
            break;
    }
}

void http2_fingerprint_collector::observe_field(const http2_field_metadata& field) noexcept {
    if (field.section_ == http_field_section::header && finish_section(field, field.stream_id_ != 0, "p")) {
        finish(fingerprint_.push_back('|') &&
            (window_update_ ? detail::append_fingerprint_decimal(fingerprint_, *window_update_) : fingerprint_.append("00")) &&
            fingerprint_.push_back('|') && (priorities_.empty() ? fingerprint_.push_back('0') : fingerprint_.append(priorities_.view())) &&
            fingerprint_.push_back('|') && fingerprint_.append(pseudo_headers_.view()));
    }
}

}  // namespace ruvia
