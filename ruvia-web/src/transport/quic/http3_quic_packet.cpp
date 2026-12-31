// Stateless QUIC packet header decoders and Version Negotiation / Stateless Reset encoders.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>

#include <ngtcp2/ngtcp2.h>

#include "ruvia/byte_view.h"
#include "ruvia/quic_types.h"
#include "transport/quic/http3_quic_connection.h"
#include "transport/quic/http3_quic_path.h"

namespace ruvia {

quic_packet_version_cid decode_quic_packet_version_cid(byte_view packet, std::size_t short_dcid_size) noexcept {
    if (packet.empty() || ((std::to_integer<unsigned int>(packet.front()) & 0x80U) == 0 && short_dcid_size > quic_max_cid_bytes)) {
        return {};
    }
    ngtcp2_version_cid header{};
    const auto decoded = ngtcp2_pkt_decode_version_cid(&header, reinterpret_cast<const std::uint8_t*>(packet.data()), packet.size(), short_dcid_size);
    if (decoded != 0 && decoded != NGTCP2_ERR_VERSION_NEGOTIATION) {
        return {};
    }
    // Unsupported versions and Version Negotiation use the version-independent
    // one-byte CID length, not the 20-byte limit of QUIC v1 and v2.
    if (decoded == 0 && header.version != 0 && (header.dcidlen > quic_max_cid_bytes || header.scidlen > quic_max_cid_bytes)) {
        return {};
    }
    return {
        .status_ = decoded == NGTCP2_ERR_VERSION_NEGOTIATION ? quic_packet_version_status::version_negotiation : quic_packet_version_status::ok,
        .version_ = header.version,
        .dcid_ = byte_view(reinterpret_cast<const std::byte*>(header.dcid), header.dcidlen),
        .scid_ = byte_view(reinterpret_cast<const std::byte*>(header.scid), header.scidlen),
    };
}

std::optional<quic_initial_packet_header> decode_quic_initial_packet(byte_view packet) noexcept {
    ngtcp2_pkt_hd header{};
    if (ngtcp2_accept(&header, reinterpret_cast<const std::uint8_t*>(packet.data()), packet.size()) != 0) {
        return std::nullopt;
    }
    return quic_initial_packet_header{
        .version_ = header.version,
        .dcid_ = detail::from_native_quic_cid(header.dcid),
        .scid_ = detail::from_native_quic_cid(header.scid),
        .token_ = header.token != nullptr ? byte_view(reinterpret_cast<const std::byte*>(header.token), header.tokenlen) : byte_view{},
    };
}

std::size_t write_quic_version_negotiation_packet(mutable_byte_view output, std::uint8_t unused_random, byte_view dcid, byte_view scid, argument_list<std::uint32_t> supported_versions) noexcept {
    constexpr auto max_cid_length = (std::numeric_limits<std::uint8_t>::max)();
    const auto versions = supported_versions.span();
    if (dcid.size() > max_cid_length || scid.size() > max_cid_length || versions.empty()) {
        return 0;
    }
    const auto header_bytes = 7 + dcid.size() + scid.size();
    if (output.size() < header_bytes || versions.size() > (output.size() - header_bytes) / sizeof(std::uint32_t)) {
        return 0;
    }
    const auto written = ngtcp2_pkt_write_version_negotiation(reinterpret_cast<std::uint8_t*>(output.data()), output.size(), unused_random, reinterpret_cast<const std::uint8_t*>(dcid.data()), dcid.size(), reinterpret_cast<const std::uint8_t*>(scid.data()), scid.size(), versions.data(), versions.size());
    return written > 0 ? static_cast<std::size_t>(written) : 0;
}

std::size_t write_http3_quic_stateless_reset(const http3_quic_stateless_reset_token& token, byte_view random_bytes, mutable_byte_view output, std::size_t max_packet_bytes) noexcept {
    constexpr std::size_t min_packet_bytes = 1 + NGTCP2_MIN_STATELESS_RESET_RANDLEN + NGTCP2_STATELESS_RESET_TOKENLEN;
    const std::size_t bound = (std::min)(output.size(), max_packet_bytes);
    if (bound < min_packet_bytes || random_bytes.size() < NGTCP2_MIN_STATELESS_RESET_RANDLEN) {
        return 0;
    }
    const std::size_t random_len = (std::min)(random_bytes.size(), bound - 1 - NGTCP2_STATELESS_RESET_TOKENLEN);
    if (random_len < NGTCP2_MIN_STATELESS_RESET_RANDLEN) {
        return 0;
    }
    ngtcp2_stateless_reset_token native_token{};
    std::memcpy(native_token.data, token.data(), token.size());
    const auto written = ngtcp2_pkt_write_stateless_reset2(reinterpret_cast<std::uint8_t*>(output.data()), bound, &native_token, reinterpret_cast<const std::uint8_t*>(random_bytes.data()), random_len);
    return written > 0 ? static_cast<std::size_t>(written) : 0;
}

}  // namespace ruvia
