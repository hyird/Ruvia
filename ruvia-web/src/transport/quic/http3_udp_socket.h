#pragma once

#if defined(RUVIA_ENABLE_HTTP3)

#if !defined(_WIN32)

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <system_error>
#include <utility>
#include <vector>

#include <asio/ip/udp.hpp>

#include "transport/quic/quic_connection_id.h"

namespace ruvia::detail {

class inherited_listener_sockets;

void close_http3_udp_fd(int fd) noexcept;

class unique_udp_fd final {
public:
    unique_udp_fd() noexcept = default;
    explicit unique_udp_fd(int fd) noexcept :
        fd_(fd) {}
    unique_udp_fd(unique_udp_fd&& other) noexcept :
        fd_(std::exchange(other.fd_, -1)) {}
    unique_udp_fd& operator=(unique_udp_fd&& other) noexcept {
        if (this != &other) {
            reset();
            fd_ = std::exchange(other.fd_, -1);
        }
        return *this;
    }
    unique_udp_fd(const unique_udp_fd&) = delete;
    unique_udp_fd& operator=(const unique_udp_fd&) = delete;
    ~unique_udp_fd() {
        reset();
    }

    [[nodiscard]] int get() const noexcept {
        return fd_;
    }
    [[nodiscard]] explicit operator bool() const noexcept {
        return fd_ >= 0;
    }
    [[nodiscard]] int release() noexcept {
        return std::exchange(fd_, -1);
    }
    void reset() noexcept {
        if (fd_ >= 0) {
            close_http3_udp_fd(std::exchange(fd_, -1));
        }
    }

private:
    int fd_{-1};
};

void enable_http3_packet_info(asio::ip::udp::socket& socket);

// Receives actual destination and ingress interface even for wildcard sockets.
// Socket is nonblocking; callers wait on the existing Asio reactor between bursts.
[[nodiscard]] std::size_t receive_http3_packet(asio::ip::udp::socket& socket, std::span<std::byte> bytes, asio::ip::udp::endpoint& remote, asio::ip::udp::endpoint& local, std::uint32_t& interface_index, std::error_code& error) noexcept;

[[nodiscard]] std::error_code send_http3_packet(asio::ip::udp::socket& socket, const asio::ip::udp::endpoint& remote, std::span<const std::byte> bytes, const asio::ip::udp::endpoint& local, std::uint32_t interface_index) noexcept;

// Binds every worker's SO_REUSEPORT UDP socket in worker index order 0..N-1
// (or claims inherited UDP sockets) and attaches Linux SO_ATTACH_REUSEPORT_CBPF
// when available.
[[nodiscard]] std::vector<int> bind_http3_listener_socket_fds(std::size_t worker_count, const asio::ip::udp::endpoint& configured_endpoint, const quic_endpoint_secret& secret, inherited_listener_sockets* inherited, std::optional<bool> ipv6_only);

}  // namespace ruvia::detail

#endif  // !defined(_WIN32)

#endif  // defined(RUVIA_ENABLE_HTTP3)
