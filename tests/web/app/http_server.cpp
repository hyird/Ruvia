#include <fstream>
#include <initializer_list>
#include <semaphore>
#include <utility>
#include <vector>

#include <asio/ip/v6_only.hpp>

#include "file/response_file.h"
#include "request_stream_fixture.h"
#include "route_test_state.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/byte_view.h"
#include "ruvia/connection_info.h"
#include "ruvia/env.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/request_stream.h"
#include "ruvia/router.h"
#include "ruvia/server_connection.h"
#include "ruvia/streaming.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_signal.h"
#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#endif

namespace standalone_server_test {
using namespace std::chrono_literals;
using namespace request_stream_test;
using ruvia::http_client_test::unwrap_client;

template <auto fn>
void run_io_worker(ruvia::blocking_pool* pool = nullptr) {
    ruvia::test::run_on_loop([](asio::io_context& io, const ruvia::worker_ref& loop, const ruvia::worker_ref& w) {
        return fn(io, loop, w);
    }, {.blocking_pool_ = pool});
}

ruvia::task<void> answer(ruvia::request_stream& stream) {
    const auto body = co_await read_all_text(stream.body().stream());
    if (auto writer = co_await stream.response().stream().commit()) {
        co_await writer->write(body.empty() ? std::string_view("independent") : std::string_view(body));
        co_await std::move(*writer).finish();
    }
}

ruvia::task<void> check_response(ruvia::http_client& client, ruvia::http_protocol_version protocol) {
    auto resp = unwrap_client(co_await client.executor().post("/echo").body("owned-loop").send());
    EXPECT_TRUE(resp.status() == ruvia::http_status::ok && resp.protocol_version() == protocol && co_await read_response_text(resp) == "owned-loop");
}

ruvia::task<void> adopt_one(ruvia::http_server* server, asio::ip::tcp::acceptor* acceptor) {
    auto acc = co_await ruvia::async_asio<asio::ip::tcp::socket>([acceptor](auto h) {
        acceptor->async_accept(std::move(h));
    });
    if (acc.code()) {
        throw std::system_error(acc.code());
    }
    co_await server->adopt({.address_ = "127.0.0.1", .port_ = acceptor->local_endpoint().port()}, std::move(acc).take_value().release());
}

ruvia::task<void> echo(ruvia::server_connection& conn) {
    while (auto chunk = co_await conn.read()) {
        co_await conn.write(*chunk);
    }
    co_await conn.finish();
}

ruvia::task<void> async_send_raw(asio::ip::tcp::socket& sock, asio::ip::tcp::endpoint ep, std::string_view data) {
    co_await async_connect_raw(sock, ep);
    co_await async_write_raw(sock, data);
}

std::error_code try_bind_v4(asio::io_context& io, const asio::ip::tcp::endpoint& ep) {
    asio::ip::tcp::acceptor acc(io);
    acc.open(asio::ip::tcp::v4());
    std::error_code ec;
    acc.bind(ep, ec);
    return ec;
}

struct callback_retirement final {
    ruvia::worker_ref worker_;
    const bool& session_exited_;
    bool& retired_after_session_;
    ~callback_retirement() {
        retired_after_session_ = worker_.is_current() && session_exited_;
    }
};

ruvia::task<void> run_shared_external_loop(asio::io_context& io, const ruvia::worker_ref& loop) {
    ruvia::test::tcp_port_reservation first(io), second(io), secure(io);
    ruvia::test::udp_port_reservation udp(io);
    const ruvia::test::tls_identity id("localhost", "DNS:localhost,IP:127.0.0.1");
    const auto check_host = [](std::string_view expected) {
        return [expected](ruvia::request_stream& stream) {
            EXPECT_EQ(stream.env().get("HOST_NAME"), expected);
            return answer(stream);
        };
    };
    ruvia::http_server server(loop, {.request_stream_ = check_host("first")}), other(loop, {.request_stream_ = check_host("second")});
    ruvia::env first_env, second_env;
    first_env.set("HOST_NAME", "first");
    second_env.set("HOST_NAME", "second");
    server.set_env(std::move(first_env));
    other.set_env(std::move(second_env));
    const auto plain = first.endpoint().port(), sec = secure.endpoint().port(), another = second.endpoint().port();
    auto tls = tls_listener_cfg("127.0.0.1", sec, udp.endpoint().port(), id, sec);
    server.append_listener(plain_cfg(plain)).append_listener(std::move(tls));
    other.append_listener(plain_cfg(another));

    std::exception_ptr err;
    try {
        co_await server.start();
        co_await other.start();
        auto targets = make_multi_proto_targets(plain, sec, udp.endpoint().port(), true);
        targets.push_back({"http://127.0.0.1:" + std::to_string(sec), {.http2_ = false}, ruvia::http_protocol_version::http11, "mixed H1"});
#if defined(RUVIA_ENABLE_HTTP2)
        targets.push_back({"http://127.0.0.1:" + std::to_string(sec), {.http1_ = false}, ruvia::http_protocol_version::http2, "mixed h2c"});
#endif
        for (const auto& t : targets) {
            co_await with_client_for_target(loop, t, id.ca_file_, 10s, [](ruvia::http_client& cli, const client_target& tgt) {
                return check_response(cli, tgt.version_);
            });
        }
        co_await server.shutdown();
        EXPECT_TRUE(loop.accepting() && co_await ruvia::sleep_for(other.worker(), 1ms) == ruvia::sleep_status::elapsed);
        const client_target other_t{"http://127.0.0.1:" + std::to_string(another), {}, ruvia::http_protocol_version::http11, "other"};
        co_await with_client_for_target(loop, other_t, id.ca_file_, 10s, [](ruvia::http_client& cli, const client_target& tgt) {
            return check_response(cli, tgt.version_);
        });
    } catch (...) {
        err = std::current_exception();
    }
    co_await server.shutdown();
    co_await other.shutdown();
    if (err) {
        std::rethrow_exception(err);
    }
}

ruvia::task<void> run_adopt_raw_and_http(asio::io_context& io, const ruvia::worker_ref& loop) {
    asio::ip::tcp::acceptor raw(io, {asio::ip::address_v4::loopback(), 0}), http(io, {asio::ip::address_v4::loopback(), 0});
    ruvia::http_server server(loop, {.request_stream_ = &answer, .connection_ = &echo});
    co_await server.add_connection_service(raw_cfg(raw.local_endpoint().port()));
    co_await server.add_connection_service(plain_cfg(http.local_endpoint().port()));
    co_await server.start();
    ruvia::task_group accepts(server.worker());
    accepts.spawn(adopt_one(&server, &raw));
    accepts.spawn(adopt_one(&server, &http));
    const std::string origin = "http://127.0.0.1:" + std::to_string(http.local_endpoint().port());
    ruvia::http_client client(loop, {.base_url_ = origin, .versions_ = {.http2_ = false}});
    asio::ip::tcp::socket peer(io);
    std::exception_ptr err;
    try {
        constexpr std::string_view msg = "native ownership";
        co_await async_send_raw(peer, raw.local_endpoint(), msg);
        std::array<char, 16> recv{};
        const auto rd = co_await ruvia::async_asio<std::size_t>([&](auto h) {
            asio::async_read(peer, asio::buffer(recv), asio::transfer_exactly(msg.size()), std::move(h));
        });
        EXPECT_TRUE(!rd.code() && std::string_view(recv.data(), rd.value()) == msg);
        co_await check_response(client, ruvia::http_protocol_version::http11);
    } catch (...) {
        err = std::current_exception();
    }
    raw.cancel();
    http.cancel();
    co_await accepts.join();
    co_await client.shutdown();
    co_await server.shutdown();
    EXPECT_EQ(server.stats().active_connections_, 0U);
    if (err) {
        std::rethrow_exception(err);
    }
}

ruvia::task<void> run_staging_runtime_addition_and_trusted_proxies(asio::io_context& io, const ruvia::worker_ref& loop) {
    ruvia::test::tcp_port_reservation p1(io), p3(io), tp_port(io), cold_port(io);
    asio::ip::tcp::acceptor busy(io, {asio::ip::address_v4::loopback(), 0});
    const ruvia::test::tls_identity id("localhost", "DNS:localhost,IP:127.0.0.1");
    const auto proxy_cb = [](ruvia::request_stream& s) -> ruvia::task<void> {
        s.response().set(ruvia::response::text(std::string(s.transport().connection().client().address().to_string()) + (s.transport().connection().via_trusted_proxy() ? ":proxy:" : ":direct:") + (s.transport().connection().scheme() == ruvia::http_scheme::https ? "https" : "http")));
        co_return;
    };
    ruvia::http_server server(loop, {.request_stream_ = proxy_cb}), proxy_server(loop, {.request_stream_ = proxy_cb});
    const ruvia::trusted_proxy_config trusted{.cidrs_ = {"127.0.0.0/8"}, .trust_x_forwarded_proto_ = true};
    server.set_listeners({plain_cfg(p3.endpoint().port())}).set_trusted_proxies(trusted).clear_trusted_proxies();
    proxy_server.set_trusted_proxies(trusted).append_listener(plain_cfg(tp_port.endpoint().port()));

    std::exception_ptr err;
    try {
        co_await server.start();
        co_await proxy_server.start();
        EXPECT_THROW(proxy_server.set_trusted_proxies({}), std::logic_error);
        EXPECT_THROW(server.append_listener(plain_cfg(p1.endpoint().port())), std::logic_error);
        auto bad = tls_listener_cfg("127.0.0.1", busy.local_endpoint().port(), 0, id, p1.endpoint().port());
        EXPECT_TRUE(co_await throws_as<std::system_error>(server.add_listener(std::move(bad))));
        co_await server.add_listener(plain_cfg(p1.endpoint().port()));
        std::string addr = "127.0.0.1";
        auto cold_cfg = plain_cfg(cold_port.endpoint().port());
        cold_cfg.address_ = addr;
        auto addition = server.add_listener(cold_cfg);
        addr.assign("not-an-address");
        cold_cfg.service_ = ruvia::http_service{};
        co_await std::move(addition);
        for (const auto [p, exp] : std::array<std::pair<std::uint16_t, std::string_view>, 4>{{{p3.endpoint().port(), "127.0.0.1:direct:http"}, {p1.endpoint().port(), "127.0.0.1:direct:http"}, {cold_port.endpoint().port(), "127.0.0.1:direct:http"}, {tp_port.endpoint().port(), "198.51.100.4:proxy:https"}}}) {
            const client_target t{"http://127.0.0.1:" + std::to_string(p), {.http2_ = false}, ruvia::http_protocol_version::http11, "p"};
            co_await with_client_for_target(loop, t, id.ca_file_, 10s, [exp](ruvia::http_client& cli, const client_target&) -> ruvia::task<void> {
                auto r = unwrap_client(co_await cli.executor().get("/proxy").set_header("X-Forwarded-For", "198.51.100.4").set_header("X-Forwarded-Proto", "https").send());
                EXPECT_EQ(co_await read_response_text(r), exp);
            });
        }
    } catch (...) {
        err = std::current_exception();
    }
    co_await proxy_server.shutdown();
    co_await server.shutdown();
    if (err) {
        std::rethrow_exception(err);
    }
}

ruvia::task<void> start_and_adopt(ruvia::http_server& server, std::uint16_t port, ruvia::native_socket fd, ruvia::worker_signal& entered) {
    co_await server.add_connection_service(raw_cfg(port));
    co_await server.start();
    co_await server.adopt({.address_ = "127.0.0.1", .port_ = port}, fd);
    co_await entered.wait();
}

ruvia::task<void> run_shutdown_unstarted_and_cold_destroy(asio::io_context& io, const ruvia::worker_ref& loop, const ruvia::worker_ref& worker) {
    {
        bool retired = false;
        const bool exited = true;
        auto guard = std::make_unique<callback_retirement>(worker, exited, retired);
        ruvia::http_server server(loop, {.request_stream_ = [g = std::move(guard)](ruvia::request_stream& s) {
            return answer(s);
        }});
        co_await server.shutdown();
        EXPECT_TRUE(retired);
    }
    asio::ip::tcp::acceptor acceptor(io, {asio::ip::address_v4::loopback(), 0});
    asio::ip::tcp::socket peer(io);
    peer.connect(acceptor.local_endpoint());
    auto accepted = acceptor.accept();
    bool retired = false;
    ruvia::worker_signal entered(worker);
    auto server = std::make_unique<ruvia::http_server>(loop, ruvia::http_server_callbacks{.connection_ = [&](ruvia::server_connection& c) -> ruvia::task<void> {
        entered.notify();
        try {
            (void)co_await c.read();
        } catch (const std::system_error&) {
        }
        retired = true;
    }});
    co_await start_and_adopt(*server, acceptor.local_endpoint().port(), accepted.release(), entered);
    auto shut = server->shutdown();
    server.reset();
    co_await std::move(shut);
    EXPECT_TRUE(retired && worker.accepting());
}

ruvia::task<void> run_loop_retirement_joins_adopted(ruvia::worker_attachment* att, asio::ip::tcp::acceptor* acceptor, asio::ip::tcp::socket* accepted, bool* cancelled, bool* token_stopped) {
    const auto loop = att->worker();
    const auto worker = loop;
    bool cb_retired = false;
    ruvia::worker_signal entered(worker);
    auto guard = std::make_unique<callback_retirement>(worker, *token_stopped, cb_retired);
    ruvia::http_server server(loop, {.connection_ = [g = std::move(guard), &entered, cancelled, token_stopped](ruvia::server_connection& c) -> ruvia::task<void> {
        entered.notify();
        try {
            (void)co_await c.read();
        } catch (const std::system_error&) {
            *cancelled = true;
        }
        *token_stopped = c.stop_token().stop_requested();
    }});
    co_await start_and_adopt(server, acceptor->local_endpoint().port(), accepted->release(), entered);
    att->request_stop();
    co_await server.shutdown();
    EXPECT_TRUE(server.stats().active_connections_ == 0U && cb_retired);
}

ruvia::task<void> run_prepared_batch_transactions(asio::io_context& io, const ruvia::worker_ref& loop, const ruvia::worker_ref& worker) {
    ruvia::test::tcp_port_reservation p1(io), p2(io);
    unsigned calls = 0;
    bool published = false;
    ruvia::http_server server(loop, {.request_stream_ = [&](ruvia::request_stream& s) -> ruvia::task<void> {
        EXPECT_TRUE(published);
        ++calls;
        co_await answer(s);
    }});
    co_await server.start();
    const std::array configs{
        ruvia::listen_config{.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = p1.endpoint().port(), .dispatch_ = ruvia::http_dispatch::request_stream}},
        ruvia::listen_config{.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = p2.endpoint().port(), .dispatch_ = ruvia::http_dispatch::request_stream}},
    };
    co_await (co_await server.prepare_listeners(configs)).cancel();
    auto prepared = co_await server.prepare_listeners(configs);
    std::array<asio::ip::tcp::socket, 2> peers{asio::ip::tcp::socket(io), asio::ip::tcp::socket(io)};
    const std::array eps{p1.endpoint(), p2.endpoint()};
    for (std::size_t i = 0; i != 2; ++i) {
        peers[i].connect(eps[i]);
        asio::write(peers[i], asio::buffer(std::string_view("GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")));
    }
    (void)co_await ruvia::sleep_for(worker, 1ms);
    EXPECT_EQ(calls, 0U);
    published = true;
    co_await std::move(prepared).activate();
    for (auto& peer : peers) {
        std::array<char, 512> buf{};
        const auto rd = co_await ruvia::async_asio<std::size_t>([&](auto h) {
            asio::async_read(peer, asio::buffer(buf), asio::transfer_at_least(16), std::move(h));
        });
        EXPECT_TRUE(!rd.code() && std::string_view(buf.data(), rd.value()).find(" 200 ") != std::string_view::npos);
    }
    EXPECT_EQ(calls, 2U);
    for (const auto& ep : eps) {
        co_await server.remove_listener({.address_ = "127.0.0.1", .port_ = ep.port()}, {.close_connections_ = true});
    }
    auto pending = co_await server.prepare_listeners(configs);
    co_await server.shutdown();
    EXPECT_TRUE(co_await throws_as<std::logic_error>(std::move(pending).activate()));
}

ruvia::task<void> run_ipv6_only_validation(const ruvia::worker_ref& loop, asio::ip::tcp::acceptor* released, std::uint16_t port) {
    ruvia::http_server server(loop, {.request_stream_ = &answer});
    co_await server.start();
    const std::array ipv4{ruvia::listen_config{.address_ = "127.0.0.1", .ipv6_only_ = true, .service_ = ruvia::http_service{.port_ = port, .dispatch_ = ruvia::http_dispatch::request_stream}}};
    EXPECT_TRUE(co_await throws_as<std::invalid_argument>([&] {
        return server.prepare_listeners(ipv4);
    }));
    released->listen();
    std::array inh{ruvia::listen_config{.address_ = "::1", .ipv6_only_ = true, .service_ = ruvia::http_service{.port_ = port, .dispatch_ = ruvia::http_dispatch::request_stream}}};
    inh.front().inherited_sockets_.emplace().http_.push_back(released->release());
    co_await (co_await server.prepare_listeners(inh)).activate();
    const std::string origin = "http://[::1]:" + std::to_string(port);
    ruvia::http_client client(loop, {.base_url_ = origin});
    co_await check_response(client, ruvia::http_protocol_version::http11);
    co_await client.shutdown();
    co_await server.shutdown();
}

#if defined(RUVIA_ENABLE_HTTP3)
ruvia::task<void> run_ipv6_only_quic(asio::io_context& io, const ruvia::worker_ref& loop, asio::ip::udp::socket* sock, asio::ip::udp::endpoint ep) {
    ruvia::test::tls_identity id("localhost");
    ruvia::http_server server(loop, {.request_stream_ = &answer});
    co_await server.start();
    std::array quic{ruvia::listen_config{.address_ = "::", .ipv6_only_ = true, .service_ = ruvia::https_service{.port_ = ep.port(), .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.identity_ = {.source_ = ruvia::tls_identity_files{.certificate_chain_file_ = id.ca_file_, .private_key_file_ = id.private_key_file()}}}}}, .dispatch_ = ruvia::http_dispatch::request_stream, .transport_ = ruvia::http3_service{.port_ = ep.port()}}}};
    quic.front().inherited_sockets_.emplace().http3_.push_back(sock->release());
    EXPECT_TRUE(co_await throws_as<std::invalid_argument>([&] {
        return server.prepare_listeners(quic);
    }));
    asio::ip::udp::socket replacement(io);
    replacement.open(asio::ip::udp::v6());
    replacement.bind(ep);
    co_await server.shutdown();
}
#endif

ruvia::task<void> run_utf8_target_policy(asio::io_context& io, const ruvia::worker_ref& loop) {
    constexpr std::string_view utf8_target = "/\xE6\x96\x87\xE6\xA1\xA3/[v1]?k=\xE5\x80\xBC|2", redir_src = "/\xE8\xB7\xB3\xE8\xBD\xAC/[0]", redir_dst = "/\xE7\x9B\xAE\xE6\xA0\x87/[v2]?ok=1";
    EXPECT_THROW((void)ruvia::http_server(loop, {}, {.request_target_policy_ = static_cast<ruvia::http_request_target_policy>(99)}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::http_client(loop, {.base_url_ = "http://127.0.0.1:80", .request_target_policy_ = static_cast<ruvia::http_request_target_policy>(99)}), std::invalid_argument);
    co_await with_h1_server(
        io,
        loop,
        {.request_stream_ = [&](ruvia::request_stream& s) -> ruvia::task<void> {
        if (s.request().target() == redir_src) {
            s.response().set(ruvia::response::redirect({.location_ = redir_dst}));
        } else {
            s.response().set(ruvia::response::text(std::string(s.request().target())));
        }
        co_return;
    }},
        {.request_target_policy_ = ruvia::http_request_target_policy::proxy_preserve_utf8}, [&](ruvia::http_client& strict_c, asio::ip::tcp::endpoint ep, ruvia::http_server&) -> ruvia::task<void> {
        EXPECT_THROW((void)strict_c.executor().get(utf8_target), std::invalid_argument);
        const std::string origin = "http://127.0.0.1:" + std::to_string(ep.port());
        for (const auto proto : {
                 ruvia::http_client_versions{.http2_ = false},
#if defined(RUVIA_ENABLE_HTTP2)
                 ruvia::http_client_versions{.http1_ = false, .http2_ = true},
#endif
             }) {
            ruvia::http_client cli(loop, {.base_url_ = origin, .versions_ = proto, .request_target_policy_ = ruvia::http_request_target_policy::proxy_preserve_utf8});
            std::exception_ptr inner;
            try {
                auto r1 = unwrap_client(co_await cli.executor().get(utf8_target).send());
                EXPECT_TRUE(r1.status() == ruvia::http_status::ok && co_await read_response_text(r1) == utf8_target);
                if (proto.http2_) {
                    EXPECT_EQ(r1.protocol_version(), ruvia::http_protocol_version::http2);
                }
                auto rr = unwrap_client(co_await cli.executor().get(redir_src).redirects(2).send());
                EXPECT_EQ(rr.status(), ruvia::http_status::ok);
                EXPECT_EQ(co_await read_response_text(rr), "/%E7%9B%AE%E6%A0%87/%5Bv2%5D?ok=1");
            } catch (...) {
                inner = std::current_exception();
            }
            co_await cli.shutdown();
            if (inner) {
                std::rethrow_exception(inner);
            }
        }
    });
}

ruvia::task<void> run_worker_only_blocking_cancellation(asio::io_context& io, const ruvia::worker_ref& loop, const ruvia::worker_ref& worker) {
    ruvia::test::tcp_port_reservation port(io);
    ruvia::worker_signal entered(worker), req_cancelled(worker), finished(worker), shut_entered(worker), shut_cancelled(worker);
    std::binary_semaphore rel_disc{0}, rel_shut{0};
    std::atomic<int> disc_result{0};
    std::atomic<bool> worker_clear{false}, shut_saw_stop{false};

    ruvia::router routes(worker);
    struct disconnect_probe final {
        const ruvia::worker_ref& worker_;
        ruvia::worker_signal& entered_;
        ruvia::worker_signal& cancelled_;
        ruvia::worker_signal& finished_;
        std::binary_semaphore& release_;
        std::atomic<int>& result_;
        std::atomic<bool>& worker_clear_;
    };
    class disconnect_controller final {
    public:
        static void routes(ruvia::routes& r) {
            r.get("/ctx-disconnect", &disconnect_controller::disconnect);
        }

    private:
        ruvia::task<void> disconnect(ruvia::stream_context& c) {
            const auto& probe = c.state().get<disconnect_probe>();
            EXPECT_THROW((void)c.run_blocking([] {
                return 1;
            }, static_cast<ruvia::blocking_cancellation>(99)),
                std::invalid_argument);
            ruvia::stop_source user;
            auto pending = c.run_blocking_joined([] {}, {.stop_token_ = user.token()});
            user.request_stop();
            EXPECT_EQ((co_await std::move(pending)).status(), ruvia::blocking_status::cancelled);
            EXPECT_FALSE(c.stop_token().stop_requested());
            (void)co_await c.response().stream().commit();
            const auto cb = c.stop_token().register_callback([&]() noexcept {
                if (probe.worker_.is_current()) {
                    probe.cancelled_.notify();
                } else {
                    (void)probe.worker_.post([&cancelled = probe.cancelled_] {
                        cancelled.notify();
                    });
                }
            });
            auto res = co_await c.run_blocking_joined([&] {
                (void)probe.worker_.post([&entry = probe.entered_] {
                    entry.notify();
                });
                probe.release_.acquire();
                return 77;
            }, ruvia::blocking_cancellation::worker_only);
            probe.worker_clear_.store(!c.worker_stop_token().stop_requested(), std::memory_order_release);
            if (res.status() == ruvia::blocking_status::completed) {
                probe.result_.store(std::move(res).take_value(), std::memory_order_release);
            }
            probe.finished_.notify();
        }
    };
    routes.use(ruvia::test::provide_state{disconnect_probe{worker, entered, req_cancelled, finished, rel_disc, disc_result, worker_clear}}).controller<disconnect_controller>();
    routes.freeze();

    ruvia::http_server server(loop, {.request_stream_ = [&](ruvia::request_stream& s) -> ruvia::task<void> {
        if (s.request().path() == "/ctx-disconnect") {
            co_await routes.dispatch(s);
        } else if (s.request().path() == "/worker-stop") {
            ruvia::stop_source user;
            const auto res = co_await s.run_blocking([&] {
                (void)worker.post([&] {
                    shut_entered.notify();
                });
                rel_shut.acquire();
                return 99;
            }, ruvia::blocking_cancellation::worker_only, {.stop_token_ = user.token()});
            shut_saw_stop.store(s.worker_stop_token().stop_requested() && !user.stop_requested() && res.status() == ruvia::blocking_status::cancelled, std::memory_order_release);
            shut_cancelled.notify();
        } else {
            s.response().set(ruvia::response::text("ok"));
        }
    }});
    server.append_listener(plain_cfg(port.endpoint().port()));
    struct release_guard final {
        std::binary_semaphore& sem_;
        bool released_{false};
        void release() {
            if (!std::exchange(released_, true)) {
                sem_.release();
            }
        }
        ~release_guard() {
            release();
        }
    } g_disc{rel_disc}, g_shut{rel_shut};
    std::exception_ptr err;
    try {
        co_await server.start();
        {
            asio::ip::tcp::socket peer(io);
            co_await async_send_raw(peer, port.endpoint(), "GET /ctx-disconnect HTTP/1.1\r\nHost: localhost\r\n\r\n");
            co_await entered.wait();
            std::error_code ec;
            peer.close(ec);
            co_await req_cancelled.wait();
            g_disc.release();
            co_await finished.wait();
            EXPECT_TRUE(worker_clear.load(std::memory_order_acquire) && disc_result.load(std::memory_order_acquire) == 77);
        }
        {
            asio::ip::tcp::socket peer(io);
            co_await async_send_raw(peer, port.endpoint(), "GET /worker-stop HTTP/1.1\r\nHost: localhost\r\n\r\n");
            co_await shut_entered.wait();
            co_await server.shutdown();
            co_await shut_cancelled.wait();
            EXPECT_TRUE(shut_saw_stop.load(std::memory_order_acquire));
            g_shut.release();
        }
    } catch (...) {
        err = std::current_exception();
    }
    co_await server.shutdown();
    if (err) {
        std::rethrow_exception(err);
    }
}

TEST(Ruvia, independent_servers_share_an_external_loop_without_routes_or_shared_shutdown) {
    run_with_prep<&run_shared_external_loop>();
}
TEST(Ruvia, independent_server_adopts_connected_sockets_for_raw_and_http_services) {
    run_io_loop<&run_adopt_raw_and_http>();
}
TEST(Ruvia, independent_server_staging_runtime_addition_and_trusted_proxies) {
    run_with_prep<&run_staging_runtime_addition_and_trusted_proxies>();
}
TEST(Ruvia, raw_connection_abort_rejects_an_already_queued_prefix_read) {
    ruvia::test::run_on_loop([](asio::io_context& io, const ruvia::worker_ref& loop, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        asio::ip::tcp::acceptor acceptor(io, {asio::ip::address_v4::loopback(), 0});
        asio::ip::tcp::socket peer(io);
        peer.connect(acceptor.local_endpoint());
        auto accepted = acceptor.accept();
        const auto port = acceptor.local_endpoint().port();
        ruvia::worker_signal done(worker);
        std::error_code result;
        ruvia::http_server server(loop, {.connection_ = [&done, &result](ruvia::server_connection& connection) -> ruvia::task<void> {
            ruvia::task_group reads(connection.worker());
            reads.spawn([](ruvia::server_connection& stream, std::error_code& error) -> ruvia::task<void> {
                try {
                    (void)co_await stream.read();
                } catch (const std::system_error& failure) {
                    error = failure.code();
                }
            }(connection, result));
            connection.abort();
            co_await reads.join();
            done.notify();
        }});
        co_await server.add_connection_service(raw_cfg(port));
        co_await server.start();
        co_await server.adopt({.address_ = "127.0.0.1", .port_ = port}, accepted.release(), {.prefix_ = ruvia::as_bytes(std::string_view("queued"))});
        co_await done.wait();
        co_await server.shutdown();
        EXPECT_EQ(result, std::errc::operation_canceled);
    });
}
TEST(Ruvia, independent_server_shutdown_releases_callbacks_and_cold_shutdown_joins_after_destroy) {
    run_io_worker<&run_shutdown_unstarted_and_cold_destroy>();
}
TEST(Ruvia, independent_server_prepared_batch_cancel_and_shutdown_are_owning_transactions) {
    run_io_worker<&run_prepared_batch_transactions>();
}
TEST(Ruvia, independent_http_server_and_client_honor_proxy_preserve_utf8_target_policy) {
    run_io_loop<&run_utf8_target_policy>();
}
TEST(Ruvia, blocking_cancellation_worker_only_ignores_request_disconnect_and_observes_worker_stop) {
    ruvia::blocking_pool pool({.thread_count_ = 2, .queue_capacity_ = 16});
    run_io_worker<&run_worker_only_blocking_cancellation>(&pool);
    pool.request_stop();
    pool.join();
}

TEST(Ruvia, independent_server_loop_retirement_joins_pending_adopted_connection) {
    asio::io_context io;
    auto att = ruvia::worker_attachment(io);
    asio::ip::tcp::acceptor acceptor(io, {asio::ip::address_v4::loopback(), 0});
    asio::ip::tcp::socket peer(io);
    peer.connect(acceptor.local_endpoint());
    auto accepted = acceptor.accept();
    bool cancelled = false, token_stopped = false;
    auto root = att.worker().submit(run_loop_retirement_joins_adopted(&att, &acceptor, &accepted, &cancelled, &token_stopped)).take_value();
    att.run();
    std::move(root).take_value();
    EXPECT_TRUE(cancelled && token_stopped && !att.valid());
}

TEST(Ruvia, independent_server_discarded_cold_addition_and_rejected_handoff_socket_ownership) {
    asio::io_context io;
    auto att = ruvia::worker_attachment(io);
    {
        asio::ip::tcp::acceptor inherited(io, {asio::ip::address_v4::loopback(), 0});
        const auto ep = inherited.local_endpoint();
        ruvia::http_server server(att.worker(), {.request_stream_ = &answer});
        {
            auto discarded = server.add_listener({.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = ep.port(), .dispatch_ = ruvia::http_dispatch::request_stream}, .inherited_sockets_ = ruvia::listener_sockets{.http_ = {inherited.release()}}});
            EXPECT_EQ(try_bind_v4(io, ep), asio::error::address_in_use);
        }
        EXPECT_FALSE(try_bind_v4(io, ep));
        auto done = att.worker().submit(server.shutdown()).take_value();
        att.request_stop();
        att.run();
        std::move(done).take_value();
    }
    asio::io_context io2;
    auto att2 = ruvia::worker_attachment(io2);
    asio::ip::tcp::acceptor acc(io2, {asio::ip::address_v4::loopback(), 0});
    const auto ep = acc.local_endpoint();
    ruvia::listen_config inh{.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = ep.port(), .dispatch_ = ruvia::http_dispatch::request_stream}, .inherited_sockets_ = ruvia::listener_sockets{.http_ = {acc.release()}}};
    ruvia::http_server server(att2.worker(), {.request_stream_ = &answer});
    server.append_listener(inh);
    EXPECT_THROW((void)server.add_connection_service(inh), std::invalid_argument);
    EXPECT_EQ(try_bind_v4(io2, ep), asio::error::address_in_use);
    server.clear_listeners();
    EXPECT_FALSE(try_bind_v4(io2, ep));
}

TEST(Ruvia, independent_server_ipv6_only_rejects_ipv4_and_mismatched_inherited_socket) {
    asio::io_context io;
    asio::ip::tcp::acceptor inherited(io);
    std::error_code ec;
    inherited.open(asio::ip::tcp::v6(), ec);
    if (ec == asio::error::address_family_not_supported) {
        GTEST_SKIP() << "IPv6 is unavailable";
    }
    ASSERT_FALSE(ec);
    inherited.set_option(asio::ip::v6_only(true));
    inherited.bind({asio::ip::address_v6::loopback(), 0});
    inherited.listen();
    const auto port = inherited.local_endpoint().port();
    {
        auto att = ruvia::worker_attachment(io);
        ruvia::http_server server(att.worker(), {.request_stream_ = &answer});
        std::array mismatched{ruvia::listen_config{.address_ = "::1", .ipv6_only_ = false, .service_ = ruvia::http_service{.port_ = port, .dispatch_ = ruvia::http_dispatch::request_stream}}};
        mismatched.front().inherited_sockets_.emplace().http_.push_back(inherited.release());
        EXPECT_THROW((void)server.prepare_listeners(mismatched), std::invalid_argument);
    }
    asio::ip::tcp::acceptor released(io);
    released.open(asio::ip::tcp::v6());
    released.set_option(asio::ip::v6_only(true));
    released.bind({asio::ip::address_v6::loopback(), port});
    ruvia::test::run_on_loop([&released, port](asio::io_context&, const ruvia::worker_ref& loop, const ruvia::worker_ref&) {
        return run_ipv6_only_validation(loop, &released, port);
    });
}

#if defined(RUVIA_ENABLE_HTTP3)
TEST(Ruvia, independent_server_ipv6_only_validates_inherited_quic_socket_before_loading_tls) {
    asio::io_context io;
    asio::ip::udp::socket sock(io);
    std::error_code ec;
    sock.open(asio::ip::udp::v6(), ec);
    if (ec == asio::error::address_family_not_supported) {
        GTEST_SKIP() << "IPv6 is unavailable";
    }
    ASSERT_FALSE(ec);
    sock.set_option(asio::ip::v6_only(false));
    sock.bind({asio::ip::address_v6::any(), 0});
    const auto ep = sock.local_endpoint();
    ruvia::test::run_on_loop([&sock, ep](asio::io_context& loop_io, const ruvia::worker_ref& loop, const ruvia::worker_ref&) {
        return run_ipv6_only_quic(loop_io, loop, &sock, ep);
    });
}
#endif

}  // namespace standalone_server_test

namespace request_stream_files_test {
using namespace std::chrono_literals;
namespace fs = std::filesystem;
using request_stream_test::read_response_text;
using request_stream_test::throws_as;
using ruvia::http_client_test::unwrap_client;

template <typename root_t>
concept accepts_static_root = requires(ruvia::request_stream& s, root_t&& r) { s.response().static_file(std::forward<root_t>(r), ruvia::static_file_response_options{}); };
template <typename root_t>
concept accepts_default_static_root = requires(ruvia::request_stream& s, root_t&& r) { s.response().static_file(std::forward<root_t>(r)); };
template <typename host_t>
concept allows_rvalue_worker_only = requires(host_t&& h) { std::move(h).run_blocking([] {
                                                               return 1;
                                                           }, ruvia::blocking_cancellation::worker_only); } || requires(host_t&& h) { std::move(h).run_blocking_joined([] {
                                                                                                                                                                       return 1;
                                                                                                                                                                   }, ruvia::blocking_cancellation::worker_only); };
static_assert(accepts_static_root<ruvia::static_root_snapshot&> && accepts_static_root<const ruvia::static_root_snapshot&> && !accepts_static_root<ruvia::static_root_snapshot> && !accepts_static_root<const ruvia::static_root_snapshot> && !accepts_default_static_root<ruvia::static_root_snapshot&> && !accepts_default_static_root<const ruvia::static_root_snapshot&>);
static_assert(!allows_rvalue_worker_only<ruvia::context> && !allows_rvalue_worker_only<ruvia::request_stream>);

void write_file(const fs::path& path, std::string_view bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.exceptions(std::ios::badbit | std::ios::failbit);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

std::string representation() {
    std::string bytes(100 * 1024 + 17, '\0');
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        bytes[i] = static_cast<char>('a' + i % 23);
    }
    return bytes;
}

template <typename check_t>
void with_server(ruvia::request_stream_callback cb, check_t check) {
    ruvia::blocking_pool pool({.thread_count_ = 2, .queue_capacity_ = 16});
    ruvia::test::run_on_loop([cb = std::move(cb), check = std::move(check)](asio::io_context& io, const ruvia::worker_ref& loop, const ruvia::worker_ref&) mutable {
        return request_stream_test::with_h1_server(io, loop, {.request_stream_ = std::move(cb)}, {}, [check = std::move(check), &io](ruvia::http_client& client, asio::ip::tcp::endpoint ep, ruvia::http_server& server) mutable {
            return check(io, ep, client, server);
        });
    }, {.blocking_pool_ = &pool});
    pool.request_stop();
    pool.join();
    EXPECT_TRUE(pool.stats().queued_ == 0U && pool.stats().running_ == 0U);
}

ruvia::task<void> expect_file_responses(ruvia::http_client& client, std::string_view bytes, std::string_view target) {
    auto full = unwrap_client(co_await client.executor().get(target).send());
    const std::string etag(full.header("etag").value_or(""));
    EXPECT_TRUE(full.status() == ruvia::http_status::ok && full.header("content-type") == "application/octet-stream" && full.header("content-length") == std::to_string(bytes.size()) && full.header("x-file") == "retained" && full.header("set-cookie") == "file=retained; Path=/" && !etag.empty() && co_await read_response_text(full) == bytes);

    auto unchanged = unwrap_client(co_await client.executor().get(target).set_header("if-none-match", etag).send());
    auto partial = unwrap_client(co_await client.executor().get(target).set_header("range", "bytes=7-19").send());
    auto multi = unwrap_client(co_await client.executor().get(target).set_header("range", "bytes=3-8,90000-90009").send());
    const auto parts = unwrap_client(co_await multi.bytes());
    EXPECT_TRUE(unchanged.status() == ruvia::http_status::not_modified && !unchanged.header("content-type").has_value() && unwrap_client(co_await unchanged.bytes()).empty() && partial.status() == ruvia::http_status::partial_content && partial.header("content-range") == "bytes 7-19/" + std::to_string(bytes.size()) && co_await read_response_text(partial) == bytes.substr(7, 13) && multi.status() == ruvia::http_status::partial_content && multi.header("content-type").value_or("").starts_with("multipart/byteranges; boundary=") && parts.text().find(bytes.substr(3, 6)) != std::string_view::npos && parts.text().find(bytes.substr(90000, 10)) != std::string_view::npos);
}

const std::array<ruvia::http_header_view, 2> metadata_headers{{{"x-file", "retained"}, {"set-cookie", "file=retained; Path=/"}}};

ruvia::task<void> run_awaited_sends(asio::io_context& io, const ruvia::worker_ref& loop) {
    const ruvia::test::scoped_temp_directory dir("ruvia-awaited-send");
    const auto bytes = representation();
    const auto path = dir.path() / "body.bin";
    const auto empty = dir.path() / "empty.bin";
    write_file(path, bytes);
    write_file(empty, {});
    std::optional<ruvia::response_send_result> sent;
    std::optional<ruvia::task<ruvia::response_send_result>> stale;
    std::optional<ruvia::response_send_progress> logged;
    bool done = false;

    (void)co_await request_stream_test::with_multi_proto_server(
        io, loop,
        {.request_stream_ = [&bytes, &dir, &empty, &path, &sent, &stale, &done](ruvia::request_stream& stream) -> ruvia::task<void> {
        const auto target = stream.request().path();
        stream.response().overrides().header("x-send", "final");
        if (target == "/segments") {
            ruvia::response_body_sequence body;
            auto snapshot = std::make_shared<const std::string>("<" + bytes + ">");
            body.append_shared(snapshot, 0, 1);
            body.append(std::string(bytes));
            // More adjacent ranges than one transport gather can accept.
            for (std::size_t i = 0; i < 32; ++i) {
                body.append_shared(snapshot, 1 + i, 1);
            }
            body.append_shared(std::move(snapshot), 33, bytes.size() - 31);
            sent = co_await stream.response().send(ruvia::response::body(std::move(body)));
        } else if (target == "/sequence") {
            ruvia::response_body_sequence body;
            body.append("prefix:");
            auto cache = std::make_shared<const std::string>("(" + bytes + ")");
            body.append(ruvia::shared_bytes(cache, 1, bytes.size()));
            body.append_external(ruvia::detail::make_response_file_external_body(path.native(), {bytes.size(), 7, 90000}, ruvia::http_response_file_identity::unchecked()));
            body.append(std::string(":"));
            body.append_external(ruvia::detail::make_response_file_external_body(empty.native(), {}, ruvia::http_response_file_identity::unchecked()));
            body.append_external(ruvia::detail::make_response_file_external_body(path.native(), {bytes.size(), 3, 5}, ruvia::http_response_file_identity::unchecked()));
            body.append("!");
            body.append_external(ruvia::detail::make_response_file_external_body(empty.native(), {}, ruvia::http_response_file_identity::unchecked()));
            auto sending = stream.response().send(ruvia::response::body(std::move(body)));
            cache.reset();
            sent = co_await std::move(sending);
        } else if (target == "/invalid-empty") {
            ruvia::response_body_sequence body;
            body.append_external(ruvia::detail::make_response_file_external_body(empty.native(), {}, ruvia::http_response_file_identity::unchecked()));
            body.append_external(ruvia::detail::make_response_file_external_body((dir.path() / "absent").native(), {}, ruvia::http_response_file_identity::unchecked()));
            EXPECT_TRUE(co_await throws_as<ruvia::http_protocol_error>(stream.response().send(ruvia::response::body(std::move(body)))));
            const auto failed = stream.response().send_progress();
            EXPECT_TRUE(failed.state_ == ruvia::response_send_state::failed && failed.body_bytes_ == 0 && !failed.first_body_micros_);
            sent = co_await stream.response().send(ruvia::response::text("recovered"));
        } else if (target == "/batch") {
            const std::array headers{ruvia::http_header_view{"content-length", "31"}};
            auto writer = co_await stream.response().stream({.headers_ = headers}).commit();
            std::vector<ruvia::outbound_bytes> chunks;
            auto cache = std::make_shared<const std::string>("[ab]");
            chunks.emplace_back(ruvia::shared_bytes(cache, 1, 2));
            chunks.emplace_back();
            for (int i = 0; i < 20; ++i) {
                chunks.emplace_back("x");
            }
            chunks.emplace_back(std::string("Z"));
            auto batch = writer->writev(std::move(chunks));
            cache.reset();
            co_await std::move(batch);
            const auto capacity = co_await writer->wait_writable();
            EXPECT_TRUE(capacity > 0 && capacity <= 8);
            ruvia::http_io_buffer buffer;
            buffer.append("discard1234");
            buffer.consume(7);
            const auto reserved = buffer.capacity();
            buffer = co_await writer->write_reusable(std::move(buffer));
            EXPECT_TRUE(buffer.empty() && buffer.capacity() == reserved);
            buffer.append("tail");
            (void)co_await writer->write_reusable(std::move(buffer));
            EXPECT_EQ(co_await writer->wait_writable(), 0U);
            co_await std::move(*writer).finish();
        } else if (target == "/shared" || target == "/write" || target == "/buffered") {
            auto cache = std::make_shared<const std::string>("[" + bytes + bytes + bytes + "]");
            const auto length = cache->size() - 2;
            if (target == "/buffered") {
                stream.response().set(ruvia::response::body(ruvia::shared_bytes(std::move(cache), 1, length)));
                done = true;
                co_return;
            }
            if (target == "/write") {
                auto writer = co_await stream.response().stream().commit();
                auto writing = writer->write(ruvia::shared_bytes(cache, 1, length));
                cache.reset();
                co_await std::move(writing);
                co_await std::move(*writer).finish();
            } else {
                auto sending = stream.response().send(ruvia::response::body(ruvia::shared_bytes(cache, 1, length)));
                cache.reset();
                sent = co_await std::move(sending);
            }
        } else if (target == "/owned") {
            ruvia::stop_source stopped;
            stopped.request_stop();
            EXPECT_TRUE(co_await request_stream_test::fails_with_errc(stream.response().send_file({.path_ = path}, {}, {.stop_token_ = stopped.token()}), std::errc::operation_canceled));
            EXPECT_TRUE(co_await request_stream_test::fails_with_errc(stream.response().send_file({.path_ = path}, {}, {.timeout_ = ruvia::operation_timeout(std::chrono::steady_clock::now())}), std::errc::timed_out));
            stale.emplace(stream.response().send_file({.path_ = path}));
            sent = co_await stream.response().send(ruvia::response::text(std::string("still open"), {.status_ = ruvia::http_status::created}));
        } else {
            auto source = target == "/missing" ? dir.path() / "absent" : target == "/empty" ? empty
                                                                                            : path;
            std::string type = "application/octet-stream";
            auto sending = stream.response().send_file({.path_ = source, .content_type_ = type}, {.headers_ = metadata_headers});
            source.clear();
            type.clear();
            if (target == "/missing") {
                ruvia::router routes(stream.worker());
                routes.freeze();
                auto send = [&sent, &sending]() -> ruvia::task<void> {
                    sent = co_await std::move(sending);
                };
                ruvia::task_group writes(stream.worker());
                writes.spawn(send());
                EXPECT_EQ(stream.response().send_progress().state_, ruvia::response_send_state::preparing);
                EXPECT_TRUE(co_await throws_as<std::logic_error>(routes.dispatch(stream)));
                co_await writes.join();
            } else {
                sent = co_await std::move(sending);
            }
        }
        const auto progress = stream.response().send_progress();
        EXPECT_EQ(progress.state_, ruvia::response_send_state::completed);
        EXPECT_EQ(progress.first_body_micros_.has_value(), progress.body_bytes_ != 0);
        if (target == "/write") {
            EXPECT_FALSE(progress.expected_body_bytes_);
            EXPECT_EQ(progress.body_bytes_, 3 * bytes.size());
        } else {
            const auto length = sent ? sent->body_bytes_ : 31U;
            EXPECT_TRUE(progress.expected_body_bytes_ == length && progress.body_bytes_ == length);
        }
        EXPECT_THROW(stream.response().set(ruvia::response::text("too late")), std::logic_error);
        done = true;
    },
            .access_ = [&logged](const ruvia::access_log_record& record) noexcept {
        logged = record.send_progress();
    }},
        true, 5s, [&](ruvia::http_server&, std::uint16_t, ruvia::http_client& client, const request_stream_test::client_target& tgt) -> ruvia::task<void> {
        SCOPED_TRACE(tgt.label_);
        enum class delivery {
            awaited,
            buffered,
            streamed,
        };
        const auto receive = [&](ruvia::http_client_response& response, ruvia::http_status_code expected, delivery mode = delivery::awaited) -> ruvia::task<std::string> {
            auto body = co_await read_response_text(response);
            EXPECT_TRUE(co_await request_stream_test::await_condition(client.worker(), [&] {
                return done && logged.has_value();
            }));
            EXPECT_TRUE(response.protocol_version() == tgt.version_ && response.status() == expected && response.header("x-send") == "final");
            EXPECT_TRUE(logged && logged->state_ == ruvia::response_send_state::completed && logged->body_bytes_ == body.size());
            if (mode == delivery::awaited) {
                EXPECT_TRUE(sent && sent->status_ == expected && sent->body_bytes_ == body.size());
            } else if (mode == delivery::buffered) {
                EXPECT_TRUE(logged && logged->expected_body_bytes_ == body.size());
            }
            logged.reset();
            sent.reset();
            done = false;
            co_return body;
        };
        auto full = unwrap_client(co_await client.executor().get("/file").send());
        const std::string etag(full.header("etag").value_or(""));
        EXPECT_TRUE(!etag.empty() && full.header("x-file") == "retained" && full.header("content-type") == "application/octet-stream");
        EXPECT_EQ(co_await receive(full, ruvia::http_status::ok), bytes);
        auto head = unwrap_client(co_await client.executor().head("/file").send());
        EXPECT_EQ(head.header("content-length"), std::to_string(bytes.size()));
        EXPECT_TRUE((co_await receive(head, ruvia::http_status::ok)).empty());
        auto unchanged = unwrap_client(co_await client.executor().get("/file").set_header("if-none-match", etag).send());
        EXPECT_TRUE((co_await receive(unchanged, ruvia::http_status::not_modified)).empty());
        auto range = unwrap_client(co_await client.executor().get("/file").set_header("range", "bytes=7-90006").send());
        EXPECT_EQ(co_await receive(range, ruvia::http_status::partial_content), bytes.substr(7, 90000));
        auto multi = unwrap_client(co_await client.executor().get("/file").set_header("range", "bytes=0-2,90000-90009").send());
        const auto parts = co_await receive(multi, ruvia::http_status::partial_content);
        const auto first = parts.find("\r\n\r\n" + bytes.substr(0, 3) + "\r\n");
        const auto second = parts.find("\r\n\r\n" + bytes.substr(90000, 10) + "\r\n");
        EXPECT_TRUE(multi.header("content-type").value_or("").starts_with("multipart/byteranges; boundary=") && first < second && second != std::string::npos && parts.ends_with("--\r\n"));
        auto zero = unwrap_client(co_await client.executor().get("/empty").send());
        EXPECT_TRUE((co_await receive(zero, ruvia::http_status::ok)).empty());
        auto missing = unwrap_client(co_await client.executor().get("/missing").send());
        EXPECT_NE((co_await receive(missing, ruvia::http_status::not_found)).find("not_found"), std::string::npos);
        auto shared = unwrap_client(co_await client.executor().get("/shared").send());
        EXPECT_EQ(co_await receive(shared, ruvia::http_status::ok), bytes + bytes + bytes);
        auto buffered = unwrap_client(co_await client.executor().get("/buffered").send());
        EXPECT_EQ(co_await receive(buffered, ruvia::http_status::ok, delivery::buffered), bytes + bytes + bytes);
        auto segments = unwrap_client(co_await client.executor().get("/segments").send());
        EXPECT_EQ(segments.header("content-length"), std::to_string(2 * bytes.size() + 2));
        EXPECT_EQ(co_await receive(segments, ruvia::http_status::ok), "<" + bytes + bytes + ">");
        auto sequence = unwrap_client(co_await client.executor().get("/sequence").send());
        EXPECT_EQ(co_await receive(sequence, ruvia::http_status::ok), "prefix:" + bytes + bytes.substr(7, 90000) + ":" + bytes.substr(3, 5) + "!");
        auto invalid = unwrap_client(co_await client.executor().get("/invalid-empty").send());
        EXPECT_EQ(co_await receive(invalid, ruvia::http_status::ok), "recovered");
        auto batch = unwrap_client(co_await client.executor().get("/batch").send());
        EXPECT_EQ(co_await receive(batch, ruvia::http_status::ok, delivery::streamed), "ab" + std::string(20, 'x') + "Z1234tail");
        auto chunks = unwrap_client(co_await client.executor().get("/write").send());
        EXPECT_EQ(co_await receive(chunks, ruvia::http_status::ok, delivery::streamed), bytes + bytes + bytes);
        auto owned = unwrap_client(co_await client.executor().get("/owned").send());
        EXPECT_EQ(co_await receive(owned, ruvia::http_status::created), "still open");
    });
    EXPECT_TRUE(stale && co_await throws_as<std::logic_error>(std::move(*stale)));
}

TEST(Ruvia, awaited_sends_report_final_content_and_retain_inputs_across_protocols) {
    request_stream_test::run_with_prep<&run_awaited_sends>();
}

TEST(Ruvia, independent_request_stream_file_static_root_revalidation_and_open_reuse) {
    const ruvia::test::scoped_temp_directory dir("ruvia-request-stream-files");
    const auto path = dir.path() / "file.bin", repl = dir.path() / "replacement.bin", chg = dir.path() / "changed.bin";
    const auto bytes = representation();
    write_file(path, bytes);
    write_file(repl, std::string(bytes.size(), 'z'));
    write_file(chg, bytes);
#ifndef _WIN32
    const auto open_p = dir.path() / "opened" / "file.bin";
    fs::create_directory(open_p.parent_path());
    write_file(open_p, bytes);
#endif
    ruvia::static_root_snapshot root(dir.path(), {.default_content_type_ = "application/octet-stream", .file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::all}});
    with_server([&](ruvia::request_stream& s) -> ruvia::task<void> {
        const ruvia::response_options meta{.headers_ = metadata_headers};
        const auto t = s.request().path();
        if (t == "/file") {
            auto p = path;
            std::string type = "application/octet-stream";
            auto pending = s.response().file({.path_ = p, .content_type_ = type}, meta);
            p = dir.path() / "missing";
            type = "invalid/later";
            s.response().set(co_await std::move(pending));
        } else if (t == "/static" || t == "/deny" || t == "/unindexed") {
            std::string rel = t == "/deny" ? "../file.bin" : (t == "/unindexed" ? "later.bin" : "file.bin");
            auto pending = s.response().static_file(root, {.relative_path_ = rel}, meta);
            rel = "missing.bin";
            s.response().set(co_await std::move(pending));
#ifndef _WIN32
        } else if (t == "/open-reuse") {
            auto resp = co_await s.response().file({.path_ = open_p});
            EXPECT_TRUE(resp.has_fixed_representation());
            (co_await s.run_blocking([open_p, bytes] {
                fs::rename(open_p.parent_path(), fs::path(open_p.parent_path()).concat(".moved"));
                fs::create_directory(open_p.parent_path());
                write_file(open_p, std::string(bytes.size(), 'Z'));
            })).take_value();
            s.response().set(std::move(resp));
#endif
        } else {
            auto resp = co_await s.response().static_file(root, {.relative_path_ = "changed.bin"});
            (co_await s.run_blocking([chg, sz = bytes.size()] {
                write_file(chg, std::string(sz + 1, 'Z'));
            })).take_value();
            s.response().set(std::move(resp));
        }
    }, [&](asio::io_context&, asio::ip::tcp::endpoint, ruvia::http_client& client, ruvia::http_server&) -> ruvia::task<void> {
        co_await expect_file_responses(client, bytes, "/file");
        co_await expect_file_responses(client, bytes, "/static");
        write_file(dir.path() / "later.bin", "not indexed");
        auto deny = unwrap_client(co_await client.executor().get("/deny").send());
        auto unidx = unwrap_client(co_await client.executor().get("/unindexed").send());
        EXPECT_TRUE(deny.status() == ruvia::http_status::forbidden && unidx.status() == ruvia::http_status::not_found);
        (void)unwrap_client(co_await deny.bytes());
        (void)unwrap_client(co_await unidx.bytes());
        fs::rename(path, dir.path() / "original.bin");
        fs::rename(repl, path);
        auto rep_r = unwrap_client(co_await client.executor().get("/static").send());
        auto chg_r = unwrap_client(co_await client.executor().get("/changed").set_header("range", "bytes=0-9,90000-90009").send());
        const auto chg_body = co_await read_response_text(chg_r);
        EXPECT_TRUE(rep_r.status() == ruvia::http_status::internal_server_error && chg_r.status() == ruvia::http_status::internal_server_error && !chg_r.header("content-range").has_value() && chg_body.find("\"code\":\"file_read_failed\"") != std::string::npos);
        (void)unwrap_client(co_await rep_r.bytes());
#ifndef _WIN32
        auto open_r = unwrap_client(co_await client.executor().get("/open-reuse").set_header("range", "bytes=7-19").send());
        EXPECT_TRUE(open_r.status() == ruvia::http_status::partial_content && co_await read_response_text(open_r) == std::string_view(bytes).substr(7, 13));
#endif
    });
}

#ifndef _WIN32
int releases{};
void release_counted_file(ruvia::http_response_file_descriptor::native_type native) noexcept {
    ++releases;
    ::close(static_cast<int>(native));
}
ruvia::http_response counted_file(const fs::path& path) {
    const auto native = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (native < 0) {
        throw std::runtime_error("cannot open counted response file");
    }
    ruvia::http_response resp;
    resp.external_body(ruvia::detail::make_response_file_external_body(path.native(), ruvia::http_file_slice{.size_ = 4, .offset_ = 0, .length_ = 4}, ruvia::http_response_file_identity::unchecked(), ruvia::http_response_file_descriptor(static_cast<std::uintptr_t>(native), &release_counted_file)));
    return resp;
}
#endif

TEST(Ruvia, independent_request_stream_response_forms_exclusivity_cold_retirement_and_fd_release) {
    const ruvia::test::scoped_temp_directory dir("ruvia-request-stream-cold");
    const auto path = dir.path() / "cold.bin";
    write_file(path, "cold");
    ruvia::static_root_snapshot root(dir.path(), {.file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::all}});
    std::array<std::optional<ruvia::task<ruvia::http_response>>, 2> files;
    std::optional<ruvia::task<ruvia::http_tunnel_accept_result>> tunnel;
    std::optional<ruvia::task<ruvia::websocket_accept_result>> ws;
    std::optional<ruvia::response_stream_head> expired_head;
    std::optional<ruvia::response_stream_writer> expired_writer;
    std::optional<ruvia::task<void>> expired_write;
    std::optional<ruvia::task<std::optional<ruvia::sse_writer>>> expired_commit;
#ifndef _WIN32
    releases = 0;
    std::optional<ruvia::worker_signal> selected;
#endif

    with_server([&](ruvia::request_stream& s) -> ruvia::task<void> {
        const auto t = s.request().path();
        if (t == "/cold") {
            files[0].emplace(s.response().file({.path_ = path}));
            files[1].emplace(s.response().static_file(root, {.relative_path_ = "cold.bin"}));
            tunnel.emplace(s.accept_tunnel());
            ws.emplace(s.accept_websocket());
            expired_head.emplace(s.response().stream());
            expired_commit.emplace(s.response().stream_sse().commit());
            s.response().set(ruvia::response::text("no cold operation started"));
            co_return;
        }
        if (t == "/stream-first") {
            auto writer = co_await s.response().stream().commit();
            if (!writer) {
                co_return;
            }
            EXPECT_THROW(s.response().set(ruvia::http_response{}), std::logic_error);
            co_await writer->write(std::string_view("streamed"));
            expired_write.emplace(writer->write("never sent"));
            expired_writer.emplace(std::move(*writer));
            co_return;
        }
#ifndef _WIN32
        if (t == "/fd-error" || t == "/fd-cancel") {
            s.response().set(counted_file(path));
            if (t == "/fd-error") {
                throw ruvia::http_protocol_error(ruvia::http_status::conflict, ruvia::static_text{"conflict"}, "release file");
            }
            selected->notify();
            EXPECT_EQ(co_await ruvia::sleep_for(s.worker(), 10s, s.stop_token()), ruvia::sleep_status::cancelled);
            co_return;
        }
#endif
        ruvia::http_response resp;
        resp.status(ruvia::http_status::conflict);
        resp.header("x-selected", "retained");
        resp.body("buffered");
        s.response().set(std::move(resp));
        if (t == "/failure") {
            throw ruvia::http_protocol_error(ruvia::http_status::forbidden, ruvia::static_text{"forbidden"}, "replace selected response");
        }
        bool refused = false;
        if (t == "/end") {
            refused = co_await throws_as<std::logic_error>([&] {
                return s.response().stream().finish();
            });
        } else if (t == "/commit") {
            refused = co_await throws_as<std::logic_error>([&] {
                return s.response().stream().commit();
            });
        } else if (t == "/tunnel") {
            refused = co_await throws_as<std::logic_error>([&] {
                return s.accept_tunnel();
            });
        } else if (t == "/websocket") {
            refused = co_await throws_as<std::logic_error>([&] {
                return s.accept_websocket();
            });
        } else {
            EXPECT_THROW(s.response().set(ruvia::http_response{}), std::logic_error);
            EXPECT_TRUE(co_await throws_as<std::logic_error>([&] {
                return s.response().send(ruvia::response::error(ruvia::http_status::bad_request));
            }));
            refused = true;
        }
        EXPECT_TRUE(refused);
    }, [&](asio::io_context& io, asio::ip::tcp::endpoint ep, ruvia::http_client& client, ruvia::http_server& server) -> ruvia::task<void> {
        for (const auto t : {"/commit", "/end", "/twice", "/tunnel", "/websocket"}) {
            auto req = client.executor().get(t);
            if (std::string_view(t) == "/tunnel" || std::string_view(t) == "/websocket") {
                req.set_header("connection", "Upgrade").set_header("upgrade", std::string_view(t) == "/websocket" ? "websocket" : "test").set_header("sec-websocket-key", "dGhlIHNhbXBsZSBub25jZQ==").set_header("sec-websocket-version", "13");
            }
            auto r = unwrap_client(co_await std::move(req).send());
            EXPECT_TRUE(r.status() == ruvia::http_status::conflict && r.header("x-selected") == "retained" && co_await read_response_text(r) == "buffered");
        }
        auto fail = unwrap_client(co_await client.executor().get("/failure").send());
        EXPECT_TRUE(fail.status() == ruvia::http_status::forbidden && !fail.header("x-selected").has_value());
        (void)unwrap_client(co_await fail.bytes());
        auto streamed = unwrap_client(co_await client.executor().get("/stream-first").send());
        auto cold = unwrap_client(co_await client.executor().get("/cold").send());
        EXPECT_TRUE(streamed.status() == ruvia::http_status::ok && co_await read_response_text(streamed) == "streamed" && co_await read_response_text(cold) == "no cold operation started");
        EXPECT_THROW((void)std::move(*expired_head).commit(), std::logic_error);
        EXPECT_TRUE(expired_writer->aborted());
        EXPECT_THROW((void)expired_writer->write("late"), std::logic_error);
        EXPECT_TRUE(co_await throws_as<std::logic_error>(std::move(*expired_write)));
        EXPECT_TRUE(co_await throws_as<std::logic_error>(std::move(*expired_commit)));
        for (auto& f : files) {
            EXPECT_TRUE(co_await throws_as<std::logic_error>(std::move(*f)));
            f.reset();
        }
        EXPECT_TRUE(co_await throws_as<std::logic_error>(std::move(*tunnel)) && co_await throws_as<std::logic_error>(std::move(*ws)));
        tunnel.reset();
        ws.reset();
#ifndef _WIN32
        selected.emplace(server.worker());
        auto r = unwrap_client(co_await client.executor().get("/fd-error").send());
        EXPECT_EQ(r.status(), ruvia::http_status::conflict);
        (void)unwrap_client(co_await r.bytes());
        EXPECT_EQ(releases, 1);
        asio::ip::tcp::socket peer(io);
        co_await standalone_server_test::async_send_raw(peer, ep, "GET /fd-cancel HTTP/1.1\r\nHost: localhost\r\n\r\n");
        co_await selected->wait();
        EXPECT_EQ(releases, 1);
        co_await server.shutdown();
        EXPECT_EQ(releases, 2);
        selected.reset();
#else
        (void)io;
        (void)ep;
        (void)server;
#endif
    });
}

}  // namespace request_stream_files_test
