#include "http3_test_client.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <asio/io_context.hpp>
#include <asio/ip/address.hpp>
#include <asio/ip/udp.hpp>
#include <asio/socket_base.hpp>
#include <asio/steady_timer.hpp>
#include <nghttp3/nghttp3.h>
#include <ngtcp2/ngtcp2.h>
#include <ngtcp2/ngtcp2_crypto.h>
#include <ngtcp2/ngtcp2_crypto_ossl.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509_vfy.h>
#include <openssl/x509v3.h>

#include "ruvia/asio_ip_endpoint.h"
#include "ruvia/http3_quic_tls.h"

namespace ruvia::test {

namespace {

constexpr std::size_t max_udp_payload_bytes = 1350;

void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

[[nodiscard]] char ascii_lower(char value) noexcept {
    return value >= 'A' && value <= 'Z' ? static_cast<char>(value - 'A' + 'a') : value;
}

[[nodiscard]] ngtcp2_tstamp quic_now() noexcept {
    return static_cast<ngtcp2_tstamp>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

[[nodiscard]] std::chrono::steady_clock::time_point clamp_wake(std::chrono::steady_clock::time_point deadline, ngtcp2_tstamp expiry) noexcept {
    if (expiry < static_cast<ngtcp2_tstamp>((std::numeric_limits<std::int64_t>::max)())) {
        const std::chrono::steady_clock::time_point timer(std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::nanoseconds(static_cast<std::int64_t>(expiry))));
        return (std::min)(deadline, timer);
    }
    return deadline;
}

[[nodiscard]] asio::ip::udp::socket open_udp(asio::io_context& io, const asio::ip::udp::endpoint& remote) {
    asio::ip::udp::socket socket(io);
    socket.open(remote.protocol());
    socket.connect(remote);
    socket.non_blocking(true);
    return socket;
}

void send_udp(asio::ip::udp::socket& socket, const void* data, std::size_t size, bool wait_writable) {
    for (;;) {
        std::error_code error;
        socket.send(asio::buffer(data, size), 0, error);
        if (!error || (!wait_writable && (error == asio::error::would_block || error == asio::error::try_again))) {
            return;
        }
        if (error != asio::error::would_block && error != asio::error::try_again) {
            throw std::system_error(error, "HTTP/3 test client UDP send failed");
        }
        socket.wait(asio::socket_base::wait_write, error);
    }
}

template <typename fn_type>
void receive_udp_all(asio::ip::udp::socket& socket, std::vector<std::byte>& buffer, fn_type&& on_packet) {
    for (;;) {
        std::error_code error;
        const auto size = socket.receive(asio::buffer(buffer), 0, error);
        if (error == asio::error::would_block || error == asio::error::try_again) {
            return;
        }
        if (error) {
            throw std::system_error(error, "HTTP/3 test client UDP receive failed");
        }
        on_packet(std::span<const std::byte>(buffer.data(), size));
    }
}

void wait_udp_readable(asio::io_context& io, std::chrono::steady_clock::time_point until, asio::ip::udp::socket& primary, asio::ip::udp::socket* secondary = nullptr) {
    if (until <= std::chrono::steady_clock::now()) {
        return;
    }
    primary.async_wait(asio::socket_base::wait_read, [](const std::error_code&) {});
    if (secondary != nullptr) {
        secondary->async_wait(asio::socket_base::wait_read, [](const std::error_code&) {});
    }
    io.restart();
    io.run_one_until(until);
    primary.cancel();
    if (secondary != nullptr) {
        secondary->cancel();
    }
    io.restart();
    io.run();
}

int raw_new_connection_id(ngtcp2_conn*, ngtcp2_cid* cid, ngtcp2_stateless_reset_token* token, std::size_t size, void*) noexcept {
    if (RAND_bytes(cid->data, static_cast<int>(size)) != 1 || RAND_bytes(token->data, NGTCP2_STATELESS_RESET_TOKENLEN) != 1) {
        return NGTCP2_ERR_CALLBACK_FAILURE;
    }
    cid->datalen = size;
    return 0;
}

[[nodiscard]] ngtcp2_cid raw_random_cid(std::size_t size) {
    ngtcp2_cid cid{};
    require(size <= NGTCP2_MAX_CIDLEN && RAND_bytes(cid.data, static_cast<int>(size)) == 1, "cannot generate a QUIC connection ID");
    cid.datalen = size;
    return cid;
}

}  // namespace

bool http3_test_resumption::permits_early_data() const noexcept {
    return session_ && SSL_SESSION_get_max_early_data(session_.get()) != 0;
}

std::optional<std::string> http3_test_response::header(std::string_view name) const {
    for (const auto& [field_name, value] : headers_) {
        if (std::equal(field_name.begin(), field_name.end(), name.begin(), name.end(), [](char l, char r) {
            return ascii_lower(l) == ascii_lower(r);
        })) {
            return value;
        }
    }
    return std::nullopt;
}

bool http3_test_new_connection_id(quic_cid& cid, http3_quic_stateless_reset_token& token, std::size_t size, void*) noexcept {
    std::array<std::byte, quic_max_cid_bytes> raw{};
    if (size > raw.size() || RAND_bytes(reinterpret_cast<std::uint8_t*>(raw.data()), static_cast<int>(size)) != 1 || RAND_bytes(reinterpret_cast<std::uint8_t*>(token.data()), static_cast<int>(token.size())) != 1) {
        return false;
    }
    cid = quic_cid(byte_view(raw.data(), size));
    return true;
}

quic_cid http3_test_random_connection_id(std::size_t size) {
    std::array<std::byte, quic_max_cid_bytes> raw{};
    require(size <= raw.size() && RAND_bytes(reinterpret_cast<std::uint8_t*>(raw.data()), static_cast<int>(size)) == 1, "cannot generate a QUIC connection ID");
    return quic_cid(byte_view(raw.data(), size));
}

struct http3_test_client_tls::impl final {
    impl(const std::filesystem::path& ca_file, std::string_view server_name, const http3_test_resumption* resumption, bool early_data) {
        const std::string host(server_name);
        context_.reset(SSL_CTX_new(TLS_client_method()));
        require(context_ && SSL_CTX_set_min_proto_version(context_.get(), TLS1_3_VERSION) == 1 && SSL_CTX_load_verify_locations(context_.get(), ca_file.string().c_str(), nullptr) == 1, "HTTP/3 test client cannot load its trust anchor");
        SSL_CTX_set_verify(context_.get(), SSL_VERIFY_PEER, nullptr);
        SSL_CTX_set_session_cache_mode(context_.get(), SSL_SESS_CACHE_CLIENT | SSL_SESS_CACHE_NO_INTERNAL_STORE);
        SSL_CTX_set_app_data(context_.get(), this);
        SSL_CTX_sess_set_new_cb(context_.get(), capture_ticket);
        tls_.reset(SSL_new(context_.get()));
        require(tls_ && ngtcp2_crypto_ossl_configure_client_session(tls_.get()) == 0, "HTTP/3 test client cannot create its TLS session");
        SSL_set_app_data(tls_.get(), &reference_);
        SSL_set_connect_state(tls_.get());
        static constexpr std::array<unsigned char, 3> h3_alpn{2, 'h', '3'};
        std::error_code ip_err;
        static_cast<void>(asio::ip::make_address(host.c_str(), ip_err));
        SSL_set_hostflags(tls_.get(), X509_CHECK_FLAG_NEVER_CHECK_SUBJECT | X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
        const bool ok = SSL_set_alpn_protos(tls_.get(), h3_alpn.data(), static_cast<unsigned int>(h3_alpn.size())) == 0 && (ip_err ? SSL_set_tlsext_host_name(tls_.get(), host.c_str()) == 1 && SSL_set1_host(tls_.get(), host.c_str()) == 1 : X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(tls_.get()), host.c_str()) == 1);
        ngtcp2_crypto_ossl_ctx* crypto = nullptr;
        require(ok && ngtcp2_crypto_ossl_ctx_new(&crypto, tls_.get()) == 0, "HTTP/3 test client cannot configure TLS");
        crypto_.reset(crypto);
        if (resumption != nullptr && resumption->session_) {
            std::unique_ptr<SSL_SESSION, decltype(&SSL_SESSION_free)> restored(SSL_SESSION_dup(resumption->session_.get()), SSL_SESSION_free);
            require(restored && SSL_set_session(tls_.get(), restored.get()) == 1 && SSL_set_quic_tls_early_data_enabled(tls_.get(), early_data && resumption->permits_early_data() ? 1 : 0) == 1, "HTTP/3 test client cannot restore its TLS ticket");
        }
    }

    ~impl() {
        SSL_set_app_data(tls_.get(), nullptr);
    }

    void bind_raw(ngtcp2_crypto_get_conn get_conn, void* owner, ngtcp2_conn* connection) noexcept {
        reference_.get_conn = get_conn;
        reference_.user_data = owner;
        ngtcp2_conn_set_tls_native_handle(connection, crypto_.get());
    }

    static int capture_ticket(SSL* ssl, SSL_SESSION* session) noexcept {
        if (SSL_SESSION_up_ref(session) == 1) {
            static_cast<impl*>(SSL_CTX_get_app_data(SSL_get_SSL_CTX(ssl)))->ticket_.reset(session);
        }
        return 0;
    }

    static ngtcp2_conn* get_connection(ngtcp2_crypto_conn_ref* ref) {
        return static_cast<http3_quic_connection*>(ref->user_data)->native();
    }

    std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> context_{nullptr, SSL_CTX_free};
    std::unique_ptr<SSL, decltype(&SSL_free)> tls_{nullptr, SSL_free};
    std::unique_ptr<ngtcp2_crypto_ossl_ctx, decltype(&ngtcp2_crypto_ossl_ctx_del)> crypto_{nullptr, ngtcp2_crypto_ossl_ctx_del};
    ngtcp2_crypto_conn_ref reference_{};
    std::unique_ptr<SSL_SESSION, decltype(&SSL_SESSION_free)> ticket_{nullptr, SSL_SESSION_free};
};

http3_test_client_tls::http3_test_client_tls(const std::filesystem::path& ca_file, std::string_view server_name, const http3_test_resumption* resumption, bool early_data) :
    impl_(std::make_unique<impl>(ca_file, server_name, resumption, early_data)) {}

http3_test_client_tls::~http3_test_client_tls() = default;

void http3_test_client_tls::bind(http3_quic_connection& connection) noexcept {
    impl_->reference_.get_conn = impl::get_connection;
    impl_->reference_.user_data = &connection;
    connection.set_tls_session(impl_->crypto_.get());
}

bool http3_test_client_tls::h3_selected() const noexcept {
    const unsigned char* protocol = nullptr;
    unsigned int size = 0;
    SSL_get0_alpn_selected(impl_->tls_.get(), &protocol, &size);
    return std::string_view(reinterpret_cast<const char*>(protocol), size) == "h3";
}

long http3_test_client_tls::verify_result() const noexcept {
    return SSL_get_verify_result(impl_->tls_.get());
}
bool http3_test_client_tls::has_ticket() const noexcept {
    return impl_->ticket_ != nullptr;
}
bool http3_test_client_tls::resumed() const noexcept {
    return SSL_session_reused(impl_->tls_.get()) == 1;
}
int http3_test_client_tls::early_data_status() const noexcept {
    return SSL_get_early_data_status(impl_->tls_.get());
}

std::shared_ptr<SSL_SESSION> http3_test_client_tls::ticket() const {
    auto* copy = impl_->ticket_ ? SSL_SESSION_dup(impl_->ticket_.get()) : nullptr;
    require(copy != nullptr, "HTTP/3 test client cannot retain its resumption ticket");
    return std::shared_ptr<SSL_SESSION>(copy, SSL_SESSION_free);
}

struct http3_test_client::impl final {
    struct stream_state final {
        http3_test_response response_;
        std::string unread_body_{};
        std::optional<http_received_data_credit> unread_credit_;
        std::vector<std::string> datagrams_{};
        bool consume_on_arrival_{false};
        bool ended_{false};
        bool closed_{false};
    };

    static constexpr std::size_t max_stream_output_bytes = 256 * 1024;

    impl(asio::ip::udp::endpoint server, const std::filesystem::path& ca_file, std::string_view server_name, std::chrono::milliseconds timeout, const http3_test_resumption* resumption, bool early_data, bool datagrams) :
        timeout_(timeout),
        server_name_(server_name),
        server_(server),
        socket_(open_udp(io_, server_)),
        local_(socket_.local_endpoint()),
        quic_local_(local_),
        tls_(ca_file, server_name_, resumption, early_data),
        input_(64 * 1024) {
        connection_.emplace(http3_quic_connection::client({
            .transport_ = {
                .configure_crypto_callbacks_ = install_http3_quic_client_crypto_callbacks,
                .owner_callbacks_ = {.get_new_connection_id_ = http3_test_new_connection_id, .handshake_completed_ = handshake_complete, .handshake_confirmed_ = handshake_confirmed},
                .source_connection_id_ = http3_test_random_connection_id(16),
                .destination_connection_id_ = http3_test_random_connection_id(18),
                .initial_path_ = path(),
                .initial_timestamp_ = quic_now(),
                .callback_context_ = this,
            },
            .http3_ = {.settings_ = {.max_stream_output_bytes_ = max_stream_output_bytes, .enable_h3_datagram_ = datagrams}},
        }));
        tls_.bind(*connection_);
        early_attempted_ = early_data && resumption != nullptr && resumption->permits_early_data();
        if (early_attempted_) {
            require(connection_->start_early_http3(resumption->transport_parameters_, resumption->settings_) == http3_quic_status::accepted, "HTTP/3 test client cannot restore early transport settings");
        } else {
            complete_handshake();
        }
    }

    ~impl() {
        if (connection_ && !connection_->closed()) {
            try {
                close();
            } catch (...) {
            }
        }
    }

    void complete_handshake() {
        if (!wait_until([this] {
            return connection_->handshake_completed() && connection_->start_http3() == http3_quic_status::accepted;
        }, timeout_)) {
            const auto verify = tls_.verify_result();
            throw std::runtime_error("HTTP/3 test client handshake failed: " + (verify != X509_V_OK ? std::string(X509_verify_cert_error_string(verify)) : describe_wait_failure()));
        }
        require(tls_.h3_selected(), "HTTP/3 test client: server did not select ALPN h3");
    }

    void close() {
        connection_->close(http3_error_code::no_error);
        flush();
    }

    template <typename fn_type>
    [[nodiscard]] bool wait_until(fn_type&& done, std::chrono::milliseconds wait) {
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

    template <typename fn_type>
    void wait_or_throw(fn_type&& done, const char* what) {
        if (!wait_until(std::forward<fn_type>(done), timeout_)) {
            throw std::runtime_error(std::string(what) + ": " + describe_wait_failure());
        }
    }

    static bool handshake_confirmed(void* ud) noexcept {
        static_cast<impl*>(ud)->handshake_confirmed_ = true;
        return true;
    }

    static bool handshake_complete(void* ud) noexcept {
        auto& self = *static_cast<impl*>(ud);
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
        require(connection_->start_http3() == http3_quic_status::accepted, "HTTP/3 client cannot restart after early rejection");
    }

    [[nodiscard]] http3_quic_path path(const asio::ip::udp::endpoint& local) const noexcept {
        return {.local_ = to_ip_endpoint(local), .remote_ = to_ip_endpoint(server_)};
    }

    [[nodiscard]] http3_quic_path path() const noexcept {
        return path(quic_local_);
    }

    [[nodiscard]] std::string authority() const {
        std::error_code ip_err;
        const auto address = asio::ip::make_address(server_name_.c_str(), ip_err);
        return (!ip_err && address.is_v6() ? "[" + server_name_ + "]" : server_name_) + ":" + std::to_string(server_.port());
    }

    [[nodiscard]] std::string describe_wait_failure() const {
        if (!connection_->closed()) {
            return "timed out (remote=" + server_.address().to_string() + ":" + std::to_string(server_.port()) + ", local=" + local_.address().to_string() + ":" + std::to_string(local_.port()) + ", tx=" + std::to_string(tx_datagrams_) + ", rx=" + std::to_string(rx_datagrams_) + ")";
        }
        if (const auto error = connection_->application_error()) {
            return "connection closed with HTTP/3 error " + std::to_string(static_cast<std::uint64_t>(*error));
        }
        if (const auto error = connection_->transport_error()) {
            return "connection closed with QUIC error " + std::to_string(*error);
        }
        return "connection closed";
    }

    [[nodiscard]] stream_state& tracked_stream(http_stream_id stream_id) {
        const auto found = streams_.find(stream_id);
        if (found == streams_.end()) {
            throw std::invalid_argument("HTTP/3 test client: unknown request stream");
        }
        return found->second;
    }

    [[nodiscard]] static bool response_complete(const stream_state& s) noexcept {
        return s.ended_ || s.closed_;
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
        const auto default_authority = authority();
        const std::string_view request_authority = authority_override.empty() ? std::string_view(default_authority) : authority_override;
        std::vector<http_header_view> fields;
        fields.reserve(headers.size());
        for (const auto& [name, value] : headers) {
            fields.emplace_back(name, value);
        }
        const http_request_head_view head{.method_ = method, .authority_ = std::optional<borrowed_text>(request_authority), .target_ = request_path, .headers_ = fields, .content_ = body.empty() ? http_request_content_plan::none() : http_request_content_plan::known_length(body.size())};
        require(connection_->http3().submit_request_head(stream_id, head) == http_submit_status::accepted, "HTTP/3 test client cannot submit the request head");
        if (!body.empty()) {
            send_payload(stream_id, body, true, false);
        }
        flush();
        return stream_id;
    }

    void send_payload(http_stream_id stream_id, std::string_view bytes, bool finish, bool strict) {
        auto& stream = tracked_stream(stream_id);
        auto& codec = connection_->http3();
        while (!bytes.empty()) {
            const auto submitted = codec.submit_data(stream_id, bytes);
            bytes.remove_prefix(submitted.consumed_bytes_);
            if (submitted.status_ == http_data_submit_status::backpressured && submitted.consumed_bytes_ == 0) {
                wait_or_throw([&] {
                    return codec.unacknowledged_data_bytes(stream_id) < max_stream_output_bytes || response_complete(stream);
                }, "HTTP/3 stream write did not progress");
                if (response_complete(stream)) {
                    require(!strict, "HTTP/3 tunnel closed during write");
                    return;
                }
            } else if (submitted.status_ != http_data_submit_status::complete && submitted.status_ != http_data_submit_status::backpressured) {
                require(!strict, "HTTP/3 stream DATA was not accepted");
                return;
            }
        }
        if (finish && codec.finish_stream(stream_id) != http_finish_status::accepted) {
            require(!strict && response_complete(stream), "HTTP/3 test client cannot finish the stream");
        }
    }

    void pump(std::chrono::steady_clock::time_point deadline) {
        flush();
        wait_udp_readable(io_, clamp_wake(deadline, connection_->expiry()), socket_, migration_socket_ ? &*migration_socket_ : nullptr);
        receive_available(socket_, quic_local_);
        if (migration_socket_) {
            receive_available(*migration_socket_, migration_local_);
        }
        if (!connection_->closed() && quic_now() >= connection_->expiry()) {
            static_cast<void>(connection_->expire_timers(quic_now()));
            drain_events();
        }
        flush();
    }

    void receive_available(asio::ip::udp::socket& socket, asio::ip::udp::endpoint& local) {
        receive_udp_all(socket, input_, [&](std::span<const std::byte> packet) {
            ++rx_datagrams_;
            if (!connection_->closed()) {
                static_cast<void>(connection_->receive_datagram(path(local), NGTCP2_ECN_NOT_ECT, packet, quic_now()));
                apply_early_rejection();
                drain_events();
            }
        });
    }

    void flush() {
        for (;;) {
            std::array<std::byte, max_udp_payload_bytes> output{};
            const auto result = connection_->next_datagram(output, quic_now());
            drain_events();
            if (result.status_ != http3_quic_status::accepted || result.written_bytes_ == 0) {
                return;
            }
            auto* out = &socket_;
            if (migration_socket_) {
                const auto candidate = path(migration_local_);
                if (result.path_.local_ == candidate.local_ && result.path_.remote_ == candidate.remote_) {
                    out = &*migration_socket_;
                }
            }
            send_udp(*out, output.data(), result.written_bytes_, true);
            ++tx_datagrams_;
        }
    }

    void drain_events() {
        while (auto event = connection_->next_event()) {
            apply(*event);
        }
    }

    void apply(http3_event& event) {
        auto find = [this](http_stream_id id) -> stream_state* {
            const auto it = streams_.find(id);
            return it == streams_.end() ? nullptr : &it->second;
        };
        if (const auto* goaway = event.goaway()) {
            goaway_ids_.push_back(goaway->id());
            return;
        }
        if (const auto* dgram = event.datagram()) {
            if (auto* s = find(dgram->stream_id())) {
                s->datagrams_.emplace_back(dgram->text());
            }
        } else if (auto* body = event.data()) {
            if (auto* s = find(body->stream_id())) {
                (s->consume_on_arrival_ ? s->response_.body_ : s->unread_body_).append(body->text());
                if (!s->consume_on_arrival_) {
                    if (auto credit = std::move(*body).take_credit(); credit.valid()) {
                        s->unread_credit_ ? s->unread_credit_->merge(std::move(credit)) : static_cast<void>(s->unread_credit_.emplace(std::move(credit)));
                    }
                }
            }
        } else if (const auto* interim = event.informational_head()) {
            if (auto* s = find(interim->stream_id())) {
                s->response_.interim_statuses_.push_back(interim->head().received_status().value());
            }
        } else if (const auto* head = event.response_head()) {
            if (auto* s = find(head->stream_id())) {
                s->response_.status_ = head->head().status().value();
                s->response_.headers_ = copy_fields(head->head().headers());
            }
        } else if (const auto* end = event.message_end()) {
            if (auto* s = find(end->stream_id())) {
                s->response_.trailers_ = copy_fields(end->trailers());
                s->ended_ = true;
            }
        } else if (const auto* tend = event.tunnel_end()) {
            if (auto* s = find(tend->stream_id())) {
                s->ended_ = true;
            }
        } else if (const auto* act = event.transport_action()) {
            if (act->action() == http3_transport_action::stop_sending && act->origin() == http3_transport_action_origin::peer) {
                if (auto* s = find(act->stream_id())) {
                    s->response_.stop_sending_error_ = act->error();
                }
            }
        } else if (const auto* unproc = event.request_unprocessed()) {
            if (auto* s = find(unproc->stream_id())) {
                s->response_.unprocessed_ = true;
                s->closed_ = true;
            }
        } else if (const auto* closed = event.stream_closed()) {
            if (auto* s = find(closed->stream_id())) {
                s->closed_ = true;
                const auto err = closed->try_http3_error().value_or(http3_error_code::no_error);
                if (!s->response_.reset_error_ && err != http3_error_code::no_error) {
                    s->response_.reset_error_ = err;
                }
            }
        }
    }

    [[nodiscard]] static http3_test_fields copy_fields(const http_header_block& source) {
        http3_test_fields fields;
        fields.reserve(source.size());
        for (const auto& field : source) {
            fields.emplace_back(field.name(), field.value());
        }
        return fields;
    }

    [[nodiscard]] http3_wire_settings peer_settings() {
        wait_or_throw([this] {
            return connection_->http3().peer_settings().has_value();
        }, "HTTP/3 peer SETTINGS did not arrive");
        return *connection_->http3().peer_settings();
    }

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

    std::chrono::milliseconds timeout_;
    std::string server_name_{};
    asio::ip::udp::endpoint server_;
    asio::io_context io_;
    asio::ip::udp::socket socket_;
    asio::ip::udp::endpoint local_;
    asio::ip::udp::endpoint quic_local_;
    std::optional<asio::ip::udp::socket> quic_port_reservation_;
    std::optional<asio::ip::udp::socket> migration_socket_;
    asio::ip::udp::endpoint migration_local_;
    http3_test_client_tls tls_;
    std::optional<http3_quic_connection> connection_;
    std::vector<std::byte> input_{};
    std::map<http_stream_id, stream_state> streams_{};
    std::vector<std::optional<http_stream_id>> goaway_ids_{};
    std::size_t tx_datagrams_{0};
    std::size_t rx_datagrams_{0};
    bool early_attempted_{false};
    bool early_rejected_{false};
    bool early_rejection_pending_{false};
    bool handshake_confirmed_{false};
};

http3_test_client::http3_test_client(asio::ip::udp::endpoint server, const std::filesystem::path& ca_file, std::string_view server_name, std::chrono::milliseconds timeout, const http3_test_resumption* resumption, bool early_data, bool datagrams) :
    impl_(std::make_unique<impl>(server, ca_file, server_name, timeout, resumption, early_data, datagrams)) {}

http3_test_client::~http3_test_client() = default;
void http3_test_client::complete_handshake() {
    impl_->complete_handshake();
}

http3_test_resumption http3_test_client::capture_resumption() {
    impl_->complete_handshake();
    impl_->wait_or_throw([this] {
        return impl_->tls_.has_ticket();
    }, "HTTP/3 TLS ticket did not arrive");
    std::array<std::byte, 512> params{};
    const auto size = impl_->connection_->encode_early_transport_parameters(params);
    require(size.has_value(), "HTTP/3 test client cannot remember QUIC parameters");
    return {impl_->tls_.ticket(), {params.data(), params.data() + *size}, impl_->peer_settings()};
}

bool http3_test_client::resumed() const noexcept {
    return impl_->tls_.resumed();
}
bool http3_test_client::early_data_attempted() const noexcept {
    return impl_->early_attempted_;
}
bool http3_test_client::early_data_accepted() const noexcept {
    return impl_->connection_->handshake_completed() && impl_->tls_.early_data_status() == SSL_EARLY_DATA_ACCEPTED;
}
bool http3_test_client::early_data_rejected() const noexcept {
    return impl_->early_rejected_;
}
http3_test_response http3_test_client::request(std::string_view method, std::string_view path, std::initializer_list<std::pair<std::string_view, std::string_view>> headers, std::string_view body) {
    return impl_->finish_response(impl_->open_request(method, path, headers, body, true));
}
http_stream_id http3_test_client::start_request(std::string_view method, std::string_view path, std::initializer_list<std::pair<std::string_view, std::string_view>> headers, std::string_view body) {
    return impl_->open_request(method, path, headers, body, false);
}

http_stream_id http3_test_client::start_streaming_request(std::string_view method, std::string_view path, std::optional<http_content_length> length) {
    const auto stream_id = impl_->open_stream(false);
    const auto request_authority = impl_->authority();
    const http_request_head_view head{.method_ = method, .authority_ = std::optional<borrowed_text>(request_authority), .target_ = path, .content_ = http_request_content_plan::streaming(length)};
    require(impl_->connection_->http3().submit_request_head(stream_id, head) == http_submit_status::accepted, "HTTP/3 test client cannot submit the streaming request head");
    impl_->flush();
    return stream_id;
}

http_stream_id http3_test_client::start_early_request(std::string_view method, std::string_view path, std::initializer_list<std::pair<std::string_view, std::string_view>> headers, std::string_view authority_override) {
    if (!impl_->early_attempted_ || impl_->connection_->handshake_completed()) {
        throw std::logic_error("HTTP/3 early request requires an uncompleted resumed handshake");
    }
    const auto deadline = std::chrono::steady_clock::now() + impl_->timeout_;
    impl_->flush();
    wait_udp_readable(impl_->io_, deadline, impl_->socket_);
    require(impl_->socket_.available() != 0, "HTTP/3 server Initial did not arrive");
    const auto stream_id = impl_->open_request(method, path, headers, {}, false, authority_override);
    asio::steady_timer pacing(impl_->io_);
    for (;;) {
        http3_stream_output pending;
        const auto result = impl_->connection_->http3().peek_output(max_udp_payload_bytes, pending);
        if (result.status_ == http3_transport_status::would_block) {
            return stream_id;
        }
        require(result.status_ == http3_transport_status::accepted && !impl_->connection_->closed() && std::chrono::steady_clock::now() < deadline, "HTTP/3 early request flight did not drain");
        pacing.expires_at(clamp_wake(deadline, impl_->connection_->expiry()));
        pacing.wait();
        if (quic_now() >= impl_->connection_->expiry()) {
            static_cast<void>(impl_->connection_->expire_timers(quic_now()));
            impl_->drain_events();
        }
        impl_->flush();
    }
}

http_stream_id http3_test_client::start_tunnel(const http_request_head_view& request) {
    if (request.kind() == http_request_head_kind::extended_connect) {
        (void)impl_->peer_settings();
    }
    const auto stream_id = impl_->open_stream(false);
    require(impl_->connection_->http3().submit_request_head(stream_id, request) == http_submit_status::accepted, "HTTP/3 tunnel request was not accepted");
    impl_->flush();
    return stream_id;
}

void http3_test_client::send_stream_data(http_stream_id stream_id, std::span<const std::byte> payload, bool finish) {
    impl_->send_payload(stream_id, {reinterpret_cast<const char*>(payload.data()), payload.size()}, finish, true);
    impl_->flush();
}

void http3_test_client::send_datagram(http_stream_id stream_id, std::span<const std::byte> payload) {
    impl_->wait_or_throw([&] {
        const auto result = impl_->connection_->submit_datagram(stream_id, payload);
        require(result == http3_quic_status::accepted || result == http3_quic_status::would_block, "HTTP/3 DATAGRAM was not accepted");
        return result == http3_quic_status::accepted;
    }, "HTTP/3 DATAGRAM output did not progress");
    impl_->flush();
}

std::string http3_test_client::receive_datagram(http_stream_id stream_id) {
    auto& stream = impl_->tracked_stream(stream_id);
    impl_->wait_or_throw([&] {
        return !stream.datagrams_.empty() || impl::response_complete(stream);
    }, "HTTP/3 DATAGRAM did not arrive");
    require(!stream.datagrams_.empty(), "HTTP/3 tunnel closed before DATAGRAM");
    auto payload = std::move(stream.datagrams_.front());
    stream.datagrams_.erase(stream.datagrams_.begin());
    return payload;
}

http3_wire_settings http3_test_client::peer_settings() {
    return impl_->peer_settings();
}
std::uint16_t http3_test_client::local_port() const {
    return impl_->local_.port();
}

void http3_test_client::rebind() {
    auto replacement = open_udp(impl_->io_, impl_->server_);
    impl_->local_ = replacement.local_endpoint();
    if (!impl_->quic_port_reservation_) {
        impl_->quic_port_reservation_.emplace(std::move(impl_->socket_));
    }
    impl_->socket_ = std::move(replacement);
}

void http3_test_client::migrate() {
    impl_->complete_handshake();
    impl_->wait_or_throw([this] {
        return impl_->handshake_confirmed_;
    }, "HTTP/3 handshake confirmation did not arrive");
    impl_->migration_socket_.emplace(open_udp(impl_->io_, impl_->server_));
    impl_->migration_local_ = impl_->migration_socket_->local_endpoint();
    const auto candidate = impl_->path(impl_->migration_local_);
    http3_quic_result result;
    impl_->wait_or_throw([&] {
        result = impl_->connection_->migrate(candidate, quic_now());
        return result.status_ != http3_quic_status::would_block;
    }, "HTTP/3 client migration connection ID did not arrive");
    if (result.status_ != http3_quic_status::accepted) {
        impl_->migration_socket_.reset();
        throw std::runtime_error("HTTP/3 client migration was not accepted");
    }
    impl_->wait_or_throw([&] {
        const auto current = impl_->connection_->current_path();
        return current.local_ == candidate.local_ && current.remote_ == candidate.remote_;
    }, "HTTP/3 client migration validation did not complete");
    impl_->local_ = impl_->quic_local_ = impl_->migration_local_;
    impl_->socket_ = std::move(*impl_->migration_socket_);
    impl_->migration_socket_.reset();
    impl_->quic_port_reservation_.reset();
    impl_->flush();
}

const http3_test_response& http3_test_client::wait_for_response_head(http_stream_id stream_id) {
    auto& stream = impl_->tracked_stream(stream_id);
    impl_->wait_or_throw([&] {
        return stream.response_.status_ != 0 || impl::response_complete(stream);
    }, "HTTP/3 response head did not arrive");
    return stream.response_;
}

std::optional<std::string> http3_test_client::read_body_chunk(http_stream_id stream_id, std::chrono::milliseconds wait) {
    auto& stream = impl_->tracked_stream(stream_id);
    if (!impl_->wait_until([&] {
        return !stream.unread_body_.empty() || impl::response_complete(stream);
    }, wait) &&
        stream.unread_body_.empty()) {
        throw std::runtime_error("HTTP/3 response body did not progress: " + impl_->describe_wait_failure());
    }
    if (stream.unread_body_.empty()) {
        return std::nullopt;
    }
    auto chunk = std::exchange(stream.unread_body_, {});
    stream.unread_credit_.reset();
    impl_->flush();
    return chunk;
}

http3_test_response http3_test_client::finish_response(http_stream_id stream_id) {
    return impl_->finish_response(stream_id);
}
bool http3_test_client::request_closed(http_stream_id stream_id) {
    return impl::response_complete(impl_->tracked_stream(stream_id));
}
std::size_t http3_test_client::unacknowledged_data_bytes(http_stream_id stream_id) const noexcept {
    return impl_->connection_->http3().unacknowledged_data_bytes(stream_id);
}
void http3_test_client::keep_alive(std::chrono::milliseconds interval) noexcept {
    ngtcp2_conn_set_keep_alive_timeout(impl_->connection_->native(), static_cast<ngtcp2_duration>(std::chrono::duration_cast<std::chrono::nanoseconds>(interval).count()));
}
void http3_test_client::reset_request(http_stream_id stream_id, http3_error_code application_error) {
    static_cast<void>(impl_->tracked_stream(stream_id));
    impl_->streams_.erase(stream_id);
    impl_->connection_->reset_stream(stream_id, application_error);
    impl_->flush();
}
bool http3_test_client::wait_until_fn(function_ref<bool()> done, std::chrono::milliseconds wait) {
    return impl_->wait_until(done, wait);
}
const std::vector<std::optional<http_stream_id>>& http3_test_client::goaway_ids() const noexcept {
    return impl_->goaway_ids_;
}
bool http3_test_client::closed() const noexcept {
    return impl_->connection_->closed();
}
void http3_test_client::close() {
    impl_->close();
}
std::optional<http3_error_code> http3_test_client::application_error() const noexcept {
    return impl_->connection_->application_error();
}
std::optional<std::uint64_t> http3_test_client::transport_error() const noexcept {
    return impl_->connection_->transport_error();
}
bool http3_test_client::after_retry() const noexcept {
    return impl_->connection_->after_retry();
}
const ngtcp2_conn* http3_test_client::native() const noexcept {
    return impl_->connection_->native();
}

struct http3_raw_request_client::impl final {
    impl(asio::ip::udp::endpoint server, const std::filesystem::path& ca_file, std::string_view server_name, std::chrono::milliseconds timeout) :
        timeout_(timeout),
        server_(server),
        socket_(open_udp(io_, server_)),
        local_(socket_.local_endpoint()),
        tls_(ca_file, server_name) {
        ngtcp2_callbacks cb{};
        install_http3_quic_client_crypto_callbacks(cb);
        cb.get_new_connection_id2 = raw_new_connection_id;
        cb.handshake_completed = [](ngtcp2_conn*, void* ud) noexcept {
            self(ud).handshake_completed_ = true;
            return 0;
        };
        cb.recv_stream_data = [](ngtcp2_conn* conn, std::uint32_t flags, std::int64_t id, std::uint64_t, const std::uint8_t* bytes, std::size_t size, void* ud, void*) noexcept {
            auto& c = self(ud);
            if (c.http3_ == nullptr || nghttp3_conn_read_stream2(c.http3_.get(), id, bytes, size, (flags & NGTCP2_STREAM_DATA_FLAG_FIN) != 0, ngtcp2_conn_get_timestamp(conn)) < 0) {
                return NGTCP2_ERR_CALLBACK_FAILURE;
            }
            ngtcp2_conn_extend_max_stream_offset(conn, id, size);
            ngtcp2_conn_extend_max_offset(conn, size);
            return 0;
        };
        cb.acked_stream_data_offset = [](ngtcp2_conn*, std::int64_t id, std::uint64_t, std::uint64_t size, void* ud, void*) noexcept {
            auto& c = self(ud);
            if (id == c.stream_id_) {
                c.acknowledged_bytes_ += static_cast<std::size_t>(size);
            }
            return c.http3_ == nullptr || nghttp3_conn_add_ack_offset(c.http3_.get(), id, size) == 0 ? 0 : NGTCP2_ERR_CALLBACK_FAILURE;
        };
        cb.stream_close2 = close_stream;
        cb.stream_reset = [](ngtcp2_conn*, std::int64_t id, std::uint64_t, std::uint64_t err, void* ud, void*) noexcept {
            auto& c = self(ud);
            if (id == c.stream_id_ && !c.response_.reset_error_) {
                c.response_.reset_error_ = static_cast<http3_error_code>(err);
            }
            return c.http3_ == nullptr || nghttp3_conn_shutdown_stream_read(c.http3_.get(), id) == 0 ? 0 : NGTCP2_ERR_CALLBACK_FAILURE;
        };
        cb.extend_max_stream_data = [](ngtcp2_conn*, std::int64_t id, std::uint64_t, void* ud, void*) noexcept {
            auto& c = self(ud);
            return c.http3_ == nullptr || nghttp3_conn_unblock_stream(c.http3_.get(), id) == 0 ? 0 : NGTCP2_ERR_CALLBACK_FAILURE;
        };
        ngtcp2_settings settings;
        ngtcp2_settings_default(&settings);
        settings.initial_ts = quic_now();
        settings.max_tx_udp_payload_size = max_udp_payload_bytes;
        ngtcp2_transport_params params;
        ngtcp2_transport_params_default(&params);
        params.initial_max_data = 16 * 1024 * 1024;
        params.initial_max_stream_data_bidi_local = params.initial_max_stream_data_uni = 1024 * 1024;
        params.initial_max_streams_uni = 16;
        params.max_idle_timeout = 30 * NGTCP2_SECONDS;
        const auto scid = raw_random_cid(16);
        const auto dcid = raw_random_cid(18);
        const auto initial_path = path();
        ngtcp2_conn* conn = nullptr;
        require(ngtcp2_conn_client_new(&conn, &dcid, &scid, &initial_path, NGTCP2_PROTO_VER_V1, &cb, &settings, &params, nullptr, this) == 0, "HTTP/3 raw client cannot create its QUIC connection");
        connection_.reset(conn);
        tls_.impl_->bind_raw([](ngtcp2_crypto_conn_ref* ref) noexcept {
            return self(ref->user_data).connection_.get();
        }, this, connection_.get());
        wait_or_throw([this] {
            return handshake_completed_ && start_http3();
        }, "HTTP/3 raw client handshake failed");
    }

    [[nodiscard]] static impl& self(void* ud) noexcept {
        return *static_cast<impl*>(ud);
    }

    static nghttp3_ssize provide_no_content(nghttp3_conn*, std::int64_t, nghttp3_vec*, std::size_t, std::uint32_t*, void*, void*) noexcept {
        return NGHTTP3_ERR_WOULDBLOCK;
    }

    static nghttp3_ssize provide_content(nghttp3_conn*, std::int64_t, nghttp3_vec* vecs, std::size_t count, std::uint32_t* flags, void* ud, void*) noexcept {
        auto& c = self(ud);
        const auto rem = c.content_.size() - c.content_offset_;
        if (rem != 0 && count == 0) {
            return 0;
        }
        *flags |= NGHTTP3_DATA_FLAG_EOF;
        if (rem == 0) {
            return 0;
        }
        vecs[0] = {.base = reinterpret_cast<std::uint8_t*>(c.content_.data() + c.content_offset_), .len = rem};
        c.content_offset_ = c.content_.size();
        return 1;
    }

    void submit(std::initializer_list<std::pair<std::string_view, std::string_view>> fields, const nghttp3_data_reader* reader) {
        wait_or_throw([this] {
            return settings_received_;
        }, "HTTP/3 raw client did not receive SETTINGS");
        std::int64_t id = -1;
        wait_or_throw([&] {
            return ngtcp2_conn_open_bidi_stream(connection_.get(), &id, nullptr) == 0;
        }, "HTTP/3 raw client cannot open a request stream");
        std::vector<nghttp3_nv> native;
        native.reserve(fields.size());
        for (const auto& [name, value] : fields) {
            native.push_back({reinterpret_cast<std::uint8_t*>(const_cast<char*>(name.data())), reinterpret_cast<std::uint8_t*>(const_cast<char*>(value.data())), name.size(), value.size(), NGHTTP3_NV_FLAG_NONE});
        }
        stream_id_ = id;
        response_ = {};
        complete_ = false;
        acknowledged_bytes_ = 0;
        require(nghttp3_conn_submit_request(http3_.get(), id, native.data(), native.size(), reader, nullptr) == 0, "HTTP/3 raw client cannot submit the field section");
    }

    [[nodiscard]] ngtcp2_path path() noexcept {
        return {{reinterpret_cast<ngtcp2_sockaddr*>(local_.data()), static_cast<ngtcp2_socklen>(local_.size())}, {reinterpret_cast<ngtcp2_sockaddr*>(server_.data()), static_cast<ngtcp2_socklen>(server_.size())}, nullptr};
    }

    [[nodiscard]] bool start_http3() {
        if (http3_ != nullptr) {
            return true;
        }
        if (ngtcp2_conn_get_streams_uni_left2(connection_.get()) < 3) {
            return false;
        }
        nghttp3_callbacks cb{};
        cb.recv_header = cb.recv_trailer = receive_header;
        cb.recv_data = [](nghttp3_conn*, std::int64_t id, const std::uint8_t* bytes, std::size_t size, void* ud, void*) noexcept {
            auto& c = self(ud);
            if (id == c.stream_id_ && size != 0) {
                try {
                    c.response_.body_.append(reinterpret_cast<const char*>(bytes), size);
                } catch (...) {
                    c.callback_failure_ = std::current_exception();
                    return NGHTTP3_ERR_CALLBACK_FAILURE;
                }
            }
            return 0;
        };
        cb.end_stream = [](nghttp3_conn*, std::int64_t id, void* ud, void*) noexcept {
            auto& c = self(ud);
            c.complete_ = c.complete_ || id == c.stream_id_;
            return 0;
        };
        cb.stop_sending = [](nghttp3_conn*, std::int64_t id, std::uint64_t err, void* ud, void*) noexcept {
            (void)ngtcp2_conn_shutdown_stream_read(self(ud).connection_.get(), 0, id, err);
            return 0;
        };
        cb.reset_stream = [](nghttp3_conn*, std::int64_t id, std::uint64_t err, void* ud, void*) noexcept {
            (void)ngtcp2_conn_shutdown_stream_write(self(ud).connection_.get(), 0, id, err);
            return 0;
        };
        cb.recv_settings2 = [](nghttp3_conn*, const nghttp3_proto_settings*, void* ud) noexcept {
            self(ud).settings_received_ = true;
            return 0;
        };
        nghttp3_settings settings;
        nghttp3_settings_default(&settings);
        nghttp3_conn* http3 = nullptr;
        require(nghttp3_conn_client_new(&http3, &cb, &settings, nullptr, this) == 0, "HTTP/3 raw client cannot create its HTTP/3 connection");
        http3_.reset(http3);
        std::array<std::int64_t, 3> streams{};
        for (auto& id : streams) {
            require(ngtcp2_conn_open_uni_stream(connection_.get(), &id, nullptr) == 0, "HTTP/3 raw client cannot open its control streams");
        }
        require(nghttp3_conn_bind_control_stream(http3_.get(), streams[0]) == 0 && nghttp3_conn_bind_qpack_streams(http3_.get(), streams[1], streams[2]) == 0, "HTTP/3 raw client cannot bind its control streams");
        return true;
    }

    static int receive_header(nghttp3_conn*, std::int64_t id, std::int32_t, nghttp3_rcbuf* name, nghttp3_rcbuf* value, std::uint8_t, void* ud, void*) noexcept {
        auto& c = self(ud);
        if (id != c.stream_id_) {
            return 0;
        }
        const auto nb = nghttp3_rcbuf_get_buf(name);
        const auto vb = nghttp3_rcbuf_get_buf(value);
        const std::string_view nv(reinterpret_cast<const char*>(nb.base), nb.len);
        const std::string_view vv(reinterpret_cast<const char*>(vb.base), vb.len);
        try {
            if (nv == ":status") {
                c.response_.status_ = 0;
                for (const char digit : vv) {
                    c.response_.status_ = c.response_.status_ * 10 + (digit - '0');
                }
                if (c.response_.status_ < 200) {
                    c.response_.interim_statuses_.push_back(std::exchange(c.response_.status_, 0));
                }
            } else if (c.response_.status_ != 0) {
                c.response_.headers_.emplace_back(nv, vv);
            }
        } catch (...) {
            c.callback_failure_ = std::current_exception();
            return NGHTTP3_ERR_CALLBACK_FAILURE;
        }
        return 0;
    }

    static int close_stream(ngtcp2_conn*, std::uint32_t flags, std::int64_t id, std::uint64_t rx_err, std::uint64_t tx_err, void* ud, void*) noexcept {
        auto& c = self(ud);
        if (id == c.stream_id_) {
            if ((flags & NGTCP2_STREAM_CLOSE2_FLAG_RX_APP_ERROR_CODE_SET) != 0 && rx_err != NGHTTP3_H3_NO_ERROR && !c.response_.reset_error_) {
                c.response_.reset_error_ = static_cast<http3_error_code>(rx_err);
            }
            c.complete_ = true;
        }
        if (c.http3_ == nullptr) {
            return 0;
        }
        const std::uint32_t nf = ((flags & NGTCP2_STREAM_CLOSE2_FLAG_RX_APP_ERROR_CODE_SET) != 0 ? NGHTTP3_STREAM_CLOSE_FLAG_RX_APP_ERROR_CODE_SET : 0U) | ((flags & NGTCP2_STREAM_CLOSE2_FLAG_TX_APP_ERROR_CODE_SET) != 0 ? NGHTTP3_STREAM_CLOSE_FLAG_TX_APP_ERROR_CODE_SET : 0U);
        const int r = nghttp3_conn_close_stream2(c.http3_.get(), nf, id, rx_err, tx_err);
        return r == 0 || r == NGHTTP3_ERR_STREAM_NOT_FOUND ? 0 : NGTCP2_ERR_CALLBACK_FAILURE;
    }

    template <typename fn_type>
    [[nodiscard]] bool wait_until(fn_type&& done) {
        const auto deadline = std::chrono::steady_clock::now() + timeout_;
        for (;;) {
            if (done()) {
                return true;
            }
            if (failed_ || std::chrono::steady_clock::now() >= deadline) {
                return false;
            }
            flush();
            wait_udp_readable(io_, clamp_wake(deadline, ngtcp2_conn_get_expiry(connection_.get())), socket_);
            receive_udp_all(socket_, input_, [this](std::span<const std::byte> packet) {
                if (failed_) {
                    return;
                }
                const auto p = path();
                const ngtcp2_pkt_info info{};
                failed_ = ngtcp2_conn_read_pkt(connection_.get(), &p, &info, reinterpret_cast<const std::uint8_t*>(packet.data()), packet.size(), quic_now()) != 0;
                if (callback_failure_) {
                    std::rethrow_exception(callback_failure_);
                }
            });
            if (!failed_ && quic_now() >= ngtcp2_conn_get_expiry(connection_.get())) {
                failed_ = ngtcp2_conn_handle_expiry(connection_.get(), quic_now()) != 0;
            }
            flush();
        }
    }

    template <typename fn_type>
    void wait_or_throw(fn_type&& done, const char* what) {
        require(wait_until(std::forward<fn_type>(done)), what);
    }

    void flush() {
        while (!failed_) {
            std::array<nghttp3_vec, 16> vecs{};
            std::int64_t id = -1;
            int fin = 0;
            const nghttp3_ssize count = http3_ != nullptr ? nghttp3_conn_writev_stream(http3_.get(), &id, &fin, vecs.data(), vecs.size()) : 0;
            if (count < 0) {
                failed_ = true;
                return;
            }
            const std::uint32_t flags = NGTCP2_WRITE_STREAM_FLAG_MORE | (fin != 0 ? NGTCP2_WRITE_STREAM_FLAG_FIN : 0U);
            ngtcp2_path_storage storage;
            ngtcp2_path_storage_zero(&storage);
            ngtcp2_pkt_info info{};
            ngtcp2_ssize written = -1;
            std::array<ngtcp2_vec, 16> tvecs;
            const auto vc = static_cast<std::size_t>(count);
            for (std::size_t i = 0; i < vc; ++i) {
                tvecs[i] = {vecs[i].base, vecs[i].len};
            }
            const auto size = ngtcp2_conn_writev_stream(connection_.get(), &storage.path, &info, reinterpret_cast<std::uint8_t*>(output_.data()), output_.size(), &written, flags, id, tvecs.data(), vc, quic_now());
            if (size < 0) {
                if (size == NGTCP2_ERR_STREAM_DATA_BLOCKED) {
                    nghttp3_conn_block_stream(http3_.get(), id);
                    continue;
                }
                if (size == NGTCP2_ERR_STREAM_SHUT_WR) {
                    nghttp3_conn_shutdown_stream_write(http3_.get(), id);
                    continue;
                }
                if (size == NGTCP2_ERR_WRITE_MORE && nghttp3_conn_add_write_offset(http3_.get(), id, static_cast<std::size_t>(written)) == 0) {
                    continue;
                }
                failed_ = true;
                return;
            }
            if (written >= 0 && nghttp3_conn_add_write_offset(http3_.get(), id, static_cast<std::size_t>(written)) != 0) {
                failed_ = true;
                return;
            }
            if (size == 0) {
                return;
            }
            send_udp(socket_, output_.data(), static_cast<std::size_t>(size), false);
        }
    }

    std::chrono::milliseconds timeout_;
    asio::ip::udp::endpoint server_;
    asio::io_context io_;
    asio::ip::udp::socket socket_;
    asio::ip::udp::endpoint local_;
    http3_test_client_tls tls_;
    std::exception_ptr callback_failure_;
    std::array<std::byte, max_udp_payload_bytes> output_{};
    std::vector<std::byte> input_ = std::vector<std::byte>(64 * 1024);
    http3_test_response response_;
    std::int64_t stream_id_{-1};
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

http3_raw_request_client::http3_raw_request_client(asio::ip::udp::endpoint server, const std::filesystem::path& ca_file, std::string_view server_name, std::chrono::milliseconds timeout) :
    impl_(std::make_unique<impl>(server, ca_file, server_name, timeout)) {}

http3_raw_request_client::~http3_raw_request_client() = default;

http3_test_response http3_raw_request_client::request(std::initializer_list<std::pair<std::string_view, std::string_view>> fields, bool end_stream) {
    const nghttp3_data_reader open_send_half{.read_data = impl::provide_no_content};
    impl_->submit(fields, end_stream ? nullptr : &open_send_half);
    return finish_response();
}

void http3_raw_request_client::start_request(std::initializer_list<std::pair<std::string_view, std::string_view>> fields, std::string content) {
    impl_->content_ = std::move(content);
    impl_->content_offset_ = 0;
    const nghttp3_data_reader content_reader{.read_data = impl::provide_content};
    impl_->submit(fields, &content_reader);
}

http3_test_response http3_raw_request_client::finish_response() {
    impl_->wait_or_throw([this] {
        return impl_->complete_;
    }, "HTTP/3 raw response did not complete");
    impl_->stream_id_ = -1;
    return std::move(impl_->response_);
}

bool http3_raw_request_client::wait_until_fn(function_ref<bool()> done) {
    return impl_->wait_until(done);
}
std::size_t http3_raw_request_client::acknowledged_bytes() const noexcept {
    return impl_->acknowledged_bytes_;
}
bool http3_raw_request_client::response_head_received() const noexcept {
    return impl_->response_.status_ != 0;
}
const std::optional<http3_error_code>& http3_raw_request_client::reset_error() const noexcept {
    return impl_->response_.reset_error_;
}
bool http3_raw_request_client::closed() const noexcept {
    return impl_->failed_;
}
const ngtcp2_conn* http3_raw_request_client::native() const noexcept {
    return impl_->connection_.get();
}

}  // namespace ruvia::test
