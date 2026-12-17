#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <concepts>
#include <cstdint>
#include <memory>
#include <mutex>
#include <semaphore>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <asio/ip/tcp.hpp>
#include <asio/ip/udp.hpp>
#include <asio/ssl/context.hpp>
#include <asio/ssl/stream.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>

#include "http_server_fixture.h"
#include "ruvia/app.h"
#include "ruvia/asio_ip_endpoint.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/connection_info.h"
#include "ruvia/controller.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/http_server.h"
#include "ruvia/request_stream.h"
#include "ruvia/server_connection.h"
#include "ruvia/stop_token.h"
#include "ruvia/streaming.h"
#include "ruvia/task_group.h"
#if defined(RUVIA_ENABLE_HTTP3)
#include "http3_test_client.h"
#endif

namespace connection_lifecycle_test {
using namespace std::chrono_literals;

template <typename description_type>
concept endpoint_snapshot_source = !std::is_base_of_v<ruvia::connection_endpoints, description_type> &&
    !std::is_constructible_v<ruvia::connection_endpoints, const description_type&> &&
    !std::is_convertible_v<const description_type&, const ruvia::connection_endpoints&> &&
    !std::is_convertible_v<description_type*, ruvia::connection_endpoints*> &&
    requires(const description_type& description) {
        { description.endpoint_snapshot() } noexcept -> std::same_as<ruvia::connection_endpoints>;
    };

static_assert(endpoint_snapshot_source<ruvia::connection_info>);
static_assert(endpoint_snapshot_source<ruvia::connection_event>);
static_assert(endpoint_snapshot_source<ruvia::tls_client_hello_record>);
static_assert(endpoint_snapshot_source<ruvia::server_connection>);

struct loops final {
    asio::io_context first_, second_;
    ruvia::blocking_pool pool_{{.thread_count_ = 2}};
    ruvia::event_loop_attachment first_attachment_{ruvia::event_loop_attachment(first_, {.blocking_pool_ = &pool_})};
    ruvia::event_loop_attachment second_attachment_{ruvia::event_loop_attachment(second_, {.blocking_pool_ = &pool_})};
    std::array<ruvia::event_loop_ref, 2> connections_{first_attachment_.loop(), second_attachment_.loop()};
    std::jthread first_thread_{[this] {
        first_attachment_.run();
    }};
    std::jthread second_thread_{[this] {
        second_attachment_.run();
    }};
    ~loops() {
        first_attachment_.request_stop();
        second_attachment_.request_stop();
        first_thread_.join();
        second_thread_.join();
        pool_.join();
    }
};

ruvia::listen_config raw(std::uint16_t port) {
    return {.address_ = "127.0.0.1", .http_ = port, .dispatch_ = ruvia::listener_dispatch::connection};
}

ruvia::listen_config secure(ruvia::borrowed_text address, std::uint16_t tcp, const ruvia::test::tls_identity& identity, std::uint16_t udp = 0) {
    ruvia::listen_config result{.address_ = address, .https_ = tcp, .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.certificate_chain_file_ = identity.ca_file_, .private_key_file_ = identity.private_key_file()}}}, .dispatch_ = ruvia::listener_dispatch::request_stream};
#if defined(RUVIA_ENABLE_HTTP3)
    if (udp != 0) {
        result.http3_ = udp;
    }
#else
    (void)udp;
#endif
    return result;
}

bool closed(asio::ip::tcp::socket& socket) {
    socket.non_blocking(true);
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    std::array<char, 1024> bytes;
    while (std::chrono::steady_clock::now() < deadline) {
        asio::error_code error;
        socket.read_some(asio::buffer(bytes), error);
        if (error && error != asio::error::would_block && error != asio::error::try_again) {
            return true;
        }
        std::this_thread::sleep_for(1ms);
    }
    return false;
}

struct payload final {
    std::atomic<unsigned>& destroyed_;
    explicit payload(std::atomic<unsigned>& destroyed) :
        destroyed_(destroyed) {}
    ~payload() {
        ++destroyed_;
    }
};

ruvia::task<void> record_unexpected_handler(std::atomic<unsigned>& handlers) {
    ++handlers;
    co_return;
}

TEST(Ruvia, connection_admission_rejects_before_tcp_tls_or_quic_handshake) {
    loops runtime;
    asio::io_context io;
    ruvia::test::tcp_port_reservation plain(io), tls(io);
    const ruvia::test::tls_identity identity("localhost", "DNS:localhost,IP:127.0.0.1");
    std::atomic<unsigned> admissions{}, quic_admissions{}, opens{}, closes{}, hellos{}, handlers{};
    ruvia::http_server_group server(runtime.connections_, [&admissions, &quic_admissions, &opens, &closes, &hellos, &handlers](const ruvia::worker_ref&) {
        return ruvia::http_server_callbacks{.request_stream_ = [&handlers](ruvia::request_stream&) {
            return record_unexpected_handler(handlers);
        }, .connection_ = [&handlers](ruvia::server_connection&) {
            return record_unexpected_handler(handlers);
        }, .tls_client_hello_ = [&hellos](const ruvia::tls_client_hello_record&) noexcept {
            ++hellos;
        }, .connection_admission_ = [&admissions, &quic_admissions](const ruvia::connection_event& event) noexcept {
            EXPECT_NE(event.connection_id(), 0u);
            EXPECT_EQ(event.local().address(), *ruvia::ip_address::try_parse("127.0.0.1"));
            EXPECT_EQ(event.remote().address(), *ruvia::ip_address::try_parse("127.0.0.1"));
            EXPECT_NE(event.remote().port(), 0);
            ++admissions;
            if (event.quic()) {
                ++quic_admissions;
            }
            return false;
        }, .connection_open_ = [&opens](const ruvia::connection_event&) -> std::shared_ptr<void> {
            ++opens;
            return {};
        }, .connection_close_ = [&closes](const ruvia::connection_event&, const std::shared_ptr<void>&, const ruvia::connection_close_info&) noexcept {
            ++closes;
        }};
    });
    server.append_listener(raw(plain.endpoint().port()));
    std::uint16_t udp_port{};
#if defined(RUVIA_ENABLE_HTTP3)
    asio::ip::udp::socket udp_picker(io, {asio::ip::address_v4::loopback(), 0});
    udp_port = udp_picker.local_endpoint().port();
    udp_picker.close();
#endif
    server.append_listener(secure("127.0.0.1", tls.endpoint().port(), identity, udp_port));
    runtime.connections_[0].submit(server.start(runtime.connections_[0].worker())).take_value().take_value();
    asio::ip::tcp::socket peer(io);
    peer.connect(plain.endpoint());
    EXPECT_TRUE(closed(peer));
    asio::ssl::context tls_context(asio::ssl::context::tls_client);
    asio::ssl::stream<asio::ip::tcp::socket> encrypted(io, tls_context);
    encrypted.next_layer().connect(tls.endpoint());
    asio::error_code handshake_error;
    encrypted.handshake(asio::ssl::stream_base::client, handshake_error);
    EXPECT_TRUE(handshake_error);
#if defined(RUVIA_ENABLE_HTTP3)
    EXPECT_THROW((ruvia::test::http3_test_client({asio::ip::address_v4::loopback(), udp_port}, identity.ca_file_, "localhost", 300ms)), std::runtime_error);
    EXPECT_GT(quic_admissions.load(), 0u);
#endif
    runtime.connections_[0].submit(server.shutdown(runtime.connections_[0].worker())).take_value().take_value();
    EXPECT_GE(admissions.load(), 2u);
    EXPECT_EQ(opens.load(), 0u);
    EXPECT_EQ(closes.load(), 0u);
    EXPECT_EQ(hellos.load(), 0u);
    EXPECT_EQ(handlers.load(), 0u);
}

TEST(Ruvia, connection_registry_closes_adopted_and_accepted_ids_and_retains_owned_state) {
    loops runtime;
    asio::io_context io;
    ruvia::test::tcp_port_reservation listening(io);
    asio::ip::tcp::acceptor adoptor(io, {asio::ip::address_v4::loopback(), 0});
    std::atomic<unsigned> destroyed{}, open_count{}, close_count{}, failures{};
    std::atomic<std::uint64_t> active_id{};
    std::counting_semaphore<> entered{0}, ended{0};
    std::shared_ptr<void> retained;
    std::atomic<bool> throw_open{};
    ruvia::http_server_group server(runtime.connections_, [&retained, &active_id, &entered, &failures, &open_count, &throw_open, &destroyed, &close_count, &ended](const ruvia::worker_ref&) {
        return ruvia::http_server_callbacks{.connection_ = [&retained, &active_id, &entered](ruvia::server_connection& connection) -> ruvia::task<void> {
            EXPECT_EQ(connection.local().address().to_string(), "127.0.0.1");
            EXPECT_NE(connection.local().port(), 0);
            EXPECT_NE(connection.connection_state(), nullptr);
            retained = connection.connection_state();
            active_id = connection.connection_id();
            entered.release();
            try {
                (void)co_await connection.read();
            } catch (const std::system_error&) {
            }
        }, .connection_failure_ = [&failures](const ruvia::connection_failure_record&) noexcept {
            ++failures;
        }, .connection_open_ = [&open_count, &throw_open, &destroyed](const ruvia::connection_event&) -> std::shared_ptr<void> {
            ++open_count;
            if (throw_open.load()) {
                throw std::runtime_error("open factory failed");
            }
            return std::make_shared<payload>(destroyed);
        }, .connection_close_ = [&throw_open, &close_count, &ended](const ruvia::connection_event& event, const std::shared_ptr<void>& state, const ruvia::connection_close_info& info) noexcept {
            EXPECT_NE(event.connection_id(), 0u);
            EXPECT_EQ(state == nullptr, throw_open.load());
            if (throw_open.load()) {
                EXPECT_EQ(info.reason_, ruvia::connection_close_reason::handler_error);
            }
            ++close_count;
            ended.release();
        }};
    });
    server.append_listener(raw(listening.endpoint().port()));
    runtime.connections_[0].submit(server.add_connection_service(runtime.connections_[0].worker(), raw(adoptor.local_endpoint().port()))).take_value().take_value();
    runtime.connections_[0].submit(server.start(runtime.connections_[0].worker())).take_value().take_value();
    std::uint64_t previous{};
    for (std::size_t index = 0; index != server.worker_count() + 1; ++index) {
        asio::ip::tcp::socket peer(io);
        if (index == server.worker_count()) {
            peer.connect(listening.endpoint());
        } else {
            peer.connect(adoptor.local_endpoint());
            auto adopted = adoptor.accept();
            runtime.connections_[0].submit(server.adopt(runtime.connections_[0].worker(), index, {.address_ = "127.0.0.1", .port_ = adoptor.local_endpoint().port()}, adopted.release())).take_value().take_value();
        }
        ASSERT_TRUE(entered.try_acquire_for(5s));
        const auto id = active_id.load();
        EXPECT_NE(id, previous);
        EXPECT_FALSE(runtime.connections_[0].submit(server.close_connection(runtime.connections_[0].worker(), previous)).take_value().take_value());
        EXPECT_TRUE(runtime.connections_[0].submit(server.close_connection(runtime.connections_[0].worker(), id)).take_value().take_value());
        EXPECT_TRUE(closed(peer));
        ASSERT_TRUE(ended.try_acquire_for(5s));
        EXPECT_FALSE(runtime.connections_[0].submit(server.close_connection(runtime.connections_[0].worker(), id)).take_value().take_value());
        previous = id;
        EXPECT_NE(retained, nullptr);
        retained.reset();
    }
    throw_open = true;
    asio::ip::tcp::socket failed(io);
    failed.connect(listening.endpoint());
    EXPECT_TRUE(closed(failed));
    ASSERT_TRUE(ended.try_acquire_for(5s));
    runtime.connections_[0].submit(server.shutdown(runtime.connections_[0].worker())).take_value().take_value();
    EXPECT_EQ(open_count.load(), close_count.load());
    EXPECT_EQ(destroyed.load(), server.worker_count() + 1);
    EXPECT_EQ(failures.load(), 1u);
}

TEST(Ruvia, connection_wait_requires_all_workers_to_be_idle_together) {
    loops runtime;
    asio::io_context io;
    asio::ip::tcp::acceptor acceptor(io, {asio::ip::address_v4::loopback(), 0});
    const auto address = acceptor.local_endpoint();
    const ruvia::listener_endpoint endpoint{.address_ = "127.0.0.1", .port_ = address.port()};
    const auto& loop = runtime.connections_.front();
    const auto caller = loop.worker();
    std::counting_semaphore<> entered{0};
    ruvia::http_server_group server(runtime.connections_, [&entered](const ruvia::worker_ref&) {
        return ruvia::http_server_callbacks{.connection_ = [&entered](ruvia::server_connection& connection) -> ruvia::task<void> {
            entered.release();
            (void)co_await connection.read();
        }};
    });
    loop.submit(server.add_connection_service(caller, raw(address.port()))).take_value().take_value();
    loop.submit(server.start(caller)).take_value().take_value();
    const auto connect = [&](std::size_t worker) {
        asio::ip::tcp::socket peer(io);
        peer.connect(address);
        auto accepted = acceptor.accept();
        loop.submit(server.adopt(caller, worker, endpoint, accepted.release())).take_value().take_value();
        return peer;
    };
    auto second = connect(1);
    ASSERT_TRUE(entered.try_acquire_for(5s));
    auto waiting = loop.submit(server.wait_connections_closed(caller, endpoint, {.timeout_ = 5s})).take_value();
    // The wait starts on the same loop before the new adoption. Worker 0
    // was idle at that point, but is busy before worker 1 retires.
    auto first = connect(0);
    ASSERT_TRUE(entered.try_acquire_for(5s));
    second.shutdown(asio::ip::tcp::socket::shutdown_send);
    ASSERT_TRUE(closed(second));
    ruvia::stop_source stop;
    auto cancelled = loop.submit(server.wait_connections_closed(caller, endpoint, {.stop_token_ = stop.token()})).take_value();
    try {
        loop.submit(server.wait_connections_closed(caller, endpoint, {.timeout_ = 50ms})).take_value().take_value();
        FAIL() << "the new connection is still open";
    } catch (const std::system_error& error) {
        EXPECT_EQ(error.code(), std::errc::timed_out);
    }
    stop.request_stop();
    try {
        std::move(cancelled).take_value();
        FAIL() << "the cancelled wait completed normally";
    } catch (const std::system_error& error) {
        EXPECT_EQ(error.code(), std::errc::operation_canceled);
    }
    EXPECT_EQ(server.stats().active_connections_, 1u);
    EXPECT_FALSE(waiting.ready());
    first.close();
    std::move(waiting).take_value();
    loop.submit(server.shutdown(caller)).take_value().take_value();
}

TEST(Ruvia, connection_endpoint_snapshots_outlive_request_and_listener_callbacks) {
    loops runtime;
    asio::io_context io;
    ruvia::test::tcp_port_reservation raw_port(io), stream_port(io);
    std::mutex mutex;
    std::vector<ruvia::connection_endpoints> opened, served;
    std::counting_semaphore<> handled{0};
    ruvia::http_server_group server(runtime.connections_, [&mutex, &opened, &served, &handled](const ruvia::worker_ref&) {
        return ruvia::http_server_callbacks{.request_stream_ = [&mutex, &served, &handled](ruvia::request_stream& stream) -> ruvia::task<void> {
            {
                const std::scoped_lock lock(mutex);
                served.push_back(stream.connection().endpoint_snapshot());
            }
            if (co_await stream.stream().commit() == ruvia::stream_commit_result::body) {
                co_await stream.stream().finish();
            }
            handled.release();
        }, .connection_ = [&mutex, &served, &handled](ruvia::server_connection& connection) -> ruvia::task<void> {
            {
                const std::scoped_lock lock(mutex);
                served.push_back(connection.endpoint_snapshot());
            }
            handled.release();
            co_return;
        }, .connection_open_ = [&mutex, &opened](const ruvia::connection_event& event) -> std::shared_ptr<void> {
            const std::scoped_lock lock(mutex);
            opened.push_back(event.endpoint_snapshot());
            return {};
        }};
    });
    server.append_listener(raw(raw_port.endpoint().port()));
    server.append_listener({.address_ = "127.0.0.1", .http_ = stream_port.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});
    runtime.connections_[0].submit(server.start(runtime.connections_[0].worker())).take_value().take_value();
    asio::ip::tcp::socket raw_peer(io), stream_peer(io);
    raw_peer.connect(raw_port.endpoint());
    stream_peer.connect(stream_port.endpoint());
    const std::array destinations{ruvia::to_ip_endpoint(raw_peer.remote_endpoint()), ruvia::to_ip_endpoint(stream_peer.remote_endpoint())};
    const std::array sources{ruvia::to_ip_endpoint(raw_peer.local_endpoint()), ruvia::to_ip_endpoint(stream_peer.local_endpoint())};
    asio::write(stream_peer, asio::buffer(std::string_view("GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")));
    ASSERT_TRUE(handled.try_acquire_for(5s));
    ASSERT_TRUE(handled.try_acquire_for(5s));
    EXPECT_TRUE(closed(raw_peer));
    EXPECT_TRUE(closed(stream_peer));
    runtime.connections_[0].submit(server.shutdown(runtime.connections_[0].worker())).take_value().take_value();
    ASSERT_EQ(served.size(), 2u);
    ASSERT_EQ(opened.size(), served.size());
    for (std::size_t i = 0; i < destinations.size(); ++i) {
        const auto found = std::ranges::find(served, destinations[i], &ruvia::connection_endpoints::local);
        ASSERT_NE(found, served.end());
        EXPECT_NE(found->connection_id(), 0u);
        EXPECT_EQ(found->remote(), sources[i]);
        EXPECT_NE(std::ranges::find(opened, *found), opened.end());
    }
}

TEST(Ruvia, single_owner_connection_close_event_can_reenter_retired_id_control) {
    loops runtime;
    asio::io_context io;
    ruvia::test::tcp_port_reservation port(io);
    std::atomic<std::uint64_t> id{};
    std::binary_semaphore opened{0};
    std::counting_semaphore<> ended{0};
    ruvia::http_server* owner{};
    std::optional<ruvia::root_task<bool>> reentered;
    ruvia::http_server server(runtime.connections_[0], {.connection_ = [&opened](ruvia::server_connection& connection) -> ruvia::task<void> {
        EXPECT_NE(connection.connection_state(), nullptr);
        opened.release();
        try {
            (void)co_await connection.read();
        } catch (const std::system_error&) {
        }
    }, .connection_open_ = [&id](const ruvia::connection_event& event) -> std::shared_ptr<void> {
        id = event.connection_id();
        return std::make_shared<ruvia::connection_endpoints>(event.endpoint_snapshot());
    }, .connection_close_ = [&reentered, &runtime, &owner, &ended](const ruvia::connection_event& event, const std::shared_ptr<void>& state, const ruvia::connection_close_info&) noexcept {
        EXPECT_EQ(event.endpoint_snapshot(), *std::static_pointer_cast<ruvia::connection_endpoints>(state));
        reentered.emplace(runtime.connections_[0].submit(owner->close_connection(event.connection_id())).take_value());
        ended.release();
    }});
    owner = &server;
    const auto start = [](ruvia::http_server& host, std::uint16_t listen_port) -> ruvia::task<void> {
        host.append_listener(raw(listen_port));
        co_await host.start();
    };
    runtime.connections_[0].submit(start(server, port.endpoint().port())).take_value().take_value();
    std::array<std::uint64_t, 37> ids{};
    std::vector<asio::ip::tcp::socket> peers;
    peers.reserve(ids.size());
    for (auto& active : ids) {
        peers.emplace_back(io).connect(port.endpoint());
        ASSERT_TRUE(opened.try_acquire_for(5s));
        active = id.load();
    }
    // Retire out of order while every other live ID must still close its own peer.
    for (std::size_t i = 0; i < ids.size(); ++i) {
        const auto index = i * 17 % ids.size();
        ASSERT_TRUE(runtime.connections_[0].submit(server.close_connection(ids[index])).take_value().take_value());
        ASSERT_TRUE(closed(peers[index]));
        ASSERT_TRUE(ended.try_acquire_for(5s));
        ASSERT_TRUE(reentered.has_value());
        EXPECT_FALSE(std::move(*reentered).take_value());
    }
    runtime.connections_[0].submit(server.shutdown()).take_value().take_value();
}

#if defined(RUVIA_ENABLE_HTTP3)
TEST(Ruvia, quic_wildcard_connections_report_destination_and_reply_from_that_address) {
    const ruvia::test::tls_identity identity("localhost", "DNS:localhost,IP:127.0.0.1,IP:127.0.0.2,IP:::1");
    for (const bool v6 : {false, true}) {
        loops runtime;
        asio::io_context io;
        const auto protocol = v6 ? asio::ip::udp::v6() : asio::ip::udp::v4();
        asio::ip::udp::socket udp_picker(io, protocol);
        udp_picker.bind({v6 ? asio::ip::address(asio::ip::address_v6::loopback()) : asio::ip::address(asio::ip::address_v4::loopback()), 0});
        const auto udp_port = udp_picker.local_endpoint().port();
        udp_picker.close();
        asio::ip::tcp::acceptor tcp_picker(io, v6 ? asio::ip::tcp::v6() : asio::ip::tcp::v4());
        tcp_picker.bind({v6 ? asio::ip::address(asio::ip::address_v6::loopback()) : asio::ip::address(asio::ip::address_v4::loopback()), 0});
        const auto tcp_port = tcp_picker.local_endpoint().port();
        tcp_picker.close();
        std::atomic<unsigned> admitted{}, opened{}, closed_count{};
        ruvia::http_server_group server(runtime.connections_, [udp_port, &admitted, &opened, &closed_count](const ruvia::worker_ref&) {
            return ruvia::http_server_callbacks{.request_stream_ = [udp_port](ruvia::request_stream& stream) -> ruvia::task<void> {
                EXPECT_EQ(stream.connection().local().port(), udp_port);
                EXPECT_EQ(*std::static_pointer_cast<int>(stream.connection_state()), 7);
                if (co_await stream.stream().commit() == ruvia::stream_commit_result::body) {
                    co_await stream.stream().write(stream.connection().local().address().to_string());
                    co_await stream.stream().finish();
                }
            }, .connection_admission_ = [udp_port, &admitted](const ruvia::connection_event& event) noexcept {
                EXPECT_TRUE(event.quic());
                EXPECT_FALSE(event.local().address() == ruvia::ip_address{});
                EXPECT_EQ(event.local().port(), udp_port);
                ++admitted;
                return true;
            }, .connection_open_ = [&opened](const ruvia::connection_event&) -> std::shared_ptr<void> {
                ++opened;
                return std::make_shared<int>(7);
            }, .connection_close_ = [&closed_count](const ruvia::connection_event&, const std::shared_ptr<void>&, const ruvia::connection_close_info&) noexcept {
                ++closed_count;
            }};
        });
        server.append_listener(secure(v6 ? "::" : "0.0.0.0", tcp_port, identity, udp_port));
        runtime.connections_[0].submit(server.start(runtime.connections_[0].worker())).take_value().take_value();
        const std::vector<std::string> destinations = v6 ? std::vector<std::string>{"::1"} : std::vector<std::string>{"127.0.0.1", "127.0.0.2"};
        for (const auto& destination : destinations) {
            ruvia::test::http3_test_client client({asio::ip::make_address(destination), udp_port}, identity.ca_file_, "localhost", 5s);
            const auto response = client.request("GET", "/");
            EXPECT_EQ(response.status_, 200);
            EXPECT_EQ(std::string_view(response.body_), std::string_view(destination));
            client.migrate();
            const auto migrated = client.request("GET", "/migrated");
            EXPECT_EQ(migrated.status_, 200);
            EXPECT_EQ(std::string_view(migrated.body_), std::string_view(destination));
            client.close();
        }
        runtime.connections_[0].submit(server.shutdown(runtime.connections_[0].worker())).take_value().take_value();
        EXPECT_EQ(admitted.load(), destinations.size());
        EXPECT_EQ(opened.load(), destinations.size());
        EXPECT_EQ(closed_count.load(), opened.load());
    }
}
#endif

TEST(Ruvia, accepted_tls_handshake_failure_and_shutdown_each_close_once) {
    loops runtime;
    asio::io_context io;
    ruvia::test::tcp_port_reservation port(io);
    const ruvia::test::tls_identity identity("localhost", "DNS:localhost");
    std::atomic<unsigned> opens{}, closes{};
    std::counting_semaphore<> opened{0}, ended{0};
    ruvia::http_server_group server(runtime.connections_, [&](const ruvia::worker_ref&) {
        return ruvia::http_server_callbacks{.request_stream_ = [](ruvia::request_stream&) -> ruvia::task<void> {
            co_return;
        }, .connection_open_ = [&](const ruvia::connection_event&) -> std::shared_ptr<void> {
            ++opens;
            opened.release();
            return {};
        }, .connection_close_ = [&](const ruvia::connection_event&, const std::shared_ptr<void>& state, const ruvia::connection_close_info&) noexcept {
            EXPECT_EQ(state, nullptr);
            ++closes;
            ended.release();
        }};
    });
    server.append_listener(secure("127.0.0.1", port.endpoint().port(), identity));
    runtime.connections_[0].submit(server.start(runtime.connections_[0].worker())).take_value().take_value();
    asio::ip::tcp::socket malformed(io);
    malformed.connect(port.endpoint());
    ASSERT_TRUE(opened.try_acquire_for(5s));
    const std::string garbage = "not a TLS record";
    asio::write(malformed, asio::buffer(garbage));
    EXPECT_TRUE(closed(malformed));
    ASSERT_TRUE(ended.try_acquire_for(5s));
    asio::ip::tcp::socket pending(io);
    pending.connect(port.endpoint());
    ASSERT_TRUE(opened.try_acquire_for(5s));
    runtime.connections_[0].submit(server.shutdown(runtime.connections_[0].worker())).take_value().take_value();
    EXPECT_TRUE(closed(pending));
    ASSERT_TRUE(ended.try_acquire_for(5s));
    EXPECT_EQ(opens.load(), 2u);
    EXPECT_EQ(closes.load(), 2u);
}

#if defined(RUVIA_ENABLE_HTTP2)
TEST(Ruvia, request_stream_abort_connection_wakes_every_http2_body_reader) {
    loops runtime;
    asio::io_context io;
    ruvia::test::tcp_port_reservation port(io);
    std::counting_semaphore<> entered{0}, left{0};
    std::atomic<unsigned> opens{}, closes{}, failures{};
    ruvia::http_server_group server(runtime.connections_, [port = port.endpoint().port(), &entered, &left, &failures, &opens, &closes](const ruvia::worker_ref&) {
        return ruvia::http_server_callbacks{.request_stream_ = [port, &entered, &left](ruvia::request_stream& stream) -> ruvia::task<void> {
            EXPECT_EQ(stream.connection().local().port(), port);
            if (stream.request().path() == "/abort") {
                stream.abort_connection();
                co_return;
            }
            entered.release();
            try {
                (void)co_await stream.body_stream().read_text();
            } catch (const std::system_error&) {
            }
            left.release();
        }, .connection_failure_ = [&failures](const ruvia::connection_failure_record&) noexcept {
            ++failures;
        }, .connection_open_ = [&opens](const ruvia::connection_event&) -> std::shared_ptr<void> {
            ++opens;
            return {};
        }, .connection_close_ = [&closes](const ruvia::connection_event&, const std::shared_ptr<void>&, const ruvia::connection_close_info&) noexcept {
            ++closes;
        }};
    });
    server.append_listener({.address_ = "127.0.0.1", .http_ = port.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});
    runtime.connections_[0].submit(server.start(runtime.connections_[0].worker())).take_value().take_value();
    asio::ip::tcp::socket peer(io);
    peer.connect(port.endpoint());
    std::string wire("PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n");
    ruvia::test::append_frame(wire, ruvia::http2_frame_type::settings, 0, 0, {});
    const std::string waiting = std::string("\x83\x86\x04\x05", 4) + "/wait" + std::string("\x01\x09", 2) + "localhost";
    ruvia::test::append_frame(wire, ruvia::http2_frame_type::headers, 0x04, 1, waiting);
    ruvia::test::append_frame(wire, ruvia::http2_frame_type::headers, 0x04, 3, waiting);
    asio::write(peer, asio::buffer(wire));
    ASSERT_TRUE(entered.try_acquire_for(5s));
    ASSERT_TRUE(entered.try_acquire_for(5s));
    wire.clear();
    const std::string aborting = std::string("\x82\x86\x04\x06", 4) + "/abort" + std::string("\x01\x09", 2) + "localhost";
    ruvia::test::append_frame(wire, ruvia::http2_frame_type::headers, 0x05, 5, aborting);
    asio::write(peer, asio::buffer(wire));
    EXPECT_TRUE(closed(peer));
    EXPECT_TRUE(left.try_acquire_for(5s));
    EXPECT_TRUE(left.try_acquire_for(5s));
    runtime.connections_[0].submit(server.shutdown(runtime.connections_[0].worker())).take_value().take_value();
    EXPECT_EQ(opens.load(), 1u);
    EXPECT_EQ(closes.load(), 1u);
    EXPECT_EQ(failures.load(), 0u);
}
#endif

#if defined(RUVIA_ENABLE_HTTP3)
TEST(Ruvia, request_stream_abort_connection_wakes_every_http3_body_reader) {
    loops runtime;
    asio::io_context io;
    ruvia::test::tcp_port_reservation tcp(io);
    asio::ip::udp::socket udp_picker(io, {asio::ip::address_v4::loopback(), 0});
    const auto udp_port = udp_picker.local_endpoint().port();
    udp_picker.close();
    const ruvia::test::tls_identity identity("localhost", "DNS:localhost");
    std::counting_semaphore<> entered{0}, left{0};
    std::atomic<unsigned> opens{}, closes{}, failures{};
    ruvia::http_server_group server(runtime.connections_, [udp_port, &entered, &left, &failures, &opens, &closes](const ruvia::worker_ref&) {
        return ruvia::http_server_callbacks{.request_stream_ = [udp_port, &entered, &left](ruvia::request_stream& stream) -> ruvia::task<void> {
            EXPECT_EQ(stream.connection().local().port(), udp_port);
            if (stream.request().path() == "/abort") {
                stream.abort_connection();
                co_return;
            }
            entered.release();
            try {
                (void)co_await stream.body_stream().read_text();
            } catch (const std::system_error&) {
            }
            left.release();
        }, .connection_failure_ = [&failures](const ruvia::connection_failure_record&) noexcept {
            ++failures;
        }, .connection_open_ = [&opens](const ruvia::connection_event&) -> std::shared_ptr<void> {
            ++opens;
            return {};
        }, .connection_close_ = [&closes](const ruvia::connection_event&, const std::shared_ptr<void>&, const ruvia::connection_close_info&) noexcept {
            ++closes;
        }};
    });
    server.append_listener(secure("127.0.0.1", tcp.endpoint().port(), identity, udp_port));
    runtime.connections_[0].submit(server.start(runtime.connections_[0].worker())).take_value().take_value();
    ruvia::test::http3_test_client client({asio::ip::address_v4::loopback(), udp_port}, identity.ca_file_, "localhost", 5s);
    (void)client.start_streaming_request("POST", "/wait");
    (void)client.start_streaming_request("POST", "/wait");
    // QUIC pacing is pumped while waiting for server output.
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
    }, 5s));
    EXPECT_TRUE(left.try_acquire_for(5s));
    EXPECT_TRUE(left.try_acquire_for(5s));
    runtime.connections_[0].submit(server.shutdown(runtime.connections_[0].worker())).take_value().take_value();
    EXPECT_EQ(opens.load(), 1u);
    EXPECT_EQ(closes.load(), 1u);
    EXPECT_EQ(failures.load(), 0u);
}
#endif

namespace connection_lifecycle_test {
class lifecycle_controller final {
public:
    RUVIA_ROUTES_BEGIN(lifecycle_controller)
    RUVIA_GET("/lifecycle/info", info);
    RUVIA_GET("/lifecycle/virtual", virtual_request);
    RUVIA_GET("/lifecycle/abort", abort);
    RUVIA_ROUTES_END
    ruvia::task<ruvia::http_response> info(ruvia::context& context) {
        const auto state = std::static_pointer_cast<int>(context.connection_state());
        co_return context.text(std::string(context.connection().local().address().to_string()) + ":" + std::to_string(context.connection().local().port().value()) + ":" + std::to_string(state ? *state : 0));
    }
    ruvia::task<ruvia::http_response> virtual_request(ruvia::context& context) {
        auto response = co_await context.dispatch({.method_ = "GET", .target_ = "/lifecycle/info"});
        co_return context.text(std::move(response).take_body());
    }
    ruvia::task<ruvia::http_response> abort(ruvia::context& context) {
        context.abort_connection();
        co_return context.text("must not reach the peer");
    }
};
}  // namespace connection_lifecycle_test

TEST(Ruvia, application_hooks_connection_id_control_context_abort_and_virtual_local_are_real) {
    loops runtime;
    asio::io_context io;
    ruvia::test::tcp_port_reservation port(io);
    std::binary_semaphore ready{0};
    std::counting_semaphore<> opened{0}, ended{0};
    std::atomic<unsigned> admissions{}, opens{}, closes{};
    std::atomic<std::uint64_t> id{};
    auto& app = ruvia::app();
    app.set_workers({.worker_count_ = 2})
        .set_listeners({{.address_ = "127.0.0.1", .http_ = port.endpoint().port()}})
        .clear_start_hooks()
        .add_start_hook([&] {
        ready.release();
    })
        .set_callbacks({
            .connection_admission_ = [&](const ruvia::connection_event&) noexcept {
        ++admissions;
        return true;
    },
            .connection_open_ = [&](const ruvia::connection_event& event) -> std::shared_ptr<void> {
        id = event.connection_id();
        ++opens;
        opened.release();
        return std::make_shared<int>(19);
    },
            .connection_close_ = [&](const ruvia::connection_event&, const std::shared_ptr<void>& state, const ruvia::connection_close_info&) noexcept {
        EXPECT_EQ(*std::static_pointer_cast<int>(state), 19);
        ++closes;
        ended.release();
    },
        });
    ruvia::test::app_run runner(app);
    ASSERT_TRUE(ready.try_acquire_for(10s));
    asio::ip::tcp::socket pending(io);
    pending.connect(port.endpoint());
    ASSERT_TRUE(opened.try_acquire_for(5s));
    EXPECT_TRUE(runtime.connections_[0].submit(app.close_connection(runtime.connections_[0].worker(), id.load())).take_value().take_value());
    EXPECT_TRUE(closed(pending));
    ASSERT_TRUE(ended.try_acquire_for(5s));
    EXPECT_FALSE(runtime.connections_[0].submit(app.close_connection(runtime.connections_[0].worker(), id.load())).take_value().take_value());
    for (const std::string_view path : {"/lifecycle/info", "/lifecycle/virtual", "/lifecycle/abort"}) {
        asio::ip::tcp::socket peer(io);
        peer.connect(port.endpoint());
        const std::string request = "GET " + std::string(path) + " HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
        asio::write(peer, asio::buffer(request));
        std::string response;
        std::array<char, 1024> bytes;
        asio::error_code error;
        while (!error) {
            const auto count = peer.read_some(asio::buffer(bytes), error);
            response.append(bytes.data(), count);
        }
        if (path == "/lifecycle/abort") {
            EXPECT_TRUE(response.empty());
        } else {
            EXPECT_NE(response.find("127.0.0.1:" + std::to_string(port.endpoint().port()) + ":19"), std::string::npos);
        }
        ASSERT_TRUE(opened.try_acquire_for(5s));
        ASSERT_TRUE(ended.try_acquire_for(5s));
    }
    app.request_stop();
    runner.join();
    EXPECT_EQ(admissions.load(), 4u);
    EXPECT_EQ(opens.load(), closes.load());
    app.clear_start_hooks().set_callbacks({});
}

TEST(Ruvia, request_stream_abort_connection_prevents_pipelining_and_preserves_callback_failures) {
    for (const bool fail : {false, true}) {
        SCOPED_TRACE(fail);
        loops runtime;
        asio::io_context io;
        ruvia::test::tcp_port_reservation port(io);
        std::atomic<unsigned> dispatched{}, closes{}, failures{};
        ruvia::http_server_group server(runtime.connections_, [fail, port = port.endpoint().port(), &dispatched, &failures, &closes](const ruvia::worker_ref&) {
            return ruvia::http_server_callbacks{.request_stream_ = [fail, port, &dispatched](ruvia::request_stream& stream) -> ruvia::task<void> {
                ++dispatched;
                EXPECT_EQ(stream.connection_state(), nullptr);
                EXPECT_EQ(stream.connection().local().address().to_string(), "127.0.0.1");
                EXPECT_EQ(stream.connection().local().port(), port);
                stream.abort_connection();
                if (fail) {
                    throw std::runtime_error("callback failed after abort");
                }
                co_return;
            }, .connection_failure_ = [&failures](const ruvia::connection_failure_record&) noexcept {
                ++failures;
            }, .connection_close_ = [&closes](const ruvia::connection_event&, const std::shared_ptr<void>& state, const ruvia::connection_close_info&) noexcept {
                EXPECT_EQ(state, nullptr);
                ++closes;
            }};
        });
        server.append_listener({.address_ = "127.0.0.1", .http_ = port.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});
        runtime.connections_[0].submit(server.start(runtime.connections_[0].worker())).take_value().take_value();
        asio::ip::tcp::socket peer(io);
        peer.connect(port.endpoint());
        const std::string requests =
            "GET /abort HTTP/1.1\r\nHost: localhost\r\n\r\n"
            "GET /must-not-dispatch HTTP/1.1\r\nHost: localhost\r\n\r\n";
        asio::write(peer, asio::buffer(requests));
        EXPECT_TRUE(closed(peer));
        runtime.connections_[0].submit(server.shutdown(runtime.connections_[0].worker())).take_value().take_value();
        EXPECT_EQ(dispatched.load(), 1u);
        EXPECT_EQ(closes.load(), 1u);
        EXPECT_EQ(failures.load(), fail ? 1u : 0u);
    }
}

TEST(Ruvia, group_cold_shutdown_joins_connection_callbacks_after_facade_destruction) {
    loops runtime;
    asio::io_context io;
    ruvia::test::tcp_port_reservation port(io);
    std::binary_semaphore entered{0};
    std::atomic<unsigned> opens{}, closes{}, destroyed{};
    auto server = std::make_unique<ruvia::http_server_group>(runtime.connections_, [&entered, &opens, &closes, &destroyed](const ruvia::worker_ref&) {
        return ruvia::http_server_callbacks{.connection_ = [&entered](ruvia::server_connection& connection) -> ruvia::task<void> {
            EXPECT_NE(connection.connection_state(), nullptr);
            entered.release();
            try {
                (void)co_await connection.read();
            } catch (const std::system_error&) {
            }
        }, .connection_open_ = [&opens, &destroyed](const ruvia::connection_event&) -> std::shared_ptr<void> {
            ++opens;
            return std::make_shared<payload>(destroyed);
        }, .connection_close_ = [&closes](const ruvia::connection_event&, const std::shared_ptr<void>& state, const ruvia::connection_close_info&) noexcept {
            EXPECT_NE(state, nullptr);
            ++closes;
        }};
    });
    server->append_listener(raw(port.endpoint().port()));
    runtime.connections_[0].submit(server->start(runtime.connections_[0].worker())).take_value().take_value();
    asio::ip::tcp::socket peer(io);
    peer.connect(port.endpoint());
    ASSERT_TRUE(entered.try_acquire_for(5s));
    auto shutdown = server->shutdown(runtime.connections_[0].worker());
    server.reset();
    runtime.connections_[0].submit(std::move(shutdown)).take_value().take_value();
    EXPECT_TRUE(closed(peer));
    EXPECT_EQ(opens.load(), 1U);
    EXPECT_EQ(closes.load(), 1U);
    EXPECT_EQ(destroyed.load(), 1U);
    EXPECT_TRUE(runtime.connections_[0].worker().accepting());
    EXPECT_TRUE(runtime.connections_[1].worker().accepting());
}

}  // namespace connection_lifecycle_test
