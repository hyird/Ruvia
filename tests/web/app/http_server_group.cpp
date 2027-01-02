#include <atomic>
#include <barrier>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <semaphore>
#include <utility>
#include <variant>

#if !defined(_WIN32)
#include <cerrno>
#include <fcntl.h>
#endif

#include <asio/ip/v6_only.hpp>

#include "request_stream_fixture.h"
#include "route_test_state.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/connection_info.h"
#include "ruvia/context.h"
#include "ruvia/middleware.h"
#include "ruvia/rate_limiting.h"
#include "ruvia/request_stream.h"
#include "ruvia/routes.h"
#include "ruvia/server_connection.h"
#include "ruvia/static_root.h"
#include "ruvia/streaming.h"
#include "ruvia/worker_capability.h"
#include "ruvia/worker_signal.h"
#if defined(RUVIA_ENABLE_HTTP3)
#include "http3_test_client.h"
#endif

namespace server_group_test {
using namespace std::chrono_literals;
using namespace request_stream_test;

ruvia::task<void> noop_coro() {
    co_return;
}
ruvia::task<int> return_42() {
    co_return 42;
}
ruvia::task<void> sleep_then_signal(ruvia::worker_ref w, std::promise<void>* p) {
    (void)co_await ruvia::sleep_for(w, 10ms);
    p->set_value();
}
ruvia::task<ruvia::sleep_status> sleep_until_stop(ruvia::worker_ref w, ruvia::stop_token tok, std::promise<void>* entered, std::promise<void>* resumed) {
    entered->set_value();
    const auto status = co_await ruvia::sleep_for(w, 1h, tok);
    resumed->set_value();
    co_return status;
}

struct external_loops final {
    asio::io_context first_, second_;
    ruvia::blocking_pool pool_{{.thread_count_ = 2}};
    ruvia::worker_attachment first_attachment_{ruvia::worker_attachment(first_, {.blocking_pool_ = &pool_})};
    ruvia::worker_attachment second_attachment_{ruvia::worker_attachment(second_, {.blocking_pool_ = &pool_})};
    std::array<ruvia::worker_ref, 2> loops_{first_attachment_.worker(), second_attachment_.worker()};
    std::jthread first_thread_, second_thread_;

    explicit external_loops(bool drive = true) {
        if (drive) {
            start();
        }
    }
    void start() {
        first_thread_ = std::jthread([this] {
            first_attachment_.run();
        });
        second_thread_ = std::jthread([this] {
            second_attachment_.run();
        });
        call(0, noop_coro());
        call(1, noop_coro());
    }
    ~external_loops() {
        first_attachment_.request_stop();
        second_attachment_.request_stop();
        if (first_thread_.joinable()) {
            first_thread_.join();
        }
        if (second_thread_.joinable()) {
            second_thread_.join();
        }
        pool_.join();
    }
    ruvia::worker_ref w0() const {
        return loops_[0];
    }
    template <typename T>
    T call(std::size_t idx, ruvia::task<T> task) {
        return loops_[idx].submit(std::move(task)).take_value().take_value();
    }
    template <typename T>
    T call0(ruvia::task<T> task) {
        return call(0, std::move(task));
    }
};

struct held_work final {
    std::shared_ptr<std::counting_semaphore<>> gate_{std::make_shared<std::counting_semaphore<>>(0)};
    std::ptrdiff_t count_;
    explicit held_work(std::ptrdiff_t count = 1) :
        count_(count) {}
    ~held_work() {
        release();
    }
    void release() {
        if (gate_) {
            gate_->release(count_);
            gate_.reset();
        }
    }
};

void hold_worker(const ruvia::worker_ref& loop, held_work& held) {
    std::promise<void> entered;
    auto fut = entered.get_future();
    ASSERT_TRUE(loop.post([gate = held.gate_, &entered] {
        entered.set_value();
        gate->acquire();
    }).accepted());
    fut.get();
}

std::pair<std::future_status, ruvia::root_task<void>> wait_caller_tick(external_loops& rt) {
    std::promise<void> ticked;
    auto tick = ticked.get_future();
    auto tr = rt.loops_[0].submit(sleep_then_signal(rt.w0(), &ticked)).take_value();
    return {tick.wait_for(2s), std::move(tr)};
}

void expect_refused(const asio::ip::tcp::endpoint& ep) {
    asio::io_context io;
    EXPECT_TRUE(refuses_connect(io, ep));
}

void expect_closed(asio::ip::tcp::socket& sock, bool non_blocking = false) {
    if (non_blocking) {
        EXPECT_TRUE(peer_closed(sock));
        return;
    }
    std::array<char, 256> buf{};
    std::error_code ec;
    while (sock.read_some(asio::buffer(buf), ec) != 0) {
    }
    EXPECT_TRUE(ec == asio::error::eof || ec == asio::error::connection_reset);
}

ruvia::task<void> answer(ruvia::request_stream& s) {
    std::string body = s.request().path() == "/proxy"
        ? std::string(s.transport().connection().client().address().to_string()) + (s.transport().connection().via_trusted_proxy() ? ":proxy:" : ":direct:") + (s.transport().connection().scheme() == ruvia::http_scheme::https ? "https" : "http")
        : std::to_string(s.worker().id()) + ":" + std::to_string(s.transport().connection().connection_id());
    if (auto writer = co_await s.response().stream().commit()) {
        co_await writer->write(body);
        co_await std::move(*writer).finish();
    }
}

ruvia::http_server_callbacks answer_callbacks(const ruvia::worker_ref&) {
    return {.request_stream_ = &answer};
}
ruvia::listen_config secure(std::uint16_t tcp, std::uint16_t udp, const ruvia::test::tls_identity& id) {
    return tls_listener_cfg("127.0.0.1", tcp, udp, id);
}

template <typename stream_t>
std::string request_on(stream_t& stream, std::string_view path = "/proxy", std::string_view extra = {}) {
    asio::write(stream, asio::buffer("GET " + std::string(path) + " HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n" + std::string(extra) + "\r\n"));
    return ruvia::test::read_to_end(stream);
}

std::string request(std::uint16_t port, std::string_view path = "/", std::string_view extra = {}) {
    asio::io_context io;
    asio::ip::tcp::socket sock(io);
    sock.connect({asio::ip::address_v4::loopback(), port});
    const auto res = request_on(sock, path, extra);
    EXPECT_NE(res.find(" 200 "), std::string::npos);
    return res;
}

std::string tls_request(asio::io_context& io, const asio::ip::tcp::endpoint& ep, const ruvia::test::tls_identity& id) {
    auto ctx = make_tls_client_ctx(&id.ca_file_);
    auto s = dial_tls_client(io, ctx, ep);
    return request_on(s);
}

ruvia::task<void> raw_transport_answer(ruvia::server_connection& conn) {
    std::string head;
    while (head.find("\r\n\r\n") == std::string::npos) {
        const auto bytes = co_await conn.read();
        if (!bytes) {
            co_return;
        }
        head.append(reinterpret_cast<const char*>(bytes->data()), bytes->size());
    }
    const std::string_view body = conn.tls() != nullptr ? "tls" : "plain";
    const std::string resp = "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + std::string(body);
    co_await conn.write(bytes_of(resp));
    co_await conn.finish();
}

ruvia::task<void> run_member_controls(ruvia::http_server_group* group, ruvia::worker_ref caller, std::uint16_t port) {
    co_await group->start(caller);
    co_await group->add_listener(caller, plain_cfg(port));
    EXPECT_FALSE(co_await group->close_connection(caller, 0));
    co_await group->remove_listener(caller, {.address_ = "127.0.0.1", .port_ = port});
    co_await group->shutdown(caller);
}
ruvia::task<void> start_single_service(ruvia::http_server* s, ruvia::listen_config cfg) {
    co_await s->add_connection_service(std::move(cfg));
    co_await s->start();
}
ruvia::task<void> adopt_single_sock(ruvia::http_server* s, ruvia::listener_endpoint ep, ruvia::native_socket fd) {
    co_await s->adopt(ep, fd);
}

TEST(Ruvia, independent_group_stages_before_loops_applies_proxies_and_rolls_back_failures) {
    external_loops rt(false);
    asio::io_context ports;
    ruvia::test::tcp_port_reservation tp(ports), dp(ports), good(ports);
    asio::ip::tcp::acceptor busy(ports, {asio::ip::address_v4::loopback(), 0});
    const ruvia::test::tls_identity id("localhost", "DNS:localhost,IP:127.0.0.1");

    ruvia::http_server_group trusted(rt.loops_, &answer_callbacks), direct(rt.loops_, &answer_callbacks), failed_start(rt.loops_, &answer_callbacks);
    trusted.append_listener(plain_cfg(tp.endpoint().port())).set_trusted_proxies({.cidrs_ = {"127.0.0.0/8", "10.0.0.0/8"}, .trust_x_forwarded_proto_ = true});
    direct.append_listener(plain_cfg(dp.endpoint().port())).set_trusted_proxies({}).clear_trusted_proxies();
    failed_start.append_listener(plain_cfg(good.endpoint().port())).append_listener(plain_cfg(busy.local_endpoint().port()));
    rt.start();

    EXPECT_THROW(rt.call0(failed_start.start(rt.w0())), std::system_error);
    rt.call0(failed_start.shutdown(rt.w0()));
    EXPECT_TRUE(rt.call(0, return_42()) == 42 && rt.call(1, return_42()) == 42);

    for (auto* g : {&trusted, &direct}) {
        rt.call0(g->start(rt.w0()));
    }
    const std::string fwd = "X-Forwarded-For: 203.0.113.7, 198.51.100.9, 10.1.2.3\r\nX-Forwarded-Proto: http, https, http\r\n";
    EXPECT_TRUE(request(tp.endpoint().port(), "/proxy", fwd).find("198.51.100.9:proxy:https") != std::string::npos && request(dp.endpoint().port(), "/proxy", fwd).find("127.0.0.1:direct:http") != std::string::npos);
    EXPECT_THROW(trusted.set_trusted_proxies({}), std::logic_error);

    auto bad = tls_listener_cfg("127.0.0.1", busy.local_endpoint().port(), 0, id, good.endpoint().port());
    EXPECT_THROW(rt.call0(direct.add_listener(rt.w0(), std::move(bad))), std::system_error);
    expect_refused(good.endpoint());
    rt.call0(direct.add_listener(rt.w0(), plain_cfg(good.endpoint().port())));
    (void)request(good.endpoint().port());
    rt.call0(direct.remove_listener(rt.w0(), {.address_ = "127.0.0.1", .port_ = good.endpoint().port()}));
    rt.call0(direct.add_listener(rt.w0(), plain_cfg(good.endpoint().port())));
    (void)request(good.endpoint().port());
    for (auto* g : {&trusted, &direct}) {
        rt.call0(g->shutdown(rt.w0()));
    }
    EXPECT_TRUE(rt.loops_[0].accepting() && rt.loops_[1].accepting());
}

TEST(Ruvia, independent_group_adopts_connected_sockets_and_owns_cold_adoption_inputs) {
    external_loops rt;
    asio::io_context io;
    asio::ip::tcp::acceptor acc(io, {asio::ip::address_v4::loopback(), 0});
    const auto port = acc.local_endpoint().port();
    ruvia::http_server_group group(rt.loops_, &answer_callbacks);
    rt.call0(group.add_connection_service(rt.w0(), plain_cfg(port)));
    rt.call0(group.start(rt.w0()));

    asio::ip::tcp::socket discarded(io);
    discarded.connect(acc.local_endpoint());
    {
        auto cold = group.adopt(rt.w0(), 1, {.address_ = "127.0.0.1", .port_ = port}, acc.accept().release());
        (void)cold;
    }
    expect_closed(discarded, true);

    for (std::size_t idx = 0; idx != group.worker_count(); ++idx) {
        asio::ip::tcp::socket peer(io);
        peer.connect(acc.local_endpoint());
        std::string addr = "127.0.0.1";
        auto pending = group.adopt(rt.w0(), idx, {.address_ = addr, .port_ = port}, acc.accept().release());
        addr.assign(addr.size(), 'x');
        rt.call0(std::move(pending));
        const auto resp = request_on(peer, "/");
        EXPECT_TRUE(resp.find(" 200 ") != std::string::npos && resp.find(std::to_string(group.worker(idx).id()) + ":") != std::string::npos);
    }
    rt.call0(group.shutdown(rt.w0()));
}

TEST(Ruvia, independent_group_rejects_invalid_method_without_publishing_its_binding) {
    external_loops rt;
    asio::io_context io;
    ruvia::test::tcp_port_reservation port(io);
    const ruvia::listen_config listener{.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = port.endpoint().port()}};
    class published_controller final {
    public:
        static void routes(ruvia::routes& r) {
            EXPECT_THROW(r.add("invalid method", "/ok", &published_controller::answer), std::invalid_argument);
            r.get("/ok", &published_controller::answer);
        }

    private:
        ruvia::http_response answer(ruvia::buffered_context&) {
            return ruvia::response::text("published");
        }
    };
    ruvia::http_server_group group(rt.loops_);
    group.append_listener(listener).controller<published_controller>();
    rt.call0(group.start(rt.w0()));
    EXPECT_TRUE(request(port.endpoint().port(), "/ok").ends_with("published"));
    rt.call0(group.shutdown(rt.w0()));
}

TEST(Ruvia, independent_group_resolves_staged_adoption_and_listener_dispatch_at_start) {
    external_loops rt;
    asio::io_context io;
    asio::ip::tcp::acceptor acceptor(io, {asio::ip::address_v4::loopback(), 0});
    const auto port = acceptor.local_endpoint().port();
    const ruvia::listen_config external{.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = port}};
    const auto adopted = [&](ruvia::http_server_group& host, std::size_t worker, std::string_view path) {
        asio::ip::tcp::socket peer(io);
        peer.connect(acceptor.local_endpoint());
        rt.call0(host.adopt(rt.w0(), worker, {.address_ = "127.0.0.1", .port_ = port}, acceptor.accept().release()));
        return request_on(peer, path);
    };
    class proxy_controller final {
    public:
        static void routes(ruvia::routes& r) {
            r.get("/proxy", &proxy_controller::proxy);
            r.get("/limited", &proxy_controller::limited, ruvia::rate_limit({.max_requests_ = 1, .window_ = 60s}));
        }

    private:
        int hits_{};
        ruvia::task<ruvia::http_response> proxy(ruvia::buffered_context&) {
            co_return ruvia::response::text("route-" + std::to_string(++hits_));
        }
        ruvia::task<ruvia::http_response> limited(ruvia::buffered_context&) {
            co_return ruvia::response::text("allowed");
        }
    };

    ruvia::test::tcp_port_reservation stream(io);
    ruvia::http_server_group group(rt.loops_, &answer_callbacks);
    rt.call0(group.add_connection_service(rt.w0(), external));
    EXPECT_THROW(group.set_listeners({external}), std::invalid_argument);
    group.set_listeners({plain_cfg(stream.endpoint().port())}).clear_listeners();
    group.append_listener(plain_cfg(stream.endpoint().port())).controller<proxy_controller>();
    rt.call0(group.start(rt.w0()));
    EXPECT_THROW(group.clear_routes(), std::logic_error);
    EXPECT_NE(request(stream.endpoint().port(), "/proxy").find("127.0.0.1:direct:http"), std::string::npos);
    for (std::size_t worker = 0; worker < group.worker_count(); ++worker) {
        EXPECT_TRUE(adopted(group, worker, "/proxy").ends_with("route-1"));
        EXPECT_TRUE(adopted(group, worker, "/proxy").ends_with("route-2"));
        EXPECT_TRUE(adopted(group, worker, "/limited").ends_with("allowed"));
        EXPECT_TRUE(adopted(group, worker, "/limited").starts_with("HTTP/1.1 429 "));
    }
    const auto replaced = stream.endpoint().port();
    rt.call0(group.replace_listener(rt.w0(), {.address_ = "127.0.0.1", .port_ = replaced}, {.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = replaced, .dispatch_ = ruvia::http_dispatch::routes}}));
    EXPECT_TRUE(request(replaced, "/proxy").ends_with("route-3"));
    rt.call0(group.shutdown(rt.w0()));

    ruvia::http_server_group cleared(rt.loops_, &answer_callbacks);
    cleared.controller<proxy_controller>();
    rt.call0(cleared.add_connection_service(rt.w0(), external));
    cleared.on_not_found([](ruvia::context&) -> ruvia::task<ruvia::http_response> {
        co_return ruvia::response::text("route fallback");
    }).clear_routes();
    rt.call0(cleared.start(rt.w0()));
    EXPECT_TRUE(adopted(cleared, 0, "/proxy").ends_with("route fallback"));
    rt.call0(cleared.add_listener(rt.w0(), {.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = replaced, .dispatch_ = ruvia::http_dispatch::routes}}));
    EXPECT_TRUE(request(replaced, "/proxy").ends_with("route fallback"));
    rt.call0(cleared.shutdown(rt.w0()));
}

struct worker_meter final {
    const ruvia::worker_ref& owner_;
    std::atomic<unsigned>& retired_;
    bool reject_;
    bool ready_{};
    bool closing_{};
    bool joined_{};
    unsigned requests_{};

    ruvia::task<void> connect() {
        if (reject_) {
            throw std::runtime_error("worker meter unavailable");
        }
        ready_ = true;
        co_return;
    }

    void close_now() noexcept {
        closing_ = true;
    }

    ruvia::task<void> join() {
        ruvia::worker_signal released(owner_);
        if (!owner_.post([&released] {
            released.notify();
        }).accepted()) {
            throw std::runtime_error("worker stopped before capability cleanup");
        }
        co_await released.wait();
        joined_ = closing_;
    }

    ~worker_meter() {
        if (joined_ && owner_.is_current()) {
            ++retired_;
        }
    }
};

auto install_meter(std::atomic<unsigned>& retired, std::optional<ruvia::worker_id> reject = {}) {
    return [&retired, reject](ruvia::worker_capability_catalog& catalog) {
        catalog.provide<worker_meter>([&retired, reject](const ruvia::worker_capability_context& context) {
            const auto& owner = context.worker_;
            if (!owner.is_current()) {
                throw std::logic_error("capability constructed off its worker");
            }
            return std::make_unique<worker_meter>(owner, retired, reject == owner.id());
        });
    };
}

struct route_visits final {
    unsigned count_{};
};

struct count_visits final {
    explicit count_visits(std::atomic<unsigned>* live) :
        live_(*live) {
        ++live_;
    }
    ~count_visits() {
        --live_;
    }
    ruvia::task<void> invoke(ruvia::context& context, ruvia::next& next) {
        ++context.worker_state<route_visits>().count_;
        co_await next();
    }
    std::atomic<unsigned>& live_;
};

ruvia::http_response metered_response(ruvia::worker_services services) {
    auto* meter = services.client_registries().capability_registry<worker_meter>();
    if (!meter || !meter->ready_ || !meter->owner_.is_current()) {
        throw std::logic_error("request has no live worker meter");
    }
    return ruvia::response::text(std::to_string(++meter->requests_) + ":" + std::to_string(services.worker_state<route_visits>().count_));
}

TEST(Ruvia, independent_group_shares_worker_services_but_publishes_route_policies_only_on_commit) {
    external_loops rt;
    asio::io_context io;
    asio::ip::tcp::acceptor streams(io, {asio::ip::address_v4::loopback(), 0}), routed(io, {asio::ip::address_v4::loopback(), 0});
    std::atomic<unsigned> retired{}, live{};
    ruvia::http_server_group group(rt.loops_, [](const ruvia::worker_ref&) {
        return ruvia::http_server_callbacks{.request_stream_ = [](ruvia::request_stream& stream) -> ruvia::task<void> {
            stream.response().set(metered_response(stream.worker_services()));
            co_return;
        }};
    });
    const auto adopt = [&](asio::ip::tcp::acceptor& source, std::size_t index) {
        asio::ip::tcp::socket peer(io);
        peer.connect(source.local_endpoint());
        rt.call0(group.adopt(rt.w0(), index, {.address_ = "127.0.0.1", .port_ = source.local_endpoint().port()}, source.accept().release()));
        return request_on(peer, "/api/count");
    };
    const auto before = group.capabilities();
    class api_controller final {
    public:
        static void routes(ruvia::routes& r) {
            r.get("/api/count", &api_controller::count);
        }

    private:
        ruvia::http_response count(ruvia::buffered_context& context) {
            return metered_response(context.worker_services());
        }
    };
    group.install(install_meter(retired)).use_worker_state<route_visits>().use_at<count_visits>({.prefix_ = "/api"}, &live).set_rate_limit({.rule_ = {.max_requests_ = 1, .window_ = 1min}, .capacity_per_worker_ = 8}).controller<api_controller>();
    EXPECT_FALSE(group.try_set_capabilities(before, {}));
    rt.call0(group.add_connection_service(rt.w0(), plain_cfg(streams.local_endpoint().port())));
    rt.call0(group.start(rt.w0()));
    EXPECT_THROW((void)group.capabilities(), std::logic_error);
    EXPECT_THROW(group.clear_worker_states(), std::logic_error);
    EXPECT_EQ(live.load(), 0U);
    for (std::size_t i = 0; i < group.worker_count(); ++i) {
        EXPECT_TRUE(adopt(streams, i).ends_with("1:0"));
    }

    ruvia::test::tcp_port_reservation pending(io);
    auto prepared = rt.call0(group.prepare_listeners(rt.w0(), std::array{ruvia::listen_config{.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = pending.endpoint().port()}}}));
    EXPECT_EQ(live.load(), 2U);
    rt.call0(std::move(prepared).cancel());
    EXPECT_EQ(live.load(), 0U);
    rt.call0(group.add_connection_service(rt.w0(), {.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = routed.local_endpoint().port()}}));
    for (std::size_t i = 0; i < group.worker_count(); ++i) {
        EXPECT_TRUE(adopt(routed, i).ends_with("2:1"));
    }
    rt.call0(group.add_listener(rt.w0(), {.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = pending.endpoint().port()}}));
    EXPECT_EQ(live.load(), 2U);
    for (std::size_t i = 0; i < group.worker_count(); ++i) {
        EXPECT_TRUE(adopt(routed, i).starts_with("HTTP/1.1 429 "));
        EXPECT_TRUE(adopt(streams, i).ends_with("3:1"));
    }
    rt.call0(group.shutdown(rt.w0()));
    EXPECT_EQ(live.load(), 0U);
    EXPECT_EQ(retired.load(), 2U);
}

TEST(Ruvia, independent_hosts_retire_failed_and_interrupted_capabilities_without_stopping_the_loop) {
    external_loops rt;
    std::atomic<unsigned> retired{};
    ruvia::http_server_group group(rt.loops_);
    group.install(install_meter(retired, group.worker(1).id()));
    EXPECT_THROW(rt.call0(group.start(rt.w0())), std::runtime_error);
    EXPECT_EQ(retired.load(), 2U);
    EXPECT_EQ(rt.call(1, return_42()), 42);

    ruvia::http_server server(rt.loops_[0]);
    server.install([&server, &retired](ruvia::worker_capability_catalog& catalog) {
        catalog.provide<worker_meter>([&server, &retired](const ruvia::worker_capability_context& context) {
            server.request_stop();
            return std::make_unique<worker_meter>(context.worker_, retired, false);
        });
    });
    EXPECT_THROW(rt.call0(server.start()), std::logic_error);
    rt.call0(server.shutdown());
    EXPECT_EQ(rt.call0(return_42()), 42);
}

TEST(Ruvia, independent_group_preserves_startup_failure_when_an_earlier_worker_fails_to_join) {
    struct capability final {
        unsigned& closed_;
        void close_now() noexcept {
            ++closed_;
        }
        ruvia::task<void> join() {
            throw std::runtime_error("capability rollback failed");
            co_return;
        }
    };

    external_loops rt;
    unsigned closed = 0;
    ruvia::http_server_group group(rt.loops_);
    group.install([&closed, second = group.worker(1).id()](ruvia::worker_capability_catalog& catalog) {
        catalog.provide<capability>([&closed, second](const ruvia::worker_capability_context& context) {
            if (context.worker_.id() == second) {
                throw std::invalid_argument("second worker configuration rejected");
            }
            return std::make_unique<capability>(closed);
        });
    });
    EXPECT_THROW(rt.call0(group.start(rt.w0())), std::invalid_argument);
    EXPECT_EQ(closed, 1U);
    rt.call0(group.shutdown(rt.w0()));
    EXPECT_EQ(closed, 1U);
}

TEST(Ruvia, independent_hosts_scan_owned_roots_and_only_schedule_their_own_refresh) {
    const ruvia::test::scoped_temp_directory directory("ruvia-independent-root");
    const auto root = directory.path() / "public";
    std::filesystem::create_directory(root);
    std::ofstream(root / "version.txt") << "initial";
    asio::io_context io;
    ruvia::test::tcp_port_reservation port(io);
    const ruvia::listen_config listener{.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = port.endpoint().port()}};
    worker_pool_fixture unpooled(1, 0);
    ruvia::http_server missing_scan_pool(unpooled.primary());
    missing_scan_pool.set_static_root({.root_ = root, .refresh_interval_ = std::nullopt});
    EXPECT_THROW(unpooled.call0(missing_scan_pool.start()), ruvia::blocking_operation_rejected);

    external_loops rt;
    ruvia::http_server_group missing_refresh_pool(std::array{unpooled.primary(), rt.loops_[1]});
    missing_refresh_pool.set_static_root({.root_ = root, .refresh_interval_ = 10ms});
    EXPECT_THROW(rt.call0(missing_refresh_pool.start(rt.w0())), std::invalid_argument);

    ruvia::static_root_publisher publisher({.root_ = root, .refresh_interval_ = 10ms});
    ruvia::http_server mounted(unpooled.primary());
    mounted.set_static_root(publisher).append_listener(listener);
    unpooled.call0(mounted.start());
    EXPECT_TRUE(request(port.endpoint().port(), "/version.txt").ends_with("initial"));
    unpooled.call0(mounted.shutdown());

    ruvia::http_server_group group(rt.loops_);
    group.set_static_root({.root_ = root, .refresh_interval_ = 10ms});
    rt.call(1, group.start(rt.loops_[1]));
    rt.call0(group.add_listener(rt.w0(), listener));
    EXPECT_TRUE(request(port.endpoint().port(), "/version.txt").ends_with("initial"));
    std::filesystem::rename(root, directory.path() / "retired");
    ruvia::test::wait_until([&group] {
        return group.stats().static_root_refresh_failures_ != 0;
    }, 5s);
    EXPECT_TRUE(request(port.endpoint().port(), "/version.txt").ends_with("initial"));
    std::filesystem::create_directory(root);
    std::ofstream(root / "version.txt") << "restored version";
    ruvia::test::wait_until([&] {
        return ruvia::test::exchange(io, port.endpoint(), "GET /version.txt HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n").ends_with("restored version");
    }, 5s);
    rt.call0(group.shutdown(rt.w0()));
    EXPECT_EQ(rt.call0(return_42()), 42);
}

#if defined(RUVIA_ENABLE_HTTP3)
TEST(Ruvia, independent_group_first_routed_service_shares_tls_and_quic_dispatch) {
    external_loops rt;
    asio::io_context io;
    ruvia::test::tcp_port_reservation raw(io), tls(io);
    ruvia::test::udp_port_reservation udp(io);
    const ruvia::test::tls_identity id("routed-group", "DNS:localhost,IP:127.0.0.1");
    ruvia::http_server_group group(rt.loops_, &answer_callbacks);
    class local_proxy_controller final {
    public:
        static void routes(ruvia::routes& r) {
            r.get("/proxy", &local_proxy_controller::proxy);
        }

    private:
        ruvia::task<ruvia::http_response> proxy(ruvia::buffered_context&) {
            co_return ruvia::response::text("native-route");
        }
    };
    group.append_listener(plain_cfg(raw.endpoint().port())).controller<local_proxy_controller>();
    rt.call0(group.start(rt.w0()));
    ruvia::listen_config config{.address_ = "127.0.0.1", .service_ = ruvia::https_service{.port_ = tls.endpoint().port(), .tls_ = tls_cfg(id), .transport_ = ruvia::http3_service{.port_ = udp.endpoint().port()}}};
    rt.call0(group.add_listener(rt.w0(), std::move(config)));
    EXPECT_TRUE(tls_request(io, tls.endpoint(), id).ends_with("native-route"));
    EXPECT_EQ(ruvia::test::http3_test_client(udp.endpoint(), id.ca_file_, "localhost", 5s).request("GET", "/proxy").body_, "native-route");
    EXPECT_NE(request(raw.endpoint().port(), "/proxy").find("127.0.0.1:direct:http"), std::string::npos);
    rt.call0(group.shutdown(rt.w0()));
}
#endif

TEST(Ruvia, independent_group_accepts_member_worker_controls_and_coordinates_loop_retirement) {
    external_loops rt;
    asio::io_context ports;
    ruvia::test::tcp_port_reservation port(ports);
    ruvia::http_server_group group(rt.loops_, &answer_callbacks);
    rt.call0(run_member_controls(&group, rt.w0(), port.endpoint().port()));

    ruvia::http_server_group retiring(rt.loops_, &answer_callbacks);
    ruvia::stop_source unrelated_stop;
    std::promise<void> sleeping, resumed;
    auto sleeping_fut = sleeping.get_future(), resumed_fut = resumed.get_future();
    auto unrelated_root = rt.loops_[1].submit(sleep_until_stop(rt.loops_[1], unrelated_stop.token(), &sleeping, &resumed)).take_value();
    sleeping_fut.get();
    rt.call0(retiring.start(rt.w0()));
    rt.first_attachment_.request_stop();
    auto finished = std::async(std::launch::async, [&] {
        rt.call(1, retiring.shutdown(rt.loops_[1]));
    });
    ASSERT_EQ(finished.wait_for(5s), std::future_status::ready);
    finished.get();
    EXPECT_TRUE(rt.loops_[1].accepting() && retiring.stats().active_connections_ == 0U && resumed_fut.wait_for(0s) == std::future_status::timeout);
    unrelated_stop.request_stop();
    EXPECT_EQ(std::move(unrelated_root).take_value(), ruvia::sleep_status::cancelled);
}

TEST(Ruvia, independent_group_construction_racing_member_retirement_preserves_other_loop) {
    external_loops rt;
    std::barrier race{2};
    std::jthread retire_member([&] {
        race.arrive_and_wait();
        rt.first_attachment_.request_stop();
    });
    race.arrive_and_wait();
    std::unique_ptr<ruvia::http_server_group> group;
    try {
        group = std::make_unique<ruvia::http_server_group>(rt.loops_, &answer_callbacks);
    } catch (const std::logic_error&) {
        EXPECT_FALSE(rt.loops_[0].accepting());
    } catch (const std::runtime_error&) {
        EXPECT_FALSE(rt.loops_[0].accepting());
    }
    retire_member.join();
    rt.first_thread_.join();
    if (group) {
        EXPECT_THROW(rt.call(1, group->start(rt.loops_[1])), std::logic_error);
        rt.call(1, group->shutdown(rt.loops_[1]));
    }
    asio::io_context ports;
    ruvia::test::tcp_port_reservation port(ports);
    ruvia::http_server repl(rt.loops_[1], {.request_stream_ = &answer});
    repl.append_listener(plain_cfg(port.endpoint().port()));
    rt.call(1, repl.start());
    (void)request(port.endpoint().port());
    rt.call(1, repl.shutdown());
}

#if !defined(_WIN32)
TEST(Ruvia, independent_group_socket_inheritance_handoff_discard_and_rollback) {
    {
        external_loops rt(false);
        asio::io_context ports;
        asio::ip::tcp::acceptor acc(ports, {asio::ip::address_v4::loopback(), 0});
        auto inh = plain_cfg(acc.local_endpoint().port());
        const auto fd = acc.release();
        inh.inherited_sockets_ = ruvia::listener_sockets{.http_ = {fd}};
        ruvia::http_server_group group(rt.loops_, &answer_callbacks);
        group.append_listener(inh);
        EXPECT_THROW(group.append_listener(inh), std::invalid_argument);
        EXPECT_THROW(group.set_listeners({inh}), std::invalid_argument);
        EXPECT_THROW((void)group.add_listener(rt.w0(), inh), std::invalid_argument);
        EXPECT_GE(::fcntl(fd, F_GETFD), 0);
        group.clear_listeners();
        EXPECT_TRUE(::fcntl(fd, F_GETFD) == -1 && errno == EBADF);
    }
    external_loops rt;
    asio::io_context ports;
    ruvia::test::tcp_port_reservation port(ports);
    const auto p = port.endpoint().port();
    ruvia::http_server_group orig(rt.loops_, &answer_callbacks), repl(rt.loops_, &answer_callbacks);
    orig.append_listener(plain_cfg(p));
    rt.call0(orig.start(rt.w0()));
    rt.call0(repl.start(rt.w0()));
    const ruvia::listener_endpoint ep{.address_ = "127.0.0.1", .port_ = p};
    auto socks = rt.call0(orig.duplicate_listener_sockets(rt.w0(), ep)), inh = rt.call0(orig.duplicate_listener_sockets(rt.w0(), ep)), valid = rt.call0(orig.duplicate_listener_sockets(rt.w0(), ep));
    ASSERT_EQ(socks.http_.size(), 2U);
    const auto fds = socks.http_;
    {
        auto cfg = plain_cfg(p);
        cfg.inherited_sockets_ = std::move(socks);
        auto cold = repl.add_listener(rt.w0(), std::move(cfg));
        (void)cold;
    }
    for (const auto fd : fds) {
        EXPECT_TRUE(fd_is_closed(fd));
    }
    (void)request(p);
    rt.call0(repl.shutdown(rt.w0()));
    rt.call0(orig.shutdown(rt.w0()));

    auto invalid = plain_cfg(p);
    invalid.inherited_sockets_ = inh;
    invalid.inherited_sockets_->http_.pop_back();
    ruvia::http_server_group rejected(rt.loops_, &answer_callbacks);
    rejected.append_listener(std::move(invalid));
    EXPECT_THROW(rt.call0(rejected.start(rt.w0())), std::invalid_argument);
    rt.call0(rejected.shutdown(rt.w0()));
    asio::ip::tcp::acceptor omitted(ports);
    omitted.assign(asio::ip::tcp::v4(), inh.http_.back());
    omitted.close();

    ruvia::http_server_group succ(rt.loops_, &answer_callbacks);
    auto adopted = plain_cfg(p);
    adopted.inherited_sockets_ = std::move(valid);
    succ.append_listener(std::move(adopted));
    rt.call0(succ.start(rt.w0()));
    (void)request(p);
    rt.call0(succ.shutdown(rt.w0()));
}
#endif

#if defined(RUVIA_ENABLE_HTTP3)
#if defined(_WIN32)
TEST(Ruvia, independent_group_retires_one_loop_before_delivering_the_other_workers_quic_close) {
    external_loops rt;
    asio::io_context ports;
    ruvia::test::tcp_port_reservation tcp(ports);
    ruvia::test::udp_port_reservation udp(ports);
    const ruvia::test::tls_identity id("localhost", "DNS:localhost,IP:127.0.0.1");
    ruvia::http_server_group group(rt.loops_, &answer_callbacks);
    group.append_listener(secure(tcp.endpoint().port(), udp.endpoint().port(), id));
    rt.call0(group.start(rt.w0()));
    ruvia::test::http3_test_client client({asio::ip::address_v4::loopback(), udp.endpoint().port()}, id.ca_file_, "localhost", 5s);
    const auto resp = client.request("GET", "/worker");
    ASSERT_EQ(resp.status_, 200);
    const std::size_t serving = resp.body_.starts_with(std::to_string(group.worker(0).id()) + ":") ? 0 : 1;
    held_work held;
    hold_worker(rt.loops_[serving], held);
    auto& idle_att = serving == 0 ? rt.second_attachment_ : rt.first_attachment_;
    auto& idle_th = serving == 0 ? rt.second_thread_ : rt.first_thread_;
    idle_att.request_stop();
    auto retired = std::async(std::launch::async, [&idle_th] {
        idle_th.join();
    });
    const auto st = retired.wait_for(5s);
    held.release();
    EXPECT_EQ(st, std::future_status::ready);
    retired.get();
    rt.call(serving, group.shutdown(rt.loops_[serving]));
    EXPECT_TRUE(client.wait_until([&] {
        return client.closed();
    }, 2s) &&
        client.application_error() == std::optional(ruvia::http3_error_code::no_error) && client.goaway_ids().empty());
}
#endif

TEST(Ruvia, independent_group_http3_migration_rebind_replacement_and_observers) {
    external_loops rt;
    asio::io_context ports;
    ruvia::test::tcp_port_reservation tcp(ports);
    ruvia::test::udp_port_reservation udp(ports);
    const ruvia::test::tls_identity id("localhost", "DNS:localhost,IP:127.0.0.1"), rotated("localhost", "DNS:localhost,IP:127.0.0.1");

    // Observer presence must match across workers.
    ruvia::http_server_group bad(rt.loops_, [n = 0](const ruvia::worker_ref& w) mutable {
        auto cb = answer_callbacks(w);
        if (n++ == 0) {
            cb.http3_frame_ = [](const ruvia::http3_frame_record&) noexcept {};
        }
        return cb;
    });
    bad.append_listener(secure(tcp.endpoint().port(), udp.endpoint().port(), id));
    EXPECT_THROW(rt.call0(bad.start(rt.w0())), std::invalid_argument);
    rt.call0(bad.shutdown(rt.w0()));

    auto frames = std::make_shared<std::atomic<std::size_t>>(0), fields = std::make_shared<std::atomic<std::size_t>>(0);
    ruvia::http_server_group group(rt.loops_, [frames, fields](const ruvia::worker_ref& w) {
        auto cb = answer_callbacks(w);
        cb.http3_frame_ = [frames](const ruvia::http3_frame_record&) noexcept {
            frames->fetch_add(1);
        };
        cb.http3_field_ = [fields](const ruvia::http3_field_record&) noexcept {
            fields->fetch_add(1);
        };
        return cb;
    });
    group.append_listener(secure(tcp.endpoint().port(), udp.endpoint().port(), id));
    rt.call0(group.start(rt.w0()));
    ruvia::test::http3_test_client client({asio::ip::address_v4::loopback(), udp.endpoint().port()}, id.ca_file_, "localhost", 5s);
    auto prev = client.start_request("GET", "/worker");
    const auto initial = client.finish_response(prev);
    ASSERT_TRUE(initial.status_ == 200 && !initial.body_.empty());
    rt.call0(group.replace_tls_identities(rt.w0(), {.address_ = "127.0.0.1", .port_ = tcp.endpoint().port()}, tls_cfg(rotated)));
    EXPECT_EQ(ruvia::test::http3_test_client({asio::ip::address_v4::loopback(), udp.endpoint().port()}, rotated.ca_file_, "localhost", 5s).request("GET", "/worker").status_, 200);
    for (int gen = 0; gen != 2; ++gen) {
        for (const bool migrate : {true, false}) {
            for (int ch = 0; ch != 3; ++ch) {
                const auto old_port = client.local_port();
                if (migrate) {
                    client.migrate();
                } else {
                    client.rebind();
                    if (ch == 0) {
                        asio::ip::udp::socket comp(ports, asio::ip::udp::v4());
                        asio::error_code ec;
                        comp.bind({asio::ip::address_v4::any(), old_port}, ec);
                        EXPECT_EQ(ec, asio::error::address_in_use);
                    }
                }
                const auto stream = client.start_request("GET", "/worker");
                const auto resp = client.finish_response(stream);
                EXPECT_TRUE(client.local_port() != old_port && stream == prev + 4 && resp.status_ == 200 && resp.body_ == initial.body_);
                prev = stream;
            }
        }
        rt.call0(group.remove_listener(rt.w0(), {.address_ = "127.0.0.1", .port_ = tcp.endpoint().port()}));
        rt.call0(group.add_listener(rt.w0(), secure(tcp.endpoint().port(), udp.endpoint().port(), id)));
        EXPECT_TRUE(ruvia::test::http3_test_client({asio::ip::address_v4::loopback(), udp.endpoint().port()}, id.ca_file_, "localhost", 5s).request("GET", "/worker").status_ == 200 && client.request("GET", "/worker").body_ == initial.body_);
        prev += 4;
    }
    rt.call0(group.shutdown(rt.w0()));
    EXPECT_TRUE(group.stats().active_connections_ == 0U && frames->load() > 0U && fields->load() > 0U);
}
#endif

TEST(Ruvia, independent_group_mixed_listener_and_raw_adoption_detect_transport) {
    external_loops rt;
    asio::io_context io;
    ruvia::test::tcp_port_reservation res(io);
    const auto port = res.endpoint().port();
    const ruvia::listener_endpoint target{.address_ = "127.0.0.1", .port_ = port};
    const ruvia::test::tls_identity first("mixed-group-first", "DNS:localhost"), second("mixed-group-second", "DNS:localhost");
    auto cfg = tls_listener_cfg("127.0.0.1", port, 0, first, port);
    const auto check_both = [&](const ruvia::test::tls_identity& id) {
        EXPECT_TRUE(request(port, "/proxy").find("127.0.0.1:direct:http") != std::string::npos && tls_request(io, res.endpoint(), id).find("127.0.0.1:direct:https") != std::string::npos);
    };
    ruvia::http_server_group group(rt.loops_, &answer_callbacks);
    rt.call0(group.start(rt.w0()));
    rt.call0(group.add_listener(rt.w0(), cfg));
    auto plain_fut = std::async(std::launch::async, [port] {
        return request(port, "/proxy");
    });
    EXPECT_TRUE(tls_request(io, res.endpoint(), first).find("127.0.0.1:direct:https") != std::string::npos && plain_fut.get().find("127.0.0.1:direct:http") != std::string::npos);
    rt.call0(group.replace_tls_identities(rt.w0(), target, tls_cfg(second)));
    EXPECT_NE(tls_request(io, res.endpoint(), second).find("127.0.0.1:direct:https"), std::string::npos);
    rt.call0(group.remove_listener(rt.w0(), target));
    expect_refused(res.endpoint());
    std::get<ruvia::mixed_http_service>(cfg.service_).https_.tls_ = tls_cfg(second);
    rt.call0(group.add_listener(rt.w0(), cfg));
    check_both(second);
#if !defined(_WIN32)
    auto inh = rt.call0(group.duplicate_listener_sockets(rt.w0(), target));
    EXPECT_TRUE(inh.http_.empty() && inh.https_.size() == 2U);
#endif
    rt.call0(group.shutdown(rt.w0()));
    ruvia::http_server_group succ(rt.loops_, &answer_callbacks);
#if !defined(_WIN32)
    cfg.inherited_sockets_ = std::move(inh);
#endif
    succ.append_listener(std::move(cfg));
    rt.call0(succ.start(rt.w0()));
    check_both(second);
    rt.call0(succ.shutdown(rt.w0()));

    // Mixed raw connection services detect plain vs TLS after single & group adoption.
    asio::ip::tcp::acceptor acc(io, {asio::ip::address_v4::loopback(), 0});
    const auto raw_port = acc.local_endpoint().port();
    const ruvia::listener_endpoint raw_ep{.address_ = "127.0.0.1", .port_ = raw_port};
    ruvia::listen_config rcfg{.address_ = "127.0.0.1", .service_ = ruvia::connection_service{.port_ = raw_port, .tls_ = ruvia::connection_tls{.config_ = tls_cfg(first), .plaintext_port_ = raw_port}}};
    auto cli = make_tls_client_ctx(&first.ca_file_);
    const auto probe = [&](bool secured, auto&& adopt_fn) {
        asio::ip::tcp::socket peer(io);
        peer.connect(acc.local_endpoint());
        adopt_fn(acc.accept().release());
        if (secured) {
            asio::ssl::stream<asio::ip::tcp::socket> s(std::move(peer), cli);
            s.handshake(asio::ssl::stream_base::client);
            EXPECT_TRUE(request_on(s).ends_with("tls"));
        } else {
            EXPECT_TRUE(request_on(peer).ends_with("plain"));
        }
    };
    ruvia::http_server single(rt.loops_[0], {.connection_ = &raw_transport_answer});
    rt.call0(start_single_service(&single, rcfg));
    for (const bool sec : {false, true}) {
        probe(sec, [&](ruvia::native_socket fd) {
            rt.call0(adopt_single_sock(&single, raw_ep, fd));
        });
    }
    rt.call0(single.shutdown());

    ruvia::http_server_group rgroup(rt.loops_, [](const ruvia::worker_ref&) {
        return ruvia::http_server_callbacks{.connection_ = &raw_transport_answer};
    });
    rt.call0(rgroup.add_connection_service(rt.w0(), rcfg));
    rt.call0(rgroup.start(rt.w0()));
    for (std::size_t w = 0; w < rgroup.worker_count(); ++w) {
        for (const bool sec : {false, true}) {
            probe(sec, [&](ruvia::native_socket fd) {
                rt.call0(rgroup.adopt(rt.w0(), w, raw_ep, fd));
            });
        }
    }
    rt.call0(rgroup.shutdown(rt.w0()));
}

TEST(Ruvia, independent_group_cross_worker_add_tls_cancel_and_member_retirement) {
    asio::io_context ports;
    {
        external_loops rt;
        ruvia::test::tcp_port_reservation port(ports), tls_port(ports);
        const ruvia::test::tls_identity id("group-cancel", "DNS:localhost");
        ruvia::http_server_group group(rt.loops_, &answer_callbacks);
        rt.call0(group.start(rt.w0()));

        std::string addr = "127.0.0.1";
        auto cfg = plain_cfg(port.endpoint().port());
        cfg.address_ = addr;
        auto addition = group.add_listener(rt.w0(), std::move(cfg));
        addr.assign(addr.size(), 'x');
        {
            held_work held;
            hold_worker(rt.loops_[1], held);
            auto op = rt.loops_[0].submit(std::move(addition)).take_value();
            auto [prog, tr] = wait_caller_tick(rt);
            held.release();
            EXPECT_EQ(prog, std::future_status::ready);
            std::move(tr).take_value();
            std::move(op).take_value();
        }
        (void)request(port.endpoint().port());
        addr = "127.0.0.1";
        auto rem = group.remove_listener(rt.w0(), {.address_ = addr, .port_ = port.endpoint().port()});
        addr.assign(addr.size(), 'x');
        rt.call0(std::move(rem));
        expect_refused(port.endpoint());

        std::counting_semaphore<> occ{0};
        held_work held(2);
        for (int i = 0; i != 2; ++i) {
            ASSERT_TRUE(rt.pool_.post([gate = held.gate_, &occ] {
                occ.release();
                gate->acquire();
            }).accepted());
            occ.acquire();
        }
        auto op = rt.loops_[0].submit(group.add_listener(rt.w0(), secure(tls_port.endpoint().port(), 0, id))).take_value();
        auto [prog, tr] = wait_caller_tick(rt);
        const auto queued = rt.pool_.stats().queued_;
        group.request_stop();
        const bool cancelled = op.wait_for(2s);
        held.release();
        EXPECT_TRUE(prog == std::future_status::ready && queued > 0U && cancelled);
        std::move(tr).take_value();
        EXPECT_THROW(std::move(op).take_value(), std::logic_error);
        rt.call0(group.shutdown(rt.w0()));
        expect_refused(tls_port.endpoint());
        EXPECT_TRUE(rt.loops_[0].accepting() && rt.loops_[1].accepting());
    }
    for (const bool external : {false, true}) {
        external_loops rt;
        ruvia::test::tcp_port_reservation port(ports);
        ruvia::http_server_group group(rt.loops_, &answer_callbacks);
        rt.call0(group.start(rt.w0()));
        held_work held;
        hold_worker(rt.loops_[1], held);
        auto add = external ? group.add_connection_service(rt.w0(), plain_cfg(port.endpoint().port())) : group.add_listener(rt.w0(), plain_cfg(port.endpoint().port()));
        auto op = rt.loops_[0].submit(std::move(add)).take_value();
        auto [prog, obs] = wait_caller_tick(rt);
        rt.second_attachment_.request_stop();
        held.release();
        EXPECT_EQ(prog, std::future_status::ready);
        std::move(obs).take_value();
        EXPECT_THROW(std::move(op).take_value(), std::logic_error);
        rt.call0(group.shutdown(rt.w0()));
        EXPECT_TRUE(group.stats().active_connections_ == 0U && rt.loops_[0].accepting());
        expect_refused(port.endpoint());
    }
}

TEST(Ruvia, independent_group_rolls_back_a_held_batch_when_its_external_caller_stops) {
    external_loops rt;
    worker_pool_fixture caller(1, 1);
    asio::io_context io;
    ruvia::test::tcp_port_reservation port(io);
    ruvia::http_server_group group(rt.loops_, &answer_callbacks);
    rt.call0(group.start(rt.w0()));
    {
        auto held = caller.call0(group.prepare_listeners(caller.w0(), std::array{plain_cfg(port.endpoint().port())}));
        auto retry = rt.loops_[0].submit(group.add_listener(rt.w0(), plain_cfg(port.endpoint().port()))).take_value();
        rt.call0(noop_coro());
        EXPECT_FALSE(retry.ready());
        caller.pool_.request_stop();
        ASSERT_TRUE(retry.wait_for(2s));
        std::move(retry).take_value();
        (void)request(port.endpoint().port());
    }
    rt.call0(group.shutdown(rt.w0()));
}

TEST(Ruvia, independent_group_prepared_batch_transactions_and_facade_destruction) {
    asio::io_context io;
    {
        external_loops rt;
        ruvia::test::tcp_port_reservation p1(io), p2(io), ab1(io), ab2(io);
        asio::ip::tcp::acceptor blocker(io, {asio::ip::address_v4::loopback(), 0});
        std::atomic<unsigned> calls{};
        std::atomic<bool> published{};
        ruvia::http_server_group group(rt.loops_, [&](const ruvia::worker_ref&) {
            return ruvia::http_server_callbacks{.request_stream_ = [&](ruvia::request_stream& s) -> ruvia::task<void> {
                EXPECT_TRUE(published.load());
                ++calls;
                co_await answer(s);
            }};
        });
        rt.call0(group.start(rt.w0()));
        EXPECT_THROW((void)rt.call0(group.prepare_listeners(rt.w0(), std::array{plain_cfg(ab1.endpoint().port()), plain_cfg(blocker.local_endpoint().port())})), std::system_error);
        expect_refused(ab1.endpoint());

        std::string addr = "127.0.0.1";
        std::array cfgs{plain_cfg(p1.endpoint().port()), plain_cfg(p2.endpoint().port())};
        for (auto& c : cfgs) {
            c.address_ = addr;
        }
        auto prep = group.prepare_listeners(rt.w0(), cfgs);
        addr.assign(addr.size(), 'x');
        auto prepared = rt.call0(std::move(prep));
        std::array<asio::ip::tcp::socket, 2> queued{asio::ip::tcp::socket(io), asio::ip::tcp::socket(io)};
        const std::array eps{p1.endpoint(), p2.endpoint()};
        for (std::size_t i = 0; i != 2; ++i) {
            queued[i].connect(eps[i]);
            asio::write(queued[i], asio::buffer(std::string_view("GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")));
        }
        rt.call(0, noop_coro());
        rt.call(1, noop_coro());
        EXPECT_EQ(calls.load(), 0U);
        published.store(true);
        rt.call0(std::move(prepared).activate());
        for (auto& peer : queued) {
            EXPECT_NE(ruvia::test::read_to_end(peer).find(" 200 "), std::string::npos);
        }
        EXPECT_EQ(calls.load(), 2U);

        const std::array ab_cfgs{plain_cfg(ab1.endpoint().port()), plain_cfg(ab2.endpoint().port())};
        {
            auto cold_commit = rt.call0(group.prepare_listeners(rt.w0(), ab_cfgs)).activate();
            (void)cold_commit;
        }
        auto wrong_worker = rt.call0(group.prepare_listeners(rt.w0(), ab_cfgs));
        EXPECT_THROW(rt.call(1, std::move(wrong_worker).activate()), std::logic_error);
        rt.call0(rt.call0(group.prepare_listeners(rt.w0(), ab_cfgs)).cancel());
        auto stopped = rt.call0(group.prepare_listeners(rt.w0(), ab_cfgs));
        rt.call0(group.shutdown(rt.w0()));
        EXPECT_THROW(rt.call0(std::move(stopped).activate()), std::logic_error);
    }
    external_loops rt;
    ruvia::test::tcp_port_reservation port(io);
    auto group = std::make_unique<ruvia::http_server_group>(std::array{rt.loops_[0]}, &answer_callbacks);
    const auto w1 = rt.loops_[1];
    rt.call(1, group->start(w1));
    auto prepared = rt.call(1, group->prepare_listeners(w1, std::array{plain_cfg(port.endpoint().port())}));
    auto cold_add = group->add_listener(w1, plain_cfg(port.endpoint().port()));
    held_work held;
    hold_worker(rt.loops_[1], held);
    group.reset();
    rt.first_attachment_.request_stop();
    rt.first_thread_.join();
    held.release();
    EXPECT_THROW(rt.call(1, std::move(prepared).activate()), std::logic_error);
    EXPECT_THROW(rt.call(1, std::move(cold_add)), std::logic_error);
    expect_refused(port.endpoint());
}

TEST(Ruvia, independent_group_force_remove_identity_self_invocation_and_protocols) {
    external_loops rt;
    asio::io_context io;
    {
        ruvia::test::tcp_port_reservation p1(io), p2(io);
        const auto cfg = [](std::uint16_t p) {
            return ruvia::listen_config{.address_ = "127.0.0.1", .service_ = ruvia::connection_service{.port_ = p}};
        };
        ruvia::http_server_group group(rt.loops_, [](const ruvia::worker_ref&) {
            return ruvia::http_server_callbacks{.connection_ = [](ruvia::server_connection& c) -> ruvia::task<void> {
                while (auto bytes = co_await c.read()) {
                    co_await c.write(*bytes);
                }
            }};
        });
        group.append_listener(cfg(p1.endpoint().port())).append_listener(cfg(p2.endpoint().port()));
        rt.call0(group.start(rt.w0()));
        const auto echo_byte = [](asio::ip::tcp::socket& s) {
            char sent = 'x', recv = 0;
            asio::write(s, asio::buffer(&sent, 1));
            asio::read(s, asio::buffer(&recv, 1));
            EXPECT_EQ(sent, recv);
        };
        asio::ip::tcp::socket old(io), unaff(io), repl(io);
        old.connect(p1.endpoint());
        unaff.connect(p2.endpoint());
        echo_byte(old);
        echo_byte(unaff);
        const ruvia::listener_endpoint ep{.address_ = "127.0.0.1", .port_ = p1.endpoint().port()};
        rt.call0(group.remove_listener(rt.w0(), ep));
        rt.call0(group.add_listener(rt.w0(), cfg(p1.endpoint().port())));
        repl.connect(p1.endpoint());
        echo_byte(repl);
        rt.call0(group.remove_listener(rt.w0(), ep, {.close_connections_ = true}));
        expect_closed(repl);
        echo_byte(old);
        echo_byte(unaff);
        rt.call0(group.shutdown(rt.w0()));
        EXPECT_EQ(group.stats().active_connections_, 0U);
    }
    {
        ruvia::test::tcp_port_reservation port(io);
        std::binary_semaphore removed{0};
        ruvia::http_server_group* owner = nullptr;
        ruvia::http_server_group group(rt.loops_, [&](const ruvia::worker_ref&) {
            return ruvia::http_server_callbacks{.request_stream_ = [&](ruvia::request_stream& s) -> ruvia::task<void> {
                co_await owner->remove_listener(s.worker(), {.address_ = "127.0.0.1", .port_ = port.endpoint().port()}, {.close_connections_ = true});
                removed.release();
            }};
        });
        owner = &group;
        group.append_listener(plain_cfg(port.endpoint().port()));
        rt.call0(group.start(rt.w0()));
        asio::ip::tcp::socket peer(io);
        peer.connect(port.endpoint());
        asio::write(peer, asio::buffer(std::string_view("GET / HTTP/1.1\r\nHost: localhost\r\n\r\n")));
        EXPECT_TRUE(removed.try_acquire_for(5s));
        rt.call0(group.shutdown(rt.w0()));
    }
#if defined(RUVIA_ENABLE_HTTP2) || defined(RUVIA_ENABLE_HTTP3)
    ruvia::test::tcp_port_reservation sec(io), h2p(io), other(io);
    ruvia::test::udp_port_reservation udp(io);
    const ruvia::test::tls_identity id("forced-listener", "DNS:localhost");
    ruvia::http_server_group group(rt.loops_, &answer_callbacks);
    group.append_listener(secure(sec.endpoint().port(), udp.endpoint().port(), id)).append_listener(plain_cfg(h2p.endpoint().port())).append_listener(plain_cfg(other.endpoint().port()));
    rt.call0(group.start(rt.w0()));
#if defined(RUVIA_ENABLE_HTTP3)
    auto ctx = make_tls_client_ctx(&id.ca_file_);
    auto s = dial_tls_client(io, ctx, sec.endpoint());
    ruvia::test::http3_test_client quic(udp.endpoint(), id.ca_file_, "localhost", 5s);
    EXPECT_EQ(quic.request("GET", "/worker").status_, 200);
    rt.call0(group.remove_listener(rt.w0(), {.address_ = "127.0.0.1", .port_ = sec.endpoint().port()}, {.close_connections_ = true}));
    char b = 0;
    std::error_code ec;
    EXPECT_TRUE(s.read_some(asio::buffer(&b, 1), ec) == 0U && ec);
    EXPECT_ANY_THROW((void)quic.request("GET", "/worker"));
#endif
#if defined(RUVIA_ENABLE_HTTP2)
    asio::ip::tcp::socket peer(io);
    peer.connect(h2p.endpoint());
    std::string preface("PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n");
    ruvia::test::append_frame(preface, ruvia::http2_frame_type::settings, 0, 0, {});
    asio::write(peer, asio::buffer(preface));
    EXPECT_EQ(ruvia::test::read_frame(peer, std::chrono::steady_clock::now() + 5s).header_.type_, static_cast<std::uint8_t>(ruvia::http2_frame_type::settings));
    rt.call0(group.remove_listener(rt.w0(), {.address_ = "127.0.0.1", .port_ = h2p.endpoint().port()}, {.close_connections_ = true}));
    expect_closed(peer);
#endif
    (void)request(other.endpoint().port());
    rt.call0(group.shutdown(rt.w0()));
#endif
}

TEST(Ruvia, independent_group_ipv6_only_controls_tcp_and_quic_socket_families) {
    external_loops rt;
    asio::io_context io;
    asio::ip::tcp::acceptor avail(io);
    std::error_code ec;
    avail.open(asio::ip::tcp::v6(), ec);
    if (ec == asio::error::address_family_not_supported) {
        GTEST_SKIP() << "IPv6 is unavailable";
    }
    ASSERT_FALSE(ec);
    avail.close();
    const ruvia::test::tls_identity id("ipv6-listener", "DNS:localhost,IP:::1");
    for (const bool only : {true, false}) {
        ruvia::test::tcp_port_reservation tcp(io);
        ruvia::test::udp_port_reservation udp(io);
        auto cfg = secure(tcp.endpoint().port(), udp.endpoint().port(), id);
        cfg.address_ = "::";
        cfg.ipv6_only_ = only;
        ruvia::http_server_group group(rt.loops_, &answer_callbacks);
        group.append_listener(cfg);
        rt.call0(group.start(rt.w0()));
        EXPECT_NE(tls_request(io, {asio::ip::address_v6::loopback(), tcp.endpoint().port()}, id).find(" 200 "), std::string::npos);
        asio::ip::tcp::socket ipv4(io);
        ipv4.connect(tcp.endpoint(), ec);
        EXPECT_EQ(static_cast<bool>(ec), only);
#if defined(RUVIA_ENABLE_HTTP3)
        EXPECT_EQ(ruvia::test::http3_test_client({asio::ip::address_v6::loopback(), udp.endpoint().port()}, id.ca_file_, "localhost", 5s).request("GET", "/worker").status_, 200);
#endif
#if !defined(_WIN32)
        auto dups = rt.call0(group.duplicate_listener_sockets(rt.w0(), {.address_ = "::", .port_ = tcp.endpoint().port()}));
        const auto check_v6 = [&]<typename sock_t>(const auto& fds, auto proto) {
            for (const auto s : fds) {
                sock_t o(io);
                o.assign(proto, s);
                asio::ip::v6_only val;
                o.get_option(val);
                EXPECT_EQ(val.value(), only);
            }
        };
        check_v6.template operator()<asio::ip::tcp::acceptor>(dups.https_, asio::ip::tcp::v6());
        check_v6.template operator()<asio::ip::udp::socket>(dups.http3_, asio::ip::udp::v6());
#endif
        rt.call0(group.shutdown(rt.w0()));
    }
}

struct callback_retirement final {
    ruvia::worker_ref worker_;
    std::shared_ptr<std::atomic<bool>> retired_on_owner_;
    ~callback_retirement() {
        retired_on_owner_->store(worker_.is_current());
    }
};

TEST(Ruvia, independent_group_factory_builds_per_worker_routers_and_rolls_back_on_failure) {
    external_loops rt;
    asio::io_context io;
    asio::ip::tcp::acceptor acc(io, {asio::ip::address_v4::loopback(), 0});
    const auto port = acc.local_endpoint().port();
    std::vector<std::uint64_t> built;
    ruvia::http_server_group group(rt.loops_, [&built](const ruvia::worker_ref& w) {
        EXPECT_TRUE(w.is_current());
        built.push_back(w.id());
        auto routes = std::make_unique<ruvia::router>(w);
        struct worker_id final {
            std::uint64_t value_;
        };
        class worker_controller final {
        public:
            static void routes(ruvia::routes& r) {
                r.add("GET", "/who", &worker_controller::who);
            }

        private:
            ruvia::task<ruvia::http_response> who(ruvia::buffered_context& c) {
                const auto id = c.state().get<worker_id>().value_;
                co_return ruvia::response::text(std::to_string(id));
            }
        };
        routes->use(ruvia::test::provide_state{worker_id{w.id()}}).controller<worker_controller>();
        routes->freeze();
        return ruvia::http_server_callbacks{.request_stream_ = [r = std::move(routes)](ruvia::request_stream& s) {
            return r->dispatch(s);
        }};
    });
    rt.call0(group.add_connection_service(rt.w0(), plain_cfg(port)));
    EXPECT_TRUE(built.empty());
    rt.call0(group.start(rt.w0()));
    EXPECT_TRUE(built.size() == 2U && built[0] == rt.loops_[0].id() && built[1] == rt.loops_[1].id());
    for (std::size_t idx = 0; idx != group.worker_count(); ++idx) {
        asio::ip::tcp::socket peer(io);
        peer.connect(acc.local_endpoint());
        rt.call0(group.adopt(rt.w0(), idx, {.address_ = "127.0.0.1", .port_ = port}, acc.accept().release()));
        EXPECT_TRUE(request_on(peer, "/who").ends_with("\r\n\r\n" + std::to_string(group.worker(idx).id())));
    }
    rt.call0(group.shutdown(rt.w0()));

    const auto retired = std::make_shared<std::atomic<bool>>(false);
    ruvia::http_server_group failing(rt.loops_, [retired, first = rt.loops_[0].id()](const ruvia::worker_ref& w) -> ruvia::http_server_callbacks {
        if (w.id() != first) {
            throw std::runtime_error("second worker callback setup failed");
        }
        auto g = std::make_unique<callback_retirement>(w, retired);
        return {.request_stream_ = [g = std::move(g)](ruvia::request_stream& s) {
            return answer(s);
        }};
    });
    EXPECT_THROW(rt.call(1, failing.start(rt.loops_[1])), std::runtime_error);
    EXPECT_TRUE(retired->load());
}

}  // namespace server_group_test
