#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <future>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#if !defined(_WIN32)
#include <cerrno>
#include <fcntl.h>
#endif

#include <asio/buffer.hpp>
#include <asio/error.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/ssl/context.hpp>
#include <asio/ssl/stream.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>
#include <openssl/objects.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include "http_client_result.h"
#include "http_server_fixture.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/http_client.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_server.h"
#include "ruvia/http_tunnel.h"
#include "ruvia/task.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_pool.h"
#include "worker_task_fixture.h"

namespace request_stream_test {
inline ruvia::server_tls_config tls_cfg(const ruvia::test::tls_identity& id) {
    return {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.identity_ = {.source_ = ruvia::tls_identity_files{.certificate_chain_file_ = id.ca_file_, .private_key_file_ = id.private_key_file()}}}}};
}
inline ruvia::listen_config plain_cfg(std::uint16_t port) {
    return {.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = port, .dispatch_ = ruvia::http_dispatch::request_stream}};
}
inline ruvia::listen_config raw_cfg(std::uint16_t port) {
    return {.address_ = "127.0.0.1", .service_ = ruvia::connection_service{.port_ = port}};
}
inline ruvia::listen_config tls_listener_cfg(ruvia::borrowed_text address, std::uint16_t tcp, std::uint16_t udp, const ruvia::test::tls_identity& id, std::optional<ruvia::port_number> plain = {}) {
    ruvia::https_service https{.port_ = tcp, .tls_ = tls_cfg(id), .dispatch_ = ruvia::http_dispatch::request_stream};
#if defined(RUVIA_ENABLE_HTTP3)
    if (udp != 0) {
        https.transport_ = ruvia::http3_service{.port_ = udp};
    }
#else
    (void)udp;
#endif
    if (plain) {
        return {.address_ = address, .service_ = ruvia::mixed_http_service{.http_port_ = *plain, .https_ = std::move(https)}};
    }
    return {.address_ = address, .service_ = std::move(https)};
}
inline std::span<const std::byte> bytes_of(std::string_view s) {
    return std::as_bytes(std::span(s.data(), s.size()));
}
inline bool fd_is_closed(ruvia::native_socket sock) {
#if defined(_WIN32)
    int v = 0, n = sizeof(v);
    return ::getsockopt(sock, SOL_SOCKET, SO_TYPE, reinterpret_cast<char*>(&v), &n) == SOCKET_ERROR && ::WSAGetLastError() == WSAENOTSOCK;
#else
    errno = 0;
    return ::fcntl(sock, F_GETFD) == -1 && errno == EBADF;
#endif
}
inline bool refuses_connect(asio::io_context& io, const asio::ip::tcp::endpoint& ep) {
    asio::ip::tcp::socket sock(io);
    asio::error_code ec;
    sock.connect(ep, ec);
    return ec == asio::error::connection_refused;
}
inline bool peer_closed(asio::ip::tcp::socket& sock, std::chrono::milliseconds limit = std::chrono::seconds(5)) {
    sock.non_blocking(true);
    const auto dl = std::chrono::steady_clock::now() + limit;
    std::array<char, 1024> buf{};
    while (std::chrono::steady_clock::now() < dl) {
        asio::error_code ec;
        (void)sock.read_some(asio::buffer(buf), ec);
        if (ec && ec != asio::error::would_block && ec != asio::error::try_again) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}
inline asio::ssl::context make_tls_client_ctx(const std::filesystem::path* ca_file = nullptr, int version = 0, const char* ciphers = nullptr) {
    asio::ssl::context ctx(asio::ssl::context::tls_client);
    if (ca_file != nullptr) {
        ctx.load_verify_file(ca_file->string());
        ctx.set_verify_mode(asio::ssl::verify_peer);
    } else {
        ctx.set_verify_mode(asio::ssl::verify_none);
    }
    if (version != 0) {
        if (SSL_CTX_set_min_proto_version(ctx.native_handle(), version) != 1 || SSL_CTX_set_max_proto_version(ctx.native_handle(), version) != 1) {
            throw std::runtime_error("cannot configure TLS version");
        }
        if (version <= TLS1_1_VERSION) {
            SSL_CTX_set_security_level(ctx.native_handle(), 0);
        }
    }
    if (ciphers != nullptr && SSL_CTX_set_cipher_list(ctx.native_handle(), ciphers) != 1) {
        throw std::runtime_error("cannot set ciphers");
    }
    return ctx;
}
inline asio::ssl::stream<asio::ip::tcp::socket> dial_tls_client(asio::io_context& io, asio::ssl::context& ctx, const asio::ip::tcp::endpoint& ep, const char* sni = nullptr, std::string_view alpn = {}, asio::error_code* ec_out = nullptr, bool verify_host = false, SSL_CTX* client_id = nullptr) {
    asio::ssl::stream<asio::ip::tcp::socket> s(io, ctx);
    auto* const n = s.native_handle();
    if ((client_id != nullptr && (SSL_use_certificate(n, SSL_CTX_get0_certificate(client_id)) != 1 || SSL_use_PrivateKey(n, SSL_CTX_get0_privatekey(client_id)) != 1)) || (sni != nullptr && (SSL_set_tlsext_host_name(n, sni) != 1 || (verify_host && SSL_set1_host(n, sni) != 1))) || (!alpn.empty() && SSL_set_alpn_protos(n, reinterpret_cast<const unsigned char*>(alpn.data()), static_cast<unsigned int>(alpn.size())) != 0)) {
        throw std::runtime_error("cannot configure TLS stream");
    }
    if (ec_out != nullptr) {
        s.next_layer().connect(ep, *ec_out);
        if (!*ec_out) {
            s.handshake(asio::ssl::stream_base::client, *ec_out);
        }
    } else {
        s.next_layer().connect(ep);
        s.handshake(asio::ssl::stream_base::client);
    }
    return s;
}
inline std::string peer_cn(SSL* ssl) {
    const std::unique_ptr<X509, decltype(&X509_free)> peer(SSL_get1_peer_certificate(ssl), X509_free);
    std::array<char, 256> name{};
    const auto n = peer ? X509_NAME_get_text_by_NID(X509_get_subject_name(peer.get()), NID_commonName, name.data(), static_cast<int>(name.size())) : -1;
    return n < 0 ? std::string{} : std::string(name.data(), static_cast<std::size_t>(n));
}

struct worker_pool_fixture final {
    std::unique_ptr<ruvia::blocking_pool> blocking_;
    ruvia::worker_pool pool_;
    std::vector<ruvia::worker_ref> loops_;

    explicit worker_pool_fixture(std::size_t workers = 2, std::size_t blocking_threads = 1, std::size_t queue_cap = 64) :
        blocking_(blocking_threads > 0 ? std::make_unique<ruvia::blocking_pool>(ruvia::blocking_pool_options{.thread_count_ = blocking_threads, .queue_capacity_ = queue_cap}) : nullptr),
        pool_({.worker_count_ = workers, .blocking_pool_ = blocking_.get()}) {
        pool_.start();
        loops_.reserve(workers);
        for (std::size_t i = 0; i < workers; ++i) {
            loops_.push_back(pool_.worker(i));
        }
    }
    ~worker_pool_fixture() {
        stop();
    }
    void stop() {
        if (stopped_) {
            return;
        }
        stopped_ = true;
        pool_.request_stop();
        pool_.join();
        if (blocking_) {
            blocking_->request_stop();
            blocking_->join();
        }
    }
    bool stopped_{false};
    [[nodiscard]] const ruvia::worker_ref& primary() const noexcept {
        return loops_[0];
    }
    [[nodiscard]] ruvia::worker_ref w0() const noexcept {
        return loops_[0];
    }
    // Earlier submissions have started, even if they are still suspended.
    void sync_primary() const {
        std::promise<void> marker;
        auto reached = marker.get_future();
        ASSERT_TRUE(w0().post([marker = std::move(marker)]() mutable {
            marker.set_value();
        }).accepted());
        reached.get();
    }
    template <typename T>
    T call(std::size_t idx, ruvia::task<T> task) const {
        return loops_[idx].submit(std::move(task)).take_value().take_value();
    }
    template <typename T>
    T call0(ruvia::task<T> task) const {
        return call(0, std::move(task));
    }
    template <typename T>
    ruvia::root_task<T> submit0(ruvia::task<T> task) const {
        return loops_[0].submit(std::move(task)).take_value();
    }
};

class group_host final {
public:
    group_host(std::size_t workers, ruvia::http_server_callbacks_factory factory, std::vector<ruvia::listen_config> listeners, ruvia::server_config cfg = {}, std::size_t blocking_threads = 1) :
        rt_(workers, blocking_threads),
        group_(std::make_unique<ruvia::http_server_group>(rt_.loops_, std::move(factory), std::move(cfg))) {
        for (auto& l : listeners) {
            group_->append_listener(std::move(l));
        }
        rt_.call0(group_->start(rt_.w0()));
    }
    ~group_host() {
        shutdown();
    }
    void shutdown() {
        if (!group_) {
            return;
        }
        try {
            rt_.call0(group_->shutdown(rt_.w0()));
        } catch (...) {
        }
        group_.reset();
        rt_.stop();
    }
    [[nodiscard]] ruvia::http_server_group& group() noexcept {
        return *group_;
    }
    [[nodiscard]] worker_pool_fixture& rt() noexcept {
        return rt_;
    }
    [[nodiscard]] ruvia::http_server_stats stats() const {
        return group_->stats();
    }

private:
    worker_pool_fixture rt_;
    std::unique_ptr<ruvia::http_server_group> group_;
};

inline ruvia::task<void> echo_tunnel(ruvia::http_tunnel& tunnel) {
    while (auto chunk = ruvia::http_client_test::unwrap_client(co_await tunnel.read())) {
        ruvia::http_client_test::check_client(co_await tunnel.write(*chunk));
    }
    ruvia::http_client_test::check_client(co_await tunnel.finish());
}
struct client_target final {
    std::string base_url_;
    ruvia::http_client_versions versions_;
    ruvia::http_protocol_version version_;
    std::string label_;
};
inline void add_multi_proto_listeners(ruvia::http_server& server, std::uint16_t plain_port, std::uint16_t tls_port, std::uint16_t udp_port, const ruvia::test::tls_identity& identity) {
    server.append_listener(plain_cfg(plain_port));
    server.append_listener(tls_listener_cfg("127.0.0.1", tls_port, udp_port, identity));
}
[[nodiscard]] inline std::vector<client_target> make_multi_proto_targets(std::uint16_t plain_port, std::uint16_t tls_port, std::uint16_t udp_port, bool include_tls_h1 = true) {
    std::vector<client_target> targets{{"http://127.0.0.1:" + std::to_string(plain_port), {.http2_ = false}, ruvia::http_protocol_version::http11, "HTTP/1"}};
    if (include_tls_h1) {
        targets.push_back({"https://127.0.0.1:" + std::to_string(tls_port), {.http2_ = false}, ruvia::http_protocol_version::http11, "TLS HTTP/1"});
    }
#if defined(RUVIA_ENABLE_HTTP2)
    targets.push_back({"https://127.0.0.1:" + std::to_string(tls_port), {.http1_ = false}, ruvia::http_protocol_version::http2, "HTTP/2"});
#else
    (void)tls_port;
#endif
#if defined(RUVIA_ENABLE_HTTP3)
    if (udp_port != 0) {
        targets.push_back({"https://127.0.0.1:" + std::to_string(udp_port), {.http1_ = false, .http2_ = false, .http3_ = true}, ruvia::http_protocol_version::http3, "HTTP/3"});
    }
#else
    (void)udp_port;
#endif
    return targets;
}
template <typename pred_type>
inline ruvia::task<bool> await_condition(const ruvia::worker_ref& worker, pred_type pred, ruvia::stop_token stop = {}, unsigned max_ms = 5000) {
    if (pred()) {
        co_return true;
    }
    for (unsigned i = 0; i != max_ms && !stop.stop_requested(); ++i) {
        (void)co_await ruvia::sleep_for(worker, std::chrono::milliseconds(1), stop);
        if (pred()) {
            co_return true;
        }
    }
    co_return false;
}
[[nodiscard]] inline bool is_errc(std::exception_ptr err, std::errc expected) {
    if (!err) {
        return false;
    }
    try {
        std::rethrow_exception(err);
    } catch (const std::system_error& e) {
        return e.code() == expected;
    } catch (...) {
        return false;
    }
}
template <typename task_type>
inline ruvia::task<bool> fails_with_errc(task_type op, std::errc expected) {
    try {
        using result_type = typename std::remove_cvref_t<task_type>::value_type;
        if constexpr (std::is_void_v<result_type>) {
            co_await std::move(op);
        } else {
            auto result = co_await std::move(op);
            if constexpr (requires { result.has_value(); std::error_code(result.error()); }) {
                co_return !result.has_value() && result.error() == expected;
            } else if constexpr (requires { result.has_value(); result.error().code(); }) {
                co_return !result.has_value() && result.error().code() == expected;
            }
        }
    } catch (...) {
        co_return is_errc(std::current_exception(), expected);
    }
    co_return false;
}
inline void stop_on_foreign_thread(ruvia::stop_source& stop) {
    std::thread([&stop] {
        stop.request_stop();
    }).join();
}
inline ruvia::task<std::string> read_response_text(ruvia::http_client_response& resp) {
    const auto bytes = ruvia::http_client_test::unwrap_client(co_await resp.bytes());
    co_return std::string(bytes.text());
}
inline bool is_truncation(const ruvia::http_client_failure& failure) {
    // An incomplete HTTP/1 message is a framing error; a transport close
    // or multiplexed stream reset is an I/O failure, not a client timeout.
    return failure.code() == ruvia::http_client_errc::protocol_error || failure.code() == ruvia::http_client_errc::io_error;
}
inline ruvia::task<bool> expect_client_body_truncated(ruvia::http_client_response_body& body) {
    for (;;) {
        const auto chunk = co_await body.read();
        if (!chunk) {
            if (!is_truncation(chunk.error())) {
                ruvia::http_client_test::check_client(chunk);
            }
            co_return true;
        }
        if (!*chunk) {
            co_return false;
        }
    }
}
inline ruvia::task<void> async_connect_raw(asio::ip::tcp::socket& sock, asio::ip::tcp::endpoint ep) {
    if (const auto c = co_await ruvia::async_asio([&](auto h) {
        sock.async_connect(ep, std::move(h));
    });
        c.code()) {
        throw std::system_error(c.code());
    }
}
inline ruvia::task<void> async_write_raw(asio::ip::tcp::socket& sock, std::string_view data) {
    if (const auto w = co_await ruvia::async_asio<std::size_t>([&](auto h) {
        asio::async_write(sock, asio::buffer(data), std::move(h));
    });
        w.code()) {
        throw std::system_error(w.code());
    }
}
inline ruvia::task<std::string> async_read_eof(asio::ip::tcp::socket& sock) {
    std::string reply;
    std::array<char, 1024> buf{};
    for (;;) {
        const auto rd = co_await ruvia::async_asio<std::size_t>([&](auto h) {
            sock.async_read_some(asio::buffer(buf), std::move(h));
        });
        if (rd.code() == asio::error::eof) {
            break;
        }
        if (!rd.ok()) {
            throw std::system_error(rd.code(), "reading raw HTTP response");
        }
        reply.append(buf.data(), rd.value());
    }
    co_return reply;
}
inline ruvia::task<std::string> raw_tcp_exchange(asio::io_context& io, asio::ip::tcp::endpoint ep, std::string_view wire) {
    asio::ip::tcp::socket sock(io);
    co_await async_connect_raw(sock, ep);
    co_await async_write_raw(sock, wire);
    auto reply = co_await async_read_eof(sock);
    std::error_code ec;
    sock.close(ec);
    co_return reply;
}
template <typename fn_type>
inline ruvia::task<void> with_client_for_target(const ruvia::worker_ref& loop, const client_target& target, const std::filesystem::path& ca_file, std::chrono::seconds timeout, fn_type fn) {
    ruvia::http_client_config cfg{.base_url_ = target.base_url_, .versions_ = target.versions_};
    if (!ca_file.empty()) {
        cfg.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = ca_file};
    }
    cfg.request_timeout_ = timeout;
    ruvia::http_client client(loop, cfg);
    std::exception_ptr err;
    try {
        co_await fn(client, target);
    } catch (...) {
        err = std::current_exception();
    }
    co_await client.shutdown();
    if (err) {
        std::rethrow_exception(err);
    }
}
template <typename fn_type>
inline ruvia::task<void> with_h1_server(asio::io_context& io, const ruvia::worker_ref& loop, ruvia::http_server_callbacks cb, ruvia::server_config cfg, fn_type fn) {
    ruvia::test::tcp_port_reservation port(io);
    ruvia::http_server server(loop, std::move(cb), std::move(cfg));
    server.append_listener(plain_cfg(port.endpoint().port()));
    const std::string origin = "http://127.0.0.1:" + std::to_string(port.endpoint().port());
    ruvia::http_client client(loop, {.base_url_ = origin, .versions_ = {.http2_ = false}});
    std::exception_ptr err;
    try {
        co_await server.start();
        co_await fn(client, port.endpoint(), server);
    } catch (...) {
        err = std::current_exception();
    }
    co_await client.shutdown();
    co_await server.shutdown();
    EXPECT_EQ(server.stats().active_connections_, 0U);
    if (err) {
        std::rethrow_exception(err);
    }
}
template <typename ex_type, typename task_type>
    requires(!std::invocable<task_type&>)
inline ruvia::task<bool> throws_as(task_type op) {
    try {
        (void)co_await std::move(op);
    } catch (const ex_type&) {
        co_return true;
    }
    co_return false;
}
template <typename ex_type, typename fn_type>
    requires std::invocable<fn_type&>
inline ruvia::task<bool> throws_as(fn_type fn) {
    try {
        (void)co_await fn();
    } catch (const ex_type&) {
        co_return true;
    }
    co_return false;
}
template <typename fn_type>
inline unsigned throws_invalid_arg(fn_type&& fn) {
    try {
        fn();
    } catch (const std::invalid_argument&) {
        return 1U;
    }
    return 0U;
}
inline ruvia::task<std::string> read_stream_at_least(auto& stream, std::size_t minimum) {
    std::string out;
    while (out.size() < minimum) {
        auto result = co_await stream.read_text();
        std::optional<std::string_view> chunk;
        if constexpr (requires { result.error(); }) {
            chunk = ruvia::http_client_test::unwrap_client(std::move(result));
        } else {
            chunk = result;
        }
        if (!chunk) {
            break;
        }
        out.append(*chunk);
    }
    co_return out;
}
inline ruvia::task<std::string> read_all_text(auto& stream) {
    return read_stream_at_least(stream, std::string::npos);
}
template <typename fn_type>
inline ruvia::task<std::size_t> with_multi_proto_server(asio::io_context& io, const ruvia::worker_ref& loop, ruvia::http_server_callbacks callbacks, bool include_tls_h1, std::chrono::seconds timeout, fn_type fn) {
    ruvia::test::tcp_port_reservation plain(io), secure(io);
    ruvia::test::udp_port_reservation udp(io);
    ruvia::test::tls_identity identity("localhost", "DNS:localhost,IP:127.0.0.1");
    ruvia::http_server server(loop, std::move(callbacks));
    add_multi_proto_listeners(server, plain.endpoint().port(), secure.endpoint().port(), udp.endpoint().port(), identity);
    const auto targets = make_multi_proto_targets(plain.endpoint().port(), secure.endpoint().port(), udp.endpoint().port(), include_tls_h1);
    std::exception_ptr err;
    try {
        co_await server.start();
        for (const auto& t : targets) {
            co_await with_client_for_target(loop, t, identity.ca_file_, timeout, [&](ruvia::http_client& client, const client_target& tgt) {
                return fn(server, plain.endpoint().port(), client, tgt);
            });
        }
    } catch (...) {
        err = std::current_exception();
    }
    co_await server.shutdown();
    if (err) {
        std::rethrow_exception(err);
    }
    co_return targets.size();
}
template <auto fn>
inline void run_io_loop(ruvia::blocking_pool* pool = nullptr) {
    ruvia::test::run_on_loop([](asio::io_context& io, const ruvia::worker_ref& loop, const ruvia::worker_ref&) {
        return fn(io, loop);
    }, {.blocking_pool_ = pool});
}
template <auto fn>
inline void run_with_prep() {
    ruvia::blocking_pool prep({.thread_count_ = 1});
    run_io_loop<fn>(&prep);
}

}  // namespace request_stream_test
