#pragma once

#ifdef RUVIA_ENABLE_HTTP3

#include <cstdint>
#include <memory>
#include <string_view>

#include "ruvia/http3_connection.h"
#include "ruvia/http3_quic_connection.h"
#include "ruvia/lifetimebound.h"

extern "C" {
struct ssl_st;
struct ssl_ctx_st;
struct ngtcp2_callbacks;
}

// The QUIC-TLS adapter (RFC 9001) between OpenSSL and http3_quic_connection,
// backed by ngtcp2_crypto_ossl. A driver configures one SSL_CTX per role at
// startup, creates one http3_quic_tls_session per connection from it, passes
// the role's install_http3_quic_*_crypto_callbacks as
// configure_crypto_callbacks_, and binds the
// session to the connection before the connection handles its first datagram.
namespace ruvia {

enum class http3_quic_early_data : std::uint8_t {
    disabled,
    enabled,
};

struct client_tls_config_storage;

// The QUIC-TLS crypto callbacks of a client or server connection, in the
// shape of http3_quic_configure_crypto_callbacks. Packet protection,
// key updates, Retry integrity and CSPRNG output come from the adapter.
void install_http3_quic_client_crypto_callbacks(ngtcp2_callbacks& callbacks) noexcept;
void install_http3_quic_server_crypto_callbacks(ngtcp2_callbacks& callbacks) noexcept;

// Startup only, before `context` creates a session. Applies
// configure_client_tls_context() and restricts the context to TLS 1.3
// (RFC 9001 §4.2). Session caching and ticket storage stay the caller's.
// Throws std::runtime_error when the QUIC TLS backend cannot initialize or
// OpenSSL rejects the version range.
void configure_http3_client_tls_context(ssl_ctx_st& context, const client_tls_config_storage& config);

// Startup only, before `context` creates a session. Restricts the context to
// TLS 1.3 (RFC 9001 §4.2) and ALPN "h3" (RFC 9114 §3.1; an offer without it
// fails the handshake, RFC 9001 §8.1), and binds every session ticket to the
// resumption context of the session that issued it, so every session created
// from `context` calls http3_quic_tls_session::bind_server_resumption().
// `early_data` admits 0-RTT and turns off OpenSSL's single-process
// anti-replay cache: the caller bounds replay itself (for example RFC 8470
// admission). Certificates, client verification, server-name handling and
// ticket keys stay the caller's. Throws std::runtime_error when the QUIC TLS
// backend cannot initialize or OpenSSL rejects a setting.
void configure_http3_server_tls_context(ssl_ctx_st& context, http3_quic_early_data early_data = http3_quic_early_data::disabled);

// The TLS side of one QUIC connection: its SSL, the ngtcp2_crypto_ossl
// context and the connection reference the adapter resolves from the SSL.
// Movable; the state the SSL refers to has a stable address. The bound
// connection is destroyed before this session, or never used again.
class http3_quic_tls_session final {
public:
    // A client session for `server_name` from a context configured by
    // configure_http3_client_tls_context(): prepare_client_tls_stream() with
    // ALPN "h3" (SNI unless an IP literal, and SAN host or IP verification).
    // Throws std::system_error with a client_tls_setup_error code when that
    // preparation fails, and std::runtime_error when OpenSSL or the adapter
    // cannot create the session.
    [[nodiscard]] static http3_quic_tls_session client(ssl_ctx_st& context, std::string_view server_name);
    // A server session from a context configured by
    // configure_http3_server_tls_context(). Throws std::runtime_error when
    // OpenSSL or the adapter cannot create the session.
    [[nodiscard]] static http3_quic_tls_session server(ssl_ctx_st& context);

    ~http3_quic_tls_session();
    http3_quic_tls_session(const http3_quic_tls_session&) = delete;
    http3_quic_tls_session& operator=(const http3_quic_tls_session&) = delete;
    http3_quic_tls_session(http3_quic_tls_session&&) noexcept;
    http3_quic_tls_session& operator=(http3_quic_tls_session&&) noexcept;

    // The SSL, for owner settings such as ex_data, resumed sessions, early
    // data and handshake results. Valid until this session is destroyed or
    // moved from.
    [[nodiscard]] ssl_st& native() & noexcept RUVIA_LIFETIMEBOUND;
    ssl_st& native() && = delete;
    [[nodiscard]] const ssl_st& native() const& noexcept RUVIA_LIFETIMEBOUND;
    const ssl_st& native() const&& = delete;

    // Makes `connection` the connection this session protects
    // (http3_quic_connection::set_tls_session plus the adapter's connection
    // reference). `connection` keeps its address while bound; binding again
    // replaces it.
    void bind(http3_quic_connection& connection) noexcept;

    // Server only, after bind() and before the first datagram. Binds tickets
    // this session issues and accepts to `version`, `options`' SETTINGS, the
    // bound connection's remembered transport parameters and `early_data`,
    // so a ticket issued under other limits never resumes 0-RTT
    // (RFC 9001 §4.6.1, RFC 9114 §7.2.8), and enables or disables 0-RTT on
    // this session. Throws std::logic_error on a client or unbound session
    // and std::runtime_error when encoding or OpenSSL fails.
    void bind_server_resumption(std::uint32_t version, const http3_server_options& options, http3_quic_early_data early_data = http3_quic_early_data::disabled);
    void bind_server_resumption(std::uint32_t version, const http3_quic_server_http_options& options, http3_quic_early_data early_data = http3_quic_early_data::disabled);

    // The connection bound to the session owning `tls`, or null while none
    // is bound; for OpenSSL callbacks (such as a new-session callback) that
    // receive only the SSL. `tls` must belong to an http3_quic_tls_session.
    [[nodiscard]] static http3_quic_connection* bound_connection(const ssl_st& tls) noexcept;

private:
    struct state;
    explicit http3_quic_tls_session(std::unique_ptr<state> value) noexcept;
    std::unique_ptr<state> state_;
};

}  // namespace ruvia

#endif  // RUVIA_ENABLE_HTTP3
