#include <atomic>
#include <fstream>
#include <future>
#include <memory>
#include <semaphore>
#include <stdexcept>
#include <thread>
#include <utility>

#if !defined(_WIN32)
#include <cerrno>
#include <fcntl.h>
#include <sys/socket.h>
#endif

#include "request_stream_fixture.h"
#include "route_test_state.h"
#include "ruvia/routes.h"
#include "ruvia/server_connection.h"
#include "ruvia/static_root.h"

namespace listener_transactions_test {
using namespace std::chrono_literals;
using namespace request_stream_test;

worker_pool_fixture& controls() {
    static worker_pool_fixture v(1, 1);
    return v;
}
ruvia::worker_ref ctl_worker() {
    return controls().w0();
}
template <typename T>
T ctl(ruvia::task<T> t) {
    return controls().call0(std::move(t));
}

std::binary_semaphore started{0};

class transaction_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.get("/ready", &transaction_controller::ready);
        r.get("/limited", &transaction_controller::ready, ruvia::rate_limit({.max_requests_ = 1, .window_ = std::chrono::milliseconds(600000)}));
    }

private:
    struct preparation_guard final {
        preparation_guard() {
            if (ctl_worker().is_current()) {
                throw std::logic_error("route preparation blocked the caller worker");
            }
        }
    } guard_;
    ruvia::task<ruvia::http_response> ready(ruvia::buffered_context&) {
        co_return ruvia::response::text("ready");
    }
};

ruvia::task<void> serve_connection(ruvia::server_connection& conn) {
    (void)co_await conn.read();
    constexpr std::string_view resp = "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nConnection: close\r\n\r\nready";
    co_await conn.write(bytes_of(resp));
    co_await conn.finish();
}

struct running_app final {
    ruvia::application& app_;
    ruvia::test::app_run run_;
    explicit running_app(ruvia::application& app, bool wait_ctrl = true) :
        app_(app),
        run_(app) {
        EXPECT_TRUE(started.try_acquire_for(10s));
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
        app_.request_stop();
        run_.join();
    }
};

std::string request(asio::io_context& io, const asio::ip::tcp::endpoint& ep, std::string_view path = "/ready") {
    return ruvia::test::exchange(io, ep, "GET " + std::string(path) + " HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
}
std::string tls_request(asio::io_context& io, const asio::ip::tcp::endpoint& ep, const ruvia::test::tls_identity& id) {
    auto cli = make_tls_client_ctx(&id.ca_file_);
    auto s = dial_tls_client(io, cli, ep);
    asio::write(s, asio::buffer(std::string_view("GET /ready HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")));
    return ruvia::test::read_to_end(s);
}

ruvia::native_socket inherited_socket(asio::io_context& io, const asio::ip::tcp::endpoint& ep) {
    asio::ip::tcp::acceptor sock(io);
    sock.open(asio::ip::tcp::v4());
#if !defined(_WIN32)
    sock.set_option(asio::socket_base::reuse_address(true));
    const int on = 1;
    if (::setsockopt(sock.native_handle(), SOL_SOCKET, SO_REUSEPORT, &on, sizeof(on)) != 0) {
        throw std::system_error(errno, std::generic_category());
    }
#endif
    sock.bind(ep);
    sock.listen();
    return sock.release();
}

void arm_raw(ruvia::application& app, std::size_t workers, std::initializer_list<ruvia::listen_config> ls, ruvia::http_server_callbacks cb = {.connection_ = &serve_connection}) {
    app.clear_routes().controller<transaction_controller>().set_workers({.worker_count_ = workers}).set_listeners(ls).clear_rate_limit().set_callbacks(std::move(cb)).clear_start_hooks().add_start_hook([] {
        started.release();
    });
}

#if defined(_WIN32)
constexpr std::size_t inherited_per_listener = 1;
#else
constexpr std::size_t inherited_per_listener = 2;
#endif

TEST(Ruvia, adding_first_routed_listener_and_async_tls_keep_caller_responsive) {
    const ruvia::test::tls_identity id("async-addition", "DNS:localhost");
    asio::io_context io;
    ruvia::test::tcp_port_reservation raw(io), routed(io), sec(io);
    auto& app = ruvia::app();
    arm_raw(app, 1, {{.address_ = "127.0.0.1", .service_ = ruvia::connection_service{.port_ = raw.endpoint().port()}}});
    running_app run(app);

    ctl(app.add_listener(ctl_worker(), {.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = routed.endpoint().port()}}));
    EXPECT_TRUE(request(io, routed.endpoint()).ends_with("ready") && request(io, routed.endpoint(), "/limited").starts_with("HTTP/1.1 200 ") && request(io, routed.endpoint(), "/limited").starts_with("HTTP/1.1 429 ") && request(io, raw.endpoint()).ends_with("ready"));

    std::binary_semaphore entered{0}, release{0};
    ASSERT_EQ(controls().blocking_->post([&] {
        entered.release();
        release.acquire();
    }),
        ruvia::post_status::accepted);
    entered.acquire();
    auto add = controls().submit0(app.add_listener(ctl_worker(), {.address_ = "127.0.0.1", .service_ = ruvia::connection_service{.port_ = sec.endpoint().port(), .tls_ = ruvia::connection_tls{.config_ = tls_cfg(id)}}}));
    std::promise<void> hb;
    auto obs = hb.get_future();
    ASSERT_EQ(ctl_worker().post([&hb] {
        hb.set_value();
    }),
        ruvia::post_status::accepted);
    EXPECT_TRUE(obs.wait_for(1s) == std::future_status::ready && controls().blocking_->stats().queued_ == 1U && request(io, raw.endpoint()).ends_with("ready"));
    release.release();
    obs.wait();
    std::move(add).take_value();
    EXPECT_TRUE(tls_request(io, sec.endpoint(), id).ends_with("ready"));
}

struct binding_observation final {
    std::atomic<unsigned> attempts_{};
    std::atomic<unsigned> live_{};
    std::atomic<unsigned> wrong_thread_{};
};

class fallible_binding final {
public:
    explicit fallible_binding(std::shared_ptr<binding_observation> state) :
        state_(std::move(state)) {}
    fallible_binding(fallible_binding&&) noexcept = default;
    fallible_binding(const fallible_binding& other) :
        state_(other.state_),
        owner_(std::this_thread::get_id()) {
        if (state_->attempts_++ == 1) {
            throw std::runtime_error("second worker rejected its binding");
        }
        ++state_->live_;
    }
    ~fallible_binding() {
        if (state_ && owner_ != std::thread::id{}) {
            if (owner_ != std::this_thread::get_id()) {
                ++state_->wrong_thread_;
            }
            --state_->live_;
        }
    }
    ruvia::task<void> invoke(ruvia::context&, ruvia::next& next) {
        co_await next();
    }

private:
    std::shared_ptr<binding_observation> state_;
    std::thread::id owner_;
};

TEST(Ruvia, first_routed_listener_retires_partial_and_cancelled_bindings_before_retry) {
    const ruvia::test::scoped_temp_directory dir("ruvia-late-static-root");
    const auto file = dir.path() / "version.txt";
    std::ofstream(file) << "initial";
    ruvia::static_root_publisher root({.root_ = dir.path(), .refresh_interval_ = std::nullopt});
    asio::io_context io;
    ruvia::test::tcp_port_reservation raw(io), routed(io);
    auto state = std::make_shared<binding_observation>();
    auto& app = ruvia::app();
    arm_raw(app, 2, {{.address_ = "127.0.0.1", .service_ = ruvia::connection_service{.port_ = raw.endpoint().port()}}});
    {
        class fallible_controller final {
        public:
            static void routes(ruvia::routes& r) {
                auto& state = ruvia::test::registration_state<std::shared_ptr<binding_observation>>::get();
                r.get("/ready", &fallible_controller::ready, fallible_binding(state));
            }

        private:
            ruvia::task<ruvia::http_response> ready(ruvia::buffered_context&) {
                co_return ruvia::response::text("ready");
            }
        };
        const ruvia::test::registration_state scope(state);
        app.set_static_root(root).clear_routes().controller<fallible_controller>();
    }
    const ruvia::listen_config added{.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = routed.endpoint().port()}};
    {
        running_app run(app);
        EXPECT_EQ(state->attempts_.load(), 0U);
        EXPECT_THROW(ctl(app.add_listener(ctl_worker(), added)), std::runtime_error);
        EXPECT_EQ(state->live_.load(), 0U);
        EXPECT_TRUE(request(io, raw.endpoint()).ends_with("ready") && refuses_connect(io, routed.endpoint()));

        auto pending = ctl(app.prepare_listeners(ctl_worker(), std::array{added}));
        EXPECT_EQ(state->live_.load(), 2U);
        ctl(std::move(pending).cancel());
        EXPECT_EQ(state->live_.load(), 0U);
        EXPECT_TRUE(refuses_connect(io, routed.endpoint()));

        ctl(app.add_listener(ctl_worker(), added));
        EXPECT_EQ(state->live_.load(), 2U);
        EXPECT_TRUE(request(io, routed.endpoint()).ends_with("ready"));
        EXPECT_TRUE(request(io, routed.endpoint(), "/version.txt").ends_with("initial"));
        std::ofstream(file) << "updated after activation";
        EXPECT_TRUE(root.refresh_now());
        EXPECT_TRUE(request(io, routed.endpoint(), "/version.txt").ends_with("updated after activation"));
    }
    app.clear_static_root();
    EXPECT_EQ(state->live_.load(), 0U);
    EXPECT_EQ(state->wrong_thread_.load(), 0U);
}

TEST(Ruvia, inherited_raw_listeners_roll_back_prepare_failure_and_share_mixed_group) {
    const ruvia::test::tls_identity id("listener-rollback", "DNS:localhost");
    asio::io_context io;
    auto& app = ruvia::app();
    {
        ruvia::test::tcp_port_reservation orig(io), add(io);
        asio::ip::tcp::acceptor blocker(io, {asio::ip::address_v4::loopback(), 0});
        arm_raw(app, 2, {{.address_ = "127.0.0.1", .service_ = ruvia::connection_service{.port_ = orig.endpoint().port()}}});
        running_app run(app);
        ruvia::listen_config cfg{.address_ = "127.0.0.1", .service_ = ruvia::connection_service{.port_ = blocker.local_endpoint().port(), .tls_ = ruvia::connection_tls{.config_ = tls_cfg(id), .plaintext_port_ = add.endpoint().port()}}, .inherited_sockets_ = ruvia::listener_sockets{}};
        for (std::size_t i = 0; i < inherited_per_listener; ++i) {
            cfg.inherited_sockets_->http_.push_back(inherited_socket(io, add.endpoint()));
        }
        const auto socks = cfg.inherited_sockets_->http_;
        EXPECT_THROW(ctl(app.add_listener(ctl_worker(), cfg)), std::system_error);
        for (const auto s : socks) {
            EXPECT_TRUE(fd_is_closed(s));
        }
        EXPECT_TRUE(request(io, orig.endpoint()).ends_with("ready"));
        EXPECT_THROW(ctl(app.remove_listener(ctl_worker(), {.address_ = "127.0.0.1", .port_ = add.endpoint().port()})), std::invalid_argument);
        blocker.close();
        cfg.inherited_sockets_.reset();
        ctl(app.add_listener(ctl_worker(), std::move(cfg)));
        EXPECT_TRUE(request(io, add.endpoint()).ends_with("ready") && request(io, orig.endpoint()).ends_with("ready"));
    }
    ruvia::test::tcp_port_reservation res(io);
    const auto ep = res.endpoint();
    ruvia::listen_config cfg{.address_ = "127.0.0.1", .service_ = ruvia::connection_service{.port_ = ep.port(), .tls_ = ruvia::connection_tls{.config_ = tls_cfg(id), .plaintext_port_ = ep.port()}}, .inherited_sockets_ = ruvia::listener_sockets{}};
    for (std::size_t i = 0; i < inherited_per_listener; ++i) {
        cfg.inherited_sockets_->https_.push_back(inherited_socket(io, ep));
    }
    arm_raw(app, 2, {std::move(cfg)});
    running_app run(app, false);
    for (int i = 0; i < 4; ++i) {
        EXPECT_TRUE(request(io, ep).ends_with("ready") && tls_request(io, ep, id).ends_with("ready"));
    }
}

TEST(Ruvia, application_prepared_batch_transactions_persistence_and_cold_socket_ownership) {
    asio::io_context io;
    ruvia::test::tcp_port_reservation orig(io), add(io), second(io), ab(io);
    asio::ip::tcp::acceptor blocker(io, {asio::ip::address_v4::loopback(), 0});
    auto& app = ruvia::app();
    const auto cfg = [](std::uint16_t p) {
        return ruvia::listen_config{.address_ = "127.0.0.1", .service_ = ruvia::connection_service{.port_ = p}};
    };
    arm_raw(app, 2, {cfg(orig.endpoint().port())});
    std::optional<ruvia::prepared_listener> pending_after_stop;
    {
        running_app run(app);
        EXPECT_THROW((void)ctl(app.prepare_listeners(ctl_worker(), std::array{cfg(add.endpoint().port()), cfg(blocker.local_endpoint().port())})), std::system_error);
        EXPECT_TRUE(request(io, orig.endpoint()).ends_with("ready") && refuses_connect(io, add.endpoint()));
        blocker.close();
        ctl(ctl(app.prepare_listeners(ctl_worker(), std::array{cfg(add.endpoint().port()), cfg(second.endpoint().port())})).activate());
        EXPECT_TRUE(request(io, add.endpoint()).ends_with("ready") && request(io, second.endpoint()).ends_with("ready"));
        for (const auto p : {orig.endpoint().port(), add.endpoint().port(), second.endpoint().port()}) {
            ctl(app.remove_listener(ctl_worker(), {.address_ = "127.0.0.1", .port_ = p}));
        }
        const std::array ab_cfgs{cfg(ab.endpoint().port()), cfg(second.endpoint().port())};
        {
            auto dropped = ctl(app.prepare_listeners(ctl_worker(), ab_cfgs));
        }
        pending_after_stop.emplace(ctl(app.prepare_listeners(ctl_worker(), ab_cfgs)));
        auto waiting = controls().submit0(app.wait_connections_closed(ctl_worker(), {.address_ = "127.0.0.1", .port_ = ab.endpoint().port()}));
        controls().sync_primary();
        EXPECT_FALSE(waiting.ready());
        app.request_stop();
        ASSERT_TRUE(waiting.wait_for(2s));
        try {
            std::move(waiting).take_value();
            ADD_FAILURE() << "a queued control crossed application shutdown";
        } catch (const std::system_error& error) {
            EXPECT_EQ(error.code(), std::errc::operation_canceled);
        }
    }
    EXPECT_THROW(ctl(std::move(*pending_after_stop).activate()), std::logic_error);
    {
        running_app empty_run(app);
        ctl(ctl(app.prepare_listeners(ctl_worker(), std::array{cfg(add.endpoint().port())})).activate());
        EXPECT_TRUE(request(io, add.endpoint()).ends_with("ready"));
    }
    app.clear_listeners();
    const auto inh_cfg = [&](const asio::ip::tcp::endpoint& ep) {
        return ruvia::listen_config{.address_ = "127.0.0.1", .service_ = ruvia::connection_service{.port_ = ep.port()}, .inherited_sockets_ = ruvia::listener_sockets{.http_ = {inherited_socket(io, ep)}}};
    };
    const std::array cfgs{inh_cfg(orig.endpoint()), inh_cfg(second.endpoint())};
    {
        auto cold = app.prepare_listeners(ctl_worker(), cfgs);
    }
    for (const auto& e : cfgs) {
        EXPECT_TRUE(fd_is_closed(e.inherited_sockets_->http_.front()));
    }
    const auto rep = inh_cfg(orig.endpoint());
    EXPECT_THROW((void)app.prepare_listeners(ctl_worker(), std::array{rep, rep}), std::invalid_argument);
    EXPECT_TRUE(fd_is_closed(rep.inherited_sockets_->http_.front()));
}

}  // namespace listener_transactions_test
