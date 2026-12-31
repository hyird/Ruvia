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

namespace {
// Header form/unused bits, version and both CID length octets (RFC 8999 §6).
constexpr std::size_t version_negotiation_fixed_bytes = 7;
}  // namespace

quic_packet_version_cid decode_quic_packet_version_cid(byte_view packet, std::size_t short_dcid_size) noexcept {
    if (packet.empty()) {
        return {};
    }
    const bool long_header = (std::to_integer<unsigned int>(packet.front()) & 0x80U) != 0;
    if (!long_header && short_dcid_size > quic_max_cid_bytes) {
        return {};
    }
    ngtcp2_version_cid header{};
    const auto decoded = ngtcp2_pkt_decode_version_cid(&header, reinterpret_cast<const std::uint8_t*>(packet.data()), packet.size(), short_dcid_size);
    if (decoded != 0 && decoded != NGTCP2_ERR_VERSION_NEGOTIATION) {
        return {};
    }
    // ngtcp2 extracts the CIDs but does not inspect the Supported Version
    // list. Version 0 also denotes the absence of a version on short headers.
    if (long_header && header.version == 0) {
        const auto bytes = packet.size() - version_negotiation_fixed_bytes - header.dcidlen - header.scidlen;
        if (bytes == 0 || bytes % sizeof(std::uint32_t) != 0) {
            return {};
        }
    }
    return {
        .status_ = decoded == NGTCP2_ERR_VERSION_NEGOTIATION ? quic_packet_version_status::version_negotiation : quic_packet_version_status::ok,
        .version_ = header.version,
        .dcid_ = byte_view(reinterpret_cast<const std::byte*>(header.dcid), header.dcidlen),
        .scid_ = byte_view(reinterpret_cast<const std::byte*>(header.scid), header.scidlen),
    };
}

std::optional<quic_initial_packet_header> decode_quic_initial_packet(byte_view packet) noexcept {
    if (packet.size() < NGTCP2_MAX_UDP_PAYLOAD_SIZE) {
        return std::nullopt;
    }
    // Unlike ngtcp2_accept, the long-header decoder also returns the wire
    // offset of the packet number, including non-minimal varint encodings.
    ngtcp2_pkt_hd header{};
    const auto offset = ngtcp2_pkt_decode_hd_long(&header, reinterpret_cast<const std::uint8_t*>(packet.data()), packet.size());
    // This server does not advertise grease_quic_bit or issue NEW_TOKEN
    // tokens (RFC 9000 §17.2, RFC 9287 §3.1). A Retry token does not qualify.
    if (offset < 0 || header.type != NGTCP2_PKT_INITIAL || (header.flags & NGTCP2_PKT_FLAG_FIXED_BIT_CLEAR) != 0 || (header.tokenlen == 0 && header.dcid.datalen < quic_min_initial_dcid_bytes)) {
        return std::nullopt;
    }
    // RFC 9000 §12.2, RFC 9001 §5.4.2: the sample must fit in this
    // packet, not in a following packet coalesced in the same datagram.
    if (header.len < 4 + NGTCP2_HP_SAMPLELEN || header.len > packet.size() - static_cast<std::size_t>(offset)) {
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
    const auto header_bytes = version_negotiation_fixed_bytes + dcid.size() + scid.size();
    // Version zero identifies this packet, not a supported protocol (§5.4
    // of RFC 8999). GREASE versions, on the other hand, are permitted.
    if (output.size() < header_bytes || versions.size() > (output.size() - header_bytes) / sizeof(std::uint32_t) || std::ranges::find(versions, 0U) != versions.end()) {
        return 0;
    }
    const auto written = ngtcp2_pkt_write_version_negotiation(reinterpret_cast<std::uint8_t*>(output.data()), output.size(), unused_random, reinterpret_cast<const std::uint8_t*>(dcid.data()), dcid.size(), reinterpret_cast<const std::uint8_t*>(scid.data()), scid.size(), versions.data(), versions.size());
    return written > 0 ? static_cast<std::size_t>(written) : 0;
}

std::size_t write_http3_quic_stateless_reset(const http3_quic_stateless_reset_token& token, byte_view random_bytes, mutable_byte_view output, std::size_t max_packet_bytes) noexcept {
    // ngtcp2 sets the fixed bits in the first random byte and truncates
    // the prefix to leave room for the token (RFC 9000 §10.3).
    const std::size_t bound = (std::min)(output.size(), max_packet_bytes);
    ngtcp2_stateless_reset_token native_token{};
    std::memcpy(native_token.data, token.data(), token.size());
    const auto written = ngtcp2_pkt_write_stateless_reset2(reinterpret_cast<std::uint8_t*>(output.data()), bound, &native_token, reinterpret_cast<const std::uint8_t*>(random_bytes.data()), random_bytes.size());
    return written > 0 ? static_cast<std::size_t>(written) : 0;
}

}  // namespace ruvia
