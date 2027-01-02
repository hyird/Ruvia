#include <exception>
#include <limits>
#include <memory>
#include <semaphore>
#include <system_error>
#include <vector>

#include <asio/error.hpp>
#include <asio/socket_base.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>

#include "http_client_result.h"
#include "http_server_fixture.h"
#include "ruvia/http_tunnel.h"
#include "ruvia/routes.h"
#include "ruvia/streaming.h"
#include "ruvia/task_group.h"
#include "ruvia/websocket.h"
#include "ruvia/worker_capability.h"
#include "ruvia/worker_signal.h"
#ifdef RUVIA_ENABLE_DATABASE
#include "ruvia/db_installer.h"
#endif
#ifdef RUVIA_ENABLE_REDIS
#include "ruvia/redis_executor.h"
#include "ruvia/redis_installer.h"
#endif

namespace lifecycle_test {
using namespace std::chrono_literals;
using ruvia::test::app_run;

struct shared_state final {
    std::counting_semaphore<16> started_{0};
    std::atomic<unsigned> stop_hooks_{};
    std::atomic<bool> slow_entered_{}, release_slow_{}, slow_saw_stop_{};
    std::atomic<bool> stuck_entered_{}, stuck_cancelled_{};
    std::atomic<bool> upgrade_held_{}, upgrade_handler_ran_{}, socket_open_{}, tunnel_open_{};
};

shared_state& state() {
    static shared_state v;
    return v;
}

class held_upgrade final {
public:
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next) {
        state().upgrade_held_ = true;
        const auto stop = c.stop_token();
        while (!stop.stop_requested()) {
            (void)co_await ruvia::sleep_for(c.worker(), 1ms, stop);
        }
        co_await next();
    }
};

bool stopped_read(ruvia::upgraded_context& c, std::error_code error) {
    return c.stop_token().stop_requested() && (error == std::errc::operation_canceled || error == asio::error::operation_aborted);
}

class lifecycle_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.get("/fast", &lifecycle_controller::fast);
        r.get("/slow", &lifecycle_controller::slow);
        r.get("/stuck", &lifecycle_controller::stuck);
        r.websocket("/held-socket", &lifecycle_controller::held_socket, held_upgrade{});
        r.websocket("/socket", &lifecycle_controller::open_socket);
        r.connect("lifecycle-target.test:443", &lifecycle_controller::echo_tunnel);
    }

private:
    ruvia::task<ruvia::http_response> fast(ruvia::buffered_context&) {
        co_return ruvia::response::text(std::string_view("fast"));
    }
    ruvia::task<ruvia::http_response> slow(ruvia::buffered_context& c) {
        auto& s = state();
        s.slow_entered_ = true;
        const auto stop = c.stop_token();
        while (!s.release_slow_.load() && !stop.stop_requested()) {
            (void)co_await ruvia::sleep_for(c.worker(), 1ms, stop);
        }
        s.slow_saw_stop_ = stop.stop_requested();
        co_return ruvia::response::text(std::string_view("slow-done"));
    }
    ruvia::task<ruvia::http_response> stuck(ruvia::buffered_context& c) {
        auto& s = state();
        s.stuck_entered_ = true;
        s.stuck_cancelled_ = co_await ruvia::sleep_for(c.worker(), 1h, c.stop_token()) == ruvia::sleep_status::cancelled;
        co_return ruvia::response::text(std::string_view("stuck-done"));
    }
    ruvia::task<void> held_socket(ruvia::upgraded_context&, ruvia::websocket&) {
        state().upgrade_handler_ran_ = true;
        co_return;
    }
    ruvia::task<void> open_socket(ruvia::upgraded_context& c, ruvia::websocket& ws) {
        state().socket_open_ = true;
        for (;;) {
            const auto msg = co_await ws.read();
            if (!msg) {
                EXPECT_TRUE(stopped_read(c, msg.error())) << msg.error();
                co_return;
            }
            if (!*msg) {
                co_return;
            }
        }
    }
    ruvia::task<void> echo_tunnel(ruvia::upgraded_context& c, ruvia::http_tunnel& t) {
        state().tunnel_open_ = true;
        for (;;) {
            const auto b = co_await t.read();
            if (!b) {
                EXPECT_TRUE(stopped_read(c, b.error())) << b.error();
                co_return;
            }
            if (!*b) {
                if (!c.stop_token().stop_requested()) {
                    ruvia::http_client_test::check_client(co_await t.finish());
                }
                co_return;
            }
            ruvia::http_client_test::check_client(co_await t.write(**b));
        }
    }
};

void install_hooks() {
    static std::once_flag once;
    std::call_once(once, [] {
        ruvia::app().controller<lifecycle_controller>().add_start_hook([] {
            state().started_.release();
        }).add_stop_hook([] {
            state().stop_hooks_.fetch_add(1);
        });
    });
}

template <typename pred_t>
bool read_until(asio::ip::tcp::socket& s, std::string& rx, pred_t&& done, std::chrono::milliseconds limit = 5s) {
    s.non_blocking(true);
    const auto dl = std::chrono::steady_clock::now() + limit;
    std::array<char, 1024> buf{};
    while (!done(rx) && std::chrono::steady_clock::now() < dl) {
        asio::error_code ec;
        rx.append(buf.data(), s.read_some(asio::buffer(buf), ec));
        if (ec == asio::error::would_block || ec == asio::error::try_again) {
            std::this_thread::sleep_for(1ms);
            continue;
        }
        if (ec) {
            return true;
        }
    }
    return false;
}

bool read_to_end(asio::ip::tcp::socket& s, std::string& rx, std::chrono::milliseconds limit = 5s) {
    return read_until(s, rx, [](const std::string&) {
        return false;
    }, limit);
}

std::string_view after_head(std::string_view rx) {
    const auto p = rx.find("\r\n\r\n");
    return p == std::string_view::npos ? std::string_view{} : rx.substr(p + 4);
}

void send(asio::ip::tcp::socket& s, std::string_view bytes) {
    asio::write(s, asio::buffer(bytes));
}

void send_ws_upgrade(asio::ip::tcp::socket& s, std::string_view path) {
    send(s, "GET " + std::string(path) + " HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n");
}

struct app_session final {
    asio::io_context io_;
    ruvia::test::tcp_port_reservation res_{io_};
    asio::ip::tcp::endpoint ep_{res_.endpoint()};
    ruvia::application& app_{ruvia::app()};
    std::optional<app_run> run_;
    bool started_{false};

    app_session(std::size_t workers, ruvia::server_config cfg) {
        install_hooks();
        app_.set_workers({.worker_count_ = workers}).set_server_config(cfg).set_listeners({{.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = ep_.port()}}});
        run_.emplace(app_);
        started_ = state().started_.try_acquire_for(3s);
        EXPECT_TRUE(started_);
    }
    ~app_session() {
        stop();
    }
    void join() {
        if (run_) {
            run_->join();
            EXPECT_TRUE(run_->failure() == nullptr);
            run_.reset();
        }
    }
    void stop() {
        if (run_) {
            if (started_) {
                app_.request_stop();
            }
            join();
        }
    }
};

TEST(Ruvia, app_multi_worker_restarts_after_idle_connections_and_pending_accepts) {
    install_hooks();
    auto& app = ruvia::app();
    asio::io_context io;
    ruvia::test::tcp_port_reservation res(io);
    const auto ep = res.endpoint();
    for (unsigned cycle = 0; cycle < 3; ++cycle) {
        app.set_workers({.worker_count_ = 2}).set_server_config({.connection_scan_interval_ = 5ms, .max_connections_per_worker_ = 64}).set_listeners({{.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = ep.port()}}});
        app_run run(app);
        EXPECT_TRUE(state().started_.try_acquire_for(3s));
        EXPECT_EQ(app.worker_refs().size(), 2U);
        std::vector<asio::ip::tcp::socket> idle;
        if (cycle != 0) {
            for (unsigned i = 0; i < 16; ++i) {
                idle.emplace_back(io);
                idle.back().connect(ep);
            }
            for (unsigned i = 0; i < 24; ++i) {
                asio::ip::tcp::socket aborted(io);
                aborted.connect(ep);
                aborted.set_option(asio::socket_base::linger(true, 0));
                aborted.close();
            }
            std::vector<asio::ip::tcp::socket> reqs;
            for (unsigned i = 0; i < 24; ++i) {
                reqs.emplace_back(io);
                reqs.back().connect(ep);
                send(reqs.back(), "GET /fast HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
            }
            for (auto& s : reqs) {
                std::string resp;
                EXPECT_TRUE(read_to_end(s, resp) && resp.starts_with("HTTP/1.1 200 ") && resp.ends_with("fast"));
            }
        }
        app.request_stop();
        run.join();
        EXPECT_TRUE(run.failure() == nullptr);
        for (auto& s : idle) {
            std::string resp;
            EXPECT_TRUE(read_to_end(s, resp) && resp.empty());
        }
        EXPECT_TRUE(app.worker_refs().empty() && app.stats().active_connections_ == 0U);
        asio::ip::tcp::socket stopped(io);
        asio::error_code ec;
        stopped.connect(ep, ec);
        EXPECT_EQ(ec, asio::error::connection_refused);
    }
}

TEST(Ruvia, app_unsigned_max_timeouts_preserve_response_delivery) {
    const auto huge = std::chrono::duration<std::uint64_t, std::milli>{(std::numeric_limits<std::uint64_t>::max)()};
    app_session sess(1, {.idle_timeout_ = huge, .connection_scan_interval_ = huge, .request_header_timeout_ = huge, .request_body_timeout_ = huge, .header_completion_timeout_ = huge, .body_completion_timeout_ = huge, .write_timeout_ = huge});
    asio::ip::tcp::socket cli(sess.io_);
    cli.connect(sess.ep_);
    send(cli, "GET /fast HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    std::string resp;
    EXPECT_TRUE(read_to_end(cli, resp) && resp.starts_with("HTTP/1.1 200 ") && resp.ends_with("fast"));
    cli.close();
}

TEST(Ruvia, app_stop_closes_http_upgrades_websockets_and_tunnels_at_once) {
    auto& st = state();
    st.slow_entered_ = st.release_slow_ = st.slow_saw_stop_ = false;
    st.upgrade_held_ = st.upgrade_handler_ran_ = st.socket_open_ = st.tunnel_open_ = false;
    const auto stop_before = st.stop_hooks_.load();
    app_session sess(1, {.connection_scan_interval_ = 5ms});

    // 1) Idle keep-alive HTTP connection.
    asio::ip::tcp::socket idle(sess.io_);
    idle.connect(sess.ep_);
    send(idle, "GET /fast HTTP/1.1\r\nHost: localhost\r\n\r\n");
    std::string idle_resp;
    EXPECT_FALSE(read_until(idle, idle_resp, [](const std::string& v) {
        return v.ends_with("fast");
    }));
    EXPECT_TRUE(idle_resp.starts_with("HTTP/1.1 200 "));

    // 2) Partial head & 3) in-flight /slow.
    asio::ip::tcp::socket partial(sess.io_), busy(sess.io_);
    partial.connect(sess.ep_);
    send(partial, "GET /fa");
    busy.connect(sess.ep_);
    send(busy, "GET /slow HTTP/1.1\r\nHost: localhost\r\n\r\n");

    // 4) Upgrade held inside middleware chain (must close without 101 and never run handler).
    asio::ip::tcp::socket held_ws(sess.io_);
    held_ws.connect(sess.ep_);
    send_ws_upgrade(held_ws, "/held-socket");

    // 5) Established WebSocket (must close without Close frame after 101).
    asio::ip::tcp::socket ws(sess.io_);
    ws.connect(sess.ep_);
    send_ws_upgrade(ws, "/socket");
    std::string ws_rx;
    EXPECT_FALSE(read_until(ws, ws_rx, [](const std::string& v) {
        return v.find("\r\n\r\n") != std::string::npos;
    }));
    EXPECT_TRUE(ws_rx.starts_with("HTTP/1.1 101 "));

    // 6) Established CONNECT tunnel (must echo "ping" then close immediately on stop).
    asio::ip::tcp::socket tunnel(sess.io_);
    tunnel.connect(sess.ep_);
    send(tunnel, "CONNECT lifecycle-target.test:443 HTTP/1.1\r\nHost: lifecycle-target.test:443\r\n\r\n");
    std::string tun_head, echoed;
    EXPECT_FALSE(read_until(tunnel, tun_head, [](const std::string& v) {
        return v.ends_with("\r\n\r\n");
    }));
    EXPECT_TRUE(tun_head.starts_with("HTTP/1.1 200 "));
    ruvia::test::wait_until([&] {
        return st.slow_entered_.load() && st.upgrade_held_.load() && st.socket_open_.load() && st.tunnel_open_.load() && sess.app_.stats().active_connections_ == 6;
    }, 3s);
    send(tunnel, "ping");
    EXPECT_FALSE(read_until(tunnel, echoed, [](const std::string& v) {
        return v.size() >= 4;
    }));
    EXPECT_EQ(echoed, "ping");

    const auto t0 = std::chrono::steady_clock::now();
    sess.app_.request_stop();
    for (auto* s : {&idle, &partial, &busy, &held_ws, &tunnel}) {
        std::string rest;
        EXPECT_TRUE(read_to_end(*s, rest, 3s) && rest.empty());
    }
    EXPECT_TRUE(read_to_end(ws, ws_rx, 3s) && after_head(ws_rx).empty());
    sess.join();
    EXPECT_LT(std::chrono::steady_clock::now() - t0, 3s);
    EXPECT_TRUE(st.slow_saw_stop_.load() && !st.upgrade_handler_ran_.load());
    EXPECT_EQ(st.stop_hooks_.load(), stop_before + 1);
    EXPECT_EQ(sess.app_.stats().active_connections_, 0U);
}

TEST(Ruvia, app_connection_cap_evicts_the_oldest_idle_connection) {
    auto& st = state();
    st.stuck_entered_ = st.slow_entered_ = st.release_slow_ = false;
    app_session sess(1, {.connection_scan_interval_ = 5ms, .max_connections_per_worker_ = 2});
    const auto served = [](asio::ip::tcp::socket& s) {
        send(s, "GET /fast HTTP/1.1\r\nHost: localhost\r\n\r\n");
        std::string resp;
        return !read_until(s, resp, [](const std::string& v) {
            return v.ends_with("fast");
        }) &&
            resp.starts_with("HTTP/1.1 200 ");
    };
    asio::ip::tcp::socket oldest(sess.io_), newer(sess.io_), admitted(sess.io_), refused(sess.io_);
    oldest.connect(sess.ep_);
    EXPECT_TRUE(served(oldest));
    newer.connect(sess.ep_);
    EXPECT_TRUE(served(newer));
    ruvia::test::wait_until([&] {
        return sess.app_.stats().active_connections_ == 2;
    }, 3s);
    admitted.connect(sess.ep_);
    std::string evicted, rej;
    EXPECT_TRUE(served(admitted) && read_to_end(oldest, evicted) && evicted.empty() && served(newer) && sess.app_.stats().connections_refused_ == 0U);
    send(newer, "GET /stuck HTTP/1.1\r\nHost: localhost\r\n\r\n");
    send(admitted, "GET /slow HTTP/1.1\r\nHost: localhost\r\n\r\n");
    ruvia::test::wait_until([&] {
        return st.stuck_entered_.load() && st.slow_entered_.load();
    }, 3s);
    refused.connect(sess.ep_);
    EXPECT_TRUE(read_to_end(refused, rej) && rej.empty() && sess.app_.stats().connections_refused_ == 1U);
}

TEST(Ruvia, app_connection_timeouts_honor_coarse_scan_clock) {
    constexpr auto header_timeout = 200ms;
    app_session sess(1, {.connection_scan_interval_ = 300ms, .request_header_timeout_ = header_timeout});
    asio::ip::tcp::socket active(sess.io_);
    active.connect(sess.ep_);
    send(active, "GET /fast HTTP/1.1\r\nHost: localhost\r\nX-Pad: ");
    for (int i = 0; i < 120; ++i) {
        std::this_thread::sleep_for(10ms);
        send(active, "a");
    }
    send(active, "\r\n\r\n");
    std::string resp;
    EXPECT_FALSE(read_until(active, resp, [](const std::string& v) {
        return v.ends_with("fast");
    }));
    EXPECT_TRUE(resp.starts_with("HTTP/1.1 200 "));

    const auto t0 = std::chrono::steady_clock::now();
    asio::ip::tcp::socket silent(sess.io_);
    silent.connect(sess.ep_);
    std::string bytes;
    EXPECT_TRUE(read_to_end(silent, bytes, 5s) && bytes.empty());
    EXPECT_GE(std::chrono::steady_clock::now() - t0, header_timeout);
}

TEST(Ruvia, app_stop_during_capability_connect_preserves_independent_failure) {
    struct failing_capability final {
        explicit failing_capability(const ruvia::worker_ref& worker) :
            closed_(worker) {}

        ruvia::task<void> connect() {
            ruvia::app().request_stop();
            co_await closed_.wait();
            throw std::system_error(std::make_error_code(std::errc::io_error));
        }

        void close_now() noexcept {
            closed_.notify();
        }

        ruvia::worker_signal closed_;
    };

    install_hooks();
    auto& app = ruvia::app();
    asio::io_context io;
    ruvia::test::tcp_port_reservation res(io);
    app.set_workers({.worker_count_ = 1}).set_listeners({{.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = res.endpoint().port()}}});
    app.install([](ruvia::worker_capability_catalog& catalog) {
        catalog.provide<failing_capability>([](const ruvia::worker_capability_context& context) {
            return std::make_unique<failing_capability>(context.worker_);
        });
    });
    std::exception_ptr failure;
    try {
        app.run();
    } catch (...) {
        failure = std::current_exception();
    }
    app.install([](ruvia::worker_capability_catalog& catalog) {
        catalog.erase<failing_capability>();
    });
    ASSERT_NE(failure, nullptr);
    try {
        std::rethrow_exception(failure);
    } catch (const std::system_error& error) {
        EXPECT_EQ(error.code(), std::errc::io_error);
    }
}

#ifdef RUVIA_ENABLE_REDIS
TEST(Ruvia, app_stop_during_capability_connect_returns_normally) {
    install_hooks();
    auto& app = ruvia::app();
    asio::io_context io;
    asio::ip::tcp::acceptor silent_redis(io, {asio::ip::address_v4::loopback(), 0});
    ruvia::test::tcp_port_reservation res(io);
    app.set_workers({.worker_count_ = 1}).set_listeners({{.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = res.endpoint().port()}}});
    const ruvia::redis_config config{.port_ = silent_redis.local_endpoint().port(), .password_ = "secret", .pool_size_per_worker_ = 1, .connect_timeout_ = std::nullopt};
    app.install(ruvia::use_redis(config)).install(ruvia::use_redis({.alias_ = "second", .config_ = config}));
#ifdef RUVIA_ENABLE_DATABASE
#ifdef RUVIA_ENABLE_MARIADB
    constexpr auto driver = ruvia::db_driver::mariadb;
#else
    constexpr auto driver = ruvia::db_driver::postgresql;
#endif
    app.install(ruvia::use_db(ruvia::db_registration_config{.config_ = {.driver_ = driver}, .query_cache_ = ruvia::db_query_cache_registration{}}));
#endif
    std::optional<app_run> run(std::in_place, app);
    silent_redis.non_blocking(true);
    asio::ip::tcp::socket first(io), second(io);
    for (auto* peer : {&first, &second}) {
        ruvia::test::wait_until([&] {
            asio::error_code ec;
            silent_redis.accept(*peer, ec);
            return !ec;
        }, 3s);
        std::string auth;
        EXPECT_FALSE(read_until(*peer, auth, [](const std::string& v) {
            return !v.empty();
        }));
        EXPECT_FALSE(auth.empty());
    }
    EXPECT_TRUE(app.worker_refs().empty() && !app.worker_for(std::uint64_t{0}).valid());
    app.request_stop();
    run->join();
    EXPECT_TRUE(run->failure() == nullptr);
    run.reset();
#ifdef RUVIA_ENABLE_DATABASE
    app.install(ruvia::clear_db());
#endif
    app.install(ruvia::clear_redis());
}
#endif

TEST(Ruvia, running_application_rejects_invalid_config_mutations_with_logic_error) {
    app_session sess(1, {});
    auto& app = sess.app_;
    EXPECT_THROW(app.set_listeners(std::initializer_list<ruvia::listen_config>{}), std::logic_error);
    EXPECT_THROW(app.add_start_hook(nullptr), std::logic_error);
    EXPECT_THROW(app.add_stop_hook(nullptr), std::logic_error);
    EXPECT_THROW(app.set_static_root({}), std::logic_error);
    EXPECT_THROW(app.set_trusted_proxies({.cidrs_ = {"not-a-cidr"}}), std::logic_error);
    EXPECT_THROW(app.set_server_config({.max_connections_per_worker_ = 0}), std::logic_error);
    EXPECT_THROW(app.set_callbacks({}), std::logic_error);
}

}  // namespace lifecycle_test
