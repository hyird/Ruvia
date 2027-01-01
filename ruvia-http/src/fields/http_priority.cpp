#include "ruvia/http_priority.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "fields/http_sf_parser.h"
#include "ruvia/detail/http2_wire.h"
#include "ruvia/detail/http_priority_text.h"
#include "ruvia/http_header_views.h"

namespace ruvia {

namespace {
constexpr std::size_t http2_priority_target_bytes = 4;

tl::expected<http_priority_fields, http_priority_error> parse_priority_members(detail::http_sf_parser parser) noexcept {
    http_priority_fields fields_value;
    parser.spaces();
    while (!parser.empty()) {
        const auto key = parser.key();
        detail::http_sf_value item;
        if (key.empty() || !parser.dictionary_value(item)) {
            return tl::unexpected(http_priority_error::invalid_syntax);
        }
        if (key == "u") {
            const auto integer = item.integer();
            fields_value.urgency_ = integer ? http_priority_urgency::try_from_value(*integer) : std::nullopt;
        }
        if (key == "i") {
            fields_value.incremental_ = item.boolean();
        }
    }
    return fields_value;
}
}  // namespace

tl::expected<http_priority_fields, http_priority_error> parse_http_priority(std::string_view value) noexcept {
    return parse_priority_members(detail::http_sf_parser{value});
}
tl::expected<http_priority_fields, http_priority_error> parse_http_priority(const http_header_range_view& headers) noexcept {
    return parse_priority_members(detail::http_sf_parser{headers, "priority"});
}

std::string_view detail::http_priority_text(http_priority_fields fields) noexcept {
    // Both "u=N" and "u=N, i" are prefixes of the explicit false form.
    static constexpr std::array<std::string_view, 8> values{"u=0, i=?0", "u=1, i=?0", "u=2, i=?0", "u=3, i=?0", "u=4, i=?0", "u=5, i=?0", "u=6, i=?0", "u=7, i=?0"};
    if (!fields.urgency_) {
        if (!fields.incremental_) {
            return "";
        }
        return *fields.incremental_ ? "i" : "i=?0";
    }
    const auto text = values[fields.urgency_->value()];
    if (!fields.incremental_) {
        return text.substr(0, 3);
    }
    return *fields.incremental_ ? text.substr(0, 6) : text;
}

tl::expected<std::size_t, http_priority_error> encode_http_priority(std::span<char> output, http_priority_fields fields_value) noexcept {
    const auto text = detail::http_priority_text(fields_value);
    if (output.size() < text.size()) {
        return tl::unexpected(http_priority_error::output_too_small);
    }
    std::ranges::copy(text, output.begin());
    return text.size();
}
std::string format_http_priority(http_priority_fields fields_value) {
    return std::string(detail::http_priority_text(fields_value));
}
tl::expected<http_priority_update, http_priority_error> decode_http2_priority_update(byte_view payload_value) noexcept {
    if (payload_value.size() < http2_priority_target_bytes) {
        return tl::unexpected(http_priority_error::invalid_frame);
    }
    const auto id = detail::read_http2_u32(payload_value) & detail::http2_max_stream_id;
    if (!id) {
        return tl::unexpected(http_priority_error::invalid_value);
    }
    auto fields_value = parse_http_priority(as_chars(payload_value.subspan(http2_priority_target_bytes)));
    if (!fields_value) {
        return tl::unexpected(fields_value.error());
    }
    return http_priority_update{id, (id & 1U) == 0, *fields_value};
}
tl::expected<std::size_t, http_priority_error> encode_http2_priority_update(mutable_byte_view output, http_stream_id id, http_priority_fields fields_value) noexcept {
    if (!id || id > detail::http2_max_stream_id) {
        return tl::unexpected(http_priority_error::invalid_value);
    }
    constexpr auto prefix_bytes = detail::http2_wire_frame_header_bytes + http2_priority_target_bytes;
    const auto text = as_bytes(detail::http_priority_text(fields_value));
    if (output.size() < prefix_bytes + text.size()) {
        return tl::unexpected(http_priority_error::output_too_small);
    }
    detail::write_http2_wire_frame_header(output, static_cast<std::uint32_t>(http2_priority_target_bytes + text.size()), 0x10, 0, 0);
    detail::write_http2_stream_id(output.subspan(detail::http2_wire_frame_header_bytes), static_cast<std::uint32_t>(id));
    std::ranges::copy(text, output.subspan(prefix_bytes).begin());
    return prefix_bytes + text.size();
}
}  // namespace ruvia
