#include "ruvia/utf8.h"

#include <bit>
#include <cstddef>
#include <cstring>
#include <string_view>

#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#endif

namespace ruvia::detail {

std::size_t scan_utf8_blocks(std::string_view input, bool count_codepoints) noexcept {
    std::size_t offset = 0;
    std::size_t points = 0;
#if defined(__SSE2__) || defined(_M_X64)
    unsigned pending = 0;
    // Leave one readable byte beyond the block for second-byte restrictions.
    while (input.size() - offset > 16) {
        __m128i bytes;
        std::memcpy(&bytes, input.data() + offset, sizeof(bytes));
        const auto bits = [](__m128i flags) {
            return static_cast<unsigned>(_mm_movemask_epi8(flags));
        };
        const auto high = bits(bytes);
        if (high == 0) {
            if (pending != 0) {
                break;
            }
            const auto next = advance_ascii_utf8(input, offset + 16, input.size());
            points += next - offset;
            offset = next;
            continue;
        }

        // A lead requires one, two or three following continuation bytes.
        // The high bits of expected carry those requirements into the next block.
        const auto trail = bits(_mm_cmplt_epi8(bytes, _mm_set1_epi8(-64)));
        const auto lead = high ^ trail;
        const auto biased = _mm_xor_si128(bytes, _mm_set1_epi8(-128));
        const auto at_least = [&](int boundary) {
            return bits(_mm_cmpgt_epi8(biased, _mm_set1_epi8(static_cast<char>(boundary - 129))));
        };
        const auto expected = pending | (lead << 1) | (at_least(0xE0) << 2) | (at_least(0xF0) << 3);
        if ((expected & 0xFFFFU) != trail || lead != at_least(0xC2) || at_least(0xF5) != 0) {
            break;
        }

        // Reject overlong encodings, surrogates and values above U+10FFFF.
        __m128i next;
        std::memcpy(&next, input.data() + offset + 1, sizeof(next));
        const auto is = [&](int byte) {
            return bits(_mm_cmpeq_epi8(bytes, _mm_set1_epi8(static_cast<char>(byte))));
        };
        const auto below_a0 = bits(_mm_cmplt_epi8(next, _mm_set1_epi8(-96)));
        const auto below_90 = bits(_mm_cmplt_epi8(next, _mm_set1_epi8(-112)));
        if (((is(0xE0) & below_a0) | (is(0xED) & ~below_a0) | (is(0xF0) & below_90) | (is(0xF4) & ~below_90)) != 0) {
            break;
        }
        pending = expected >> 16;
        points += 16 - static_cast<unsigned>(std::popcount(trail));
        offset += 16;
    }
    // Restart the scalar scanner at the lead of any unfinished sequence.
    if (pending != 0) {
        --points;
        do {
            --offset;
        } while ((input[offset] & 0xC0) == 0x80);
    }
#endif
    return (count_codepoints ? points : offset) + scan_utf8_scalar(input.substr(offset), count_codepoints);
}

}  // namespace ruvia::detail
