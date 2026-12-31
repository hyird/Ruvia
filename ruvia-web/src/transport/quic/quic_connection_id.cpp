#include "transport/quic/quic_connection_id.h"

#if defined(RUVIA_ENABLE_HTTP3)

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

#include <ngtcp2/ngtcp2.h>
#include <ngtcp2/ngtcp2_crypto.h>

#include "ruvia/crypto.h"
#include "ruvia/detail/fnv1a.h"
#include "transport/quic/quic_connection_id_internal.h"

namespace ruvia {
namespace {

using detail::http3_cid_mix_prime_1;
using detail::http3_cid_mix_prime_2;
using detail::read_http3_be16;
using detail::read_http3_be32;

// Computes the 32-bit keyed digest of the 16 random bytes `cid[4..19]`. The
// high 16 bits mask the owner worker index in `cid[0..1]`; the full digest
// and the unmasked worker index feed `connection_id_tag`. Executed identically
// by the Linux SO_ATTACH_REUSEPORT_CBPF program.
[[nodiscard]] std::uint32_t connection_id_digest(const quic_endpoint_secret& secret, const std::byte* cid) noexcept {
    const auto k0 = read_http3_be32(secret.data());
    const auto k1 = read_http3_be32(secret.data() + 4);
    const auto k2 = read_http3_be32(secret.data() + 8);
    const auto k3 = read_http3_be32(secret.data() + 12);
    const auto w0 = read_http3_be32(cid + 4);
    const auto w1 = read_http3_be32(cid + 8);
    const auto w2 = read_http3_be32(cid + 12);
    const auto w3 = read_http3_be32(cid + 16);
    std::uint32_t acc = (w0 ^ k0) * http3_cid_mix_prime_1;
    acc = (acc ^ w1 ^ k1) * http3_cid_mix_prime_2;
    acc = (acc ^ w2 ^ k2) * http3_cid_mix_prime_1;
    acc = (acc ^ w3 ^ k3) * http3_cid_mix_prime_2;
    return acc ^ (acc >> 16);
}

[[nodiscard]] std::uint16_t connection_id_tag(const quic_endpoint_secret& secret, std::uint32_t digest, std::uint16_t worker_index) noexcept {
    const auto k4 = read_http3_be32(secret.data() + 16);
    const std::uint32_t mixed = (digest ^ k4 ^ static_cast<std::uint32_t>(worker_index)) * http3_cid_mix_prime_1;
    return static_cast<std::uint16_t>(mixed ^ (mixed >> 16));
}

}  // namespace

std::optional<quic_cid> make_routed_quic_cid(const quic_endpoint_secret& secret, std::size_t worker_index) noexcept {
    if (!std::in_range<std::uint16_t>(worker_index)) {
        return std::nullopt;
    }
    std::array<std::byte, quic_routed_cid_bytes> bytes{};
    if (!fill_random_bytes(std::span(bytes).subspan(4))) {
        return std::nullopt;
    }
    const auto worker = static_cast<std::uint16_t>(worker_index);
    const auto digest = connection_id_digest(secret, bytes.data());
    const auto masked_worker = static_cast<std::uint16_t>(worker ^ static_cast<std::uint16_t>(digest >> 16));
    const auto tag = connection_id_tag(secret, digest, worker);
    bytes[0] = static_cast<std::byte>(masked_worker >> 8);
    bytes[1] = static_cast<std::byte>(masked_worker);
    bytes[2] = static_cast<std::byte>(tag >> 8);
    bytes[3] = static_cast<std::byte>(tag);
    return quic_cid::try_from_value(bytes);
}

std::optional<std::size_t> routed_quic_cid_owner(const quic_endpoint_secret& secret, byte_view cid, std::size_t worker_count) noexcept {
    if (cid.size() != quic_routed_cid_bytes) {
        return std::nullopt;
    }
    const auto digest = connection_id_digest(secret, cid.data());
    const auto worker = static_cast<std::uint16_t>(read_http3_be16(cid.data()) ^ static_cast<std::uint16_t>(digest >> 16));
    if (static_cast<std::size_t>(worker) >= worker_count) {
        return std::nullopt;
    }
    if (read_http3_be16(cid.data() + 2) != connection_id_tag(secret, digest, worker)) {
        return std::nullopt;
    }
    return static_cast<std::size_t>(worker);
}

std::size_t quic_initial_worker(const quic_endpoint_secret& secret, byte_view cid, std::size_t worker_count) noexcept {
    // Match the optional Linux cBPF selector, so software dispatch keeps the
    // same owner when SO_REUSEPORT members change or no selector is available.
    if (cid.size() == quic_routed_cid_bytes) {
        return connection_id_digest(secret, cid.data()) % worker_count;
    }
    if (cid.size() >= quic_min_initial_dcid_bytes) {
        const auto first = read_http3_be32(cid.data()) ^ read_http3_be32(secret.data());
        const auto second = read_http3_be32(cid.data() + 4) ^ read_http3_be32(secret.data() + 4);
        const auto mixed = ((first * http3_cid_mix_prime_1) ^ second) * http3_cid_mix_prime_2;
        return (mixed >> 16) % worker_count;
    }
    auto hash = detail::fnv1a_accumulate(detail::fnv1a_offset_basis, std::string_view(reinterpret_cast<const char*>(secret.data()), secret.size()));
    hash = detail::fnv1a_accumulate(hash, std::string_view(reinterpret_cast<const char*>(cid.data()), cid.size()));
    return static_cast<std::size_t>(hash % worker_count);
}

std::optional<http3_quic_stateless_reset_token> make_quic_stateless_reset_token(const quic_endpoint_secret& secret, byte_view cid) noexcept {
    if (cid.size() > quic_max_cid_bytes) {
        return std::nullopt;
    }
    ngtcp2_cid native{};
    ngtcp2_cid_init(&native, reinterpret_cast<const std::uint8_t*>(cid.data()), cid.size());
    http3_quic_stateless_reset_token token{};
    if (ngtcp2_crypto_generate_stateless_reset_token(reinterpret_cast<std::uint8_t*>(token.data()), reinterpret_cast<const std::uint8_t*>(secret.data()), secret.size(), &native) != 0) {
        return std::nullopt;
    }
    return token;
}

}  // namespace ruvia

#endif
