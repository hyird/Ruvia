#pragma once

#include <bit>
#include <cstddef>
#include <cstring>
#include <string_view>

#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#endif

#include "ruvia/url_encoding.h"

namespace ruvia::detail {

// In permissive form mode a malformed '%' is literal, not a reason to
// allocate decode storage. Strict form must instead stop and reject it.
[[nodiscard]] inline std::size_t form_literal_prefix(std::string_view input, url_decode_mode mode) noexcept {
    std::size_t first = 0;
#if defined(__SSE2__) || defined(_M_X64)
    while (input.size() - first >= 16) {
        __m128i bytes;
        std::memcpy(&bytes, input.data() + first, sizeof(bytes));
        const auto pct = _mm_cmpeq_epi8(bytes, _mm_set1_epi8('%'));
        const auto plus = _mm_cmpeq_epi8(bytes, _mm_set1_epi8('+'));
        const auto stops = static_cast<unsigned>(_mm_movemask_epi8(_mm_or_si128(pct, plus)));
        if (stops != 0) {
            first += static_cast<std::size_t>(std::countr_zero(stops));
            break;
        }
        first += sizeof(bytes);
    }
#endif
    while (input.size() - first >= 8 && !url_marker_in_first_word({input.data() + first, 8}, true)) {
        first += 8;
    }
    for (; first < input.size(); ++first) {
        const char c = input[first];
        if (c == '+' || (c == '%' && (mode == url_decode_mode::strict_form || decode_percent_byte(input, first)))) {
            break;
        }
    }
    return first;
}

}  // namespace ruvia::detail
