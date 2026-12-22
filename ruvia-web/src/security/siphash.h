#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>

namespace ruvia::detail {

// Both tables reserve zero: an empty rate-limit slot or an uncomputed map hash.
// Whole prefix words precede the text without materializing a composite key.
class siphash_1_3 final {
public:
    explicit siphash_1_3(const std::array<std::uint64_t, 2>& seed) noexcept :
        v0_(seed[0] ^ 0x736f6d6570736575ULL),
        v1_(seed[1] ^ 0x646f72616e646f6dULL),
        v2_(seed[0] ^ 0x6c7967656e657261ULL),
        v3_(seed[1] ^ 0x7465646279746573ULL) {}

    void append_word(std::uint64_t word) noexcept {
        compress(word);
        size_ += 8;
    }

    [[nodiscard]] std::uint64_t finish(std::string_view key) noexcept {
        auto bytes = std::as_bytes(std::span(key));
        while (bytes.size() >= 8) {
            compress(load_word(bytes.first<8>()));
            bytes = bytes.subspan(8);
        }
        compress(((size_ + key.size()) << 56) | load_word(bytes));
        v2_ ^= 0xff;
        round();
        round();
        round();
        const auto hash = v0_ ^ v1_ ^ v2_ ^ v3_;
        return hash == 0 ? 1 : hash;
    }

private:
    [[nodiscard]] static std::uint64_t load_word(std::span<const std::byte> bytes) noexcept {
        std::uint64_t value = 0;
        if constexpr (std::endian::native == std::endian::little) {
            if (bytes.size() == sizeof(value)) {
                std::memcpy(&value, bytes.data(), sizeof(value));
                return value;
            }
        }
        for (std::size_t index = 0; index < bytes.size(); ++index) {
            value |= std::to_integer<std::uint64_t>(bytes[index]) << (8 * index);
        }
        return value;
    }

    void compress(std::uint64_t word) noexcept {
        v3_ ^= word;
        round();
        v0_ ^= word;
    }

    void round() noexcept {
        v0_ += v1_;
        v1_ = std::rotl(v1_, 13) ^ v0_;
        v0_ = std::rotl(v0_, 32);
        v2_ += v3_;
        v3_ = std::rotl(v3_, 16) ^ v2_;
        v0_ += v3_;
        v3_ = std::rotl(v3_, 21) ^ v0_;
        v2_ += v1_;
        v1_ = std::rotl(v1_, 17) ^ v2_;
        v2_ = std::rotl(v2_, 32);
    }

    std::uint64_t v0_;
    std::uint64_t v1_;
    std::uint64_t v2_;
    std::uint64_t v3_;
    std::uint64_t size_{0};
};

}  // namespace ruvia::detail
