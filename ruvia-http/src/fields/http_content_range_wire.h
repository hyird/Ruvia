#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

#include "ruvia/decimal_text.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_range.h"

namespace ruvia::detail {

inline constexpr std::string_view http_content_range_prefix = "bytes ";

[[nodiscard]] bool valid_generated_range(std::string_view value) noexcept;
[[nodiscard]] bool valid_unsatisfied_content_range(std::string_view value) noexcept;

// Unlike the public finite byte-range parser, a 206 can have an unknown
// complete length or use an extension range unit (RFC 9110 §§14.4, 14.6).
[[nodiscard]] bool valid_partial_content_range(std::string_view value, std::optional<std::uint64_t> content_length, http_field_list_role role) noexcept;

// The range has already been validated against the representation length.
[[nodiscard]] constexpr std::uint64_t http_range_last_byte(http_byte_range range) noexcept {
    return range.offset_ + range.length_ - 1;
}

// These bytes are shared by every part of a multipart response.
[[nodiscard]] constexpr std::size_t http_content_range_fixed_size(std::uint64_t representation_length) noexcept {
    return http_content_range_prefix.size() + 2 + decimal_size(representation_length);
}

[[nodiscard]] constexpr std::size_t http_content_range_bounds_size(http_byte_range range) noexcept {
    return decimal_size(range.offset_) + decimal_size(http_range_last_byte(range));
}

template <typename sink_type>
void emit_http_content_range(sink_type& sink, http_byte_range range, std::uint64_t representation_length) {
    sink.append(http_content_range_prefix);
    sink.append_unsigned(range.offset_);
    sink.append('-');
    sink.append_unsigned(http_range_last_byte(range));
    sink.append('/');
    sink.append_unsigned(representation_length);
}

}  // namespace ruvia::detail
