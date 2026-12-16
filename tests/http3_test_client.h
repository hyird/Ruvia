#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <initializer_list>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <asio/io_context.hpp>
#include <asio/ip/address.hpp>
#include <asio/ip/udp.hpp>
#include <asio/socket_base.hpp>
#include <asio/steady_timer.hpp>
#include <nghttp3/nghttp3.h>
#include <ngtcp2/ngtcp2_crypto.h>
#include <ngtcp2/ngtcp2_crypto_ossl.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509_vfy.h>
#include <openssl/x509v3.h>

#include "ruvia/asio_ip_endpoint.h"
#include "ruvia/http3_quic_connection.h"

namespace ruvia::test {

using http3_test_fields = std::vector<std::pair<std::string, std::string>>;

struct http3_test_resumption final {
    std::shared_ptr<SSL_SESSION> session_;
    std::vector<std::byte> transport_parameters_{};
    http3_peer_settings settings_;

    [[nodiscard]] bool permits_early_data() const noexcept {
        return session_ && SSL_SESSION_get_max_early_data(session_.get()) != 0;
    }
};
struct http3_test_response final {
    // The final status; zero until the final response head arrives.
    int status_{0};
    // Regular fields of the final head, as received (lowercase names).
    http3_test_fields headers_{};
    std::string body_{};
    http3_test_fields trailers_{};
    std::vector<int> interim_statuses_{};
    // A non-H3_NO_ERROR failure reported when the stream closes, including a
    // local protocol failure. Transport actions alone do not close a response.
    std::optional<http3_error_code> reset_error_;
    // STOP_SENDING stops the request writer, not the response reader.
    std::optional<http3_error_code> stop_sending_error_;
    // The server did not process the request (RFC 9114 §4.1.1, §5.2): it was
    // at or above a GOAWAY identifier or rejected before its final head, and
    // may be retried on another connection.
    bool unprocessed_{false};

    // The first field named `name`, compared ASCII case-insensitively.
    [[nodiscard]] std::optional<std::string> header(std::string_view name) const {
        for (const auto& [field_name, value] : headers_) {
            if (std::equal(field_name.begin(), field_name.end(), name.begin(), name.end(), [](char left, char right) {
                return ascii_lower(left) == ascii_lower(right);
            })) {
                return std::string(value);
            }
        }
        return std::nullopt;
    }

private:
    [[nodiscard]] static char ascii_lower(char value) noexcept {
        return value >= 'A' && value <= 'Z' ? static_cast<char>(value - 'A' + 'a') : value;
    }
};

inline void http3_test_fill_random(std::uint8_t* destination, std::size_t size, const ngtcp2_rand_ctx*) {
    if (RAND_bytes(destination, static_cast<int>(size)) != 1) {
        std::terminate();
    }
}

inline int http3_test_raw_new_connection_id(ngtcp2_conn*, ngtcp2_cid* cid, ngtcp2_stateless_reset_token* token, std::size_t size, void*) noexcept {
    if (RAND_bytes(cid->data, static_cast<int>(size)) != 1 || RAND_bytes(token->data, NGTCP2_STATELESS_RESET_TOKENLEN) != 1) {
        return NGTCP2_ERR_CALLBACK_FAILURE;
    }
    cid->datalen = size;
    return 0;
}

inline bool http3_test_new_connection_id(quic_cid& cid, http3_quic_stateless_reset_token& token, std::size_t size, void*) noexcept {
    std::array<std::byte, quic_max_cid_bytes> raw{};
    if (size > raw.size() || RAND_bytes(reinterpret_cast<std::uint8_t*>(raw.data()), static_cast<int>(size)) != 1 || RAND_bytes(reinterpret_cast<std::uint8_t*>(token.data()), static_cast<int>(token.size())) != 1) {
        return false;
    }
    cid = quic_cid(byte_view(raw.data(), size));
    return true;
}

[[nodiscard]] inline ngtcp2_cid http3_test_raw_random_connection_id(std::size_t size) {
    ngtcp2_cid cid{};
    if (size > NGTCP2_MAX_CIDLEN || RAND_bytes(cid.data, static_cast<int>(size)) != 1) {
        throw std::runtime_error("cannot generate a QUIC connection ID");
    }
    cid.datalen = size;
    return cid;
}

[[nodiscard]] inline quic_cid http3_test_random_connection_id(std::size_t size) {
    std::array<std::byte, quic_max_cid_bytes> raw{};
    if (size > raw.size() || RAND_bytes(reinterpret_cast<std::uint8_t*>(raw.data()), static_cast<int>(size)) != 1) {
        throw std::runtime_error("cannot generate a QUIC connection ID");
    }
    return quic_cid(byte_view(raw.data(), size));
}

inline void http3_test_configure_client_crypto_callbacks(ngtcp2_callbacks& callbacks) noexcept {
    callbacks.client_initial = ngtcp2_crypto_client_initial_cb;
    callbacks.recv_crypto_data = ngtcp2_crypto_recv_crypto_data_cb;
    callbacks.encrypt = ngtcp2_crypto_encrypt_cb;
    callbacks.decrypt = ngtcp2_crypto_decrypt_cb;
    callbacks.hp_mask = ngtcp2_crypto_hp_mask_cb;
    callbacks.recv_retry = ngtcp2_crypto_recv_retry_cb;
    callbacks.update_key = ngtcp2_crypto_update_key_cb;
    callbacks.delete_crypto_aead_ctx = ngtcp2_crypto_delete_crypto_aead_ctx_cb;
    callbacks.delete_crypto_cipher_ctx = ngtcp2_crypto_delete_crypto_cipher_ctx_cb;
    callbacks.get_path_challenge_data2 = ngtcp2_crypto_get_path_challenge_data2_cb;
    callbacks.version_negotiation = ngtcp2_crypto_version_negotiation_cb;
    callbacks.rand = http3_test_fill_random;
}

inline void http3_test_configure_server_crypto_callbacks(ngtcp2_callbacks& callbacks) noexcept {
    callbacks.recv_client_initial = ngtcp2_crypto_recv_client_initial_cb;
    callbacks.recv_crypto_data = ngtcp2_crypto_recv_crypto_data_cb;
    callbacks.encrypt = ngtcp2_crypto_encrypt_cb;
    callbacks.decrypt = ngtcp2_crypto_decrypt_cb;
    callbacks.hp_mask = ngtcp2_crypto_hp_mask_cb;
    callbacks.update_key = ngtcp2_crypto_update_key_cb;
    callbacks.delete_crypto_aead_ctx = ngtcp2_crypto_delete_crypto_aead_ctx_cb;
    callbacks.delete_crypto_cipher_ctx = ngtcp2_crypto_delete_crypto_cipher_ctx_cb;
    callbacks.get_path_challenge_data2 = ngtcp2_crypto_get_path_challenge_data2_cb;
    callbacks.version_negotiation = ngtcp2_crypto_version_negotiation_cb;
    callbacks.rand = http3_test_fill_random;
}

// The ngtcp2_crypto_ossl QUIC-TLS adapter callbacks for `role`.
[[nodiscard]] inline http3_quic_configure_crypto_callbacks http3_test_configure_crypto_callbacks(http_connection_role role) noexcept {
    return role == http_connection_role::client ? http3_test_configure_client_crypto_callbacks : http3_test_configure_server_crypto_callbacks;
}

// The client TLS side of one QUIC connection: TLS 1.3 only, ALPN "h3" only,
// and the server certificate verified against `ca_file` for `server_name`,
// which is also sent as SNI unless it is an IP literal (RFC 6066 §3 allows
// host names only; a literal is matched against an IP subjectAltName).
class http3_test_client_tls final {
public:
    http3_test_client_tls(const std::filesystem::path& ca_file, std::string_view server_name, const http3_test_resumption* resumption = nullptr, bool early_data = false) {
        const std::string server_name_text(server_name);
        context_.reset(SSL_CTX_new(TLS_client_method()));
        if (!context_ || SSL_CTX_set_min_proto_version(context_.get(), TLS1_3_VERSION) != 1 || SSL_CTX_load_verify_locations(context_.get(), ca_file.string().c_str(), nullptr) != 1) {
            throw std::runtime_error("HTTP/3 test client cannot load its trust anchor");
        }
        SSL_CTX_set_verify(context_.get(), SSL_VERIFY_PEER, nullptr);
        SSL_CTX_set_session_cache_mode(context_.get(), SSL_SESS_CACHE_CLIENT | SSL_SESS_CACHE_NO_INTERNAL_STORE);
        SSL_CTX_set_app_data(context_.get(), this);
        SSL_CTX_sess_set_new_cb(context_.get(), capture_ticket);
        tls_.reset(SSL_new(context_.get()));
        if (!tls_ || ngtcp2_crypto_ossl_configure_client_session(tls_.get()) != 0) {
            throw std::runtime_error("HTTP/3 test client cannot create its TLS session");
        }
        SSL_set_app_data(tls_.get(), &reference_);
        SSL_set_connect_state(tls_.get());
        static constexpr std::array<unsigned char, 3> h3_alpn{2, 'h', '3'};
        std::error_code literal_error;
        static_cast<void>(asio::ip::make_address(server_name_text.c_str(), literal_error));
        SSL_set_hostflags(tls_.get(), X509_CHECK_FLAG_NEVER_CHECK_SUBJECT | X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
        const bool configured = SSL_set_alpn_protos(tls_.get(), h3_alpn.data(), static_cast<unsigned int>(h3_alpn.size())) == 0 && (literal_error ? SSL_set_tlsext_host_name(tls_.get(), server_name_text.c_str()) == 1 && SSL_set1_host(tls_.get(), server_name_text.c_str()) == 1 : X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(tls_.get()), server_name_text.c_str()) == 1);
        ngtcp2_crypto_ossl_ctx* crypto = nullptr;
        if (!configured || ngtcp2_crypto_ossl_ctx_new(&crypto, tls_.get()) != 0) {
            throw std::runtime_error("HTTP/3 test client cannot configure TLS");
        }
        crypto_.reset(crypto);
        if (resumption != nullptr && resumption->session_) {
            std::unique_ptr<SSL_SESSION, free_session> restored(SSL_SESSION_dup(resumption->session_.get()));
            if (!restored || SSL_set_session(tls_.get(), restored.get()) != 1 || SSL_set_quic_tls_early_data_enabled(tls_.get(), early_data && resumption->permits_early_data() ? 1 : 0) != 1) {
                throw std::runtime_error("HTTP/3 test client cannot restore its TLS ticket");
            }
        }
    }

    ~http3_test_client_tls() {
        SSL_set_app_data(tls_.get(), nullptr);
    }

    http3_test_client_tls(const http3_test_client_tls&) = delete;
    http3_test_client_tls& operator=(const http3_test_client_tls&) = delete;
    http3_test_client_tls(http3_test_client_tls&&) = delete;
    http3_test_client_tls& operator=(http3_test_client_tls&&) = delete;

    // Attaches this session to `connection`, whose address must stay stable
    // and which must be destroyed before this session.
    void bind(http3_quic_connection& connection) noexcept {
        reference_.get_conn = get_connection;
        reference_.user_data = &connection;
        connection.set_tls_session(crypto_.get());
    }

    // Attaches this session to a native connection owned by `owner`, which
    // `get_connection` resolves; for clients that drive ngtcp2 themselves.
    void bind(ngtcp2_crypto_get_conn get_connection_of, void* owner, ngtcp2_conn* connection) noexcept {
        reference_.get_conn = get_connection_of;
        reference_.user_data = owner;
        ngtcp2_conn_set_tls_native_handle(connection, crypto_.get());
    }

    [[nodiscard]] bool h3_selected() const noexcept {
        const unsigned char* protocol = nullptr;
        unsigned int protocol_size = 0;
        SSL_get0_alpn_selected(tls_.get(), &protocol, &protocol_size);
        return std::string_view(reinterpret_cast<const char*>(protocol), protocol_size) == "h3";
    }

    // X509_V_OK unless certificate verification failed.
    [[nodiscard]] long verify_result() const noexcept {
        return SSL_get_verify_result(tls_.get());
    }

    [[nodiscard]] bool has_ticket() const noexcept {
        return ticket_ != nullptr;
    }

    [[nodiscard]] std::shared_ptr<SSL_SESSION> ticket() const {
        auto* copy = ticket_ ? SSL_SESSION_dup(ticket_.get()) : nullptr;
        if (copy == nullptr) {
            throw std::runtime_error("HTTP/3 test client cannot retain its resumption ticket");
        }
        return std::shared_ptr<SSL_SESSION>(copy, SSL_SESSION_free);
    }

    [[nodiscard]] bool resumed() const noexcept {
        return SSL_session_reused(tls_.get()) == 1;
    }

    [[nodiscard]] int early_data_status() const noexcept {
        return SSL_get_early_data_status(tls_.get());
    }

private:
    struct free_context final {
        void operator()(SSL_CTX* context) const noexcept {
            SSL_CTX_free(context);
        }
    };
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
    struct free_session final {
        void operator()(SSL_SESSION* session) const noexcept {
            SSL_SESSION_free(session);
        }
    };

    static int capture_ticket(SSL* ssl, SSL_SESSION* session) noexcept {
        auto* self = static_cast<http3_test_client_tls*>(SSL_CTX_get_app_data(SSL_get_SSL_CTX(ssl)));
        if (SSL_SESSION_up_ref(session) != 1) {
            return 0;
        }
        self->ticket_.reset(session);
        return 0;
    }

    static ngtcp2_conn* get_connection(ngtcp2_crypto_conn_ref* reference) {
        return static_cast<http3_quic_connection*>(reference->user_data)->native();
    }

    std::unique_ptr<SSL_CTX, free_context> context_;
    std::unique_ptr<SSL, free_tls> tls_;
    std::unique_ptr<ngtcp2_crypto_ossl_ctx, free_crypto> crypto_;
    ngtcp2_crypto_conn_ref reference_{};
    std::unique_ptr<SSL_SESSION, free_session> ticket_;
};

// Blocking HTTP/3 client for loopback tests against any compliant server.
// Construction normally completes the QUIC handshake (TLS 1.3, ALPN "h3",
// verified certificate). With a resumable early-data ticket it returns before
// receiving any packet so start_request() really sends 0-RTT. Every wait is
// bounded by timeout, and QUIC timers run from expiry() while waiting.
// Received DATA returns credit only when taken, providing real backpressure.
class http3_test_client final {
public:
    http3_test_client(asio::ip::udp::endpoint server, const std::filesystem::path& ca_file, std::string_view server_name, std::chrono::milliseconds timeout, const http3_test_resumption* resumption = nullptr, bool early_data = false, bool datagrams = true) :
        timeout_(timeout),
        server_name_(server_name),
        server_(server),
        socket_(io_),
        tls_(ca_file, server_name_, resumption, early_data),
        input_(64 * 1024) {
        // A connected socket receives only the server's datagrams and reports
        // ICMP port-unreachable, so a missing server fails fast.
        socket_.open(server_.protocol());
        socket_.connect(server_);
        socket_.non_blocking(true);
        local_ = socket_.local_endpoint();
        quic_local_ = local_;
        connection_.emplace(http3_quic_connection::client({
            .configure_crypto_callbacks_ = http3_test_configure_crypto_callbacks(http_connection_role::client),
            .owner_callbacks_ = {.get_new_connection_id_ = http3_test_new_connection_id, .handshake_completed_ = handshake_complete, .handshake_confirmed_ = handshake_confirmed},
            .source_connection_id_ = http3_test_random_connection_id(16),
            // RFC 9000 §7.2: at least 8 unpredictable bytes.
            .destination_connection_id_ = http3_test_random_connection_id(18),
            .initial_path_ = path(),
            .initial_timestamp_ = timestamp(),
            .callback_context_ = this,
            .http3_ = {.max_stream_output_bytes_ = max_stream_output_bytes, .enable_h3_datagram_ = datagrams},
        }));
        tls_.bind(*connection_);

        early_attempted_ = early_data && resumption != nullptr && resumption->permits_early_data();
        if (early_attempted_) {
            if (connection_->start_early_http3(resumption->transport_parameters_, resumption->settings_) != http3_quic_status::accepted) {
                throw std::runtime_error("HTTP/3 test client cannot restore early transport settings");
            }
        } else {
            complete_handshake();
        }
    }

    void complete_handshake() {
        if (!wait_until([this] {
            return connection_->handshake_completed() && connection_->start_http3() == http3_quic_status::accepted;
        }, timeout_)) {
            const auto verify = tls_.verify_result();
            throw std::runtime_error((std::string("HTTP/3 test client handshake failed: ") + (verify != X509_V_OK ? std::string(X509_verify_cert_error_string(verify)) : describe_wait_failure())).c_str());
        }
        if (!tls_.h3_selected()) {
            throw std::runtime_error("HTTP/3 test client: server did not select ALPN h3");
        }
    }

    [[nodiscard]] http3_test_resumption capture_resumption() {
        complete_handshake();
        wait_or_throw([this] {
            return tls_.has_ticket();
        }, "HTTP/3 TLS ticket did not arrive");
        std::array<std::byte, 512> parameters{};
        const auto size = connection_->encode_early_transport_parameters(parameters);
        if (!size) {
            throw std::runtime_error("HTTP/3 test client cannot remember QUIC parameters");
        }
        const auto bytes = std::span<const std::byte>(parameters.data(), *size);
        return {tls_.ticket(), {bytes.begin(), bytes.end()}, peer_settings()};
    }

    [[nodiscard]] bool resumed() const noexcept {
        return tls_.resumed();
    }

    [[nodiscard]] bool early_data_attempted() const noexcept {
        return early_attempted_;
    }

    [[nodiscard]] bool early_data_accepted() const noexcept {
        return connection_->handshake_completed() && tls_.early_data_status() == SSL_EARLY_DATA_ACCEPTED;
    }

    [[nodiscard]] bool early_data_rejected() const noexcept {
        return early_rejected_;
    }

    ~http3_test_client() {
        if (!connection_->closed()) {
            try {
                close();
            } catch (...) {
                // The peer may already be gone; closing is best effort here.
            }
        }
    }

    http3_test_client(const http3_test_client&) = delete;
    http3_test_client& operator=(const http3_test_client&) = delete;
    http3_test_client(http3_test_client&&) = delete;
    http3_test_client& operator=(http3_test_client&&) = delete;

    // Sends a validated ordinary request with :scheme https and :authority
    // server_name:port. Nonempty content gets an exact typed Content-Length;
    // headers contain only application fields, not managed framing fields.
    [[nodiscard]] http3_test_response request(std::string_view method, std::string_view path, std::initializer_list<std::pair<std::string_view, std::string_view>> headers = {}, std::string_view body = {}) {
        return finish_response(open_request(method, path, headers, body, true));
    }

    // Sends a request like request() and returns its stream without waiting
    // for the response; read it with wait_for_response_head(),
    // read_body_chunk() and finish_response().
    [[nodiscard]] http_stream_id start_request(std::string_view method, std::string_view path, std::initializer_list<std::pair<std::string_view, std::string_view>> headers = {}, std::string_view body = {}) {
        return open_request(method, path, headers, body, false);
    }

    // Sends a request head whose content the caller streams afterwards with
    // send_stream_data(); `length` becomes its Content-Length.
    [[nodiscard]] http_stream_id start_streaming_request(std::string_view method, std::string_view path, std::optional<http_content_length> length = std::nullopt) {
        const auto stream_id = open_stream(false);
        const auto request_authority = authority();
        const http_request_head_view head{.method_ = method, .authority_ = std::optional<borrowed_text>(request_authority), .target_ = path, .content_ = http_request_content_plan::streaming(length)};
        if (connection_->http3().submit_request_head(stream_id, head) != http_submit_status::accepted) {
            throw std::runtime_error("HTTP/3 test client cannot submit the streaming request head");
        }
        flush();
        return stream_id;
    }

    // Keep the server handshake incomplete until the request flight is sent.
    // Merely enabling TLS early data does not prevent pacing from deferring
    // request HEADERS until after the normal receive pump completes the handshake.
    [[nodiscard]] http_stream_id start_early_request(std::string_view method, std::string_view path, std::initializer_list<std::pair<std::string_view, std::string_view>> headers = {}, std::string_view authority_override = {}) {
        if (!early_attempted_ || connection_->handshake_completed()) {
            throw std::logic_error("HTTP/3 early request requires an uncompleted resumed handshake");
        }
        const auto deadline = std::chrono::steady_clock::now() + timeout_;
        flush();
        // A server flight proves its Initial has established the CID mapping,
        // including the Windows acceptor-to-worker handoff. Do not consume it.
        wait_readable(deadline);
        if (socket_.available() == 0) {
            throw std::runtime_error("HTTP/3 server Initial did not arrive");
        }
        const auto stream_id = open_request(method, path, headers, {}, false, authority_override);
        asio::steady_timer pacing(io_);
        for (;;) {
            http3_stream_output pending;
            const auto result = connection_->http3().peek_output(max_udp_payload_bytes, pending);
            if (result.status_ == http3_transport_status::would_block) {
                return stream_id;
            }
            if (result.status_ != http3_transport_status::accepted || connection_->closed() || std::chrono::steady_clock::now() >= deadline) {
                throw std::runtime_error("HTTP/3 early request flight did not drain");
            }
            auto wake = deadline;
            const auto expiry = connection_->expiry();
            if (expiry < static_cast<ngtcp2_tstamp>((std::numeric_limits<std::int64_t>::max)())) {
                wake = (std::min)(wake, std::chrono::steady_clock::time_point(std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::nanoseconds(static_cast<std::int64_t>(expiry)))));
            }
            pacing.expires_at(wake);
            pacing.wait();
            if (timestamp() >= connection_->expiry()) {
                static_cast<void>(connection_->expire_timers(timestamp()));
                drain_events();
            }
            flush();
        }
    }

    [[nodiscard]] http_stream_id start_tunnel(const http_request_head_view& request) {
        if (request.kind() == http_request_head_kind::extended_connect) {
            // TLS completion does not imply arrival of the server's HTTP/3 SETTINGS.
            (void)peer_settings();
        }
        const auto stream_id = open_stream(false);
        if (connection_->http3().submit_request_head(stream_id, request) != http_submit_status::accepted) {
            throw std::runtime_error("HTTP/3 tunnel request was not accepted");
        }
        flush();
        return stream_id;
    }

    void send_stream_data(http_stream_id stream_id, std::span<const std::byte> payload, bool finish = false) {
        auto& stream = tracked_stream(stream_id);
        auto& codec = connection_->http3();
        std::string_view bytes(reinterpret_cast<const char*>(payload.data()), payload.size());
        while (!bytes.empty()) {
            const auto submitted = codec.submit_data(stream_id, bytes);
            bytes.remove_prefix(submitted.consumed_bytes_);
            if (submitted.status_ == http_data_submit_status::backpressured && submitted.consumed_bytes_ == 0) {
                wait_or_throw([&] {
                    return codec.unacknowledged_data_bytes(stream_id) < max_stream_output_bytes || response_complete(stream);
                }, "HTTP/3 tunnel write did not progress");
                if (response_complete(stream)) {
                    throw std::runtime_error("HTTP/3 tunnel closed during write");
                }
            } else if (submitted.status_ != http_data_submit_status::complete && submitted.status_ != http_data_submit_status::backpressured) {
                throw std::runtime_error("HTTP/3 tunnel DATA was not accepted");
            }
        }
        if (finish && codec.finish_stream(stream_id) != http_finish_status::accepted) {
            throw std::runtime_error("HTTP/3 tunnel FIN was not accepted");
        }
        flush();
    }

    void send_datagram(http_stream_id stream_id, std::span<const std::byte> payload) {
        wait_or_throw([&] {
            const auto result = connection_->submit_datagram(stream_id, payload);
            if (result == http3_quic_status::would_block) {
                return false;
            }
            if (result != http3_quic_status::accepted) {
                throw std::runtime_error("HTTP/3 DATAGRAM was not accepted");
            }
            return true;
        }, "HTTP/3 DATAGRAM output did not progress");
        flush();
    }

    [[nodiscard]] std::string receive_datagram(http_stream_id stream_id) {
        auto& stream = tracked_stream(stream_id);
        wait_or_throw([&] {
            return !stream.datagrams_.empty() || response_complete(stream);
        }, "HTTP/3 DATAGRAM did not arrive");
        if (stream.datagrams_.empty()) {
            throw std::runtime_error("HTTP/3 tunnel closed before DATAGRAM");
        }
        auto payload = std::move(stream.datagrams_.front());
        stream.datagrams_.erase(stream.datagrams_.begin());
        return payload;
    }

    [[nodiscard]] http3_peer_settings peer_settings() {
        wait_or_throw([this] {
            return connection_->http3().peer_settings().has_value();
        }, "HTTP/3 peer SETTINGS did not arrive");
        return *connection_->http3().peer_settings();
    }

    [[nodiscard]] std::uint16_t local_port() const {
        return local_.port();
    }

    // Model a NAT rebinding: switch the UDP source port underneath the
    // connection, which keeps its connection ID and its own view of the path,
    // without initiating QUIC migration (RFC 9000 §9.3).
    void rebind() {
        auto replacement = replacement_socket();
        local_ = replacement.local_endpoint();
        // Reserve the logical QUIC port without using it for I/O. Otherwise
        // an ephemeral replacement could reuse it as a migration candidate
        // even though it is still QUIC's current path.
        if (!quic_port_reservation_) {
            quic_port_reservation_.emplace(std::move(socket_));
        }
        socket_ = std::move(replacement);
    }

    void migrate() {
        complete_handshake();
        wait_or_throw([this] {
            return handshake_confirmed_;
        }, "HTTP/3 handshake confirmation did not arrive");
        migration_socket_.emplace(replacement_socket());
        migration_local_ = migration_socket_->local_endpoint();
        const auto candidate = path(migration_local_);
        http3_quic_result result;
        // Consecutive migrations can consume the spare CIDs before the peer's
        // replacement NEW_CONNECTION_ID frames arrive. Drive that protocol
        // backpressure, rather than treating would_block as a failed migration.
        wait_or_throw([&] {
            result = connection_->migrate(candidate, timestamp());
            return result.status_ != http3_quic_status::would_block;
        }, "HTTP/3 client migration connection ID did not arrive");
        if (result.status_ != http3_quic_status::accepted) {
            migration_socket_.reset();
            throw std::runtime_error("HTTP/3 client migration was not accepted");
        }
        wait_or_throw([&] {
            const auto current = connection_->current_path();
            return current.local_ == candidate.local_ && current.remote_ == candidate.remote_;
        }, "HTTP/3 client migration validation did not complete");
        local_ = migration_local_;
        quic_local_ = migration_local_;
        socket_ = std::move(*migration_socket_);
        migration_socket_.reset();
        quic_port_reservation_.reset();
        flush();
    }

    // Waits for the final head or the stream's reset. The reference stays
    // valid until finish_response() or reset_request() for the stream.
    [[nodiscard]] const http3_test_response& wait_for_response_head(http_stream_id stream_id) {
        auto& stream = tracked_stream(stream_id);
        wait_or_throw([&] {
            return stream.response_.status_ != 0 || response_complete(stream);
        }, "HTTP/3 response head did not arrive");
        return stream.response_;
    }

    // The body bytes received since the last take, at least one, returning
    // their flow credit; nullopt once the response ended or was reset with
    // nothing left to read. Throws when neither happens within `wait`.
    [[nodiscard]] std::optional<std::string> read_body_chunk(http_stream_id stream_id, std::chrono::milliseconds wait) {
        auto& stream = tracked_stream(stream_id);
        if (!wait_until(
                [&] {
            return !stream.unread_body_.empty() || response_complete(stream);
        }, wait) &&
            stream.unread_body_.empty()) {
            throw std::runtime_error(("HTTP/3 response body did not progress: " + describe_wait_failure()).c_str());
        }
        if (stream.unread_body_.empty()) {
            return std::nullopt;
        }
        auto chunk = std::exchange(stream.unread_body_, std::string{});
        stream.unread_credit_.reset();
        flush();
        return chunk;
    }

    // Waits for the response to complete or be reset and releases the stream.
    // body_ holds the bytes read_body_chunk() has not already taken.
    [[nodiscard]] http3_test_response finish_response(http_stream_id stream_id) {
        auto& stream = tracked_stream(stream_id);
        stream.consume_on_arrival_ = true;
        if (!stream.unread_body_.empty()) {
            stream.response_.body_ += stream.unread_body_;
            stream.unread_credit_.reset();
            stream.unread_body_.clear();
        }
        wait_or_throw([&] {
            return response_complete(stream);
        }, "HTTP/3 response did not complete");
        auto response = std::move(stream.response_);
        streams_.erase(stream_id);
        return response;
    }

    // The response ended or the stream closed or was reset, as received so
    // far: finish_response() then returns without waiting. Never waits.
    [[nodiscard]] bool request_closed(http_stream_id stream_id) {
        return response_complete(tracked_stream(stream_id));
    }

    // Request or tunnel DATA submitted on the stream that the server has not
    // acknowledged yet; zero once the stream closed. Never waits.
    [[nodiscard]] std::size_t unacknowledged_data_bytes(http_stream_id stream_id) const noexcept {
        return connection_->http3().unacknowledged_data_bytes(stream_id);
    }

    // Sends a QUIC PING once the connection has been silent for `interval`
    // while a wait drives it, so only the peer's HTTP deadlines can end it:
    // a PING opens no stream and carries no HTTP/3 frame.
    void keep_alive(std::chrono::milliseconds interval) noexcept {
        ngtcp2_conn_set_keep_alive_timeout(connection_->native(), static_cast<ngtcp2_duration>(std::chrono::duration_cast<std::chrono::nanoseconds>(interval).count()));
    }

    // Abandons the request in both directions with RESET_STREAM and
    // STOP_SENDING carrying `application_error` (RFC 9114 §4.1.1).
    void reset_request(http_stream_id stream_id, http3_error_code application_error) {
        static_cast<void>(tracked_stream(stream_id));
        streams_.erase(stream_id);
        connection_->reset_stream(stream_id, application_error);
        flush();
    }

    // Drives the connection until `done()` holds or `wait` elapses. Returns
    // false on the deadline, or once the connection closed while `done()`
    // still does not hold.
    template <typename predicate_type>
    [[nodiscard]] bool wait_until(predicate_type&& done, std::chrono::milliseconds wait) {
        const auto deadline = std::chrono::steady_clock::now() + wait;
        for (;;) {
            if (done()) {
                return true;
            }
            if (connection_->closed() || std::chrono::steady_clock::now() >= deadline) {
                flush();
                return done();
            }
            pump(deadline);
        }
    }

    // Every GOAWAY identifier received, in order; nullopt marks a shutdown
    // notice (RFC 9114 §5.2).
    [[nodiscard]] const std::vector<std::optional<http_stream_id>>& goaway_ids() const noexcept {
        return goaway_ids_;
    }

    // The closing or draining period began, by either endpoint.
    [[nodiscard]] bool closed() const noexcept {
        return connection_->closed();
    }

    // Sends CONNECTION_CLOSE with H3_NO_ERROR (RFC 9114 §5.2).
    void close() {
        connection_->close(http3_error_code::no_error);
        flush();
    }

    // The HTTP/3 or QUIC transport code of the CONNECTION_CLOSE sent or
    // received.
    [[nodiscard]] std::optional<http3_error_code> application_error() const noexcept {
        return connection_->application_error();
    }
    [[nodiscard]] std::optional<std::uint64_t> transport_error() const noexcept {
        return connection_->transport_error();
    }

    [[nodiscard]] bool after_retry() const noexcept {
        return connection_->after_retry();
    }

    // Only for the server's transport parameters and connection IDs, which no
    // public API reports.
    [[nodiscard]] const ngtcp2_conn* native() const noexcept {
        return connection_->native();
    }

private:
    struct stream_state final {
        http3_test_response response_;
        std::string unread_body_{};
        // Receive credit of unread_body_, returned as the test takes it.
        std::optional<http_received_data_credit> unread_credit_;
        std::vector<std::string> datagrams_{};
        bool consume_on_arrival_{false};
        bool ended_{false};
        bool closed_{false};
    };

    static constexpr std::size_t max_stream_output_bytes = 256 * 1024;
    static constexpr std::size_t max_udp_payload_bytes = 1350;

    static bool handshake_confirmed(void* user_data) noexcept {
        static_cast<http3_test_client*>(user_data)->handshake_confirmed_ = true;
        return true;
    }

    static bool handshake_complete(void* user_data) noexcept {
        auto& self = *static_cast<http3_test_client*>(user_data);
        self.early_rejected_ = self.early_attempted_ && self.tls_.early_data_status() != SSL_EARLY_DATA_ACCEPTED;
        self.early_rejection_pending_ = self.early_rejected_;
        if (!self.early_rejected_) {
            return true;
        }
        try {
            return self.connection_->reject_early_data() == http3_quic_status::accepted;
        } catch (...) {
            return false;
        }
    }

    void apply_early_rejection() {
        if (!std::exchange(early_rejection_pending_, false)) {
            return;
        }
        for (auto& [id, stream] : streams_) {
            static_cast<void>(id);
            stream.response_.reset_error_ = http3_error_code::request_rejected;
            stream.closed_ = true;
        }
        if (connection_->start_http3() != http3_quic_status::accepted) {
            throw std::runtime_error("HTTP/3 client cannot restart after early rejection");
        }
    }

    [[nodiscard]] asio::ip::udp::socket replacement_socket() {
        asio::ip::udp::socket replacement(io_);
        replacement.open(server_.protocol());
        replacement.connect(server_);
        replacement.non_blocking(true);
        return replacement;
    }

    [[nodiscard]] static ngtcp2_tstamp timestamp() noexcept {
        return static_cast<ngtcp2_tstamp>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    }

    [[nodiscard]] http3_quic_path path(const asio::ip::udp::endpoint& local) const noexcept {
        return {
            .local_ = to_ip_endpoint(local),
            .remote_ = to_ip_endpoint(server_),
        };
    }

    [[nodiscard]] http3_quic_path path() const noexcept {
        return path(quic_local_);
    }

    [[nodiscard]] std::string authority() const {
        std::error_code literal_error;
        const auto address = asio::ip::make_address(server_name_.c_str(), literal_error);
        std::string host(server_name_);
        if (!literal_error && address.is_v6()) {
            host.insert(host.begin(), '[');
            host.push_back(']');
        }
        host.push_back(':');
        host.append(std::to_string(server_.port()));
        return host;
    }

    [[nodiscard]] std::string describe_wait_failure() const {
        if (!connection_->closed()) {
            return std::string("timed out");
        }
        if (const auto error = connection_->application_error()) {
            return "connection closed with HTTP/3 error " + std::string(std::to_string(static_cast<std::uint64_t>(*error)));
        }
        if (const auto error = connection_->transport_error()) {
            return "connection closed with QUIC error " + std::string(std::to_string(*error));
        }
        return std::string("connection closed");
    }

    template <typename predicate_type>
    void wait_or_throw(predicate_type&& done, const char* what) {
        if (!wait_until(std::forward<predicate_type>(done), timeout_)) {
            throw std::runtime_error((std::string(what) + ": " + describe_wait_failure()).c_str());
        }
    }

    [[nodiscard]] stream_state& tracked_stream(http_stream_id stream_id) {
        const auto found = streams_.find(stream_id);
        if (found == streams_.end()) {
            throw std::invalid_argument("HTTP/3 test client: unknown request stream");
        }
        return found->second;
    }

    [[nodiscard]] static bool response_complete(const stream_state& stream) noexcept {
        return stream.ended_ || stream.closed_;
    }

    [[nodiscard]] http_stream_id open_stream(bool consume_on_arrival) {
        std::optional<http_stream_id> opened;
        wait_or_throw([&] {
            opened = connection_->open_request_stream();
            return opened.has_value();
        }, "HTTP/3 request stream did not open");
        streams_[*opened].consume_on_arrival_ = consume_on_arrival;
        return *opened;
    }

    [[nodiscard]] http_stream_id open_request(std::string_view method, std::string_view request_path, std::initializer_list<std::pair<std::string_view, std::string_view>> headers, std::string_view body, bool consume_on_arrival, std::string_view authority_override = {}) {
        const auto stream_id = open_stream(consume_on_arrival);
        auto& stream = streams_.at(stream_id);

        const auto default_authority = authority();
        const std::string_view request_authority = authority_override.empty() ? std::string_view(default_authority) : authority_override;
        std::vector<http_header_view> fields{};
        fields.reserve(headers.size());
        for (const auto& [name, value] : headers) {
            fields.emplace_back(name, value);
        }
        const http_request_head_view head{.method_ = method, .authority_ = std::optional<borrowed_text>(request_authority), .target_ = request_path, .headers_ = fields, .content_ = body.empty() ? http_request_content_plan::none() : http_request_content_plan::known_length(body.size())};
        if (connection_->http3().submit_request_head(stream_id, head) != http_submit_status::accepted) {
            throw std::runtime_error("HTTP/3 test client cannot submit the request head");
        }
        if (!body.empty()) {
            send_body(stream_id, stream, body);
        }
        flush();
        return stream_id;
    }

    void send_body(http_stream_id stream_id, const stream_state& stream, std::string_view body) {
        auto& codec = connection_->http3();
        while (!body.empty()) {
            const auto submitted = codec.submit_data(stream_id, body);
            body.remove_prefix(submitted.consumed_bytes_);
            if (submitted.status_ == http_data_submit_status::complete || submitted.consumed_bytes_ != 0) {
                continue;
            }
            if (submitted.status_ != http_data_submit_status::backpressured) {
                // The server stopped the upload (STOP_SENDING or a reset);
                // its response or reset is still awaited.
                return;
            }
            // The stream's output budget is full until the server acknowledges
            // DATA; an early complete response also ends the upload.
            wait_or_throw([&] {
                return codec.unacknowledged_data_bytes(stream_id) < max_stream_output_bytes || response_complete(stream);
            }, "HTTP/3 request body was not acknowledged");
            if (response_complete(stream)) {
                return;
            }
        }
        if (codec.finish_stream(stream_id) != http_finish_status::accepted && !response_complete(stream)) {
            throw std::runtime_error("HTTP/3 test client cannot finish the request body");
        }
    }

    void pump(std::chrono::steady_clock::time_point deadline) {
        flush();
        auto wake = deadline;
        const auto expiry = connection_->expiry();
        if (expiry < static_cast<ngtcp2_tstamp>((std::numeric_limits<std::int64_t>::max)())) {
            const std::chrono::steady_clock::time_point timer(std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::nanoseconds(static_cast<std::int64_t>(expiry))));
            wake = (std::min)(wake, timer);
        }
        wait_readable(wake);
        receive_available();
        if (!connection_->closed() && timestamp() >= connection_->expiry()) {
            static_cast<void>(connection_->expire_timers(timestamp()));
            drain_events();
        }
        flush();
    }

    void wait_readable(std::chrono::steady_clock::time_point until) {
        if (until <= std::chrono::steady_clock::now()) {
            return;
        }
        socket_.async_wait(asio::socket_base::wait_read, [](const std::error_code&) {});
        if (migration_socket_) {
            migration_socket_->async_wait(asio::socket_base::wait_read, [](const std::error_code&) {});
        }
        io_.restart();
        io_.run_one_until(until);
        socket_.cancel();
        if (migration_socket_) {
            migration_socket_->cancel();
        }
        io_.restart();
        io_.run();
    }

    void receive_available() {
        receive_available(socket_, quic_local_);
        if (migration_socket_) {
            receive_available(*migration_socket_, migration_local_);
        }
    }

    void receive_available(asio::ip::udp::socket& socket, asio::ip::udp::endpoint& local) {
        for (;;) {
            std::error_code error;
            const auto size = socket.receive(asio::buffer(input_), 0, error);
            if (error == asio::error::would_block || error == asio::error::try_again) {
                return;
            }
            if (error) {
                throw std::system_error(error, "HTTP/3 test client UDP receive failed");
            }
            if (connection_->closed()) {
                continue;
            }
            static_cast<void>(connection_->receive_datagram(path(local), NGTCP2_ECN_NOT_ECT, std::span<const std::byte>(input_.data(), size), timestamp()));
            apply_early_rejection();
            drain_events();
        }
    }

    void flush() {
        for (;;) {
            std::array<std::byte, max_udp_payload_bytes> output_buffer{};
            const auto result = connection_->next_datagram(output_buffer, timestamp());
            drain_events();
            if (result.status_ != http3_quic_status::accepted || result.written_bytes_ == 0) {
                return;
            }
            auto* output_socket = &socket_;
            if (migration_socket_) {
                const auto candidate = path(migration_local_);
                if (result.path_.local_ == candidate.local_ && result.path_.remote_ == candidate.remote_) {
                    output_socket = &*migration_socket_;
                }
            }
            for (;;) {
                std::error_code error;
                output_socket->send(asio::buffer(output_buffer.data(), result.written_bytes_), 0, error);
                if (!error) {
                    break;
                }
                if (error != asio::error::would_block && error != asio::error::try_again) {
                    throw std::system_error(error, "HTTP/3 test client UDP send failed");
                }
                output_socket->wait(asio::socket_base::wait_write, error);
            }
        }
    }

    void drain_events() {
        while (auto event = connection_->next_event()) {
            apply(*event);
        }
    }

    void apply(http3_event& event) {
        if (const auto* datagram = event.datagram()) {
            if (const auto found = streams_.find(datagram->stream_id()); found != streams_.end()) {
                found->second.datagrams_.emplace_back(datagram->text());
            }
        } else if (const auto* goaway = event.goaway()) {
            goaway_ids_.push_back(goaway->id());
        } else if (auto* body_event = event.data()) {
            // A released stream's late DATA returns its credit with the event.
            const auto found = streams_.find(body_event->stream_id());
            if (found == streams_.end()) {
                return;
            }
            auto& stream = found->second;
            if (stream.consume_on_arrival_) {
                stream.response_.body_.append(body_event->text());
                return;
            }
            stream.unread_body_.append(body_event->text());
            if (auto credit = std::move(*body_event).take_credit(); credit.valid()) {
                if (stream.unread_credit_) {
                    stream.unread_credit_->merge(std::move(credit));
                } else {
                    stream.unread_credit_.emplace(std::move(credit));
                }
            }
        } else if (const auto* interim = event.informational_head()) {
            if (const auto found = streams_.find(interim->stream_id()); found != streams_.end()) {
                found->second.response_.interim_statuses_.push_back(interim->head().received_status().value());
            }
        } else if (const auto* head = event.response_head()) {
            if (const auto found = streams_.find(head->stream_id()); found != streams_.end()) {
                auto& stream = found->second;
                stream.response_.status_ = head->head().status().value();
                stream.response_.headers_ = copy_fields(head->head().headers());
            }
        } else if (const auto* end = event.message_end()) {
            if (const auto found = streams_.find(end->stream_id()); found != streams_.end()) {
                found->second.response_.trailers_ = copy_fields(end->trailers());
                found->second.ended_ = true;
            }
        } else if (const auto* tunnel_end = event.tunnel_end()) {
            if (const auto found = streams_.find(tunnel_end->stream_id()); found != streams_.end()) {
                found->second.ended_ = true;
            }
        } else if (const auto* action = event.transport_action()) {
            // Local actions are codec instructions the connection already
            // executed, and a peer RESET_STREAM is not completion either:
            // the message end and the stream close own it.
            if (action->action() == http3_transport_action::stop_sending && action->origin() == http3_transport_action_origin::peer) {
                if (const auto found = streams_.find(action->stream_id()); found != streams_.end()) {
                    found->second.response_.stop_sending_error_ = action->error();
                }
            }
        } else if (const auto* unprocessed = event.request_unprocessed()) {
            // No later event names the stream.
            if (const auto found = streams_.find(unprocessed->stream_id()); found != streams_.end()) {
                found->second.response_.unprocessed_ = true;
                found->second.closed_ = true;
            }
        } else if (const auto* closed = event.stream_closed()) {
            if (const auto found = streams_.find(closed->stream_id()); found != streams_.end()) {
                found->second.closed_ = true;
                auto& reset_error = found->second.response_.reset_error_;
                const auto error = closed->try_http3_error().value_or(http3_error_code::no_error);
                if (!reset_error && error != http3_error_code::no_error) {
                    reset_error = error;
                }
            }
        }
    }

    [[nodiscard]] static http3_test_fields copy_fields(const http_header_block& source) {
        http3_test_fields fields{};
        fields.reserve(source.size());
        for (const auto& field : source) {
            fields.emplace_back(field.name(), field.value());
        }
        return fields;
    }

    std::chrono::milliseconds timeout_;
    std::string server_name_{};
    asio::ip::udp::endpoint server_;
    asio::ip::udp::endpoint local_;
    // The local address the QUIC connection uses for its path; rebind()
    // changes only the socket, as a NAT would.
    asio::ip::udp::endpoint quic_local_;
    asio::io_context io_;
    asio::ip::udp::socket socket_;
    std::optional<asio::ip::udp::socket> quic_port_reservation_;
    std::optional<asio::ip::udp::socket> migration_socket_;
    asio::ip::udp::endpoint migration_local_;
    http3_test_client_tls tls_;
    // Destroyed before the TLS session it uses.
    std::optional<http3_quic_connection> connection_;
    std::vector<std::byte> input_{};
    std::map<http_stream_id, stream_state> streams_{};
    std::vector<std::optional<http_stream_id>> goaway_ids_{};
    bool early_attempted_{false};
    bool early_rejected_{false};
    bool early_rejection_pending_{false};
    bool handshake_confirmed_{false};
};

// Blocking HTTP/3 client for malformed-request wire regressions. It drives
// ngtcp2 and nghttp3 directly, so a request field section reaches the wire
// verbatim: ruvia's public HTTP/3 API validates every request head and never
// sends one. One request is in flight at a time; DATA credit returns at once.
class http3_raw_request_client final {
public:
    http3_raw_request_client(asio::ip::udp::endpoint server, const std::filesystem::path& ca_file, std::string_view server_name, std::chrono::milliseconds timeout) :
        timeout_(timeout),
        server_(server),
        socket_(io_),
        tls_(ca_file, server_name) {
        socket_.open(server_.protocol());
        socket_.connect(server_);
        socket_.non_blocking(true);
        local_ = socket_.local_endpoint();
        // This client owns ngtcp2 itself, so it installs the adapter's crypto
        // callbacks next to its own stream callbacks.
        ngtcp2_callbacks callbacks{};
        http3_test_configure_client_crypto_callbacks(callbacks);
        callbacks.get_new_connection_id2 = http3_test_raw_new_connection_id;
        callbacks.handshake_completed = [](ngtcp2_conn*, void* user_data) noexcept {
            static_cast<http3_raw_request_client*>(user_data)->handshake_completed_ = true;
            return 0;
        };
        callbacks.recv_stream_data = receive_stream_data;
        callbacks.acked_stream_data_offset = acknowledge_stream_data;
        callbacks.stream_close2 = close_stream;
        callbacks.stream_reset = reset_stream;
        callbacks.extend_max_stream_data = extend_stream_data;
        ngtcp2_settings settings;
        ngtcp2_settings_default(&settings);
        settings.initial_ts = timestamp();
        settings.max_tx_udp_payload_size = max_udp_payload_bytes;
        ngtcp2_transport_params parameters;
        ngtcp2_transport_params_default(&parameters);
        parameters.initial_max_data = 16 * 1024 * 1024;
        parameters.initial_max_stream_data_bidi_local = 1024 * 1024;
        parameters.initial_max_stream_data_uni = 1024 * 1024;
        parameters.initial_max_streams_uni = 16;
        parameters.max_idle_timeout = 30 * NGTCP2_SECONDS;
        const auto source = http3_test_raw_random_connection_id(16);
        const auto destination = http3_test_raw_random_connection_id(18);
        const auto initial_path = path();
        ngtcp2_conn* connection = nullptr;
        if (ngtcp2_conn_client_new(&connection, &destination, &source, &initial_path, NGTCP2_PROTO_VER_V1, &callbacks, &settings, &parameters, nullptr, this) != 0) {
            throw std::runtime_error("HTTP/3 raw client cannot create its QUIC connection");
        }
        connection_.reset(connection);
        tls_.bind(get_connection, this, connection_.get());
        if (!wait_until([this] {
            return handshake_completed_ && start_http3();
        })) {
            throw std::runtime_error("HTTP/3 raw client handshake failed");
        }
    }

    http3_raw_request_client(const http3_raw_request_client&) = delete;
    http3_raw_request_client& operator=(const http3_raw_request_client&) = delete;
    http3_raw_request_client(http3_raw_request_client&&) = delete;
    http3_raw_request_client& operator=(http3_raw_request_client&&) = delete;

    // Sends `fields` verbatim as the request field section, after the peer's
    // SETTINGS arrived. end_stream=false leaves the request send half open.
    // Returns once the response ended or the stream closed or was reset.
    [[nodiscard]] http3_test_response request(std::initializer_list<std::pair<std::string_view, std::string_view>> fields, bool end_stream = true) {
        const nghttp3_data_reader open_send_half{.read_data = provide_no_content};
        submit(fields, end_stream ? nullptr : &open_send_half);
        return finish_response();
    }

    // Sends `fields` and then `content` as DATA ending the stream, without
    // waiting for any response, as an optimistic client sends tunnel bytes
    // after a CONNECT head (RFC 9114 §4.4). One request is in flight at a time.
    void start_request(std::initializer_list<std::pair<std::string_view, std::string_view>> fields, std::string content) {
        content_ = std::move(content);
        content_offset_ = 0;
        const nghttp3_data_reader content_reader{.read_data = provide_content};
        submit(fields, &content_reader);
    }

    // Waits until the request in flight ended, closed or was reset.
    [[nodiscard]] http3_test_response finish_response() {
        wait_or_throw([this] {
            return complete_;
        }, "HTTP/3 raw response did not complete");
        stream_id_ = -1;
        return std::move(response_);
    }

    // Pumps the connection until `done` holds; false once the client's
    // timeout passed or the connection failed.
    template <typename predicate_type>
    [[nodiscard]] bool wait_until(predicate_type&& done) {
        const auto deadline = std::chrono::steady_clock::now() + timeout_;
        for (;;) {
            if (done()) {
                return true;
            }
            if (failed_ || std::chrono::steady_clock::now() >= deadline) {
                return false;
            }
            pump(deadline);
        }
    }

    // Request stream bytes (field section and DATA framing included) the
    // peer acknowledged for the request in flight.
    [[nodiscard]] std::size_t acknowledged_bytes() const noexcept {
        return acknowledged_bytes_;
    }

    // The final response head of the request in flight arrived.
    [[nodiscard]] bool response_head_received() const noexcept {
        return response_.status_ != 0;
    }

    // The request in flight was reset by the peer or closed with an error.
    [[nodiscard]] const std::optional<http3_error_code>& reset_error() const noexcept {
        return response_.reset_error_;
    }

    // The connection failed or entered its closing or draining period.
    [[nodiscard]] bool closed() const noexcept {
        return failed_;
    }

    // For assertions on the CONNECTION_CLOSE the peer sent.
    [[nodiscard]] const ngtcp2_conn* native() const noexcept {
        return connection_.get();
    }

private:
    static constexpr std::size_t max_udp_payload_bytes = 1350;

    [[nodiscard]] static http3_raw_request_client& self(void* user_data) noexcept {
        return *static_cast<http3_raw_request_client*>(user_data);
    }

    // An open request send half has no content to provide yet.
    static nghttp3_ssize provide_no_content(nghttp3_conn*, std::int64_t, nghttp3_vec*, std::size_t, std::uint32_t*, void*, void*) noexcept {
        return NGHTTP3_ERR_WOULDBLOCK;
    }

    // Hands out the whole of content_ once, ending the request.
    static nghttp3_ssize provide_content(nghttp3_conn*, std::int64_t, nghttp3_vec* vectors, std::size_t count, std::uint32_t* flags, void* user_data, void*) noexcept {
        auto& client = self(user_data);
        const auto remaining = client.content_.size() - client.content_offset_;
        if (remaining != 0 && count == 0) {
            return 0;
        }
        *flags |= NGHTTP3_DATA_FLAG_EOF;
        if (remaining == 0) {
            return 0;
        }
        vectors[0] = {.base = reinterpret_cast<std::uint8_t*>(client.content_.data() + client.content_offset_), .len = remaining};
        client.content_offset_ = client.content_.size();
        return 1;
    }

    // Opens a request stream and submits `fields` with `reader` (null ends
    // the stream with the field section) once the peer's SETTINGS arrived.
    void submit(std::initializer_list<std::pair<std::string_view, std::string_view>> fields, const nghttp3_data_reader* reader) {
        wait_or_throw([this] {
            return settings_received_;
        }, "HTTP/3 raw client did not receive SETTINGS");
        std::int64_t stream_id = -1;
        wait_or_throw([&] {
            return ngtcp2_conn_open_bidi_stream(connection_.get(), &stream_id, nullptr) == 0;
        }, "HTTP/3 raw client cannot open a request stream");
        std::vector<nghttp3_nv> native;
        native.reserve(fields.size());
        for (const auto& [name, value] : fields) {
            native.push_back({
                .name = reinterpret_cast<std::uint8_t*>(const_cast<char*>(name.data())),
                .value = reinterpret_cast<std::uint8_t*>(const_cast<char*>(value.data())),
                .namelen = name.size(),
                .valuelen = value.size(),
                .flags = NGHTTP3_NV_FLAG_NONE,
            });
        }
        stream_id_ = stream_id;
        response_ = {};
        complete_ = false;
        acknowledged_bytes_ = 0;
        if (nghttp3_conn_submit_request(http3_.get(), stream_id, native.data(), native.size(), reader, nullptr) != 0) {
            throw std::runtime_error("HTTP/3 raw client cannot submit the field section");
        }
    }

    static ngtcp2_conn* get_connection(ngtcp2_crypto_conn_ref* reference) noexcept {
        return self(reference->user_data).connection_.get();
    }

    [[nodiscard]] static ngtcp2_tstamp timestamp() noexcept {
        return static_cast<ngtcp2_tstamp>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    }

    [[nodiscard]] ngtcp2_path path() noexcept {
        return {
            .local = {reinterpret_cast<ngtcp2_sockaddr*>(local_.data()), static_cast<ngtcp2_socklen>(local_.size())},
            .remote = {reinterpret_cast<ngtcp2_sockaddr*>(server_.data()), static_cast<ngtcp2_socklen>(server_.size())},
            .user_data = nullptr,
        };
    }

    // Binds the HTTP/3 control and QPACK streams once QUIC permits them.
    [[nodiscard]] bool start_http3() {
        if (http3_ != nullptr) {
            return true;
        }
        if (ngtcp2_conn_get_streams_uni_left2(connection_.get()) < 3) {
            return false;
        }
        nghttp3_callbacks callbacks{};
        callbacks.acked_stream_data = nullptr;
        callbacks.recv_header = receive_header;
        callbacks.recv_trailer = receive_header;
        callbacks.recv_data = [](nghttp3_conn*, std::int64_t stream_id, const std::uint8_t* bytes, std::size_t size, void* user_data, void*) noexcept {
            auto& client = self(user_data);
            if (stream_id == client.stream_id_ && size != 0) {
                try {
                    client.response_.body_.append(reinterpret_cast<const char*>(bytes), size);
                } catch (...) {
                    client.callback_failure_ = std::current_exception();
                    return NGHTTP3_ERR_CALLBACK_FAILURE;
                }
            }
            return 0;
        };
        callbacks.end_stream = [](nghttp3_conn*, std::int64_t stream_id, void* user_data, void*) noexcept {
            auto& client = self(user_data);
            client.complete_ = client.complete_ || stream_id == client.stream_id_;
            return 0;
        };
        callbacks.stop_sending = [](nghttp3_conn*, std::int64_t stream_id, std::uint64_t error, void* user_data, void*) noexcept {
            (void)ngtcp2_conn_shutdown_stream_read(self(user_data).connection_.get(), 0, stream_id, error);
            return 0;
        };
        callbacks.reset_stream = [](nghttp3_conn*, std::int64_t stream_id, std::uint64_t error, void* user_data, void*) noexcept {
            (void)ngtcp2_conn_shutdown_stream_write(self(user_data).connection_.get(), 0, stream_id, error);
            return 0;
        };
        callbacks.recv_settings2 = [](nghttp3_conn*, const nghttp3_proto_settings*, void* user_data) noexcept {
            self(user_data).settings_received_ = true;
            return 0;
        };
        nghttp3_settings settings;
        nghttp3_settings_default(&settings);
        nghttp3_conn* http3 = nullptr;
        if (nghttp3_conn_client_new(&http3, &callbacks, &settings, nullptr, this) != 0) {
            throw std::runtime_error("HTTP/3 raw client cannot create its HTTP/3 connection");
        }
        http3_.reset(http3);
        std::array<std::int64_t, 3> streams{};
        for (auto& stream_id : streams) {
            if (ngtcp2_conn_open_uni_stream(connection_.get(), &stream_id, nullptr) != 0) {
                throw std::runtime_error("HTTP/3 raw client cannot open its control streams");
            }
        }
        if (nghttp3_conn_bind_control_stream(http3_.get(), streams[0]) != 0 || nghttp3_conn_bind_qpack_streams(http3_.get(), streams[1], streams[2]) != 0) {
            throw std::runtime_error("HTTP/3 raw client cannot bind its control streams");
        }
        return true;
    }

    static int receive_header(nghttp3_conn*, std::int64_t stream_id, std::int32_t, nghttp3_rcbuf* name, nghttp3_rcbuf* value, std::uint8_t, void* user_data, void*) noexcept {
        auto& client = self(user_data);
        if (stream_id != client.stream_id_) {
            return 0;
        }
        const auto name_buffer = nghttp3_rcbuf_get_buf(name);
        const auto value_buffer = nghttp3_rcbuf_get_buf(value);
        const std::string_view name_view(reinterpret_cast<const char*>(name_buffer.base), name_buffer.len);
        const std::string_view value_view(reinterpret_cast<const char*>(value_buffer.base), value_buffer.len);
        try {
            if (name_view == ":status") {
                client.response_.status_ = 0;
                for (const char digit : value_view) {
                    client.response_.status_ = client.response_.status_ * 10 + (digit - '0');
                }
                if (client.response_.status_ < 200) {
                    client.response_.interim_statuses_.push_back(client.response_.status_);
                    client.response_.status_ = 0;
                }
            } else if (client.response_.status_ != 0) {
                client.response_.headers_.emplace_back(name_view, value_view);
            }
        } catch (...) {
            client.callback_failure_ = std::current_exception();
            return NGHTTP3_ERR_CALLBACK_FAILURE;
        }
        return 0;
    }

    static int receive_stream_data(ngtcp2_conn* connection, std::uint32_t flags, std::int64_t stream_id, std::uint64_t, const std::uint8_t* bytes, std::size_t size, void* user_data, void*) noexcept {
        auto& client = self(user_data);
        if (client.http3_ == nullptr || nghttp3_conn_read_stream2(client.http3_.get(), stream_id, bytes, size, (flags & NGTCP2_STREAM_DATA_FLAG_FIN) != 0, ngtcp2_conn_get_timestamp(connection)) < 0) {
            return NGTCP2_ERR_CALLBACK_FAILURE;
        }
        // Every received byte is consumed at once.
        ngtcp2_conn_extend_max_stream_offset(connection, stream_id, size);
        ngtcp2_conn_extend_max_offset(connection, size);
        return 0;
    }

    static int acknowledge_stream_data(ngtcp2_conn*, std::int64_t stream_id, std::uint64_t, std::uint64_t size, void* user_data, void*) noexcept {
        auto& client = self(user_data);
        if (stream_id == client.stream_id_) {
            client.acknowledged_bytes_ += static_cast<std::size_t>(size);
        }
        return client.http3_ == nullptr || nghttp3_conn_add_ack_offset(client.http3_.get(), stream_id, size) == 0 ? 0 : NGTCP2_ERR_CALLBACK_FAILURE;
    }

    static int close_stream(ngtcp2_conn*, std::uint32_t flags, std::int64_t stream_id, std::uint64_t receive_error, std::uint64_t send_error, void* user_data, void*) noexcept {
        auto& client = self(user_data);
        if (stream_id == client.stream_id_) {
            if ((flags & NGTCP2_STREAM_CLOSE2_FLAG_RX_APP_ERROR_CODE_SET) != 0 && receive_error != NGHTTP3_H3_NO_ERROR && !client.response_.reset_error_) {
                client.response_.reset_error_ = static_cast<http3_error_code>(receive_error);
            }
            client.complete_ = true;
        }
        if (client.http3_ == nullptr) {
            return 0;
        }
        std::uint32_t native_flags = 0;
        if ((flags & NGTCP2_STREAM_CLOSE2_FLAG_RX_APP_ERROR_CODE_SET) != 0) {
            native_flags |= NGHTTP3_STREAM_CLOSE_FLAG_RX_APP_ERROR_CODE_SET;
        }
        if ((flags & NGTCP2_STREAM_CLOSE2_FLAG_TX_APP_ERROR_CODE_SET) != 0) {
            native_flags |= NGHTTP3_STREAM_CLOSE_FLAG_TX_APP_ERROR_CODE_SET;
        }
        const int result = nghttp3_conn_close_stream2(client.http3_.get(), native_flags, stream_id, receive_error, send_error);
        return result == 0 || result == NGHTTP3_ERR_STREAM_NOT_FOUND ? 0 : NGTCP2_ERR_CALLBACK_FAILURE;
    }

    static int reset_stream(ngtcp2_conn*, std::int64_t stream_id, std::uint64_t, std::uint64_t error, void* user_data, void*) noexcept {
        auto& client = self(user_data);
        if (stream_id == client.stream_id_ && !client.response_.reset_error_) {
            client.response_.reset_error_ = static_cast<http3_error_code>(error);
        }
        return client.http3_ == nullptr || nghttp3_conn_shutdown_stream_read(client.http3_.get(), stream_id) == 0 ? 0 : NGTCP2_ERR_CALLBACK_FAILURE;
    }

    static int extend_stream_data(ngtcp2_conn*, std::int64_t stream_id, std::uint64_t, void* user_data, void*) noexcept {
        auto& client = self(user_data);
        return client.http3_ == nullptr || nghttp3_conn_unblock_stream(client.http3_.get(), stream_id) == 0 ? 0 : NGTCP2_ERR_CALLBACK_FAILURE;
    }

    template <typename predicate_type>
    void wait_or_throw(predicate_type&& done, const char* what) {
        if (!wait_until(std::forward<predicate_type>(done))) {
            throw std::runtime_error(what);
        }
    }

    void pump(std::chrono::steady_clock::time_point deadline) {
        flush();
        auto wake = deadline;
        const auto expiry = ngtcp2_conn_get_expiry(connection_.get());
        if (expiry < static_cast<ngtcp2_tstamp>((std::numeric_limits<std::int64_t>::max)())) {
            wake = (std::min)(wake, std::chrono::steady_clock::time_point(std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::nanoseconds(static_cast<std::int64_t>(expiry)))));
        }
        if (wake > std::chrono::steady_clock::now()) {
            socket_.async_wait(asio::socket_base::wait_read, [](const std::error_code&) {});
            io_.restart();
            io_.run_one_until(wake);
            socket_.cancel();
            io_.restart();
            io_.run();
        }
        receive_available();
        if (!failed_ && timestamp() >= ngtcp2_conn_get_expiry(connection_.get())) {
            failed_ = ngtcp2_conn_handle_expiry(connection_.get(), timestamp()) != 0;
        }
        flush();
    }

    void receive_available() {
        for (;;) {
            std::error_code error;
            const auto size = socket_.receive(asio::buffer(input_), 0, error);
            if (error == asio::error::would_block || error == asio::error::try_again) {
                return;
            }
            if (error) {
                throw std::system_error(error, "HTTP/3 raw client UDP receive failed");
            }
            if (failed_) {
                continue;
            }
            const auto received_path = path();
            const ngtcp2_pkt_info info{};
            failed_ = ngtcp2_conn_read_pkt(connection_.get(), &received_path, &info, reinterpret_cast<const std::uint8_t*>(input_.data()), size, timestamp()) != 0;
            if (callback_failure_) {
                std::rethrow_exception(callback_failure_);
            }
        }
    }

    void flush() {
        if (failed_) {
            return;
        }
        for (;;) {
            std::array<nghttp3_vec, 16> vectors{};
            std::int64_t stream_id = -1;
            int fin = 0;
            nghttp3_ssize count = 0;
            if (http3_ != nullptr) {
                count = nghttp3_conn_writev_stream(http3_.get(), &stream_id, &fin, vectors.data(), vectors.size());
                if (count < 0) {
                    failed_ = true;
                    return;
                }
            }
            std::uint32_t flags = NGTCP2_WRITE_STREAM_FLAG_MORE;
            if (fin != 0) {
                flags |= NGTCP2_WRITE_STREAM_FLAG_FIN;
            }
            ngtcp2_path_storage storage;
            ngtcp2_path_storage_zero(&storage);
            ngtcp2_pkt_info info{};
            ngtcp2_ssize written = -1;
            std::array<ngtcp2_vec, 16> transport_vectors;
            const auto vector_count = static_cast<std::size_t>(count);
            for (std::size_t i = 0; i < vector_count; ++i) {
                transport_vectors[i] = {.base = vectors[i].base, .len = vectors[i].len};
            }
            const auto size = ngtcp2_conn_writev_stream(connection_.get(), &storage.path, &info, reinterpret_cast<std::uint8_t*>(output_.data()), output_.size(), &written, flags, stream_id, transport_vectors.data(), vector_count, timestamp());
            if (size < 0) {
                if (size == NGTCP2_ERR_STREAM_DATA_BLOCKED) {
                    nghttp3_conn_block_stream(http3_.get(), stream_id);
                    continue;
                }
                if (size == NGTCP2_ERR_STREAM_SHUT_WR) {
                    nghttp3_conn_shutdown_stream_write(http3_.get(), stream_id);
                    continue;
                }
                if (size == NGTCP2_ERR_WRITE_MORE) {
                    if (nghttp3_conn_add_write_offset(http3_.get(), stream_id, static_cast<std::size_t>(written)) != 0) {
                        failed_ = true;
                        return;
                    }
                    continue;
                }
                failed_ = true;
                return;
            }
            if (written >= 0 && nghttp3_conn_add_write_offset(http3_.get(), stream_id, static_cast<std::size_t>(written)) != 0) {
                failed_ = true;
                return;
            }
            if (size == 0) {
                return;
            }
            std::error_code error;
            socket_.send(asio::buffer(output_.data(), static_cast<std::size_t>(size)), 0, error);
            if (error && error != asio::error::would_block && error != asio::error::try_again) {
                throw std::system_error(error, "HTTP/3 raw client UDP send failed");
            }
        }
    }

    std::chrono::milliseconds timeout_;
    asio::ip::udp::endpoint server_;
    asio::ip::udp::endpoint local_;
    asio::io_context io_;
    asio::ip::udp::socket socket_;
    http3_test_client_tls tls_;
    std::exception_ptr callback_failure_;
    std::array<std::byte, max_udp_payload_bytes> output_{};
    std::vector<std::byte> input_ = std::vector<std::byte>(64 * 1024);
    http3_test_response response_;
    std::int64_t stream_id_{-1};
    // start_request's content; nghttp3 borrows it until acknowledged.
    std::string content_{};
    std::size_t content_offset_{0};
    std::size_t acknowledged_bytes_{0};
    bool handshake_completed_{false};
    bool settings_received_{false};
    bool complete_{false};
    bool failed_{false};
    std::unique_ptr<ngtcp2_conn, decltype(&ngtcp2_conn_del)> connection_{nullptr, ngtcp2_conn_del};
    std::unique_ptr<nghttp3_conn, decltype(&nghttp3_conn_del)> http3_{nullptr, nghttp3_conn_del};
};

}  // namespace ruvia::test
