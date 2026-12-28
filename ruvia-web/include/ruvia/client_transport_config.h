#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>

#include "ruvia/tls_config.h"

// The transport shape every outbound client shares: HTTP, raw TCP, Redis and
// database clients configure TLS and TCP socket policy with these two structs.

namespace ruvia {

enum class client_tls_mode : std::uint8_t {
    verify_identity,
    // Plaintext.
    disabled,
    // Encrypts the connection with TLS (preserving SNI, ALPN, minimum version,
    // outgoing record limit, and optional client certificate) without verifying
    // the server certificate chain or peer identity. Intended only for
    // explicitly opted-in endpoints (such as self-signed webhooks); native
    // database drivers reject this mode.
    insecure_skip_verify,
};

// The shared client TLS shape. Construction only validates and owns inputs;
// credential files are read during asynchronous connection preparation.
// Prepared HTTP, TCP and Redis stores are immutable snapshots; database
// drivers perform their native startup steps on the blocking pool and do not
// accept encrypted private keys. Clients default to TLS 1.2 or newer;
// minimum_version_ can require TLS 1.3. TLS 1.2 offers only ECDHE with AEAD suites, and every
// version refuses renegotiation. Every client verifies
// identities by subjectAltName type (RFC 9525): DNS names match DNS-ID entries,
// IP literals match IP entries, the subject Common Name is never used, and DNS
// wildcards cover only a complete left-most label.
struct client_tls_config final {
    client_tls_mode mode_{client_tls_mode::verify_identity};
    // Shared by HTTP, raw TCP, Redis and database clients. QUIC additionally
    // requires TLS 1.3, never lowering this one.
    tls_version minimum_version_{tls_version::tls_1_2};
    // The CA bundle that authenticates the server; when both ca_file_ and
    // ca_pem_ are empty, the system or driver trust store is used. Setting both
    // ca_file_ and ca_pem_ throws std::invalid_argument. Native database drivers
    // accept ca_file_ only and reject non-empty ca_pem_.
    std::optional<std::filesystem::path> ca_file_{};
    std::string ca_pem_{};
    // The certificate this client presents for mutual TLS (PEM files or, for
    // OpenSSL-backed HTTP/TCP/Redis clients, in-memory PEM).
    std::optional<tls_identity_config> identity_{};
    // SNI and verified peer name, an IP literal or ASCII DNS name; nullopt
    // uses the configured host. An IP literal matches IP subjectAltNames.
    std::optional<std::string> server_name_{};
    // 1..max_outgoing_tls_records；也适用于数据库连接。
    std::uint64_t max_outgoing_records_{max_outgoing_tls_records};
    // Opportunistically offloads outbound TCP TLS record encryption and
    // decryption to the Linux kernel (kTLS) when supported; falls back to
    // user-space OpenSSL otherwise. Ignored for QUIC, native database drivers
    // and platforms without kTLS.
    bool ktls_{true};
};

enum class tcp_no_delay_policy : std::uint8_t {
    system_default,
    enable,
};

enum class tcp_keep_alive_policy : std::uint8_t {
    system_default,
    enable,
};

// Socket policies applied to every outbound TCP connection of one client.
// Establishment fails when an enabled policy cannot be applied.
struct client_tcp_config final {
    tcp_no_delay_policy no_delay_{tcp_no_delay_policy::enable};
    tcp_keep_alive_policy keep_alive_{tcp_keep_alive_policy::enable};
};

inline void validate_client_tcp_config(const client_tcp_config& config) {
    switch (config.no_delay_) {
        case tcp_no_delay_policy::system_default:
        case tcp_no_delay_policy::enable:
            break;
        default:
            throw std::invalid_argument("TCP no-delay policy is invalid");
    }
    switch (config.keep_alive_) {
        case tcp_keep_alive_policy::system_default:
        case tcp_keep_alive_policy::enable:
            break;
        default:
            throw std::invalid_argument("TCP keepalive policy is invalid");
    }
}

}  // namespace ruvia
