#include "ruvia/http_connection_advertisement.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "fields/http_advertisement_payload.h"
#include "fields/http_field_text.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http_field_syntax.h"
#include "uri/http_uri_syntax.h"

namespace ruvia {

namespace {

[[nodiscard]] std::optional<std::string_view> take_origin(byte_view& payload) noexcept {
    if (payload.size() < detail::http_origin_length_prefix_bytes) {
        return std::nullopt;
    }
    const auto size = (std::to_integer<std::size_t>(payload[0]) << 8) | std::to_integer<std::size_t>(payload[1]);
    const auto body = payload.subspan(detail::http_origin_length_prefix_bytes);
    if (size > body.size()) {
        return std::nullopt;
    }
    payload = body.subspan(size);
    return as_chars(body.first(size));
}

[[nodiscard]] std::vector<std::byte> make_advertisement_http2_frame(std::uint8_t type, http_stream_id stream_id, std::size_t payload_size) {
    std::vector<std::byte> bytes(detail::http2_wire_frame_header_bytes + payload_size);
    detail::write_http2_wire_frame_header(mutable_byte_view(bytes).first(detail::http2_wire_frame_header_bytes), static_cast<std::uint32_t>(payload_size), type, 0, static_cast<std::uint32_t>(stream_id));
    return bytes;
}

}  // namespace

// RFC 8336 §2.2: ORIGIN advertises individual origins, not wildcard names.
bool detail::is_valid_origin_entry(std::string_view value) noexcept {
    const auto origin = parse_http_serialized_origin(value);
    return origin && origin->domain_ != "*" && !origin->domain_.starts_with("*.") && origin->has_uri_host();
}

tl::expected<http_origin_advertisement, http_connection_advertisement_error> decode_http_origin_advertisement(byte_view payload_value) {
    http_origin_advertisement result;
    while (!payload_value.empty()) {
        const auto origin = take_origin(payload_value);
        if (!origin) {
            return tl::unexpected(http_connection_advertisement_error::malformed_payload);
        }
        if (detail::is_valid_origin_entry(*origin)) {
            detail::reserve_geometric(result.origins_, result.origins_.size() + 1);
            result.origins_.emplace_back(*origin);
        }
    }
    return result;
}

// Shared RFC 8336 §2 / RFC 9412 §2 ORIGIN payload validator.
tl::expected<std::size_t, http_connection_advertisement_error> http_origin_payload_size(argument_list<std::string_view> origins, std::size_t max_payload_bytes) noexcept {
    std::size_t remaining = max_payload_bytes;
    for (const auto origin : origins) {
        if (!detail::is_valid_origin_entry(origin)) {
            return tl::unexpected(http_connection_advertisement_error::invalid_origin);
        }
        if (!detail::reserve_http_prefixed_origin(remaining, origin)) {
            return tl::unexpected(http_connection_advertisement_error::limit);
        }
    }
    return max_payload_bytes - remaining;
}

tl::expected<std::size_t, http_connection_advertisement_error> encode_http_origin_payload(mutable_byte_view output, argument_list<std::string_view> origins, std::size_t max_payload_bytes) noexcept {
    const auto payload_size = http_origin_payload_size(origins.span(), max_payload_bytes);
    if (!payload_size) {
        return tl::unexpected(payload_size.error());
    }
    const auto size = *payload_size;
    if (output.size() < size) {
        return tl::unexpected(http_connection_advertisement_error::output_too_small);
    }
    detail::write_http_origin_payload(output.first(size), origins.span());
    return size;
}

tl::expected<std::vector<std::byte>, http_connection_advertisement_error> encode_http2_origin_frame(argument_list<std::string_view> origins, std::uint32_t maximum) {
    const auto payload_size = http_origin_payload_size(origins.span(), (std::min)(maximum, detail::http2_max_frame_payload_size));
    if (!payload_size) {
        return tl::unexpected(payload_size.error());
    }
    auto bytes_value = make_advertisement_http2_frame(0x0c, 0, *payload_size);
    detail::write_http_origin_payload(mutable_byte_view(bytes_value).subspan(detail::http2_wire_frame_header_bytes), origins.span());
    return bytes_value;
}

tl::expected<http_alternative_service_advertisement, http_connection_advertisement_error> decode_http2_alternative_service(http_stream_id stream_id, byte_view payload_value) {
    const auto origin = take_origin(payload_value);
    if (!origin) {
        return tl::unexpected(http_connection_advertisement_error::malformed_payload);
    }
    if (!detail::is_valid_alternative_service_stream(stream_id, !origin->empty())) {
        return tl::unexpected(http_connection_advertisement_error::invalid_stream);
    }
    if (!origin->empty() && !detail::is_valid_ascii_origin(*origin)) {
        return tl::unexpected(http_connection_advertisement_error::invalid_origin);
    }
    const auto value = as_chars(payload_value);
    if (!is_valid_http_field_value_bytes(value)) {
        return tl::unexpected(http_connection_advertisement_error::invalid_field);
    }
    http_alternative_service_advertisement result;
    result.stream_id_ = stream_id;
    result.origin_ = *origin;
    result.field_value_ = value;
    return result;
}

tl::expected<std::size_t, http_connection_advertisement_error> http2_alternative_service_payload_size(http_stream_id stream_id, std::string_view origin, std::string_view field_value, std::uint32_t max_frame_size) noexcept {
    if (!detail::is_valid_alternative_service_stream(stream_id, !origin.empty())) {
        return tl::unexpected(http_connection_advertisement_error::invalid_stream);
    }
    if (!origin.empty() && !detail::is_valid_ascii_origin(origin)) {
        return tl::unexpected(http_connection_advertisement_error::invalid_origin);
    }
    if (!is_valid_http_header_value(field_value) || !detail::is_valid_generated_alt_svc(field_value)) {
        return tl::unexpected(http_connection_advertisement_error::invalid_field);
    }
    std::size_t remaining = (std::min)(max_frame_size, detail::http2_max_frame_payload_size);
    if (!detail::reserve_http_prefixed_origin(remaining, origin) || field_value.size() > remaining) {
        return tl::unexpected(http_connection_advertisement_error::limit);
    }
    return detail::http_origin_length_prefix_bytes + origin.size() + field_value.size();
}

tl::expected<std::size_t, http_connection_advertisement_error> encode_http2_alternative_service_payload(mutable_byte_view output, http_stream_id stream_id, std::string_view origin, std::string_view field_value, std::uint32_t max_frame_size) noexcept {
    const auto payload_size = http2_alternative_service_payload_size(stream_id, origin, field_value, max_frame_size);
    if (!payload_size) {
        return tl::unexpected(payload_size.error());
    }
    const auto size = *payload_size;
    if (output.size() < size) {
        return tl::unexpected(http_connection_advertisement_error::output_too_small);
    }
    detail::http2_write_alternative_service_payload(output.first(size), origin, field_value);
    return size;
}

tl::expected<std::vector<std::byte>, http_connection_advertisement_error> encode_http2_alternative_service_frame(http_stream_id stream_id, std::string_view origin, std::string_view value, std::uint32_t maximum) {
    const auto payload_size = http2_alternative_service_payload_size(stream_id, origin, value, maximum);
    if (!payload_size) {
        return tl::unexpected(payload_size.error());
    }
    auto bytes_value = make_advertisement_http2_frame(0x0a, stream_id, *payload_size);
    detail::http2_write_alternative_service_payload(mutable_byte_view(bytes_value).subspan(detail::http2_wire_frame_header_bytes), origin, value);
    return bytes_value;
}
}  // namespace ruvia
