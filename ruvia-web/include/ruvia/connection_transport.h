#pragma once

#include <concepts>
#include <cstdint>
#include <exception>
#include <optional>
#include <string_view>
#include <system_error>
#include <type_traits>

#include "ruvia/borrowed_text.h"
#include "ruvia/ip_address.h"

namespace ruvia {

enum class connection_carrier : std::uint8_t {
    tcp,
    quic,
};

// An owning value snapshot of the endpoints assigned at connection admission.
class connection_endpoints final {
public:
    constexpr connection_endpoints() noexcept = default;
    constexpr connection_endpoints(std::uint64_t id, ip_endpoint local, ip_endpoint remote) noexcept :
        id_(id),
        local_(local),
        remote_(remote) {}

    // Process-wide unique transport ID across workers, hosts and restarts.
    // Every request and observation on one connection shares this ID; retired
    // IDs are never reused. Never zero for a served connection; zero for a
    // test_app request, which has no transport connection.
    [[nodiscard]] constexpr std::uint64_t connection_id() const noexcept {
        return id_;
    }

    // The server endpoint the connection reached (the initial datagram's
    // destination for HTTP/3, including on wildcard listeners).
    [[nodiscard]] constexpr ip_endpoint local() const noexcept {
        return local_;
    }

    // The peer endpoint at admission, or the configured source override
    // (for example, from PROXY protocol). HTTP forwarding headers do not
    // change it; use connection_info::client() for the request's caller.
    [[nodiscard]] constexpr ip_endpoint remote() const noexcept {
        return remote_;
    }

    friend constexpr bool operator==(const connection_endpoints&, const connection_endpoints&) noexcept = default;

private:
    std::uint64_t id_{};
    ip_endpoint local_{};
    ip_endpoint remote_{};
};

static_assert(std::is_trivially_copyable_v<connection_endpoints>);

class plain_connection_transport final {};

// Views borrow the connection's TLS session, which outlives every request and
// callback the connection serves.
class tls_connection_transport final {
public:
    constexpr tls_connection_transport(std::optional<borrowed_text> client_certificate_subject, borrowed_text alpn, borrowed_text server_name, bool ktls_send = false, bool ktls_recv = false) noexcept :
        client_certificate_subject_(client_certificate_subject ? std::optional{client_certificate_subject->view()} : std::nullopt),
        alpn_(alpn.view()),
        server_name_(server_name.view()),
        ktls_send_(ktls_send),
        ktls_recv_(ktls_recv) {}

    template <typename string_type>
        requires(!std::is_lvalue_reference_v<string_type> && std::convertible_to<const string_type&, std::string_view> && !std::constructible_from<borrowed_text, string_type&&>)
    tls_connection_transport(std::optional<string_type>&&, borrowed_text, borrowed_text, bool = false, bool = false) = delete;
    template <typename string_type>
        requires(!std::is_lvalue_reference_v<string_type> && std::convertible_to<const string_type&, std::string_view> && !std::constructible_from<borrowed_text, string_type&&>)
    tls_connection_transport(const std::optional<string_type>&&, borrowed_text, borrowed_text, bool = false, bool = false) = delete;

    // Verified client certificate subject DN. Absence means no certificate;
    // an engaged empty value is a certificate with an empty Subject (RFC 5280
    // section 4.1.2.6), not an unauthenticated connection.
    [[nodiscard]] constexpr std::optional<std::string_view> client_certificate_subject() const noexcept {
        return client_certificate_subject_;
    }

    // The application protocol the handshake selected (RFC 7301); empty when
    // the client offered no ALPN.
    [[nodiscard]] constexpr std::string_view alpn() const noexcept {
        return alpn_;
    }

    // The host_name the client sent in server_name (RFC 6066 §3); empty when
    // it sent none.
    [[nodiscard]] constexpr std::string_view server_name() const noexcept {
        return server_name_;
    }

    // Whether the kernel TLS (kTLS) transmit or receive data path is active on
    // this TCP TLS connection; always false for QUIC or user-space TLS.
    [[nodiscard]] constexpr bool ktls_send() const noexcept {
        return ktls_send_;
    }
    [[nodiscard]] constexpr bool ktls_recv() const noexcept {
        return ktls_recv_;
    }

private:
    std::optional<std::string_view> client_certificate_subject_;
    std::string_view alpn_;
    std::string_view server_name_;
    bool ktls_send_{false};
    bool ktls_recv_{false};
};

// Classifies normal peer disconnects (EOF, broken pipe, connection reset or
// aborted across POSIX, Winsock and Asio) without exposing Asio error headers.
[[nodiscard]] bool is_peer_disconnect_error(const std::error_code& error) noexcept;

// True when `error` is either a peer disconnect or a local cancellation.
[[nodiscard]] bool is_peer_disconnect_or_cancellation(const std::error_code& error) noexcept;

// True when `exception` is a std::system_error classified as peer disconnect
// or cancellation, or a blocking_operation_rejected caused by cancellation or
// worker/pool stop.
[[nodiscard]] bool is_peer_disconnect_or_cancellation(const std::exception_ptr& exception) noexcept;

}  // namespace ruvia
