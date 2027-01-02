#include <algorithm>
#include <cerrno>
#include <concepts>
#include <mutex>
#include <semaphore>
#include <utility>

#include "request_stream_fixture.h"
#include "ruvia/connection_info.h"
#include "ruvia/request_stream.h"
#include "ruvia/server_connection.h"
#include "ruvia/stop_token.h"
#include "ruvia/streaming.h"
#include "ruvia/worker_ref.h"
#include "transport/asio_ip_endpoint.h"
#if defined(RUVIA_ENABLE_HTTP3)
#include "http3_test_client.h"
#endif

namespace connection_lifecycle_test {
using namespace std::chrono_literals;
using namespace request_stream_test;

template <typename T>
concept endpoint_snapshot_source = !std::is_base_of_v<ruvia::connection_endpoints, T> && !std::is_constructible_v<ruvia::connection_endpoints, const T&> && !std::is_convertible_v<const T&, const ruvia::connection_endpoints&> && !std::is_convertible_v<T*, ruvia::connection_endpoints*> && requires(const T& d) {
    { d.endpoint_snapshot() } noexcept -> std::same_as<ruvia::connection_endpoints>;
};
static_assert(endpoint_snapshot_source<ruvia::connection_info> && endpoint_snapshot_source<ruvia::connection_event> && endpoint_snapshot_source<ruvia::tls_client_hello_record> && endpoint_snapshot_source<ruvia::server_connection>);

ruvia::listen_config secure(ruvia::borrowed_text address, std::uint16_t tcp, const ruvia::test::tls_identity& id, std::uint16_t udp = 0) {
    return tls_listener_cfg(address, tcp, udp, id);
}

template <typename fn_t>
void expect_errc(fn_t&& fn, std::errc expected) {
    try {
        fn();
        ADD_FAILURE() << "expected system_error";
    } catch (const std::system_error& e) {
        EXPECT_EQ(e.code(), expected);
    }
}

struct tracked_payload final {
    std::atomic<unsigned>& destroyed_;
    explicit tracked_payload(std::atomic<unsigned>& d) :
        destroyed_(d) {}
    ~tracked_payload() {
        ++destroyed_;
    }
};

ruvia::task<void> count_unexpected(std::atomic<unsigned>& count) {
    ++count;
    co_return;
}
ruvia::task<void> start_single_raw(ruvia::http_server& host, std::uint16_t port) {
    host.append_listener(raw_cfg(port));
    co_await host.start();
}

#if defined(RUVIA_ENABLE_HTTP2) || defined(RUVIA_ENABLE_HTTP3)
ruvia::http_server_callbacks make_abort_wait_callbacks(std::uint16_t port, std::counting_semaphore<>& entered, std::counting_semaphore<>& left, std::atomic<unsigned>& opens, std::atomic<unsigned>& closes, std::atomic<unsigned>& failures) {
    return {
        .request_stream_ = [port, &entered, &left](ruvia::request_stream& s) -> ruvia::task<void> {
        EXPECT_EQ(s.transport().connection().local().port(), port);
        if (s.request().path() == "/abort") {
            s.transport().abort();
            co_return;
        }
        entered.release();
        try {
            (void)co_await s.body().stream().read_text();
        } catch (const std::system_error&) {
        }
        left.release();
    },
        .connection_failure_ = [&failures](const ruvia::connection_failure_record&) noexcept {
        ++failures;
    },
        .connection_open_ = [&opens](const ruvia::connection_event&) -> std::shared_ptr<void> {
        ++opens;
        return {};
    },
        .connection_close_ = [&closes](const ruvia::connection_event&, const std::shared_ptr<void>&, const ruvia::connection_close_info&) noexcept {
        ++closes;
    },
    };
}
#endif

TEST(Ruvia, connection_admission_rejects_before_tcp_tls_or_quic_handshake) {
    asio::io_context io;
    ruvia::test::tcp_port_reservation plain(io), tls(io);
    const ruvia::test::tls_identity identity("localhost", "DNS:localhost,IP:127.0.0.1");
    std::atomic<unsigned> admissions{}, quic_admissions{}, opens{}, closes{}, hellos{}, handlers{};
    std::uint16_t udp_port{};
#if defined(RUVIA_ENABLE_HTTP3)
    ruvia::test::udp_port_reservation udp(io);
    udp_port = udp.endpoint().port();
#endif
    {
        group_host server(
            2,
            [&](const ruvia::worker_ref&) {
            return ruvia::http_server_callbacks{
                .request_stream_ = [&](ruvia::request_stream&) {
                return count_unexpected(handlers);
            },
                .connection_ = [&](ruvia::server_connection&) {
                return count_unexpected(handlers);
            },
                .tls_client_hello_ = [&](const ruvia::tls_client_hello_record&) noexcept {
                ++hellos;
            },
                .connection_admission_ = [&](const ruvia::connection_event& ev) noexcept {
                EXPECT_TRUE(ev.connection_id() != 0u && ev.local().address() == *ruvia::ip_address::try_parse("127.0.0.1") && ev.remote().address() == *ruvia::ip_address::try_parse("127.0.0.1") && ev.remote().port() != 0);
                ++admissions;
                quic_admissions += ev.quic();
                return false;
            },
                .connection_open_ = [&](const ruvia::connection_event&) -> std::shared_ptr<void> {
                ++opens;
                return {};
            },
                .connection_close_ = [&](const ruvia::connection_event&, const std::shared_ptr<void>&, const ruvia::connection_close_info&) noexcept {
                ++closes;
            },
            };
        },
            {raw_cfg(plain.endpoint().port()), secure("127.0.0.1", tls.endpoint().port(), identity, udp_port)});
        asio::ip::tcp::socket peer(io);
        peer.connect(plain.endpoint());
        EXPECT_TRUE(peer_closed(peer));
        auto tls_ctx = make_tls_client_ctx();
        asio::error_code ec;
        (void)dial_tls_client(io, tls_ctx, tls.endpoint(), nullptr, {}, &ec);
        EXPECT_TRUE(ec);
#if defined(RUVIA_ENABLE_HTTP3)
        EXPECT_THROW((ruvia::test::http3_test_client({asio::ip::address_v4::loopback(), udp_port}, identity.ca_file_, "localhost", 300ms)), std::runtime_error);
        EXPECT_GT(quic_admissions.load(), 0u);
#endif
    }
    EXPECT_TRUE(admissions.load() >= 2u && opens.load() + closes.load() + hellos.load() + handlers.load() == 0u);
}

TEST(Ruvia, connection_callbacks_can_stop_the_host_before_session_start) {
    worker_pool_fixture rt(1);
    asio::io_context io;
    asio::ip::tcp::acceptor acceptor(io, {asio::ip::address_v4::loopback(), 0});
    const auto endpoint = acceptor.local_endpoint();
    for (const bool stop_at_open : {false, true}) {
        unsigned admissions{}, opens{}, closes{};
        std::atomic<unsigned> handlers{};
        ruvia::http_server_callbacks callbacks;
        ruvia::http_server* owner{};
        callbacks.connection_ = [&handlers](ruvia::server_connection&) {
            return count_unexpected(handlers);
        };
        callbacks.connection_admission_ = [&owner, &admissions, stop_at_open](const ruvia::connection_event&) noexcept {
            ++admissions;
            if (!stop_at_open) {
                owner->request_stop();
            }
            return true;
        };
        callbacks.connection_open_ = [&owner, &opens, stop_at_open](const ruvia::connection_event&) -> std::shared_ptr<void> {
            ++opens;
            if (stop_at_open) {
                owner->request_stop();
            }
            return {};
        };
        callbacks.connection_close_ = [&closes](const ruvia::connection_event&, const std::shared_ptr<void>&, const ruvia::connection_close_info& info) noexcept {
            ++closes;
            EXPECT_EQ(info.reason_, ruvia::connection_close_reason::cancelled);
        };
        ruvia::http_server server(rt.primary(), std::move(callbacks));
        owner = &server;
        rt.call0(server.add_connection_service(raw_cfg(endpoint.port())));
        rt.call0(server.start());
        asio::ip::tcp::socket peer(io);
        peer.connect(endpoint);
        rt.call0(server.adopt({.address_ = "127.0.0.1", .port_ = endpoint.port()}, acceptor.accept().release()));
        rt.call0(server.shutdown());
        EXPECT_TRUE(peer_closed(peer));
        EXPECT_EQ(admissions, 1U);
        EXPECT_EQ(opens, stop_at_open ? 1U : 0U);
        EXPECT_EQ(closes, opens);
        EXPECT_EQ(handlers.load(), 0U);
    }
}

TEST(Ruvia, retired_connection_id_cannot_close_a_new_host_on_the_same_worker) {
    worker_pool_fixture rt(1);
    asio::io_context io;
    asio::ip::tcp::acceptor acceptor(io, {asio::ip::address_v4::loopback(), 0});
    const auto endpoint = acceptor.local_endpoint();
    std::uint64_t retired{};
    for (unsigned run = 0; run != 2; ++run) {
        asio::ip::tcp::socket peer(io);
        peer.connect(endpoint);
        std::uint64_t id{};
        std::binary_semaphore entered{0};
        ruvia::http_server server(rt.primary(), {.connection_ = [&id, &entered](ruvia::server_connection& connection) -> ruvia::task<void> {
            id = connection.connection_id();
            entered.release();
            (void)co_await connection.read();
        }});
        rt.call0(server.add_connection_service(raw_cfg(endpoint.port())));
        rt.call0(server.start());
        rt.call0(server.adopt({.address_ = "127.0.0.1", .port_ = endpoint.port()}, acceptor.accept().release()));
        ASSERT_TRUE(entered.try_acquire_for(5s));
        EXPECT_NE(id, 0U);
        if (run != 0) {
            EXPECT_NE(id, retired);
            EXPECT_FALSE(rt.call0(server.close_connection(retired)));
        }
        EXPECT_TRUE(rt.call0(server.close_connection(id)));
        EXPECT_TRUE(peer_closed(peer));
        rt.call0(server.shutdown());
        retired = id;
    }
}

TEST(Ruvia, connection_registry_closes_adopted_and_accepted_ids_and_retains_owned_state) {
    worker_pool_fixture rt;
    asio::io_context io;
    ruvia::test::tcp_port_reservation listening(io);
    asio::ip::tcp::acceptor adoptor(io, {asio::ip::address_v4::loopback(), 0});
    std::atomic<unsigned> destroyed{}, open_count{}, close_count{}, failures{};
    std::atomic<std::uint64_t> active_id{};
    std::counting_semaphore<> entered{0}, ended{0};
    std::shared_ptr<void> retained;
    std::atomic<bool> throw_open{};
    ruvia::http_server_group server(rt.loops_, [&](const ruvia::worker_ref&) {
        return ruvia::http_server_callbacks{
            .connection_ = [&](ruvia::server_connection& c) -> ruvia::task<void> {
            EXPECT_TRUE(c.local().address().to_string() == "127.0.0.1" && c.local().port() != 0 && c.connection_state() != nullptr);
            retained = c.connection_state();
            active_id = c.connection_id();
            entered.release();
            try {
                (void)co_await c.read();
            } catch (const std::system_error&) {
            }
        },
            .connection_failure_ = [&](const ruvia::connection_failure_record&) noexcept {
            ++failures;
        },
            .connection_open_ = [&](const ruvia::connection_event&) -> std::shared_ptr<void> {
            ++open_count;
            if (throw_open.load()) {
                throw std::runtime_error("open factory failed");
            }
            return std::make_shared<tracked_payload>(destroyed);
        },
            .connection_close_ = [&](const ruvia::connection_event& ev, const std::shared_ptr<void>& st, const ruvia::connection_close_info& info) noexcept {
            EXPECT_TRUE(ev.connection_id() != 0u && (st == nullptr) == throw_open.load());
            if (throw_open.load()) {
                EXPECT_EQ(info.reason_, ruvia::connection_close_reason::handler_error);
            }
            ++close_count;
            ended.release();
        },
        };
    });
    server.append_listener(raw_cfg(listening.endpoint().port()));
    rt.call0(server.add_connection_service(rt.w0(), raw_cfg(adoptor.local_endpoint().port())));
    rt.call0(server.start(rt.w0()));

    std::uint64_t prev{};
    for (std::size_t idx = 0; idx != server.worker_count() + 1; ++idx) {
        asio::ip::tcp::socket peer(io);
        if (idx == server.worker_count()) {
            peer.connect(listening.endpoint());
        } else {
            peer.connect(adoptor.local_endpoint());
            rt.call0(server.adopt(rt.w0(), idx, {.address_ = "127.0.0.1", .port_ = adoptor.local_endpoint().port()}, adoptor.accept().release()));
        }
        ASSERT_TRUE(entered.try_acquire_for(5s));
        const auto id = active_id.load();
        EXPECT_TRUE(id != prev && !rt.call0(server.close_connection(rt.w0(), prev)) && rt.call0(server.close_connection(rt.w0(), id)) && peer_closed(peer));
        ASSERT_TRUE(ended.try_acquire_for(5s));
        EXPECT_TRUE(!rt.call0(server.close_connection(rt.w0(), id)) && retained != nullptr);
        prev = id;
        retained.reset();
    }
    throw_open = true;
    asio::ip::tcp::socket failed(io);
    failed.connect(listening.endpoint());
    EXPECT_TRUE(peer_closed(failed) && ended.try_acquire_for(5s));
    rt.call0(server.shutdown(rt.w0()));
    EXPECT_TRUE(open_count.load() == close_count.load() && destroyed.load() == server.worker_count() + 1 && failures.load() == 1u);
}

TEST(Ruvia, connection_wait_can_leave_a_pending_listener_transaction_without_disturbing_it) {
    worker_pool_fixture rt;
    worker_pool_fixture caller(1, 1);
    asio::io_context io;
    ruvia::test::tcp_port_reservation serving(io), extra(io);
    const ruvia::listener_endpoint ep{.address_ = "127.0.0.1", .port_ = serving.endpoint().port()};
    std::binary_semaphore entered{0};
    ruvia::http_server_group server(rt.loops_, [&entered](const ruvia::worker_ref&) {
        return ruvia::http_server_callbacks{.connection_ = [&entered](ruvia::server_connection& connection) -> ruvia::task<void> {
            entered.release();
            (void)co_await connection.read();
        }};
    });
    server.append_listener(raw_cfg(serving.endpoint().port()));
    rt.call0(server.start(rt.w0()));
    EXPECT_THROW(rt.call0(server.shutdown(caller.w0())), std::logic_error);
    EXPECT_THROW(rt.call0(server.wait_connections_closed({}, ep)), std::logic_error);
    asio::ip::tcp::socket peer(io);
    peer.connect(serving.endpoint());
    ASSERT_TRUE(entered.try_acquire_for(5s));

    auto held = rt.call0(server.prepare_listeners(rt.w0(), std::array{raw_cfg(extra.endpoint().port())}));
    ruvia::stop_source cancel;
    auto cancelled = caller.submit0(server.wait_connections_closed(caller.w0(), ep, {.stop_token_ = cancel.token()}));
    auto stopped = caller.submit0(server.wait_connections_closed(caller.w0(), ep));
    auto remove = caller.submit0(server.remove_listener(caller.w0(), ep));
    // The last submission's timer also witnesses that the preceding controls
    // have reached the same worker while the prepared batch still owns admission.
    auto expired = caller.submit0(server.wait_connections_closed(caller.w0(), ep, {.timeout_ = 50ms}));
    EXPECT_TRUE(expired.wait_for(2s));
    EXPECT_FALSE(cancelled.ready() || stopped.ready() || remove.ready());
    cancel.request_stop();
    EXPECT_TRUE(cancelled.wait_for(2s));
    caller.pool_.request_stop();
    EXPECT_TRUE(stopped.wait_for(2s) && remove.wait_for(2s));
    EXPECT_EQ(server.stats().active_connections_, 1U);
    rt.call0(std::move(held).activate());

    expect_errc([&] {
        std::move(expired).take_value();
    }, std::errc::timed_out);
    for (auto* interrupted : {&cancelled, &stopped}) {
        expect_errc([interrupted] {
            std::move(*interrupted).take_value();
        }, std::errc::operation_canceled);
    }
    EXPECT_THROW(std::move(remove).take_value(), std::logic_error);
    rt.call0(server.remove_listener(rt.w0(), {.address_ = "127.0.0.1", .port_ = extra.endpoint().port()}));
    peer.close();
    rt.call0(server.wait_connections_closed(rt.w0(), ep, {.timeout_ = 2s}));
    rt.call0(server.remove_listener(rt.w0(), ep));
    rt.call0(server.shutdown(rt.w0()));
}

TEST(Ruvia, connection_wait_requires_all_workers_to_be_idle_together) {
    worker_pool_fixture rt;
    asio::io_context io;
    asio::ip::tcp::acceptor acceptor(io, {asio::ip::address_v4::loopback(), 0});
    const auto addr = acceptor.local_endpoint();
    const ruvia::listener_endpoint ep{.address_ = "127.0.0.1", .port_ = addr.port()};
    std::counting_semaphore<> entered{0};
    ruvia::http_server_group server(rt.loops_, [&entered](const ruvia::worker_ref&) {
        return ruvia::http_server_callbacks{.connection_ = [&entered](ruvia::server_connection& c) -> ruvia::task<void> {
            entered.release();
            (void)co_await c.read();
        }};
    });
    rt.call0(server.add_connection_service(rt.w0(), raw_cfg(addr.port())));
    rt.call0(server.start(rt.w0()));
    const auto connect = [&](std::size_t w) {
        asio::ip::tcp::socket peer(io);
        peer.connect(addr);
        rt.call0(server.adopt(rt.w0(), w, ep, acceptor.accept().release()));
        return peer;
    };
    auto second = connect(1);
    ASSERT_TRUE(entered.try_acquire_for(5s));
    auto waiting = rt.submit0(server.wait_connections_closed(rt.w0(), ep, {.timeout_ = 5s}));
    auto first = connect(0);
    ASSERT_TRUE(entered.try_acquire_for(5s));
    second.shutdown(asio::ip::tcp::socket::shutdown_send);
    ASSERT_TRUE(peer_closed(second));
    ruvia::stop_source stop;
    auto cancelled = rt.submit0(server.wait_connections_closed(rt.w0(), ep, {.stop_token_ = stop.token()}));
    expect_errc([&] {
        rt.call0(server.wait_connections_closed(rt.w0(), ep, {.timeout_ = 50ms}));
    }, std::errc::timed_out);
    stop.request_stop();
    expect_errc([&] {
        std::move(cancelled).take_value();
    }, std::errc::operation_canceled);
    // No pending transaction: the external caller has passed the control
    // gate and is waiting on the live connection, not on another control.
    worker_pool_fixture external(1, 0);
    auto interrupted = external.submit0(server.wait_connections_closed(external.w0(), ep));
    external.sync_primary();
    EXPECT_FALSE(interrupted.ready());
    external.pool_.request_stop();
    EXPECT_TRUE(interrupted.wait_for(2s));
    EXPECT_TRUE(server.stats().active_connections_ == 1u && !waiting.ready());
    first.close();
    expect_errc([&] {
        std::move(interrupted).take_value();
    }, std::errc::operation_canceled);
    std::move(waiting).take_value();
    rt.call0(server.shutdown(rt.w0()));
}

TEST(Ruvia, connection_endpoint_snapshots_outlive_callbacks_and_single_owner_close_reenters) {
    worker_pool_fixture rt;
    asio::io_context io;
    {
        ruvia::test::tcp_port_reservation raw_p(io), stream_p(io);
        std::mutex m;
        std::vector<ruvia::connection_endpoints> opened, served;
        std::counting_semaphore<> handled{0};
        ruvia::http_server_group server(rt.loops_, [&](const ruvia::worker_ref&) {
            return ruvia::http_server_callbacks{
                .request_stream_ = [&](ruvia::request_stream& s) -> ruvia::task<void> {
                {
                    const std::scoped_lock lk(m);
                    served.push_back(s.transport().connection().endpoint_snapshot());
                }
                co_await s.response().stream().finish();
                handled.release();
            },
                .connection_ = [&](ruvia::server_connection& c) -> ruvia::task<void> {
                {
                    const std::scoped_lock lk(m);
                    served.push_back(c.endpoint_snapshot());
                }
                handled.release();
                co_return;
            },
                .connection_open_ = [&](const ruvia::connection_event& ev) -> std::shared_ptr<void> {
                const std::scoped_lock lk(m);
                opened.push_back(ev.endpoint_snapshot());
                return {};
            },
            };
        });
        server.append_listener(raw_cfg(raw_p.endpoint().port())).append_listener({.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = stream_p.endpoint().port(), .dispatch_ = ruvia::http_dispatch::request_stream}});
        rt.call0(server.start(rt.w0()));
        asio::ip::tcp::socket rp(io), sp(io);
        rp.connect(raw_p.endpoint());
        sp.connect(stream_p.endpoint());
        const std::array dst{ruvia::to_ip_endpoint(rp.remote_endpoint()), ruvia::to_ip_endpoint(sp.remote_endpoint())};
        const std::array src{ruvia::to_ip_endpoint(rp.local_endpoint()), ruvia::to_ip_endpoint(sp.local_endpoint())};
        asio::write(sp, asio::buffer(std::string_view("GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")));
        ASSERT_TRUE(handled.try_acquire_for(5s) && handled.try_acquire_for(5s));
        EXPECT_TRUE(peer_closed(rp) && peer_closed(sp));
        rt.call0(server.shutdown(rt.w0()));
        ASSERT_TRUE(served.size() == 2u && opened.size() == 2u);
        for (std::size_t i = 0; i < dst.size(); ++i) {
            const auto it = std::ranges::find(served, dst[i], &ruvia::connection_endpoints::local);
            ASSERT_NE(it, served.end());
            EXPECT_TRUE(it->connection_id() != 0u && it->remote() == src[i] && std::ranges::find(opened, *it) != opened.end());
        }
    }
    ruvia::test::tcp_port_reservation port(io);
    std::atomic<std::uint64_t> id{};
    std::binary_semaphore opened{0};
    std::counting_semaphore<> ended{0};
    ruvia::http_server* owner{};
    std::optional<ruvia::root_task<bool>> reentered;
    ruvia::http_server server(rt.primary(), {
                                                .connection_ = [&opened](ruvia::server_connection& c) -> ruvia::task<void> {
        EXPECT_NE(c.connection_state(), nullptr);
        opened.release();
        try {
            (void)co_await c.read();
        } catch (const std::system_error&) {
        }
    },
                                                .connection_open_ = [&id](const ruvia::connection_event& ev) -> std::shared_ptr<void> {
        id = ev.connection_id();
        return std::make_shared<ruvia::connection_endpoints>(ev.endpoint_snapshot());
    },
                                                .connection_close_ = [&](const ruvia::connection_event& ev, const std::shared_ptr<void>& st, const ruvia::connection_close_info&) noexcept {
        EXPECT_EQ(ev.endpoint_snapshot(), *std::static_pointer_cast<ruvia::connection_endpoints>(st));
        reentered.emplace(rt.submit0(owner->close_connection(ev.connection_id())));
        ended.release();
    },
                                            });
    owner = &server;
    rt.call0(start_single_raw(server, port.endpoint().port()));
    std::array<std::uint64_t, 37> ids{};
    std::vector<asio::ip::tcp::socket> peers;
    peers.reserve(ids.size());
    for (auto& active : ids) {
        peers.emplace_back(io).connect(port.endpoint());
        ASSERT_TRUE(opened.try_acquire_for(5s));
        active = id.load();
    }
    for (std::size_t i = 0; i < ids.size(); ++i) {
        const auto idx = i * 17 % ids.size();
        ASSERT_TRUE(rt.call0(server.close_connection(ids[idx])) && peer_closed(peers[idx]) && ended.try_acquire_for(5s) && reentered.has_value());
        EXPECT_FALSE(std::move(*reentered).take_value());
    }
    rt.call0(server.shutdown());
}

#if defined(RUVIA_ENABLE_HTTP3)
TEST(Ruvia, quic_wildcard_connections_report_destination_and_reply_from_that_address) {
    const ruvia::test::tls_identity identity("localhost", "DNS:localhost,IP:127.0.0.1,IP:127.0.0.2,IP:::1");
    for (const bool v6 : {false, true}) {
        worker_pool_fixture rt;
        asio::io_context io;
        const auto any = v6 ? asio::ip::address(asio::ip::address_v6::any()) : asio::ip::address(asio::ip::address_v4::any());
        asio::ip::udp::socket udp_pick(io, v6 ? asio::ip::udp::v6() : asio::ip::udp::v4());
        udp_pick.bind({any, 0});
        const auto udp_port = udp_pick.local_endpoint().port();
        udp_pick.close();
        asio::ip::tcp::acceptor tcp_pick(io, v6 ? asio::ip::tcp::v6() : asio::ip::tcp::v4());
        tcp_pick.bind({any, 0});
        const auto tcp_port = tcp_pick.local_endpoint().port();
        tcp_pick.close();

        std::atomic<unsigned> admitted{}, opened{}, closed_count{};
        ruvia::http_server_group server(rt.loops_, [&](const ruvia::worker_ref&) {
            return ruvia::http_server_callbacks{
                .request_stream_ = [udp_port](ruvia::request_stream& s) -> ruvia::task<void> {
                EXPECT_TRUE(s.transport().connection().local().port() == udp_port && *std::static_pointer_cast<int>(s.transport().connection_state()) == 7);
                if (auto writer = co_await s.response().stream().commit()) {
                    co_await writer->write(s.transport().connection().local().address().to_string());
                    co_await std::move(*writer).finish();
                }
            },
                .connection_admission_ = [udp_port, &admitted](const ruvia::connection_event& ev) noexcept {
                EXPECT_TRUE(ev.quic() && ev.local().address() != ruvia::ip_address{} && ev.local().port() == udp_port);
                ++admitted;
                return true;
            },
                .connection_open_ = [&opened](const ruvia::connection_event&) -> std::shared_ptr<void> {
                ++opened;
                return std::make_shared<int>(7);
            },
                .connection_close_ = [&closed_count](const ruvia::connection_event&, const std::shared_ptr<void>&, const ruvia::connection_close_info&) noexcept {
                ++closed_count;
            },
            };
        });
        server.append_listener(secure(v6 ? "::" : "0.0.0.0", tcp_port, identity, udp_port));
        rt.call0(server.start(rt.w0()));
        std::vector<std::string> dsts{v6 ? "::1" : "127.0.0.1"};
        if (!v6) {
            // Some hosts only route the assigned IPv4 loopback address.
            asio::ip::udp::socket probe(io, asio::ip::udp::v4());
            asio::error_code ec;
            probe.bind({asio::ip::make_address("127.0.0.2"), 0}, ec);
            if (!ec) {
                dsts.emplace_back("127.0.0.2");
            } else {
#if defined(_WIN32)
                ASSERT_EQ(ec.value(), WSAEADDRNOTAVAIL);
#else
                ASSERT_EQ(ec.value(), EADDRNOTAVAIL);
#endif
            }
        }
        for (const auto& dst : dsts) {
            ruvia::test::http3_test_client client({asio::ip::make_address(dst), udp_port}, identity.ca_file_, "localhost", 5s);
            EXPECT_EQ(client.request("GET", "/").body_, dst);
            client.migrate();
            EXPECT_EQ(client.request("GET", "/migrated").body_, dst);
            client.close();
        }
        rt.call0(server.shutdown(rt.w0()));
        EXPECT_TRUE(admitted.load() == dsts.size() && opened.load() == dsts.size() && closed_count.load() == opened.load());
    }
}
#endif

TEST(Ruvia, accepted_tls_handshake_failure_shutdown_and_cold_shutdown_close_once) {
    worker_pool_fixture rt;
    asio::io_context io;
    {
        ruvia::test::tcp_port_reservation port(io);
        const ruvia::test::tls_identity identity("localhost", "DNS:localhost");
        std::atomic<unsigned> opens{}, closes{};
        std::counting_semaphore<> opened{0}, ended{0};
        ruvia::http_server_group server(rt.loops_, [&](const ruvia::worker_ref&) {
            return ruvia::http_server_callbacks{
                .request_stream_ = [](ruvia::request_stream&) -> ruvia::task<void> {
                co_return;
            },
                .connection_open_ = [&](const ruvia::connection_event&) -> std::shared_ptr<void> {
                ++opens;
                opened.release();
                return {};
            },
                .connection_close_ = [&](const ruvia::connection_event&, const std::shared_ptr<void>& st, const ruvia::connection_close_info&) noexcept {
                EXPECT_EQ(st, nullptr);
                ++closes;
                ended.release();
            },
            };
        });
        server.append_listener(secure("127.0.0.1", port.endpoint().port(), identity));
        rt.call0(server.start(rt.w0()));
        asio::ip::tcp::socket bad(io), pending(io);
        bad.connect(port.endpoint());
        ASSERT_TRUE(opened.try_acquire_for(5s));
        asio::write(bad, asio::buffer(std::string_view("not a TLS record")));
        EXPECT_TRUE(peer_closed(bad) && ended.try_acquire_for(5s));
        pending.connect(port.endpoint());
        ASSERT_TRUE(opened.try_acquire_for(5s));
        rt.call0(server.shutdown(rt.w0()));
        EXPECT_TRUE(peer_closed(pending) && ended.try_acquire_for(5s) && opens.load() == 2u && closes.load() == 2u);
    }
    ruvia::test::tcp_port_reservation port(io);
    std::binary_semaphore entered{0};
    std::atomic<unsigned> opens{}, closes{}, destroyed{};
    auto server = std::make_unique<ruvia::http_server_group>(rt.loops_, [&](const ruvia::worker_ref&) {
        return ruvia::http_server_callbacks{
            .connection_ = [&](ruvia::server_connection& c) -> ruvia::task<void> {
            EXPECT_NE(c.connection_state(), nullptr);
            entered.release();
            try {
                (void)co_await c.read();
            } catch (const std::system_error&) {
            }
        },
            .connection_open_ = [&](const ruvia::connection_event&) -> std::shared_ptr<void> {
            ++opens;
            return std::make_shared<tracked_payload>(destroyed);
        },
            .connection_close_ = [&](const ruvia::connection_event&, const std::shared_ptr<void>& st, const ruvia::connection_close_info&) noexcept {
            EXPECT_NE(st, nullptr);
            ++closes;
        },
        };
    });
    server->append_listener(raw_cfg(port.endpoint().port()));
    rt.call0(server->start(rt.w0()));
    asio::ip::tcp::socket peer(io);
    peer.connect(port.endpoint());
    ASSERT_TRUE(entered.try_acquire_for(5s));
    auto shutdown = server->shutdown(rt.w0());
    server.reset();
    rt.call0(std::move(shutdown));
    EXPECT_TRUE(peer_closed(peer) && opens.load() == 1U && closes.load() == 1U && destroyed.load() == 1U && rt.w0().accepting());
}

#if defined(RUVIA_ENABLE_HTTP2) || defined(RUVIA_ENABLE_HTTP3)
TEST(Ruvia, request_stream_abort_connection_wakes_every_multiplexed_body_reader) {
    asio::io_context io;
#if defined(RUVIA_ENABLE_HTTP2)
    {
        ruvia::test::tcp_port_reservation port(io);
        std::counting_semaphore<> entered{0}, left{0};
        std::atomic<unsigned> opens{}, closes{}, failures{};
        {
            group_host server(
                2,
                [&](const ruvia::worker_ref&) {
                return make_abort_wait_callbacks(port.endpoint().port(), entered, left, opens, closes, failures);
            },
                {plain_cfg(port.endpoint().port())});
            asio::ip::tcp::socket peer(io);
            peer.connect(port.endpoint());
            std::string wire("PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n");
            ruvia::test::append_frame(wire, ruvia::http2_frame_type::settings, 0, 0, {});
            const std::string wait_hdr = std::string("\x83\x86\x04\x05", 4) + "/wait" + std::string("\x01\x09", 2) + "localhost";
            ruvia::test::append_frame(wire, ruvia::http2_frame_type::headers, 0x04, 1, wait_hdr);
            ruvia::test::append_frame(wire, ruvia::http2_frame_type::headers, 0x04, 3, wait_hdr);
            asio::write(peer, asio::buffer(wire));
            ASSERT_TRUE(entered.try_acquire_for(5s) && entered.try_acquire_for(5s));
            wire.clear();
            ruvia::test::append_frame(wire, ruvia::http2_frame_type::headers, 0x05, 5, std::string("\x82\x86\x04\x06", 4) + "/abort" + std::string("\x01\x09", 2) + "localhost");
            asio::write(peer, asio::buffer(wire));
            EXPECT_TRUE(peer_closed(peer) && left.try_acquire_for(5s) && left.try_acquire_for(5s));
        }
        EXPECT_TRUE(opens.load() == 1u && closes.load() == 1u && failures.load() == 0u);
    }
#endif
#if defined(RUVIA_ENABLE_HTTP3)
    {
        ruvia::test::tcp_port_reservation tcp(io);
        ruvia::test::udp_port_reservation udp(io);
        const auto udp_port = udp.endpoint().port();
        const ruvia::test::tls_identity identity("localhost", "DNS:localhost");
        std::counting_semaphore<> entered{0}, left{0};
        std::atomic<unsigned> opens{}, closes{}, failures{};
        {
            group_host server(
                2,
                [&](const ruvia::worker_ref&) {
                return make_abort_wait_callbacks(udp_port, entered, left, opens, closes, failures);
            },
                {secure("127.0.0.1", tcp.endpoint().port(), identity, udp_port)});
            ruvia::test::http3_test_client client({asio::ip::address_v4::loopback(), udp_port}, identity.ca_file_, "localhost", 5s);
            (void)client.start_streaming_request("POST", "/wait");
            (void)client.start_streaming_request("POST", "/wait");
            unsigned active{};
            ASSERT_TRUE(client.wait_until([&] {
                while (entered.try_acquire()) {
                    ++active;
                }
                return active == 2;
            }, 5s));
            (void)client.start_request("GET", "/abort");
            EXPECT_TRUE(client.wait_until([&] {
                return client.closed();
            }, 5s) &&
                left.try_acquire_for(5s) && left.try_acquire_for(5s));
        }
        EXPECT_TRUE(opens.load() == 1u && closes.load() == 1u && failures.load() == 0u);
    }
#endif
}
#endif

TEST(Ruvia, routed_hooks_connection_id_control_context_abort_and_virtual_local_are_real) {
    worker_pool_fixture rt;
    asio::io_context io;
    ruvia::test::tcp_port_reservation port(io);
    std::counting_semaphore<> opened{0}, ended{0};
    std::atomic<unsigned> admissions{}, opens{}, closes{};
    std::atomic<std::uint64_t> id{};
    ruvia::http_server_group server(rt.loops_, [&](const ruvia::worker_ref& worker) {
        auto r = std::make_shared<ruvia::router>(worker);
        class lifecycle_controller final {
        public:
            static void routes(ruvia::routes& r) {
                r.get("/lifecycle/info", &lifecycle_controller::info);
                r.get("/lifecycle/virtual", &lifecycle_controller::virtual_info);
                r.get("/lifecycle/abort", &lifecycle_controller::abort);
            }

        private:
            ruvia::task<ruvia::http_response> info(ruvia::buffered_context& c) {
                const auto st = std::static_pointer_cast<int>(c.transport().connection_state());
                co_return ruvia::response::text(c.transport().connection().local().address().to_string() + ":" + std::to_string(c.transport().connection().local().port().value()) + ":" + std::to_string(st ? *st : 0));
            }
            ruvia::task<ruvia::http_response> virtual_info(ruvia::buffered_context& c) {
                auto resp = co_await c.dispatch({.method_ = "GET", .target_ = "/lifecycle/info"});
                co_return ruvia::response::text(std::move(resp).take_body());
            }
            ruvia::task<ruvia::http_response> abort(ruvia::buffered_context& c) {
                c.transport().abort();
                co_return ruvia::response::text("must not reach the peer");
            }
        };
        r->controller<lifecycle_controller>();
        r->freeze();
        return ruvia::http_server_callbacks{
            .request_stream_ = [r = std::move(r)](ruvia::request_stream& s) {
            return r->dispatch(s);
        },
            .connection_admission_ = [&](const ruvia::connection_event&) noexcept {
            ++admissions;
            return true;
        },
            .connection_open_ = [&](const ruvia::connection_event& ev) -> std::shared_ptr<void> {
            id = ev.connection_id();
            ++opens;
            opened.release();
            return std::make_shared<int>(19);
        },
            .connection_close_ = [&](const ruvia::connection_event&, const std::shared_ptr<void>& st, const ruvia::connection_close_info&) noexcept {
            EXPECT_EQ(*std::static_pointer_cast<int>(st), 19);
            ++closes;
            ended.release();
        },
        };
    });
    server.append_listener({.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = port.endpoint().port(), .dispatch_ = ruvia::http_dispatch::request_stream}});
    rt.call0(server.start(rt.w0()));

    asio::ip::tcp::socket pending(io);
    pending.connect(port.endpoint());
    ASSERT_TRUE(opened.try_acquire_for(5s));
    EXPECT_TRUE(rt.call0(server.close_connection(rt.w0(), id.load())) && peer_closed(pending) && ended.try_acquire_for(5s) && !rt.call0(server.close_connection(rt.w0(), id.load())));

    for (const std::string_view path : {"/lifecycle/info", "/lifecycle/virtual", "/lifecycle/abort"}) {
        asio::ip::tcp::socket peer(io);
        peer.connect(port.endpoint());
        asio::write(peer, asio::buffer("GET " + std::string(path) + " HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"));
        asio::error_code ec;
        const auto resp = ruvia::test::read_to_end(peer, ec);
        EXPECT_TRUE(path == "/lifecycle/abort" ? resp.empty() : resp.find("127.0.0.1:" + std::to_string(port.endpoint().port()) + ":19") != std::string::npos);
        ASSERT_TRUE(opened.try_acquire_for(5s) && ended.try_acquire_for(5s));
    }
    rt.call0(server.shutdown(rt.w0()));
    EXPECT_TRUE(admissions.load() == 4u && opens.load() == closes.load());
}

TEST(Ruvia, request_stream_abort_connection_prevents_pipelining_and_preserves_callback_failures) {
    for (const bool fail : {false, true}) {
        SCOPED_TRACE(fail);
        asio::io_context io;
        ruvia::test::tcp_port_reservation port(io);
        std::atomic<unsigned> dispatched{}, closes{}, failures{};
        {
            group_host server(
                2,
                [&](const ruvia::worker_ref&) {
                return ruvia::http_server_callbacks{
                    .request_stream_ = [fail, p = port.endpoint().port(), &dispatched](ruvia::request_stream& s) -> ruvia::task<void> {
                    ++dispatched;
                    EXPECT_TRUE(s.transport().connection_state() == nullptr && s.transport().connection().local().address().to_string() == "127.0.0.1" && s.transport().connection().local().port() == p);
                    s.transport().abort();
                    if (fail) {
                        throw std::runtime_error("callback failed after abort");
                    }
                    co_return;
                },
                    .connection_failure_ = [&](const ruvia::connection_failure_record&) noexcept {
                    ++failures;
                },
                    .connection_close_ = [&](const ruvia::connection_event&, const std::shared_ptr<void>& st, const ruvia::connection_close_info&) noexcept {
                    EXPECT_EQ(st, nullptr);
                    ++closes;
                },
                };
            },
                {plain_cfg(port.endpoint().port())});
            asio::ip::tcp::socket peer(io);
            peer.connect(port.endpoint());
            asio::write(peer, asio::buffer(std::string_view("GET /abort HTTP/1.1\r\nHost: localhost\r\n\r\nGET /must-not-dispatch HTTP/1.1\r\nHost: localhost\r\n\r\n")));
            EXPECT_TRUE(peer_closed(peer));
        }
        EXPECT_TRUE(dispatched.load() == 1u && closes.load() == 1u && failures.load() == (fail ? 1u : 0u));
    }
}

}  // namespace connection_lifecycle_test
