#include "http_server_fixture.h"

#if defined(_WIN32)
#include <cwchar>
#include <windows.h>
#endif

#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <variant>

#include <asio/buffer.hpp>
#include <asio/error.hpp>
#include <asio/write.hpp>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

namespace ruvia::test {

#if defined(_WIN32)
void tcp_port_reservation::close_lease::operator()(void* descriptor) const noexcept {
    ::CloseHandle(descriptor);
}

void udp_port_reservation::close_lease::operator()(void* descriptor) const noexcept {
    ::CloseHandle(descriptor);
}
#elif defined(__APPLE__)
void tcp_port_reservation::close_lease::operator()(std::filesystem::path* path) const noexcept {
    std::error_code ignored;
    std::filesystem::remove(*path, ignored);
    delete path;
}
#endif

tcp_port_reservation::tcp_port_reservation(asio::io_context& io) :
    socket_(io) {
    socket_.open(asio::ip::tcp::v4());
#if defined(_WIN32)
    for (;;) {
        socket_.bind({asio::ip::address_v4::loopback(), 0});
        const auto selected = socket_.local_endpoint();
        std::array<wchar_t, 64> name{};
        std::swprintf(name.data(), name.size(), L"Global\\Ruvia.Test.TcpPort.%u", static_cast<unsigned>(selected.port()));
        ::SetLastError(ERROR_SUCCESS);
        port_lease candidate(::CreateEventW(nullptr, TRUE, FALSE, name.data()));
        const auto error = ::GetLastError();
        if (!candidate) {
            throw std::system_error(static_cast<int>(error), asio::system_category(), "failed to reserve TCP test port lease");
        }
        socket_.close();
        if (error == ERROR_ALREADY_EXISTS) {
            socket_.open(asio::ip::tcp::v4());
            continue;
        }
        lease_ = std::move(candidate);
        endpoint_ = selected;
        break;
    }
#elif defined(__APPLE__)
    // Darwin drops SYNs for a bound, non-listening socket. Coordinate test
    // processes without holding a socket on either loopback address.
    const std::filesystem::path root(RUVIA_TEST_TEMP_ROOT);
    std::filesystem::create_directories(root);
    for (;;) {
        socket_.bind({asio::ip::address_v4::loopback(), 0});
        endpoint_ = socket_.local_endpoint();
        auto path = std::make_unique<std::filesystem::path>(root / ("tcp-" + std::to_string(endpoint_.port())));
        if (std::filesystem::create_directory(*path)) {
            lease_.reset(path.release());
            socket_.close();
            break;
        }
        socket_.close();
        socket_.open(asio::ip::tcp::v4());
    }
#else
#if defined(SO_REUSEPORT)
    static std::mutex selection_mutex;
    std::lock_guard selection_lock(selection_mutex);
    for (;;) {
        asio::ip::tcp::acceptor probe(io);
        probe.open(asio::ip::tcp::v4());
        probe.bind({asio::ip::address_v4::loopback(), 0});
        const auto selected = probe.local_endpoint();
        probe.close();
        socket_.close();
        socket_.open(asio::ip::tcp::v4());
        socket_.set_option(asio::socket_base::reuse_address(true));
        const int enabled = 1;
        if (::setsockopt(socket_.native_handle(), SOL_SOCKET, SO_REUSEPORT, &enabled, sizeof(enabled)) != 0) {
            throw std::system_error(errno, asio::system_category(), "failed to share reserved TCP test port");
        }
        asio::error_code bind_error;
        socket_.bind(selected, bind_error);
        if (!bind_error) {
            endpoint_ = selected;
            break;
        }
        if (bind_error != asio::error::address_in_use) {
            throw std::system_error(bind_error, "failed to bind reserved TCP test port");
        }
    }
#else
    throw std::system_error(asio::error::operation_not_supported, "TCP test reservations require SO_REUSEPORT");
#endif
#endif
}

#if !defined(_WIN32) && defined(SO_REUSEPORT)
namespace {

std::mutex& udp_reservation_mutex() noexcept {
    static std::mutex mutex;
    return mutex;
}

}  // namespace
#endif

udp_port_reservation::udp_port_reservation(asio::io_context& io, std::nullptr_t) :
    socket_(io) {}

udp_port_reservation::udp_port_reservation(asio::io_context& io) :
    socket_(io) {
    socket_.open(asio::ip::udp::v4());
#if defined(_WIN32)
    for (;;) {
        socket_.bind({asio::ip::address_v4::loopback(), 0});
        const auto selected = socket_.local_endpoint();
        std::array<wchar_t, 64> name{};
        std::swprintf(name.data(), name.size(), L"Global\\Ruvia.Test.UdpPort.%u", static_cast<unsigned>(selected.port()));
        ::SetLastError(ERROR_SUCCESS);
        port_lease candidate(::CreateEventW(nullptr, TRUE, FALSE, name.data()));
        const auto error = ::GetLastError();
        if (!candidate) {
            throw std::system_error(static_cast<int>(error), asio::system_category(), "failed to reserve UDP test port lease");
        }
        socket_.close();
        if (error == ERROR_ALREADY_EXISTS) {
            socket_.open(asio::ip::udp::v4());
            continue;
        }
        lease_ = std::move(candidate);
        endpoint_ = selected;
        break;
    }
#else
#if defined(SO_REUSEPORT)
    std::lock_guard selection_lock(udp_reservation_mutex());
    for (;;) {
        asio::ip::udp::socket probe(io);
        probe.open(asio::ip::udp::v4());
        probe.bind({asio::ip::address_v4::any(), 0});
        const auto selected = probe.local_endpoint();
        probe.close();
        socket_.close();
        socket_.open(asio::ip::udp::v4());
        socket_.set_option(asio::socket_base::reuse_address(true));
        const int enabled = 1;
        if (::setsockopt(socket_.native_handle(), SOL_SOCKET, SO_REUSEPORT, &enabled, sizeof(enabled)) != 0) {
            throw std::system_error(errno, asio::system_category(), "failed to share reserved UDP test port");
        }
        asio::error_code bind_error;
        socket_.bind(selected, bind_error);
        if (!bind_error) {
            endpoint_ = {asio::ip::address_v4::loopback(), selected.port()};
            break;
        }
        if (bind_error != asio::error::address_in_use) {
            throw std::system_error(bind_error, "failed to bind reserved UDP test port");
        }
    }
#else
    throw std::system_error(asio::error::operation_not_supported, "UDP test reservations require SO_REUSEPORT");
#endif
#endif
}

std::optional<udp_port_reservation> udp_port_reservation::try_reserve(asio::io_context& io, std::uint16_t port) {
    udp_port_reservation reservation(io, nullptr);
#if defined(_WIN32)
    asio::error_code bind_error;
    reservation.socket_.open(asio::ip::udp::v4(), bind_error);
    if (!bind_error) {
        reservation.socket_.bind({asio::ip::address_v4::loopback(), port}, bind_error);
    }
    asio::error_code close_error;
    reservation.socket_.close(close_error);
    if (bind_error) {
        return std::nullopt;
    }
    std::array<wchar_t, 64> name{};
    std::swprintf(name.data(), name.size(), L"Global\\Ruvia.Test.UdpPort.%u", static_cast<unsigned>(port));
    ::SetLastError(ERROR_SUCCESS);
    port_lease candidate(::CreateEventW(nullptr, TRUE, FALSE, name.data()));
    const auto error = ::GetLastError();
    if (!candidate) {
        throw std::system_error(static_cast<int>(error), asio::system_category(), "failed to reserve UDP test port lease");
    }
    if (error == ERROR_ALREADY_EXISTS) {
        return std::nullopt;
    }
    reservation.lease_ = std::move(candidate);
    reservation.endpoint_ = {asio::ip::address_v4::loopback(), port};
    return reservation;
#else
#if defined(SO_REUSEPORT)
    std::lock_guard selection_lock(udp_reservation_mutex());
    asio::error_code bind_error;
    asio::ip::udp::socket probe(io);
    probe.open(asio::ip::udp::v4(), bind_error);
    if (!bind_error) {
        probe.bind({asio::ip::address_v4::any(), port}, bind_error);
    }
    asio::error_code close_error;
    probe.close(close_error);
    if (bind_error) {
        return std::nullopt;
    }
    reservation.socket_.open(asio::ip::udp::v4(), bind_error);
    if (!bind_error) {
        reservation.socket_.set_option(asio::socket_base::reuse_address(true), bind_error);
    }
    if (!bind_error) {
        const int enabled = 1;
        if (::setsockopt(reservation.socket_.native_handle(), SOL_SOCKET, SO_REUSEPORT, &enabled, sizeof(enabled)) != 0) {
            throw std::system_error(errno, asio::system_category(), "failed to share reserved UDP test port");
        }
        reservation.socket_.bind({asio::ip::address_v4::any(), port}, bind_error);
    }
    if (bind_error) {
        reservation.socket_.close(close_error);
        return std::nullopt;
    }
    reservation.endpoint_ = {asio::ip::address_v4::loopback(), port};
    return reservation;
#else
    (void)io;
    (void)port;
    throw std::system_error(asio::error::operation_not_supported, "UDP test reservations require SO_REUSEPORT");
#endif
#endif
}

int sign_tls_certificate(X509* certificate, EVP_PKEY* key) {
    const auto context_value = std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)>(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    if (!context_value || EVP_DigestSignInit_ex(context_value.get(), nullptr, "SHA256", nullptr, nullptr, key, nullptr) != 1) {
        return 0;
    }
    return X509_sign_ctx(certificate, context_value.get());
}

int write_tls_private_key(BIO* output, const EVP_PKEY* key, std::string_view password, bool encrypted) {
    if (password.size() > static_cast<std::size_t>((std::numeric_limits<int>::max)())) {
        return 0;
    }
    const auto cipher = std::unique_ptr<EVP_CIPHER, decltype(&EVP_CIPHER_free)>(encrypted ? EVP_CIPHER_fetch(nullptr, "AES-256-CBC", nullptr) : nullptr, EVP_CIPHER_free);
    if (encrypted && !cipher) {
        return 0;
    }
    const auto* bytes_value = reinterpret_cast<const unsigned char*>(password.empty() ? "" : password.data());
    return PEM_write_bio_PrivateKey_ex(output, key, cipher.get(), encrypted ? bytes_value : nullptr, static_cast<int>(password.size()), nullptr, nullptr, nullptr, nullptr);
}

tls_identity::tls_identity(const char* name) :
    tls_identity(name, std::string("DNS:") + name) {}

tls_identity::tls_identity(const char* common_name, std::string_view subject_alt_name, bool elliptic_curve) :
    context_(asio::ssl::context::tls_server) {
    std::filesystem::permissions(directory_.path(), std::filesystem::perms::owner_all);
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(elliptic_curve ? EVP_PKEY_Q_keygen(nullptr, nullptr, "EC", "prime256v1") : EVP_PKEY_Q_keygen(nullptr, nullptr, "RSA", std::size_t{2048}), EVP_PKEY_free);
    std::unique_ptr<X509, decltype(&X509_free)> certificate(X509_new_ex(nullptr, nullptr), X509_free);
    if (!key || !certificate || X509_set_version(certificate.get(), 2) != 1 || ASN1_INTEGER_set(X509_get_serialNumber(certificate.get()), 1) != 1 || !X509_gmtime_adj(X509_getm_notBefore(certificate.get()), -60) || !X509_gmtime_adj(X509_getm_notAfter(certificate.get()), 86400) || X509_set_pubkey(certificate.get(), key.get()) != 1) {
        throw std::runtime_error("cannot generate TLS test identity");
    }
    const auto subject = std::unique_ptr<X509_NAME, decltype(&X509_NAME_free)>(X509_NAME_new(), X509_NAME_free);
    if (!subject || X509_NAME_add_entry_by_txt(subject.get(), "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>(common_name), -1, -1, 0) != 1 || X509_set_subject_name(certificate.get(), subject.get()) != 1 || X509_set_issuer_name(certificate.get(), subject.get()) != 1) {
        throw std::runtime_error("cannot name TLS test identity");
    }
    if (!subject_alt_name.empty()) {
        X509V3_CTX extension_context{};
        X509V3_set_ctx(&extension_context, certificate.get(), certificate.get(), nullptr, nullptr, 0);
        std::unique_ptr<X509_EXTENSION, decltype(&X509_EXTENSION_free)> extension(X509V3_EXT_nconf_nid(nullptr, &extension_context, NID_subject_alt_name, std::string(subject_alt_name).c_str()), X509_EXTENSION_free);
        if (!extension || X509_add_ext(certificate.get(), extension.get(), -1) != 1) {
            throw std::runtime_error("cannot name TLS test identity");
        }
    }
    if (ruvia::test::sign_tls_certificate(certificate.get(), key.get()) <= 0 || SSL_CTX_use_certificate(context_.native_handle(), certificate.get()) != 1 || SSL_CTX_use_PrivateKey(context_.native_handle(), key.get()) != 1) {
        throw std::runtime_error("cannot sign TLS test identity");
    }
    ca_file_ = directory_.path() / "ca.pem";
    std::unique_ptr<BIO, decltype(&BIO_free)> output(BIO_new_file(ca_file_.string().c_str(), "w"), BIO_free);
    if (!output || PEM_write_bio_X509(output.get(), certificate.get()) != 1) {
        throw std::runtime_error("cannot write TLS test certificate");
    }
    private_key_file_ = directory_.path() / "key.pem";
    std::unique_ptr<BIO, decltype(&BIO_free)> private_key_output(BIO_new_file(private_key_file_.string().c_str(), "w"), BIO_free);
    if (!private_key_output || write_tls_private_key(private_key_output.get(), key.get()) != 1) {
        throw std::runtime_error("cannot write TLS test private key");
    }
}

app_run::app_run(application& app) :
    app_(app),
    thread_([this] {
        try {
            app_.run();
        } catch (...) {
            std::lock_guard lock(mutex_);
            failure_ = std::current_exception();
        }
        exited_.store(true, std::memory_order_release);
    }) {}

app_run::~app_run() {
    if (thread_.joinable()) {
        if (!exited_.load(std::memory_order_acquire)) {
            app_.request_stop();
        }
        thread_.join();
    }
}

void app_run::join() {
    if (thread_.joinable()) {
        thread_.join();
    }
    if (const auto error = failure()) {
        std::rethrow_exception(error);
    }
}

std::exception_ptr app_run::failure() const {
    std::lock_guard lock(mutex_);
    return failure_;
}

std::string exchange(asio::io_context& io, const asio::ip::tcp::endpoint& endpoint, std::string_view request) {
    asio::ip::tcp::socket socket(io);
    socket.connect(endpoint);
    asio::write(socket, asio::buffer(request));
    return read_to_end(socket);
}

class http_server_fixture::server_runtime final {
public:
    server_runtime(const server_config& config, const application_worker_config& workers) :
        reservation_(io_),
        endpoint_(reservation_.endpoint()),
        startup_(std::make_shared<startup_state>()) {
        app().set_workers(workers).set_server_config(config).append_listener({.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = endpoint_.port()}}).add_start_hook([startup = std::weak_ptr<startup_state>(startup_)] {
            if (auto state = startup.lock()) {
                state->ready_.set_value();
            }
        });
        auto ready = startup_->ready_.get_future();
        runner_ = std::make_unique<app_run>(app());
        wait_until([&] {
            return ready.wait_for(std::chrono::seconds(0)) == std::future_status::ready || runner_->failure() != nullptr;
        }, std::chrono::seconds(5));
        rethrow_failure();
        ready.get();
    }

    [[nodiscard]] const asio::ip::tcp::endpoint& endpoint() const noexcept {
        return endpoint_;
    }

    void finish_case() {
        wait_until([&] {
            rethrow_failure();
            return app().stats().active_connections_ == 0;
        }, std::chrono::seconds(5));
    }

private:
    struct startup_state final {
        std::promise<void> ready_;
    };

    void rethrow_failure() {
        if (const auto failure = runner_->failure()) {
            std::rethrow_exception(failure);
        }
    }

    asio::io_context io_;
    tcp_port_reservation reservation_;
    asio::ip::tcp::endpoint endpoint_;
    std::shared_ptr<startup_state> startup_;
    std::unique_ptr<app_run> runner_;
};

http_server_fixture::http_server_fixture(server_config config, application_worker_config workers) :
    runtime_(shared_runtime(config, workers)) {}

const asio::ip::tcp::endpoint& http_server_fixture::endpoint() const noexcept {
    return runtime_.endpoint();
}

void http_server_fixture::finish() {
    runtime_.finish_case();
}

http_server_fixture::server_runtime& http_server_fixture::shared_runtime(const server_config& config, const application_worker_config& workers) {
    static server_runtime runtime(config, workers);
    return runtime;
}

namespace {

[[nodiscard]] worker_pool_options normalize_standalone_workers(worker_pool_options options) {
    if (options.worker_count_ == 0) {
        options.worker_count_ = 1;
    }
    return options;
}

task<void> start_standalone_server(worker_ref worker, standalone_server_runner::router_setup& setup_router, standalone_server_options& options, listen_config listener, std::unique_ptr<router>& router_out, std::unique_ptr<http_server>& server_out) {
    router_out = std::make_unique<router>(worker);
    if (setup_router) {
        setup_router(*router_out);
    }
    router_out->freeze();
    options.callbacks_.request_stream_ = [r = router_out.get()](request_stream& stream) {
        return r->dispatch(stream);
    };
    server_out = std::make_unique<http_server>(worker, std::move(options.callbacks_), std::move(options.server_));
    if (options.trusted_proxies_) {
        server_out->set_trusted_proxies(std::move(*options.trusted_proxies_));
    }
    server_out->append_listener(std::move(listener));
    co_await server_out->start();
}

task<void> shutdown_standalone_server(std::unique_ptr<http_server>& server, std::unique_ptr<router>& router_value) {
    if (server) {
        co_await server->shutdown();
        server.reset();
    }
    router_value.reset();
}

}  // namespace

standalone_server_runner::standalone_server_runner(router_setup setup_router, standalone_server_options options) :
    pool_(normalize_standalone_workers(std::move(options.workers_))) {
    listen_config listener;
    if (options.listener_) {
        listener = std::move(*options.listener_);
        const auto port = std::visit([](auto& service) {
            if constexpr (requires { service.http_port_; }) {
                service.https_.dispatch_ = http_dispatch::request_stream;
                return service.http_port_;
            } else {
                if constexpr (requires { service.dispatch_; }) {
                    service.dispatch_ = http_dispatch::request_stream;
                }
                return service.port_;
            }
        }, listener.service_);
        endpoint_ = {asio::ip::address_v4::loopback(), port.value()};
    } else {
        reservation_.emplace(port_io_);
        endpoint_ = reservation_->endpoint();
        listener = {.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = endpoint_.port(), .dispatch_ = http_dispatch::request_stream}};
    }
    pool_.start();
    const auto worker = pool_.worker(0);
    try {
        worker.submit(start_standalone_server(worker, setup_router, options, std::move(listener), router_, server_)).take_value().take_value();
    } catch (...) {
        try {
            worker.submit(shutdown_standalone_server(server_, router_)).take_value().take_value();
        } catch (...) {
        }
        pool_.request_stop();
        pool_.join();
        shut_down_ = true;
        throw;
    }
}

standalone_server_runner::~standalone_server_runner() {
    try {
        shutdown();
    } catch (...) {
    }
}

http_server_stats standalone_server_runner::stats() const {
    return server_->stats();
}

void standalone_server_runner::finish() {
    wait_until([this] {
        return server_->stats().active_connections_ == 0;
    }, std::chrono::seconds(5));
}

void standalone_server_runner::request_stop() noexcept {
    if (server_) {
        server_->request_stop();
    }
}

void standalone_server_runner::shutdown() {
    if (shut_down_) {
        return;
    }
    shut_down_ = true;
    const auto worker = pool_.worker(0);
    std::exception_ptr failure;
    try {
        worker.submit(shutdown_standalone_server(server_, router_)).take_value().take_value();
    } catch (...) {
        failure = std::current_exception();
    }
    pool_.request_stop();
    pool_.join();
    if (failure) {
        std::rethrow_exception(failure);
    }
}

#if defined(RUVIA_ENABLE_HTTP2)

void append_frame(std::string& wire, http2_frame_type type, std::uint8_t flags, http_stream_id stream_id, std::string_view payload) {
    std::array<std::byte, http2_frame_header_bytes> header{};
    if (payload.size() > (std::numeric_limits<std::uint32_t>::max)() || stream_id > (std::numeric_limits<std::uint32_t>::max)() || !encode_http2_frame_header(header, static_cast<std::uint32_t>(payload.size()), type, flags, static_cast<std::uint32_t>(stream_id))) {
        throw std::logic_error("invalid HTTP/2 test frame");
    }
    wire.append(reinterpret_cast<const char*>(header.data()), header.size());
    wire.append(payload);
}

#endif

}  // namespace ruvia::test
