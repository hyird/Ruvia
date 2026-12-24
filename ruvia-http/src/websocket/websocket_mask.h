#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace ruvia::detail {

void mask_websocket_blocks_avx2(std::byte* dst, const std::byte* src, std::size_t size, std::uint64_t key) noexcept;

// Internal linkage keeps the baseline and AVX2 builds of this loop separate.
static inline void mask_websocket_tail(std::byte* dst, const std::byte* src, std::size_t i, std::size_t size, std::uint64_t key) noexcept {
    for (; size - i >= sizeof(key); i += sizeof(key)) {
        std::uint64_t word;
        std::memcpy(&word, src + i, sizeof(word));
        word ^= key;
        std::memcpy(dst + i, &word, sizeof(word));
    }
    if (size - i >= 4) {
        std::uint32_t word;
        std::memcpy(&word, src + i, sizeof(word));
        word ^= static_cast<std::uint32_t>(key);
        std::memcpy(dst + i, &word, sizeof(word));
        i += 4;
    }
    std::array<std::byte, 4> pad;
    std::memcpy(pad.data(), &key, pad.size());
    for (; i < size; ++i) {
        dst[i] = src[i] ^ pad[i & 3U];
    }
}

}  // namespace ruvia::detail
