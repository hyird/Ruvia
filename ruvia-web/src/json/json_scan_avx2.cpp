#include <bit>
#include <cstddef>
#include <cstring>
#include <string_view>
#include <immintrin.h>

namespace ruvia::detail {

// The caller has at least one full block left and has checked AVX2 support.
std::size_t find_json_token_avx2(std::string_view input, std::size_t offset) noexcept {
    const auto token_mask = [](const char* data) noexcept {
        __m256i bytes;
        std::memcpy(&bytes, data, sizeof(bytes));
        const auto quote = _mm256_cmpeq_epi8(bytes, _mm256_set1_epi8('"'));
        const auto backslash = _mm256_cmpeq_epi8(bytes, _mm256_set1_epi8('\\'));
        const auto special = _mm256_cmpgt_epi8(_mm256_set1_epi8(' '), bytes);
        return static_cast<unsigned>(_mm256_movemask_epi8(_mm256_or_si256(special, _mm256_or_si256(quote, backslash))));
    };
    const auto last = input.size() - 32;
    while (offset < last) {
        if (const auto mask = token_mask(input.data() + offset); mask != 0) {
            return offset + static_cast<std::size_t>(std::countr_zero(mask));
        }
        offset += 32;
    }
    // Any overlap with the preceding block is known to be plain ASCII.
    const auto mask = token_mask(input.data() + last);
    return mask != 0 ? last + static_cast<std::size_t>(std::countr_zero(mask)) : std::string_view::npos;
}

}  // namespace ruvia::detail
