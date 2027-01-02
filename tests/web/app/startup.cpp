#include <atomic>
#include <fstream>
#include <future>
#include <semaphore>
#include <stdexcept>
#include <system_error>
#include <utility>

#include "archived_connection_controller.h"
#include "http_client_result.h"
#include "request_stream_fixture.h"
#include "ruvia/connection_info.h"
#include "ruvia/move_only_function.h"
#include "ruvia/routes.h"
#include "ruvia/streaming.h"
#include "ruvia/task_combinators.h"
#include "ruvia/web_worker.h"
#include "ruvia/websocket.h"

namespace startup_test {
using namespace std::chrono_literals;
using namespace request_stream_test;
using ruvia::test::read_to_end;

enum class startup_outcome : std::uint8_t { fail,
    stop_during_worker_startup,
    stop_in_hook,
    stop_from_caller,
    serve };

struct startup_state final {
    startup_outcome outcome_{};
    std::atomic<unsigned> live_workers_{}, destroyed_workers_{}, requests_{};
    std::atomic<bool> initialized_{}, startup_job_cancelled_{}, worker_startup_blocked_{};
    std::binary_semaphore hook_entered_{0}, release_hook_{0};
    unsigned second_hooks_{}, stop_hooks_{};
    std::thread::id start_thread_{}, stop_thread_{};
    std::atomic<bool> websocket_message_{}, websocket_end_{}, websocket_failed_{};
};

struct worker_state final {
    explicit worker_state(std::shared_ptr<startup_state> s) :
        state_(std::move(s)) {
        state_->live_workers_.fetch_add(1);
    }
    ~worker_state() {
        state_->live_workers_.fetch_sub(1);
        state_->destroyed_workers_.fetch_add(1);
    }
    std::shared_ptr<startup_state> state_;
};

class startup_controller final {
public:
    static void routes(ruvia::routes& r) {
        connection_controller::routes(r);
        r.get("/ready", &startup_controller::ready);
        r.post("/limited", &startup_controller::limited, ruvia::body_limit{16});
        r.websocket("/socket", &startup_controller::read_websocket);
    }

private:
    ruvia::task<ruvia::http_response> ready(ruvia::buffered_context& c) {
        auto& s = *c.worker_state<worker_state>().state_;
        s.requests_.fetch_add(1);
        co_return ruvia::response::text(std::string_view(s.initialized_.load() ? "initialized" : "premature"));
    }
    ruvia::task<ruvia::http_response> limited(ruvia::buffered_context&) {
        co_return ruvia::response::text(std::string_view("accepted"));
    }
    ruvia::task<void> read_websocket(ruvia::upgraded_context& c, ruvia::websocket& ws) {
        auto& s = *c.worker_state<worker_state>().state_;
        try {
            const auto first = ruvia::http_client_test::unwrap_client(co_await ws.read());
            s.websocket_message_ = first && first->text() == "hi";
            s.websocket_end_ = !ruvia::http_client_test::unwrap_client(co_await ws.read());
        } catch (...) {
            s.websocket_failed_ = true;
            throw;
        }
    }
};

class trusted_proxy_client_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.get("/client-ip", &trusted_proxy_client_controller::client_ip);
    }

private:
    ruvia::task<ruvia::http_response> client_ip(ruvia::buffered_context& c) {
        co_return ruvia::response::text(c.transport().connection().client().address().to_string());
    }
};

class startup_run final {
public:
    startup_run(ruvia::application& app, startup_state& s) :
        app_(app),
        state_(s),
        run_(app) {}
    ~startup_run() {
        if (!joined_) {
            app_.request_stop();
            state_.release_hook_.release();
        }
    }
    void stop_and_join() {
        app_.request_stop();
        state_.release_hook_.release();
        join();
    }
    void join() {
        joined_ = true;
        try {
            run_.join();
        } catch (...) {
            failure_ = std::current_exception();
        }
    }
    [[nodiscard]] std::thread::id id() const noexcept {
        return run_.id();
    }
    std::exception_ptr failure_;

private:
    ruvia::application& app_;
    startup_state& state_;
    ruvia::test::app_run run_;
    bool joined_{};
};

std::string read_response(asio::ip::tcp::socket& sock) {
    std::string resp;
    std::array<char, 1024> buf{};
    const auto dl = std::chrono::steady_clock::now() + 3s;
    while (std::chrono::steady_clock::now() < dl) {
        asio::error_code ec;
        resp.append(buf.data(), sock.read_some(asio::buffer(buf), ec));
        if (resp.find("initialized") != std::string::npos || (ec && ec != asio::error::would_block && ec != asio::error::try_again)) {
            break;
        }
        std::this_thread::sleep_for(1ms);
    }
    return resp;
}

bool forwarded_matches(asio::io_context& io, const asio::ip::tcp::endpoint& ep, std::string_view fwd, std::string_view expected) {
    asio::ip::tcp::socket sock(io);
    sock.connect(ep);
    asio::write(sock, asio::buffer("GET /connection HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n" + std::string(fwd) + "\r\n"));
    sock.non_blocking(true);
    const auto resp = read_response(sock);
    const auto body = resp.find("\r\n\r\n");
    return resp.starts_with("HTTP/1.1 200 ") && body != std::string::npos && std::string_view(resp).substr(body + 4) == expected;
}

std::size_t count_occurrences(std::string_view text, std::string_view marker) {
    std::size_t n = 0;
    for (auto p = text.find(marker); p != std::string_view::npos; p = text.find(marker, p + marker.size())) {
        ++n;
    }
    return n;
}

asio::ssl::stream<asio::ip::tcp::socket> dial_tls(asio::io_context& io, asio::ssl::context& cli, const asio::ip::tcp::endpoint& ep, asio::error_code& ec, SSL_SESSION* sess = nullptr) {
    asio::ssl::stream<asio::ip::tcp::socket> s(io, cli);
    s.next_layer().connect(ep, ec);
    if (!ec && sess != nullptr && SSL_set_session(s.native_handle(), sess) != 1) {
        ec = asio::error::invalid_argument;
    }
    if (!ec) {
        s.handshake(asio::ssl::stream_base::client, ec);
    }
    return s;
}

bool verify_tls_behaviors(asio::io_context& io, const asio::ip::tcp::endpoint& tls_ep, const asio::ip::tcp::endpoint& http_ep, const startup_state& state) {
    auto cli = make_tls_client_ctx();
    // 1) Session ticket resumption across workers.
    {
        std::unique_ptr<SSL_SESSION, decltype(&SSL_SESSION_free)> sess(nullptr, SSL_SESSION_free);
        for (int i = 0; i < 6; ++i) {
            asio::error_code ec;
            auto s = dial_tls(io, cli, tls_ep, ec, sess.get());
            if (ec) {
                return false;
            }
            if (!sess) {
                asio::write(s, asio::buffer(std::string_view("GET /missing HTTP/1.1\r\nHost: localhost\r\n\r\n")), ec);
                std::array<char, 1024> buf{};
                if (ec || s.read_some(asio::buffer(buf), ec) == 0 || ec) {
                    return false;
                }
                sess.reset(SSL_get1_session(s.native_handle()));
                if (!sess || SSL_SESSION_is_resumable(sess.get()) != 1) {
                    return false;
                }
            } else if (SSL_session_reused(s.native_handle()) != 1) {
                return false;
            }
            SSL_set_shutdown(s.native_handle(), SSL_SENT_SHUTDOWN);
        }
    }
    // 2) Connection: close sends TLS close_notify; keep-alive serves pipelined + post-idle requests.
    {
        asio::error_code ec, end;
        auto s = dial_tls(io, cli, tls_ep, ec);
        if (!ec) {
            asio::write(s, asio::buffer(std::string_view("GET /missing HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")), ec);
        }
        const auto resp = !ec ? read_to_end(s, end) : std::string{};
        if (ec || !resp.starts_with("HTTP/1.1 404 ") || end != asio::error::eof || (SSL_get_shutdown(s.native_handle()) & SSL_RECEIVED_SHUTDOWN) == 0) {
            return false;
        }
    }
    {
        asio::error_code ec, end;
        auto s = dial_tls(io, cli, tls_ep, ec);
        const auto req = "GET /missing HTTP/1.1\r\nHost: localhost\r\nX-Padding: " + std::string(1024, 'p') + "\r\n\r\n";
        if (!ec) {
            asio::write(s, asio::buffer(req + req), ec);
        }
        std::string rx;
        std::array<char, 4096> buf{};
        while (!ec && count_occurrences(rx, "HTTP/1.1 404 ") < 2) {
            rx.append(buf.data(), s.read_some(asio::buffer(buf), ec));
        }
        std::this_thread::sleep_for(20ms);
        if (!ec) {
            asio::write(s, asio::buffer(std::string_view("GET /missing HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")), ec);
        }
        rx += !ec ? read_to_end(s, end) : std::string{};
        if (ec || end != asio::error::eof || count_occurrences(rx, "HTTP/1.1 404 ") != 3) {
            return false;
        }
    }
    // 3) Oversized Expect: 100-continue closes with 413 without 100 Continue.
    {
        asio::ip::tcp::socket s(io);
        asio::error_code ec, end;
        s.connect(http_ep, ec);
        if (!ec) {
            asio::write(s, asio::buffer(std::string_view("POST /limited HTTP/1.1\r\nHost: localhost\r\nContent-Length: 1048576\r\nExpect: 100-continue\r\n\r\n")), ec);
        }
        const auto resp = !ec ? read_to_end(s, end) : std::string{};
        if (ec || !resp.starts_with("HTTP/1.1 413 ") || resp.find("HTTP/1.1 100 ") != std::string::npos || end != asio::error::eof) {
            return false;
        }
    }
    // 4) TLS WebSocket peer TCP FIN without close_notify ends read cleanly.
    asio::error_code ec;
    auto s = dial_tls(io, cli, tls_ep, ec);
    if (!ec) {
        asio::write(s, asio::buffer(std::string_view("GET /socket HTTP/1.1\r\nHost: localhost\r\nConnection: Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n")), ec);
    }
    std::string head;
    char ch{};
    while (!ec && !head.ends_with("\r\n\r\n")) {
        if (s.read_some(asio::buffer(&ch, 1), ec) == 1) {
            head.push_back(ch);
        }
    }
    constexpr std::array<char, 8> frame{'\x81', '\x82', '\0', '\0', '\0', '\0', 'h', 'i'};
    if (ec || !head.starts_with("HTTP/1.1 101 ") || (asio::write(s, asio::buffer(frame), ec), ec)) {
        return false;
    }
    s.next_layer().shutdown(asio::ip::tcp::socket::shutdown_send, ec);
    ruvia::test::wait_until([&] {
        return state.websocket_end_.load() || state.websocket_failed_.load();
    }, 3s);
    return state.websocket_message_.load() && state.websocket_end_.load() && !state.websocket_failed_.load();
}

TEST(Ruvia, app_trusted_proxy_config_validates_cidrs_and_strict_ip_literals) {
    struct proxy_case final {
        const char *cidr_, *trusted_peer_, *untrusted_peer_;
    };
    auto& app = ruvia::app();
    for (const auto& tc : std::array{proxy_case{"127.0.0.0/8", "127.0.0.1", "198.51.100.2"}, proxy_case{"::ffff:127.0.0.0/104", "::ffff:127.0.0.1", "198.51.100.2"}, proxy_case{"::/0", "2001:db8::1", nullptr}, proxy_case{"2001:db8::/32", "2001:db8::42", "::1"}, proxy_case{"192.0.2.1", "192.0.2.1", "198.51.100.2"}, proxy_case{"::ffff:192.0.2.1", "::ffff:192.0.2.1", "198.51.100.2"}}) {
        app.set_trusted_proxies({.cidrs_ = {tc.cidr_}});
        ruvia::test_app probe;
        probe.controller<trusted_proxy_client_controller>().set_trusted_proxies({.cidrs_ = {tc.cidr_}});
        const auto t1 = probe.dispatch(ruvia::test_request::get("/client-ip").remote(tc.trusted_peer_, 1234).set_header("X-Forwarded-For", "203.0.113.9"));
        const auto t2 = probe.dispatch(ruvia::test_request::get("/client-ip").remote(tc.untrusted_peer_ ? tc.untrusted_peer_ : "198.51.100.2", 1234).set_header("X-Forwarded-For", "203.0.113.9"));
        EXPECT_EQ(t1.body(), "203.0.113.9");
        EXPECT_EQ(t2.body(), tc.untrusted_peer_ ? std::string_view(tc.untrusted_peer_) : std::string_view("203.0.113.9"));
    }
    for (const std::string_view bad : {std::string_view("127.0.0.1/8"), std::string_view("::ffff:127.0.0.0/96"), std::string_view("fe80::%12/64"), std::string_view("127.0.0.0/33"), std::string_view{}, std::string_view("192.0.2.1\0suffix", 16), std::string_view("192.0.2.1:80"), std::string_view("[::1]"), std::string_view("01.2.3.4"), std::string_view("fe80::1%0")}) {
        EXPECT_THROW(app.set_trusted_proxies({.cidrs_ = {std::string(bad)}}), std::invalid_argument) << bad;
    }
    app.set_trusted_proxies({});
}

TEST(Ruvia, app_startup_barrier_orders_hooks_and_rolls_back) {
    ruvia::test::tls_identity id("localhost");
    auto state = std::make_shared<startup_state>();
    auto& app = ruvia::app();
    app.clear_routes().controller<startup_controller>().set_workers({.worker_count_ = 2, .worker_queue_capacity_ = 16}).set_server_config({.max_connections_per_worker_ = 4}).set_trusted_proxies({.cidrs_ = {"::ffff:127.0.0.0/104"}, .trust_x_forwarded_proto_ = true}).disable_blocking_pool().use_worker_state<worker_state>([state] {
        if (state->outcome_ == startup_outcome::stop_during_worker_startup && !state->worker_startup_blocked_.exchange(true)) {
            state->hook_entered_.release();
            state->release_hook_.acquire();
        }
        return state;
    });
    EXPECT_THROW(app.set_listeners({{.address_ = "127.0.0.1", .service_ = ruvia::mixed_http_service{.http_port_ = 12345, .https_ = {.port_ = 12345, .tls_ = tls_cfg(id)}}}, {.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = 12345}}}), std::invalid_argument);

    for (const bool occupy_http : {true, false}) {
        asio::io_context io;
        asio::ip::tcp::acceptor occ(io);
        occ.open(asio::ip::tcp::v4());
#if defined(_WIN32)
        const BOOL excl = TRUE;
        if (::setsockopt(occ.native_handle(), SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&excl), sizeof(excl)) != 0) {
            throw std::system_error(::WSAGetLastError(), asio::system_category());
        }
#endif
        occ.bind({asio::ip::address_v4::loopback(), 0});
        occ.listen();
        ruvia::test::tcp_port_reservation res(io);
        const auto avail = res.endpoint();
        const auto busy_p = occ.local_endpoint().port();
        app.set_listeners({{.address_ = "127.0.0.1", .service_ = ruvia::mixed_http_service{.http_port_ = occupy_http ? busy_p : avail.port(), .https_ = {.port_ = occupy_http ? avail.port() : busy_p, .tls_ = tls_cfg(id)}}}});
        auto failed = std::async(std::launch::async, [&app] {
            try {
                app.run();
                return std::exception_ptr{};
            } catch (...) {
                return std::current_exception();
            }
        });
        const bool ret = failed.wait_for(3s) == std::future_status::ready;
        if (!ret) {
            app.request_stop();
        }
        EXPECT_TRUE(ret && failed.get() != nullptr && app.worker_refs().empty() && state->live_workers_.load() == 0U && state->requests_.load() == 0U && app.stats().active_connections_ == 0U && refuses_connect(io, avail));
    }

    app.add_start_hook([state, &app] {
        state->start_thread_ = std::this_thread::get_id();
        auto workers = app.worker_refs();
        if (workers.size() != 2 || state->live_workers_.load() != 2) {
            throw std::runtime_error("start hook ran before worker initialization");
        }
        for (auto& w : workers) {
            auto done = w.submit([state, env = &app.env()](ruvia::web_worker_context& c) -> ruvia::task<void> {
                if (!c.worker().is_current() || c.worker_state<worker_state>().state_ != state || &c.env() != env) {
                    throw std::runtime_error("startup job ran without worker resources");
                }
                co_return;
            }).take_value();
            if (!done.wait_for(3s)) {
                throw std::runtime_error("startup job timed out");
            }
            std::move(done).take_value();
        }
        if (state->outcome_ == startup_outcome::stop_from_caller) {
            auto done = workers.front().submit([state](ruvia::web_worker_context& c) -> ruvia::task<void> {
                state->hook_entered_.release();
                state->startup_job_cancelled_.store(co_await ruvia::sleep_for(c.worker(), 1h, c.stop_token()) == ruvia::sleep_status::cancelled);
            }).take_value();
            if (!done.wait_for(3s)) {
                throw std::runtime_error("cancellable startup job timed out");
            }
            std::move(done).take_value();
            return;
        }
        state->hook_entered_.release();
        state->release_hook_.acquire();
        if (state->outcome_ == startup_outcome::fail) {
            throw std::runtime_error("startup hook failed");
        }
        if (state->outcome_ == startup_outcome::stop_in_hook) {
            app.request_stop();
        }
    });
    app.add_start_hook([state] {
        ++state->second_hooks_;
        state->initialized_.store(true);
    });
    app.add_stop_hook([state] {
        ++state->stop_hooks_;
        state->stop_thread_ = std::this_thread::get_id();
    });

    for (const auto outcome : {startup_outcome::fail, startup_outcome::stop_during_worker_startup, startup_outcome::stop_in_hook, startup_outcome::stop_from_caller, startup_outcome::serve}) {
        state->outcome_ = outcome;
        state->initialized_ = state->startup_job_cancelled_ = state->worker_startup_blocked_ = false;
        state->requests_ = 0;
        const auto sec_before = state->second_hooks_, stop_before = state->stop_hooks_, dest_before = state->destroyed_workers_.load();
        asio::io_context io;
        ruvia::test::tcp_port_reservation res(io), tls_res(io);
        const auto ep = res.endpoint(), tls_ep = tls_res.endpoint();
        auto tls = tls_cfg(id);
        tls.client_certificates_ = {.ca_ = ruvia::tls_ca_file{.path_ = id.ca_file_}};
        app.set_listeners({{.address_ = "127.0.0.1", .service_ = ruvia::mixed_http_service{.http_port_ = ep.port(), .https_ = {.port_ = tls_ep.port(), .tls_ = std::move(tls)}}}});
        startup_run run(app, *state);
        const auto owner = run.id();
        if (!state->hook_entered_.try_acquire_for(3s)) {
            ADD_FAILURE();
            run.stop_and_join();
            if (run.failure_) {
                std::rethrow_exception(run.failure_);
            }
            return;
        }
        if (outcome == startup_outcome::stop_during_worker_startup) {
            std::this_thread::sleep_for(25ms);
            EXPECT_TRUE(app.worker_refs().empty());
            app.request_stop();
            state->release_hook_.release();
            run.join();
            EXPECT_TRUE(run.failure_ == nullptr && state->stop_hooks_ == stop_before + 1 && state->live_workers_.load() == 0U && state->destroyed_workers_.load() == dest_before + 2 && state->second_hooks_ == sec_before && state->requests_.load() == 0U);
            continue;
        }
        EXPECT_EQ(state->start_thread_, owner);
        asio::ip::tcp::socket sock(io);
        sock.connect(ep);
        asio::write(sock, asio::buffer(std::string_view("GET /ready HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")));
        sock.non_blocking(true);
        std::this_thread::sleep_for(25ms);
        std::array<char, 256> premature{};
        asio::error_code ec;
        EXPECT_TRUE(sock.read_some(asio::buffer(premature), ec) == 0U && (ec == asio::error::would_block || ec == asio::error::try_again) && state->requests_.load() == 0U && app.stats().active_connections_ == 0U);
        auto escaped = app.worker_refs().front();
        if (outcome == startup_outcome::stop_from_caller) {
            app.request_stop();
        } else {
            state->release_hook_.release();
        }
        if (outcome == startup_outcome::serve) {
            EXPECT_NE(read_response(sock).find("initialized"), std::string::npos);
            sock.close();
            ruvia::test::wait_until([&] {
                return app.stats().active_connections_ == 0;
            }, 1s);
            EXPECT_EQ(app.stats().active_connections_, 0U);
            for (const auto [fwd, exp] : std::array<std::pair<std::string_view, std::string_view>, 4>{{
                     {"", "127.0.0.1:direct:http"},
                     {"X-Forwarded-For: 198.51.100.7, 127.3.4.5\r\nX-Forwarded-Proto: https, http\r\n", "198.51.100.7:proxy:https"},
                     {"Forwarded: for=203.0.113.9;proto=http, for=_hidden;proto=https, for=127.0.0.2\r\n", "127.0.0.2:proxy:https"},
                     {"Forwarded: for=192.0.2.1;proto=https, for=\"[2001:db8::1]:4711\";proto=http, for=127.0.0.2\r\n", "2001:db8::1:proxy:http"},
                 }}) {
                EXPECT_TRUE(forwarded_matches(io, ep, fwd, exp)) << fwd;
            }
            EXPECT_TRUE(verify_tls_behaviors(io, tls_ep, ep, *state));
            app.request_stop();
        }
        run.join();
        EXPECT_TRUE(state->stop_thread_ == owner && state->stop_hooks_ == stop_before + 1 && state->live_workers_.load() == 0U && state->destroyed_workers_.load() == dest_before + 2 && !escaped.valid() && !escaped.accepting() && state->second_hooks_ == sec_before + (outcome == startup_outcome::serve ? 1 : 0) && state->requests_.load() == (outcome == startup_outcome::serve ? 1U : 0U) && state->startup_job_cancelled_.load() == (outcome == startup_outcome::stop_from_caller));
        if (outcome == startup_outcome::fail) {
            ASSERT_TRUE(run.failure_ != nullptr);
            EXPECT_THROW(std::rethrow_exception(run.failure_), std::runtime_error);
        } else {
            EXPECT_EQ(run.failure_, nullptr);
        }
    }

    // Pre-run stop latch is consumed by the first run(), allowing the next run() to start.
    {
        state->outcome_ = startup_outcome::serve;
        const auto sec_before = state->second_hooks_, stop_before = state->stop_hooks_;
        asio::io_context io;
        ruvia::test::tcp_port_reservation res(io);
        app.set_listeners({{.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = res.endpoint().port()}}});
        app.request_stop();
        auto latched = std::async(std::launch::async, [&app] {
            app.run();
        });
        const bool ret = latched.wait_for(3s) == std::future_status::ready;
        if (!ret) {
            app.request_stop();
            state->release_hook_.release();
        }
        latched.get();
        EXPECT_TRUE(ret && state->second_hooks_ == sec_before && state->stop_hooks_ == stop_before + 1 && state->live_workers_.load() == 0U);
        startup_run run(app, *state);
        ASSERT_TRUE(state->hook_entered_.try_acquire_for(3s));
        run.stop_and_join();
        EXPECT_TRUE(run.failure_ == nullptr && state->second_hooks_ == sec_before && state->stop_hooks_ == stop_before + 2);
    }
    app.set_trusted_proxies({});
    app.clear_start_hooks().clear_stop_hooks();
}

TEST(Ruvia, web_worker_validates_callbacks_before_endpoint_admission) {
    const ruvia::web_worker_ref empty;
    using signature = ruvia::task<void>(ruvia::web_worker_context&);
    const auto reject_empty = [&empty](auto fn) {
        EXPECT_THROW((void)empty.post(std::move(fn)), std::invalid_argument);
        EXPECT_THROW((void)empty.submit(std::move(fn)), std::invalid_argument);
        EXPECT_THROW((void)empty.call(std::move(fn)), std::invalid_argument);
    };
    reject_empty(static_cast<signature*>(nullptr));
    reject_empty(ruvia::move_only_function<signature>{});

    const auto job = [](ruvia::web_worker_context&) -> ruvia::task<void> {
        co_return;
    };
    auto posted = empty.post(job);
    auto submitted = empty.submit(job);
    EXPECT_TRUE(posted.status() == ruvia::post_status::stopping && std::move(posted).take_rejected());
    EXPECT_TRUE(submitted.status() == ruvia::post_status::stopping && std::move(submitted).take_rejected());
}

struct reset_source_job final {
    reset_source_job(ruvia::web_worker_ref& source, std::atomic<unsigned>& runs) noexcept :
        source_(&source),
        id_(source.id()),
        runs_(runs) {}
    reset_source_job(reset_source_job&& other) noexcept :
        id_(other.id_),
        runs_(other.runs_) {
        if (auto* source = std::exchange(other.source_, nullptr)) {
            *source = {};
        }
    }
    ruvia::task<void> operator()(ruvia::web_worker_context& context) const {
        EXPECT_EQ(context.worker().id(), id_);
        ++runs_;
        co_return;
    }
    ruvia::web_worker_ref* source_{};
    ruvia::worker_id id_;
    std::atomic<unsigned>& runs_;
};

ruvia::task<void> exercise_worker_calls(ruvia::web_worker_context& caller, ruvia::web_worker_ref target) {
    const auto before = target.stats().accepted_;
    {
        auto dropped = target.call([](ruvia::web_worker_context&) -> ruvia::task<void> {
            ADD_FAILURE() << "discarded cold task executed";
            co_return;
        });
    }
    EXPECT_EQ(target.stats().accepted_, before);
    const auto rejected = [](ruvia::web_worker_context&) -> ruvia::task<void> {
        ADD_FAILURE() << "inactive call executed";
        co_return;
    };
    ruvia::stop_source stop;
    stop.request_stop();
    EXPECT_THROW(co_await target.call(rejected, {.stop_token_ = stop.token()}), std::system_error);
    EXPECT_THROW(co_await target.call(rejected, {.timeout_ = ruvia::operation_timeout(std::chrono::steady_clock::now() - 1s)}), std::system_error);
    EXPECT_EQ(target.stats().accepted_, before);

    auto result = ruvia::web_worker_ref(target).call([value = std::make_unique<int>(41)](ruvia::web_worker_context& c) -> ruvia::task<int> {
        co_await ruvia::yield(c.worker());
        EXPECT_TRUE(c.worker().is_current());
        co_return *value + 1;
    });
    EXPECT_EQ(co_await std::move(result), 42);
    EXPECT_TRUE(caller.worker().is_current());
    EXPECT_THROW(co_await target.call([](ruvia::web_worker_context&) -> ruvia::task<void> {
        throw std::domain_error("remote job");
        co_return;
    }),
        std::domain_error);
    co_await target.call([id = target.id()](ruvia::web_worker_context& c) -> ruvia::task<void> {
        EXPECT_EQ(c.worker().id(), id);
        co_return;
    });
}

TEST(Ruvia, web_worker_calls_own_cold_jobs_and_rethrow_on_the_caller) {
    auto& app = ruvia::app();
    asio::io_context io;
    ruvia::test::tcp_port_reservation port(io);
    app.set_workers({.worker_count_ = 2}).set_listeners({{.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = port.endpoint().port()}}});
    std::atomic<unsigned> runs{};
    app.add_start_hook([&app, &runs] {
        const auto workers = app.worker_refs();
        auto source = workers.back();
        auto posted = source.post(reset_source_job(source, runs));
        EXPECT_TRUE(posted.accepted() && !source.valid());
        source = workers.back();
        auto submitted = source.submit(reset_source_job(source, runs)).take_value();
        EXPECT_FALSE(source.valid());
        std::move(submitted).take_value();
        source = workers.back();
        auto call = source.call(reset_source_job(source, runs));
        EXPECT_FALSE(source.valid());
        auto job = workers.front().submit([target = workers.back(), call = std::move(call)](ruvia::web_worker_context& c) mutable -> ruvia::task<void> {
            co_await std::move(call);
            co_await exercise_worker_calls(c, target);
        }).take_value();
        if (!job.wait_for(3s)) {
            throw std::runtime_error("worker RPC timed out");
        }
        std::move(job).take_value();
        app.request_stop();
    });
    app.run();
    app.clear_start_hooks();
    EXPECT_EQ(runs.load(), 3U);
}

TEST(Ruvia, web_worker_root_retires_jobs_and_completes_discarded_admissions) {
    auto& app = ruvia::app();
    asio::io_context io;
    ruvia::test::tcp_port_reservation port(io);
    const ruvia::test::scoped_temp_directory dir("ruvia-startup-env");
    const auto path = dir.path() / "startup.env";
    ASSERT_TRUE(std::ofstream(path) << "RUVIA_STARTUP_ENV=configured\n");
    ruvia::env source;
    ruvia::env custom_env(std::move(source));
    app.set_env(std::move(source));
    EXPECT_THROW(app.load_dotenv(path), std::logic_error);
    custom_env.set("RUVIA_STARTUP_ENV", "configured");
    app.set_env(std::move(custom_env));
    EXPECT_EQ(app.env().get("RUVIA_STARTUP_ENV"), "configured");
    app.set_workers({.worker_count_ = 1, .worker_queue_capacity_ = 1}).set_listeners({{.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = port.endpoint().port()}}});
    std::binary_semaphore entered(0), release(0);
    std::atomic<bool> ran{false};
    std::optional<ruvia::root_task<void>> cancelled;
    ruvia::web_worker_ref worker;
    app.add_start_hook([&] {
        EXPECT_THROW(app.set_env(ruvia::env{}), std::logic_error);
        EXPECT_EQ(app.env().get("RUVIA_STARTUP_ENV"), "configured");
        worker = app.worker_for(std::uint64_t{0});
        auto payload = std::make_shared<int>(42);
        const std::weak_ptr<int> retired = payload;
        auto failed = worker.submit([owned = std::move(payload)](ruvia::web_worker_context&) -> ruvia::task<void> {
            throw std::domain_error(std::to_string(*owned));
        });
        ASSERT_TRUE(failed.accepted() && failed.value().wait_for(3s) && retired.expired());
        EXPECT_THROW(std::move(failed).take_value().take_value(), std::domain_error);
        auto blocker = worker.post([&](ruvia::web_worker_context&) -> ruvia::task<void> {
            entered.release();
            (void)release.try_acquire_for(3s);
            co_return;
        });
        ASSERT_TRUE(blocker.accepted() && entered.try_acquire_for(3s));
        auto queued = worker.submit([&](ruvia::web_worker_context&) -> ruvia::task<void> {
            ran.store(true);
            co_return;
        });
        if (!queued.accepted()) {
            release.release();
            throw std::runtime_error("queued job rejected");
        }
        cancelled.emplace(std::move(queued).take_value());
        auto full = worker.submit([](ruvia::web_worker_context&) -> ruvia::task<void> {
            co_return;
        });
        EXPECT_TRUE(full.status() == ruvia::post_status::queue_full && static_cast<bool>(std::move(full).take_rejected()));

        // The cold call already owns its callback. Full queues must reject
        // before transferring it into a target job, even if that move throws.
        struct guarded_job final {
            explicit guarded_job(bool& reject) noexcept :
                reject_(reject) {}
            guarded_job(guarded_job&& other) :
                reject_(other.reject_) {
                if (reject_) {
                    throw std::logic_error("prepared work without a reservation");
                }
            }
            ruvia::task<void> operator()(ruvia::web_worker_context&) const {
                throw std::logic_error("full queue invoked a rejected call");
            }
            bool& reject_;
        };
        bool reject = false;
        auto call = worker.call(guarded_job(reject), {.timeout_ = 2s});
        reject = true;
        try {
            ruvia::sync_wait(std::move(call));
            ADD_FAILURE() << "full queue admitted a call";
        } catch (const std::system_error& error) {
            EXPECT_EQ(error.code(), std::errc::resource_unavailable_try_again);
        }
        app.request_stop();
        release.release();
        EXPECT_TRUE(cancelled->wait_for(3s));
    });
    app.run();
    app.clear_start_hooks();
    const auto stats = worker.stats();
    EXPECT_EQ(stats.accepted_, 3U);
    EXPECT_EQ(stats.queue_full_, 2U);
    EXPECT_EQ(stats.completed_, 2U);
    EXPECT_EQ(stats.failed_, 1U);
    EXPECT_EQ(stats.outstanding_, 0U);
    ASSERT_TRUE(!ran.load() && cancelled && cancelled->ready());
    try {
        std::move(*cancelled).take_value();
        ADD_FAILURE();
    } catch (const std::system_error& e) {
        EXPECT_EQ(e.code(), std::errc::operation_canceled);
    }
}

}  // namespace startup_test
