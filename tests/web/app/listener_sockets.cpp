#include <algorithm>
#include <functional>
#include <semaphore>
#include <variant>

#if !defined(_WIN32)
#include <cerrno>
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#if defined(__APPLE__)
#include <netinet/tcp.h>
#include <netinet/tcp_fsm.h>
#endif
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <asio/ip/address.hpp>
#include <asio/read_until.hpp>

#include "request_stream_fixture.h"
#include "ruvia/routes.h"
#if defined(RUVIA_ENABLE_HTTP3)
#include <asio/ip/udp.hpp>

#include "http3_test_client.h"
#endif

namespace listener_sockets_test {
using namespace std::chrono_literals;
using namespace request_stream_test;
using tls_stream = asio::ssl::stream<asio::ip::tcp::socket>;

worker_pool_fixture& controls() {
    static worker_pool_fixture rt(1, 2);
    return rt;
}
template <typename T>
T ctl(ruvia::task<T> task) {
    return controls().call0(std::move(task));
}
ruvia::worker_ref ctl_worker() {
    return controls().w0();
}
std::atomic<std::uint16_t> g_control_addition_port{0}, g_controlled_port{0};
std::binary_semaphore g_started{0};

#if !defined(_WIN32)
void close_sockets(const ruvia::listener_sockets& socks) {
    for (const auto* svc : {&socks.http_, &socks.https_, &socks.http3_}) {
        for (const auto fd : *svc) {
            (void)::close(fd);
        }
    }
}
#endif

struct running_app final {
    ruvia::application& app_;
    ruvia::test::app_run run_;
    explicit running_app(ruvia::application& app, bool wait_ctrl = true) :
        app_(app),
        run_(app) {
        EXPECT_TRUE(g_started.try_acquire_for(10s));
        if (wait_ctrl) {
            ruvia::test::wait_until([&app] {
                try {
                    ctl(app.remove_listener(ctl_worker(), {.address_ = "0.0.0.0", .port_ = 9}));
                } catch (const std::invalid_argument&) {
                    return true;
                } catch (const std::logic_error&) {
                }
                return false;
            }, 10s);
        }
    }
    ~running_app() {
        stop();
    }
    void stop() {
        app_.request_stop();
        run_.join();
    }
};

class listener_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.get("/hello", &listener_controller::hello);
        r.get("/control", &listener_controller::control);
        r.get("/listener-worker", &listener_controller::worker);
    }

private:
    ruvia::task<ruvia::http_response> hello(ruvia::buffered_context&) {
        co_return ruvia::response::text(std::string_view("hello"));
    }
    ruvia::task<ruvia::http_response> worker(ruvia::buffered_context& c) {
        co_return ruvia::response::text(std::to_string(c.worker().id()));
    }
    ruvia::task<ruvia::http_response> control(ruvia::buffered_context& c) {
        const ruvia::listener_endpoint ep{.address_ = "127.0.0.1", .port_ = g_controlled_port.load()};
#if !defined(_WIN32)
        close_sockets(co_await ruvia::app().duplicate_listener_sockets(c.worker(), ep));
#endif
        const auto port = g_control_addition_port.load();
        co_await ruvia::app().add_listener(c.worker(), {.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = port}});
        co_await ruvia::app().remove_listener(c.worker(), {.address_ = "127.0.0.1", .port_ = port});
#if defined(_WIN32)
        co_return ruvia::response::text("added removed");
#else
        co_return ruvia::response::text("added removed duplicated");
#endif
    }
};

void arm_start_hook(ruvia::application& app) {
    app.clear_routes().controller<listener_controller>().clear_start_hooks().add_start_hook([] {
        g_started.release();
    });
}

#if defined(_WIN32)
constexpr std::string_view expected_control_body = "added removed";
#else
constexpr std::string_view expected_control_body = "added removed duplicated";
#endif

asio::ip::tcp::endpoint loopback(std::uint16_t port) {
    return {asio::ip::address_v4::loopback(), port};
}
std::string plain_body(asio::io_context& io, const asio::ip::tcp::endpoint& ep, std::string_view target) {
    asio::ip::tcp::socket sock(io);
    asio::error_code ec;
    sock.connect(ep, ec);
    if (!ec) {
        asio::write(sock, asio::buffer("GET " + std::string(target) + " HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"), ec);
    }
    if (ec) {
        return {};
    }
    const auto resp = ruvia::test::read_to_end(sock, ec);
    const auto body = resp.find("\r\n\r\n");
    return body == std::string::npos ? std::string() : resp.substr(body + 4);
}
template <typename stream_t>
bool serves_hello(stream_t& s) {
    asio::error_code ec;
    asio::write(s, asio::buffer(std::string_view("GET /hello HTTP/1.1\r\nHost: localhost\r\n\r\n")), ec);
    std::string resp;
    if (!ec) {
        asio::read_until(s, asio::dynamic_buffer(resp), "\r\n\r\nhello", ec);
    }
    return !ec && resp.starts_with("HTTP/1.1 200 ");
}
std::unique_ptr<tls_stream> connect_tls(asio::io_context& io, asio::ssl::context& cli, const asio::ip::tcp::endpoint& ep) {
    return std::make_unique<tls_stream>(dial_tls_client(io, cli, ep, "localhost"));
}
std::string https_served_name(asio::io_context& io, asio::ssl::context& cli, const asio::ip::tcp::endpoint& ep) {
    try {
        const auto s = connect_tls(io, cli, ep);
        return serves_hello(*s) ? peer_cn(s->native_handle()) : std::string{};
    } catch (const std::exception&) {
        return {};
    }
}

ruvia::http_server_callbacks hello_callbacks(const ruvia::worker_ref&) {
    return {.request_stream_ = [](ruvia::request_stream& stream) -> ruvia::task<void> {
        stream.response().set(ruvia::response::text(std::string_view("hello")));
        co_return;
    }};
}

class fragmented_tcp final {
public:
    using lowest_layer_type = asio::ip::tcp::socket;
    using executor_type = lowest_layer_type::executor_type;
    explicit fragmented_tcp(asio::ip::tcp::socket s) :
        sock_(std::move(s)) {}
    executor_type get_executor() noexcept {
        return sock_.get_executor();
    }
    lowest_layer_type& lowest_layer() noexcept {
        return sock_;
    }
    const lowest_layer_type& lowest_layer() const noexcept {
        return sock_;
    }
    template <typename buf_t>
    std::size_t read_some(const buf_t& b, asio::error_code& ec) {
        return sock_.read_some(b, ec);
    }
    template <typename buf_t>
    std::size_t write_some(const buf_t& b, asio::error_code& ec) {
        if (prefix_ != 0) {
            --prefix_;
            std::this_thread::sleep_for(2ms);
            return sock_.write_some(asio::buffer(*asio::buffer_sequence_begin(b), 1), ec);
        }
        return sock_.write_some(b, ec);
    }

private:
    lowest_layer_type sock_;
    std::size_t prefix_{5};
};

bool trickled_until_closed(asio::ip::tcp::socket& s, std::chrono::milliseconds interval, std::chrono::seconds limit) {
    constexpr std::string_view head = "GET /hello HTTP/1.1\r\nHost: localhost\r\nX-Trickle: ";
    s.non_blocking(true);
    const auto dl = std::chrono::steady_clock::now() + limit;
    for (std::size_t i = 0; std::chrono::steady_clock::now() < dl; ++i) {
        const char ch = i < head.size() ? head[i] : 'a';
        asio::error_code ec;
        (void)s.write_some(asio::buffer(&ch, 1), ec);
        if (ec && ec != asio::error::would_block) {
            return true;
        }
        std::array<char, 256> buf{};
        (void)s.read_some(asio::buffer(buf), ec);
        if (ec == asio::error::eof || ec == asio::error::connection_reset) {
            return true;
        }
        std::this_thread::sleep_for(interval);
    }
    return false;
}

#if defined(RUVIA_ENABLE_HTTP3)
bool serves_hello(ruvia::test::http3_test_client& cli) {
    const auto r = cli.request("GET", "/hello");
    return r.status_ == 200 && r.body_ == "hello";
}
bool http3_serves(std::uint16_t port, const ruvia::test::tls_identity& id, std::chrono::milliseconds timeout = 3s) {
    try {
        ruvia::test::http3_test_client cli({asio::ip::address_v4::loopback(), port}, id.ca_file_, "localhost", timeout);
        return serves_hello(cli);
    } catch (const std::exception&) {
        return false;
    }
}

TEST(Ruvia, replacing_http3_preserves_established_sessions_and_switches_new_handshakes) {
    const ruvia::test::tls_identity first("before-switch", "DNS:localhost,IP:127.0.0.1"), second("after-switch", "DNS:localhost,IP:127.0.0.1");
    asio::io_context io;
    ruvia::test::tcp_port_reservation tcp(io);
    ruvia::test::udp_port_reservation udp(io);
    asio::ip::udp::socket busy(io, {asio::ip::address_v4::loopback(), 0});
    const auto port = tcp.endpoint().port();
    const auto quic = udp.endpoint().port();
    const ruvia::listener_endpoint target{.address_ = "127.0.0.1", .port_ = port};
    group_host host(2, &hello_callbacks, {tls_listener_cfg("127.0.0.1", port, quic, first)});
    ruvia::test::http3_test_client established(udp.endpoint(), first.ca_file_, "localhost", 5s);
    ASSERT_TRUE(serves_hello(established));

    auto& runtime = host.rt();
    EXPECT_THROW(runtime.call0(host.group().replace_listener(runtime.w0(), target, tls_listener_cfg("127.0.0.1", port, busy.local_endpoint().port(), second), {.close_connections_ = true})), std::system_error);
    EXPECT_TRUE(serves_hello(established));
    EXPECT_TRUE(http3_serves(quic, first));

    runtime.call0(host.group().replace_listener(runtime.w0(), target, tls_listener_cfg("127.0.0.1", port, quic, second)));
    EXPECT_TRUE(http3_serves(quic, second));
    EXPECT_TRUE(serves_hello(established));
}

TEST(Ruvia, readded_http3_listener_serves_new_and_retired_connections_on_every_worker) {
    const ruvia::test::tls_identity first("retired-quic", "DNS:localhost,IP:127.0.0.1"), second("readded-quic", "DNS:localhost,IP:127.0.0.1");
    asio::io_context io;
    ruvia::test::tcp_port_reservation https_res(io);
    ruvia::test::udp_port_reservation udp_res(io);
    const auto https = https_res.endpoint();
    const auto udp = udp_res.endpoint();
    ruvia::listen_config cfg{.address_ = "127.0.0.1", .service_ = ruvia::https_service{.port_ = https.port(), .tls_ = tls_cfg(first), .transport_ = ruvia::http3_service{.port_ = udp.port()}}};
    auto& app = ruvia::app();
    app.set_workers({.worker_count_ = 2}).set_listeners({cfg});
    arm_start_hook(app);
    running_app run(app);

    std::array<std::unique_ptr<ruvia::test::http3_test_client>, 2> est;
    std::string w0;
    for (int i = 0; i < 32 && est[1] == nullptr; ++i) {
        auto cli = std::make_unique<ruvia::test::http3_test_client>(udp, first.ca_file_, "localhost", 5s);
        const auto r = cli->request("GET", "/listener-worker");
        ASSERT_EQ(r.status_, 200);
        if (!est[0]) {
            w0 = r.body_;
            est[0] = std::move(cli);
        } else if (r.body_ != w0) {
            est[1] = std::move(cli);
        }
    }
    ASSERT_NE(est[1], nullptr);
    const ruvia::listener_endpoint ep{.address_ = "127.0.0.1", .port_ = https.port()};
    ctl(app.remove_listener(ctl_worker(), ep));
    std::get<ruvia::https_service>(cfg.service_).tls_ = tls_cfg(second);
    ctl(app.add_listener(ctl_worker(), cfg));
    std::vector<std::unique_ptr<ruvia::test::http3_test_client>> cur;
    const auto check_pool = [](auto& pool) {
        for (auto& c : pool) {
            if (c) {
                EXPECT_TRUE(serves_hello(*c));
            }
        }
    };
    for (int i = 0; i < 4; ++i) {
        auto cli = std::make_unique<ruvia::test::http3_test_client>(udp, second.ca_file_, "localhost", 5s);
        EXPECT_TRUE(serves_hello(*cli));
        cur.push_back(std::move(cli));
        check_pool(est);
    }
#if defined(__linux__) && defined(SO_DETACH_REUSEPORT_BPF)
    auto dup = ctl(app.duplicate_listener_sockets(ctl_worker(), ep));
    const int ignored = 0;
    (void)::setsockopt(dup.http3_.front(), SOL_SOCKET, SO_DETACH_REUSEPORT_BPF, &ignored, sizeof(ignored));
    close_sockets(dup);
    for (int i = 0; i < 4; ++i) {
        EXPECT_TRUE(http3_serves(udp.port(), second));
        check_pool(est);
        check_pool(cur);
    }
#endif
    for (auto& old : est) {
        old.reset();
    }
    for (int i = 0; i < 4; ++i) {
        EXPECT_TRUE(http3_serves(udp.port(), second));
        check_pool(cur);
    }
    cur.clear();
}

TEST(Ruvia, readded_http3_listener_without_connections_releases_its_udp_sockets) {
    const ruvia::test::tls_identity id("unused-quic", "DNS:localhost,IP:127.0.0.1");
    asio::io_context io;
    ruvia::test::tcp_port_reservation base(io), https_res(io);
    auto udp_res = std::make_unique<ruvia::test::udp_port_reservation>(io);
    const auto udp = udp_res->endpoint();
    const auto https = https_res.endpoint();
    const ruvia::listen_config cfg{.address_ = "127.0.0.1", .service_ = ruvia::https_service{.port_ = https.port(), .tls_ = tls_cfg(id), .transport_ = ruvia::http3_service{.port_ = udp.port()}}};
    auto& app = ruvia::app();
    app.set_workers({.worker_count_ = 2}).set_listeners({{.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = base.endpoint().port()}}});
    arm_start_hook(app);
    running_app run(app);
    for (int i = 0; i < 4; ++i) {
        ctl(app.add_listener(ctl_worker(), cfg));
#if !defined(_WIN32)
        udp_res.reset();
#endif
        ctl(app.remove_listener(ctl_worker(), {.address_ = "127.0.0.1", .port_ = https.port()}));
        const auto dl = std::chrono::steady_clock::now() + 3s;
        asio::ip::udp::socket excl(io);
        excl.open(udp.protocol());
        asio::error_code ec;
        do {
            excl.bind(udp, ec);
            if (!ec || (ec != asio::error::address_in_use && ec != asio::error::access_denied)) {
                break;
            }
            std::this_thread::sleep_for(1ms);
        } while (std::chrono::steady_clock::now() < dl);
        EXPECT_FALSE(ec) << ec.message();
    }
}
#endif

#if !defined(_WIN32)
int bound_socket(int type, std::uint16_t port, bool listen_flag, bool group = true) {
    const int fd = ::socket(AF_INET, type, 0);
    if (fd < 0) {
        throw std::system_error(errno, std::generic_category());
    }
    const int on = 1;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if ((group && (::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)) != 0 || ::setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &on, sizeof(on)) != 0)) || ::bind(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0 || (listen_flag && ::listen(fd, 64) != 0)) {
        const int err = errno;
        ::close(fd);
        throw std::system_error(err, std::generic_category());
    }
    return fd;
}
int listening_socket(std::uint16_t port, bool group = true) {
    return bound_socket(SOCK_STREAM, port, true, group);
}

bool close_on_exec(int fd) {
    const int f = ::fcntl(fd, F_GETFD);
    return f != -1 && (f & FD_CLOEXEC) != 0;
}
bool listening(int fd) {
#if defined(__APPLE__)
    tcp_connection_info info{};
    socklen_t n = sizeof(info);
    return ::getsockopt(fd, IPPROTO_TCP, TCP_CONNECTION_INFO, &info, &n) == 0 && info.tcpi_state == TCPS_LISTEN;
#else
    int v = 0;
    socklen_t n = sizeof(v);
    return ::getsockopt(fd, SOL_SOCKET, SO_ACCEPTCONN, &v, &n) == 0 && v != 0;
#endif
}
std::uint16_t local_port(int fd) {
    sockaddr_in a{};
    socklen_t n = sizeof(a);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &n) != 0) {
        throw std::system_error(errno, std::generic_category());
    }
    return ntohs(a.sin_port);
}

TEST(Ruvia, listen_adopts_inherited_tcp_sockets_and_closes_rejected_ones) {
    asio::io_context io;
    auto& app = ruvia::app();
    arm_start_hook(app);
    const int excl = listening_socket(0, false);
    const auto excl_ep = loopback(local_port(excl));
    app.set_workers({.worker_count_ = 1}).set_listeners({{.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = excl_ep.port()}, .inherited_sockets_ = ruvia::listener_sockets{.http_ = {excl}}}});
    EXPECT_TRUE(close_on_exec(excl));
    {
        running_app run(app, false);
        EXPECT_EQ(plain_body(io, excl_ep, "/hello"), "hello");
    }

    ruvia::test::tcp_port_reservation res(io), other(io);
    const auto ep = res.endpoint();
    const auto port = ep.port();
    app.set_workers({.worker_count_ = 2});
    const auto expect_rejected_closed = [&](ruvia::listener_sockets s, std::initializer_list<int> fds) {
        EXPECT_THROW(app.set_listeners({{.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = port}, .inherited_sockets_ = std::move(s)}}), std::invalid_argument);
        for (const int fd : fds) {
            EXPECT_TRUE(fd_is_closed(fd));
        }
    };
    const int good = listening_socket(port), wrong_p = listening_socket(other.endpoint().port());
    expect_rejected_closed({.http_ = {good, wrong_p}}, {good, wrong_p});
    const int dgram = bound_socket(SOCK_DGRAM, port, false);
    expect_rejected_closed({.http_ = {dgram}}, {dgram});
    const int idle = bound_socket(SOCK_STREAM, port, false);
    expect_rejected_closed({.http_ = {idle}}, {idle});
    const int twice = listening_socket(port);
    expect_rejected_closed({.http_ = {twice, twice}}, {twice});
    const int https = listening_socket(port);
    expect_rejected_closed({.https_ = {https}}, {https});

    const int lonely = listening_socket(port);
    app.set_listeners({{.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = port}, .inherited_sockets_ = ruvia::listener_sockets{.http_ = {lonely}}}});
    EXPECT_FALSE(fd_is_closed(lonely));
    EXPECT_THROW(app.run(), std::invalid_argument);
    EXPECT_TRUE(fd_is_closed(lonely));

    const int s1 = listening_socket(port), s2 = listening_socket(port);
    app.set_listeners({{.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = port}, .inherited_sockets_ = ruvia::listener_sockets{.http_ = {s1, s2}}}});
    EXPECT_TRUE(close_on_exec(s1) && close_on_exec(s2));
    for (int r = 0; r < 2; ++r) {
        running_app run(app, false);
        for (int i = 0; i < 8; ++i) {
            EXPECT_EQ(plain_body(io, ep, "/hello"), "hello");
        }
    }
}

TEST(Ruvia, application_rejected_handoff_and_mixed_conflict_socket_ownership) {
    auto& app = ruvia::app();
    const int f1 = listening_socket(0, false), f2 = listening_socket(0, false), fnew = listening_socket(0, false);
    const auto mk = [](int fd, ruvia::borrowed_text addr) {
        return ruvia::listen_config{.address_ = addr, .service_ = ruvia::http_service{.port_ = local_port(fd)}, .inherited_sockets_ = ruvia::listener_sockets{.http_ = {fd}}};
    };
    const auto one = mk(f1, "127.0.0.1"), two = mk(f2, "127.0.0.1"), bad = mk(fnew, "");
    app.set_listeners({one}).append_listener(two);
    EXPECT_THROW(app.append_listener(one), std::invalid_argument);
    EXPECT_THROW((void)app.prepare_listeners(ctl_worker(), {two}), std::invalid_argument);
    EXPECT_THROW(app.set_listeners({bad, one, two}), std::invalid_argument);
    EXPECT_TRUE(listening(f1) && listening(f2) && fd_is_closed(fnew));
    app.clear_listeners();
    EXPECT_TRUE(fd_is_closed(f1) && fd_is_closed(f2));

    const ruvia::test::tls_identity id("mixed-inherit", "DNS:localhost");
    const int mh = listening_socket(0), mhs = listening_socket(local_port(mh));
    EXPECT_THROW(app.append_listener({.address_ = "127.0.0.1", .service_ = ruvia::mixed_http_service{.http_port_ = local_port(mh), .https_ = {.port_ = local_port(mh), .tls_ = tls_cfg(id)}}, .inherited_sockets_ = ruvia::listener_sockets{.http_ = {mh}, .https_ = {mhs}}}), std::invalid_argument);
    EXPECT_TRUE(fd_is_closed(mh) && fd_is_closed(mhs));
}

#if defined(RUVIA_ENABLE_HTTP3)
TEST(Ruvia, listen_adopts_inherited_https_and_http3_sockets) {
    const ruvia::test::tls_identity id("adopted", "DNS:localhost,IP:127.0.0.1");
    asio::io_context io;
    ruvia::test::tcp_port_reservation tcp_res(io);
    ruvia::test::udp_port_reservation udp_res(io);
    const auto https = tcp_res.endpoint();
    const auto http3 = udp_res.endpoint().port();
    ruvia::listener_sockets socks;
    for (int w = 0; w < 2; ++w) {
        socks.https_.push_back(listening_socket(https.port()));
        socks.http3_.push_back(bound_socket(SOCK_DGRAM, http3, false));
    }
    const auto adopted = socks;
    auto& app = ruvia::app();
    app.set_workers({.worker_count_ = 2}).set_listeners({{.address_ = "127.0.0.1", .service_ = ruvia::https_service{.port_ = https.port(), .tls_ = tls_cfg(id), .transport_ = ruvia::http3_service{.port_ = http3}}, .inherited_sockets_ = std::move(socks)}});
    arm_start_hook(app);
    for (const auto fd : adopted.http3_) {
        EXPECT_TRUE(close_on_exec(fd));
    }
    running_app run(app, false);
    auto cli = make_tls_client_ctx();
    for (int i = 0; i < 4; ++i) {
        EXPECT_TRUE(https_served_name(io, cli, https) == "adopted" && http3_serves(http3, id));
    }
}
#endif

TEST(Ruvia, duplicated_listener_sockets_serve_a_successor) {
    const ruvia::test::tls_identity id("duplicated", "DNS:localhost,IP:127.0.0.1");
    asio::io_context io;
    ruvia::test::tcp_port_reservation http_res(io), https_res(io), ctl_res(io);
    const auto http = http_res.endpoint(), https = https_res.endpoint();
    g_controlled_port = https.port();
    g_control_addition_port = ctl_res.endpoint().port();
    ruvia::listen_config cfg{.address_ = "127.0.0.1", .service_ = ruvia::mixed_http_service{.http_port_ = http.port(), .https_ = {.port_ = https.port(), .tls_ = tls_cfg(id)}}};
#if defined(RUVIA_ENABLE_HTTP3)
    ruvia::test::udp_port_reservation udp_res(io);
    const auto http3 = udp_res.endpoint().port();
    std::get<ruvia::mixed_http_service>(cfg.service_).https_.transport_ = ruvia::http3_service{.port_ = http3};
    constexpr std::size_t h3_count = 2;
#else
    constexpr std::size_t h3_count = 0;
#endif
    auto& app = ruvia::app();
    app.set_workers({.worker_count_ = 2}).set_listeners({cfg});
    arm_start_hook(app);
    const ruvia::listener_endpoint https_ep{.address_ = "127.0.0.1", .port_ = https.port()};
    EXPECT_THROW((void)ctl(app.duplicate_listener_sockets(ctl_worker(), https_ep)), std::logic_error);

    ruvia::listener_sockets https_socks, http_socks;
    {
        running_app run(app);
        EXPECT_THROW((void)ctl(app.duplicate_listener_sockets(ctl_worker(), {.address_ = "127.0.0.2", .port_ = https.port()})), std::invalid_argument);
        EXPECT_TRUE(plain_body(io, http, "/control") == expected_control_body && refuses_connect(io, ctl_res.endpoint()));
        https_socks = ctl(app.duplicate_listener_sockets(ctl_worker(), https_ep));
        http_socks = ctl(app.duplicate_listener_sockets(ctl_worker(), {.address_ = "127.0.0.1", .port_ = http.port()}));
        EXPECT_TRUE(https_socks.http_.empty() && https_socks.https_.size() == 2U && https_socks.http3_.size() == h3_count);
        EXPECT_TRUE(http_socks.http_.size() == 2U && http_socks.https_.empty() && http_socks.http3_.empty());
        for (const auto* svc : {&https_socks.https_, &https_socks.http3_, &http_socks.http_}) {
            for (const auto fd : *svc) {
                EXPECT_FALSE(close_on_exec(fd));
            }
        }
        for (const auto* svc : {&https_socks.https_, &http_socks.http_}) {
            for (const auto fd : *svc) {
                EXPECT_TRUE(listening(fd));
            }
        }
        EXPECT_EQ(plain_body(io, http, "/hello"), "hello");
    }
    for (const auto fd : https_socks.https_) {
        EXPECT_TRUE(listening(fd));
    }
    cfg.inherited_sockets_ = ruvia::listener_sockets{.http_ = http_socks.http_, .https_ = https_socks.https_, .http3_ = https_socks.http3_};
    app.set_listeners({cfg});
    running_app succ(app, false);
    auto cli = make_tls_client_ctx();
    EXPECT_TRUE(plain_body(io, http, "/hello") == "hello" && https_served_name(io, cli, https) == "duplicated");
#if defined(RUVIA_ENABLE_HTTP3)
    EXPECT_TRUE(http3_serves(http3, id));
#endif
}

TEST(Ruvia, added_listeners_adopt_inherited_sockets) {
    asio::io_context io;
    ruvia::test::tcp_port_reservation base_res(io), ad_res(io), rej_res(io);
    const auto base = base_res.endpoint(), adopted = ad_res.endpoint(), rejected = rej_res.endpoint();
    auto& app = ruvia::app();
    app.set_workers({.worker_count_ = 2}).set_listeners({{.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = base.port()}}});
    arm_start_hook(app);
    running_app run(app);

    const int lonely = listening_socket(rejected.port());
    EXPECT_THROW(ctl(app.add_listener(ctl_worker(), {.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = rejected.port()}, .inherited_sockets_ = ruvia::listener_sockets{.http_ = {lonely}}})), std::invalid_argument);
    EXPECT_TRUE(fd_is_closed(lonely) && refuses_connect(io, rejected));

    const int ab = listening_socket(rejected.port());
    {
        auto cold = app.add_listener(ctl_worker(), {.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = rejected.port()}, .inherited_sockets_ = ruvia::listener_sockets{.http_ = {ab}}});
    }
    EXPECT_TRUE(fd_is_closed(ab) && refuses_connect(io, rejected));

    const int f1 = listening_socket(adopted.port()), f2 = listening_socket(adopted.port());
    auto add = [&] {
        std::string addr = "127.0.0.1";
        return app.add_listener(ctl_worker(), {.address_ = addr, .service_ = ruvia::http_service{.port_ = adopted.port()}, .inherited_sockets_ = ruvia::listener_sockets{.http_ = {f1, f2}}});
    }();
    ctl(std::move(add));
    EXPECT_TRUE(close_on_exec(f1));
    for (int i = 0; i < 8; ++i) {
        EXPECT_EQ(plain_body(io, adopted, "/hello"), "hello");
    }
    EXPECT_EQ(plain_body(io, base, "/hello"), "hello");
}
#endif

TEST(Ruvia, failed_credential_batch_keeps_existing_listeners_without_publishing_its_prefix) {
    asio::io_context io;
    ruvia::test::tcp_port_reservation base(io), added(io), broken(io);
    auto& app = ruvia::app();
    app.set_workers({.worker_count_ = 1}).set_listeners({{.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = base.endpoint().port()}}});
    arm_start_hook(app);
    {
        running_app run(app, false);
        ASSERT_EQ(plain_body(io, base.endpoint(), "/hello"), "hello");
    }

    app.append_listener({.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = added.endpoint().port()}});
    app.append_listener({.address_ = "127.0.0.1", .service_ = ruvia::https_service{.port_ = broken.endpoint().port(), .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.identity_ = {.source_ = ruvia::tls_identity_pem{.certificate_chain_pem_ = "invalid", .private_key_pem_ = "invalid"}}}}}}});
    app.clear_start_hooks().add_start_hook([&app] {
        app.request_stop();
    });
    // A latched stop must leave even an invalid batch intact for the next startup.
    app.request_stop();
    app.run();
    EXPECT_THROW(app.run(), std::system_error);

    arm_start_hook(app);
    running_app retry(app, false);
    EXPECT_EQ(plain_body(io, base.endpoint(), "/hello"), "hello");
    EXPECT_TRUE(refuses_connect(io, added.endpoint()));
    EXPECT_TRUE(refuses_connect(io, broken.endpoint()));
}

TEST(Ruvia, listeners_are_added_while_running_and_kept_for_later_runs) {
    const ruvia::test::tls_identity first("first", "DNS:localhost,IP:127.0.0.1"), second("second", "DNS:localhost,IP:127.0.0.1");
    asio::io_context io;
    ruvia::test::tcp_port_reservation base_r(io), add_r(io), sec_r(io), disc_r(io), race_r(io), ctl_r(io);
    const auto base = base_r.endpoint(), added = add_r.endpoint(), secure = sec_r.endpoint(), discarded = disc_r.endpoint(), racing = race_r.endpoint();
    g_controlled_port = added.port();
    g_control_addition_port = ctl_r.endpoint().port();
    asio::ip::tcp::acceptor busy(io, loopback(0));
    const auto busy_port = busy.local_endpoint().port();
    ruvia::listen_config sec_cfg{.address_ = "127.0.0.1", .service_ = ruvia::https_service{.port_ = secure.port(), .tls_ = tls_cfg(first)}};
#if defined(RUVIA_ENABLE_HTTP3)
    ruvia::test::udp_port_reservation udp_r(io);
    const auto http3 = udp_r.endpoint().port();
    std::get<ruvia::https_service>(sec_cfg.service_).transport_ = ruvia::http3_service{.port_ = http3};
#endif
    auto& app = ruvia::app();
    app.set_workers({.worker_count_ = 2}).set_listeners({{.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = base.port()}}});
    arm_start_hook(app);
    EXPECT_THROW(ctl(app.add_listener(ctl_worker(), {.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = added.port()}})), std::logic_error);
    auto cli = make_tls_client_ctx();
    {
        running_app run(app);
        EXPECT_TRUE(refuses_connect(io, added));
        ctl(app.add_listener(ctl_worker(), {.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = added.port()}}));
        EXPECT_EQ(plain_body(io, added, "/hello"), "hello");
        ctl(app.add_listener(ctl_worker(), sec_cfg));
        EXPECT_EQ(https_served_name(io, cli, secure), "first");
#if defined(RUVIA_ENABLE_HTTP3)
        EXPECT_TRUE(http3_serves(http3, first));
        EXPECT_THROW(ctl(app.add_listener(ctl_worker(), {.address_ = "127.0.0.1", .service_ = ruvia::https_service{.port_ = discarded.port(), .tls_ = tls_cfg(second), .transport_ = ruvia::http3_service{.port_ = http3}}})), std::invalid_argument);
#endif
        EXPECT_THROW(ctl(app.add_listener(ctl_worker(), {.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = added.port()}})), std::invalid_argument);
        EXPECT_THROW(ctl(app.add_listener(ctl_worker(), {.address_ = "127.0.0.1", .service_ = ruvia::mixed_http_service{.http_port_ = discarded.port(), .https_ = {.port_ = busy_port, .tls_ = tls_cfg(second)}}})), std::system_error);
        EXPECT_TRUE(refuses_connect(io, discarded) && plain_body(io, base, "/hello") == "hello" && plain_body(io, added, "/hello") == "hello");
        EXPECT_TRUE(plain_body(io, base, "/control") == expected_control_body && refuses_connect(io, ctl_r.endpoint()));
        ctl(app.remove_listener(ctl_worker(), {.address_ = "127.0.0.1", .port_ = base.port()}));
        ctl(app.replace_tls_identities(ctl_worker(), {.address_ = "127.0.0.1", .port_ = secure.port()}, tls_cfg(second)));
        EXPECT_TRUE(https_served_name(io, cli, secure) == "second" && plain_body(io, added, "/hello") == "hello");
#if defined(RUVIA_ENABLE_HTTP3)
        EXPECT_TRUE(http3_serves(http3, second));
#endif
        std::atomic<unsigned> ok_count{0}, inv_count{0};
        const auto add_race = [&] {
            try {
                ctl(app.add_listener(ctl_worker(), {.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = racing.port()}}));
                ++ok_count;
            } catch (const std::invalid_argument&) {
                ++inv_count;
            }
        };
        std::thread t1(add_race), t2(add_race);
        t1.join();
        t2.join();
        EXPECT_TRUE(ok_count == 1U && inv_count == 1U && plain_body(io, racing, "/hello") == "hello");
    }
    running_app second_run(app, false);
    EXPECT_TRUE(refuses_connect(io, base) && refuses_connect(io, discarded) && plain_body(io, added, "/hello") == "hello" && plain_body(io, racing, "/hello") == "hello" && https_served_name(io, cli, secure) == "second");
#if defined(RUVIA_ENABLE_HTTP3)
    EXPECT_TRUE(http3_serves(http3, second));
#endif
}

TEST(Ruvia, replacing_listeners_rolls_back_every_bind_before_closing_connections) {
    const ruvia::test::tls_identity id("switched", "DNS:localhost,IP:127.0.0.1");
    asio::io_context io;
    asio::ip::tcp::acceptor busy(io, {asio::ip::address_v4::loopback(), 0});
    auto initial = ruvia::bind_ephemeral_tcp_listener("127.0.0.1", 2);
    const auto endpoint = loopback(initial.port().value());
    const ruvia::listener_endpoint target{.address_ = "127.0.0.1", .port_ = endpoint.port()};
    auto config = plain_cfg(endpoint.port());
    config.inherited_sockets_ = std::move(initial).take_http_sockets();
#if !defined(_WIN32)
    EXPECT_EQ(config.inherited_sockets_->http_.size(), 2U);
    for (const auto fd : config.inherited_sockets_->http_) {
        EXPECT_TRUE(close_on_exec(fd));
    }
#endif
    group_host host(2, &hello_callbacks, {std::move(config)});
    auto& runtime = host.rt();
    const auto replace = [&runtime, &host, &target](ruvia::listen_config next, bool force) {
        runtime.call0(host.group().replace_listener(runtime.w0(), target, std::move(next), {.close_connections_ = force}));
    };
    asio::ip::tcp::socket established(io);
    established.connect(endpoint);
    ASSERT_TRUE(serves_hello(established));

    // First fail a different bind, then fail the second bind after the
    // candidate has already prepared the live queue for its plaintext half.
    const auto occupied = busy.local_endpoint().port();
    EXPECT_THROW(replace(plain_cfg(occupied), true), std::system_error);
    EXPECT_TRUE(serves_hello(established));
    EXPECT_EQ(plain_body(io, endpoint, "/hello"), "hello");
    EXPECT_THROW(replace(tls_listener_cfg("127.0.0.1", occupied, 0, id, endpoint.port()), true), std::system_error);
    EXPECT_TRUE(serves_hello(established));
    EXPECT_EQ(plain_body(io, endpoint, "/hello"), "hello");

    replace(tls_listener_cfg("127.0.0.1", endpoint.port(), 0, id, endpoint.port()), true);
    EXPECT_TRUE(peer_closed(established));
    auto context = make_tls_client_ctx(&id.ca_file_);
    auto secure = connect_tls(io, context, endpoint);
    ASSERT_TRUE(serves_hello(*secure));
    EXPECT_EQ(plain_body(io, endpoint, "/hello"), "hello");

    auto moved = ruvia::bind_ephemeral_tcp_listener("127.0.0.1", 2);
    const auto destination = loopback(moved.port().value());
    auto next = plain_cfg(destination.port());
    next.inherited_sockets_ = std::move(moved).take_http_sockets();
    replace(std::move(next), false);
    EXPECT_TRUE(refuses_connect(io, endpoint));
    EXPECT_TRUE(serves_hello(*secure));
    EXPECT_EQ(plain_body(io, destination, "/hello"), "hello");
}

TEST(Ruvia, removed_listeners_refuse_new_connections_and_serve_established_ones) {
    const ruvia::test::tls_identity id("removed", "DNS:localhost,IP:127.0.0.1");
    asio::io_context io;
    ruvia::test::tcp_port_reservation kept_r(io), rem_r(io), sec_r(io), ctl_r(io);
    const auto kept = kept_r.endpoint(), rem = rem_r.endpoint(), sec = sec_r.endpoint();
    g_controlled_port = rem.port();
    g_control_addition_port = ctl_r.endpoint().port();
    ruvia::listen_config sec_cfg{.address_ = "127.0.0.1", .service_ = ruvia::https_service{.port_ = sec.port(), .tls_ = tls_cfg(id)}};
#if defined(RUVIA_ENABLE_HTTP3)
    ruvia::test::udp_port_reservation udp_r(io);
    const auto http3 = udp_r.endpoint().port();
    std::get<ruvia::https_service>(sec_cfg.service_).transport_ = ruvia::http3_service{.port_ = http3};
#endif
    auto& app = ruvia::app();
    app.set_workers({.worker_count_ = 2}).set_listeners({{.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = kept.port()}}, {.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = rem.port()}}, sec_cfg});
    arm_start_hook(app);
    const ruvia::listener_endpoint rem_ep{.address_ = "127.0.0.1", .port_ = rem.port()}, sec_ep{.address_ = "127.0.0.1", .port_ = sec.port()};
    EXPECT_THROW(ctl(app.remove_listener(ctl_worker(), rem_ep)), std::logic_error);
    {
        running_app run(app);
        asio::ip::tcp::socket est(io);
        est.connect(rem);
        ASSERT_TRUE(serves_hello(est));
        auto cli = make_tls_client_ctx();
        const auto est_tls = connect_tls(io, cli, sec);
        ASSERT_TRUE(serves_hello(*est_tls));
#if defined(RUVIA_ENABLE_HTTP3)
        ruvia::test::http3_test_client est_h3({asio::ip::address_v4::loopback(), http3}, id.ca_file_, "localhost", 5s);
        ASSERT_TRUE(serves_hello(est_h3));
#endif
        EXPECT_TRUE(plain_body(io, kept, "/control") == expected_control_body && refuses_connect(io, ctl_r.endpoint()));
        ctl(app.remove_listener(ctl_worker(), rem_ep));
        ctl(app.remove_listener(ctl_worker(), sec_ep));
        EXPECT_THROW(ctl(app.remove_listener(ctl_worker(), rem_ep)), std::invalid_argument);
        EXPECT_THROW(ctl(app.remove_listener(ctl_worker(), {.address_ = "127.0.0.1", .port_ = 1})), std::invalid_argument);
        EXPECT_TRUE(refuses_connect(io, rem) && refuses_connect(io, sec) && serves_hello(est) && serves_hello(*est_tls) && plain_body(io, kept, "/hello") == "hello");
#if defined(RUVIA_ENABLE_HTTP3)
        EXPECT_TRUE(!http3_serves(http3, id, 1s) && serves_hello(est_h3));
#endif
    }
    running_app second_run(app, false);
    EXPECT_TRUE(plain_body(io, kept, "/hello") == "hello" && refuses_connect(io, rem) && refuses_connect(io, sec));
}

TEST(Ruvia, mixed_listener_redirects_fragmented_hello_and_deadlines) {
    {
        const ruvia::test::tls_identity id("mixed-redirect", "DNS:localhost");
        asio::io_context io;
        ruvia::test::tcp_port_reservation res(io);
        const auto ep = res.endpoint();
        auto& app = ruvia::app();
        app.set_workers({.worker_count_ = 2}).set_listeners({{.address_ = "127.0.0.1", .service_ = ruvia::mixed_http_service{.http_port_ = ep.port(), .https_ = {.port_ = ep.port(), .tls_ = tls_cfg(id)}, .auto_https_redirect_ = true}}});
        arm_start_hook(app);
        running_app run(app, false);
        const auto resp = ruvia::test::exchange(io, ep, "GET /hello HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
        EXPECT_TRUE(resp.starts_with("HTTP/1.1 308 ") && resp.find("https://localhost:" + std::to_string(ep.port()) + "/hello") != std::string::npos);
        auto cli = make_tls_client_ctx();
        asio::ip::tcp::socket sock(io);
        sock.connect(ep);
        asio::ssl::stream<fragmented_tcp> s(fragmented_tcp(std::move(sock)), cli);
        s.handshake(asio::ssl::stream_base::client);
        EXPECT_TRUE(serves_hello(s) && https_served_name(io, cli, ep) == "mixed-redirect");
    }
    const ruvia::test::tls_identity id("mixed-deadlines", "DNS:localhost");
    asio::io_context io;
    ruvia::test::tcp_port_reservation res(io);
    const auto ep = res.endpoint();
    auto& app = ruvia::app();
    app.set_workers({.worker_count_ = 2}).set_server_config({.connection_scan_interval_ = 5ms, .request_header_timeout_ = 1s, .header_completion_timeout_ = 300ms}).set_listeners({{.address_ = "127.0.0.1", .service_ = ruvia::mixed_http_service{.http_port_ = ep.port(), .https_ = {.port_ = ep.port(), .tls_ = tls_cfg(id)}}}});
    arm_start_hook(app);
    running_app run(app, false);
    asio::ip::tcp::socket silent(io), partial_tls(io), slow_plain(io);
    silent.connect(ep);
    partial_tls.connect(ep);
    slow_plain.connect(ep);
    asio::write(partial_tls, asio::buffer(std::string_view("\x16\x03", 2)));
    EXPECT_TRUE(trickled_until_closed(slow_plain, 20ms, 10s) && peer_closed(silent) && peer_closed(partial_tls));
    auto cli = make_tls_client_ctx();
    EXPECT_TRUE(plain_body(io, ep, "/hello") == "hello" && https_served_name(io, cli, ep) == "mixed-deadlines");
    asio::ip::tcp::socket pending_det(io), pending_tls(io);
    pending_det.connect(ep);
    pending_tls.connect(ep);
    asio::write(pending_tls, asio::buffer(std::string_view("\x16", 1)));
    const auto t0 = std::chrono::steady_clock::now();
    run.stop();
    EXPECT_TRUE(std::chrono::steady_clock::now() - t0 < 10s && peer_closed(pending_det) && peer_closed(pending_tls));
}

}  // namespace listener_sockets_test
