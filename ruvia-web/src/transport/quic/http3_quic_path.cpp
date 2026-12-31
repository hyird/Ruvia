// OS sockaddr <-> ngtcp2_path / CID / timeout adapters for QUIC.

#include "transport/quic/http3_quic_path.h"

#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <stdexcept>

#include <ngtcp2/ngtcp2.h>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <netinet/in.h>
#include <sys/socket.h>
#endif

#include "ruvia/byte_view.h"
#include "ruvia/ip_address.h"

namespace ruvia::detail {

namespace {

[[nodiscard]] constexpr std::uint16_t convert_port_byte_order(std::uint16_t port) noexcept {
    static_assert(std::endian::native == std::endian::little || std::endian::native == std::endian::big);
    if constexpr (std::endian::native == std::endian::little) {
        return static_cast<std::uint16_t>((port << 8) | (port >> 8));
    } else {
        return port;
    }
}

[[nodiscard]] ngtcp2_socklen encode_endpoint(const ip_endpoint& endpoint, ngtcp2_sockaddr_union& storage) noexcept {
    const auto addr = endpoint.address();
    const auto bytes = addr.bytes();
    if (addr.family() == ip_address_family::ipv4) {
        sockaddr_in sin{};
        sin.sin_family = AF_INET;
        sin.sin_port = convert_port_byte_order(endpoint.port().value());
        std::memcpy(&sin.sin_addr, bytes.data(), 4);
        std::memcpy(&storage.in, &sin, sizeof(sin));
        return static_cast<ngtcp2_socklen>(sizeof(sockaddr_in));
    }
    sockaddr_in6 sin6{};
    sin6.sin6_family = AF_INET6;
    sin6.sin6_port = convert_port_byte_order(endpoint.port().value());
    sin6.sin6_scope_id = addr.scope_id();
    std::memcpy(&sin6.sin6_addr, bytes.data(), 16);
    std::memcpy(&storage.in6, &sin6, sizeof(sin6));
    return static_cast<ngtcp2_socklen>(sizeof(sockaddr_in6));
}

[[nodiscard]] ip_endpoint decode_native_endpoint(const ngtcp2_addr& address) noexcept {
    if (address.addr == nullptr || address.addrlen == 0) {
        return {};
    }
    if (address.addr->sa_family == AF_INET && address.addrlen >= sizeof(sockaddr_in)) {
        sockaddr_in sin{};
        std::memcpy(&sin, address.addr, sizeof(sin));
        std::array<std::uint8_t, 4> octets{};
        std::memcpy(octets.data(), &sin.sin_addr, octets.size());
        return ip_endpoint{ip_address::ipv4(octets), port_number{convert_port_byte_order(sin.sin_port)}};
    }
    if (address.addr->sa_family == AF_INET6 && address.addrlen >= sizeof(sockaddr_in6)) {
        sockaddr_in6 sin6{};
        std::memcpy(&sin6, address.addr, sizeof(sin6));
        std::array<std::uint8_t, 16> octets{};
        std::memcpy(octets.data(), &sin6.sin6_addr, octets.size());
        return ip_endpoint{ip_address::ipv6(octets, sin6.sin6_scope_id), port_number{convert_port_byte_order(sin6.sin6_port)}};
    }
    return {};
}

}  // namespace

ngtcp2_cid to_native_quic_cid(const quic_cid& cid) noexcept {
    ngtcp2_cid native{};
    native.datalen = cid.size();
    if (native.datalen != 0) {
        std::memcpy(native.data, cid.data(), native.datalen);
    }
    return native;
}

quic_cid from_native_quic_cid(const ngtcp2_cid& cid) noexcept {
    return quic_cid::try_from_value(byte_view(reinterpret_cast<const std::byte*>(cid.data), cid.datalen)).value_or(quic_cid{});
}

ngtcp2_duration to_native_quic_timeout(std::optional<std::chrono::nanoseconds> value, ngtcp2_duration disabled_value) {
    if (!value.has_value()) {
        return disabled_value;
    }
    if (value->count() <= 0) {
        throw std::invalid_argument("QUIC timeout must be positive or std::nullopt");
    }
    return static_cast<ngtcp2_duration>(value->count());
}

void encode_native_quic_path(const http3_quic_path& path, ngtcp2_path_storage& output) noexcept {
    ngtcp2_path_storage_zero(&output);
    const auto local_len = encode_endpoint(path.local_, output.local_addrbuf);
    const auto remote_len = encode_endpoint(path.remote_, output.remote_addrbuf);
    output.path.local.addr = &output.local_addrbuf.sa;
    output.path.local.addrlen = local_len;
    output.path.remote.addr = &output.remote_addrbuf.sa;
    output.path.remote.addrlen = remote_len;
    output.path.user_data = reinterpret_cast<void*>(path.user_data_);
}

http3_quic_path decode_native_quic_path(const ngtcp2_path& path) noexcept {
    return {
        .local_ = decode_native_endpoint(path.local),
        .remote_ = decode_native_endpoint(path.remote),
        .user_data_ = reinterpret_cast<std::uintptr_t>(path.user_data),
    };
}

}  // namespace ruvia::detail
