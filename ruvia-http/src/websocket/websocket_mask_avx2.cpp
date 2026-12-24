#include <cstddef>
#include <cstdint>
#include <cstring>
#include <immintrin.h>

#include "websocket_mask.h"

namespace ruvia::detail {

void mask_websocket_blocks_avx2(std::byte* dst, const std::byte* src, std::size_t size, std::uint64_t key) noexcept {
    const auto wide_key = _mm256_set1_epi64x(static_cast<long long>(key));
    std::size_t i = 0;
    for (; size - i >= 32; i += 32) {
        __m256i chunk;
        std::memcpy(&chunk, src + i, sizeof(chunk));
        chunk = _mm256_xor_si256(chunk, wide_key);
        std::memcpy(dst + i, &chunk, sizeof(chunk));
    }
    mask_websocket_tail(dst, src, i, size, key);
}

}  // namespace ruvia::detail
