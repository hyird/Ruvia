#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>

#include "fields/http_advertisement_payload.h"
#include "ruvia/http3_connection.h"
#include "ruvia/quic_varint.h"
#include "uri/http_uri_syntax.h"

namespace ruvia::detail {

inline constexpr std::uint64_t max_http3_stream_id = (std::uint64_t{1} << 62) - 1;

[[nodiscard]] constexpr std::optional<std::int64_t> try_http3_stream_id(http_stream_id stream_id) noexcept {
    if (stream_id > max_http3_stream_id) {
        return std::nullopt;
    }
    return static_cast<std::int64_t>(stream_id);
}

struct http3_protocol_settings final {
    std::uint64_t max_field_section_size_{64 * 1024};
    std::size_t max_concurrent_streams_{100};
    std::uint64_t qpack_max_dtable_capacity_{4096};
    std::uint64_t qpack_blocked_streams_{16};
    std::size_t max_stream_output_bytes_{256 * 1024};
    bool enable_connect_protocol_{false};
    bool enable_h3_datagram_{false};
};

struct http3_observer_options final {
    http3_frame_observer frame_observer_{nullptr};
    http3_field_observer field_observer_{nullptr};
    void* observer_context_{nullptr};
};

struct http3_engine_options final {
    explicit http3_engine_options(const auto& options) noexcept :
        settings_{
            .max_field_section_size_ = options.max_field_section_size_,
            .max_concurrent_streams_ = options.max_concurrent_streams_,
            .qpack_max_dtable_capacity_ = options.qpack_max_dtable_capacity_,
            .qpack_blocked_streams_ = options.qpack_blocked_streams_,
            .max_stream_output_bytes_ = options.max_stream_output_bytes_,
            .enable_h3_datagram_ = options.enable_h3_datagram_,
        },
        observers_{
            .frame_observer_ = options.frame_observer_,
            .field_observer_ = options.field_observer_,
            .observer_context_ = options.observer_context_,
        },
        request_target_policy_(options.request_target_policy_) {
        if constexpr (requires { options.enable_connect_protocol_; }) {
            settings_.enable_connect_protocol_ = options.enable_connect_protocol_;
            origins_ = options.origins_.view();
        }
        // Only standalone codecs take ownership and credit policy from the caller.
        if constexpr (requires { options.own_data_events_; }) {
            own_data_events_ = options.own_data_events_;
            received_data_credit_sink_ = options.received_data_credit_sink_;
            received_data_credit_context_ = options.received_data_credit_context_;
            memory_ = options.memory_;
            max_native_memory_bytes_ = options.max_native_memory_bytes_;
        }
    }

    http3_protocol_settings settings_{};
    http3_observer_options observers_{};
    http_request_target_policy request_target_policy_{http_request_target_policy::strict_rfc3986};
    std::span<const std::string_view> origins_{};
    bool own_data_events_{false};
    http3_received_data_credit_sink received_data_credit_sink_{nullptr};
    void* received_data_credit_context_{nullptr};
    http_codec_memory* memory_{nullptr};
    std::size_t max_native_memory_bytes_{0};
};

inline void validate_http3_engine_options(const http3_engine_options& options) {
    constexpr auto max_qpack_setting = (std::min)(quic_varint_max, static_cast<std::uint64_t>((std::numeric_limits<std::size_t>::max)()));
    const auto& s = options.settings_;
    if (s.max_field_section_size_ == 0 || s.max_concurrent_streams_ == 0 || s.max_stream_output_bytes_ == 0 || options.max_native_memory_bytes_ == 0 || s.max_field_section_size_ > quic_varint_max || s.qpack_max_dtable_capacity_ > max_qpack_setting || s.qpack_blocked_streams_ > max_qpack_setting || !is_valid_http_request_target_policy(options.request_target_policy_)) {
        throw std::invalid_argument("invalid HTTP/3 connection options");
    }
    if (!options.origins_.empty() && !http_origin_payload_size(options.origins_)) {
        throw std::invalid_argument("invalid HTTP/3 initial ORIGIN advertisement");
    }
}

}  // namespace ruvia::detail
