#include "transport/quic/http3_quic_tls.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <memory>
#include <span>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>

#include <ngtcp2/ngtcp2.h>
#include <ngtcp2/ngtcp2_crypto.h>
#include <ngtcp2/ngtcp2_crypto_ossl.h>
#include <openssl/err.h>
#include <openssl/ssl.h>

#include "ruvia/crypto.h"
#include "transport/tls/client_tls.h"
#include "transport/tls/tls.h"

namespace ruvia {
namespace {

void initialize_quic_tls_backend() {
    static const bool initialized = [] {
        const bool loaded = ngtcp2_crypto_ossl_init() == 0;
        // Optional algorithm prefetches can fail even when initialization succeeds.
        ERR_clear_error();
        return loaded;
    }();
    if (!initialized) {
        throw std::runtime_error("failed to initialize the QUIC TLS backend");
    }
}

void fill_random(std::uint8_t* destination, std::size_t size, const ngtcp2_rand_ctx*) noexcept {
    if (!fill_random_bytes(std::as_writable_bytes(std::span<std::uint8_t>(destination, size)))) {
        std::terminate();
    }
}

// ngtcp2 consumes the TLS result, including SSL_get_error() where applicable,
// before returning a QUIC status. The native error frames belong to that call.
template <auto callback, typename... argument_type>
int call_quic_crypto(argument_type... arguments) noexcept {
    const int status = callback(arguments...);
    if (status != 0) {
        ERR_clear_error();
    }
    return status;
}

template <auto callback, typename... argument_type>
int call_quic_handshake(argument_type... arguments) noexcept {
    // SSL_get_error() inside ngtcp2 requires a clean queue at entry.
    ERR_clear_error();
    return call_quic_crypto<callback>(arguments...);
}

int receive_crypto_data(ngtcp2_conn* connection, ngtcp2_encryption_level level, std::uint64_t offset, const std::uint8_t* data, std::size_t size, void* user_data) noexcept {
    const int status = call_quic_handshake<ngtcp2_crypto_recv_crypto_data_cb>(connection, level, offset, data, size, user_data);
    if (status != 0 || level != NGTCP2_ENCRYPTION_LEVEL_HANDSHAKE) {
        return status;
    }
    // The external TLS adapter, unlike OpenSSL's own QUIC stack, can finish
    // TLS without ALPN. Fail before ngtcp2 publishes handshake completion:
    // a handshake_completed callback failure would send INTERNAL_ERROR.
    auto* crypto = static_cast<ngtcp2_crypto_ossl_ctx*>(ngtcp2_conn_get_tls_native_handle2(connection));
    auto* ssl = ngtcp2_crypto_ossl_ctx_get_ssl(crypto);
    if (SSL_is_init_finished(ssl) && detail::tls_selected_alpn(*ssl) != "h3") {
        ngtcp2_conn_set_tls_alert(connection, SSL_AD_NO_APPLICATION_PROTOCOL);
        return NGTCP2_ERR_CRYPTO;
    }
    return 0;
}

void install_common_crypto_callbacks(ngtcp2_callbacks& callbacks) noexcept {
    callbacks.recv_crypto_data = receive_crypto_data;
    callbacks.encrypt = call_quic_crypto<ngtcp2_crypto_encrypt_cb>;
    callbacks.decrypt = call_quic_crypto<ngtcp2_crypto_decrypt_cb>;
    callbacks.hp_mask = call_quic_crypto<ngtcp2_crypto_hp_mask_cb>;
    callbacks.update_key = call_quic_crypto<ngtcp2_crypto_update_key_cb>;
    callbacks.delete_crypto_aead_ctx = ngtcp2_crypto_delete_crypto_aead_ctx_cb;
    callbacks.delete_crypto_cipher_ctx = ngtcp2_crypto_delete_crypto_cipher_ctx_cb;
    callbacks.get_path_challenge_data2 = call_quic_crypto<ngtcp2_crypto_get_path_challenge_data2_cb>;
    callbacks.version_negotiation = call_quic_crypto<ngtcp2_crypto_version_negotiation_cb>;
    callbacks.rand = fill_random;
}

// RFC 9001 §4.2: QUIC requires TLS 1.3.
void restrict_to_tls_1_3(SSL_CTX& context) {
    if (SSL_CTX_set_min_proto_version(&context, TLS1_3_VERSION) != 1 || SSL_CTX_set_max_proto_version(&context, TLS1_3_VERSION) != 1) {
        ERR_clear_error();
        throw std::runtime_error("failed to restrict the QUIC TLS context to TLS 1.3");
    }
}

constexpr std::array<unsigned char, 3> h3_alpn{2, 'h', '3'};

// RFC 9114 §3.2: an HTTP/3 connection negotiates "h3", and RFC 9001 §8.1
// requires the handshake to fail when ALPN agrees on nothing.
int select_h3(SSL*, const unsigned char** out, unsigned char* out_length, const unsigned char* in, unsigned int in_length, void*) noexcept {
    return detail::select_server_alpn(h3_alpn, out, out_length, in, in_length);
}

int resumption_context_index() noexcept {
    static const int index = SSL_get_ex_new_index(0, nullptr, nullptr, nullptr, nullptr);
    return index;
}

int generate_ticket(SSL* ssl, void*) noexcept {
    const auto* context = static_cast<const sha256_digest*>(SSL_get_ex_data(ssl, resumption_context_index()));
    return context != nullptr && SSL_SESSION_set1_ticket_appdata(SSL_get0_session(ssl), context->data(), context->size()) == 1;
}

SSL_TICKET_RETURN decrypt_ticket(SSL* ssl, SSL_SESSION* ticket, const unsigned char*, std::size_t, SSL_TICKET_STATUS status, void*) noexcept {
    if (status != SSL_TICKET_SUCCESS && status != SSL_TICKET_SUCCESS_RENEW) {
        return SSL_TICKET_RETURN_IGNORE_RENEW;
    }
    const auto* context = static_cast<const sha256_digest*>(SSL_get_ex_data(ssl, resumption_context_index()));
    void* remembered = nullptr;
    std::size_t remembered_size = 0;
    // RFC 9001 §4.6.1 and RFC 9114 §7.2.8: changed transport limits or
    // SETTINGS require a fresh handshake, not acceptance of stale 0-RTT.
    if (context == nullptr || SSL_SESSION_get0_ticket_appdata(ticket, &remembered, &remembered_size) != 1 || !constant_time_bytes_equal(byte_view(static_cast<const std::byte*>(remembered), remembered_size), *context)) {
        return SSL_TICKET_RETURN_IGNORE_RENEW;
    }
    return status == SSL_TICKET_SUCCESS ? SSL_TICKET_RETURN_USE : SSL_TICKET_RETURN_USE_RENEW;
}

struct free_tls final {
    void operator()(SSL* tls) const noexcept {
        SSL_free(tls);
    }
};

struct free_crypto final {
    void operator()(ngtcp2_crypto_ossl_ctx* crypto) const noexcept {
        ngtcp2_crypto_ossl_ctx_del(crypto);
    }
};

}  // namespace

void install_http3_quic_client_crypto_callbacks(ngtcp2_callbacks& callbacks) noexcept {
    install_common_crypto_callbacks(callbacks);
    callbacks.client_initial = call_quic_handshake<ngtcp2_crypto_client_initial_cb>;
    callbacks.recv_retry = call_quic_crypto<ngtcp2_crypto_recv_retry_cb>;
}

void install_http3_quic_server_crypto_callbacks(ngtcp2_callbacks& callbacks) noexcept {
    install_common_crypto_callbacks(callbacks);
    callbacks.recv_client_initial = call_quic_crypto<ngtcp2_crypto_recv_client_initial_cb>;
}

void configure_http3_client_tls_context(ssl_ctx_st& context, const client_tls_config_storage& config) {
    initialize_quic_tls_backend();
    configure_client_tls_context(context, config);
    restrict_to_tls_1_3(context);
}

void configure_http3_server_tls_context(ssl_ctx_st& context, http3_quic_early_data early_data) {
    initialize_quic_tls_backend();
    restrict_to_tls_1_3(context);
    SSL_CTX_set_alpn_select_cb(&context, select_h3, nullptr);
    const bool allow_early_data = early_data == http3_quic_early_data::enabled;
    if (SSL_CTX_set_max_early_data(&context, allow_early_data ? UINT32_MAX : 0) != 1 || SSL_CTX_set_session_ticket_cb(&context, generate_ticket, decrypt_ticket, nullptr) != 1) {
        ERR_clear_error();
        throw std::runtime_error("failed to configure QUIC session tickets");
    }
    if (allow_early_data) {
        SSL_CTX_set_options(&context, SSL_OP_NO_ANTI_REPLAY);
    }
}

// The adapter resolves the connection through the SSL's app data, which
// points at reference_; the SSL's resumption ex_data points at resumption_.
// Both stay put while the owning handle moves.
struct http3_quic_tls_session::state final {
    explicit state(bool server) noexcept :
        server_(server) {
        reference_.get_conn = connection_of;
        reference_.user_data = this;
    }
    state(const state&) = delete;
    state& operator=(const state&) = delete;
    ~state() {
        if (tls_ && SSL_get_app_data(tls_.get()) != nullptr) {
            SSL_set_app_data(tls_.get(), nullptr);
        }
    }

    static ngtcp2_conn* connection_of(ngtcp2_crypto_conn_ref* reference) noexcept {
        auto* connection = static_cast<state*>(reference->user_data)->connection_;
        return connection != nullptr ? connection->native() : nullptr;
    }

    // Completes a session whose SSL its role already configured.
    void attach_adapter() {
        if (SSL_set_app_data(tls_.get(), &reference_) != 1) {
            ERR_clear_error();
            throw std::runtime_error("failed to create the QUIC crypto context");
        }
        ngtcp2_crypto_ossl_ctx* crypto = nullptr;
        if (ngtcp2_crypto_ossl_ctx_new(&crypto, tls_.get()) != 0) {
            throw std::runtime_error("failed to create the QUIC crypto context");
        }
        crypto_.reset(crypto);
    }

    void prepare_server_resumption(const http3_quic_connection& connection);

    ngtcp2_crypto_conn_ref reference_{};
    std::unique_ptr<SSL, free_tls> tls_;
    // Destroyed before tls_, which it wraps.
    std::unique_ptr<ngtcp2_crypto_ossl_ctx, free_crypto> crypto_;
    http3_quic_connection* connection_{nullptr};
    sha256_digest resumption_{};
    bool server_;
};

http3_quic_tls_session http3_quic_tls_session::client(ssl_ctx_st& context, std::string_view server_name) {
    initialize_quic_tls_backend();
    auto value = std::make_unique<state>(false);
    value->tls_.reset(SSL_new(&context));
    if (!value->tls_) {
        ERR_clear_error();
        throw std::runtime_error("failed to create the QUIC TLS session");
    }
    if (const auto error = prepare_client_tls_stream(*value->tls_, server_name, h3_alpn); error != client_tls_setup_error::none) {
        throw std::system_error(make_client_tls_setup_error_code(error), "failed to prepare the QUIC client TLS session");
    }
    if (ngtcp2_crypto_ossl_configure_client_session(value->tls_.get()) != 0) {
        ERR_clear_error();
        throw std::runtime_error("failed to create the QUIC TLS session");
    }
    SSL_set_connect_state(value->tls_.get());
    value->attach_adapter();
    return http3_quic_tls_session(std::move(value));
}

http3_quic_tls_session http3_quic_tls_session::server(ssl_ctx_st& context) {
    initialize_quic_tls_backend();
    auto value = std::make_unique<state>(true);
    value->tls_.reset(SSL_new(&context));
    if (!value->tls_ || ngtcp2_crypto_ossl_configure_server_session(value->tls_.get()) != 0) {
        ERR_clear_error();
        throw std::runtime_error("failed to create the QUIC TLS session");
    }
    SSL_set_accept_state(value->tls_.get());
    value->attach_adapter();
    return http3_quic_tls_session(std::move(value));
}

http3_quic_tls_session::http3_quic_tls_session(std::unique_ptr<state> value) noexcept :
    state_(std::move(value)) {}

http3_quic_tls_session::~http3_quic_tls_session() = default;
http3_quic_tls_session::http3_quic_tls_session(http3_quic_tls_session&&) noexcept = default;
http3_quic_tls_session& http3_quic_tls_session::operator=(http3_quic_tls_session&&) noexcept = default;

ssl_st& http3_quic_tls_session::native() & noexcept {
    return *state_->tls_;
}

const ssl_st& http3_quic_tls_session::native() const& noexcept {
    return *state_->tls_;
}

void http3_quic_tls_session::bind(http3_quic_connection& connection) {
    if (state_->server_ != (connection.role() == http_connection_role::server)) {
        throw std::logic_error("QUIC and TLS roles must match");
    }
    if (state_->connection_ != nullptr || ngtcp2_conn_get_tls_native_handle2(connection.native()) != nullptr) {
        throw std::logic_error("QUIC TLS binding is single-use");
    }
    if (state_->server_) {
        state_->prepare_server_resumption(connection);
    }
    state_->connection_ = &connection;
    connection.set_tls_session(state_->crypto_.get());
}

void http3_quic_tls_session::state::prepare_server_resumption(const http3_quic_connection& connection) {
    const auto version = ngtcp2_conn_get_client_chosen_version2(connection.native());
    const auto options = connection.http3().local_settings();
    const bool allow_early_data = SSL_get_max_early_data(tls_.get()) != 0;
    // Only remembered limits (RFC 9000 §7.4.1): connection IDs and reset
    // tokens change for each connection and must not prevent legitimate
    // ticket resumption.
    std::array<std::byte, 256> parameters{};
    const auto parameter_bytes = connection.encode_early_transport_parameters(parameters);
    if (!parameter_bytes.has_value()) {
        throw std::runtime_error("failed to encode QUIC early transport parameters");
    }
    const std::array<std::uint64_t, 7> values{version, options.max_field_section_size_, options.qpack_max_dtable_capacity_, options.qpack_blocked_streams_, static_cast<std::uint64_t>(options.enable_connect_protocol_), static_cast<std::uint64_t>(options.h3_datagram_), static_cast<std::uint64_t>(allow_early_data)};
    std::array<std::byte, values.size() * sizeof(std::uint64_t) + parameters.size()> encoded{};
    for (std::size_t i = 0; i < values.size(); ++i) {
        for (std::size_t byte = 0; byte < sizeof(std::uint64_t); ++byte) {
            encoded[i * sizeof(std::uint64_t) + byte] = static_cast<std::byte>(values[i] >> (8 * (sizeof(std::uint64_t) - byte - 1)));
        }
    }
    const auto encoded_size = values.size() * sizeof(std::uint64_t) + *parameter_bytes;
    std::memcpy(encoded.data() + values.size() * sizeof(std::uint64_t), parameters.data(), *parameter_bytes);
    const auto index = resumption_context_index();
    if (index < 0 || !compute_sha256(byte_view(encoded.data(), encoded_size), resumption_) || SSL_set_quic_tls_early_data_enabled(tls_.get(), allow_early_data ? 1 : 0) != 1 || SSL_set_ex_data(tls_.get(), index, &resumption_) != 1) {
        ERR_clear_error();
        throw std::runtime_error("failed to bind QUIC TLS resumption settings");
    }
}

http3_quic_connection* http3_quic_tls_session::bound_connection(const ssl_st& tls) noexcept {
    const auto* reference = static_cast<const ngtcp2_crypto_conn_ref*>(SSL_get_app_data(&tls));
    return reference != nullptr ? static_cast<const state*>(reference->user_data)->connection_ : nullptr;
}

}  // namespace ruvia
