#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cstddef>
#include <future>
#include <initializer_list>
#include <memory>
#include <semaphore>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

#include <gtest/gtest.h>
#if !defined(_WIN32)
#include <cerrno>
#include <fcntl.h>
#endif

#include <asio/ip/tcp.hpp>
#include <asio/ip/udp.hpp>
#include <asio/ip/v6_only.hpp>
#include <asio/read.hpp>
#include <asio/ssl/context.hpp>
#include <asio/ssl/stream.hpp>
#include <asio/write.hpp>

#include "http_server_fixture.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/connection_info.h"
#include "ruvia/context.h"
#include "ruvia/controller.h"
#include "ruvia/http_server.h"
#include "ruvia/request_stream.h"
#include "ruvia/router.h"
#include "ruvia/server_connection.h"
#include "ruvia/streaming.h"
#include "ruvia/task_group.h"
#if defined(RUVIA_ENABLE_HTTP3)
#include "http3_test_client.h"
#endif

namespace server_group_test {
using namespace std::chrono_literals;

struct external_loops final {
    asio::io_context first_, second_;
    ruvia::blocking_pool pool_{{.thread_count_ = 2}};
    ruvia::event_loop_attachment first_attachment_{ruvia::event_loop_attachment(first_, {.blocking_pool_ = &pool_})};
    ruvia::event_loop_attachment second_attachment_{ruvia::event_loop_attachment(second_, {.blocking_pool_ = &pool_})};
    std::array<ruvia::event_loop_ref, 2> loops_{first_attachment_.loop(), second_attachment_.loop()};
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
        const auto ready = []() -> ruvia::task<void> {
            co_return;
        };
        loops_[0].submit(ready()).take_value().take_value();
        loops_[1].submit(ready()).take_value().take_value();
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

ruvia::task<void> answer(ruvia::request_stream& stream) {
    std::string body = std::to_string(stream.worker().id()) + ":" + std::to_string(stream.connection().connection_id());
    if (stream.request().path() == "/proxy") {
        body = std::string(stream.connection().client().address().to_string());
        body += stream.connection().via_trusted_proxy() ? ":proxy:" : ":direct:";
        body += stream.connection().scheme() == ruvia::http_scheme::https ? "https" : "http";
    }
    if (co_await stream.stream().commit() == ruvia::stream_commit_result::body) {
        co_await stream.stream().write(body);
        co_await stream.stream().finish();
    }
}

ruvia::http_server_callbacks answer_callbacks(const ruvia::worker_ref&) {
    return {.request_stream_ = &answer};
}

std::string request(std::uint16_t port, std::string_view path = "/", std::string_view forwarded = {}) {
    asio::io_context io;
    asio::ip::tcp::socket socket(io);
    socket.connect({asio::ip::address_v4::loopback(), port});
    const std::string head = "GET " + std::string(path) + " HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(port) + "\r\nConnection: close\r\n" + std::string(forwarded) + "\r\n";
    asio::write(socket, asio::buffer(head));
    std::string result;
    std::array<char, 1024> bytes;
    asio::error_code error;
    for (;;) {
        const auto count = socket.read_some(asio::buffer(bytes), error);
        result.append(bytes.data(), count);
        if (error == asio::error::eof) {
            break;
        }
        if (error) {
            throw std::system_error(error);
        }
    }
    EXPECT_NE(result.find(" 200 "), std::string::npos);
    return result;
}

ruvia::listen_config plain(std::uint16_t port) {
    return {.address_ = "127.0.0.1", .http_ = port, .dispatch_ = ruvia::listener_dispatch::request_stream};
}

ruvia::listen_config secure(std::uint16_t tcp, std::uint16_t udp, const ruvia::test::tls_identity& identity) {
    ruvia::listen_config config{.address_ = "127.0.0.1", .https_ = tcp, .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.certificate_chain_file_ = identity.ca_file_, .private_key_file_ = identity.private_key_file()}}}, .dispatch_ = ruvia::listener_dispatch::request_stream};
#if defined(RUVIA_ENABLE_HTTP3)
    if (udp != 0) {
        config.http3_ = udp;
    }
#else
    (void)udp;
#endif
    return config;
}

template <typename stream_type>
std::string request_on(stream_type& stream, std::string_view path = "/proxy") {
    const std::string head = "GET " + std::string(path) + " HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
    asio::write(stream, asio::buffer(head));
    const auto response = ruvia::test::read_to_end(stream);
    return std::string(response);
}

std::string tls_request(std::uint16_t port, const ruvia::test::tls_identity& identity) {
    asio::io_context io;
    asio::ssl::context context(asio::ssl::context::tls_client);
    context.load_verify_file(identity.ca_file_.string());
    context.set_verify_mode(asio::ssl::verify_peer);
    asio::ssl::stream<asio::ip::tcp::socket> stream(io, context);
    stream.next_layer().connect({asio::ip::address_v4::loopback(), port});
    stream.handshake(asio::ssl::stream_base::client);
    return request_on(stream);
}

ruvia::task<void> raw_transport_answer(ruvia::server_connection& connection) {
    std::string head;
    while (head.find("\r\n\r\n") == std::string::npos) {
        const auto bytes = co_await connection.read();
        if (!bytes) {
            co_return;
        }
        head.append(reinterpret_cast<const char*>(bytes->data()), bytes->size());
    }
    const std::string_view body = connection.tls() != nullptr ? "tls" : "plain";
    const std::string response = "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + std::string(body);
    co_await connection.write(std::as_bytes(std::span(response.data(), response.size())));
    co_await connection.finish();
}

TEST(Ruvia, independent_group_trusted_proxy_replacement_is_atomic_and_defaults_to_direct) {
    external_loops runtime;
    asio::io_context ports;
    ruvia::test::tcp_port_reservation trusted_port(ports), direct_port(ports);
    ruvia::http_server_group trusted(runtime.loops_, &answer_callbacks);
    ruvia::http_server_group direct(runtime.loops_, &answer_callbacks);
    trusted.append_listener(plain(trusted_port.endpoint().port()));
    direct.append_listener(plain(direct_port.endpoint().port()));
    ruvia::trusted_proxy_config previous;
    previous.cidrs_.emplace_back("0.0.0.0/0");
    trusted.set_trusted_proxies(std::move(previous));
    ruvia::trusted_proxy_config config;
    config.cidrs_.emplace_back("127.0.0.0/8");
    config.cidrs_.emplace_back("10.0.0.0/8");
    config.trust_x_forwarded_proto_ = true;
    trusted.set_trusted_proxies(config);
    config.cidrs_.emplace_back("127.0.0.1/33");
    EXPECT_THROW(trusted.set_trusted_proxies(config), std::invalid_argument);
    runtime.loops_[0].submit(trusted.start(runtime.loops_[0].worker())).take_value().take_value();
    runtime.loops_[0].submit(direct.start(runtime.loops_[0].worker())).take_value().take_value();
    const std::string forwarded = "X-Forwarded-For: 203.0.113.7, 198.51.100.9, 10.1.2.3\r\nX-Forwarded-Proto: http, https, http\r\n";
    EXPECT_NE(request(trusted_port.endpoint().port(), "/proxy", forwarded).find("198.51.100.9:proxy:https"), std::string::npos);
    EXPECT_NE(request(direct_port.endpoint().port(), "/proxy", forwarded).find("127.0.0.1:direct:http"), std::string::npos);
    EXPECT_THROW(trusted.set_trusted_proxies({}), std::logic_error);
    runtime.loops_[0].submit(trusted.shutdown(runtime.loops_[0].worker())).take_value().take_value();
    runtime.loops_[0].submit(direct.shutdown(runtime.loops_[0].worker())).take_value().take_value();
    EXPECT_TRUE(runtime.loops_[0].worker().accepting());
    EXPECT_TRUE(runtime.loops_[1].worker().accepting());
}

TEST(Ruvia, independent_group_stages_configuration_before_external_loops_are_driven) {
    external_loops runtime(false);
    asio::io_context ports;
    ruvia::test::tcp_port_reservation port(ports);
    ruvia::http_server_group group(runtime.loops_, &answer_callbacks);
    group.append_listener(plain(port.endpoint().port()));
    group.set_trusted_proxies({});
    runtime.start();
    runtime.loops_[0].submit(group.start(runtime.loops_[0].worker())).take_value().take_value();
    EXPECT_NE(request(port.endpoint().port()).find(" 200 "), std::string::npos);
    runtime.loops_[0].submit(group.shutdown(runtime.loops_[0].worker())).take_value().take_value();
}

TEST(Ruvia, independent_single_server_installs_trusted_proxy_configuration_before_start) {
    external_loops runtime;
    asio::io_context ports;
    ruvia::test::tcp_port_reservation port(ports);
    ruvia::http_server server(runtime.loops_[0], {.request_stream_ = &answer});
    const auto start = [&]() -> ruvia::task<void> {
        ruvia::trusted_proxy_config config;
        config.cidrs_.emplace_back("127.0.0.0/8");
        config.trust_x_forwarded_proto_ = true;
        server.set_trusted_proxies(config);
        config.cidrs_.emplace_back("invalid");
        EXPECT_THROW(server.set_trusted_proxies(config), std::invalid_argument);
        server.append_listener(plain(port.endpoint().port()));
        co_await server.start();
        EXPECT_THROW(server.set_trusted_proxies({}), std::logic_error);
    };
    runtime.loops_[0].submit(start()).take_value().take_value();
    EXPECT_NE(request(port.endpoint().port(), "/proxy", "X-Forwarded-For: 198.51.100.4\r\nX-Forwarded-Proto: https\r\n").find("198.51.100.4:proxy:https"), std::string::npos);
    runtime.loops_[0].submit(server.shutdown()).take_value().take_value();
}

TEST(Ruvia, independent_group_adopts_connected_sockets_on_the_explicit_worker) {
    external_loops runtime;
    asio::io_context io;
    asio::ip::tcp::acceptor acceptor(io, {asio::ip::address_v4::loopback(), 0});
    const auto port = acceptor.local_endpoint().port();
    ruvia::http_server_group group(runtime.loops_, &answer_callbacks);
    runtime.loops_[0].submit(group.start(runtime.loops_[0].worker())).take_value().take_value();
    runtime.loops_[0].submit(group.add_connection_service(runtime.loops_[0].worker(), plain(port))).take_value().take_value();
    for (std::size_t index = 0; index != group.worker_count(); ++index) {
        asio::ip::tcp::socket peer(io);
        peer.connect(acceptor.local_endpoint());
        auto accepted = acceptor.accept();
        runtime.loops_[0].submit(group.adopt(runtime.loops_[0].worker(), index, {.address_ = "127.0.0.1", .port_ = port}, accepted.release())).take_value().take_value();
        const std::string head = "GET / HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(port) + "\r\nConnection: close\r\n\r\n";
        asio::write(peer, asio::buffer(head));
        std::string response;
        std::array<char, 1024> bytes;
        asio::error_code error;
        for (;;) {
            const auto count = peer.read_some(asio::buffer(bytes), error);
            response.append(bytes.data(), count);
            if (error == asio::error::eof) {
                break;
            }
            if (error) {
                throw std::system_error(error);
            }
        }
        EXPECT_NE(response.find(" 200 "), std::string::npos);
        EXPECT_NE(response.find(std::to_string(group.worker(index).id()) + ":"), std::string::npos);
    }
    runtime.loops_[0].submit(group.shutdown(runtime.loops_[0].worker())).take_value().take_value();
}

TEST(Ruvia, independent_group_prepares_all_and_rolls_back_failed_dynamic_addition) {
    external_loops runtime;
    asio::io_context ports;
    ruvia::test::tcp_port_reservation first(ports), good(ports);
    asio::ip::tcp::acceptor busy(ports, {asio::ip::address_v4::loopback(), 0});
    const ruvia::test::tls_identity identity("localhost", "DNS:localhost,IP:127.0.0.1");
    ruvia::http_server_group group(runtime.loops_, &answer_callbacks);
    group.append_listener(plain(first.endpoint().port()));
    runtime.loops_[0].submit(group.start(runtime.loops_[0].worker())).take_value().take_value();
    auto bad = secure(busy.local_endpoint().port(), 0, identity);
    bad.http_ = good.endpoint().port();
    bad.http3_.reset();
    EXPECT_THROW(runtime.loops_[0].submit(group.add_listener(runtime.loops_[0].worker(), std::move(bad))).take_value().take_value(), std::system_error);
    EXPECT_NE(request(first.endpoint().port()).find(" 200 "), std::string::npos);
    asio::ip::tcp::socket rolled_back(ports);
    asio::error_code error;
    rolled_back.connect(good.endpoint(), error);
    EXPECT_EQ(error, asio::error::connection_refused);
    runtime.loops_[0].submit(group.add_listener(runtime.loops_[0].worker(), plain(good.endpoint().port()))).take_value().take_value();
    EXPECT_NE(request(good.endpoint().port()).find(" 200 "), std::string::npos);
    runtime.loops_[0].submit(group.remove_listener(runtime.loops_[0].worker(), {.address_ = "127.0.0.1", .port_ = good.endpoint().port()})).take_value().take_value();
    runtime.loops_[0].submit(group.add_listener(runtime.loops_[0].worker(), plain(good.endpoint().port()))).take_value().take_value();
    EXPECT_NE(request(good.endpoint().port()).find(" 200 "), std::string::npos);
    runtime.loops_[0].submit(group.shutdown(runtime.loops_[0].worker())).take_value().take_value();
}

TEST(Ruvia, independent_group_start_failure_preserves_external_unrelated_work) {
    external_loops runtime;
    asio::io_context ports;
    ruvia::test::tcp_port_reservation good(ports);
    asio::ip::tcp::acceptor busy(ports, {asio::ip::address_v4::loopback(), 0});
    ruvia::http_server_group group(runtime.loops_, &answer_callbacks);
    group.append_listener(plain(good.endpoint().port()));
    group.append_listener(plain(busy.local_endpoint().port()));
    EXPECT_THROW(runtime.loops_[0].submit(group.start(runtime.loops_[0].worker())).take_value().take_value(), std::system_error);
    runtime.loops_[0].submit(group.shutdown(runtime.loops_[0].worker())).take_value().take_value();
    const auto alive = []() -> ruvia::task<int> {
        co_return 42;
    };
    EXPECT_EQ(runtime.loops_[0].submit(alive()).take_value().take_value(), 42);
    EXPECT_EQ(runtime.loops_[1].submit(alive()).take_value().take_value(), 42);
    ruvia::http_server_group replacement(runtime.loops_, &answer_callbacks);
    replacement.append_listener(plain(good.endpoint().port()));
    runtime.loops_[0].submit(replacement.start(runtime.loops_[0].worker())).take_value().take_value();
    EXPECT_NE(request(good.endpoint().port()).find(" 200 "), std::string::npos);
    runtime.loops_[0].submit(replacement.shutdown(runtime.loops_[0].worker())).take_value().take_value();
}

TEST(Ruvia, independent_group_accepts_member_worker_controls_and_coordinates_loop_retirement) {
    external_loops runtime;
    asio::io_context ports;
    ruvia::test::tcp_port_reservation port(ports);
    ruvia::http_server_group group(runtime.loops_, &answer_callbacks);
    const auto member_controls = [&]() -> ruvia::task<void> {
        const auto& caller = runtime.loops_[0].worker();
        co_await group.start(caller);
        co_await group.add_listener(caller, plain(port.endpoint().port()));
        EXPECT_FALSE(co_await group.close_connection(caller, 0));
        co_await group.remove_listener(caller, {.address_ = "127.0.0.1", .port_ = port.endpoint().port()});
        co_await group.shutdown(caller);
    };
    runtime.loops_[0].submit(member_controls()).take_value().take_value();
    ruvia::http_server_group retiring(runtime.loops_, &answer_callbacks);
    ruvia::stop_source unrelated_stop;
    std::promise<void> sleeping, resumed;
    auto sleeping_result = sleeping.get_future();
    auto resumed_result = resumed.get_future();
    const auto unrelated = [&]() -> ruvia::task<ruvia::sleep_status> {
        sleeping.set_value();
        const auto result = co_await ruvia::sleep_for(runtime.loops_[1].worker(), 1h, unrelated_stop.token());
        resumed.set_value();
        co_return result;
    };
    auto unrelated_root = runtime.loops_[1].submit(unrelated()).take_value();
    sleeping_result.get();
    runtime.loops_[0].submit(retiring.start(runtime.loops_[0].worker())).take_value().take_value();
    runtime.first_attachment_.request_stop();
    auto finished = std::async(std::launch::async, [&] {
        runtime.loops_[1].submit(retiring.shutdown(runtime.loops_[1].worker())).take_value().take_value();
    });
    ASSERT_EQ(finished.wait_for(5s), std::future_status::ready);
    finished.get();
    EXPECT_TRUE(runtime.loops_[1].worker().accepting());
    EXPECT_EQ(retiring.stats().active_connections_, std::size_t{0});
    EXPECT_EQ(resumed_result.wait_for(0s), std::future_status::timeout);
    unrelated_stop.request_stop();
    EXPECT_EQ(std::move(unrelated_root).take_value(), ruvia::sleep_status::cancelled);
}

TEST(Ruvia, independent_group_construction_racing_member_retirement_preserves_other_loop) {
    external_loops runtime;
    std::barrier race{2};
    std::jthread retire_member([&] {
        race.arrive_and_wait();
        runtime.first_attachment_.request_stop();
    });
    race.arrive_and_wait();
    std::unique_ptr<ruvia::http_server_group> group;
    try {
        group = std::make_unique<ruvia::http_server_group>(runtime.loops_, &answer_callbacks);
    } catch (const std::logic_error&) {
        EXPECT_FALSE(runtime.loops_[0].worker().accepting());
    } catch (const std::runtime_error&) {
        EXPECT_FALSE(runtime.loops_[0].worker().accepting());
    }
    retire_member.join();
    runtime.first_thread_.join();

    const auto& caller_loop = runtime.loops_[1];
    if (group) {
        EXPECT_THROW(caller_loop.submit(group->start(caller_loop.worker())).take_value().take_value(), std::logic_error);
        caller_loop.submit(group->shutdown(caller_loop.worker())).take_value().take_value();
    }
    asio::io_context ports;
    ruvia::test::tcp_port_reservation port(ports);
    ruvia::http_server replacement(caller_loop, {.request_stream_ = &answer});
    replacement.append_listener(plain(port.endpoint().port()));
    caller_loop.submit(replacement.start()).take_value().take_value();
    EXPECT_NE(request(port.endpoint().port()).find(" 200 "), std::string::npos);
    caller_loop.submit(replacement.shutdown()).take_value().take_value();
}

#if !defined(_WIN32)
TEST(Ruvia, independent_group_rejected_handoff_does_not_release_staged_listener) {
    external_loops runtime(false);
    asio::io_context ports;
    asio::ip::tcp::acceptor acceptor(ports, {asio::ip::address_v4::loopback(), 0});
    auto inherited = plain(acceptor.local_endpoint().port());
    const auto socket = acceptor.release();
    inherited.inherited_sockets_ = ruvia::listener_sockets{.http_ = {socket}};
    ruvia::http_server_group group(runtime.loops_, &answer_callbacks);
    group.append_listener(inherited);

    EXPECT_THROW(group.append_listener(inherited), std::invalid_argument);
    EXPECT_THROW(group.set_listeners({inherited}), std::invalid_argument);
    EXPECT_THROW((void)group.add_listener(runtime.loops_[0].worker(), inherited), std::invalid_argument);
    EXPECT_GE(::fcntl(socket, F_GETFD), 0);

    group.clear_listeners();
    EXPECT_EQ(::fcntl(socket, F_GETFD), -1);
    EXPECT_EQ(errno, EBADF);
}

TEST(Ruvia, independent_group_duplicates_in_worker_order_and_rolls_back_invalid_inheritance) {
    external_loops runtime;
    asio::io_context ports;
    ruvia::test::tcp_port_reservation port(ports);
    ruvia::http_server_group original(runtime.loops_, &answer_callbacks);
    original.append_listener(plain(port.endpoint().port()));
    runtime.loops_[0].submit(original.start(runtime.loops_[0].worker())).take_value().take_value();
    auto inherited = runtime.loops_[0].submit(original.duplicate_listener_sockets(runtime.loops_[0].worker(), {.address_ = "127.0.0.1", .port_ = port.endpoint().port()})).take_value().take_value();
    auto valid = runtime.loops_[0].submit(original.duplicate_listener_sockets(runtime.loops_[0].worker(), {.address_ = "127.0.0.1", .port_ = port.endpoint().port()})).take_value().take_value();
    ASSERT_EQ(inherited.http_.size(), std::size_t{2});
    runtime.loops_[0].submit(original.shutdown(runtime.loops_[0].worker())).take_value().take_value();
    ruvia::http_server_group replacement(runtime.loops_, &answer_callbacks);
    auto invalid = plain(port.endpoint().port());
    invalid.inherited_sockets_ = inherited;
    invalid.inherited_sockets_->http_.pop_back();
    const auto extra = inherited.http_.back();
    inherited.http_.pop_back();
    // The malformed config consumes its one socket; close the deliberately
    // omitted duplicate through the public native socket owner as well.
    ruvia::http_server_group rejected(runtime.loops_, &answer_callbacks);
    rejected.append_listener(std::move(invalid));
    EXPECT_THROW(runtime.loops_[0].submit(rejected.start(runtime.loops_[0].worker())).take_value().take_value(), std::invalid_argument);
    runtime.loops_[0].submit(rejected.shutdown(runtime.loops_[0].worker())).take_value().take_value();
    asio::ip::tcp::acceptor omitted(ports);
    omitted.assign(asio::ip::tcp::v4(), extra);
    omitted.close();
    auto adopted = plain(port.endpoint().port());
    adopted.inherited_sockets_ = std::move(valid);
    replacement.append_listener(std::move(adopted));
    runtime.loops_[0].submit(replacement.start(runtime.loops_[0].worker())).take_value().take_value();
    EXPECT_NE(request(port.endpoint().port()).find(" 200 "), std::string::npos);
    runtime.loops_[0].submit(replacement.shutdown(runtime.loops_[0].worker())).take_value().take_value();
}
#endif

#if defined(RUVIA_ENABLE_HTTP3)
#if defined(_WIN32)
TEST(Ruvia, independent_group_retires_one_loop_before_delivering_the_other_workers_quic_close) {
    external_loops runtime;
    asio::io_context ports;
    ruvia::test::tcp_port_reservation tcp(ports);
    ruvia::test::udp_port_reservation udp(ports);
    const ruvia::test::tls_identity identity("localhost", "DNS:localhost,IP:127.0.0.1");
    ruvia::http_server_group group(runtime.loops_, &answer_callbacks);
    group.append_listener(secure(tcp.endpoint().port(), udp.endpoint().port(), identity));
    runtime.loops_[0].submit(group.start(runtime.loops_[0].worker())).take_value().take_value();
    ruvia::test::http3_test_client client({asio::ip::address_v4::loopback(), udp.endpoint().port()}, identity.ca_file_, "localhost", 5s);
    const auto response = client.request("GET", "/worker");
    ASSERT_EQ(response.status_, 200);
    const std::size_t serving = response.body_.starts_with(std::to_string(group.worker(0).id()) + ":") ? 0 : 1;
    ASSERT_TRUE(response.body_.starts_with(std::to_string(group.worker(serving).id()) + ":"));

    const auto& serving_loop = runtime.loops_[serving];
    held_work held;
    std::promise<void> entered;
    auto entered_result = entered.get_future();
    ASSERT_TRUE(serving_loop.worker().post([gate = held.gate_, &entered] {
        entered.set_value();
        gate->acquire();
    }).accepted());
    entered_result.get();

    auto& idle_attachment = serving == 0 ? runtime.second_attachment_ : runtime.first_attachment_;
    auto& idle_thread = serving == 0 ? runtime.second_thread_ : runtime.first_thread_;
    idle_attachment.request_stop();
    auto retired = std::async(std::launch::async, [&idle_thread] {
        idle_thread.join();
    });
    const auto retired_before_session_close = retired.wait_for(5s);
    held.release();
    EXPECT_EQ(retired_before_session_close, std::future_status::ready);
    retired.get();

    serving_loop.submit(group.shutdown(serving_loop.worker())).take_value().take_value();
    EXPECT_TRUE(client.wait_until([&client] {
        return client.closed();
    }, 2s));
    EXPECT_EQ(client.application_error(), std::optional(ruvia::http3_error_code::no_error));
    EXPECT_TRUE(client.goaway_ids().empty());
}
#endif

TEST(Ruvia, independent_group_shared_http3_endpoint_survives_repeated_migration_rebind_and_listener_replacement) {
    external_loops runtime;
    asio::io_context ports;
    ruvia::test::tcp_port_reservation tcp(ports);
    ruvia::test::udp_port_reservation udp(ports);
    const ruvia::test::tls_identity identity("localhost", "DNS:localhost,IP:127.0.0.1");
    ruvia::http_server_group group(runtime.loops_, &answer_callbacks);
    group.append_listener(secure(tcp.endpoint().port(), udp.endpoint().port(), identity));
    runtime.loops_[0].submit(group.start(runtime.loops_[0].worker())).take_value().take_value();
    ruvia::test::http3_test_client client({asio::ip::address_v4::loopback(), udp.endpoint().port()}, identity.ca_file_, "localhost", 5s);
    auto previous = client.start_request("GET", "/worker");
    const auto initial = client.finish_response(previous);
    ASSERT_EQ(initial.status_, 200);
    ASSERT_FALSE(initial.body_.empty());
    const ruvia::test::tls_identity rotated("localhost", "DNS:localhost,IP:127.0.0.1");
    runtime.loops_[0].submit(group.replace_tls_identities(runtime.loops_[0].worker(), {.address_ = "127.0.0.1", .port_ = tcp.endpoint().port()}, {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.certificate_chain_file_ = rotated.ca_file_, .private_key_file_ = rotated.private_key_file()}}})).take_value().take_value();
    {
        ruvia::test::http3_test_client renewed({asio::ip::address_v4::loopback(), udp.endpoint().port()}, rotated.ca_file_, "localhost", 5s);
        EXPECT_EQ(renewed.request("GET", "/worker").status_, 200);
    }
    for (int generation = 0; generation != 3; ++generation) {
        for (const bool migrate : {true, false}) {
            for (int change = 0; change != 8; ++change) {
                const auto previous_port = client.local_port();
                if (migrate) {
                    client.migrate();
                } else {
                    client.rebind();
                    if (change == 0) {
                        // NAT moved the UDP socket, not the logical QUIC path.
                        // Its port must stay unavailable to a migration candidate.
                        asio::ip::udp::socket competing(ports, asio::ip::udp::v4());
                        asio::error_code error;
                        competing.bind({asio::ip::address_v4::any(), previous_port}, error);
                        EXPECT_EQ(error, asio::error::address_in_use);
                    }
                }
                EXPECT_NE(client.local_port(), previous_port);
                const auto stream = client.start_request("GET", "/worker");
                EXPECT_EQ(stream, previous + 4);
                const auto response = client.finish_response(stream);
                EXPECT_EQ(response.status_, 200);
                EXPECT_EQ(response.body_, initial.body_);
                previous = stream;
            }
        }
        runtime.loops_[0].submit(group.remove_listener(runtime.loops_[0].worker(), {.address_ = "127.0.0.1", .port_ = tcp.endpoint().port()})).take_value().take_value();
        runtime.loops_[0].submit(group.add_listener(runtime.loops_[0].worker(), secure(tcp.endpoint().port(), udp.endpoint().port(), identity))).take_value().take_value();
        ruvia::test::http3_test_client new_client({asio::ip::address_v4::loopback(), udp.endpoint().port()}, identity.ca_file_, "localhost", 5s);
        EXPECT_EQ(new_client.request("GET", "/worker").status_, 200);
        EXPECT_EQ(client.request("GET", "/worker").body_, initial.body_);
        previous += 4;
    }
    runtime.loops_[0].submit(group.shutdown(runtime.loops_[0].worker())).take_value().take_value();
    EXPECT_EQ(group.stats().active_connections_, std::size_t{0});
}

// Every member installs its HTTP/3 observers like the other callbacks, and
// members must agree on their presence too.
TEST(Ruvia, independent_group_installs_http3_observers_and_requires_identical_presence) {
    external_loops runtime;
    asio::io_context ports;
    ruvia::test::tcp_port_reservation tcp(ports);
    ruvia::test::udp_port_reservation udp(ports);
    const ruvia::test::tls_identity identity("localhost", "DNS:localhost,IP:127.0.0.1");
    ruvia::http_server_group mismatched(runtime.loops_, [built = 0](const ruvia::worker_ref& worker) mutable {
        auto callbacks = answer_callbacks(worker);
        if (built++ == 0) {
            callbacks.http3_frame_ = [](const ruvia::http3_frame_record&) noexcept {};
        }
        return callbacks;
    });
    mismatched.append_listener(secure(tcp.endpoint().port(), udp.endpoint().port(), identity));
    EXPECT_THROW(runtime.loops_[0].submit(mismatched.start(runtime.loops_[0].worker())).take_value().take_value(), std::invalid_argument);
    runtime.loops_[0].submit(mismatched.shutdown(runtime.loops_[0].worker())).take_value().take_value();

    const auto frames = std::make_shared<std::atomic<std::size_t>>(0);
    const auto fields = std::make_shared<std::atomic<std::size_t>>(0);
    ruvia::http_server_group group(runtime.loops_, [frames, fields](const ruvia::worker_ref& worker) {
        auto callbacks = answer_callbacks(worker);
        callbacks.http3_frame_ = [frames](const ruvia::http3_frame_record&) noexcept {
            frames->fetch_add(1);
        };
        callbacks.http3_field_ = [fields](const ruvia::http3_field_record&) noexcept {
            fields->fetch_add(1);
        };
        return callbacks;
    });
    group.append_listener(secure(tcp.endpoint().port(), udp.endpoint().port(), identity));
    runtime.loops_[0].submit(group.start(runtime.loops_[0].worker())).take_value().take_value();
    {
        ruvia::test::http3_test_client client({asio::ip::address_v4::loopback(), udp.endpoint().port()}, identity.ca_file_, "localhost", 5s);
        EXPECT_EQ(client.request("GET", "/worker").status_, 200);
    }
    runtime.loops_[0].submit(group.shutdown(runtime.loops_[0].worker())).take_value().take_value();
    EXPECT_GT(frames->load(), 0U);
    EXPECT_GT(fields->load(), 0U);
}
#endif

TEST(Ruvia, independent_group_mixed_listener_preserves_transport_during_rotation_readd_and_inheritance) {
    external_loops runtime;
    asio::io_context io;
    ruvia::test::tcp_port_reservation reservation(io);
    const auto port = reservation.endpoint().port();
    const ruvia::listener_endpoint target{.address_ = "127.0.0.1", .port_ = port};
    const ruvia::test::tls_identity first("mixed-group-first", "DNS:localhost");
    const ruvia::test::tls_identity second("mixed-group-second", "DNS:localhost");
    auto config = secure(port, 0, first);
    config.http_ = port;
    ruvia::http_server_group group(runtime.loops_, &answer_callbacks);
    runtime.loops_[0].submit(group.start(runtime.loops_[0].worker())).take_value().take_value();
    runtime.loops_[0].submit(group.add_listener(runtime.loops_[0].worker(), config)).take_value().take_value();
    auto plaintext = std::async(std::launch::async, [port] {
        return request(port, "/proxy");
    });
    EXPECT_NE(tls_request(port, first).find("127.0.0.1:direct:https"), std::string::npos);
    EXPECT_NE(plaintext.get().find("127.0.0.1:direct:http"), std::string::npos);
    runtime.loops_[0].submit(group.replace_tls_identities(runtime.loops_[0].worker(), target, secure(port, 0, second).tls_)).take_value().take_value();
    EXPECT_NE(tls_request(port, second).find("127.0.0.1:direct:https"), std::string::npos);
    runtime.loops_[0].submit(group.remove_listener(runtime.loops_[0].worker(), target)).take_value().take_value();
    asio::ip::tcp::socket refused(io);
    asio::error_code error;
    refused.connect(reservation.endpoint(), error);
    EXPECT_EQ(error, asio::error::connection_refused);
    config.tls_ = secure(port, 0, second).tls_;
    runtime.loops_[0].submit(group.add_listener(runtime.loops_[0].worker(), config)).take_value().take_value();
    EXPECT_NE(request(port, "/proxy").find("127.0.0.1:direct:http"), std::string::npos);
    EXPECT_NE(tls_request(port, second).find("127.0.0.1:direct:https"), std::string::npos);
#if !defined(_WIN32)
    auto inherited = runtime.loops_[0].submit(group.duplicate_listener_sockets(runtime.loops_[0].worker(), target)).take_value().take_value();
    EXPECT_TRUE(inherited.http_.empty());
    EXPECT_EQ(inherited.https_.size(), 2U);
#endif
    runtime.loops_[0].submit(group.shutdown(runtime.loops_[0].worker())).take_value().take_value();
    ruvia::http_server_group successor(runtime.loops_, &answer_callbacks);
#if !defined(_WIN32)
    config.inherited_sockets_ = std::move(inherited);
#endif
    successor.append_listener(std::move(config));
    runtime.loops_[0].submit(successor.start(runtime.loops_[0].worker())).take_value().take_value();
    EXPECT_NE(request(port, "/proxy").find("127.0.0.1:direct:http"), std::string::npos);
    EXPECT_NE(tls_request(port, second).find("127.0.0.1:direct:https"), std::string::npos);
    runtime.loops_[0].submit(successor.shutdown(runtime.loops_[0].worker())).take_value().take_value();
}

TEST(Ruvia, mixed_raw_connection_services_detect_transport_after_single_and_group_adoption) {
    external_loops runtime;
    asio::io_context io;
    asio::ip::tcp::acceptor acceptor(io, {asio::ip::address_v4::loopback(), 0});
    const auto port = acceptor.local_endpoint().port();
    const ruvia::listener_endpoint target{.address_ = "127.0.0.1", .port_ = port};
    const ruvia::test::tls_identity identity("mixed-raw", "DNS:localhost");
    auto config = secure(port, 0, identity);
    config.http_ = port;
    config.dispatch_ = ruvia::listener_dispatch::connection;
    asio::ssl::context client(asio::ssl::context::tls_client);
    client.load_verify_file(identity.ca_file_.string());
    client.set_verify_mode(asio::ssl::verify_peer);

    ruvia::http_server single(runtime.loops_[0], {.connection_ = &raw_transport_answer});
    const auto start_single = [](ruvia::http_server& server_value, ruvia::listen_config listen_config) -> ruvia::task<void> {
        co_await server_value.add_connection_service(listen_config);
        co_await server_value.start();
    };
    runtime.loops_[0].submit(start_single(single, config)).take_value().take_value();
    for (const bool secured : {false, true}) {
        asio::ip::tcp::socket peer(io);
        peer.connect(acceptor.local_endpoint());
        auto accepted = acceptor.accept();
        const auto adopt_single = [](ruvia::http_server& server_value, ruvia::listener_endpoint endpoint_value, ruvia::native_socket socket_handle) -> ruvia::task<void> {
            server_value.adopt(endpoint_value, socket_handle);
            co_return;
        };
        runtime.loops_[0].submit(adopt_single(single, target, accepted.release())).take_value().take_value();
        if (secured) {
            asio::ssl::stream<asio::ip::tcp::socket> stream(std::move(peer), client);
            stream.handshake(asio::ssl::stream_base::client);
            EXPECT_TRUE(request_on(stream).ends_with("tls"));
        } else {
            EXPECT_TRUE(request_on(peer).ends_with("plain"));
        }
    }
    runtime.loops_[0].submit(single.shutdown()).take_value().take_value();

    ruvia::http_server_group group(runtime.loops_, [](const ruvia::worker_ref&) {
        return ruvia::http_server_callbacks{.connection_ = &raw_transport_answer};
    });
    runtime.loops_[0].submit(group.add_connection_service(runtime.loops_[0].worker(), config)).take_value().take_value();
    runtime.loops_[0].submit(group.start(runtime.loops_[0].worker())).take_value().take_value();
    for (std::size_t worker = 0; worker < group.worker_count(); ++worker) {
        for (const bool secured : {false, true}) {
            asio::ip::tcp::socket peer(io);
            peer.connect(acceptor.local_endpoint());
            auto accepted = acceptor.accept();
            runtime.loops_[0].submit(group.adopt(runtime.loops_[0].worker(), worker, target, accepted.release())).take_value().take_value();
            if (secured) {
                asio::ssl::stream<asio::ip::tcp::socket> stream(std::move(peer), client);
                stream.handshake(asio::ssl::stream_base::client);
                EXPECT_TRUE(request_on(stream).ends_with("tls"));
            } else {
                EXPECT_TRUE(request_on(peer).ends_with("plain"));
            }
        }
    }
    runtime.loops_[0].submit(group.shutdown(runtime.loops_[0].worker())).take_value().take_value();
}

TEST(Ruvia, independent_group_cross_worker_add_preserves_caller_timers_and_cold_address_inputs) {
    external_loops runtime;
    asio::io_context ports;
    ruvia::test::tcp_port_reservation port(ports);
    ruvia::http_server_group group(runtime.loops_, &answer_callbacks);
    runtime.loops_[0].submit(group.start(runtime.loops_[0].worker())).take_value().take_value();

    auto addition = [&] {
        std::string address = "127.0.0.1";
        auto config = plain(port.endpoint().port());
        config.address_ = address;
        auto pending = group.add_listener(runtime.loops_[0].worker(), std::move(config));
        address.assign(address.size(), 'x');
        return pending;
    }();
    held_work held;
    std::promise<void> blocked;
    auto blocked_result = blocked.get_future();
    ASSERT_TRUE(runtime.loops_[1]
            .worker()
            .post([gate = held.gate_, &blocked] {
        blocked.set_value();
        gate->acquire();
    }).accepted());
    blocked_result.get();
    auto operation = runtime.loops_[0].submit(std::move(addition)).take_value();
    std::promise<void> ticked;
    auto tick = ticked.get_future();
    const auto timer = [&]() -> ruvia::task<void> {
        (void)co_await ruvia::sleep_for(runtime.loops_[0].worker(), 10ms);
        ticked.set_value();
    };
    auto timer_root = runtime.loops_[0].submit(timer()).take_value();
    const auto progress = tick.wait_for(2s);
    held.release();
    EXPECT_EQ(progress, std::future_status::ready);
    std::move(timer_root).take_value();
    std::move(operation).take_value();
    EXPECT_NE(request(port.endpoint().port()).find(" 200 "), std::string::npos);

    auto removal = [&] {
        std::string address = "127.0.0.1";
        auto pending = group.remove_listener(runtime.loops_[0].worker(), {.address_ = address, .port_ = port.endpoint().port()});
        address.assign(address.size(), 'x');
        return pending;
    }();
    runtime.loops_[0].submit(std::move(removal)).take_value().take_value();
    asio::ip::tcp::socket refused(ports);
    asio::error_code error;
    refused.connect(port.endpoint(), error);
    EXPECT_EQ(error, asio::error::connection_refused);
    runtime.loops_[0].submit(group.shutdown(runtime.loops_[0].worker())).take_value().take_value();
}

TEST(Ruvia, independent_group_tls_preparation_keeps_caller_live_and_close_cancels_publication) {
    external_loops runtime;
    asio::io_context ports;
    ruvia::test::tcp_port_reservation port(ports);
    const ruvia::test::tls_identity identity("group-cancel", "DNS:localhost");
    ruvia::http_server_group group(runtime.loops_, &answer_callbacks);
    runtime.loops_[0].submit(group.start(runtime.loops_[0].worker())).take_value().take_value();
    std::counting_semaphore<> occupied{0};
    held_work held(2);
    for (int index = 0; index != 2; ++index) {
        ASSERT_TRUE(runtime.pool_
                .post([gate = held.gate_, &occupied] {
            occupied.release();
            gate->acquire();
        }).accepted());
    }
    occupied.acquire();
    occupied.acquire();
    auto operation = runtime.loops_[0].submit(group.add_listener(runtime.loops_[0].worker(), secure(port.endpoint().port(), 0, identity))).take_value();
    std::promise<void> ticked;
    auto tick = ticked.get_future();
    const auto timer = [&]() -> ruvia::task<void> {
        (void)co_await ruvia::sleep_for(runtime.loops_[0].worker(), 10ms);
        ticked.set_value();
    };
    auto timer_root = runtime.loops_[0].submit(timer()).take_value();
    const auto progress = tick.wait_for(2s);
    const auto queued = runtime.pool_.stats().queued_;
    group.request_stop();
    held.release();
    EXPECT_EQ(progress, std::future_status::ready);
    EXPECT_GT(queued, 0U);
    std::move(timer_root).take_value();
    EXPECT_ANY_THROW(std::move(operation).take_value());
    runtime.loops_[0].submit(group.shutdown(runtime.loops_[0].worker())).take_value().take_value();
    asio::ip::tcp::socket refused(ports);
    asio::error_code error;
    refused.connect(port.endpoint(), error);
    EXPECT_EQ(error, asio::error::connection_refused);
    EXPECT_TRUE(runtime.loops_[0].worker().accepting());
    EXPECT_TRUE(runtime.loops_[1].worker().accepting());
}

TEST(Ruvia, independent_group_cold_adoption_owns_socket_and_endpoint_before_execution) {
    external_loops runtime;
    asio::io_context io;
    asio::ip::tcp::acceptor acceptor(io, {asio::ip::address_v4::loopback(), 0});
    const auto port = acceptor.local_endpoint().port();
    ruvia::http_server_group group(runtime.loops_, &answer_callbacks);
    runtime.loops_[0].submit(group.add_connection_service(runtime.loops_[0].worker(), plain(port))).take_value().take_value();
    runtime.loops_[0].submit(group.start(runtime.loops_[0].worker())).take_value().take_value();

    asio::ip::tcp::socket discarded(io);
    discarded.connect(acceptor.local_endpoint());
    {
        auto accepted = acceptor.accept();
        auto cold = group.adopt(runtime.loops_[0].worker(), 1, {.address_ = "127.0.0.1", .port_ = port}, accepted.release());
        (void)cold;
    }
    discarded.non_blocking(true);
    asio::error_code error;
    std::array<char, 1> byte;
    discarded.read_some(asio::buffer(byte), error);
    EXPECT_TRUE(error == asio::error::eof || error == asio::error::connection_reset);

    asio::ip::tcp::socket peer(io);
    peer.connect(acceptor.local_endpoint());
    auto accepted = acceptor.accept();
    auto adoption = [&] {
        std::string address = "127.0.0.1";
        auto pending = group.adopt(runtime.loops_[0].worker(), 1, {.address_ = address, .port_ = port}, accepted.release());
        address.assign(address.size(), 'x');
        return pending;
    }();
    runtime.loops_[0].submit(std::move(adoption)).take_value().take_value();
    const auto response = request_on(peer, "/");
    EXPECT_NE(response.find(" 200 "), std::string::npos);
    EXPECT_NE(response.find(std::to_string(group.worker(1).id()) + ":"), std::string::npos);
    runtime.loops_[0].submit(group.shutdown(runtime.loops_[0].worker())).take_value().take_value();
}

#if !defined(_WIN32)
TEST(Ruvia, independent_group_discarded_cold_addition_closes_all_inherited_listener_sockets) {
    external_loops runtime;
    asio::io_context ports;
    ruvia::test::tcp_port_reservation port(ports);
    ruvia::http_server_group original(runtime.loops_, &answer_callbacks);
    original.append_listener(plain(port.endpoint().port()));
    runtime.loops_[0].submit(original.start(runtime.loops_[0].worker())).take_value().take_value();
    auto sockets = runtime.loops_[0].submit(original.duplicate_listener_sockets(runtime.loops_[0].worker(), {.address_ = "127.0.0.1", .port_ = port.endpoint().port()})).take_value().take_value();
    ASSERT_EQ(sockets.http_.size(), 2U);
    const auto descriptors = sockets.http_;
    ruvia::http_server_group replacement(runtime.loops_, &answer_callbacks);
    runtime.loops_[0].submit(replacement.start(runtime.loops_[0].worker())).take_value().take_value();
    {
        auto config = plain(port.endpoint().port());
        config.inherited_sockets_ = std::move(sockets);
        auto cold = replacement.add_listener(runtime.loops_[0].worker(), std::move(config));
        (void)cold;
    }
    for (const auto descriptor : descriptors) {
        errno = 0;
        EXPECT_EQ(::fcntl(descriptor, F_GETFD), -1);
        EXPECT_EQ(errno, EBADF);
    }
    EXPECT_NE(request(port.endpoint().port()).find(" 200 "), std::string::npos);
    runtime.loops_[0].submit(replacement.shutdown(runtime.loops_[0].worker())).take_value().take_value();
    runtime.loops_[0].submit(original.shutdown(runtime.loops_[0].worker())).take_value().take_value();
}
#endif

void verify_member_retirement_cancels_pending_addition(bool external) {
    external_loops runtime;
    asio::io_context ports;
    ruvia::test::tcp_port_reservation port(ports);
    ruvia::http_server_group group(runtime.loops_, &answer_callbacks);
    runtime.loops_[0].submit(group.start(runtime.loops_[0].worker())).take_value().take_value();
    held_work held;
    std::promise<void> blocked;
    auto blocked_result = blocked.get_future();
    ASSERT_TRUE(runtime.loops_[1]
            .worker()
            .post([gate = held.gate_, &blocked] {
        blocked.set_value();
        gate->acquire();
    }).accepted());
    blocked_result.get();
    const auto caller = runtime.loops_[0].worker();
    auto addition = external ? group.add_connection_service(caller, plain(port.endpoint().port())) : group.add_listener(caller, plain(port.endpoint().port()));
    auto operation = runtime.loops_[0].submit(std::move(addition)).take_value();
    std::promise<void> submitted;
    auto submitted_result = submitted.get_future();
    const auto observe = [&]() -> ruvia::task<void> {
        (void)co_await ruvia::sleep_for(runtime.loops_[0].worker(), 10ms);
        submitted.set_value();
    };
    auto observed = runtime.loops_[0].submit(observe()).take_value();
    const auto progress = submitted_result.wait_for(2s);
    runtime.second_attachment_.request_stop();
    held.release();
    EXPECT_EQ(progress, std::future_status::ready);
    std::move(observed).take_value();
    EXPECT_THROW(std::move(operation).take_value(), std::logic_error);
    runtime.loops_[0].submit(group.shutdown(runtime.loops_[0].worker())).take_value().take_value();
    EXPECT_EQ(group.stats().active_connections_, 0U);
    EXPECT_TRUE(runtime.loops_[0].worker().accepting());
    asio::ip::tcp::socket refused(ports);
    asio::error_code error;
    refused.connect(port.endpoint(), error);
    EXPECT_EQ(error, asio::error::connection_refused);
}

TEST(Ruvia, independent_group_member_retirement_cancels_pending_cross_worker_addition) {
    verify_member_retirement_cancels_pending_addition(false);
}

TEST(Ruvia, independent_group_member_retirement_cancels_pending_external_service_addition) {
    verify_member_retirement_cancels_pending_addition(true);
}

TEST(Ruvia, independent_group_prepared_batch_defers_handlers_and_rolls_back_abandoned_commit) {
    external_loops runtime;
    asio::io_context io;
    ruvia::test::tcp_port_reservation port(io), second(io), abandoned(io), abandoned_second(io);
    std::atomic<unsigned> calls{};
    std::atomic<bool> published{};
    ruvia::http_server_group group(runtime.loops_, [&](const ruvia::worker_ref&) {
        return ruvia::http_server_callbacks{.request_stream_ = [&](ruvia::request_stream& stream) -> ruvia::task<void> {
            EXPECT_TRUE(published.load());
            ++calls;
            co_await answer(stream);
        }};
    });
    const auto caller = runtime.loops_[0].worker();
    runtime.loops_[0].submit(group.start(caller)).take_value().take_value();
    auto preparation = [&] {
        std::string address = "127.0.0.1";
        std::array configs{plain(port.endpoint().port()), plain(second.endpoint().port())};
        for (auto& config : configs) {
            config.address_ = address;
        }
        auto cold = group.prepare_listeners(caller, configs);
        address.assign(address.size(), 'x');
        return cold;
    }();
    auto prepared = runtime.loops_[0].submit(std::move(preparation)).take_value().take_value();
    std::array<asio::ip::tcp::socket, 2> queued{asio::ip::tcp::socket(io), asio::ip::tcp::socket(io)};
    const std::array endpoints{port.endpoint(), second.endpoint()};
    constexpr std::string_view head = "GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
    for (std::size_t index = 0; index != queued.size(); ++index) {
        queued[index].connect(endpoints[index]);
        asio::write(queued[index], asio::buffer(head));
    }
    const auto barrier = []() -> ruvia::task<void> {
        co_return;
    };
    for (const auto& loop : runtime.loops_) {
        loop.submit(barrier()).take_value().take_value();
    }
    EXPECT_EQ(calls.load(), 0U);
    published.store(true);
    runtime.loops_[0].submit(std::move(prepared).activate()).take_value().take_value();
    for (auto& peer : queued) {
        EXPECT_NE(ruvia::test::read_to_end(peer).find(" 200 "), std::string::npos);
    }
    EXPECT_EQ(calls.load(), 2U);
    const std::array abandoned_configs{plain(abandoned.endpoint().port()), plain(abandoned_second.endpoint().port())};
    {
        auto pending = runtime.loops_[0].submit(group.prepare_listeners(caller, abandoned_configs)).take_value().take_value();
        auto cold_commit = std::move(pending).activate();
    }
    // The next transaction also joins the abandoned transaction's rollback.
    auto replacement = runtime.loops_[0].submit(group.prepare_listeners(caller, abandoned_configs)).take_value().take_value();
    runtime.loops_[0].submit(std::move(replacement).cancel()).take_value().take_value();
    auto stopped = runtime.loops_[0].submit(group.prepare_listeners(caller, abandoned_configs)).take_value().take_value();
    runtime.loops_[0].submit(group.shutdown(caller)).take_value().take_value();
    EXPECT_THROW(runtime.loops_[0].submit(std::move(stopped).activate()).take_value().take_value(), std::logic_error);
}

TEST(Ruvia, independent_group_prepared_ticket_rolls_back_after_facade_destruction) {
    external_loops runtime;
    asio::io_context ports;
    ruvia::test::tcp_port_reservation port(ports);
    const std::array members{runtime.loops_[0]};
    auto group = std::make_unique<ruvia::http_server_group>(members, &answer_callbacks);
    const auto& caller_loop = runtime.loops_[1];
    caller_loop.submit(group->start(caller_loop.worker())).take_value().take_value();
    const std::array configs{plain(port.endpoint().port())};
    auto prepared = caller_loop.submit(group->prepare_listeners(caller_loop.worker(), configs)).take_value().take_value();

    // Join the host's member before letting the transaction resume on its caller.
    std::promise<void> parked;
    auto parked_result = parked.get_future();
    held_work held;
    ASSERT_TRUE(caller_loop.worker().post([gate = held.gate_, &parked] {
        parked.set_value();
        gate->acquire();
    }).accepted());
    parked_result.get();
    group.reset();
    runtime.first_attachment_.request_stop();
    runtime.first_thread_.join();
    held.release();

    EXPECT_THROW(caller_loop.submit(std::move(prepared).activate()).take_value().take_value(), std::logic_error);
    asio::ip::tcp::socket refused(ports);
    asio::error_code error;
    refused.connect(port.endpoint(), error);
    EXPECT_EQ(error, asio::error::connection_refused);
}

TEST(Ruvia, independent_group_prepared_batch_second_bind_failure_rolls_back_without_interrupting_old_listener) {
    external_loops runtime;
    asio::io_context io;
    ruvia::test::tcp_port_reservation original(io), first(io);
    asio::ip::tcp::acceptor blocker(io, {asio::ip::address_v4::loopback(), 0});
    const auto blocked = blocker.local_endpoint();
    ruvia::http_server_group group(runtime.loops_, &answer_callbacks);
    group.append_listener(plain(original.endpoint().port()));
    const auto caller = runtime.loops_[0].worker();
    runtime.loops_[0].submit(group.start(caller)).take_value().take_value();
    const std::array configs{plain(first.endpoint().port()), plain(blocked.port())};
    EXPECT_THROW(static_cast<void>(runtime.loops_[0].submit(group.prepare_listeners(caller, configs)).take_value().take_value()), std::system_error);
    EXPECT_NE(request(original.endpoint().port()).find(" 200 "), std::string::npos);
    asio::ip::tcp::socket refused(io);
    asio::error_code error;
    refused.connect(first.endpoint(), error);
    EXPECT_EQ(error, asio::error::connection_refused);
    blocker.close();
    auto prepared = runtime.loops_[0].submit(group.prepare_listeners(caller, configs)).take_value().take_value();
    runtime.loops_[0].submit(std::move(prepared).activate()).take_value().take_value();
    EXPECT_NE(request(first.endpoint().port()).find(" 200 "), std::string::npos);
    EXPECT_NE(request(blocked.port()).find(" 200 "), std::string::npos);
    EXPECT_NE(request(original.endpoint().port()).find(" 200 "), std::string::npos);
    runtime.loops_[0].submit(group.shutdown(caller)).take_value().take_value();
}

TEST(Ruvia, independent_group_force_remove_uses_listener_identity_not_reused_endpoint) {
    external_loops runtime;
    asio::io_context io;
    ruvia::test::tcp_port_reservation first(io), second(io);
    const auto config = [](std::uint16_t port) {
        return ruvia::listen_config{.address_ = "127.0.0.1", .http_ = port, .dispatch_ = ruvia::listener_dispatch::connection};
    };
    ruvia::http_server_group group(runtime.loops_, [](const ruvia::worker_ref&) {
        return ruvia::http_server_callbacks{.connection_ = [](ruvia::server_connection& connection) -> ruvia::task<void> {
            while (auto bytes = co_await connection.read()) {
                co_await connection.write(*bytes);
            }
        }};
    });
    group.append_listener(config(first.endpoint().port()));
    group.append_listener(config(second.endpoint().port()));
    const auto caller = runtime.loops_[0].worker();
    runtime.loops_[0].submit(group.start(caller)).take_value().take_value();
    const auto echo_byte = [](asio::ip::tcp::socket& socket) {
        const char sent = 'x';
        char received = 0;
        asio::write(socket, asio::buffer(&sent, 1));
        asio::read(socket, asio::buffer(&received, 1));
        EXPECT_EQ(sent, received);
    };
    asio::ip::tcp::socket old(io), unaffected(io), replacement(io);
    old.connect(first.endpoint());
    unaffected.connect(second.endpoint());
    echo_byte(old);
    echo_byte(unaffected);
    const ruvia::listener_endpoint endpoint{.address_ = "127.0.0.1", .port_ = first.endpoint().port()};
    runtime.loops_[0].submit(group.remove_listener(caller, endpoint)).take_value().take_value();
    runtime.loops_[0].submit(group.add_listener(caller, config(first.endpoint().port()))).take_value().take_value();
    replacement.connect(first.endpoint());
    echo_byte(replacement);
    runtime.loops_[0].submit(group.remove_listener(caller, endpoint, {.close_connections_ = true})).take_value().take_value();
    char byte = 0;
    std::error_code error;
    EXPECT_EQ(replacement.read_some(asio::buffer(&byte, 1), error), 0U);
    EXPECT_TRUE(error == asio::error::eof || error == asio::error::connection_reset);
    echo_byte(old);
    echo_byte(unaffected);
    runtime.loops_[0].submit(group.shutdown(caller)).take_value().take_value();
    EXPECT_EQ(group.stats().active_connections_, 0U);
}

TEST(Ruvia, independent_group_ipv6_only_controls_tcp_and_quic_socket_families) {
    external_loops runtime;
    asio::io_context io;
    asio::ip::tcp::acceptor available(io);
    std::error_code error;
    available.open(asio::ip::tcp::v6(), error);
    if (error == asio::error::address_family_not_supported) {
        GTEST_SKIP() << "IPv6 is unavailable";
    }
    ASSERT_FALSE(error);
    available.close();
    const ruvia::test::tls_identity identity("ipv6-listener", "DNS:localhost,IP:::1");
    for (const bool only : {true, false}) {
        ruvia::test::tcp_port_reservation tcp(io);
        ruvia::test::udp_port_reservation udp(io);
        auto config = secure(tcp.endpoint().port(), udp.endpoint().port(), identity);
        config.address_ = "::";
        config.ipv6_only_ = only;
        ruvia::http_server_group group(runtime.loops_, &answer_callbacks);
        group.append_listener(config);
        const auto caller = runtime.loops_[0].worker();
        runtime.loops_[0].submit(group.start(caller)).take_value().take_value();
        asio::ssl::context tls(asio::ssl::context::tls_client);
        tls.load_verify_file(identity.ca_file_.string());
        tls.set_verify_mode(asio::ssl::verify_peer);
        asio::ssl::stream<asio::ip::tcp::socket> ipv6(io, tls);
        ipv6.next_layer().connect({asio::ip::address_v6::loopback(), tcp.endpoint().port()});
        ipv6.handshake(asio::ssl::stream_base::client);
        EXPECT_NE(request_on(ipv6).find(" 200 "), std::string::npos);
        asio::ip::tcp::socket ipv4(io);
        ipv4.connect(tcp.endpoint(), error);
        EXPECT_EQ(static_cast<bool>(error), only);
#if defined(RUVIA_ENABLE_HTTP3)
        ruvia::test::http3_test_client quic({asio::ip::address_v6::loopback(), udp.endpoint().port()}, identity.ca_file_, "localhost", 5s);
        EXPECT_EQ(quic.request("GET", "/worker").status_, 200);
#endif
#if !defined(_WIN32)
        auto duplicates = runtime.loops_[0].submit(group.duplicate_listener_sockets(caller, {.address_ = "::", .port_ = tcp.endpoint().port()})).take_value().take_value();
        for (const auto socket : duplicates.https_) {
            asio::ip::tcp::acceptor owner(io);
            owner.assign(asio::ip::tcp::v6(), socket);
            asio::ip::v6_only value;
            owner.get_option(value);
            EXPECT_EQ(value.value(), only);
        }
        for (const auto socket : duplicates.http3_) {
            asio::ip::udp::socket owner(io);
            owner.assign(asio::ip::udp::v6(), socket);
            asio::ip::v6_only value;
            owner.get_option(value);
            EXPECT_EQ(value.value(), only);
        }
#endif
        runtime.loops_[0].submit(group.shutdown(caller)).take_value().take_value();
    }
}

#if defined(RUVIA_ENABLE_HTTP3)
TEST(Ruvia, independent_group_force_remove_closes_tls_and_quic_but_keeps_other_listener) {
    external_loops runtime;
    asio::io_context io;
    ruvia::test::tcp_port_reservation secure_port(io), other(io);
    ruvia::test::udp_port_reservation udp(io);
    const ruvia::test::tls_identity identity("forced-listener", "DNS:localhost");
    ruvia::http_server_group group(runtime.loops_, &answer_callbacks);
    group.append_listener(secure(secure_port.endpoint().port(), udp.endpoint().port(), identity));
    group.append_listener(plain(other.endpoint().port()));
    const auto caller = runtime.loops_[0].worker();
    runtime.loops_[0].submit(group.start(caller)).take_value().take_value();
    asio::ssl::context tls(asio::ssl::context::tls_client);
    tls.load_verify_file(identity.ca_file_.string());
    tls.set_verify_mode(asio::ssl::verify_peer);
    asio::ssl::stream<asio::ip::tcp::socket> stream(io, tls);
    stream.next_layer().connect(secure_port.endpoint());
    stream.handshake(asio::ssl::stream_base::client);
    ruvia::test::http3_test_client quic(udp.endpoint(), identity.ca_file_, "localhost", 5s);
    EXPECT_EQ(quic.request("GET", "/worker").status_, 200);
    runtime.loops_[0].submit(group.remove_listener(caller, {.address_ = "127.0.0.1", .port_ = secure_port.endpoint().port()}, {.close_connections_ = true})).take_value().take_value();
    char byte = 0;
    std::error_code error;
    EXPECT_EQ(stream.read_some(asio::buffer(&byte, 1), error), 0U);
    EXPECT_TRUE(error);
    EXPECT_ANY_THROW((void)quic.request("GET", "/worker"));
    EXPECT_NE(request(other.endpoint().port()).find(" 200 "), std::string::npos);
    runtime.loops_[0].submit(group.shutdown(caller)).take_value().take_value();
}
#endif

TEST(Ruvia, independent_group_force_remove_from_its_own_handler_does_not_join_itself) {
    external_loops runtime;
    asio::io_context io;
    ruvia::test::tcp_port_reservation port(io);
    std::binary_semaphore removed{0};
    ruvia::http_server_group* owner = nullptr;
    ruvia::http_server_group group(runtime.loops_, [&](const ruvia::worker_ref&) {
        return ruvia::http_server_callbacks{.request_stream_ = [&](ruvia::request_stream& stream) -> ruvia::task<void> {
            co_await owner->remove_listener(stream.worker(), {.address_ = "127.0.0.1", .port_ = port.endpoint().port()}, {.close_connections_ = true});
            removed.release();
        }};
    });
    owner = &group;
    group.append_listener(plain(port.endpoint().port()));
    const auto caller = runtime.loops_[0].worker();
    runtime.loops_[0].submit(group.start(caller)).take_value().take_value();
    asio::ip::tcp::socket peer(io);
    peer.connect(port.endpoint());
    constexpr std::string_view head = "GET / HTTP/1.1\r\nHost: localhost\r\n\r\n";
    asio::write(peer, asio::buffer(head));
    EXPECT_TRUE(removed.try_acquire_for(5s));
    runtime.loops_[0].submit(group.shutdown(caller)).take_value().take_value();
}

#if defined(RUVIA_ENABLE_HTTP2)
TEST(Ruvia, independent_group_force_remove_closes_http2_connection_not_only_streams) {
    external_loops runtime;
    asio::io_context io;
    ruvia::test::tcp_port_reservation port(io), other(io);
    ruvia::http_server_group group(runtime.loops_, &answer_callbacks);
    group.append_listener(plain(port.endpoint().port()));
    group.append_listener(plain(other.endpoint().port()));
    const auto caller = runtime.loops_[0].worker();
    runtime.loops_[0].submit(group.start(caller)).take_value().take_value();
    asio::ip::tcp::socket peer(io);
    peer.connect(port.endpoint());
    std::string preface("PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n");
    ruvia::test::append_frame(preface, ruvia::http2_frame_type::settings, 0, 0, {});
    asio::write(peer, asio::buffer(preface));
    const auto settings = ruvia::test::read_frame(peer, std::chrono::steady_clock::now() + 5s);
    EXPECT_EQ(settings.header_.type_, static_cast<std::uint8_t>(ruvia::http2_frame_type::settings));
    runtime.loops_[0].submit(group.remove_listener(caller, {.address_ = "127.0.0.1", .port_ = port.endpoint().port()}, {.close_connections_ = true})).take_value().take_value();
    std::array<char, 1024> bytes{};
    std::error_code error;
    while (peer.read_some(asio::buffer(bytes), error) != 0) {
    }
    EXPECT_TRUE(error == asio::error::eof || error == asio::error::connection_reset);
    EXPECT_NE(request(other.endpoint().port()).find(" 200 "), std::string::npos);
    runtime.loops_[0].submit(group.shutdown(caller)).take_value().take_value();
}
#endif

TEST(Ruvia, independent_group_factory_builds_per_worker_routers_on_member_loops) {
    external_loops runtime;
    asio::io_context io;
    asio::ip::tcp::acceptor acceptor(io, {asio::ip::address_v4::loopback(), 0});
    const auto port = acceptor.local_endpoint().port();
    std::vector<std::uint64_t> built_workers;
    ruvia::http_server_group group(runtime.loops_, [&built_workers](const ruvia::worker_ref& worker) {
        EXPECT_TRUE(worker.is_current());
        built_workers.push_back(worker.id());
        auto routes = std::make_unique<ruvia::router>(worker);
        routes->add("GET", "/who", [id = worker.id()](ruvia::context& context) -> ruvia::task<ruvia::http_response> {
            co_return context.text(std::to_string(id));
        });
        routes->freeze();
        return ruvia::http_server_callbacks{.request_stream_ = [routes = std::move(routes)](ruvia::request_stream& stream) {
            return routes->dispatch(stream);
        }};
    });
    const auto caller = runtime.loops_[0].worker();
    runtime.loops_[0].submit(group.add_connection_service(caller, {.address_ = "127.0.0.1", .http_ = port})).take_value().take_value();
    runtime.loops_[0].submit(group.start(caller)).take_value().take_value();
    ASSERT_EQ(built_workers.size(), 2U);
    EXPECT_EQ(built_workers[0], runtime.loops_[0].worker().id());
    EXPECT_EQ(built_workers[1], runtime.loops_[1].worker().id());
    for (std::size_t index = 0; index != group.worker_count(); ++index) {
        asio::ip::tcp::socket peer(io);
        peer.connect(acceptor.local_endpoint());
        auto accepted = acceptor.accept();
        runtime.loops_[0].submit(group.adopt(caller, index, {.address_ = "127.0.0.1", .port_ = port}, accepted.release())).take_value().take_value();
        EXPECT_TRUE(request_on(peer, "/who").ends_with("\r\n\r\n" + std::to_string(group.worker(index).id())));
    }
    runtime.loops_[0].submit(group.shutdown(caller)).take_value().take_value();
}

struct callback_retirement final {
    ruvia::worker_ref worker_;
    std::shared_ptr<std::atomic<bool>> retired_on_owner_;

    ~callback_retirement() {
        retired_on_owner_->store(worker_.is_current());
    }
};

TEST(Ruvia, independent_group_factory_failure_retires_callbacks_already_built_on_another_member) {
    external_loops runtime;
    const auto retired_on_owner = std::make_shared<std::atomic<bool>>(false);
    ruvia::http_server_group group(runtime.loops_, [retired_on_owner, first = runtime.loops_[0].worker().id()](const ruvia::worker_ref& worker) -> ruvia::http_server_callbacks {
        if (worker.id() != first) {
            throw std::runtime_error("second worker callback setup failed");
        }
        auto retirement = std::make_unique<callback_retirement>(worker, retired_on_owner);
        return {.request_stream_ = [retirement = std::move(retirement)](ruvia::request_stream& stream) {
            return answer(stream);
        }};
    });

    const auto& caller_loop = runtime.loops_[1];
    EXPECT_THROW(caller_loop.submit(group.start(caller_loop.worker())).take_value().take_value(), std::runtime_error);
    EXPECT_TRUE(retired_on_owner->load());
}

TEST(Ruvia, independent_group_listener_append_atomic_replace_clear_and_trusted_proxies_clear) {
    external_loops runtime;
    asio::io_context io;
    ruvia::test::tcp_port_reservation first(io), second(io), third(io), cleared(io);

    ruvia::http_server_group group(runtime.loops_, &answer_callbacks);
    // .append_listener(cfg) appends; duplicate endpoint immediately throws std::invalid_argument.
    group.append_listener(plain(first.endpoint().port())).append_listener(plain(second.endpoint().port()));
    EXPECT_THROW(group.append_listener(plain(first.endpoint().port())), std::invalid_argument);
    EXPECT_THROW(group.append_listener(plain(second.endpoint().port())), std::invalid_argument);

    // .set_listeners({}) throws std::invalid_argument and keeps staged listeners intact.
    EXPECT_THROW(group.set_listeners(std::initializer_list<ruvia::listen_config>{}), std::invalid_argument);
    EXPECT_THROW(group.append_listener(plain(first.endpoint().port())), std::invalid_argument);

    // .set_listeners({cfg3}) atomically replaces staged {cfg1, cfg2}.
    group.set_listeners({plain(third.endpoint().port())});
    EXPECT_THROW(group.append_listener(plain(third.endpoint().port())), std::invalid_argument);

    // .clear_trusted_proxies() clears previously configured trusted proxies across all workers.
    ruvia::trusted_proxy_config trusted;
    trusted.cidrs_.emplace_back("127.0.0.0/8");
    trusted.trust_x_forwarded_proto_ = true;
    group.set_trusted_proxies(std::move(trusted)).clear_trusted_proxies();

    // .clear_listeners() clears unstarted staged listeners.
    ruvia::http_server_group empty_group(runtime.loops_, &answer_callbacks);
    empty_group.append_listener(plain(cleared.endpoint().port())).clear_listeners();

    const auto caller = runtime.loops_[0].worker();
    runtime.loops_[0].submit(group.start(caller)).take_value().take_value();
    runtime.loops_[0].submit(empty_group.start(caller)).take_value().take_value();

    for (const auto& unused : {first.endpoint(), second.endpoint(), cleared.endpoint()}) {
        asio::ip::tcp::socket probe(io);
        asio::error_code ec;
        probe.connect(unused, ec);
        EXPECT_EQ(ec, asio::error::connection_refused);
    }

    const std::string forwarded = "X-Forwarded-For: 198.51.100.4\r\nX-Forwarded-Proto: https\r\n";
    EXPECT_NE(request(third.endpoint().port(), "/proxy", forwarded).find("127.0.0.1:direct:http"), std::string::npos);

    runtime.loops_[0].submit(empty_group.add_listener(caller, plain(cleared.endpoint().port()))).take_value().take_value();
    EXPECT_NE(request(cleared.endpoint().port()).find(" 200 "), std::string::npos);

    runtime.loops_[0].submit(empty_group.shutdown(caller)).take_value().take_value();
    runtime.loops_[0].submit(group.shutdown(caller)).take_value().take_value();
}

}  // namespace server_group_test
