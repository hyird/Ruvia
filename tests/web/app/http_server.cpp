#include "ruvia/http_server.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <memory>
#include <optional>
#include <semaphore>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <asio/ip/tcp.hpp>
#include <asio/ip/v6_only.hpp>
#include <asio/read.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>

#include "http_client_result.h"
#include "http_server_fixture.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/connection_info.h"
#include "ruvia/controller.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/http_client.h"
#include "ruvia/http_protocol.h"
#include "ruvia/middleware.h"
#include "ruvia/request_stream.h"
#include "ruvia/router.h"
#include "ruvia/server_connection.h"
#include "ruvia/streaming.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_signal.h"
#include "worker_task_fixture.h"
#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#endif

using ruvia::http_client_test::unwrap_client;

namespace standalone_server_test {
using namespace std::chrono_literals;

// These registrations must never be consulted or sealed by an independent host.
class conflicting_routes final {
public:
    RUVIA_ROUTES_BEGIN(conflicting_routes)
    RUVIA_GET("/unused/:first", first);
    RUVIA_GET("/unused/:second", second);
    RUVIA_ROUTES_END
    ruvia::task<ruvia::http_response> first(ruvia::context& context) {
        co_return context.text("first");
    }
    ruvia::task<ruvia::http_response> second(ruvia::context& context) {
        co_return context.text("second");
    }
};

ruvia::task<void> answer(ruvia::request_stream& stream) {
    std::string body;
    while (auto chunk = co_await stream.body_stream().read_text()) {
        body.append(*chunk);
    }
    if (co_await stream.stream().commit() == ruvia::stream_commit_result::body) {
        co_await stream.stream().write(body.empty() ? std::string_view("independent") : std::string_view(body));
        co_await stream.stream().finish();
    }
}

ruvia::task<void> check_response(ruvia::http_client& client, ruvia::http_protocol_version protocol) {
    auto response = unwrap_client(co_await client.executor().post("/echo").body("owned-loop").send());
    EXPECT_EQ(response.status(), ruvia::http_status::ok);
    EXPECT_EQ(response.protocol_version(), protocol);
    const auto content = unwrap_client(co_await response.bytes());
    EXPECT_EQ(content.text(), "owned-loop");
}

ruvia::task<void> adopt_one(ruvia::http_server& server, asio::ip::tcp::acceptor& acceptor) {
    auto accepted = co_await ruvia::async_asio<asio::ip::tcp::socket>([&](auto completion) {
        acceptor.async_accept(std::move(completion));
    });
    if (accepted.code()) {
        throw std::system_error(accepted.code());
    }
    server.adopt({.address_ = "127.0.0.1", .port_ = acceptor.local_endpoint().port()}, std::move(accepted).take_value().release());
}

ruvia::task<void> echo(ruvia::server_connection& connection) {
    while (auto chunk = co_await connection.read()) {
        co_await connection.write(*chunk);
    }
    co_await connection.finish();
}

TEST(Ruvia, independent_servers_share_an_external_loop_without_routes_or_shared_shutdown) {
    asio::io_context io;
    ruvia::blocking_pool preparation({.thread_count_ = 1});
    auto attachment = ruvia::event_loop_attachment(io, {.blocking_pool_ = &preparation});
    ruvia::test::tcp_port_reservation first(io), second(io), secure(io);
    ruvia::test::udp_port_reservation udp(io);
    const ruvia::test::tls_identity identity("localhost", "DNS:localhost,IP:127.0.0.1");
    const auto run = [&]() -> ruvia::task<void> {
        ruvia::http_server server(attachment.loop(), {.request_stream_ = &answer});
        ruvia::http_server other(attachment.loop(), {.request_stream_ = &answer});
        const auto plain = first.endpoint().port();
        const auto another = second.endpoint().port();
        server.append_listener({.address_ = "127.0.0.1", .http_ = plain, .dispatch_ = ruvia::listener_dispatch::request_stream});
        ruvia::listen_config tls{.address_ = "127.0.0.1", .http_ = secure.endpoint().port(), .https_ = secure.endpoint().port(), .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.certificate_chain_file_ = identity.ca_file_, .private_key_file_ = identity.private_key_file()}}}, .dispatch_ = ruvia::listener_dispatch::request_stream};
#if defined(RUVIA_ENABLE_HTTP3)
        tls.http3_ = udp.endpoint().port();
#endif
        server.append_listener(std::move(tls));
        other.append_listener({.address_ = "127.0.0.1", .http_ = another, .dispatch_ = ruvia::listener_dispatch::request_stream});
        std::exception_ptr failure;
        try {
            co_await server.start();
            co_await other.start();
            struct target final {
                std::string origin_;
                ruvia::http_client_versions versions_;
                ruvia::http_protocol_version version_;
            };
            std::vector<target> targets{
                {"http://127.0.0.1:" + std::to_string(plain), ruvia::http_client_versions{.http2_ = false}, ruvia::http_protocol_version::http11},
                {"http://127.0.0.1:" + std::to_string(secure.endpoint().port()), ruvia::http_client_versions{.http2_ = false}, ruvia::http_protocol_version::http11},
                {"https://127.0.0.1:" + std::to_string(secure.endpoint().port()), ruvia::http_client_versions{.http2_ = false}, ruvia::http_protocol_version::http11},
#if defined(RUVIA_ENABLE_HTTP2)
                {"http://127.0.0.1:" + std::to_string(secure.endpoint().port()), ruvia::http_client_versions{.http1_ = false}, ruvia::http_protocol_version::http2},
                {"https://127.0.0.1:" + std::to_string(secure.endpoint().port()), ruvia::http_client_versions{.http1_ = false}, ruvia::http_protocol_version::http2},
#endif
#if defined(RUVIA_ENABLE_HTTP3)
                {"https://127.0.0.1:" + std::to_string(udp.endpoint().port()), ruvia::http_client_versions{.http1_ = false, .http2_ = false, .http3_ = true}, ruvia::http_protocol_version::http3},
#endif
            };
            for (const auto& target : targets) {
                ruvia::http_client_config config{.base_url_ = target.origin_};
                config.versions_ = target.versions_;
                config.tls_.ca_file_ = identity.ca_file_;
                ruvia::http_client client(attachment.loop(), config);
                std::exception_ptr client_failure;
                try {
                    co_await check_response(client, target.version_);
                } catch (...) {
                    client_failure = std::current_exception();
                }
                co_await client.shutdown();
                if (client_failure) std::rethrow_exception(client_failure);
            }
            co_await server.shutdown();
            const auto loop = attachment.loop();
            EXPECT_TRUE(loop.worker().accepting());
            const auto delay = co_await ruvia::sleep_for(other.worker(), 1ms);
            EXPECT_EQ(delay, ruvia::sleep_status::elapsed);
            const std::string origin = "http://127.0.0.1:" + std::to_string(another);
            ruvia::http_client client(attachment.loop(), {.base_url_ = origin});
            try {
                co_await check_response(client, ruvia::http_protocol_version::http11);
            } catch (...) {
                failure = std::current_exception();
            }
            co_await client.shutdown();
        } catch (...) {
            failure = std::current_exception();
        }
        co_await server.shutdown();
        co_await other.shutdown();
        attachment.request_stop();
        if (failure) std::rethrow_exception(failure);
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
}

TEST(Ruvia, independent_server_adopts_connected_sockets_for_raw_and_http_services) {
    asio::io_context io;
    auto attachment = ruvia::event_loop_attachment(io);
    asio::ip::tcp::acceptor raw(io, {asio::ip::address_v4::loopback(), 0});
    asio::ip::tcp::acceptor http(io, {asio::ip::address_v4::loopback(), 0});
    const auto run = [&]() -> ruvia::task<void> {
        ruvia::http_server server(attachment.loop(), {.request_stream_ = &answer, .connection_ = &echo});
        co_await server.add_connection_service({.address_ = "127.0.0.1", .http_ = raw.local_endpoint().port(), .dispatch_ = ruvia::listener_dispatch::connection});
        co_await server.add_connection_service({.address_ = "127.0.0.1", .http_ = http.local_endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});
        co_await server.start();
        ruvia::task_group accepts(server.worker());
        accepts.spawn(adopt_one(server, raw));
        accepts.spawn(adopt_one(server, http));
        std::exception_ptr failure;
        const std::string origin = "http://127.0.0.1:" + std::to_string(http.local_endpoint().port());
        ruvia::http_client client(attachment.loop(), {.base_url_ = origin, .versions_ = ruvia::http_client_versions{.http2_ = false}});
        asio::ip::tcp::socket peer(io);
        try {
            auto connected = co_await ruvia::async_asio([&](auto completion) {
                peer.async_connect(raw.local_endpoint(), std::move(completion));
            });
            if (connected.code()) {
                throw std::system_error(connected.code());
            }
            const std::string message = "native ownership";
            auto sent = co_await ruvia::async_asio<std::size_t>([&](auto completion) {
                asio::async_write(peer, asio::buffer(message), std::move(completion));
            });
            if (sent.code()) {
                throw std::system_error(sent.code());
            }
            std::array<char, 16> received{};
            auto read = co_await ruvia::async_asio<std::size_t>([&](auto completion) {
                asio::async_read(peer, asio::buffer(received), asio::transfer_exactly(message.size()), std::move(completion));
            });
            if (read.code()) {
                throw std::system_error(read.code());
            }
            EXPECT_EQ(std::string_view(received.data(), read.value()), message);
            co_await check_response(client, ruvia::http_protocol_version::http11);
        } catch (...) {
            failure = std::current_exception();
        }
        raw.cancel();
        http.cancel();
        co_await accepts.join();
        co_await client.shutdown();
        co_await server.shutdown();
        EXPECT_EQ(server.stats().active_connections_, 0);
        attachment.request_stop();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
}

TEST(Ruvia, independent_server_failed_addition_releases_every_prepared_listener) {
    asio::io_context io;
    ruvia::blocking_pool preparation({.thread_count_ = 1});
    auto attachment = ruvia::event_loop_attachment(io, {.blocking_pool_ = &preparation});
    ruvia::test::tcp_port_reservation good(io);
    asio::ip::tcp::acceptor busy(io, {asio::ip::address_v4::loopback(), 0});
    const ruvia::test::tls_identity identity("localhost", "DNS:localhost,IP:127.0.0.1");
    const auto run = [&]() -> ruvia::task<void> {
        ruvia::http_server server(attachment.loop(), {.request_stream_ = &answer});
        co_await server.start();
        const auto port = good.endpoint().port();
        bool rejected = false;
        try {
            co_await server.add_listener({.address_ = "127.0.0.1", .http_ = port, .https_ = busy.local_endpoint().port(), .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.certificate_chain_file_ = identity.ca_file_, .private_key_file_ = identity.private_key_file()}}}, .dispatch_ = ruvia::listener_dispatch::request_stream});
        } catch (const std::system_error&) {
            rejected = true;
        }
        EXPECT_TRUE(rejected);
        co_await server.add_listener({.address_ = "127.0.0.1", .http_ = port, .dispatch_ = ruvia::listener_dispatch::request_stream});
        const std::string origin = "http://127.0.0.1:" + std::to_string(port);
        ruvia::http_client client(attachment.loop(), {.base_url_ = origin});
        std::exception_ptr failure;
        try {
            co_await check_response(client, ruvia::http_protocol_version::http11);
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        co_await server.shutdown();
        attachment.request_stop();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
}

struct callback_retirement final {
    ruvia::worker_ref worker_;
    const bool& session_exited_;
    bool& retired_after_session_;

    ~callback_retirement() {
        retired_after_session_ = worker_.is_current() && session_exited_;
    }
};

TEST(Ruvia, independent_server_shutdown_releases_unstarted_callbacks_on_its_loop) {
    asio::io_context io;
    auto attachment = ruvia::event_loop_attachment(io);
    const auto run = [&attachment]() -> ruvia::task<void> {
        const auto loop = attachment.loop();
        bool callback_retired = false;
        const bool no_pending_session = true;
        auto retirement = std::make_unique<callback_retirement>(loop.worker(), no_pending_session, callback_retired);
        ruvia::http_server server(loop, {.request_stream_ = [retirement = std::move(retirement)](ruvia::request_stream& stream) {
            return answer(stream);
        }});
        co_await server.shutdown();
        EXPECT_TRUE(callback_retired);
        attachment.request_stop();
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
}

TEST(Ruvia, independent_server_loop_retirement_joins_pending_adopted_connection) {
    asio::io_context io;
    auto attachment = ruvia::event_loop_attachment(io);
    asio::ip::tcp::acceptor acceptor(io, {asio::ip::address_v4::loopback(), 0});
    asio::ip::tcp::socket peer(io);
    peer.connect(acceptor.local_endpoint());
    auto accepted = acceptor.accept();
    bool cancelled = false;
    bool token_stopped = false;
    bool callback_retired = false;
    const auto run = [&]() -> ruvia::task<void> {
        const auto loop_for_worker = attachment.loop();
        const auto& worker = loop_for_worker.worker();
        ruvia::worker_signal entered(worker);
        auto retirement = std::make_unique<callback_retirement>(worker, token_stopped, callback_retired);
        ruvia::http_server server(attachment.loop(), {.connection_ = [retirement = std::move(retirement), &entered, &cancelled, &token_stopped](ruvia::server_connection& connection) -> ruvia::task<void> {
            entered.notify();
            try {
                (void)co_await connection.read();
            } catch (const std::system_error&) {
                cancelled = true;
            }
            token_stopped = connection.stop_token().stop_requested();
        }});
        co_await server.add_connection_service({.address_ = "127.0.0.1", .http_ = acceptor.local_endpoint().port(), .dispatch_ = ruvia::listener_dispatch::connection});
        co_await server.start();
        server.adopt({.address_ = "127.0.0.1", .port_ = acceptor.local_endpoint().port()}, accepted.release());
        co_await entered.wait();
        attachment.request_stop();
        co_await server.shutdown();
        EXPECT_EQ(server.stats().active_connections_, 0);
        EXPECT_TRUE(callback_retired);
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
    EXPECT_TRUE(cancelled);
    EXPECT_TRUE(token_stopped);
    EXPECT_FALSE(attachment.valid());
}

TEST(Ruvia, independent_server_cold_runtime_addition_owns_configuration) {
    asio::io_context io;
    auto attachment = ruvia::event_loop_attachment(io);
    ruvia::test::tcp_port_reservation port(io);
    const auto run = [&]() -> ruvia::task<void> {
        ruvia::http_server server(attachment.loop(), {.request_stream_ = &answer});
        co_await server.start();
        std::string address = "127.0.0.1";
        ruvia::listen_config config{.address_ = address, .http_ = port.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream};
        auto addition = server.add_listener(config);
        address.assign("not-an-address");
        config.http_.reset();
        co_await std::move(addition);
        EXPECT_THROW(server.append_listener(config), std::logic_error);
        const std::string origin = "http://127.0.0.1:" + std::to_string(port.endpoint().port());
        ruvia::http_client client(attachment.loop(), {.base_url_ = origin});
        std::exception_ptr failure;
        try {
            co_await check_response(client, ruvia::http_protocol_version::http11);
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        co_await server.shutdown();
        attachment.request_stop();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
}

TEST(Ruvia, independent_server_discarded_cold_addition_closes_inherited_socket) {
    asio::io_context io;
    auto attachment = ruvia::event_loop_attachment(io);
    asio::ip::tcp::acceptor inherited(io, {asio::ip::address_v4::loopback(), 0});
    const auto endpoint = inherited.local_endpoint();
    const auto socket = inherited.release();
    ruvia::http_server server(attachment.loop(), {.request_stream_ = &answer});
    {
        auto discarded = server.add_listener({.address_ = "127.0.0.1", .http_ = endpoint.port(), .dispatch_ = ruvia::listener_dispatch::request_stream, .inherited_sockets_ = ruvia::listener_sockets{.http_ = {socket}}});
        asio::ip::tcp::acceptor competing(io);
        competing.open(asio::ip::tcp::v4());
        std::error_code error;
        competing.bind(endpoint, error);
        EXPECT_EQ(error, asio::error::address_in_use);
    }
    asio::ip::tcp::acceptor replacement(io);
    replacement.open(asio::ip::tcp::v4());
    std::error_code error;
    replacement.bind(endpoint, error);
    EXPECT_FALSE(error);
    const auto shutdown = [&]() -> ruvia::task<void> {
        co_await server.shutdown();
        attachment.request_stop();
    };
    auto completed = attachment.loop().submit(shutdown()).take_value();
    attachment.run();
    std::move(completed).take_value();
}

TEST(Ruvia, independent_server_rejected_handoff_does_not_release_staged_listener) {
    asio::io_context io;
    auto attachment = ruvia::event_loop_attachment(io);
    asio::ip::tcp::acceptor acceptor(io, {asio::ip::address_v4::loopback(), 0});
    const auto endpoint = acceptor.local_endpoint();
    ruvia::listen_config inherited{.address_ = "127.0.0.1", .http_ = endpoint.port()};
    auto& sockets = inherited.inherited_sockets_.emplace().http_;
    sockets.resize(1);
    sockets.front() = acceptor.release();
    ruvia::http_server server(attachment.loop(), {.request_stream_ = &answer});
    server.append_listener(inherited);

    EXPECT_THROW((void)server.add_connection_service(inherited), std::invalid_argument);
    asio::ip::tcp::acceptor competing(io);
    competing.open(asio::ip::tcp::v4());
    std::error_code error;
    competing.bind(endpoint, error);
    EXPECT_EQ(error, asio::error::address_in_use);

    server.clear_listeners();
    asio::ip::tcp::acceptor replacement(io);
    replacement.open(asio::ip::tcp::v4());
    replacement.bind(endpoint, error);
    EXPECT_FALSE(error);
}

TEST(Ruvia, independent_server_cold_shutdown_joins_after_host_destruction) {
    asio::io_context io;
    auto attachment = ruvia::event_loop_attachment(io);
    asio::ip::tcp::acceptor acceptor(io, {asio::ip::address_v4::loopback(), 0});
    asio::ip::tcp::socket peer(io);
    peer.connect(acceptor.local_endpoint());
    auto accepted = acceptor.accept();
    bool retired = false;
    const auto run = [&]() -> ruvia::task<void> {
        const auto loop_for_worker = attachment.loop();
        const auto worker = loop_for_worker.worker();
        ruvia::worker_signal entered(worker);
        auto server = std::make_unique<ruvia::http_server>(attachment.loop(), ruvia::http_server_callbacks{.connection_ = [&](ruvia::server_connection& connection) -> ruvia::task<void> {
            struct retirement final {
                bool& retired_;
                ~retirement() {
                    retired_ = true;
                }
            } retire{retired};
            entered.notify();
            try {
                (void)co_await connection.read();
            } catch (const std::system_error&) {
            }
        }});
        co_await server->add_connection_service({.address_ = "127.0.0.1", .http_ = acceptor.local_endpoint().port(), .dispatch_ = ruvia::listener_dispatch::connection});
        co_await server->start();
        server->adopt({.address_ = "127.0.0.1", .port_ = acceptor.local_endpoint().port()}, accepted.release());
        co_await entered.wait();
        auto shutdown = server->shutdown();
        server.reset();
        co_await std::move(shutdown);
        EXPECT_TRUE(retired);
        const auto loop = attachment.loop();
        EXPECT_TRUE(loop.worker().accepting());
        attachment.request_stop();
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
    EXPECT_TRUE(retired);
}

TEST(Ruvia, independent_server_prepared_batch_cancel_and_shutdown_are_owning_transactions) {
    asio::io_context io;
    auto attachment = ruvia::event_loop_attachment(io);
    const auto loop_for_worker = attachment.loop();
    const auto worker = loop_for_worker.worker();
    ruvia::test::tcp_port_reservation port(io), second(io);
    unsigned calls = 0;
    bool published = false;
    const auto run = [&]() -> ruvia::task<void> {
        ruvia::http_server server(attachment.loop(), {.request_stream_ = [&](ruvia::request_stream& stream) -> ruvia::task<void> {
            EXPECT_TRUE(published);
            ++calls;
            co_await answer(stream);
        }});
        co_await server.start();
        const ruvia::listen_config config{.address_ = "127.0.0.1", .http_ = port.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream};
        const std::array configs{config, ruvia::listen_config{.address_ = "127.0.0.1", .http_ = second.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream}};
        auto cancelled = co_await server.prepare_listeners(configs);
        co_await std::move(cancelled).cancel();
        auto prepared = co_await server.prepare_listeners(configs);
        std::array<asio::ip::tcp::socket, 2> peers{asio::ip::tcp::socket(io), asio::ip::tcp::socket(io)};
        const std::array endpoints{port.endpoint(), second.endpoint()};
        constexpr std::string_view head = "GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
        for (std::size_t index = 0; index != peers.size(); ++index) {
            peers[index].connect(endpoints[index]);
            asio::write(peers[index], asio::buffer(head));
        }
        (void)co_await ruvia::sleep_for(worker, 1ms);
        EXPECT_EQ(calls, 0U);
        published = true;
        co_await std::move(prepared).activate();
        for (auto& peer : peers) {
            std::array<char, 512> bytes{};
            const auto received = co_await ruvia::async_asio<std::size_t>([&](auto completion) {
                asio::async_read(peer, asio::buffer(bytes), asio::transfer_at_least(16), std::move(completion));
            });
            EXPECT_FALSE(received.code());
            EXPECT_NE(std::string_view(bytes.data(), received.value()).find(" 200 "), std::string_view::npos);
        }
        EXPECT_EQ(calls, 2U);
        co_await server.remove_listener({.address_ = "127.0.0.1", .port_ = port.endpoint().port()}, {.close_connections_ = true});
        co_await server.remove_listener({.address_ = "127.0.0.1", .port_ = second.endpoint().port()}, {.close_connections_ = true});
        auto pending = co_await server.prepare_listeners(configs);
        co_await server.shutdown();
        bool rejected = false;
        try {
            co_await std::move(pending).activate();
        } catch (const std::logic_error&) {
            rejected = true;
        }
        EXPECT_TRUE(rejected);
        attachment.request_stop();
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
}

TEST(Ruvia, independent_server_ipv6_only_rejects_ipv4_and_mismatched_inherited_socket) {
    asio::io_context io;
    asio::ip::tcp::acceptor inherited(io);
    std::error_code error;
    inherited.open(asio::ip::tcp::v6(), error);
    if (error == asio::error::address_family_not_supported) {
        GTEST_SKIP() << "IPv6 is unavailable";
    }
    ASSERT_FALSE(error);
    inherited.set_option(asio::ip::v6_only(true));
    inherited.bind({asio::ip::address_v6::loopback(), 0});
    inherited.listen();
    const auto port = inherited.local_endpoint().port();
    auto attachment = ruvia::event_loop_attachment(io);
    ruvia::http_server server(attachment.loop(), {.request_stream_ = &answer});
    std::array mismatched{ruvia::listen_config{.address_ = "::1", .ipv6_only_ = false, .http_ = port, .dispatch_ = ruvia::listener_dispatch::request_stream}};
    auto& sockets = mismatched.front().inherited_sockets_.emplace().http_;
    sockets.resize(1);
    sockets.front() = inherited.release();
    EXPECT_THROW((void)server.prepare_listeners(mismatched), std::invalid_argument);
    asio::ip::tcp::acceptor released(io);
    released.open(asio::ip::tcp::v6());
    released.set_option(asio::ip::v6_only(true));
    released.bind({asio::ip::address_v6::loopback(), port});
    const auto run = [&]() -> ruvia::task<void> {
        co_await server.start();
        bool rejected = false;
        try {
            const std::array ipv4{ruvia::listen_config{.address_ = "127.0.0.1", .ipv6_only_ = true, .http_ = port, .dispatch_ = ruvia::listener_dispatch::request_stream}};
            auto invalid = co_await server.prepare_listeners(ipv4);
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
        EXPECT_TRUE(rejected);
        released.listen();
        std::array inherited_config{ruvia::listen_config{.address_ = "::1", .ipv6_only_ = true, .http_ = port, .dispatch_ = ruvia::listener_dispatch::request_stream}};
        inherited_config.front().inherited_sockets_.emplace().http_.push_back(released.release());
        auto matching = co_await server.prepare_listeners(inherited_config);
        co_await std::move(matching).activate();
        const std::string origin = "http://[::1]:" + std::to_string(port);
        ruvia::http_client client(attachment.loop(), {.base_url_ = origin});
        co_await check_response(client, ruvia::http_protocol_version::http11);
        co_await client.shutdown();
        co_await server.shutdown();
        attachment.request_stop();
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
}

#if defined(RUVIA_ENABLE_HTTP3)
TEST(Ruvia, independent_server_ipv6_only_validates_inherited_quic_socket_before_loading_tls) {
    asio::io_context io;
    asio::ip::udp::socket socket(io);
    std::error_code error;
    socket.open(asio::ip::udp::v6(), error);
    if (error == asio::error::address_family_not_supported) {
        GTEST_SKIP() << "IPv6 is unavailable";
    }
    ASSERT_FALSE(error);
    socket.set_option(asio::ip::v6_only(false));
    socket.bind({asio::ip::address_v6::any(), 0});
    const auto endpoint = socket.local_endpoint();
    ruvia::test::tls_identity identity("localhost");
    auto attachment = ruvia::event_loop_attachment(io);
    ruvia::http_server server(attachment.loop(), {.request_stream_ = &answer});
    const auto shutdown = [&]() -> ruvia::task<void> {
        co_await server.start();
        bool rejected = false;
        std::exception_ptr failure;
        try {
            std::array quic{ruvia::listen_config{.address_ = "::", .ipv6_only_ = true, .https_ = endpoint.port(), .http3_ = endpoint.port(), .dispatch_ = ruvia::listener_dispatch::request_stream}};
            quic.front().tls_.identities_ = ruvia::tls_fixed_identities{.primary_ = {.certificate_chain_file_ = identity.ca_file_, .private_key_file_ = identity.private_key_file()}};
            quic.front().inherited_sockets_.emplace().http3_.push_back(socket.release());
            auto prepared = co_await server.prepare_listeners(quic);
        } catch (const std::invalid_argument&) {
            rejected = true;
        } catch (...) {
            failure = std::current_exception();
        }
        EXPECT_TRUE(rejected);
        asio::ip::udp::socket replacement(io);
        replacement.open(asio::ip::udp::v6());
        replacement.bind(endpoint);
        co_await server.shutdown();
        attachment.request_stop();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    auto root = attachment.loop().submit(shutdown()).take_value();
    attachment.run();
    std::move(root).take_value();
}
#endif

}  // namespace standalone_server_test

namespace request_stream_files_test {
using namespace std::chrono_literals;
namespace fs = std::filesystem;

template <typename root_type>
concept accepts_static_root = requires(ruvia::request_stream& stream, root_type&& root) { stream.static_file(std::forward<root_type>(root), ruvia::static_file_response_options{}); };

template <typename root_type>
concept accepts_default_static_root = requires(ruvia::request_stream& stream, root_type&& root) { stream.static_file(std::forward<root_type>(root)); };

static_assert(accepts_static_root<ruvia::static_root_snapshot&>);
static_assert(accepts_static_root<const ruvia::static_root_snapshot&>);
static_assert(!accepts_static_root<ruvia::static_root_snapshot>);
static_assert(!accepts_static_root<const ruvia::static_root_snapshot>);
// The options naming the file are required, as on context::static_file().
static_assert(!accepts_default_static_root<ruvia::static_root_snapshot&>);
static_assert(!accepts_default_static_root<const ruvia::static_root_snapshot&>);

void write_file(const fs::path& path, std::string_view bytes) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.exceptions(std::ios::badbit | std::ios::failbit);
    output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

std::string representation() {
    std::string bytes(100 * 1024 + 17, '\0');
    for (std::size_t index = 0; index < bytes.size(); ++index) {
        bytes[index] = static_cast<char>('a' + index % 23);
    }
    return bytes;
}

template <typename check_type>
void with_server(ruvia::request_stream_callback callback, check_type check) {
    asio::io_context io;
    ruvia::blocking_pool pool({.thread_count_ = 2, .queue_capacity_ = 16});
    auto attachment = ruvia::event_loop_attachment(io, {.blocking_pool_ = &pool});
    ruvia::test::tcp_port_reservation port(io);
    const auto run = [&]() -> ruvia::task<void> {
        ruvia::http_server server(attachment.loop(), {.request_stream_ = std::move(callback)});
        server.append_listener({.address_ = "127.0.0.1", .http_ = port.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});
        const std::string origin = "http://127.0.0.1:" + std::to_string(port.endpoint().port());
        ruvia::http_client client(attachment.loop(), {.base_url_ = origin, .versions_ = ruvia::http_client_versions{.http2_ = false}});
        std::exception_ptr failure;
        try {
            co_await server.start();
            co_await check(client, server);
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        co_await server.shutdown();
        EXPECT_EQ(server.stats().active_connections_, 0);
        attachment.request_stop();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
    pool.request_stop();
    pool.join();
    EXPECT_EQ(pool.stats().queued_, 0);
    EXPECT_EQ(pool.stats().running_, 0);
}

ruvia::task<void> expect_file_responses(ruvia::http_client& client, std::string_view bytes, std::string_view target) {
    auto full = unwrap_client(co_await client.executor().get(target).send());
    EXPECT_EQ(full.status(), ruvia::http_status::ok);
    EXPECT_EQ(full.header("content-type"), std::optional<std::string_view>("application/octet-stream"));
    EXPECT_EQ(full.header("content-length"), std::optional<std::string_view>(std::to_string(bytes.size())));
    EXPECT_FALSE(full.header("content-range").has_value());
    EXPECT_EQ(full.header("x-file"), std::optional<std::string_view>("retained"));
    EXPECT_EQ(full.header("set-cookie"), std::optional<std::string_view>("file=retained; Path=/"));
    const std::string etag(full.header("etag").value_or(""));
    EXPECT_FALSE(etag.empty());
    const auto body = unwrap_client(co_await full.bytes());
    EXPECT_EQ(body.text(), bytes);

    auto head = unwrap_client(co_await client.executor().head(target).send());
    EXPECT_EQ(head.status(), ruvia::http_status::ok);
    EXPECT_EQ(head.header("content-type"), full.header("content-type"));
    EXPECT_EQ(head.header("etag"), std::optional<std::string_view>(etag));
    EXPECT_EQ(head.header("content-length"), std::optional<std::string_view>(std::to_string(bytes.size())));
    EXPECT_TRUE(unwrap_client(co_await head.bytes()).empty());

    auto unchanged = unwrap_client(co_await client.executor().get(target).set_header("if-none-match", etag).send());
    EXPECT_EQ(unchanged.status(), ruvia::http_status::not_modified);
    EXPECT_EQ(unchanged.header("etag"), std::optional<std::string_view>(etag));
    EXPECT_FALSE(unchanged.header("content-type").has_value());
    EXPECT_FALSE(unchanged.header("content-range").has_value());
    EXPECT_TRUE(unwrap_client(co_await unchanged.bytes()).empty());

    auto partial = unwrap_client(co_await client.executor().get(target).set_header("range", "bytes=7-19").send());
    EXPECT_EQ(partial.status(), ruvia::http_status::partial_content);
    EXPECT_EQ(partial.header("content-type"), std::optional<std::string_view>("application/octet-stream"));
    EXPECT_EQ(partial.header("content-length"), std::optional<std::string_view>("13"));
    EXPECT_EQ(partial.header("content-range"), std::optional<std::string_view>("bytes 7-19/" + std::to_string(bytes.size())));
    const auto partial_body = unwrap_client(co_await partial.bytes());
    EXPECT_EQ(partial_body.text(), bytes.substr(7, 13));

    auto multipart = unwrap_client(co_await client.executor().get(target).set_header("range", "bytes=3-8,90000-90009").send());
    EXPECT_EQ(multipart.status(), ruvia::http_status::partial_content);
    EXPECT_TRUE(multipart.header("content-type").value_or("").starts_with("multipart/byteranges; boundary="));
    EXPECT_FALSE(multipart.header("content-range").has_value());
    const auto parts = unwrap_client(co_await multipart.bytes());
    EXPECT_EQ(multipart.header("content-length"), std::optional<std::string_view>(std::to_string(parts.size())));
    EXPECT_NE(parts.text().find("Content-Type: application/octet-stream\r\n"), std::string_view::npos);
    EXPECT_NE(parts.text().find("Content-Range: bytes 3-8/102417"), std::string_view::npos);
    EXPECT_NE(parts.text().find("Content-Range: bytes 90000-90009/102417"), std::string_view::npos);
    EXPECT_NE(parts.text().find(bytes.substr(3, 6)), std::string_view::npos);
    EXPECT_NE(parts.text().find(bytes.substr(90000, 10)), std::string_view::npos);
}

// A default-status head must not replace the file factory's 206 or 304.
const std::array<ruvia::http_header_view, 2> metadata_headers{{{"x-file", "retained"}, {"set-cookie", "file=retained; Path=/"}}};

TEST(Ruvia, independent_request_stream_submits_complete_file_and_multipart_responses) {
    const ruvia::test::scoped_temp_directory directory("ruvia-request-stream-file");
    const auto path = directory.path() / "file.bin";
    const auto empty_path = directory.path() / "empty.bin";
    const auto bytes = representation();
    write_file(path, bytes);
    write_file(empty_path, "");
    with_server([&](ruvia::request_stream& stream) -> ruvia::task<void> {
        const ruvia::response_options metadata{.headers_ = metadata_headers};
        auto caller_path = stream.request().path() == "/empty" ? empty_path : path;
        std::string type = "application/octet-stream";
        auto pending = stream.file({.path_ = caller_path, .content_type_ = type}, metadata);
        caller_path = directory.path() / "missing";
        type = "invalid/later";
        auto response = co_await std::move(pending);
        if (response.status() == ruvia::http_status::not_modified) {
            EXPECT_FALSE(response.header("Content-Type").has_value());
        } else if (response.has_multipart_file_body()) {
            EXPECT_TRUE(response.header("Content-Type").value_or("").starts_with("multipart/byteranges; boundary="));
        } else {
            EXPECT_EQ(response.header("Content-Type"), std::optional<std::string_view>("application/octet-stream"));
        }
        stream.respond(std::move(response));
        EXPECT_FALSE(stream.stream().committed());
    }, [&](ruvia::http_client& client, ruvia::http_server&) -> ruvia::task<void> {
        co_await expect_file_responses(client, bytes, "/file");
        auto empty = unwrap_client(co_await client.executor().get("/empty").set_header("range", "bytes=-1").send());
        EXPECT_EQ(empty.status(), ruvia::http_status::ok);
        EXPECT_FALSE(empty.header("content-range").has_value());
        EXPECT_TRUE(unwrap_client(co_await empty.bytes()).empty());
    });
}

TEST(Ruvia, independent_request_stream_static_root_rejects_paths_and_changed_identity) {
    const ruvia::test::scoped_temp_directory directory("ruvia-request-stream-static");
    const auto path = directory.path() / "file.bin";
    const auto replacement = directory.path() / "replacement.bin";
    const auto bytes = representation();
    write_file(path, bytes);
    write_file(replacement, std::string(bytes.size(), 'z'));
    ruvia::static_root_snapshot root(directory.path(), {.default_content_type_ = "application/octet-stream", .file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::all}});
    with_server([&](ruvia::request_stream& stream) -> ruvia::task<void> {
        const ruvia::response_options metadata{.headers_ = metadata_headers};
        const auto target = stream.request().path();
        if (target == "/deny") {
            stream.respond(co_await stream.static_file(root, {.relative_path_ = "../file.bin"}, metadata));
        } else if (target == "/absolute") {
            stream.respond(co_await stream.static_file(root, {.relative_path_ = "/file.bin"}, metadata));
        } else if (target == "/unindexed") {
            stream.respond(co_await stream.static_file(root, {.relative_path_ = "later.bin"}, metadata));
        } else {
            std::string relative = "file.bin";
            auto pending = stream.static_file(root, {.relative_path_ = relative}, metadata);
            relative = "missing.bin";
            stream.respond(co_await std::move(pending));
        }
    }, [&](ruvia::http_client& client, ruvia::http_server&) -> ruvia::task<void> {
        co_await expect_file_responses(client, bytes, "/static");
        for (const auto target : {"/deny", "/absolute"}) {
            auto denied = unwrap_client(co_await client.executor().get(target).send());
            EXPECT_EQ(denied.status(), ruvia::http_status::forbidden);
            (void)unwrap_client(co_await denied.bytes());
        }
        write_file(directory.path() / "later.bin", "not indexed");
        auto missing = unwrap_client(co_await client.executor().get("/unindexed").send());
        EXPECT_EQ(missing.status(), ruvia::http_status::not_found);
        (void)unwrap_client(co_await missing.bytes());
        fs::rename(path, directory.path() / "original.bin");
        fs::rename(replacement, path);
        auto changed = unwrap_client(co_await client.executor().head("/static").send());
        EXPECT_EQ(changed.status(), ruvia::http_status::internal_server_error);
        EXPECT_TRUE(unwrap_client(co_await changed.bytes()).empty());
        auto stale = unwrap_client(co_await client.executor().get("/static").send());
        EXPECT_EQ(stale.status(), ruvia::http_status::internal_server_error);
        (void)unwrap_client(co_await stale.bytes());
    });
}

#ifndef _WIN32
// As in the shared file-transfer regression, moving a parent directory leaves
// the opened file's change time intact; moving the file itself does not.
// Windows does not permit this directory move while the file is open.
TEST(Ruvia, independent_request_stream_reuses_open_file_after_path_replacement) {
    const ruvia::test::scoped_temp_directory directory("ruvia-request-stream-open");
    const auto bytes = representation();
    const auto single = directory.path() / "single" / "file.bin";
    const auto partial = directory.path() / "partial" / "file.bin";
    const auto multiple = directory.path() / "multiple" / "file.bin";
    fs::create_directory(single.parent_path());
    fs::create_directory(partial.parent_path());
    fs::create_directory(multiple.parent_path());
    write_file(single, bytes);
    write_file(partial, bytes);
    write_file(multiple, bytes);
    with_server([&](ruvia::request_stream& stream) -> ruvia::task<void> {
        const auto target = stream.request().path();
        const auto path = target == "/single" ? single : (target == "/partial" ? partial : multiple);
        auto response = co_await stream.file({.path_ = path});
        EXPECT_TRUE(response.has_file_representation());
        const auto replaced = co_await stream.run_blocking([path, bytes] {
            fs::rename(path.parent_path(), fs::path(path.parent_path()).concat(".opened"));
            fs::create_directory(path.parent_path());
            write_file(path, std::string(bytes.size(), 'Z'));
        });
        EXPECT_EQ(replaced.status(), ruvia::blocking_status::completed);
        replaced.value();
        stream.respond(std::move(response));
    }, [&](ruvia::http_client& client, ruvia::http_server&) -> ruvia::task<void> {
        auto single_response = unwrap_client(co_await client.executor().get("/single").send());
        EXPECT_EQ(single_response.status(), ruvia::http_status::ok);
        const auto single_body = unwrap_client(co_await single_response.bytes());
        EXPECT_EQ(single_body.text(), bytes);
        auto partial_response = unwrap_client(co_await client.executor().get("/partial").set_header("range", "bytes=7-19").send());
        EXPECT_EQ(partial_response.status(), ruvia::http_status::partial_content);
        EXPECT_EQ(partial_response.header("content-range"), std::optional<std::string_view>("bytes 7-19/102417"));
        const auto partial_body = unwrap_client(co_await partial_response.bytes());
        EXPECT_EQ(partial_body.text(), std::string_view(bytes).substr(7, 13));
        auto multiple_response = unwrap_client(co_await client.executor().get("/multiple").set_header("range", "bytes=0-9,90000-90009").send());
        EXPECT_EQ(multiple_response.status(), ruvia::http_status::partial_content);
        const auto parts = unwrap_client(co_await multiple_response.bytes());
        EXPECT_NE(parts.text().find(bytes.substr(0, 10)), std::string_view::npos);
        EXPECT_NE(parts.text().find(bytes.substr(90000, 10)), std::string_view::npos);
        EXPECT_EQ(parts.text().find(std::string(10, 'Z')), std::string_view::npos);
    });
}
#endif

TEST(Ruvia, independent_request_stream_revalidates_open_files_before_sending_their_head) {
    const ruvia::test::scoped_temp_directory directory("ruvia-request-stream-changed");
    const auto bytes = representation();
    for (const auto name : {"file-full.bin", "file-multiple.bin", "static-full.bin", "static-multiple.bin"}) {
        write_file(directory.path() / name, bytes);
    }
    ruvia::static_root_snapshot root(directory.path(), {.file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::all}});
    with_server([&](ruvia::request_stream& stream) -> ruvia::task<void> {
        const std::string relative(stream.request().path().substr(1));
        const auto path = directory.path() / relative;
        auto response = relative.starts_with("static-") ? co_await stream.static_file(root, {.relative_path_ = relative}) : co_await stream.file({.path_ = path});
        EXPECT_TRUE(response.has_file_representation());
        // Keep the opened inode, but invalidate its framed size. Even a range
        // that still fits must fail validation before any multipart boundary
        // or success head leaves the server.
        const auto changed = co_await stream.run_blocking([path, size = bytes.size()] {
            write_file(path, std::string(size + 1, 'Z'));
        });
        EXPECT_EQ(changed.status(), ruvia::blocking_status::completed);
        changed.value();
        stream.respond(std::move(response));
    }, [](ruvia::http_client& client, ruvia::http_server&) -> ruvia::task<void> {
        for (const auto target : {"/file-full.bin", "/file-multiple.bin", "/static-full.bin", "/static-multiple.bin"}) {
            auto request = client.executor().get(target);
            if (std::string_view(target).find("multiple") != std::string_view::npos) {
                request.set_header("range", "bytes=0-9,90000-90009");
            }
            auto response = unwrap_client(co_await std::move(request).send());
            EXPECT_EQ(response.status(), ruvia::http_status::internal_server_error);
            EXPECT_FALSE(response.header("content-range").has_value());
            const auto body = unwrap_client(co_await response.bytes());
            EXPECT_NE(body.text().find("\"code\":\"file_read_failed\""), std::string_view::npos);
            EXPECT_EQ(body.text().find(std::string(10, 'Z')), std::string_view::npos);
        }
    });
}

TEST(Ruvia, independent_request_stream_response_forms_are_mutually_exclusive_and_failures_replace_buffered_selection) {
    with_server([](ruvia::request_stream& stream) -> ruvia::task<void> {
        const auto target = stream.request().path();
        if (target == "/stream-first") {
            (void)co_await stream.stream().commit();
            ruvia::http_response rejected;
            EXPECT_THROW(stream.respond(std::move(rejected)), std::logic_error);
            co_await stream.stream().write(std::string_view("streamed"));
            co_return;
        }
        ruvia::http_response response;
        response.status(ruvia::http_status::conflict);
        response.header("x-selected", "retained");
        response.body("buffered");
        stream.respond(std::move(response));
        EXPECT_FALSE(stream.stream().committed());
        if (target == "/failure") {
            throw ruvia::http_protocol_error(ruvia::http_status::forbidden, ruvia::static_text{"forbidden"}, "replace selected response");
        }
        bool refused = false;
        try {
            if (target == "/end") {
                co_await stream.stream().finish();
            } else if (target == "/commit") {
                (void)co_await stream.stream().commit();
            } else if (target == "/tunnel") {
                (void)co_await stream.accept_tunnel();
            } else if (target == "/websocket") {
                (void)co_await stream.accept_websocket();
            } else {
                ruvia::http_response second;
                stream.respond(std::move(second));
            }
        } catch (const std::logic_error&) {
            refused = true;
        }
        EXPECT_TRUE(refused);
        EXPECT_FALSE(stream.stream().committed());
    }, [](ruvia::http_client& client, ruvia::http_server&) -> ruvia::task<void> {
        for (const auto target : {"/commit", "/end", "/twice", "/tunnel", "/websocket"}) {
            auto request = client.executor().get(target);
            if (std::string_view(target) == "/tunnel" || std::string_view(target) == "/websocket") {
                request.set_header("connection", "Upgrade");
                request.set_header("upgrade", std::string_view(target) == "/websocket" ? "websocket" : "test");
                request.set_header("sec-websocket-key", "dGhlIHNhbXBsZSBub25jZQ==");
                request.set_header("sec-websocket-version", "13");
            }
            auto response = unwrap_client(co_await std::move(request).send());
            EXPECT_EQ(response.status(), ruvia::http_status::conflict);
            EXPECT_EQ(response.header("x-selected"), std::optional<std::string_view>("retained"));
            const auto body = unwrap_client(co_await response.bytes());
            EXPECT_EQ(body.text(), "buffered");
        }
        auto failure = unwrap_client(co_await client.executor().get("/failure").send());
        EXPECT_EQ(failure.status(), ruvia::http_status::forbidden);
        EXPECT_FALSE(failure.header("x-selected").has_value());
        (void)unwrap_client(co_await failure.bytes());
        auto streamed = unwrap_client(co_await client.executor().get("/stream-first").send());
        EXPECT_EQ(streamed.status(), ruvia::http_status::ok);
        const auto streamed_body = unwrap_client(co_await streamed.bytes());
        EXPECT_EQ(streamed_body.text(), "streamed");
    });
}

TEST(Ruvia, independent_request_stream_retires_unstarted_file_and_accept_tasks_with_callback) {
    const ruvia::test::scoped_temp_directory directory("ruvia-request-stream-cold");
    const auto path = directory.path() / "cold.bin";
    write_file(path, "cold");
    ruvia::static_root_snapshot root(directory.path(), {.file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::all}});
    std::array<std::optional<ruvia::task<ruvia::http_response>>, 2> files;
    std::optional<ruvia::task<ruvia::http_tunnel*>> tunnel;
    std::optional<ruvia::task<ruvia::websocket_accept_result>> websocket;
    with_server([&](ruvia::request_stream& stream) -> ruvia::task<void> {
        files[0].emplace(stream.file({.path_ = path}));
        files[1].emplace(stream.static_file(root, {.relative_path_ = "cold.bin"}));
        tunnel.emplace(stream.accept_tunnel());
        websocket.emplace(stream.accept_websocket());
        ruvia::http_response response;
        response.body("no cold operation started");
        stream.respond(std::move(response));
        co_return;
    }, [&](ruvia::http_client& client, ruvia::http_server&) -> ruvia::task<void> {
        auto response = unwrap_client(co_await client.executor().get("/cold").send());
        EXPECT_EQ(response.status(), ruvia::http_status::ok);
        const auto body = unwrap_client(co_await response.bytes());
        EXPECT_EQ(body.text(), "no cold operation started");
        for (auto& file : files) {
            bool expired = false;
            try {
                (void)co_await std::move(*file);
            } catch (const std::logic_error&) {
                expired = true;
            }
            EXPECT_TRUE(expired);
            file.reset();
        }
        bool tunnel_expired = false;
        try {
            (void)co_await std::move(*tunnel);
        } catch (const std::logic_error&) {
            tunnel_expired = true;
        }
        EXPECT_TRUE(tunnel_expired);
        tunnel.reset();
        bool websocket_expired = false;
        try {
            (void)co_await std::move(*websocket);
        } catch (const std::logic_error&) {
            websocket_expired = true;
        }
        EXPECT_TRUE(websocket_expired);
        websocket.reset();
    });
}

}  // namespace request_stream_files_test

#ifndef _WIN32
namespace request_stream_files_test {
int releases{};
void release_counted_file(ruvia::http_response_file_descriptor::native_type native) noexcept {
    ++releases;
    ::close(static_cast<int>(native));
}

ruvia::http_response counted_file(ruvia::request_stream&, const fs::path& path) {
    const auto native = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (native < 0) {
        throw std::runtime_error("cannot open counted response file");
    }
    ruvia::http_response_file_descriptor opened(static_cast<std::uintptr_t>(native), &release_counted_file);
    ruvia::http_response response;
    response.file_body(path.native(), ruvia::http_file_slice{.size_ = 4, .offset_ = 0, .length_ = 4}, ruvia::http_response_file_identity::unchecked(), std::move(opened));
    return response;
}

TEST(Ruvia, independent_request_stream_releases_selected_file_exactly_once_on_error_and_shutdown) {
    const ruvia::test::scoped_temp_directory directory("ruvia-request-stream-release");
    const auto path = directory.path() / "owned.bin";
    write_file(path, "file");
    releases = 0;
    asio::io_context io;
    auto attachment = ruvia::event_loop_attachment(io);
    ruvia::test::tcp_port_reservation port(io);
    const auto run = [&]() -> ruvia::task<void> {
        const auto loop_for_worker = attachment.loop();
        const auto worker = loop_for_worker.worker();
        ruvia::worker_signal selected(worker);
        ruvia::http_server server(attachment.loop(), {.request_stream_ = [&](ruvia::request_stream& stream) -> ruvia::task<void> {
            stream.respond(counted_file(stream, path));
            if (stream.request().path() == "/error") {
                throw ruvia::http_protocol_error(ruvia::http_status::conflict, ruvia::static_text{"conflict"}, "release file");
            }
            selected.notify();
            EXPECT_EQ(co_await ruvia::sleep_for(stream.worker(), 10s, stream.stop_token()), ruvia::sleep_status::cancelled);
        }});
        server.append_listener({.address_ = "127.0.0.1", .http_ = port.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});
        const std::string origin = "http://127.0.0.1:" + std::to_string(port.endpoint().port());
        ruvia::http_client client(attachment.loop(), {.base_url_ = origin, .versions_ = ruvia::http_client_versions{.http2_ = false}});
        std::exception_ptr failure;
        try {
            co_await server.start();
            auto error = unwrap_client(co_await client.executor().get("/error").send());
            EXPECT_EQ(error.status(), ruvia::http_status::conflict);
            (void)unwrap_client(co_await error.bytes());
            EXPECT_EQ(releases, 1);
            asio::ip::tcp::socket peer(io);
            auto connected = co_await ruvia::async_asio([&](auto completion) {
                peer.async_connect({asio::ip::address_v4::loopback(), port.endpoint().port()}, std::move(completion));
            });
            if (connected.code()) {
                throw std::system_error(connected.code());
            }
            const std::string request = "GET /cancel HTTP/1.1\r\nHost: localhost\r\n\r\n";
            auto sent = co_await ruvia::async_asio<std::size_t>([&](auto completion) {
                asio::async_write(peer, asio::buffer(request), std::move(completion));
            });
            if (sent.code()) {
                throw std::system_error(sent.code());
            }
            co_await selected.wait();
            EXPECT_EQ(releases, 1);
            co_await server.shutdown();
            EXPECT_EQ(releases, 2);
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        co_await server.shutdown();
        EXPECT_EQ(server.stats().active_connections_, 0);
        attachment.request_stop();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
    EXPECT_EQ(releases, 2);
}

}  // namespace request_stream_files_test
#endif

namespace {

template <typename host_type>
concept allows_rvalue_worker_only_blocking = requires(host_type&& host) {
    std::move(host).run_blocking([] {
        return 1;
    }, ruvia::blocking_cancellation::worker_only);
};
template <typename host_type>
concept allows_rvalue_worker_only_blocking_joined = requires(host_type&& host) {
    std::move(host).run_blocking_joined([] {
        return 1;
    }, ruvia::blocking_cancellation::worker_only);
};

static_assert(!allows_rvalue_worker_only_blocking<ruvia::context>);
static_assert(!allows_rvalue_worker_only_blocking_joined<ruvia::context>);
static_assert(!allows_rvalue_worker_only_blocking<ruvia::request_stream>);
static_assert(!allows_rvalue_worker_only_blocking_joined<ruvia::request_stream>);

}  // namespace

TEST(Ruvia, independent_http_server_and_client_honor_proxy_preserve_utf8_target_policy) {
    constexpr std::string_view utf8_target = "/\xE6\x96\x87\xE6\xA1\xA3/[v1]?k=\xE5\x80\xBC|2";
    constexpr std::string_view redirect_source = "/\xE8\xB7\xB3\xE8\xBD\xAC/[0]";
    constexpr std::string_view redirect_dest = "/\xE7\x9B\xAE\xE6\xA0\x87/[v2]?ok=1";

    asio::io_context io;
    auto attachment = ruvia::event_loop_attachment(io);
    ruvia::test::tcp_port_reservation port(io);

    EXPECT_THROW((void)ruvia::http_server(attachment.loop(), {}, {.request_target_policy_ = static_cast<ruvia::http_request_target_policy>(99)}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::http_client(attachment.loop(), {.base_url_ = "http://127.0.0.1:80", .request_target_policy_ = static_cast<ruvia::http_request_target_policy>(99)}), std::invalid_argument);

    const auto run = [&]() -> ruvia::task<void> {
        ruvia::http_server server(attachment.loop(), {.request_stream_ = [&](ruvia::request_stream& stream) -> ruvia::task<void> {
            if (stream.request().target() == redirect_source) {
                ruvia::http_response redir;
                redir.status(ruvia::http_status::found);
                redir.header("Location", redirect_dest);
                stream.respond(std::move(redir));
                co_return;
            }
            stream.respond(stream.text(std::string(stream.request().target())));
        }},
            {.request_target_policy_ = ruvia::http_request_target_policy::proxy_preserve_utf8});
        server.append_listener({.address_ = "127.0.0.1", .http_ = port.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});
        const std::string origin = "http://127.0.0.1:" + std::to_string(port.endpoint().port());
        ruvia::http_client strict_client(attachment.loop(), {.base_url_ = origin, .versions_ = {.http1_ = true, .http2_ = false}});
        ruvia::http_client h1_proxy(attachment.loop(), {.base_url_ = origin, .versions_ = {.http1_ = true, .http2_ = false}, .request_target_policy_ = ruvia::http_request_target_policy::proxy_preserve_utf8});
#if defined(RUVIA_ENABLE_HTTP2)
        ruvia::http_client h2_proxy(attachment.loop(), {.base_url_ = origin, .versions_ = {.http1_ = false, .http2_ = true}, .request_target_policy_ = ruvia::http_request_target_policy::proxy_preserve_utf8});
#endif
        std::exception_ptr failure;
        try {
            co_await server.start();
            EXPECT_THROW((void)strict_client.executor().get(utf8_target), std::invalid_argument);

            auto h1_resp = unwrap_client(co_await h1_proxy.executor().get(utf8_target).send());
            EXPECT_EQ(h1_resp.status(), ruvia::http_status::ok);
            const auto h1_body = unwrap_client(co_await h1_resp.bytes());
            EXPECT_EQ(h1_body.text(), utf8_target);

            auto redir_resp = unwrap_client(co_await h1_proxy.executor().get(redirect_source).redirects(2).send());
            EXPECT_EQ(redir_resp.status(), ruvia::http_status::ok);
            const auto redir_body = unwrap_client(co_await redir_resp.bytes());
            EXPECT_EQ(redir_body.text(), redirect_dest);

#if defined(RUVIA_ENABLE_HTTP2)
            auto h2_resp = unwrap_client(co_await h2_proxy.executor().get(utf8_target).send());
            EXPECT_EQ(h2_resp.status(), ruvia::http_status::ok);
            EXPECT_EQ(h2_resp.protocol_version(), ruvia::http_protocol_version::http2);
            const auto h2_body = unwrap_client(co_await h2_resp.bytes());
            EXPECT_EQ(h2_body.text(), utf8_target);
#endif
        } catch (...) {
            failure = std::current_exception();
        }
#if defined(RUVIA_ENABLE_HTTP2)
        co_await h2_proxy.shutdown();
#endif
        co_await h1_proxy.shutdown();
        co_await strict_client.shutdown();
        co_await server.shutdown();
        attachment.request_stop();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
}

TEST(Ruvia, blocking_cancellation_worker_only_ignores_request_disconnect_and_observes_worker_stop) {
    asio::io_context io;
    ruvia::blocking_pool pool({.thread_count_ = 2, .queue_capacity_ = 16});
    auto attachment = ruvia::event_loop_attachment(io, {.blocking_pool_ = &pool});
    ruvia::test::tcp_port_reservation port(io);

    const auto run = [&]() -> ruvia::task<void> {
        const auto loop_value = attachment.loop();
        const auto worker = loop_value.worker();
        ruvia::worker_signal entered(worker);
        ruvia::worker_signal request_cancelled(worker);
        ruvia::worker_signal worker_only_finished(worker);
        ruvia::worker_signal shutdown_entered(worker);
        ruvia::worker_signal shutdown_cancelled(worker);
        std::binary_semaphore release_disconnect{0};
        std::binary_semaphore release_shutdown{0};
        std::atomic<int> disconnect_result{0};
        std::atomic<bool> worker_stop_remained_clear{false};
        std::atomic<bool> shutdown_saw_worker_stop{false};

        ruvia::router route_table(worker);
        route_table.stream("GET", "/ctx-disconnect", [&](ruvia::context& c) -> ruvia::task<void> {
            EXPECT_THROW((void)c.run_blocking([] {
                return 1;
            }, static_cast<ruvia::blocking_cancellation>(99)),
                std::invalid_argument);
            auto& writer = c.stream();
            (void)co_await writer.commit();
            const auto on_req_stop = c.stop_token().register_callback([&]() noexcept {
                if (worker.is_current()) {
                    request_cancelled.notify();
                } else {
                    (void)worker.post([&] {
                        request_cancelled.notify();
                    });
                }
            });
            auto result = co_await c.run_blocking_joined([&] {
                (void)worker.post([&] {
                    entered.notify();
                });
                release_disconnect.acquire();
                return 77;
            }, ruvia::blocking_cancellation::worker_only);
            worker_stop_remained_clear.store(!c.worker_stop_token().stop_requested(), std::memory_order_release);
            if (result.status() == ruvia::blocking_status::completed) {
                disconnect_result.store(std::move(result).take_value(), std::memory_order_release);
            }
            worker_only_finished.notify();
        });
        route_table.freeze();

        ruvia::http_server server(attachment.loop(), {.request_stream_ = [&](ruvia::request_stream& stream) -> ruvia::task<void> {
            if (stream.request().path() == "/ctx-disconnect") {
                co_await route_table.dispatch(stream);
                co_return;
            }
            if (stream.request().path() == "/worker-stop") {
                const auto result = co_await stream.run_blocking([&] {
                    (void)worker.post([&] {
                        shutdown_entered.notify();
                    });
                    release_shutdown.acquire();
                    return 99;
                }, ruvia::blocking_cancellation::worker_only);
                shutdown_saw_worker_stop.store(stream.worker_stop_token().stop_requested() && result.status() == ruvia::blocking_status::cancelled, std::memory_order_release);
                shutdown_cancelled.notify();
                co_return;
            }
            stream.respond(stream.text("ok"));
        }});
        server.append_listener({.address_ = "127.0.0.1", .http_ = port.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});

        std::exception_ptr failure;
        bool disconnect_released = false;
        bool shutdown_released = false;
        try {
            co_await server.start();

            // 1. Client disconnect cancels context::stop_token() but NOT worker_only blocking task.
            {
                asio::ip::tcp::socket peer(io);
                auto connected = co_await ruvia::async_asio([&](auto completion) {
                    peer.async_connect({asio::ip::address_v4::loopback(), port.endpoint().port()}, std::move(completion));
                });
                if (connected.code()) {
                    throw std::system_error(connected.code());
                }
                const std::string req = "GET /ctx-disconnect HTTP/1.1\r\nHost: localhost\r\n\r\n";
                auto sent = co_await ruvia::async_asio<std::size_t>([&](auto completion) {
                    asio::async_write(peer, asio::buffer(req), std::move(completion));
                });
                if (sent.code()) {
                    throw std::system_error(sent.code());
                }
                co_await entered.wait();
                std::error_code close_ec;
                peer.close(close_ec);
                co_await request_cancelled.wait();
                release_disconnect.release();
                disconnect_released = true;
                co_await worker_only_finished.wait();
                EXPECT_TRUE(worker_stop_remained_clear.load(std::memory_order_acquire));
                EXPECT_EQ(disconnect_result.load(std::memory_order_acquire), 77);
            }

            // 2. Worker shutdown cancels worker_only blocking task.
            {
                asio::ip::tcp::socket peer(io);
                auto connected = co_await ruvia::async_asio([&](auto completion) {
                    peer.async_connect({asio::ip::address_v4::loopback(), port.endpoint().port()}, std::move(completion));
                });
                if (connected.code()) {
                    throw std::system_error(connected.code());
                }
                const std::string req = "GET /worker-stop HTTP/1.1\r\nHost: localhost\r\n\r\n";
                auto sent = co_await ruvia::async_asio<std::size_t>([&](auto completion) {
                    asio::async_write(peer, asio::buffer(req), std::move(completion));
                });
                if (sent.code()) {
                    throw std::system_error(sent.code());
                }
                co_await shutdown_entered.wait();
                co_await server.shutdown();
                co_await shutdown_cancelled.wait();
                EXPECT_TRUE(shutdown_saw_worker_stop.load(std::memory_order_acquire));
                release_shutdown.release();
                shutdown_released = true;
            }
        } catch (...) {
            failure = std::current_exception();
        }
        if (!disconnect_released) {
            release_disconnect.release();
        }
        if (!shutdown_released) {
            release_shutdown.release();
        }
        co_await server.shutdown();
        attachment.request_stop();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
    pool.request_stop();
    pool.join();
}

TEST(Ruvia, independent_server_listener_append_atomic_replace_clear_and_trusted_proxies_clear) {
    asio::io_context io;
    auto attachment = ruvia::event_loop_attachment(io);
    ruvia::test::tcp_port_reservation first(io), second(io), third(io), cleared(io);

    const auto make_cfg = [](std::uint16_t port) {
        return ruvia::listen_config{
            .address_ = "127.0.0.1",
            .http_ = port,
            .dispatch_ = ruvia::listener_dispatch::request_stream,
        };
    };

    const auto run = [&]() -> ruvia::task<void> {
        ruvia::http_server server(attachment.loop(), {.request_stream_ = [](ruvia::request_stream& stream) -> ruvia::task<void> {
            std::string payload(stream.connection().client().address().to_string());
            payload += stream.connection().via_trusted_proxy() ? ":proxy:" : ":direct:";
            payload += stream.connection().scheme() == ruvia::http_scheme::https ? "https" : "http";
            stream.respond(stream.text(std::move(payload)));
            co_return;
        }});

        // .append_listener(cfg) appends; duplicate endpoint immediately throws std::invalid_argument.
        server.append_listener(make_cfg(first.endpoint().port())).append_listener(make_cfg(second.endpoint().port()));
        EXPECT_THROW(server.append_listener(make_cfg(first.endpoint().port())), std::invalid_argument);
        EXPECT_THROW(server.append_listener(make_cfg(second.endpoint().port())), std::invalid_argument);

        // .set_listeners({}) throws std::invalid_argument and keeps staged listeners intact.
        EXPECT_THROW(server.set_listeners(std::initializer_list<ruvia::listen_config>{}), std::invalid_argument);
        EXPECT_THROW(server.append_listener(make_cfg(first.endpoint().port())), std::invalid_argument);

        // .set_listeners({cfg3}) atomically replaces staged {cfg1, cfg2}.
        server.set_listeners({make_cfg(third.endpoint().port())});
        EXPECT_THROW(server.append_listener(make_cfg(third.endpoint().port())), std::invalid_argument);

        // .clear_trusted_proxies() clears previously configured trusted proxies.
        ruvia::trusted_proxy_config trusted;
        trusted.cidrs_.emplace_back("127.0.0.0/8");
        trusted.trust_x_forwarded_proto_ = true;
        server.set_trusted_proxies(std::move(trusted)).clear_trusted_proxies();

        // .clear_listeners() clears unstarted staged listeners.
        ruvia::http_server empty_server(attachment.loop(), {.request_stream_ = &standalone_server_test::answer});
        empty_server.append_listener(make_cfg(cleared.endpoint().port())).clear_listeners();

        const std::string origin = "http://127.0.0.1:" + std::to_string(third.endpoint().port());
        ruvia::http_client client(attachment.loop(), {.base_url_ = origin, .versions_ = {.http1_ = true, .http2_ = false}});
        std::exception_ptr failure;
        try {
            co_await server.start();
            co_await empty_server.start();

            // Replaced and cleared endpoints were never bound.
            for (const auto& unused : {first.endpoint(), second.endpoint(), cleared.endpoint()}) {
                asio::ip::tcp::socket probe(io);
                const auto connected = co_await ruvia::async_asio([&](auto completion) {
                    probe.async_connect(unused, std::move(completion));
                });
                EXPECT_EQ(connected.code(), asio::error::connection_refused);
            }

            // Active replaced listener serves and ignores untrusted forwarded headers after trusted_proxies(nullptr).
            auto resp = unwrap_client(co_await client.executor()
                    .get("/proxy")
                    .set_header("X-Forwarded-For", "198.51.100.4")
                    .set_header("X-Forwarded-Proto", "https")
                    .send());
            EXPECT_EQ(resp.status(), ruvia::http_status::ok);
            const auto body = unwrap_client(co_await resp.bytes());
            EXPECT_EQ(body.text(), "127.0.0.1:direct:http");
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        co_await empty_server.shutdown();
        co_await server.shutdown();
        attachment.request_stop();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
}
