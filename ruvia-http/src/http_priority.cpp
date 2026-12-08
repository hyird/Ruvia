#include "ruvia/http_priority.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>

#include "ruvia/http2_frame.h"
#include "ruvia/http_header.h"
#include "ruvia/http_structured_field.h"

namespace ruvia {

namespace {
using item_type = http_structured_item;
constexpr std::size_t max_priority_text_bytes = std::string_view("u=0, i=?0").size();
constexpr std::size_t http2_priority_target_bytes = 4;

template <typename input_type>
tl::expected<void, http_priority_error> parse_priority_members(http_structured_parser<input_type> parser, http_priority_fields& fields_value) noexcept {
    parser.spaces();
    while (!parser.empty()) {
        const auto key = parser.key();
        if (key.empty()) {
            return tl::unexpected(http_priority_error::invalid_syntax);
        }
        item_type item{.kind_ = item_type::kind_type::boolean, .boolean_ = true};
        if (parser.consume('=')) {
            item = {};
            if (!parser.member(item, false)) {
                return tl::unexpected(http_priority_error::invalid_syntax);
            }
        } else if (!parser.parameters()) {
            return tl::unexpected(http_priority_error::invalid_syntax);
        }
        if (key == "u") {
            fields_value.urgency_ = item.kind_ == item_type::kind_type::integer ? http_priority_urgency::try_from_value(item.integer_) : std::nullopt;
        }
        if (key == "i") {
            fields_value.incremental_ = item.kind_ == item_type::kind_type::boolean ? std::optional(item.boolean_) : std::nullopt;
        }
        parser.ows();
        if (parser.empty()) {
            break;
        }
        if (!parser.consume(',')) {
            return tl::unexpected(http_priority_error::invalid_syntax);
        }
        parser.ows();
        if (parser.empty()) {
            return tl::unexpected(http_priority_error::invalid_syntax);
        }
    }
    return {};
}
}  // namespace

tl::expected<http_priority_fields, http_priority_error> parse_http_priority(std::string_view value) noexcept {
    http_priority_fields fields;
    if (auto parsed_value = parse_priority_members(http_structured_parser{http_structured_text_input{value}}, fields); !parsed_value) {
        return tl::unexpected(parsed_value.error());
    }
    return fields;
}
tl::expected<http_priority_fields, http_priority_error> parse_http_priority(const http_header_range_view& headers) noexcept {
    http_priority_fields fields;
    if (auto parsed_value = parse_priority_members(http_structured_parser{http_structured_header_input{headers.begin(), headers.end(), "priority"}}, fields); !parsed_value) {
        return tl::unexpected(parsed_value.error());
    }
    return fields;
}
namespace {

[[nodiscard]] tl::expected<std::size_t, http_priority_error> encode_priority_field(mutable_byte_view output, const http_priority_fields& fields) noexcept {
    const std::size_t urgency_bytes = fields.urgency_ ? 3U : 0U;
    std::string_view incremental;
    if (fields.incremental_) {
        if (*fields.incremental_) {
            incremental = urgency_bytes != 0 ? ", i" : "i";
        } else {
            incremental = urgency_bytes != 0 ? ", i=?0" : "i=?0";
        }
    }
    const auto size = urgency_bytes + incremental.size();
    if (output.size() < size) {
        return tl::unexpected(http_priority_error::output_too_small);
    }
    if (fields.urgency_) {
        output[0] = std::byte{'u'};
        output[1] = std::byte{'='};
        output[2] = static_cast<std::byte>('0' + fields.urgency_->value());
    }
    if (!incremental.empty()) {
        const auto bytes = as_bytes(incremental);
        std::copy(bytes.begin(), bytes.end(), output.subspan(urgency_bytes).begin());
    }
    return size;
}

}  // namespace

tl::expected<std::size_t, http_priority_error> encode_http_priority(std::span<char> output, http_priority_fields fields_value) noexcept {
    return encode_priority_field(as_mutable_bytes(output), fields_value);
}
std::string format_http_priority(http_priority_fields fields_value) {
    std::array<char, max_priority_text_bytes> buffer;
    const auto count = *encode_priority_field(as_mutable_bytes(buffer), fields_value);
    return std::string(buffer.data(), count);
}
tl::expected<http_priority_update, http_priority_error> decode_http2_priority_update(byte_view payload_value) noexcept {
    if (payload_value.size() < http2_priority_target_bytes) {
        return tl::unexpected(http_priority_error::invalid_frame);
    }
    const auto id = ((std::to_integer<std::uint32_t>(payload_value[0]) & 0x7fU) << 24) | (std::to_integer<std::uint32_t>(payload_value[1]) << 16) | (std::to_integer<std::uint32_t>(payload_value[2]) << 8) | std::to_integer<std::uint32_t>(payload_value[3]);
    if (!id) {
        return tl::unexpected(http_priority_error::invalid_value);
    }
    auto fields_value = parse_http_priority(as_chars(payload_value.subspan(http2_priority_target_bytes)));
    if (!fields_value) {
        return tl::unexpected(fields_value.error());
    }
    return http_priority_update{id, (id & 1U) == 0, *fields_value};
}
tl::expected<std::size_t, http_priority_error> encode_http2_priority_update(mutable_byte_view output, std::uint32_t id, http_priority_fields fields_value) noexcept {
    if (!id || id > 0x7fffffffU) {
        return tl::unexpected(http_priority_error::invalid_value);
    }
    constexpr auto prefix_bytes = http2_frame_header_bytes + http2_priority_target_bytes;
    if (output.size() < prefix_bytes) {
        return tl::unexpected(http_priority_error::output_too_small);
    }
    const auto length = encode_priority_field(output.subspan(prefix_bytes), fields_value);
    if (!length) {
        return tl::unexpected(length.error());
    }
    (void)encode_http2_frame_header(output.first(http2_frame_header_bytes), static_cast<std::uint32_t>(http2_priority_target_bytes + *length), http2_frame_type::priority_update, 0, 0);
    for (std::size_t index = 0; index < http2_priority_target_bytes; ++index) {
        output[http2_frame_header_bytes + index] = static_cast<std::byte>((id >> (24 - 8 * index)) & 0xffU);
    }
    return prefix_bytes + *length;
}
}  // namespace ruvia
