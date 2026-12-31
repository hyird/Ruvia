#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "ruvia/connection_transport.h"
#include "ruvia/ip_address.h"
#include "ruvia/move_only_function.h"

namespace ruvia {

// Trust sources shared by outbound clients and server mTLS client verification.
struct tls_system_trust final {
    [[nodiscard]] friend bool operator==(const tls_system_trust&, const tls_system_trust&) noexcept = default;
};

struct tls_ca_file final {
    std::filesystem::path path_{};

    [[nodiscard]] friend bool operator==(const tls_ca_file&, const tls_ca_file&) = default;
};

struct tls_ca_pem final {
    std::string pem_{};

    [[nodiscard]] friend bool operator==(const tls_ca_pem&, const tls_ca_pem&) = default;
};

using tls_trust_source = std::variant<tls_system_trust, tls_ca_file, tls_ca_pem>;

// PEM certificate chain and private key files on disk. Paths must not be empty
// or contain NUL; they reach OpenSSL as UTF-8, so a native Windows name never
// narrows through the ANSI code page.
struct tls_identity_files final {
    std::filesystem::path certificate_chain_file_{};
    std::filesystem::path private_key_file_{};
};

// In-memory PEM certificate chain (leaf followed by chain) and private key.
struct tls_identity_pem final {
    std::string certificate_chain_pem_{};
    std::string private_key_pem_{};
};

using tls_identity_source = std::variant<tls_identity_files, tls_identity_pem>;

// One certificate chain and its private key, from exactly one source: two PEM
// files or in-memory PEM text. Both file paths and in-memory PEM work
// everywhere, including HTTPS listeners, tls_certificate_store, OpenSSL-backed
// clients (HTTP, TCP, Redis), and native database drivers (MariaDB, PostgreSQL).
// A non-empty password decrypts the key; its binary bytes, including embedded
// NUL, are preserved. Listener configuration stages these bytes;
// starting/adding a listener, replacing identities and certificate-store
// updates parse once off-worker and cleanse their owned password/PEM copies.
struct tls_identity_config final {
    tls_identity_source source_{};
    std::string private_key_password_{};
};

// Server listener identity pairing a certificate/key with an optional DER
// OCSPResponse (RFC 6960 §4.2.1) stapled with this identity (RFC 6066 §8
// status_request; in TLS 1.3 the leaf's CertificateEntry extension, RFC 8446
// §4.4.2.1), sent only to a client that requests OCSP status and only with
// this identity. Empty staples nothing. Invalid DER (including trailing bytes
// or BER) throws std::invalid_argument when identities load. The bytes are
// served as given; the caller owns certificate association, signature and
// freshness checks. No fetching or refresh: replace_tls_identities() installs
// a renewed response with its identity.
struct tls_server_identity_config final {
    tls_identity_config identity_{};
    std::vector<std::byte> ocsp_response_{};
};

// The ceiling and default of every max_outgoing_records_: a connection-wide
// record budget that stays below the RFC 9846 §5.5 AES-GCM per-key usage
// limit. It counts handshake, control and KeyUpdate records, a key update
// does not reset it, and reaching it ends the connection.
inline constexpr std::uint64_t max_outgoing_tls_records = std::uint64_t{1} << 23;

using tls_certificate_id = std::uint64_t;

// Immutable ClientHello views, valid only during the selection callback.
// Wire lists are decoded into host-order uint16 protocol identifiers and ALPN
// protocol name views. Absent extensions have empty views. No OpenSSL object,
// file access or borrowed application identity is needed.
struct tls_certificate_selection final {
    std::uint64_t connection_id_{};
    ip_address remote_address_{};
    port_number remote_port_{};
    std::string_view server_name_{};
    std::optional<ip_address> local_address_{};
    port_number local_port_{};
    connection_carrier carrier_{connection_carrier::tcp};
    std::uint16_t legacy_version_{};
    std::span<const std::uint16_t> cipher_suites_{};
    std::span<const std::uint16_t> signature_algorithms_{};
    std::span<const std::uint16_t> supported_versions_{};
    std::span<const std::uint16_t> supported_groups_{};
    std::span<const std::string_view> alpn_{};

    [[nodiscard]] constexpr bool quic() const noexcept {
        return carrier_ == connection_carrier::quic;
    }
    [[nodiscard]] bool offers_signature_algorithm(std::uint16_t algorithm) const noexcept;
};

// TLS wire ProtocolVersion values. TLS 1.0 and 1.1 are not offered (RFC 8996
// §2-3, RFC 9325 §3.1.1).
enum class tls_version : std::uint16_t {
    tls_1_2 = 0x0303,
    tls_1_3 = 0x0304,
};

// Outcome of one dynamic certificate selection: the certificate ID plus
// optional per-connection TLS policy overrides applied before handshake
// completion. Implicitly constructible from tls_certificate_id so selectors
// that only choose an identity need not name the struct.
struct tls_certificate_selection_result final {
    tls_certificate_id certificate_id_{0};
    // Optional per-connection minimum TLS version override (TCP TLS only;
    // QUIC always requires TLS 1.3).
    std::optional<tls_version> minimum_version_{};
    // Optional per-connection HTTP/2 ALPN override on TCP TLS listeners:
    // false disables offering "h2" during ALPN selection for this handshake.
    std::optional<bool> allow_http2_{};

    constexpr tls_certificate_selection_result() noexcept = default;
    constexpr tls_certificate_selection_result(tls_certificate_id id) noexcept :
        certificate_id_(id) {}
    constexpr tls_certificate_selection_result(tls_certificate_id id, std::optional<tls_version> minimum_version, std::optional<bool> allow_http2 = std::nullopt) noexcept :
        certificate_id_(id),
        minimum_version_(minimum_version),
        allow_http2_(allow_http2) {}
};

// nullopt rejects the handshake. Exceptions and IDs absent from the snapshot
// also fail closed, including on resumed handshakes. Calls may run concurrently
// on different workers; the callable must synchronize its own mutable state.
using tls_certificate_selector = move_only_function<std::optional<tls_certificate_selection_result>(const tls_certificate_selection&) const>;

// The live certificate library referenced by tls_stored_identity and
// tls_selected_identities; the class is defined in "tls_certificate_store.h".
class tls_certificate_store;

enum class tls_client_certificate_requirement : std::uint8_t {
    optional,
    required,
};

struct tls_client_certificate_config final {
    // The CA trust source that verifies presented client certificates. Absent
    // disables client certificate verification (required mode without a CA
    // throws std::invalid_argument). Supports system trust, a CA file, or
    // in-memory CA PEM. Optional mode admits a client without a certificate;
    // required mode rejects it.
    std::optional<tls_trust_source> ca_{};
    tls_client_certificate_requirement requirement_{tls_client_certificate_requirement::optional};
};

// An additional identity served when the client's server_name (RFC 6066 SNI)
// equals host_, compared ASCII case-insensitively. A host_ "*.example.com" is
// a wildcard covering exactly one whole left-most label (RFC 6125 §6.4.3):
// "a.example.com", but neither "example.com" nor "a.b.example.com". An exact
// host_ wins over a wildcard covering the same name.
struct tls_sni_config final {
    std::string host_{};
    tls_server_identity_config identity_{};
};

// An additional identity served on connections that arrived at address_, a
// numeric IP address that is not unspecified (an IPv4-mapped IPv6 address
// equals its IPv4 form), when the client sent no server_name or one matching
// no sni_ entry -- typically a listener bound to a wildcard address serving
// clients that connect by IP literal, which RFC 6066 forbids naming in SNI.
// Both TLS over TCP and HTTP/3 use the actual destination address, including
// wildcard listeners; QUIC retains packet destination/interface information
// when handing datagrams between workers and selecting the reply source.
struct tls_local_address_config final {
    std::string address_{};
    tls_server_identity_config identity_{};
};

// Identities fixed in configuration. Each handshake selects once, when its
// ClientHello is processed: an exact sni_ host, else a wildcard sni_ host,
// else a local_addresses_ entry, else primary_. A client offering no
// server_name, or one matching nothing, is thus still served: a product
// choice for single-certificate and wildcard deployments, deliberately not
// RFC 9325 §3.7's unrecognized_name alert.
struct tls_fixed_identities final {
    tls_server_identity_config primary_{};
    std::vector<tls_sni_config> sni_{};
    std::vector<tls_local_address_config> local_addresses_{};
};

// Every handshake presents the certificate currently stored under id_ in a
// live library shared by every worker and both TLS transports. store_ must
// not be null and id_ not zero (std::invalid_argument). Updating the library
// never rebuilds contexts, ticket keys or caches.
struct tls_stored_identity final {
    std::shared_ptr<tls_certificate_store> store_{};
    tls_certificate_id id_{};
};

// select_ chooses, per handshake, the ID to present from a live library
// shared by every worker and both TLS transports. Neither pointer may be null
// (std::invalid_argument). Updating the library never rebuilds contexts,
// ticket keys or caches.
struct tls_selected_identities final {
    std::shared_ptr<tls_certificate_store> store_{};
    std::shared_ptr<const tls_certificate_selector> select_{};
};

// One HTTPS listener's TLS settings. The listener negotiates minimum_version_
// (TLS 1.2 or 1.3) or newer; its TLS 1.2 suites are ECDHE with AEAD only,
// chosen by server preference; renegotiation is refused. For HTTP dispatch,
// ALPN prefers h2 if built with RUVIA_ENABLE_HTTP2, followed by http/1.1 and
// http/1.0. The paired HTTP/3 service (https_service::transport_) uses the
// same identities over QUIC with TLS 1.3 only and ALPN h3 only.
// Sessions resume across workers of the listener, in every supported TLS
// version only under the server_name (compared ASCII case-insensitively) they
// were established with, and across application::replace_tls_identities(). Ticket
// keys rotate every two hours (the session lifetime) and are destroyed one
// interval after their last use for new tickets. RFC 9110 §7.4: a request
// whose target is an "https" resource is answered 421 (Misdirected Request)
// unless the certificate this connection presented names its host in a
// subjectAltName DNS or IP entry (whole-label wildcards only; the subject CN
// is ignored); on HTTP/2 only that stream is refused. Cleartext listeners
// answer 421 to "https" targets. Peers in trusted_proxy_config are exempt
// from both checks.
struct server_tls_config final {
    // Exactly one identity source: identities fixed in configuration, one ID
    // of a live library, or a per-handshake selector over a live library.
    std::variant<tls_fixed_identities, tls_stored_identity, tls_selected_identities> identities_{};
    tls_client_certificate_config client_certificates_{};
    tls_version minimum_version_{tls_version::tls_1_2};
    // 1..max_outgoing_tls_records.
    std::uint64_t max_outgoing_records_{max_outgoing_tls_records};
    // Opportunistically offloads TCP TLS record framing and encryption to the
    // Linux kernel (kTLS) when supported by OpenSSL, the running kernel and
    // the negotiated cipher suite, enabling kernel sendfile for HTTP/1 file
    // responses; falls back to user-space OpenSSL otherwise. Ignored for QUIC
    // and on platforms without kTLS.
    bool ktls_{true};
};

}  // namespace ruvia
