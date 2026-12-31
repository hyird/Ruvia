#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

#include "ruvia/decimal_text.h"
#include "ruvia/http_observation.h"

namespace ruvia::detail {

template <typename buffer_type, typename integer_type>
[[nodiscard]] inline bool append_fingerprint_decimal(buffer_type& output, integer_type value) noexcept {
    std::array<char, max_decimal_size> digits{};
    return output.append(format_decimal(digits, value));
}

template <std::size_t capacity>
fingerprint_capture<capacity>::fingerprint_capture(http_fingerprint_options options) noexcept :
    limits_{options.max_frames_, (std::min)(options.max_bytes_, std::size_t{16} << 20)},
    remaining_(limits_) {}

template <std::size_t capacity>
void fingerprint_capture<capacity>::reset_capture() noexcept {
    fingerprint_.clear();
    pseudo_headers_.clear();
    first_stream_.reset();
    remaining_ = limits_;
    saw_regular_header_ = false;
    phase_ = phase::collecting;
}

template <std::size_t capacity>
bool fingerprint_capture<capacity>::charge_frame(std::uint64_t payload, std::size_t framing) noexcept {
    if (phase_ != phase::collecting) {
        return false;
    }
    if (remaining_.max_frames_ == 0 || framing > remaining_.max_bytes_ || payload > remaining_.max_bytes_ - framing) {
        finish(false);
        return false;
    }
    --remaining_.max_frames_;
    remaining_.max_bytes_ -= framing + static_cast<std::size_t>(payload);
    return true;
}

template <std::size_t capacity>
bool fingerprint_capture<capacity>::append_prefix(std::uint64_t id, std::uint64_t value) noexcept {
    constexpr std::size_t max_prefix_bytes = 1024;
    if ((!fingerprint_.empty() && !fingerprint_.push_back(';')) || !append_fingerprint_decimal(fingerprint_, id) || !fingerprint_.push_back(':') || !append_fingerprint_decimal(fingerprint_, value) || fingerprint_.size() > max_prefix_bytes) {
        finish(false);
        return false;
    }
    return true;
}

// Return true exactly once, when the selected section is ready to format.
// QPACK can deliver observations of other streams between its fields.
template <std::size_t capacity>
template <typename field_type>
bool fingerprint_capture<capacity>::finish_section(const field_type& field, bool valid_stream, std::string_view protocol_token) noexcept {
    if (phase_ != phase::collecting) {
        return false;
    }
    if (field.phase_ == http_field_observation_phase::end) {
        if (first_stream_ != field.stream_id_) {
            return false;
        }
        if (pseudo_headers_.empty()) {
            finish(false);
            return false;
        }
        return true;
    }
    if (!valid_stream && (field.phase_ == http_field_observation_phase::begin || !first_stream_)) {
        finish(false);
        return false;
    }
    if (!first_stream_) {
        first_stream_ = field.stream_id_;
    }
    if (field.stream_id_ != *first_stream_ || field.phase_ == http_field_observation_phase::begin) {
        return false;
    }
    const auto name = field.name_;
    if (name.size() > remaining_.max_bytes_ || field.value_.size() > remaining_.max_bytes_ - name.size()) {
        finish(false);
        return false;
    }
    remaining_.max_bytes_ -= name.size() + field.value_.size();
    if (!name.starts_with(':')) {
        saw_regular_header_ = true;
    } else if (saw_regular_header_) {
        finish(false);
    } else if (name.size() > 1) {
        const auto token = name == ":protocol" ? protocol_token : name.substr(1, 1);
        if ((!pseudo_headers_.empty() && !pseudo_headers_.push_back(',')) || !pseudo_headers_.append(token)) {
            finish(false);
        }
    }
    return false;
}

}  // namespace ruvia::detail
