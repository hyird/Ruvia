#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <future>
#include <initializer_list>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <asio/buffer.hpp>
#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/ip/udp.hpp>
#include <asio/read_until.hpp>
#include <asio/redirect_error.hpp>
#include <asio/ssl/stream.hpp>
#include <asio/steady_timer.hpp>
#include <asio/use_awaitable.hpp>
#include <gtest/gtest.h>
#include <openssl/ssl.h>

#include "content_decoding_fixture.h"
#include "http_client_fixture.h"
#include "http_client_result.h"
#include "http_server_fixture.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/dns.h"
#include "ruvia/http1_server_response.h"
#if defined(RUVIA_ENABLE_HTTP2)
#include "ruvia/http2_connection.h"
#endif
#include "ruvia/http_client.h"
#include "ruvia/stop_token.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_ref.h"
#include "worker_task_fixture.h"

namespace origin_routing_tests {
using namespace ruvia::http_client_test;
using namespace std::chrono_literals;

template <typename observation_type>
concept redirect_hop_exposes_url = requires(observation_type&& observation) { std::forward<observation_type>(observation).target_url(); };

static_assert(!std::is_copy_constructible_v<ruvia::http_client_redirect_hop>);
static_assert(!std::is_move_constructible_v<ruvia::http_client_redirect_hop>);
static_assert(redirect_hop_exposes_url<const ruvia::http_client_redirect_hop&>);
static_assert(!redirect_hop_exposes_url<const ruvia::http_client_redirect_hop>);

struct observed_connection final {
    std::string server_name_;
    std::string offered_alpn_;
    std::string selected_alpn_;
    std::deque<std::string> authorities_;
#if defined(RUVIA_ENABLE_HTTP2)
    std::deque<ruvia::http2_error_code> resets_;
#endif
    bool closed_{false};
};

class routing_peer final {
public:
    routing_peer(asio::io_context& io, asio::ssl::context* tls, std::string_view address = "127.0.0.1") :
        acceptor_(io, {asio::ip::make_address(address), 0}),
        gate_(io),
        tls_(tls) {
        gate_.expires_at(asio::steady_timer::time_point::max());
        if (tls_ != nullptr) {
            SSL_CTX_set_alpn_select_cb(tls_->native_handle(), select_alpn, nullptr);
        }
        ++active_;
        asio::co_spawn(io, accept(), asio::detached);
    }

    [[nodiscard]] std::uint16_t port() const {
        return acceptor_.local_endpoint().port();
    }
    void release() {
        gate_.expires_at(asio::steady_timer::time_point::min());
    }
    void stop() {
        std::error_code ignored;
        acceptor_.close(ignored);
        release();
    }
    [[nodiscard]] bool finished() const noexcept {
        return active_ == 0;
    }

    std::deque<observed_connection> connections_;
    std::size_t held_{0};
    std::string redirect_location_;
    std::string alt_svc_;
    std::vector<std::string> extra_alt_svc_;
    std::optional<std::uint64_t> response_age_;
    std::chrono::milliseconds handshake_delay_{};

private:
    [[nodiscard]] static int obs_idx() {
        static const int index = SSL_get_ex_new_index(0, nullptr, nullptr, nullptr, nullptr);
        return index;
    }
    static int select_alpn(SSL* ssl, const unsigned char** out, unsigned char* out_sz, const unsigned char* in, unsigned int in_sz, void*) {
        auto& obs = *static_cast<observed_connection*>(SSL_get_ex_data(ssl, obs_idx()));
        obs.offered_alpn_.assign(reinterpret_cast<const char*>(in), in_sz);
        static constexpr unsigned char pref[] = {2, 'h', '2', 8, 'h', 't', 't', 'p', '/', '1', '.', '1'};
        unsigned char* sel = nullptr;
        if (SSL_select_next_proto(&sel, out_sz, pref, sizeof(pref), in, in_sz) != OPENSSL_NPN_NEGOTIATED) {
            return SSL_TLSEXT_ERR_ALERT_FATAL;
        }
        *out = sel;
        obs.selected_alpn_.assign(reinterpret_cast<const char*>(sel), *out_sz);
        return SSL_TLSEXT_ERR_OK;
    }

    asio::awaitable<void> accept() {
        for (;;) {
            std::error_code ec;
            auto sock = co_await acceptor_.async_accept(asio::redirect_error(asio::use_awaitable, ec));
            if (ec) {
                break;
            }
            ++active_;
            asio::co_spawn(acceptor_.get_executor(), serve(std::move(sock), connections_.emplace_back()), asio::detached);
        }
        --active_;
    }

    asio::awaitable<void> serve(asio::ip::tcp::socket sock, observed_connection& obs) {
        try {
            if (tls_ == nullptr) {
                co_await serve_http1(sock, obs);
            } else {
                asio::ssl::stream<asio::ip::tcp::socket&> stream(sock, *tls_);
                SSL_set_ex_data(stream.native_handle(), obs_idx(), &obs);
                if (handshake_delay_ != 0ms) {
                    asio::steady_timer delay(sock.get_executor(), handshake_delay_);
                    co_await delay.async_wait(asio::use_awaitable);
                }
                co_await stream.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
                if (const char* name = SSL_get_servername(stream.native_handle(), TLSEXT_NAMETYPE_host_name)) {
                    obs.server_name_ = name;
                }
#if defined(RUVIA_ENABLE_HTTP2)
                if (obs.selected_alpn_ == "h2") {
                    co_await serve_http2(stream, obs);
                } else {
                    co_await serve_http1(stream, obs);
                }
#else
                co_await serve_http1(stream, obs);
#endif
            }
        } catch (const std::exception&) {
        }
        obs.closed_ = true;
        --active_;
    }

    template <typename stream_type>
    asio::awaitable<void> serve_http1(stream_type& stream, observed_connection& obs) {
        std::string input;
        for (;;) {
            const auto head = co_await read_http_head(stream, input);
            const auto host = head.find("\r\nHost: ");
            obs.authorities_.push_back(host == std::string::npos ? std::string() : head.substr(host + 8, head.find("\r\n", host + 2) - host - 8));
            const auto sp = head.find(' ') + 1;
            const auto target = head.substr(sp, head.find(' ', sp) - sp);
            if (head.find("\r\nUpgrade: ") != std::string::npos) {
                co_await write_bytes(stream, "HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: chat\r\n\r\n");
                std::array<char, 256> buf{};
                for (;;) {
                    const auto n = co_await stream.async_read_some(asio::buffer(buf), asio::use_awaitable);
                    co_await write_bytes(stream, std::string_view(buf.data(), n));
                }
            }
            if (target == "/hold") {
                ++held_;
                std::error_code ignored;
                co_await gate_.async_wait(asio::redirect_error(asio::use_awaitable, ignored));
            }
            if (target == "/drain-redirect" || target == "/drain-no-location") {
                // read_http_head already consumed the CRLF before an empty upload's last chunk.
                input.erase(0, co_await asio::async_read_until(stream, asio::dynamic_buffer(input), "0\r\n\r\n", asio::use_awaitable));
                if (target == "/drain-no-location") {
                    co_await write_bytes(stream, "HTTP/1.1 302 Found\r\nContent-Length: 5\r\n\r\nfinal");
                    continue;
                }
            }
            if (target == "/redirect" || target == "/drain-redirect") {
                co_await write_bytes(stream, "HTTP/1.1 302 Found\r\nLocation: " + redirect_location_ + "\r\nContent-Length: 0\r\n\r\n");
                continue;
            }
            std::string extra = alt_svc_.empty() ? std::string() : "Alt-Svc: " + alt_svc_ + "\r\n";
            for (const auto& alt : extra_alt_svc_) {
                extra += "Alt-Svc: " + alt + "\r\n";
            }
            if (response_age_) {
                extra += "Age: " + std::to_string(*response_age_) + "\r\n";
            }
            co_await write_bytes(stream, http_ok(target, false, extra));
        }
    }

#if defined(RUVIA_ENABLE_HTTP2)
    template <typename stream_type>
    asio::awaitable<void> serve_http2(stream_type& stream, observed_connection& obs) {
        auto conn = ruvia::http2_connection::server();
        std::string out;
        std::array<char, 16384> in{};
        for (;;) {
            ruvia::test::drain_output(conn, out);
            if (!out.empty()) {
                co_await write_bytes(stream, out);
                out.clear();
            }
            const auto n = co_await stream.async_read_some(asio::buffer(in), asio::use_awaitable);
            const std::string_view bytes(in.data(), n);
            for (;;) {
                const auto st = conn.feed(bytes);
                if (st == ruvia::http2_feed_status::protocol_failure) {
                    throw std::runtime_error("invalid HTTP/2 input");
                }
                while (auto ev = conn.next_event()) {
                    if (const auto* cl = ev->stream_closed(); cl != nullptr && cl->source() == ruvia::http_stream_close_source::peer) {
                        obs.resets_.push_back(cl->error());
                    }
                    if (auto* req = ev->request_head()) {
                        const auto built = req->build_request();
                        obs.authorities_.emplace_back(built.authority());
                        if (!alt_svc_.empty() && conn.submit_alternative_service_advertisement(req->stream_id(), {}, alt_svc_) != ruvia::http_submit_status::accepted) {
                            throw std::runtime_error("HTTP/2 alternative service rejected");
                        }
                        ruvia::http_response resp;
                        if (!conn.submit_response_head(req->stream_id(), resp)) {
                            throw std::runtime_error("HTTP/2 response rejected");
                        }
                    }
                }
                if (st != ruvia::http2_feed_status::events_pending) {
                    break;
                }
            }
        }
    }
#endif

    asio::ip::tcp::acceptor acceptor_;
    asio::steady_timer gate_;
    asio::ssl::context* tls_;
    std::size_t active_{0};
};

#if defined(RUVIA_ENABLE_HTTP3)
// Delay the first QUIC flight, not the request or the server's response.
ruvia::task<void> relay_delayed_quic(const ruvia::worker_ref& worker, asio::ip::udp::socket& relay, asio::ip::udp::endpoint server) {
    std::array<char, 65536> packet;
    asio::ip::udp::endpoint client;
    while (relay.is_open()) {
        asio::ip::udp::endpoint sender;
        const auto received = co_await ruvia::async_asio<std::size_t>([&](auto done) {
            relay.async_receive_from(asio::buffer(packet), sender, std::move(done));
        });
        if (received.code()) {
            if (!relay.is_open()) {
                co_return;
            }
            throw std::system_error(received.code());
        }
        if (client.port() == 0) {
            client = sender;
            (void)co_await ruvia::sleep_for(worker, 150ms);
            if (!relay.is_open()) {
                co_return;
            }
        }
        const auto sent = co_await ruvia::async_asio<std::size_t>([&](auto done) {
            relay.async_send_to(asio::buffer(packet.data(), received.value()), sender == server ? client : server, std::move(done));
        });
        if (sent.code() && relay.is_open()) {
            throw std::system_error(sent.code());
        }
    }
}

class udp_sink final {
public:
    explicit udp_sink(asio::io_context& io) :
        socket_(io, {asio::ip::make_address("127.0.0.1"), 0}) {
        asio::co_spawn(io, receive(), asio::detached);
    }
    [[nodiscard]] std::uint16_t port() const {
        return socket_.local_endpoint().port();
    }
    [[nodiscard]] std::size_t datagrams() const noexcept {
        return datagrams_;
    }
    ruvia::task<void> close_and_wait(const ruvia::worker_ref& worker) {
        std::error_code ignored;
        socket_.close(ignored);
        while (!done_) {
            (void)co_await ruvia::sleep_for(worker, 1ms);
        }
    }

private:
    asio::awaitable<void> receive() {
        std::array<char, 2048> buf{};
        asio::ip::udp::endpoint sender;
        std::error_code ec;
        while (!ec) {
            (void)co_await socket_.async_receive_from(asio::buffer(buf), sender, asio::redirect_error(asio::use_awaitable, ec));
            if (!ec) {
                ++datagrams_;
            }
        }
        done_ = true;
    }
    asio::ip::udp::socket socket_;
    std::size_t datagrams_{0};
    bool done_{false};
};
#endif

template <typename exercise_type>
ruvia::task<void> run_clients_coro(ruvia::worker_ref loop, std::vector<routing_peer*> peers, std::span<const ruvia::http_client_config> configs, ruvia::http_client_worker_config worker_cfg, exercise_type& exercise) {
    const auto worker = loop;
    std::exception_ptr failure;
    {
        ruvia::http_client client(loop, configs, worker_cfg);
        try {
            co_await exercise(client, worker);
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
    }
    for (auto* peer : peers) {
        peer->stop();
    }
    for (auto* peer : peers) {
        while (!peer->finished()) {
            (void)co_await ruvia::sleep_for(worker, 1ms);
        }
    }
    if (failure) {
        std::rethrow_exception(failure);
    }
}

template <typename exercise_type>
void run_clients(ruvia::worker_attachment& att, std::initializer_list<routing_peer*> peers, std::span<const ruvia::http_client_config> configs, const ruvia::http_client_worker_config& worker_cfg, exercise_type&& exercise) {
    ruvia::test::run_worker_tasks(att, run_clients_coro(att.worker(), std::vector<routing_peer*>(peers), configs, worker_cfg, exercise));
}

template <typename exercise_type>
void run_client(ruvia::worker_attachment& att, std::initializer_list<routing_peer*> peers, const ruvia::http_client_config& config, exercise_type&& exercise) {
    run_clients(att, peers, std::span<const ruvia::http_client_config>(&config, 1), {}, std::forward<exercise_type>(exercise));
}

[[nodiscard]] ruvia::http_client_request_options route(std::optional<std::string_view> auth, std::optional<std::string_view> sni = std::nullopt) {
    ruvia::http_client_request_options opts;
    if (auth) {
        opts.authority_.emplace(*auth);
    }
    if (sni) {
        opts.server_name_.emplace(*sni);
    }
    return opts;
}

ruvia::task<std::uint64_t> get(ruvia::http_client& client, std::string_view target, ruvia::http_client_request_options opts, bool expect_reused) {
    auto r = unwrap_client(co_await client.executor().get(target).configure(std::move(opts)).send());
    EXPECT_TRUE(r.ok() && r.connection_info().reused_ == expect_reused);
    EXPECT_EQ(response_text(unwrap_client(co_await r.bytes())), target);
    co_return r.connection_info().id_;
}

#if defined(RUVIA_ENABLE_HTTP3)
void check_alt_svc(std::string field, std::optional<std::string_view> expected_host, std::optional<std::uint64_t> age = std::nullopt, std::string_view replacement = {}, std::optional<std::size_t> max_entries = std::nullopt) {
    ruvia::test::tls_identity id("origin.example");
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto att = ruvia::worker_attachment(io);
    routing_peer peer(io, &id.context_);
    const std::uint16_t alt_port = peer.port() == 9443 ? 9444 : 9443;
    const auto port_str = std::to_string(alt_port);
    for (auto p = field.find("+port+"); p != std::string::npos; p = field.find("+port+", p + port_str.size())) {
        field.replace(p, 6, port_str);
    }
    peer.alt_svc_ = field;
    peer.response_age_ = age;
    std::vector<std::string> candidates;
    ruvia::http_client_config cfg{.base_url_ = "https://origin.example", .dial_host_ = "127.0.0.1", .dial_port_ = peer.port(), .versions_ = {.http2_ = false, .http3_ = true}};
    if (max_entries) {
        cfg.http3_.max_alt_svc_entries_ = *max_entries;
    }
    cfg.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = id.ca_file_};
    cfg.address_validator_ = std::make_shared<const ruvia::http_client_address_validator>([&](const ruvia::ip_address& a, ruvia::port_number p) {
        if (p == alt_port) {
            candidates.push_back(a.to_string());
            return false;
        }
        return true;
    });
    run_client(att, {&peer}, cfg, [&](ruvia::http_client& client, const ruvia::worker_ref&) -> ruvia::task<void> {
        auto r1 = unwrap_client(co_await client.executor().get("/learn").send());
        (void)unwrap_client(co_await r1.bytes());
        if (!replacement.empty()) {
            peer.alt_svc_ = replacement;
            auto r2 = unwrap_client(co_await client.executor().get("/update").configure({.versions_ = ruvia::http_client_versions{.http2_ = false, .http3_ = false}}).send());
            (void)unwrap_client(co_await r2.bytes());
        }
        peer.alt_svc_.clear();
        auto r3 = unwrap_client(co_await client.executor().get("/follow").send());
        (void)unwrap_client(co_await r3.bytes());
    });
    EXPECT_EQ(candidates, expected_host ? std::vector<std::string>{std::string(*expected_host)} : std::vector<std::string>{}) << field;
}
#endif

}  // namespace origin_routing_tests

TEST(Ruvia, http_client_request_routes_sni_and_dial_overrides) {
    using namespace origin_routing_tests;
    {
        ruvia::test::tls_identity id("a.example", "DNS:a.example,DNS:b.example,DNS:c.example");
        decltype(auto) io = ruvia::test::new_test_io_context();
        auto att = ruvia::worker_attachment(io);
        routing_peer peer(io, &id.context_);
        ruvia::http_client_config cfg{.base_url_ = "https://alias.example", .dial_host_ = "127.0.0.1", .dial_port_ = peer.port(), .request_timeout_ = 5s, .versions_ = {.http2_ = false}};
        cfg.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = id.ca_file_};
        run_client(att, {&peer}, cfg, [&](ruvia::http_client& client, const ruvia::worker_ref&) -> ruvia::task<void> {
            const auto a = co_await get(client, "/a1", route("a.example"), false);
            EXPECT_EQ(co_await get(client, "/a2", route("a.example"), true), a);
            EXPECT_NE(co_await get(client, "/b1", route("b.example:8443"), false), a);
            EXPECT_EQ(co_await get(client, "/c1", route("c.example", "a.example"), true), a);
            EXPECT_EQ(client.executor().stats().open_connections_, 2U);
            EXPECT_THROW((void)client.executor().get("/").configure(route("user@a.example")), std::invalid_argument);
            EXPECT_THROW((void)client.executor().get("/").configure(route("a.example:0")), std::invalid_argument);
            EXPECT_THROW((void)client.executor().get("/").configure(route(std::nullopt, "bad host")), std::invalid_argument);
        });
        ASSERT_EQ(peer.connections_.size(), 2U);
        EXPECT_EQ(peer.connections_[0].server_name_, "a.example");
        EXPECT_EQ(peer.connections_[0].authorities_, (std::deque<std::string>{"a.example", "a.example", "c.example"}));
        EXPECT_EQ(peer.connections_[1].server_name_, "b.example");
    }
    {
        decltype(auto) io = ruvia::test::new_test_io_context();
        auto att = ruvia::worker_attachment(io);
        routing_peer p1(io, nullptr), p2(io, nullptr);
        const auto base_url = make_url(p1.port());
        run_client(att, {&p1, &p2}, {.base_url_ = base_url, .request_timeout_ = 5s}, [&](ruvia::http_client& client, const ruvia::worker_ref&) -> ruvia::task<void> {
            (void)co_await get(client, "/alias", {}, false);
            auto o = route("visitor.example:8080");
            o.dial_host_ = "127.0.0.1";
            o.dial_port_ = p2.port();
            (void)co_await get(client, "/other", std::move(o), false);
            o = route("visitor.example:8080");
            o.dial_host_ = "127.0.0.1";
            o.dial_port_ = p1.port();
            (void)co_await get(client, "/back", std::move(o), true);
        });
        ASSERT_EQ(p2.connections_.size(), 1U);
        EXPECT_EQ(p2.connections_[0].authorities_, (std::deque<std::string>{"visitor.example:8080"}));
        ASSERT_EQ(p1.connections_.size(), 1U);
        EXPECT_EQ(p1.connections_[0].authorities_.back(), "visitor.example:8080");
    }
}

#if defined(RUVIA_ENABLE_HTTP2)
TEST(Ruvia, http2_stream_admission_excludes_own_tls_handshake) {
    using namespace origin_routing_tests;
    ruvia::test::tls_identity identity("origin.example");
    ruvia::blocking_pool prep({.thread_count_ = 1});
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto att = ruvia::worker_attachment(io, {.blocking_pool_ = &prep});
    routing_peer peer(io, &identity.context_);
    peer.handshake_delay_ = 150ms;
    const ruvia::http_client_config cfg{.base_url_ = "https://origin.example", .dial_host_ = "127.0.0.1", .dial_port_ = peer.port(), .connect_timeout_ = std::nullopt, .request_timeout_ = 3s, .acquire_timeout_ = 50ms, .versions_ = {.http1_ = false, .http2_ = true}, .tls_ = {.options_ = {.trust_ = ruvia::tls_ca_file{.path_ = identity.ca_file_}}}};
    run_client(att, {&peer}, cfg, [](ruvia::http_client& client, const ruvia::worker_ref&) -> ruvia::task<void> {
        auto response = unwrap_client(co_await client.executor().get("/slow-handshake").send());
        EXPECT_EQ(response.protocol_version(), ruvia::http_protocol_version::http2);
        EXPECT_TRUE(response.ok());
        (void)unwrap_client(co_await response.bytes());
    });
    prep.join();
}

TEST(Ruvia, http_client_h2_upgrade_version_override_abandoned_upload_and_cross_origin_redirect) {
    using namespace origin_routing_tests;
    ruvia::test::tls_identity id("origin.example");
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto att = ruvia::worker_attachment(io);
    routing_peer peer(io, &id.context_);
    routing_peer src(io, nullptr);
    const auto src_url = make_url(src.port());
    src.redirect_location_ = "https://origin.example/landing";
    const std::array configs{
        ruvia::http_client_config{.alias_ = "default", .base_url_ = "https://origin.example", .dial_host_ = "127.0.0.1", .dial_port_ = peer.port(), .request_timeout_ = 5s, .tls_ = {.options_ = {.trust_ = ruvia::tls_ca_file{.path_ = id.ca_file_}}}},
        ruvia::http_client_config{.alias_ = "src", .base_url_ = src_url},
    };
    run_clients(att, {&peer, &src}, configs, {}, [&](ruvia::http_client& client, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        auto h2 = unwrap_client(co_await client.executor().get("/h2").send());
        EXPECT_EQ(h2.protocol_version(), ruvia::http_protocol_version::http2);
        (void)unwrap_client(co_await h2.bytes());

        // Abandoned H2 upload resets only its sending half with NO_ERROR.
        auto ex = unwrap_client(co_await client.executor().post("/early").upload());
        auto early = unwrap_client(co_await ex.response());
        ex.body().abandon();
        EXPECT_TRUE(unwrap_client(co_await early.bytes()).empty());
        for (int i = 0; i != 200 && peer.connections_[0].resets_.empty(); ++i) {
            (void)co_await ruvia::sleep_for(worker, 5ms);
        }

        // Upgrade and per-request HTTP/1 override both use HTTP/1.1 while h2 remains active.
        auto up = unwrap_client(co_await client.executor().get("/chat").set_header("Connection", "Upgrade").set_header("Upgrade", "chat").upgrade());
        if (auto* t = up.tunnel()) {
            EXPECT_EQ(t->protocol_version(), ruvia::http_protocol_version::http11);
            t->stream().abort();
        } else {
            ADD_FAILURE();
        }
        auto serial = unwrap_client(co_await client.executor().get("/h1").configure({.versions_ = ruvia::http_client_versions{.http2_ = false}}).send());
        EXPECT_EQ(serial.protocol_version(), ruvia::http_protocol_version::http11);
        EXPECT_EQ(response_text(unwrap_client(co_await serial.bytes())), "/h1");
        EXPECT_THROW((void)client.executor().get("/").configure({.versions_ = ruvia::http_client_versions{.http1_ = false, .http2_ = false}}), std::invalid_argument);

        // Cross-origin redirect inherits destination alias versions (H2).
        auto redir = unwrap_client(co_await client.executor("src").get("/redirect").configure({.versions_ = ruvia::http_client_versions{.http2_ = false}}).send());
        EXPECT_EQ(redir.protocol_version(), ruvia::http_protocol_version::http2);
        (void)unwrap_client(co_await redir.bytes());
    });
    ASSERT_EQ(peer.connections_.size(), 3U);
    EXPECT_EQ(peer.connections_[0].selected_alpn_, "h2");
    EXPECT_EQ(peer.connections_[0].resets_, (std::deque<ruvia::http2_error_code>{ruvia::http2_error_code::no_error}));
    EXPECT_EQ(peer.connections_[1].offered_alpn_, std::string_view("\x08http/1.1"));
}
#endif

#if defined(RUVIA_ENABLE_HTTP3)
#if defined(RUVIA_ENABLE_HTTP2)
TEST(Ruvia, http2_stream_alt_svc_follows_overridden_origin_on_shared_connection) {
    using namespace origin_routing_tests;
    ruvia::test::tls_identity identity("origin.example");
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto att = ruvia::worker_attachment(io);
    routing_peer peer(io, &identity.context_);
    peer.alt_svc_ = R"(h3="127.0.0.2:9443")";
    unsigned attempts = 0;
    ruvia::http_client_config cfg{.base_url_ = "https://origin.example", .dial_host_ = "127.0.0.1", .dial_port_ = peer.port(), .versions_ = {.http1_ = false, .http2_ = true, .http3_ = true}};
    cfg.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = identity.ca_file_};
    cfg.address_validator_ = std::make_shared<const ruvia::http_client_address_validator>([&attempts](const ruvia::ip_address& address, ruvia::port_number) {
        if (address.to_string() == "127.0.0.2") {
            ++attempts;
            return false;
        }
        return true;
    });
    run_client(att, {&peer}, cfg, [&](ruvia::http_client& client, const ruvia::worker_ref&) -> ruvia::task<void> {
        auto learned = unwrap_client(co_await client.executor().get("/learn").configure(route("origin.example:8443")).send());
        (void)unwrap_client(co_await learned.bytes());
        peer.alt_svc_.clear();
        auto alias = unwrap_client(co_await client.executor().get("/alias").send());
        (void)unwrap_client(co_await alias.bytes());
        EXPECT_EQ(alias.connection_info().id_, learned.connection_info().id_);
        EXPECT_EQ(attempts, 0U);
        auto fallback = unwrap_client(co_await client.executor().get("/follow").configure(route("origin.example:8443")).send());
        (void)unwrap_client(co_await fallback.bytes());
        EXPECT_EQ(attempts, 1U);
        EXPECT_EQ(fallback.connection_info().id_, learned.connection_info().id_);
    });
}
#endif

TEST(Ruvia, http_client_unauthenticated_https_never_dials_alt_svc) {
    using namespace origin_routing_tests;
    ruvia::test::tls_identity identity("untrusted.example");
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto att = ruvia::worker_attachment(io);
    routing_peer peer(io, &identity.context_);
    peer.alt_svc_ = R"(h3="127.0.0.2:9443")";
    std::vector<std::string> candidates;
    const ruvia::http_client_config cfg{
        .base_url_ = "https://origin.example",
        .dial_host_ = "127.0.0.1",
        .dial_port_ = peer.port(),
        .address_validator_ = std::make_shared<const ruvia::http_client_address_validator>([&candidates](const ruvia::ip_address& address, ruvia::port_number) {
        candidates.push_back(address.to_string());
        return candidates.back() == "127.0.0.1";
    }),
        .versions_ = {.http2_ = false, .http3_ = true},
        .tls_ = {.mode_ = ruvia::http_client_tls_mode::insecure_skip_verify},
    };
    run_client(att, {&peer}, cfg, [&peer](ruvia::http_client& client, const ruvia::worker_ref&) -> ruvia::task<void> {
        auto first = unwrap_client(co_await client.executor().get("/learn").send());
        EXPECT_EQ(first.header("Alt-Svc"), peer.alt_svc_);
        (void)unwrap_client(co_await first.bytes());
        EXPECT_EQ(co_await get(client, "/follow", {}, true), first.connection_info().id_);
    });
    EXPECT_EQ(candidates, std::vector<std::string>{"127.0.0.1"});
}

TEST(Ruvia, http3_cancelled_handshake_drains_and_releases_the_only_connection_for_a_retry) {
    using namespace origin_routing_tests;
    ruvia::test::run_on_loop([](asio::io_context& io, const ruvia::worker_ref& loop, const ruvia::worker_ref&) -> ruvia::task<void> {
        // A bound UDP socket silently drops the handshake instead of returning ICMP.
        asio::ip::udp::socket sink(io, {asio::ip::address_v4::loopback(), 0});
        const ruvia::http_client_config config{.base_url_ = make_url(sink.local_endpoint().port(), true), .dial_host_ = "127.0.0.1", .connection_limits_ = {.max_open_ = 1}, .connect_timeout_ = 2s, .versions_ = {.http1_ = false, .http2_ = false, .http3_ = true}, .tls_ = {.mode_ = ruvia::http_client_tls_mode::insecure_skip_verify}};
        co_await with_http_client(loop, config, [&sink](ruvia::http_client& client) -> ruvia::task<void> {
            auto stop = std::make_shared<ruvia::stop_source>();
            sink.async_wait(asio::ip::udp::socket::wait_read, [stop](std::error_code error) {
                if (!error) {
                    stop->request_stop();
                }
            });
            const auto cancelled = co_await client_error_code(client.executor().with_options({.stop_token_ = stop->token()}).get("/cancel").send());
            EXPECT_EQ(cancelled, std::make_error_code(std::errc::operation_canceled));
            std::array<char, 65536> packet;
            asio::ip::udp::endpoint sender;
            while (sink.available() != 0) {
                sink.receive_from(asio::buffer(packet), sender);
            }
            const auto timeout = co_await client_error_code(client.executor().get("/timeout").configure({.timeouts_ = {.connect_ = 75ms}}).send());
            EXPECT_EQ(timeout, std::make_error_code(std::errc::timed_out));
            EXPECT_GT(sink.available(), 0U);  // The retry reached QUIC, not just the admission queue.
        });
    });
}

TEST(Ruvia, http3_handshake_waiters_obey_the_queue_limit_and_release_it_on_abandonment) {
    using namespace origin_routing_tests;
    ruvia::test::run_on_loop([](asio::io_context& io, const ruvia::worker_ref& loop, const ruvia::worker_ref&) -> ruvia::task<void> {
        asio::ip::udp::socket sink(io, {asio::ip::address_v4::loopback(), 0});
        const ruvia::http_client_config config{.base_url_ = make_url(sink.local_endpoint().port(), true), .dial_host_ = "127.0.0.1", .connection_limits_ = {.max_open_ = 2}, .max_buffered_requests_ = 1, .connect_timeout_ = 5s, .acquire_timeout_ = 2s, .versions_ = {.http1_ = false, .http2_ = false, .http3_ = true}, .tls_ = {.mode_ = ruvia::http_client_tls_mode::insecure_skip_verify}};
        co_await with_http_client(loop, config, [](ruvia::http_client& client) -> ruvia::task<void> {
            const auto ref = client.executor();
            auto first = unwrap_client(co_await ref.post("/dial").upload());
            auto waiting = unwrap_client(co_await ref.post("/wait").upload());
            const auto stats = ref.stats();
            EXPECT_EQ(stats.open_connections_, 1U);
            EXPECT_EQ(stats.in_flight_requests_, 1U);
            EXPECT_EQ(stats.buffered_requests_, 1U);
            EXPECT_EQ(co_await client_error_code(ref.get("/overflow").configure({.timeouts_ = {.acquire_ = 75ms}}).send()), ruvia::make_error_code(ruvia::http_client_errc::queue_full));
            EXPECT_EQ(co_await client_error_code(waiting.body().write("pending", {.timeout_ = 50ms})), std::make_error_code(std::errc::timed_out));
            EXPECT_EQ(co_await client_error_code(waiting.response()), std::make_error_code(std::errc::operation_canceled));
            EXPECT_EQ(ref.stats().buffered_requests_, 0U);
            EXPECT_EQ(co_await client_error_code(ref.get("/next").configure({.timeouts_ = {.acquire_ = 75ms}}).send()), std::make_error_code(std::errc::timed_out));
            EXPECT_TRUE(first.body().writable());
        });
    });
}

TEST(Ruvia, http3_direct_dial_excludes_admission_timeout_from_quic_handshake) {
    using namespace origin_routing_tests;
    ruvia::blocking_pool prep({.thread_count_ = 1});
    const ruvia::test::tls_identity identity("localhost", "DNS:localhost,IP:127.0.0.1");
    asio::io_context ports;
    ruvia::test::tcp_port_reservation tcp(ports);
    ruvia::test::udp_port_reservation udp(ports);
    const ruvia::https_service service{.port_ = tcp.endpoint().port(), .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.identity_ = {.source_ = ruvia::tls_identity_files{.certificate_chain_file_ = identity.ca_file_, .private_key_file_ = identity.private_key_file()}}}}}, .transport_ = ruvia::http3_service{.port_ = udp.endpoint().port()}};
    ruvia::test::standalone_server_runner server([](ruvia::router& router) {
        struct direct_controller final {
            static void routes(ruvia::routes& r) {
                r.get("/direct", &direct_controller::direct);
            }

        private:
            ruvia::task<ruvia::http_response> direct(ruvia::buffered_context&) {
                co_return ruvia::response::text("direct");
            }
        };
        router.controller<direct_controller>();
    }, {.workers_ = {.worker_count_ = 1, .blocking_pool_ = &prep}, .listener_ = ruvia::listen_config{.address_ = "127.0.0.1", .service_ = service}});
    const auto url = make_url(udp.endpoint().port(), true);
    ruvia::test::run_on_loop([&udp, &url](asio::io_context& io, const ruvia::worker_ref& loop, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        for (const bool limit_connect : {false, true}) {
            asio::ip::udp::socket relay(io, {asio::ip::address_v4::loopback(), 0});
            const ruvia::http_client_config config{.base_url_ = url, .dial_port_ = relay.local_endpoint().port(), .connect_timeout_ = std::nullopt, .request_timeout_ = 3s, .acquire_timeout_ = 50ms, .versions_ = {.http1_ = false, .http2_ = false, .http3_ = true}, .tls_ = {.mode_ = ruvia::http_client_tls_mode::insecure_skip_verify}};
            ruvia::task_group tasks(worker);
            tasks.spawn(relay_delayed_quic(worker, relay, udp.endpoint()));
            std::exception_ptr failure;
            try {
                co_await with_http_client(loop, config, [limit_connect](ruvia::http_client& client) -> ruvia::task<void> {
                    if (limit_connect) {
                        const auto timeout = co_await client_error_code(client.executor().get("/direct").configure({.timeouts_ = {.connect_ = 75ms}}).send());
                        EXPECT_EQ(timeout, std::make_error_code(std::errc::timed_out));
                    } else {
                        auto response = unwrap_client(co_await client.executor().get("/direct").send());
                        EXPECT_EQ(response.protocol_version(), ruvia::http_protocol_version::http3);
                        EXPECT_EQ(response_text(unwrap_client(co_await response.bytes())), "direct");
                    }
                });
            } catch (...) {
                failure = std::current_exception();
            }
            std::error_code ignored;
            relay.close(ignored);
            co_await tasks.join();
            if (failure) {
                std::rethrow_exception(failure);
            }
        }
    });
    server.shutdown();
    prep.join();
}

TEST(Ruvia, http_client_alt_svc_fallback_rest_origin_less_and_clear) {
    using namespace origin_routing_tests;
    // 1. Unreachable Alt-Svc falls back to TCP and rests; origin-less alias validates per route; trailing Alt-Svc: clear evicts.
    for (const int mode : {0, 1, 2}) {
        ruvia::test::tls_identity id("origin.example");
        decltype(auto) io = ruvia::test::new_test_io_context();
        auto att = ruvia::worker_attachment(io);
        routing_peer peer(io, &id.context_);
        udp_sink sink(io);
        const auto alt_port = sink.port();
        peer.alt_svc_ = "h3=\":" + std::to_string(alt_port) + "\"";
        if (mode == 2) {
            peer.extra_alt_svc_ = {"clear"};
        }
        std::vector<std::uint16_t> validated_ports;
        ruvia::http_client_config cfg{.base_url_ = mode == 1 ? "https://" : "https://origin.example", .connect_timeout_ = 300ms, .request_timeout_ = 5s, .versions_ = {.http2_ = false, .http3_ = true}};
        cfg.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = id.ca_file_};
        if (mode != 1) {
            cfg.dial_host_ = "127.0.0.1";
            cfg.dial_port_ = peer.port();
        } else {
            cfg.address_validator_ = std::make_shared<const ruvia::http_client_address_validator>([&](const ruvia::ip_address&, ruvia::port_number p) {
                validated_ports.push_back(p.value());
                return true;
            });
        }
        const auto make_opts = [&]() {
            ruvia::http_client_request_options o;
            if (mode == 1) {
                o.authority_ = "origin.example";
                o.dial_host_ = "127.0.0.1";
                o.dial_port_ = ruvia::port_number(peer.port());
            }
            return o;
        };
        run_client(att, {&peer}, cfg, [&](ruvia::http_client& client, const ruvia::worker_ref& worker) -> ruvia::task<void> {
            auto r1 = unwrap_client(co_await client.executor().get("/learn").configure(make_opts()).send());
            (void)unwrap_client(co_await r1.bytes());
            if (mode == 2) {
                peer.alt_svc_.clear();
                peer.extra_alt_svc_.clear();
                auto r2 = unwrap_client(co_await client.executor().get("/after-clear").send());
                (void)unwrap_client(co_await r2.bytes());
                (void)co_await ruvia::sleep_for(worker, 50ms);
                EXPECT_EQ(sink.datagrams(), 0U);
            } else {
                auto fb = unwrap_client(co_await client.executor().get("/fallback").configure(make_opts()).send());
                EXPECT_EQ(response_text(unwrap_client(co_await fb.bytes())), "/fallback");
                (void)co_await ruvia::sleep_for(worker, 100ms);
                EXPECT_NE(sink.datagrams(), 0U);
                if (mode == 0) {
                    const auto attempted = sink.datagrams();
                    for (int i = 0; i != 3; ++i) {
                        auto rested = unwrap_client(co_await client.executor().get("/rested").send());
                        (void)unwrap_client(co_await rested.bytes());
                    }
                    (void)co_await ruvia::sleep_for(worker, 100ms);
                    EXPECT_EQ(sink.datagrams(), attempted);
                }
            }
            co_await sink.close_and_wait(worker);
        });
        if (mode == 1) {
            EXPECT_NE(std::ranges::find(validated_ports, alt_port), validated_ports.end());
        }
    }
    // 2. Candidate selection, IPv6, max_entries, Age/ma expiration, and clear.
    check_alt_svc(R"(w%3Dx="alt.example:443", h3="127.0.0.2:+port+"; ext="a,b;c")", "127.0.0.2");
    check_alt_svc(R"(h3="[::1]:+port+")", "::1");
    check_alt_svc(R"(h3=":+port+", h3="127.0.0.2:+port+")", "127.0.0.1", std::nullopt, {}, 1);
    check_alt_svc(R"(h3=":+port+"; ma=60)", std::nullopt, 120);
    check_alt_svc(R"(h3=":+port+"; ma=3600; persist=1)", std::nullopt, std::nullopt, "clear");
}
#endif

TEST(Ruvia, http_client_connection_limits_lifo_reuse_and_worker_idle_bound) {
    using namespace origin_routing_tests;
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto att = ruvia::worker_attachment(io);
    routing_peer p1(io, nullptr);
    const auto u1 = make_url(p1.port());
    // 1. max_open, acquire timeout, max_idle_http1 eviction, close_connection.
    run_client(att, {&p1}, {.base_url_ = u1, .connection_limits_ = {.max_open_ = 2, .max_idle_http1_ = 1, .max_idle_multiplexed_ = 0}, .request_timeout_ = 5s}, [&](ruvia::http_client& client, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        auto ref = client.executor();
        std::optional<std::uint64_t> id1, id2;
        ruvia::task_group held(worker);
        const auto hold = [](ruvia::http_executor r, std::optional<std::uint64_t>& id) -> ruvia::task<void> {
            auto resp = unwrap_client(co_await r.get("/hold").send());
            id = resp.connection_info().id_;
            (void)unwrap_client(co_await resp.bytes());
        };
        held.spawn(hold(ref, id1));
        held.spawn(hold(ref, id2));
        while (p1.held_ != 2) {
            (void)co_await ruvia::sleep_for(worker, 1ms);
        }
        const auto late = co_await ref.get("/late").configure({.timeouts_ = {.acquire_ = 50ms}}).send();
        EXPECT_TRUE(!late && late.error().code() == std::make_error_code(std::errc::timed_out) && !late.error().request_written());
        p1.release();
        co_await held.join();
        for (int i = 0; i != 1000 && ref.stats().open_connections_ != 1; ++i) {
            (void)co_await ruvia::sleep_for(worker, 1ms);
        }
        auto reused = unwrap_client(co_await ref.get("/reuse").send());
        EXPECT_TRUE(reused.connection_info().reused_);
        const auto kept = reused.connection_info().id_;
        (void)unwrap_client(co_await reused.bytes());
        EXPECT_TRUE(ref.close_connection(kept));
        for (int i = 0; i != 1000 && ref.stats().open_connections_ != 0; ++i) {
            (void)co_await ruvia::sleep_for(worker, 1ms);
        }
        EXPECT_EQ(ref.stats().open_connections_, 0U);
    });

    // 2. Worker-level max_idle_http1 spans aliases.
    decltype(auto) io2 = ruvia::test::new_test_io_context();
    auto att2 = ruvia::worker_attachment(io2);
    routing_peer a1(io2, nullptr), a2(io2, nullptr);
    const auto ua1 = make_url(a1.port()), ua2 = make_url(a2.port());
    const std::array configs{ruvia::http_client_config{.alias_ = "first", .base_url_ = ua1}, ruvia::http_client_config{.alias_ = "second", .base_url_ = ua2}};
    run_clients(att2, {&a1, &a2}, configs, {.max_idle_http1_ = 1}, [&](ruvia::http_client& client, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        auto r1 = unwrap_client(co_await client.executor("first").get("/a").send());
        (void)unwrap_client(co_await r1.bytes());
        auto r2 = unwrap_client(co_await client.executor("second").get("/b").send());
        (void)unwrap_client(co_await r2.bytes());
        for (int i = 0; i != 200 && client.executor("first").stats().open_connections_ != 0; ++i) {
            (void)co_await ruvia::sleep_for(worker, 5ms);
        }
        EXPECT_EQ(client.executor("first").stats().open_connections_, 0U);
        EXPECT_EQ(client.executor("second").stats().idle_connections_, 1U);
    });
}

TEST(Ruvia, http_client_upgrade_tunnels_follow_their_own_idle_timeout) {
    using namespace origin_routing_tests;
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto att = ruvia::worker_attachment(io);
    routing_peer peer(io, nullptr);
    const auto base_url = make_url(peer.port());
    run_client(att, {&peer}, {.base_url_ = base_url, .read_timeout_ = 50ms, .request_timeout_ = 5s}, [&](ruvia::http_client& client, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        const auto upgrade = [&](ruvia::http_client_tunnel_config t) {
            return client.executor().get("/chat").set_header("Connection", "Upgrade").set_header("Upgrade", "chat").upgrade(t);
        };
        if (auto opened = unwrap_client(co_await upgrade({})); auto* t = opened.tunnel()) {
            (void)co_await ruvia::sleep_for(worker, 150ms);
            check_client(co_await t->stream().write(std::string_view("ping")));
            EXPECT_EQ(unwrap_client(co_await t->stream().read_text()), std::optional<std::string_view>("ping"));
        } else {
            ADD_FAILURE();
        }
        if (auto opened = unwrap_client(co_await upgrade({.idle_timeout_ = 150ms})); auto* t = opened.tunnel()) {
            for (int r = 0; r != 2; ++r) {
                (void)co_await ruvia::sleep_for(worker, 75ms);
                check_client(co_await t->stream().write(std::string_view("tick")));
                EXPECT_EQ(unwrap_client(co_await t->stream().read_text()), std::optional<std::string_view>("tick"));
            }
            EXPECT_EQ(co_await system_error_code(t->stream().read()), std::make_error_code(std::errc::timed_out));
        } else {
            ADD_FAILURE();
        }
    });
}

TEST(Ruvia, http_client_redirect_ranking_dynamic_host_tracking_and_origin_less_alias) {
    using namespace origin_routing_tests;
    // 1. Equivalent IPv6 origins ranked by TLS profile then registration order.
    {
        ruvia::test::tls_identity id("source.example", "DNS:source.example,DNS:fallback.example");
        decltype(auto) io = ruvia::test::new_test_io_context();
        auto att = ruvia::worker_attachment(io);
        routing_peer src(io, &id.context_), dst(io, &id.context_);
        src.redirect_location_ = "https://[2001:0db8:0:0:0:0:0:1]:443/landing";
        const auto mk = [&](std::string_view a, std::string_view u, const routing_peer& p, std::string_view sni) {
            return ruvia::http_client_config{.alias_ = std::string(a), .base_url_ = std::string(u), .dial_host_ = "127.0.0.1", .dial_port_ = p.port(), .versions_ = {.http2_ = false}, .tls_ = {.options_ = {.trust_ = ruvia::tls_ca_file{.path_ = id.ca_file_}, .server_name_ = std::string(sni)}}};
        };
        const std::array cfgs{mk("default", "https://source.example", src, "source.example"), mk("fallback", "https://[2001:0db8:0:0:0:0:0:1]", dst, "fallback.example"), mk("z-first", "https://[2001:db8::1]", dst, "source.example"), mk("a-second", "https://[2001:0db8:0:0:0:0:0:1]", dst, "source.example")};
        run_clients(att, {&src, &dst}, cfgs, {}, [&](ruvia::http_client& client, const ruvia::worker_ref&) -> ruvia::task<void> {
            for (const auto alias : {"a-second", "z-first", "fallback"}) {
                auto r = unwrap_client(co_await client.executor().get("/redirect").send());
                EXPECT_EQ(response_text(unwrap_client(co_await r.bytes())), "/landing");
                EXPECT_TRUE(client.remove(alias));
            }
        });
        ASSERT_EQ(dst.connections_.size(), 2U);
        EXPECT_EQ(dst.connections_[0].server_name_, "source.example");
        EXPECT_EQ(dst.connections_[1].server_name_, "fallback.example");
    }

    // 2. Registered URI host tracking across dynamic upsert/remove.
    {
        decltype(auto) io = ruvia::test::new_test_io_context();
        auto att = ruvia::worker_attachment(io);
        routing_peer src(io, nullptr), dst(io, nullptr);
        const auto src_url = make_url(src.port());
        run_client(att, {&src, &dst}, {.base_url_ = src_url}, [&](ruvia::http_client& client, const ruvia::worker_ref&) -> ruvia::task<void> {
            const auto chk = [&](std::string_view loc, ruvia::http_status_code st) -> ruvia::task<void> {
                src.redirect_location_ = loc;
                auto r = unwrap_client(co_await client.executor().get("/redirect").send());
                EXPECT_EQ(r.status(), st) << loc;
                (void)unwrap_client(co_await r.bytes());
            };
            ruvia::http_client_config target{.alias_ = "target", .base_url_ = "http://v1.example", .dial_host_ = "127.0.0.1", .dial_port_ = dst.port()};
            co_await client.upsert(target);
            co_await chk("http://%56%31.Example:80/hit", ruvia::http_status::ok);
            co_await chk("http://v1.example:0/bad", ruvia::http_status::found);
            target.base_url_ = "http://new.example:8080";
            co_await client.upsert(target);
            co_await chk("http://v1.example/old", ruvia::http_status::found);
            co_await chk("http://New.Example:8080/new", ruvia::http_status::ok);
            target.base_url_ = "http://";
            target.address_validator_ = std::make_shared<const ruvia::http_client_address_validator>([](const ruvia::ip_address& ip, ruvia::port_number) {
                return ip.is_loopback();
            });
            co_await client.upsert(target);
            co_await chk("http://new.example:8080/removed", ruvia::http_status::found);
        });
    }

    // 3. Origin-less alias validation & per-request authority routing.
    {
        decltype(auto) io = ruvia::test::new_test_io_context();
        auto att = ruvia::worker_attachment(io);
        const auto loopback = std::make_shared<const ruvia::http_client_address_validator>([](const ruvia::ip_address& ip, ruvia::port_number) {
            return ip == *ruvia::ip_address::try_parse("127.0.0.1");
        });
        EXPECT_THROW(ruvia::http_client(att.worker(), {.base_url_ = "http://"}), std::invalid_argument);
        EXPECT_THROW(ruvia::http_client(att.worker(), {.base_url_ = "https://", .address_validator_ = loopback, .received_cookies_ = ruvia::http_client_received_cookie_policy::retain_and_send}), std::invalid_argument);
        EXPECT_THROW(ruvia::http_client(att.worker(), {.base_url_ = "http:///", .address_validator_ = loopback}), std::invalid_argument);

        routing_peer p1(io, nullptr), p2(io, nullptr);
        const auto a1 = "127.0.0.1:" + std::to_string(p1.port()), a2 = "127.0.0.1:" + std::to_string(p2.port());
        p1.redirect_location_ = "http://" + a2 + "/landing";
        run_client(att, {&p1, &p2}, {.base_url_ = "http://", .address_validator_ = loopback, .request_timeout_ = 5s}, [&](ruvia::http_client& client, const ruvia::worker_ref&) -> ruvia::task<void> {
            const auto ref = client.executor();
            EXPECT_THROW((void)ref.dns_snapshot(), std::logic_error);
            EXPECT_THROW((void)ref.refresh_dns(), std::logic_error);
            EXPECT_THROW((void)ref.resolve_dns(), std::logic_error);
            EXPECT_TRUE(co_await throws_on_await<std::invalid_argument>(ref.get("/").send()));
            auto r1 = unwrap_client(co_await ref.get("/direct").configure(route(a1)).send());
            EXPECT_EQ(response_text(unwrap_client(co_await r1.bytes())), "/direct");
            EXPECT_EQ(co_await client_error_code(ref.get("/").configure(route("127.0.0.2:" + std::to_string(p1.port()))).send()), ruvia::make_error_code(ruvia::http_client_errc::resolve_failed));
            EXPECT_EQ(unwrap_client(co_await ref.get("/redirect").configure(route(a1)).send()).status().value(), 302U);
            auto followed = unwrap_client(co_await ref.get("/redirect").configure(route(a1)).on_redirect([](const ruvia::http_client_redirect_hop&, ruvia::stop_token) -> ruvia::task<bool> {
                co_return true;
            }).send());
            EXPECT_EQ(response_text(unwrap_client(co_await followed.bytes())), "/landing");

            ruvia::http_client_config dynamic_port{.base_url_ = "http://", .dial_host_ = "127.0.0.1", .address_validator_ = loopback};
            co_await client.upsert(dynamic_port);
            const auto by_host = client.executor();
            EXPECT_THROW((void)by_host.dns_snapshot(), std::logic_error);
            EXPECT_THROW((void)by_host.refresh_dns(), std::logic_error);
            EXPECT_THROW(by_host.update_dns({ruvia::ip_endpoint(ruvia::ip_address("127.0.0.1"), p1.port())}), std::logic_error);
            const auto addresses = unwrap_client(co_await by_host.resolve_dns());
            EXPECT_TRUE(addresses.size() == 1 && addresses.front() == ruvia::ip_address("127.0.0.1"));
        });
    }
}

TEST(Ruvia, http_client_redirect_hop_observation_and_streaming_upload_redirect_deadline) {
    using namespace origin_routing_tests;
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto att = ruvia::worker_attachment(io);
    routing_peer p1(io, nullptr), p2(io, nullptr);
    const auto u1 = make_url(p1.port()), u2 = make_url(p2.port());
    const std::string final_target = "/final/" + std::string(512, 'x') + "?q=1";
    p1.redirect_location_ = u2 + final_target;
    const std::array cfgs{ruvia::http_client_config{.alias_ = "default", .base_url_ = u1, .request_timeout_ = 200ms}, ruvia::http_client_config{.alias_ = "second", .base_url_ = u2}};
    run_clients(att, {&p1, &p2}, cfgs, {}, [&](ruvia::http_client& client, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        const auto ref = client.executor();
        std::vector<std::string> observed;
        auto up = unwrap_client(co_await ref.with_options({.timeout_ = 5s}).post("/drain-redirect").on_redirect([&](const ruvia::http_client_redirect_hop& hop) {
            observed.emplace_back(hop.target_url());
            EXPECT_TRUE(hop.hop_index() == 0U && hop.cross_origin() && hop.status().value() == 302U);
            return true;
        }).upload());
        check_client(co_await up.body().write("upload"));
        check_client(co_await up.body().finish());
        auto resp = unwrap_client(co_await up.response());
        EXPECT_EQ(response_text(unwrap_client(co_await resp.bytes())), final_target);
        EXPECT_EQ(observed, std::vector<std::string>{u2 + final_target});

        auto early = unwrap_client(co_await ref.with_options({.timeout_ = 5s}).post("/redirect").upload());
        auto early_r = unwrap_client(co_await early.response());
        EXPECT_FALSE(early.body().writable());
        EXPECT_EQ(response_text(unwrap_client(co_await early_r.bytes())), final_target);

        // Upload redirect preserves original configured request_timeout_ (200ms).
        auto slow_up = unwrap_client(co_await ref.with_options({.timeout_ = 5s}).post("/drain-redirect").upload());
        check_client(co_await slow_up.body().finish());
        (void)co_await ruvia::sleep_for(worker, 350ms);
        EXPECT_EQ(co_await client_error_code(slow_up.response({.timeout_ = 5s})), std::make_error_code(std::errc::timed_out));

        // Subsequent hop failure reports redirect_hops() == 1.
        p2.stop();
        const auto failed = co_await ref.with_options({.timeout_ = 5s}).get("/redirect").configure({.fresh_connection_ = true}).on_redirect([](const ruvia::http_client_redirect_hop&) {
            return true;
        }).send();
        EXPECT_TRUE(!failed && failed.error().followed_redirect() && failed.error().redirect_hops() == 1U);
    });
}

TEST(Ruvia, http_client_upload_redirect_cannot_start_after_pool_shutdown) {
    using namespace origin_routing_tests;
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto att = ruvia::worker_attachment(io);
    routing_peer peer(io, nullptr);
    peer.redirect_location_ = "/landing";
    run_client(att, {&peer}, {.base_url_ = make_url(peer.port()), .connection_limits_ = {.max_open_ = 1}, .request_timeout_ = 5s}, [](ruvia::http_client& client, const ruvia::worker_ref&) -> ruvia::task<void> {
        auto final = unwrap_client(co_await client.executor().post("/drain-no-location").upload());
        check_client(co_await final.body().finish());
        auto up = unwrap_client(co_await client.executor().post("/drain-redirect").upload());
        check_client(co_await up.body().finish());
        // Reuse of the only connection proves both first hops completed without
        // starting response(), which would also launch the redirect.
        (void)co_await get(client, "/barrier", {}, true);
        co_await client.shutdown();
        EXPECT_EQ(co_await client_error_code(up.response()), ruvia::make_error_code(ruvia::http_client_errc::closing));
        auto response = unwrap_client(co_await final.response());
        EXPECT_EQ(response.status(), ruvia::http_status::found);
        EXPECT_FALSE(response.header("Location"));
        EXPECT_EQ(response_text(unwrap_client(co_await response.bytes())), "final");
    });
}

TEST(Ruvia, http_client_upload_redirect_stops_at_later_origin_when_owner_retires) {
    using namespace origin_routing_tests;
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto att = ruvia::worker_attachment(io);
    routing_peer source(io, nullptr), destination(io, nullptr);
    const auto first = make_url(source.port()), second = make_url(destination.port());
    source.redirect_location_ = second + "/redirect";
    destination.redirect_location_ = "/landing";
    const std::array configs{ruvia::http_client_config{.alias_ = "source", .base_url_ = first}, ruvia::http_client_config{.alias_ = "destination", .base_url_ = second}};
    run_clients(att, {&source, &destination}, configs, {}, [](ruvia::http_client& client, const ruvia::worker_ref&) -> ruvia::task<void> {
        auto upload = unwrap_client(co_await client.executor("source").post("/drain-redirect").on_redirect([&client](const ruvia::http_client_redirect_hop& hop, ruvia::stop_token policy) -> ruvia::task<bool> {
            if (hop.hop_index() == 0) {
                co_return true;
            }
            EXPECT_TRUE(client.remove("source"));
            EXPECT_TRUE(policy.stop_requested());
            co_return false;
        }).upload());
        check_client(co_await upload.body().finish());
        const auto result = co_await upload.response();
        EXPECT_FALSE(result);
        if (!result) {
            EXPECT_EQ(result.error().code(), std::make_error_code(std::errc::operation_canceled));
            EXPECT_EQ(result.error().redirect_hops(), 1U);
        }
        auto next = unwrap_client(co_await client.executor("destination").get("/next").send());
        EXPECT_EQ(response_text(unwrap_client(co_await next.bytes())), "/next");
    });
}

TEST(Ruvia, http_client_upload_redirect_survives_interrupted_response_waits) {
    using namespace origin_routing_tests;
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto att = ruvia::worker_attachment(io);
    routing_peer peer(io, nullptr);
    peer.redirect_location_ = "/landing";
    run_client(att, {&peer}, {.base_url_ = make_url(peer.port()), .request_timeout_ = 5s}, [](ruvia::http_client& client, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        ruvia::stop_source waiter;
        ruvia::stop_source resume;
        int calls = 0;
        auto up = unwrap_client(co_await client.executor().post("/drain-redirect").on_redirect([&calls, &waiter, &worker, &resume](const ruvia::http_client_redirect_hop&, ruvia::stop_token policy) -> ruvia::task<bool> {
            ++calls;
            waiter.request_stop();
            EXPECT_EQ(co_await ruvia::sleep_for(worker, 2s, resume.token()), ruvia::sleep_status::cancelled);
            EXPECT_FALSE(policy.stop_requested());
            co_return true;
        }).upload());
        check_client(co_await up.body().finish());
        EXPECT_EQ(co_await client_error_code(up.response({.stop_token_ = waiter.token()})), std::make_error_code(std::errc::operation_canceled));
        EXPECT_EQ(co_await client_error_code(up.response({.timeout_ = 5ms})), std::make_error_code(std::errc::timed_out));
        resume.request_stop();
        auto response = unwrap_client(co_await up.response());
        EXPECT_EQ(response_text(unwrap_client(co_await response.bytes())), "/landing");
        EXPECT_EQ(calls, 1);

        ruvia::stop_source request;
        auto cancelled = co_await client.executor().with_options({.stop_token_ = request.token()}).get("/redirect").on_redirect([&request](const ruvia::http_client_redirect_hop&) {
            request.request_stop();
            return false;
        }).send();
        EXPECT_FALSE(cancelled);
        if (!cancelled) {
            EXPECT_EQ(cancelled.error().code(), std::make_error_code(std::errc::operation_canceled));
            EXPECT_NE(cancelled.error().connection_info(), nullptr);
        }
    });
}

TEST(Ruvia, http_client_dns_replacement_during_connect_prevents_stale_reuse) {
    using namespace origin_routing_tests;
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto att = ruvia::worker_attachment(io);
    routing_peer original(io, nullptr), replacement(io, nullptr);
    const auto url = make_url(original.port());
    run_client(att, {&original, &replacement}, {.base_url_ = url, .request_timeout_ = 3s, .versions_ = {.http2_ = false}}, [&](ruvia::http_client& client, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        const auto origin = client.executor();
        const auto first = [&origin, &original]() -> ruvia::task<void> {
            auto response = unwrap_client(co_await origin.get("/first").send());
            EXPECT_EQ(response.connection_info().remote_.port(), original.port());
            EXPECT_EQ(response_text(unwrap_client(co_await response.bytes())), "/first");
        };
        // The numeric endpoint is selected inline. The same worker cannot
        // deliver the async connect completion until we suspend at join().
        ruvia::task_group requests(worker);
        requests.spawn(first());
        origin.update_dns({ruvia::ip_endpoint(ruvia::ip_address("127.0.0.1"), replacement.port())});
        co_await requests.join();

        auto response = unwrap_client(co_await origin.get("/second").send());
        EXPECT_EQ(response.connection_info().remote_.port(), replacement.port());
        EXPECT_EQ(response_text(unwrap_client(co_await response.bytes())), "/second");
    });
}

TEST(Ruvia, http_client_dns_validation_observes_cancellation_before_publication) {
    using namespace origin_routing_tests;
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto att = ruvia::worker_attachment(io);
    std::optional<ruvia::stop_source> stop;
    auto validator = std::make_shared<const ruvia::http_client_address_validator>([&stop](const ruvia::ip_address&, ruvia::port_number) {
        stop->request_stop();
        return true;
    });
    run_client(att, {}, {.base_url_ = "http://127.0.0.1", .address_validator_ = std::move(validator)}, [&stop](ruvia::http_client& client, const ruvia::worker_ref&) -> ruvia::task<void> {
        const auto executor = client.executor();
        const auto before = executor.dns_snapshot();
        const auto refreshed = co_await executor.with_options({.stop_token_ = stop.emplace().token()}).refresh_dns();
        EXPECT_TRUE(!refreshed && refreshed.error().code() == std::errc::operation_canceled);
        EXPECT_EQ(executor.dns_snapshot(), before);
        const auto resolved = co_await executor.resolve_dns("127.0.0.2", {.stop_token_ = stop.emplace().token()});
        EXPECT_TRUE(!resolved && resolved.error().code() == std::errc::operation_canceled);
        const auto request = co_await executor.with_options({.stop_token_ = stop.emplace().token()}).get("/cancel").send();
        EXPECT_TRUE(!request && request.error().code() == std::errc::operation_canceled);
        EXPECT_EQ(executor.dns_snapshot(), before);
    });
}

TEST(Ruvia, http_client_dials_snapshot_replaced_during_address_validation) {
    using namespace origin_routing_tests;
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto att = ruvia::worker_attachment(io);
    routing_peer original(io, nullptr), replacement(io, nullptr);
    std::optional<ruvia::http_executor> executor;
    auto validator = std::make_shared<const ruvia::http_client_address_validator>([&executor, &original, &replacement](const ruvia::ip_address& address, ruvia::port_number port) {
        if (port.value() == original.port()) {
            const std::array endpoints{ruvia::ip_endpoint(address, replacement.port())};
            executor->update_dns(endpoints);
        }
        return true;
    });
    run_client(att, {&original, &replacement}, {.base_url_ = make_url(original.port()), .address_validator_ = std::move(validator), .request_timeout_ = 3s}, [&executor, &original, &replacement](ruvia::http_client& client, const ruvia::worker_ref&) -> ruvia::task<void> {
        executor.emplace(client.executor());
        auto response = unwrap_client(co_await executor->get("/updated").send());
        EXPECT_EQ(response.connection_info().remote_.port(), replacement.port());
        EXPECT_EQ(response_text(unwrap_client(co_await response.bytes())), "/updated");

        // A nested update also wins over an explicit outer update.
        executor->update_dns({ruvia::ip_endpoint(ruvia::ip_address("127.0.0.1"), original.port())});
        const auto snapshot = executor->dns_snapshot();
        EXPECT_TRUE(snapshot.size() == 1U && snapshot.front().port().value() == replacement.port());
        executor.reset();
    });
}

TEST(Ruvia, http_client_dns_snapshot_refresh_concurrency_resolve_and_off_worker_rejection) {
    using namespace origin_routing_tests;
    // 1. Dial-host capitalization preserves DNS snapshot.
    {
        decltype(auto) io = ruvia::test::new_test_io_context();
        auto att = ruvia::worker_attachment(io);
        routing_peer orig(io, nullptr), snap(io, nullptr);
        run_client(att, {&orig, &snap}, {.base_url_ = "http://alias.example", .dial_host_ = "::ffff:127.0.0.1", .dial_port_ = orig.port(), .request_timeout_ = 3s, .versions_ = {.http2_ = false}}, [&](ruvia::http_client& client, const ruvia::worker_ref&) -> ruvia::task<void> {
            const std::array eps{ruvia::ip_endpoint(ruvia::ip_address("127.0.0.1"), snap.port())};
            client.executor().update_dns(eps);
            ruvia::http_client_request_options o;
            o.dial_host_ = "::FFFF:127.0.0.1";
            auto r1 = unwrap_client(co_await client.executor().get("/first").configure(std::move(o)).send());
            EXPECT_EQ(r1.connection_info().remote_.port(), snap.port());
            (void)unwrap_client(co_await r1.bytes());
            EXPECT_EQ(co_await get(client, "/second", {}, true), r1.connection_info().id_);
        });
        EXPECT_TRUE(orig.connections_.empty());
    }

    // 2. Refresh retires moved connections, concurrency bounded per worker, non-destructive resolve & tight timeout.
    ruvia::blocking_pool lookups({.thread_count_ = 1});
    {
        decltype(auto) io = ruvia::test::new_test_io_context();
        auto att = ruvia::worker_attachment(io, {.blocking_pool_ = &lookups});
        routing_peer peer(io, nullptr), moved_peer(io, nullptr);
        const auto base_url = make_url(peer.port(), false, "localhost");
        const std::array cfgs{
            ruvia::http_client_config{.alias_ = "first", .base_url_ = base_url, .dns_refresh_interval_ = 25ms, .request_timeout_ = 5s},
            ruvia::http_client_config{.alias_ = "second", .base_url_ = base_url, .dns_refresh_interval_ = 25ms, .request_timeout_ = 5s},
        };
        run_clients(att, {&peer, &moved_peer}, cfgs, {.max_concurrent_dns_refreshes_ = 1}, [&](ruvia::http_client& client, const ruvia::worker_ref& worker) -> ruvia::task<void> {
            auto f = client.executor("first"), s = client.executor("second");
            EXPECT_THROW((void)f.resolve_dns("host:80"), std::invalid_argument);
            EXPECT_THROW((void)ruvia::resolve_dns(worker, "bad..name"), std::invalid_argument);
            (void)co_await ruvia::sleep_for(worker, 100ms);
            EXPECT_EQ(f.stats().dns_refreshes_, 0U);

            const std::array moved{ruvia::ip_endpoint(ruvia::ip_address("127.0.0.1"), moved_peer.port())};
            f.update_dns(moved);
            auto r1 = unwrap_client(co_await f.get("/first").send());
            EXPECT_EQ(r1.connection_info().remote_.port(), moved_peer.port());
            (void)unwrap_client(co_await r1.bytes());
            // Non-destructive resolve does not retire active connection.
            const auto resolved = unwrap_client(co_await f.resolve_dns());
            EXPECT_TRUE(!resolved.empty() && std::ranges::is_sorted(resolved));
            EXPECT_EQ(unwrap_client(co_await ruvia::resolve_dns(worker, "localhost")), resolved);
            EXPECT_EQ(unwrap_client(co_await ruvia::resolve_dns(att.worker(), "127.0.0.1")).size(), 1U);

            // Periodic refresh retires moved connection.
            for (int i = 0; i != 400 && !moved_peer.connections_[0].closed_; ++i) {
                (void)co_await ruvia::sleep_for(worker, 5ms);
            }
            EXPECT_TRUE(moved_peer.connections_[0].closed_);

            auto r2 = unwrap_client(co_await s.get("/b").send());
            (void)unwrap_client(co_await r2.bytes());
            const auto total_started = [&] {
                return f.stats().dns_refreshes_ + s.stats().dns_refreshes_;
            };
            const auto base = total_started();
            std::promise<void> release;
            auto released = release.get_future();
            ruvia::task_group blocker(worker);
            blocker.spawn([](ruvia::worker_ref owner, std::future<void>& gate) -> ruvia::task<void> {
                (void)co_await ruvia::run_blocking(std::move(owner), [&gate] {
                    gate.wait();
                });
            }(worker, released));
            for (int i = 0; i != 200 && total_started() == base; ++i) {
                (void)co_await ruvia::sleep_for(worker, 5ms);
            }
            (void)co_await ruvia::sleep_for(worker, 150ms);
            EXPECT_EQ(total_started() - base, 1U);
            release.set_value();
            co_await blocker.join();
        });
    }

    // 3. Fresh loop (uncached localhost): tight relative timeout is not relaxed by far absolute deadline.
    {
        decltype(auto) io = ruvia::test::new_test_io_context();
        auto att = ruvia::worker_attachment(io, {.blocking_pool_ = &lookups});
        routing_peer peer(io, nullptr, "0.0.0.0");
        const auto base_url = make_url(peer.port(), false, "localhost");
        run_client(att, {&peer}, {.base_url_ = base_url}, [&](ruvia::http_client& client, const ruvia::worker_ref&) -> ruvia::task<void> {
            std::promise<void> release;
            EXPECT_TRUE(lookups.post([released = release.get_future()]() mutable {
                (void)released.wait_for(5s);
            }).accepted());
            const auto timed = co_await client.executor().with_options({.timeout_ = 150ms}).resolve_dns("localhost", {.timeout_ = ruvia::operation_timeout(std::chrono::steady_clock::now() + 1h)});
            release.set_value();
            EXPECT_TRUE(!timed && timed.error().code() == std::make_error_code(std::errc::timed_out));
        });
    }

    // 4. Off-worker resolve_dns throws logic_error.
    ruvia::test::run_on_loop([&lookups](const ruvia::worker_ref& loop) -> ruvia::task<void> {
        return [](ruvia::worker_ref loop_ref, ruvia::blocking_pool& pool) -> ruvia::task<void> {
            co_await with_http_client(loop_ref, {.base_url_ = "http://127.0.0.1:8089"}, [&](ruvia::http_client& client) -> ruvia::task<void> {
                auto ref = client.executor();
                std::exception_ptr fail;
                {
                    std::jthread t2([&] {
                        try {
                            ruvia::test::run_on_loop([&ref](const ruvia::worker_ref&) -> ruvia::task<void> {
                                return [](ruvia::http_executor& r) -> ruvia::task<void> {
                                    EXPECT_THROW((void)co_await r.resolve_dns("localhost"), std::logic_error);
                                    co_return;
                                }(ref);
                            }, {.blocking_pool_ = &pool});
                        } catch (...) {
                            fail = std::current_exception();
                        }
                    });
                }
                if (fail) {
                    std::rethrow_exception(fail);
                }
                co_return;
            });
        }(loop, lookups);
    }, {.blocking_pool_ = &lookups});
    lookups.join();
}

#if defined(RUVIA_ENABLE_HTTP3)
TEST(Ruvia, http3_client_tunnels_preserve_request_timeout_while_websockets_are_exempt) {
    using namespace origin_routing_tests;
    ruvia::blocking_pool prep({.thread_count_ = 1});
    const ruvia::test::tls_identity id("localhost", "DNS:localhost,IP:127.0.0.1");
    ruvia::test::run_on_loop([&](asio::io_context& io, const ruvia::worker_ref& loop, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        return [](asio::io_context& io_ref, ruvia::worker_ref loop_ref, ruvia::worker_ref w, const ruvia::test::tls_identity& identity) -> ruvia::task<void> {
            ruvia::test::tcp_port_reservation https_port(io_ref);
            ruvia::test::udp_port_reservation http3_port(io_ref);
            ruvia::http_server server(loop_ref, {.request_stream_ = [](ruvia::request_stream& s) -> ruvia::task<void> {
                if (s.request().protocol() == "websocket") {
                    auto acc = co_await s.accept_websocket();
                    if (auto* ws = acc.session()) {
                        while (const auto m = unwrap_client(co_await ws->read())) {
                            check_client(co_await ws->text(m->text()));
                        }
                    }
                } else if (s.tunnel_requested()) {
                    auto accepted = co_await s.accept_tunnel();
                    auto& t = accepted.tunnel();
                    for (;;) {
                        const auto chunk = co_await t.read_text();
                        if (!chunk) {
                            // The request deadline resets CONNECT, not the whole connection.
                            EXPECT_EQ(chunk.error(), std::make_error_code(std::errc::connection_reset));
                            co_return;
                        }
                        if (!*chunk) {
                            check_client(co_await t.finish());
                            co_return;
                        }
                        check_client(co_await t.write(std::string(**chunk)));
                    }
                }
            }});
            server.append_listener({.address_ = "127.0.0.1", .service_ = ruvia::https_service{.port_ = https_port.endpoint().port(), .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.identity_ = {.source_ = ruvia::tls_identity_files{.certificate_chain_file_ = identity.ca_file_, .private_key_file_ = identity.private_key_file()}}}}}, .dispatch_ = ruvia::http_dispatch::request_stream, .transport_ = ruvia::http3_service{.port_ = http3_port.endpoint().port()}}});
            std::exception_ptr fail;
            try {
                co_await server.start();
                const auto url = make_url(http3_port.endpoint().port(), true);
                ruvia::http_client_config cfg{.base_url_ = url, .read_timeout_ = 50ms, .request_timeout_ = 250ms, .versions_ = {.http1_ = false, .http2_ = false, .http3_ = true}};
                cfg.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = identity.ca_file_};
                co_await with_http_client(loop_ref, cfg, [&](ruvia::http_client& client) -> ruvia::task<void> {
                    if (auto opened = unwrap_client(co_await client.executor().connect("echo.test:443").open()); auto* t = opened.tunnel()) {
                        EXPECT_EQ(t->protocol_version(), ruvia::http_protocol_version::http3);
                        (void)co_await ruvia::sleep_for(w, 100ms);
                        check_client(co_await t->stream().write(std::string_view("ping")));
                        EXPECT_EQ(unwrap_client(co_await t->stream().read_text()), std::optional<std::string_view>("ping"));
                        EXPECT_EQ(co_await system_error_code(t->stream().read()), std::make_error_code(std::errc::timed_out));
                    } else {
                        ADD_FAILURE();
                    }
                    auto ws = unwrap_client(co_await client.executor().websocket("/ws").connect());
                    (void)co_await ruvia::sleep_for(w, 350ms);
                    check_client(co_await ws.text("alive"));
                    const auto reply = unwrap_client(co_await ws.read());
                    EXPECT_TRUE(reply && reply->text() == "alive");
                    check_client(co_await ws.close());
                });
            } catch (...) {
                fail = std::current_exception();
            }
            co_await server.shutdown();
            if (fail) {
                std::rethrow_exception(fail);
            }
        }(io, loop, worker, id);
    }, {.blocking_pool_ = &prep});
    prep.join();
}
#endif
