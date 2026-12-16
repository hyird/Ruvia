#pragma once

#ifdef RUVIA_ENABLE_HTTP3

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>

#include "ruvia/byte_view.h"

namespace ruvia {

inline constexpr std::uint32_t quic_version_v1 = 0x00000001U;
inline constexpr std::uint32_t quic_version_v2 = 0x6b3343cfU;
inline constexpr std::size_t quic_max_cid_bytes = 20;
inline constexpr std::size_t quic_min_initial_dcid_bytes = 8;
inline constexpr std::size_t quic_stateless_reset_token_bytes = 16;
inline constexpr std::size_t quic_min_stateless_reset_random_bytes = 5;

using quic_timestamp = std::uint64_t;
using http3_quic_stateless_reset_token = std::array<std::byte, quic_stateless_reset_token_bytes>;

// Value-type QUIC Connection ID (0..20 bytes, RFC 9000 §17.2).
class quic_cid final {
public:
    static constexpr std::size_t max_bytes = quic_max_cid_bytes;

    constexpr quic_cid() noexcept = default;

    explicit constexpr quic_cid(byte_view bytes) {
        if (bytes.size() > max_bytes) {
            throw std::invalid_argument("QUIC Connection ID exceeds 20 bytes");
        }
        std::ranges::copy(bytes, data_.begin());
        size_ = static_cast<std::uint8_t>(bytes.size());
    }

    [[nodiscard]] static constexpr std::optional<quic_cid> try_from_value(byte_view bytes) noexcept {
        if (bytes.size() > max_bytes) {
            return std::nullopt;
        }
        quic_cid cid;
        std::ranges::copy(bytes, cid.data_.begin());
        cid.size_ = static_cast<std::uint8_t>(bytes.size());
        return cid;
    }

    [[nodiscard]] constexpr byte_view bytes() const& noexcept RUVIA_LIFETIMEBOUND {
        return byte_view(data_.data(), size_);
    }
    byte_view bytes() const&& = delete;

    [[nodiscard]] constexpr const std::byte* data() const& noexcept RUVIA_LIFETIMEBOUND {
        return data_.data();
    }
    const std::byte* data() const&& = delete;
    [[nodiscard]] constexpr std::size_t size() const noexcept {
        return size_;
    }
    [[nodiscard]] constexpr bool empty() const noexcept {
        return size_ == 0;
    }

    [[nodiscard]] friend constexpr bool operator==(const quic_cid& left, const quic_cid& right) noexcept {
        return left.size_ == right.size_ && std::ranges::equal(byte_view(left.data_.data(), left.size_), byte_view(right.data_.data(), right.size_));
    }

private:
    std::array<std::byte, max_bytes> data_{};
    std::uint8_t size_{0};
};

}  // namespace ruvia

#endif  // RUVIA_ENABLE_HTTP3
