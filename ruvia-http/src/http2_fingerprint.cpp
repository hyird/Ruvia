#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <new>
#include <stdexcept>

#include "http_fingerprint.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http2_connection.h"
#include "ruvia/http2_frame.h"

namespace ruvia {
http2_fingerprint_collector::http2_fingerprint_collector(http_fingerprint_options options) noexcept :
    max_frames_(options.max_frames_),
    max_bytes_((std::min)(options.max_bytes_, std::size_t{16} << 20)) {}

void http2_fingerprint_collector::reset() noexcept {
    settings_.clear();
    priorities_.clear();
    pseudo_headers_.clear();
    fingerprint_.clear();
    frames_seen_ = 0;
    bytes_seen_ = 0;
    window_update_ = 0;
    first_request_stream_id_ = 0;
    has_window_update_ = false;
    saw_regular_header_ = false;
    phase_ = phase::collecting;
}

void http2_fingerprint_collector::observe_frame(const http2_frame_metadata& frame) noexcept {
    if (phase_ != phase::collecting) {
        return;
    }
    try {
        ++frames_seen_;
        const std::size_t remaining = max_bytes_ - bytes_seen_;
        if (frames_seen_ > max_frames_ || remaining < 9U || frame.payload_length_ > remaining - 9U) {
            phase_ = phase::failed;
            return;
        }
        bytes_seen_ += 9U + static_cast<std::size_t>(frame.payload_length_);

        switch (frame.type_) {
            case http2_frame_type::settings:
                if ((frame.flags_ & 0x01U) != 0) {
                    break;
                }
                if (!frame.settings_complete_ || frame.stream_id_ != 0) {
                    phase_ = phase::failed;
                    return;
                }
                for (const auto& entry : frame.settings()) {
                    if (!settings_.empty()) {
                        settings_.push_back(';');
                    }
                    append_decimal(settings_, static_cast<std::uint16_t>(entry.id_));
                    settings_.push_back(':');
                    append_decimal(settings_, entry.value_);
                }
                break;
            case http2_frame_type::window_update:
                if (frame.stream_id_ == 0 && frame.window_increment_.has_value()) {
                    window_update_ = *frame.window_increment_;
                    has_window_update_ = true;
                }
                break;
            case http2_frame_type::headers:
                if (first_request_stream_id_ != 0 && frame.stream_id_ != first_request_stream_id_) {
                    break;
                }
                [[fallthrough]];
            case http2_frame_type::priority:
                if (const auto& pri = frame.priority_) {
                    if (!priorities_.empty()) {
                        priorities_.push_back(',');
                    }
                    append_decimal(priorities_, pri->stream_id_);
                    priorities_.push_back(':');
                    priorities_.push_back(pri->exclusive_ ? '1' : '0');
                    priorities_.push_back(':');
                    append_decimal(priorities_, pri->stream_dependency_);
                    priorities_.push_back(':');
                    append_decimal(priorities_, pri->weight_);
                }
                break;
            default:
                break;
        }
    } catch (const std::bad_alloc&) {
        phase_ = phase::failed;
    } catch (const std::length_error&) {
        phase_ = phase::failed;
    }
}

void http2_fingerprint_collector::observe_header(const http2_header_metadata& header) noexcept {
    if (phase_ != phase::collecting) {
        return;
    }
    try {
        switch (header.phase_) {
            case http2_header_observation_phase::begin:
                if (header.stream_id_ == 0) {
                    phase_ = phase::failed;
                    return;
                }
                if (first_request_stream_id_ == 0) {
                    first_request_stream_id_ = header.stream_id_;
                }
                break;
            case http2_header_observation_phase::field: {
                if (first_request_stream_id_ == 0) {
                    if (header.stream_id_ == 0) {
                        phase_ = phase::failed;
                        return;
                    }
                    first_request_stream_id_ = header.stream_id_;
                }
                if (header.stream_id_ != first_request_stream_id_) {
                    return;
                }
                if (!detail::append_fingerprint_field(header, max_bytes_ - bytes_seen_, "p", pseudo_headers_, saw_regular_header_)) {
                    phase_ = phase::failed;
                    return;
                }
                bytes_seen_ += header.name_.size() + header.value_.size();
                break;
            }
            case http2_header_observation_phase::end:
                if (header.stream_id_ != first_request_stream_id_ || first_request_stream_id_ == 0) {
                    return;
                }
                if (pseudo_headers_.empty()) {
                    phase_ = phase::failed;
                    return;
                }
                fingerprint_.clear();
                fingerprint_.append(settings_);
                fingerprint_.push_back('|');
                if (has_window_update_) {
                    append_decimal(fingerprint_, window_update_);
                } else {
                    fingerprint_.append("00");
                }
                fingerprint_.push_back('|');
                if (priorities_.empty()) {
                    fingerprint_.push_back('0');
                } else {
                    fingerprint_.append(priorities_);
                }
                fingerprint_.push_back('|');
                fingerprint_.append(pseudo_headers_);
                phase_ = phase::complete;
                break;
        }
    } catch (const std::bad_alloc&) {
        phase_ = phase::failed;
    } catch (const std::length_error&) {
        phase_ = phase::failed;
    }
}
}  // namespace ruvia
