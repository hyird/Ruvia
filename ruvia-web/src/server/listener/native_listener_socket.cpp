#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
// windows.h would otherwise pull in winsock.h, which conflicts with Asio's winsock2.h.
#include <windows.h>
#include <ws2tcpip.h>
#else
#include <fcntl.h>
#include <netinet/in.h>
#if defined(__APPLE__)
#include <netinet/tcp.h>
#include <netinet/tcp_fsm.h>
#endif
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <asio/error.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/ip/udp.hpp>

#include "ruvia/listen_config.h"
#include "server/listener/server_listener.h"

namespace ruvia::detail {
namespace {

#if defined(_WIN32)
using socket_length = int;

[[nodiscard]] SOCKET os_socket(native_socket socket) noexcept {
    return static_cast<SOCKET>(socket);
}
#else
using socket_length = socklen_t;

[[nodiscard]] int os_socket(native_socket socket) noexcept {
    return socket;
}
#endif

[[noreturn]] void throw_socket_error(const char* message) {
#if defined(_WIN32)
    const auto code = ::WSAGetLastError();
#else
    const auto code = errno;
#endif
    throw std::system_error(code, asio::system_category(), message);
}

void set_socket_option(native_socket socket, int level, int name, int value, const char* message) {
    if (::setsockopt(os_socket(socket), level, name, reinterpret_cast<const char*>(&value), static_cast<socket_length>(sizeof(value))) != 0) {
        throw_socket_error(message);
    }
}

// The integer SOL_SOCKET option `name`; nullopt when `socket` is no socket.
[[nodiscard]] std::optional<int> socket_option(native_socket socket, int name) noexcept {
    int value = 0;
    auto length = static_cast<socket_length>(sizeof(value));
    if (::getsockopt(os_socket(socket), SOL_SOCKET, name, reinterpret_cast<char*>(&value), &length) != 0) {
        return std::nullopt;
    }
    return value;
}

// Whether `socket` is bound to exactly `endpoint`, in its address family.
template <typename endpoint_type>
[[nodiscard]] bool bound_to(native_socket socket, const endpoint_type& endpoint) {
    endpoint_type local;
    auto length = static_cast<socket_length>(local.capacity());
    if (::getsockname(os_socket(socket), local.data(), &length) != 0 || length <= 0 || static_cast<std::size_t>(length) > local.capacity() || local.data()->sa_family != endpoint.data()->sa_family) {
        return false;
    }
    local.resize(static_cast<std::size_t>(length));
    return local == endpoint;
}

// Inherited handles leave with an exec (or a Windows child process) only when
// the application hands them out again.
void mark_close_on_exec(native_socket socket) {
#if defined(_WIN32)
    if (::SetHandleInformation(reinterpret_cast<HANDLE>(os_socket(socket)), HANDLE_FLAG_INHERIT, 0) == 0) {
        throw std::system_error(static_cast<int>(::GetLastError()), asio::system_category(), "failed to make an inherited listener socket non-inheritable");
    }
#else
    const int flags = ::fcntl(socket, F_GETFD);
    if (flags == -1 || ::fcntl(socket, F_SETFD, flags | FD_CLOEXEC) == -1) {
        throw std::system_error(errno, asio::system_category(), "failed to mark an inherited listener socket close-on-exec");
    }
#endif
}

void ensure_socket_kind(native_socket socket, int type, [[maybe_unused]] int protocol, const char* message) {
    if (socket_option(socket, SO_TYPE) != type) {
        throw std::invalid_argument(message);
    }
#if defined(SO_PROTOCOL)
    if (socket_option(socket, SO_PROTOCOL) != protocol) {
        throw std::invalid_argument(message);
    }
#endif
}

void ensure_ipv6_only(native_socket socket, bool ipv6, std::optional<bool> expected) {
    if (!expected) {
        return;
    }
    int value = 0;
    auto length = static_cast<socket_length>(sizeof(value));
    if (!ipv6 || ::getsockopt(os_socket(socket), IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<char*>(&value), &length) != 0 || (value != 0) != *expected) {
        throw std::invalid_argument("inherited listener IPV6_V6ONLY does not match its configuration");
    }
}

}  // namespace

void close_native_socket(native_socket socket) noexcept {
#if defined(_WIN32)
    if (socket != invalid_native_socket) {
        (void)::closesocket(os_socket(socket));
    }
#else
    if (socket >= 0) {
        (void)::close(socket);
    }
#endif
}

bool tcp_socket_listening(native_socket socket) noexcept {
#if defined(__APPLE__)
    // Darwin defines SO_ACCEPTCONN but getsockopt returns ENOPROTOOPT.
    tcp_connection_info info{};
    socklen_t length = sizeof(info);
    return ::getsockopt(socket, IPPROTO_TCP, TCP_CONNECTION_INFO, &info, &length) == 0 && info.tcpi_state == TCPS_LISTEN;
#else
    return socket_option(socket, SO_ACCEPTCONN).value_or(0) != 0;
#endif
}

void adopt_inherited_tcp_socket(native_socket socket, const asio::ip::tcp::endpoint& endpoint, const char* message, std::optional<bool> ipv6_only) {
    ensure_socket_kind(socket, SOCK_STREAM, IPPROTO_TCP, message);
    if (!tcp_socket_listening(socket) || !bound_to(socket, endpoint)) {
        throw std::invalid_argument(message);
    }
    ensure_ipv6_only(socket, endpoint.address().is_v6(), ipv6_only);
    mark_close_on_exec(socket);
}

void adopt_inherited_udp_socket(native_socket socket, const asio::ip::udp::endpoint& endpoint, const char* message, std::optional<bool> ipv6_only) {
    ensure_socket_kind(socket, SOCK_DGRAM, IPPROTO_UDP, message);
    if (!bound_to(socket, endpoint)) {
        throw std::invalid_argument(message);
    }
    ensure_ipv6_only(socket, endpoint.address().is_v6(), ipv6_only);
    mark_close_on_exec(socket);
}

socket_owner bind_tcp_listener(const asio::ip::tcp::endpoint& endpoint, std::optional<bool> ipv6_only) {
    const int family = endpoint.protocol().family();
#if defined(_WIN32)
    socket_owner listener(::WSASocketW(family, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT));
#else
    int type = SOCK_STREAM;
#if defined(SOCK_CLOEXEC)
    type |= SOCK_CLOEXEC;
#endif
    socket_owner listener(::socket(family, type, IPPROTO_TCP));
#endif
    const auto fd = listener.get();
    if (fd == invalid_native_socket) {
        throw_socket_error("failed to open TCP listener socket");
    }
#if defined(_WIN32)
    set_socket_option(fd, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, 1, "failed to enable TCP listener SO_EXCLUSIVEADDRUSE");
#else
#if !defined(SOCK_CLOEXEC)
    mark_close_on_exec(fd);
#endif
    set_socket_option(fd, SOL_SOCKET, SO_REUSEADDR, 1, "failed to enable TCP listener SO_REUSEADDR");
#if defined(SO_REUSEPORT)
    set_socket_option(fd, SOL_SOCKET, SO_REUSEPORT, 1, "failed to enable TCP listener SO_REUSEPORT");
#else
    throw std::system_error(asio::error::operation_not_supported, "TCP worker listeners require SO_REUSEPORT");
#endif
#endif
    if (ipv6_only) {
        set_socket_option(fd, IPPROTO_IPV6, IPV6_V6ONLY, *ipv6_only ? 1 : 0, "failed to configure TCP listener IPV6_V6ONLY");
    }
    if (::bind(os_socket(fd), endpoint.data(), static_cast<socket_length>(endpoint.size())) != 0) {
        throw_socket_error("failed to bind TCP listener socket");
    }
    if (::listen(os_socket(fd), SOMAXCONN) != 0) {
        throw_socket_error("failed to listen on TCP socket");
    }
    return listener;
}

#if !defined(_WIN32)
socket_owner duplicate_native_socket(native_socket socket, socket_duplication purpose) {
    // An exec in another thread must never observe an internal copy, even
    // between duplication and adoption by the new listener.
    const int duplicate = purpose == socket_duplication::export_for_exec ? ::dup(socket) : ::fcntl(socket, F_DUPFD_CLOEXEC, 0);
    if (duplicate < 0) {
        throw_socket_error("failed to duplicate a listener socket");
    }
    return socket_owner(duplicate);
}
#endif

inherited_listener_sockets::~inherited_listener_sockets() {
    for (const auto socket : tcp_) {
        close_native_socket(socket);
    }
    for (const auto socket : udp_) {
        close_native_socket(socket);
    }
}

}  // namespace ruvia::detail

namespace ruvia {

ephemeral_tcp_listener::ephemeral_tcp_listener(ephemeral_tcp_listener&& other) noexcept :
    port_(std::exchange(other.port_, port_number{0})),
    sockets_(std::move(other.sockets_)) {}

ephemeral_tcp_listener& ephemeral_tcp_listener::operator=(ephemeral_tcp_listener&& other) noexcept {
    if (this != &other) {
        close_all();
        port_ = std::exchange(other.port_, port_number{0});
        sockets_ = std::move(other.sockets_);
    }
    return *this;
}

ephemeral_tcp_listener::~ephemeral_tcp_listener() {
    close_all();
}

void ephemeral_tcp_listener::close_all() noexcept {
    for (const auto socket : sockets_) {
        detail::close_native_socket(socket);
    }
    sockets_.clear();
}

listener_sockets ephemeral_tcp_listener::take_http_sockets() && noexcept {
    listener_sockets result;
    result.http_.swap(sockets_);
    port_ = port_number{0};
    return result;
}

listener_sockets ephemeral_tcp_listener::take_https_sockets() && noexcept {
    listener_sockets result;
    result.https_.swap(sockets_);
    port_ = port_number{0};
    return result;
}

ephemeral_tcp_listener bind_ephemeral_tcp_listener(borrowed_text address_text, std::size_t worker_count, std::optional<bool> ipv6_only) {
    if (worker_count == 0) {
        throw std::invalid_argument("ephemeral TCP listener requires at least one worker");
    }
    const auto address = detail::normalize_listen_address(address_text.view());
    if (ipv6_only.has_value() && !address.is_v6()) {
        throw std::invalid_argument("IPV6_V6ONLY requires an IPv6 listen address");
    }

    ephemeral_tcp_listener result;
#if defined(_WIN32)
    worker_count = 1;  // One acceptor for the entire group.
#endif
    result.sockets_.reserve(worker_count);
    auto first = detail::bind_tcp_listener({address, 0}, ipv6_only);
    asio::ip::tcp::endpoint bound;
    auto length = static_cast<detail::socket_length>(bound.capacity());
    if (::getsockname(first.get(), bound.data(), &length) != 0) {
        detail::throw_socket_error("failed to query ephemeral TCP port");
    }
    bound.resize(static_cast<std::size_t>(length));
    result.port_ = port_number(bound.port());
    result.sockets_.push_back(first.release());
#if !defined(_WIN32)
    for (std::size_t i = 1; i < worker_count; ++i) {
#if defined(__APPLE__)
        auto next = detail::duplicate_native_socket(result.sockets_.front(), detail::socket_duplication::internal);
#else
        auto next = detail::bind_tcp_listener(bound, ipv6_only);
#endif
        result.sockets_.push_back(next.release());
    }
#endif
    return result;
}

}  // namespace ruvia
