#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <mutex>
#include <optional>
#include <semaphore>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <asio/buffer.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/post.hpp>
#include <asio/read.hpp>
#include <asio/read_until.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>
#include <tl/expected.hpp>

#include "http_client_result.h"
#include "http_server_fixture.h"
#include "ruvia/app.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/connection_info.h"
#include "ruvia/context.h"
#include "ruvia/controller.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/http_client.h"
#include "ruvia/http_header.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_server.h"
#include "ruvia/http_server_sent_events.h"
#include "ruvia/middleware.h"
#include "ruvia/model_json.h"
#include "ruvia/request_stream.h"
#include "ruvia/streaming.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_signal.h"
#include "worker_task_fixture.h"
#if defined(RUVIA_ENABLE_HTTP3)
#include "http3_test_client.h"
#include "ruvia/http3_connection.h"
#endif
#if defined(RUVIA_ENABLE_HTTP2)
#include "ruvia/http2_connection.h"
#include "ruvia/http2_hpack.h"
#endif
#include "request_stream_fixture.h"

RUVIA_MODEL(request_stream_builder_reply, RUVIA_REQUIRED_FIELD(path, ruvia::model_string), RUVIA_REQUIRED_FIELD(tenant, ruvia::model_string));

namespace request_stream_pipe_test {

using namespace std::chrono_literals;

using request_stream_test::client_target;
using request_stream_test::echo_tunnel;
using ruvia::http_client_test::check_client;
using ruvia::http_client_test::unwrap_client;

// Each operation's operation_options bound only that wait, on every protocol.
// A body read that times out or is stopped from another thread keeps the
// bytes already received and reading resumes; a response write that times out
// or is stopped resets the request; a stop requested before commit, write,
// end or inform starts sends nothing; non-positive timeouts are rejected.
TEST(Ruvia, request_stream_operation_options_bound_each_wait) {
    asio::io_context io;
    ruvia::blocking_pool preparation({.thread_count_ = 1});
    auto attachment = ruvia::event_loop_attachment(io, {.blocking_pool_ = &preparation});
    ruvia::test::tcp_port_reservation plain(io), secure(io);
    ruvia::test::udp_port_reservation udp(io);
    ruvia::test::tls_identity identity("localhost", "DNS:localhost,IP:127.0.0.1");
    const auto run = [&]() -> ruvia::task<void> {
        unsigned phase = 0;
        unsigned read_interruptions = 0;
        unsigned write_interruptions = 0;
        unsigned rejected = 0;
        unsigned prestopped = 0;
        const auto stop_from_another_thread = [](ruvia::stop_source& stop) {
            std::thread([&stop] {
                stop.request_stop();
            }).join();
        };
        const auto expect_interrupted = [](std::exception_ptr failure, std::errc expected) {
            if (failure == nullptr) {
                return false;
            }
            try {
                std::rethrow_exception(failure);
            } catch (const std::system_error& error) {
                return error.code() == expected;
            } catch (...) {
            }
            return false;
        };
        const auto handle = [&](ruvia::request_stream& request) -> ruvia::task<void> {
            const auto path = request.request().path();
            auto& response = request.stream();
            if (path == "/read") {
                auto& body = request.body_stream();
                try {
                    (void)body.read({.timeout_ = 0ms});
                } catch (const std::invalid_argument&) {
                    ++rejected;
                }
                try {
                    (void)body.read_text({.timeout_ = -1ms});
                } catch (const std::invalid_argument&) {
                    ++rejected;
                }
                std::exception_ptr failure;
                try {
                    (void)co_await body.read({.timeout_ = 50ms});
                } catch (...) {
                    failure = std::current_exception();
                }
                read_interruptions += expect_interrupted(failure, std::errc::timed_out);
                phase = 1;
                std::string received;
                while (received.size() < 3) {
                    const auto chunk = co_await body.read_text();
                    if (!chunk) {
                        break;
                    }
                    received.append(*chunk);
                }
                ruvia::stop_source stop;
                ruvia::task_group reads(request.worker());
                const auto stopped_read = [&]() -> ruvia::task<void> {
                    try {
                        (void)co_await body.read({.stop_token_ = stop.token()});
                    } catch (...) {
                        failure = std::current_exception();
                    }
                };
                failure = nullptr;
                reads.spawn(stopped_read());
                (void)co_await ruvia::sleep_for(request.worker(), 50ms);
                stop_from_another_thread(stop);
                co_await reads.join();
                read_interruptions += expect_interrupted(failure, std::errc::operation_canceled);
                phase = 2;
                while (const auto chunk = co_await body.read_text()) {
                    received.append(*chunk);
                }
                EXPECT_EQ((co_await response.commit()), ruvia::stream_commit_result::body);
                co_await response.write(received);
                co_await response.finish();
                co_return;
            }
            if (path == "/prestopped") {
                ruvia::stop_source stop;
                stop.request_stop();
                const ruvia::http_interim_response_head hints(ruvia::http_status::early_hints);
                for (const auto attempt : {0, 1, 2, 3}) {
                    try {
                        switch (attempt) {
                            case 0:
                                (void)response.commit({.timeout_ = 0ms});
                                break;
                            case 1:
                                (void)response.write(std::string_view("x"), {.timeout_ = 0ms});
                                break;
                            case 2:
                                (void)response.finish({}, {.timeout_ = -1ms});
                                break;
                            default:
                                (void)request.inform(hints, {.timeout_ = 0ms});
                                break;
                        }
                    } catch (const std::invalid_argument&) {
                        ++rejected;
                    }
                }
                const ruvia::operation_options stopped{.stop_token_ = stop.token()};
                std::exception_ptr failure;
                try {
                    co_await request.inform(hints, stopped);
                } catch (...) {
                    failure = std::current_exception();
                }
                prestopped += expect_interrupted(failure, std::errc::operation_canceled);
                try {
                    (void)co_await response.commit(stopped);
                } catch (...) {
                    failure = std::current_exception();
                }
                prestopped += expect_interrupted(failure, std::errc::operation_canceled);
                EXPECT_EQ((co_await response.commit()), ruvia::stream_commit_result::body);
                EXPECT_EQ((co_await response.sleep(10s, stop.token())), ruvia::sleep_status::cancelled);
                auto cold_sleep = response.sleep(1ms);
                EXPECT_EQ((co_await std::move(cold_sleep)), ruvia::sleep_status::elapsed);
                try {
                    co_await response.write(std::string_view("must-not-be-sent"), stopped);
                } catch (...) {
                    failure = std::current_exception();
                }
                prestopped += expect_interrupted(failure, std::errc::operation_canceled);
                co_await response.write(std::string_view("ok"));
                try {
                    co_await response.finish({}, stopped);
                } catch (...) {
                    failure = std::current_exception();
                }
                prestopped += expect_interrupted(failure, std::errc::operation_canceled);
                EXPECT_FALSE(response.aborted());
                co_await response.finish();
                co_return;
            }
            // /write/timeout and /write/stop: the client reads nothing, so the
            // write stalls once flow control or the socket buffers are full.
            EXPECT_EQ((co_await response.commit()), ruvia::stream_commit_result::body);
            const std::string payload(64 * 1024 * 1024, 'x');
            std::exception_ptr failure;
            const bool timeout = path == "/write/timeout";
            ruvia::stop_source stop;
            ruvia::task_group writes(request.worker());
            const auto stalled_write = [&]() -> ruvia::task<void> {
                try {
                    co_await response.write(std::string_view(payload), timeout ? ruvia::operation_options{.timeout_ = 200ms} : ruvia::operation_options{.stop_token_ = stop.token()});
                } catch (...) {
                    failure = std::current_exception();
                }
            };
            writes.spawn(stalled_write());
            if (!timeout) {
                (void)co_await ruvia::sleep_for(request.worker(), 200ms);
                stop_from_another_thread(stop);
            }
            co_await writes.join();
            write_interruptions += expect_interrupted(failure, timeout ? std::errc::timed_out : std::errc::operation_canceled);
            EXPECT_TRUE(response.aborted());
            phase = 3;
        };
        ruvia::http_server server(attachment.loop(), {.request_stream_ = handle});
        server.append_listener({.address_ = "127.0.0.1", .http_ = plain.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});
        ruvia::listen_config tls{.address_ = "127.0.0.1", .https_ = secure.endpoint().port(), .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.certificate_chain_file_ = identity.ca_file_, .private_key_file_ = identity.private_key_file()}}}, .dispatch_ = ruvia::listener_dispatch::request_stream};
#if defined(RUVIA_ENABLE_HTTP3)
        tls.http3_ = udp.endpoint().port();
#endif
        server.append_listener(std::move(tls));
        std::exception_ptr failure;
        try {
            co_await server.start();
            std::vector<client_target> targets{{"http://127.0.0.1:" + std::to_string(plain.endpoint().port()), ruvia::http_client_versions{.http2_ = false}, ruvia::http_protocol_version::http11, "HTTP/1"}, {"https://127.0.0.1:" + std::to_string(secure.endpoint().port()), ruvia::http_client_versions{.http2_ = false}, ruvia::http_protocol_version::http11, "TLS HTTP/1"}};
#if defined(RUVIA_ENABLE_HTTP2)
            targets.push_back({"https://127.0.0.1:" + std::to_string(secure.endpoint().port()), ruvia::http_client_versions{.http1_ = false}, ruvia::http_protocol_version::http2, "HTTP/2"});
#endif
#if defined(RUVIA_ENABLE_HTTP3)
            targets.push_back({"https://127.0.0.1:" + std::to_string(udp.endpoint().port()), ruvia::http_client_versions{.http1_ = false, .http2_ = false, .http3_ = true}, ruvia::http_protocol_version::http3, "HTTP/3"});
#endif
            for (const auto& target : targets) {
                ruvia::http_client_config config{.base_url_ = target.base_url_, .versions_ = target.versions_};
                config.tls_.ca_file_ = identity.ca_file_;
                config.request_timeout_ = 10s;
                ruvia::http_client client(attachment.loop(), config);
                std::exception_ptr exchange_failure;
                const auto await_phase = [&](unsigned expected) -> ruvia::task<void> {
                    for (unsigned count = 0; phase != expected && count != 5000; ++count) {
                        (void)co_await ruvia::sleep_for(client.worker(), 1ms);
                    }
                    EXPECT_EQ(phase, expected) << target.label_;
                };
                try {
                    phase = 0;
                    auto exchange = unwrap_client(co_await client.executor().post("/read").upload({}));
                    co_await await_phase(1);
                    check_client(co_await exchange.body().write("abc"));
                    co_await await_phase(2);
                    check_client(co_await exchange.body().write("def"));
                    check_client(co_await exchange.body().finish());
                    auto read_response = unwrap_client(co_await exchange.response());
                    EXPECT_EQ(read_response.status(), ruvia::http_status::ok) << target.label_;
                    const auto read_bytes = unwrap_client(co_await read_response.bytes());
                    EXPECT_EQ(read_bytes.text(), "abcdef") << target.label_;

                    auto prestopped_response = unwrap_client(co_await client.executor().get("/prestopped").send());
                    EXPECT_EQ(prestopped_response.status(), ruvia::http_status::ok) << target.label_;
                    EXPECT_TRUE(prestopped_response.informational_responses().empty()) << target.label_;
                    const auto prestopped_bytes = unwrap_client(co_await prestopped_response.bytes());
                    EXPECT_EQ(prestopped_bytes.text(), "ok") << target.label_;

                    for (const std::string_view write_path : {"/write/timeout", "/write/stop"}) {
                        phase = 0;
                        auto stalled = unwrap_client(co_await client.executor().get(write_path).send());
                        EXPECT_EQ(stalled.status(), ruvia::http_status::ok) << target.label_;
                        co_await await_phase(3);
                        bool truncated = false;
                        try {
                            for (;;) {
                                if (!unwrap_client(co_await stalled.body().read())) {
                                    break;
                                }
                            }
                        } catch (const ruvia::http_client_error&) {
                            truncated = true;
                        }
                        EXPECT_TRUE(truncated) << target.label_ << " " << write_path;
                    }
                } catch (...) {
                    exchange_failure = std::current_exception();
                }
                co_await client.shutdown();
                if (exchange_failure) std::rethrow_exception(exchange_failure);
            }
            EXPECT_EQ(read_interruptions, 2 * targets.size());
            EXPECT_EQ(write_interruptions, 2 * targets.size());
            EXPECT_EQ(rejected, 6 * targets.size());
            EXPECT_EQ(prestopped, 4 * targets.size());
        } catch (...) {
            failure = std::current_exception();
        }
        co_await server.shutdown();
        attachment.request_stop();
        if (failure) std::rethrow_exception(failure);
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
}

// The same per-operation contract on established tunnels and their Capsule
// and HTTP Datagram adapters. A tunnel or capsule read that times out or is
// stopped keeps unread input, including a partly received capsule; a stop
// requested before a write, send or finish starts sends nothing; a stalled
// tunnel write that times out or is stopped aborts the tunnel.
TEST(Ruvia, tunnel_operation_options_bound_each_wait) {
    asio::io_context io;
    ruvia::blocking_pool preparation({.thread_count_ = 1});
    auto attachment = ruvia::event_loop_attachment(io, {.blocking_pool_ = &preparation});
    ruvia::test::tcp_port_reservation plain(io), secure(io);
    ruvia::test::udp_port_reservation udp(io);
    ruvia::test::tls_identity identity("localhost", "DNS:localhost,IP:127.0.0.1");
    const auto run = [&]() -> ruvia::task<void> {
        unsigned phase = 0;
        unsigned rejected = 0;
        unsigned read_interruptions = 0;
        unsigned prestopped = 0;
        unsigned write_interruptions = 0;
        const auto interrupted = [](std::exception_ptr failure, std::errc expected) {
            if (failure == nullptr) {
                return false;
            }
            try {
                std::rethrow_exception(failure);
            } catch (const std::system_error& error) {
                return error.code() == expected;
            } catch (...) {
            }
            return false;
        };
        // Runs `operation` and reports whether it failed with `expected`.
        const auto fails_with = [interrupted](ruvia::task<void> operation, std::errc expected) -> ruvia::task<bool> {
            try {
                co_await std::move(operation);
            } catch (...) {
                co_return interrupted(std::current_exception(), expected);
            }
            co_return false;
        };
        const auto stopped_options = [](ruvia::stop_source& stop) {
            stop.request_stop();
            return ruvia::operation_options{.stop_token_ = stop.token()};
        };
        // A read stopped from another thread while it waits.
        const auto stop_pending_read = [&](const ruvia::worker_ref& worker, auto read) -> ruvia::task<void> {
            ruvia::stop_source stop;
            std::exception_ptr failure;
            ruvia::task_group reads(worker);
            const auto pending = [&]() -> ruvia::task<void> {
                try {
                    (void)co_await read({.stop_token_ = stop.token()});
                } catch (...) {
                    failure = std::current_exception();
                }
            };
            reads.spawn(pending());
            (void)co_await ruvia::sleep_for(worker, 50ms);
            std::thread([&stop] {
                stop.request_stop();
            }).join();
            co_await reads.join();
            read_interruptions += interrupted(failure, std::errc::operation_canceled);
        };
        const auto handle = [&](ruvia::request_stream& stream) -> ruvia::task<void> {
            const auto& request = stream.request();
            const auto& worker = stream.worker();
            if (request.path() == "/op-capsules") {
                auto* tunnel = co_await stream.accept_tunnel(ruvia::http_status::ok, {.datagrams_ = true});
                auto channel = tunnel->capsules();
                try {
                    (void)channel.read({.timeout_ = 0ms});
                } catch (const std::invalid_argument&) {
                    ++rejected;
                }
                try {
                    (void)co_await channel.read({.timeout_ = 50ms});
                } catch (...) {
                    read_interruptions += interrupted(std::current_exception(), std::errc::timed_out);
                }
                phase = 4;
                const auto capsule = co_await channel.read();
                EXPECT_TRUE(capsule.has_value());
                co_await stop_pending_read(worker, [&](ruvia::operation_options operation) {
                    return channel.read(std::move(operation));
                });
                ruvia::stop_source stop;
                prestopped += co_await fails_with(channel.write(99, "must-not-be-sent", stopped_options(stop)), std::errc::operation_canceled);
                if (capsule) {
                    co_await channel.write(capsule->type(), capsule->text());
                }
                co_await channel.finish();
                co_return;
            }
            if (request.protocol() == "connect-udp" || request.path().starts_with("/.well-known/masque/udp/")) {
                auto* tunnel = co_await stream.accept_tunnel(request.known_method() == ruvia::http_known_method::connect ? ruvia::http_status::ok : ruvia::http_status::switching_protocols);
                auto channel = tunnel->udp();
                try {
                    (void)channel.write(std::string_view("x"), {.timeout_ = 0ms});
                } catch (const std::invalid_argument&) {
                    ++rejected;
                }
                try {
                    (void)co_await channel.read({.timeout_ = 50ms});
                } catch (...) {
                    read_interruptions += interrupted(std::current_exception(), std::errc::timed_out);
                }
                phase = 6;
                const auto datagram = co_await channel.read();
                EXPECT_TRUE(datagram.has_value());
                ruvia::stop_source stop;
                prestopped += co_await fails_with(channel.write(std::string_view("must-not-be-sent"), stopped_options(stop)), std::errc::operation_canceled);
                if (datagram) {
                    co_await channel.write(datagram->bytes());
                }
                co_await channel.finish();
                co_return;
            }
            auto* tunnel = co_await stream.accept_tunnel();
            if (request.target() == "read.test:443") {
                for (const auto attempt : {0, 1, 2}) {
                    try {
                        if (attempt == 0) {
                            (void)tunnel->read({.timeout_ = 0ms});
                        } else if (attempt == 1) {
                            (void)tunnel->write(std::string_view("x"), {.timeout_ = -1ms});
                        } else {
                            (void)tunnel->finish({.timeout_ = 0ms});
                        }
                    } catch (const std::invalid_argument&) {
                        ++rejected;
                    }
                }
                try {
                    (void)co_await tunnel->read({.timeout_ = 50ms});
                } catch (...) {
                    read_interruptions += interrupted(std::current_exception(), std::errc::timed_out);
                }
                phase = 1;
                std::string received;
                while (received.size() < 3) {
                    const auto chunk = co_await tunnel->read();
                    if (!chunk) {
                        break;
                    }
                    received.append(reinterpret_cast<const char*>(chunk->data()), chunk->size());
                }
                co_await stop_pending_read(worker, [&](ruvia::operation_options operation) {
                    return tunnel->read(std::move(operation));
                });
                ruvia::stop_source stop;
                prestopped += co_await fails_with(tunnel->write(std::string_view("must-not-be-sent"), stopped_options(stop)), std::errc::operation_canceled);
                prestopped += co_await fails_with(tunnel->finish(stopped_options(stop)), std::errc::operation_canceled);
                phase = 2;
                while (const auto chunk = co_await tunnel->read()) {
                    received.append(reinterpret_cast<const char*>(chunk->data()), chunk->size());
                }
                co_await tunnel->write(std::string_view(received));
                co_await tunnel->finish();
                co_return;
            }
            // write-timeout.test / write-stop.test: the peer reads nothing.
            const bool timeout = request.target() == "write-timeout.test:443";
            const std::string payload(64 * 1024 * 1024, 'x');
            ruvia::stop_source stop;
            std::exception_ptr failure;
            ruvia::task_group writes(worker);
            const auto stalled_write = [&]() -> ruvia::task<void> {
                try {
                    co_await tunnel->write(std::string_view(payload), timeout ? ruvia::operation_options{.timeout_ = 200ms} : ruvia::operation_options{.stop_token_ = stop.token()});
                } catch (...) {
                    failure = std::current_exception();
                }
            };
            writes.spawn(stalled_write());
            if (!timeout) {
                (void)co_await ruvia::sleep_for(worker, 200ms);
                std::thread([&stop] {
                    stop.request_stop();
                }).join();
            }
            co_await writes.join();
            write_interruptions += interrupted(failure, timeout ? std::errc::timed_out : std::errc::operation_canceled);
            bool aborted = false;
            try {
                co_await tunnel->write(std::string_view("after"));
            } catch (const std::exception&) {
                aborted = true;
            }
            EXPECT_TRUE(aborted);
            phase = 3;
        };
        ruvia::http_server server(attachment.loop(), {.request_stream_ = handle});
        server.append_listener({.address_ = "127.0.0.1", .http_ = plain.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});
        ruvia::listen_config tls{.address_ = "127.0.0.1", .https_ = secure.endpoint().port(), .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.certificate_chain_file_ = identity.ca_file_, .private_key_file_ = identity.private_key_file()}}}, .dispatch_ = ruvia::listener_dispatch::request_stream};
#if defined(RUVIA_ENABLE_HTTP3)
        tls.http3_ = udp.endpoint().port();
#endif
        server.append_listener(std::move(tls));
        std::exception_ptr failure;
        std::size_t multiplexed_targets = 0;
        std::size_t target_count = 0;
        try {
            co_await server.start();
            std::vector<client_target> targets{{"http://127.0.0.1:" + std::to_string(plain.endpoint().port()), ruvia::http_client_versions{.http2_ = false}, ruvia::http_protocol_version::http11, "HTTP/1"}, {"https://127.0.0.1:" + std::to_string(secure.endpoint().port()), ruvia::http_client_versions{.http2_ = false}, ruvia::http_protocol_version::http11, "TLS HTTP/1"}};
#if defined(RUVIA_ENABLE_HTTP2)
            targets.push_back({"https://127.0.0.1:" + std::to_string(secure.endpoint().port()), ruvia::http_client_versions{.http1_ = false}, ruvia::http_protocol_version::http2, "HTTP/2"});
#endif
#if defined(RUVIA_ENABLE_HTTP3)
            targets.push_back({"https://127.0.0.1:" + std::to_string(udp.endpoint().port()), ruvia::http_client_versions{.http1_ = false, .http2_ = false, .http3_ = true}, ruvia::http_protocol_version::http3, "HTTP/3"});
#endif
            target_count = targets.size();
            for (const auto& target : targets) {
                const bool multiplexed = target.version_ != ruvia::http_protocol_version::http11;
                multiplexed_targets += multiplexed;
                ruvia::http_client_config config{.base_url_ = target.base_url_, .versions_ = target.versions_};
                config.tls_.ca_file_ = identity.ca_file_;
                config.request_timeout_ = 10s;
                ruvia::http_client client(attachment.loop(), config);
                std::exception_ptr exchange_failure;
                const auto await_phase = [&](unsigned expected) -> ruvia::task<void> {
                    for (unsigned count = 0; phase != expected && count != 5000; ++count) {
                        (void)co_await ruvia::sleep_for(client.worker(), 1ms);
                    }
                    EXPECT_EQ(phase, expected) << target.label_;
                };
                try {
                    {
                        phase = 0;
                        auto opened = unwrap_client(co_await client.executor().connect("read.test:443").open());
                        auto* tunnel = opened.tunnel();
                        EXPECT_TRUE(tunnel != nullptr) << target.label_;
                        if (tunnel != nullptr) {
                            co_await await_phase(1);
                            co_await tunnel->stream().write("abc");
                            co_await await_phase(2);
                            co_await tunnel->stream().write("def");
                            co_await tunnel->stream().finish();
                            std::string echoed;
                            while (auto chunk = co_await tunnel->stream().read_text()) {
                                echoed.append(*chunk);
                            }
                            EXPECT_EQ(echoed, "abcdef") << target.label_;
                        }
                    }
                    for (const std::string_view authority : {"write-timeout.test:443", "write-stop.test:443"}) {
                        phase = 0;
                        auto opened = unwrap_client(co_await client.executor().connect(authority).open());
                        EXPECT_TRUE(opened.tunnel() != nullptr) << target.label_;
                        co_await await_phase(3);
                        if (auto* tunnel = opened.tunnel()) {
                            tunnel->stream().abort();
                        }
                    }
                    {
                        phase = 0;
                        auto opened = unwrap_client(co_await client.executor().connect_udp("/.well-known/masque/udp/echo.test/53/").open());
                        auto* tunnel = opened.tunnel();
                        EXPECT_TRUE(tunnel != nullptr) << target.label_;
                        if (tunnel != nullptr) {
                            auto channel = tunnel->stream().udp();
                            // The client adapter keeps the contract in the client's error family.
                            const auto client_failure = [](auto operation) -> ruvia::task<std::optional<std::error_code>> {
                                try {
                                    (void)co_await std::move(operation);
                                } catch (const ruvia::http_client_error& error) {
                                    co_return error.code();
                                }
                                co_return std::nullopt;
                            };
                            EXPECT_THROW((void)channel.read({.timeout_ = 0ms}), std::invalid_argument);
                            EXPECT_TRUE((co_await client_failure(channel.read({.timeout_ = 30ms}))) == std::make_error_code(std::errc::timed_out)) << target.label_;
                            ruvia::stop_source stop;
                            stop.request_stop();
                            EXPECT_TRUE((co_await client_failure(channel.write(std::string_view("lost"), {.stop_token_ = stop.token()}))) == std::make_error_code(std::errc::operation_canceled)) << target.label_;
                            co_await await_phase(6);
                            co_await channel.write(std::string_view("dgram"));
                            const auto echoed = co_await channel.read();
                            EXPECT_TRUE(echoed.has_value()) << target.label_;
                            if (echoed) {
                                EXPECT_EQ(echoed->text(), "dgram") << target.label_;
                            }
                            EXPECT_FALSE((co_await channel.read()).has_value()) << target.label_;
                            co_await channel.finish();
                        }
                    }
                    if (multiplexed) {
                        phase = 0;
                        auto opened = unwrap_client(co_await client.executor().connect("localhost").protocol("op-capsules").target("/op-capsules").open());
                        auto* tunnel = opened.tunnel();
                        EXPECT_TRUE(tunnel != nullptr) << target.label_;
                        if (tunnel != nullptr) {
                            // A capsule of type 17 with a 15-byte payload, sent in two
                            // writes so a read can time out holding its first half.
                            co_await tunnel->stream().write(
                                std::string_view("\x11\x0f"
                                                 "capsule"));
                            co_await await_phase(4);
                            co_await tunnel->stream().write(std::string_view("-payload"));
                            std::string echoed;
                            while (auto chunk = co_await tunnel->stream().read_text()) {
                                echoed.append(*chunk);
                            }
                            co_await tunnel->stream().finish();
                            EXPECT_EQ(echoed,
                                std::string_view("\x11\x0f"
                                                 "capsule-payload"))
                                << target.label_;
                        }
                    }
                } catch (...) {
                    exchange_failure = std::current_exception();
                }
                co_await client.shutdown();
                if (exchange_failure) std::rethrow_exception(exchange_failure);
            }
        } catch (...) {
            failure = std::current_exception();
        }
        co_await server.shutdown();
        attachment.request_stop();
        if (failure) std::rethrow_exception(failure);
        // Per target: tunnel 3 + udp 1 rejections, plus capsules 1 when multiplexed.
        EXPECT_EQ(rejected, 4 * target_count + multiplexed_targets);
        // Tunnel timeout and stop, udp timeout; capsule timeout and stop.
        EXPECT_EQ(read_interruptions, 3 * target_count + 2 * multiplexed_targets);
        EXPECT_EQ(prestopped, 3 * target_count + multiplexed_targets);
        EXPECT_EQ(write_interruptions, 2 * target_count);
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
}

// pipe_to(response_stream_writer&) is one client operation bounding both its
// upstream reads and its downstream writes. A forward stopped (from another
// thread) or timed out while its upstream stalls keeps the unread body, so a
// later forward completes it; a stalled downstream write that times out
// resets the downstream request and reports the client's timeout; an
// already-stopped token forwards nothing. The upstream stalls until its
// proxy has run the interrupted forwards, and the stop waits for the client
// to receive the forwarded prefix, so neither interruption races the upstream
// or a downstream write.
TEST(Ruvia, response_pipe_bounds_upstream_reads_and_downstream_writes) {
    asio::io_context io;
    ruvia::blocking_pool preparation({.thread_count_ = 1});
    auto attachment = ruvia::event_loop_attachment(io, {.blocking_pool_ = &preparation});
    ruvia::test::tcp_port_reservation plain(io), secure(io);
    ruvia::test::udp_port_reservation udp(io);
    ruvia::test::tls_identity identity("localhost", "DNS:localhost,IP:127.0.0.1");
    const auto run = [&]() -> ruvia::task<void> {
        std::optional<ruvia::http_client> upstream;
        unsigned phase = 0;
        std::vector<std::optional<std::error_code>> outcomes;
        // The current /stalled upstream stalls until its proxy requests this.
        ruvia::stop_token upstream_release;
        // Stops the running /proxy/upstream-stalled forward; the client
        // requests it once the forwarded prefix arrived.
        ruvia::stop_source* forward_stop = nullptr;
        const auto failure_of = [](ruvia::task<tl::expected<void, ruvia::http_client_failure>> forward) -> ruvia::task<std::optional<std::error_code>> {
            const auto result = co_await std::move(forward);
            if (!result) {
                co_return result.error().code();
            }
            co_return std::nullopt;
        };
        const auto handle = [&](ruvia::request_stream& stream) -> ruvia::task<void> {
            const auto path = stream.request().path();
            auto& output = stream.stream();
            if (path == "/stalled") {
                const auto release = upstream_release;
                (void)co_await output.commit();
                co_await output.write(std::string_view("first-"));
                // Only a hang ends the stall by time.
                (void)co_await output.sleep(10s, release);
                co_await output.write(std::string_view("second"));
                co_await output.finish();
                co_return;
            }
            if (path == "/large") {
                (void)co_await output.commit();
                const std::string chunk(64 * 1024, 'x');
                for (unsigned index = 0; index != 1024; ++index) {
                    co_await output.write(std::string_view(chunk));
                }
                co_await output.finish();
                co_return;
            }
            const bool downstream = path == "/proxy/downstream-timeout";
            ruvia::stop_source release;
            upstream_release = release.token();
            auto source = unwrap_client(co_await upstream->executor().get(downstream ? "/large" : "/stalled").send());
            (void)co_await output.commit();
            EXPECT_THROW((void)source.body().pipe_to(output, {.timeout_ = 0ms}), std::invalid_argument);
            if (downstream) {
                // Only a stalled downstream write may meet the timeout, so it
                // far exceeds the work of filling what the client buffers.
                outcomes.push_back(co_await failure_of(source.body().pipe_to(output, {.timeout_ = 1s})));
                EXPECT_TRUE(output.aborted());
                phase = 1;
                co_return;
            }
            ruvia::stop_source stop;
            if (path == "/proxy/upstream-stalled") {
                // Forwards "first-", then waits on the stalled upstream until
                // the client stops it.
                forward_stop = &stop;
                outcomes.push_back(co_await failure_of(source.body().pipe_to(output, {.stop_token_ = stop.token()})));
                forward_stop = nullptr;
                // Nothing is left to forward, so only the stalled upstream
                // read can time out.
                outcomes.push_back(co_await failure_of(source.body().pipe_to(output, {.timeout_ = 100ms})));
            } else {
                stop.request_stop();
                outcomes.push_back(co_await failure_of(source.body().pipe_to(output, {.stop_token_ = stop.token()})));
            }
            release.request_stop();
            check_client(co_await source.body().pipe_to(output));
            co_await output.finish();
        };
        ruvia::http_server server(attachment.loop(), {.request_stream_ = handle});
        server.append_listener({.address_ = "127.0.0.1", .http_ = plain.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});
        ruvia::listen_config tls{.address_ = "127.0.0.1", .https_ = secure.endpoint().port(), .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.certificate_chain_file_ = identity.ca_file_, .private_key_file_ = identity.private_key_file()}}}, .dispatch_ = ruvia::listener_dispatch::request_stream};
#if defined(RUVIA_ENABLE_HTTP3)
        tls.http3_ = udp.endpoint().port();
#endif
        server.append_listener(std::move(tls));
        std::exception_ptr failure;
        std::size_t target_count = 0;
        try {
            co_await server.start();
            const std::string upstream_url = "http://127.0.0.1:" + std::to_string(plain.endpoint().port());
            upstream.emplace(attachment.loop(), ruvia::http_client_config{.base_url_ = upstream_url, .versions_ = ruvia::http_client_versions{.http2_ = false}});
            std::vector<client_target> targets{{"http://127.0.0.1:" + std::to_string(plain.endpoint().port()), ruvia::http_client_versions{.http2_ = false}, ruvia::http_protocol_version::http11, "HTTP/1"}};
#if defined(RUVIA_ENABLE_HTTP2)
            targets.push_back({"https://127.0.0.1:" + std::to_string(secure.endpoint().port()), ruvia::http_client_versions{.http1_ = false}, ruvia::http_protocol_version::http2, "HTTP/2"});
#endif
#if defined(RUVIA_ENABLE_HTTP3)
            targets.push_back({"https://127.0.0.1:" + std::to_string(udp.endpoint().port()), ruvia::http_client_versions{.http1_ = false, .http2_ = false, .http3_ = true}, ruvia::http_protocol_version::http3, "HTTP/3"});
#endif
            target_count = targets.size();
            for (const auto& target : targets) {
                ruvia::http_client_config config{.base_url_ = target.base_url_, .versions_ = target.versions_};
                config.tls_.ca_file_ = identity.ca_file_;
                config.request_timeout_ = 10s;
                ruvia::http_client client(attachment.loop(), config);
                std::exception_ptr exchange_failure;
                try {
                    {
                        auto response = unwrap_client(co_await client.executor().get("/proxy/upstream-stalled").send());
                        std::string body;
                        while (body.size() < std::string_view("first-").size()) {
                            const auto chunk = unwrap_client(co_await response.body().read_text());
                            if (!chunk) {
                                break;
                            }
                            body.append(*chunk);
                        }
                        EXPECT_EQ(body, "first-") << target.label_;
                        if (forward_stop != nullptr) {
                            std::thread([stop = forward_stop] {
                                stop->request_stop();
                            }).join();
                        }
                        for (;;) {
                            const auto chunk = unwrap_client(co_await response.body().read_text());
                            if (!chunk) {
                                break;
                            }
                            body.append(*chunk);
                        }
                        EXPECT_EQ(body, "first-second") << target.label_;
                    }
                    auto prestopped = unwrap_client(co_await client.executor().get("/proxy/prestopped").send());
                    const auto prestopped_body = unwrap_client(co_await prestopped.bytes());
                    EXPECT_EQ(prestopped_body.text(), "first-second") << target.label_;
                    phase = 0;
                    auto stalled = unwrap_client(co_await client.executor().get("/proxy/downstream-timeout").send());
                    for (unsigned count = 0; phase != 1 && count != 5000; ++count) {
                        (void)co_await ruvia::sleep_for(client.worker(), 1ms);
                    }
                    EXPECT_EQ(phase, 1U) << target.label_;
                    bool truncated = false;
                    try {
                        while (unwrap_client(co_await stalled.body().read())) {
                        }
                    } catch (const ruvia::http_client_error&) {
                        truncated = true;
                    }
                    EXPECT_TRUE(truncated) << target.label_;
                } catch (...) {
                    exchange_failure = std::current_exception();
                }
                co_await client.shutdown();
                if (exchange_failure) std::rethrow_exception(exchange_failure);
            }
        } catch (...) {
            failure = std::current_exception();
        }
        if (upstream) {
            co_await upstream->shutdown();
        }
        co_await server.shutdown();
        attachment.request_stop();
        if (failure) std::rethrow_exception(failure);
        EXPECT_EQ(outcomes.size(), 4 * target_count);
        // Per target: stalled upstream stopped, then timed out; prestopped;
        // stalled downstream timed out.
        for (std::size_t index = 0; index + 3 < outcomes.size(); index += 4) {
            EXPECT_TRUE(outcomes[index] == std::make_error_code(std::errc::operation_canceled)) << index / 4;
            EXPECT_TRUE(outcomes[index + 1] == std::make_error_code(std::errc::timed_out)) << index / 4;
            EXPECT_TRUE(outcomes[index + 2] == std::make_error_code(std::errc::operation_canceled)) << index / 4;
            EXPECT_TRUE(outcomes[index + 3] == std::make_error_code(std::errc::timed_out)) << index / 4;
        }
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
}

TEST(Ruvia, response_pipe_upstream_truncation_never_finishes_a_committed_destination) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    ruvia::test::tcp_port_reservation port(io);
    const auto run = [&]() -> ruvia::task<void> {
        const auto origin = "http://127.0.0.1:" + std::to_string(port.endpoint().port());
        ruvia::http_client upstream(attachment.loop(), {.base_url_ = origin, .versions_ = {.http2_ = false}});
        ruvia::http_client downstream(attachment.loop(), {.base_url_ = origin});
        ruvia::stop_token break_source;
        ruvia::http_server server(attachment.loop(), {.request_stream_ = [&](ruvia::request_stream& request) -> ruvia::task<void> {
            const auto path = request.request().path();
            auto& writer = request.stream();
            if (path == "/source") {
                const auto stop = break_source;
                (void)co_await writer.commit();
                co_await writer.write("prefix");
                (void)co_await writer.sleep(3s, stop);
                request.reset_stream();
            } else if (path == "/ping") {
                co_await writer.finish();
            } else {
                ruvia::stop_source stop;
                if (path == "/preflight") {
                    break_source = stop.token();
                }
                auto response = unwrap_client(co_await upstream.executor().get("/source").send());
                if (path == "/preflight") {
                    stop.request_stop();
                    for (;;) {
                        const auto part = co_await response.body().read();
                        if (!part) {
                            break;
                        }
                        if (!*part) {
                            throw std::runtime_error("broken source ended cleanly");
                        }
                    }
                    const auto result = co_await response.pipe_to(request);
                    EXPECT_FALSE(result.has_value());
                    EXPECT_FALSE(writer.committed());
                    EXPECT_FALSE(writer.aborted());
                    (void)co_await writer.commit();
                    co_await writer.write("fallback");
                    co_await writer.finish();
                    co_return;
                }
                if (path == "/body") {
                    (void)co_await writer.commit();
                    const auto result = co_await response.body().pipe_to(writer);
                    EXPECT_FALSE(result);
                } else {
                    const auto result = co_await response.pipe_to(request);
                    EXPECT_FALSE(result);
                }
                // Return normally: the framework must not end the body for us.
            }
        }});
        server.append_listener({.address_ = "127.0.0.1", .http_ = port.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});
        std::exception_ptr failure;
        try {
            co_await server.start();
            std::vector<ruvia::http_client_versions> versions{{.http2_ = false}};
#ifdef RUVIA_ENABLE_HTTP2
            versions.push_back({.http1_ = false, .http2_ = true});
#endif
            for (const auto version : versions) {
                auto fallback = unwrap_client(co_await downstream.executor().get("/preflight").configure({.versions_ = version}).send());
                const auto answer = unwrap_client(co_await fallback.bytes());
                EXPECT_EQ(answer.text(), "fallback");
                for (const auto path : {"/body", "/full"}) {
                    ruvia::stop_source stop;
                    break_source = stop.token();
                    auto response = unwrap_client(co_await downstream.executor().get(path).configure({.versions_ = version}).send());
                    EXPECT_EQ(response.protocol_version(), version.http2_ ? ruvia::http_protocol_version::http2 : ruvia::http_protocol_version::http11);
                    if (version.http1_) {
                        EXPECT_EQ(response.framing(), ruvia::http_client_response_framing::chunked);
                    }
                    std::string prefix;
                    while (prefix.size() < 6) {
                        const auto part = unwrap_client(co_await response.body().read_text());
                        if (!part) break;
                        prefix.append(*part);
                    }
                    EXPECT_EQ(prefix, "prefix");
                    stop.request_stop();
                    const auto end = co_await response.body().read_text({.timeout_ = 2s});
                    EXPECT_FALSE(end.has_value());
                    if (!end) {
                        EXPECT_NE(end.error().code(), std::errc::timed_out);
                    }
                    auto ping = unwrap_client(co_await downstream.executor().get("/ping").configure({.versions_ = version}).send());
                    EXPECT_EQ(ping.connection_info().id_ == response.connection_info().id_, version.http2_);
                    EXPECT_TRUE(unwrap_client(co_await ping.bytes()).empty());
                }
            }
        } catch (...) {
            failure = std::current_exception();
        }
        co_await downstream.shutdown();
        co_await upstream.shutdown();
        co_await server.shutdown();
        attachment.request_stop();
        if (failure) std::rethrow_exception(failure);
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
}

TEST(Ruvia, response_pipe_to_request_stream_forwards_status_headers_body_and_trailers) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    ruvia::test::tcp_port_reservation port(io);
    const auto run = [&]() -> ruvia::task<void> {
        const auto origin = "http://127.0.0.1:" + std::to_string(port.endpoint().port());
        ruvia::http_client upstream(attachment.loop(), {.base_url_ = origin, .versions_ = {.http2_ = false}});
#ifdef RUVIA_ENABLE_HTTP2
        ruvia::http_client multiplexed(attachment.loop(), {.base_url_ = origin, .versions_ = {.http1_ = false, .http2_ = true}});
#endif
        ruvia::http_server server(attachment.loop(), {.request_stream_ = [&](ruvia::request_stream& request) -> ruvia::task<void> {
            const auto path = request.request().path();
            if (path == "/source" || path == "/source-fixed" || path == "/source-fixed-trailers") {
                const bool fixed = path != "/source";
                const bool trailing_fixed = path == "/source-fixed-trailers";
                static const std::array headers{
                    ruvia::http_header_view{"x-end-to-end", "retained"},
                    ruvia::http_header_view{"connection", "x-private"},
                    ruvia::http_header_view{"x-private", "removed"},
                    ruvia::http_header_view{"content-length", "14"},
                };
                static const std::array multiplexed_headers{ruvia::http_header_view{"content-length", "14"}, ruvia::http_header_view{"trailer", "x-checksum"}};
                const auto fields = trailing_fixed ? std::span<const ruvia::http_header_view>(multiplexed_headers) : std::span(headers).first(fixed ? 4 : 3);
                if (!fixed) {
                    request.response_overrides().header("trailer", "x-checksum, x-private, x-complete");
                }
                const auto committed = co_await request.stream({.status_ = ruvia::http_status::created, .headers_ = fields}).commit();
                if (committed == ruvia::stream_commit_result::body) {
                    co_await request.stream().write("forwarded-body");
                    const std::array trailers{
                        ruvia::http_header_view{"x-checksum", "complete"},
                        ruvia::http_header_view{"x-private", "internal-trailer"},
                        ruvia::http_header_view{"x-complete", "yes"},
                    };
                    const auto trailer_count = fixed ? static_cast<std::size_t>(trailing_fixed) : trailers.size();
                    co_await request.stream().finish(std::span(trailers).first(trailer_count));
                }
            } else if (path == "/source-empty" || path == "/source-conditional") {
                request.response_overrides().header("cache-control", "no-transform");
                if (path == "/source-empty") {
                    (void)co_await request.stream({.status_ = ruvia::http_status::no_content}).commit();
                } else {
                    const std::array fields{ruvia::http_header_view{"etag", "\"fixed\""}, ruvia::http_header_view{"content-length", "14"}};
                    if (request.request().header("if-none-match") == "\"fixed\"") {
                        (void)co_await request.stream({.status_ = ruvia::http_status::not_modified, .headers_ = fields}).commit();
                    } else {
                        (void)co_await request.stream({.headers_ = fields}).commit();
                        co_await request.stream().write("forwarded-body");
                        co_await request.stream().finish();
                    }
                }
            } else {
#ifdef RUVIA_ENABLE_HTTP2
                if (path == "/proxy-multiplexed") {
                    auto response = unwrap_client(co_await multiplexed.executor().get("/source-fixed-trailers").send());
                    EXPECT_EQ(response.protocol_version(), ruvia::http_protocol_version::http2);
                    check_client(co_await response.pipe_to(request));
                    co_return;
                }
#endif
                std::string_view source_path = "/source";
                if (path == "/proxy-fixed") {
                    source_path = "/source-fixed";
                } else if (path == "/proxy-empty") {
                    source_path = "/source-empty";
                } else if (path == "/proxy-conditional") {
                    source_path = "/source-conditional";
                }
                auto source = request.request().known_method() == ruvia::http_known_method::head ? upstream.executor().head("/source-fixed") : upstream.executor().get(source_path);
                if (auto condition = request.request().header("if-none-match")) {
                    source.set_header("if-none-match", *condition);
                }
                auto response = unwrap_client(co_await std::move(source).send());
                if (path != "/proxy") {
                    EXPECT_TRUE(response.connection_info().reused_);
                }
                if (path == "/proxy") {
                    EXPECT_EQ(response.header("trailer"), "x-checksum, x-private, x-complete");
                }
                check_client(co_await response.pipe_to(request));
                EXPECT_FALSE(unwrap_client(co_await response.body().read()));
            }
        }});
        server.append_listener({.address_ = "127.0.0.1", .http_ = port.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});
        ruvia::http_client downstream(attachment.loop(), {.base_url_ = origin, .versions_ = {.http2_ = false}});
        std::exception_ptr failure;
        try {
            co_await server.start();
            auto response = unwrap_client(co_await downstream.executor().get("/proxy").send());
            EXPECT_EQ(response.status(), ruvia::http_status::created);
            EXPECT_EQ(response.header("x-end-to-end").value_or(""), "retained");
            EXPECT_FALSE(response.header("x-private").has_value());
            EXPECT_EQ(response.header("trailer"), "x-checksum, x-complete");
            const auto body = unwrap_client(co_await response.bytes());
            EXPECT_EQ(body.text(), "forwarded-body");
            EXPECT_EQ(response.trailers().size(), 2U);
            EXPECT_EQ(response.trailer("x-checksum"), "complete");
            EXPECT_EQ(response.trailer("x-complete"), "yes");
            EXPECT_FALSE(response.trailer("x-private"));
            auto fixed = unwrap_client(co_await downstream.executor().get("/proxy-fixed").send());
            EXPECT_EQ(fixed.status(), ruvia::http_status::created);
            EXPECT_EQ(fixed.content_length(), 14U);
            EXPECT_EQ(fixed.framing(), ruvia::http_client_response_framing::fixed_length);
            EXPECT_FALSE(fixed.header("transfer-encoding"));
            EXPECT_FALSE(fixed.header("x-private"));
            const auto fixed_body = unwrap_client(co_await fixed.bytes());
            EXPECT_EQ(fixed_body.text(), "forwarded-body");
            EXPECT_TRUE(fixed.trailers().empty());
            auto head = unwrap_client(co_await downstream.executor().head("/proxy-fixed").send());
            EXPECT_EQ(head.status(), ruvia::http_status::created);
            EXPECT_EQ(head.content_length(), 14U);
            EXPECT_FALSE(head.header("transfer-encoding"));
            EXPECT_TRUE(unwrap_client(co_await head.bytes()).empty());
            EXPECT_TRUE(head.trailers().empty());
            auto empty = unwrap_client(co_await downstream.executor().get("/proxy-empty").send());
            EXPECT_EQ(empty.status(), ruvia::http_status::no_content);
            EXPECT_EQ(empty.header("cache-control"), "no-transform");
            EXPECT_FALSE(empty.header("content-length"));
            EXPECT_FALSE(empty.header("transfer-encoding"));
            EXPECT_TRUE(unwrap_client(co_await empty.bytes()).empty());
            EXPECT_TRUE(empty.trailers().empty());
            auto conditional = unwrap_client(co_await downstream.executor().get("/proxy-conditional").set_header("if-none-match", "\"fixed\"").send());
            EXPECT_EQ(conditional.status(), ruvia::http_status::not_modified);
            EXPECT_EQ(conditional.header("cache-control"), "no-transform");
            EXPECT_EQ(conditional.header("etag"), "\"fixed\"");
            EXPECT_EQ(conditional.content_length(), 14U);
            EXPECT_FALSE(conditional.header("transfer-encoding"));
            EXPECT_TRUE(unwrap_client(co_await conditional.bytes()).empty());
            EXPECT_TRUE(conditional.trailers().empty());
#ifdef RUVIA_ENABLE_HTTP2
            auto trailing = unwrap_client(co_await downstream.executor().get("/proxy-multiplexed").send());
            EXPECT_FALSE(trailing.content_length());
            EXPECT_EQ(trailing.header("trailer"), "x-checksum");
            EXPECT_EQ(trailing.framing(), ruvia::http_client_response_framing::chunked);
            const auto trailing_body = unwrap_client(co_await trailing.bytes());
            EXPECT_EQ(trailing_body.text(), "forwarded-body");
            EXPECT_EQ(trailing.trailer("x-checksum"), "complete");
#endif
        } catch (...) {
            failure = std::current_exception();
        }
        co_await downstream.shutdown();
        co_await upstream.shutdown();
#ifdef RUVIA_ENABLE_HTTP2
        co_await multiplexed.shutdown();
#endif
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

TEST(Ruvia, response_pipe_to_request_stream_respects_no_transform) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    ruvia::test::tcp_port_reservation port(io);
    constexpr std::string_view gzip_body("\x1f\x8b\x08\x00\x00\x00\x00\x00\x02\xff\x2b\xc8\x49\xcc\xcc\x53\x28\x4a\x2d\x28\x4a\x2d\x4e\xcd\x2b\x49\x2c\xc9\xcc\xcf\x03\x00\x67\x92\xf0\x38\x14\x00\x00\x00", 40);
    const auto run = [&]() -> ruvia::task<void> {
        const auto origin = "http://127.0.0.1:" + std::to_string(port.endpoint().port());
        ruvia::http_client upstream(attachment.loop(), {.base_url_ = origin, .versions_ = {.http2_ = false}});
        ruvia::http_client downstream(attachment.loop(), {.base_url_ = origin, .decode_content_ = false, .versions_ = {.http2_ = false}});
        ruvia::http_server server(attachment.loop(), {.request_stream_ = [&](ruvia::request_stream& request) -> ruvia::task<void> {
            const auto path = request.request().path();
            if (path == "/source") {
                auto response = request.response_body(gzip_body);
                response.header("cache-control", "public, no-transform");
                response.header("content-encoding", "gzip");
                request.respond(std::move(response));
                co_return;
            }
            auto source = upstream.executor().get("/source").set_header("accept-encoding", "gzip");
            if (path == "/proxy-raw") {
                source.configure({.decode_content_ = false});
            }
            auto response = unwrap_client(co_await std::move(source).send());
            if (path == "/proxy-after-taking-headers") {
                (void)std::move(response).take_headers();
            }
            try {
                check_client(co_await response.pipe_to(request));
            } catch (const std::logic_error& error) {
                EXPECT_NE(std::string_view(error.what()).find("decode_content_ = false"), std::string_view::npos);
                auto fallback = request.text("upstream data unavailable without transformation");
                fallback.status(ruvia::http_status::bad_gateway);
                request.respond(std::move(fallback));
            }
        }});
        server.append_listener({.address_ = "127.0.0.1", .http_ = port.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});
        std::exception_ptr failure;
        try {
            co_await server.start();
            for (const auto path : {"/proxy", "/proxy-after-taking-headers"}) {
                auto rejected = unwrap_client(co_await downstream.executor().get(path).set_header("accept-encoding", "gzip").send());
                EXPECT_EQ(rejected.status(), ruvia::http_status::bad_gateway);
                const auto body = unwrap_client(co_await rejected.bytes());
                EXPECT_EQ(body.text(), "upstream data unavailable without transformation");
            }
            auto raw = unwrap_client(co_await downstream.executor().get("/proxy-raw").set_header("accept-encoding", "gzip").send());
            EXPECT_EQ(raw.status(), ruvia::http_status::ok);
            EXPECT_EQ(raw.header("cache-control"), "public, no-transform");
            EXPECT_EQ(raw.header("content-encoding"), "gzip");
            const auto raw_body = unwrap_client(co_await raw.bytes());
            EXPECT_EQ(raw_body.text(), gzip_body);
            auto head = unwrap_client(co_await downstream.executor().head("/proxy").set_header("accept-encoding", "gzip").send());
            EXPECT_EQ(head.status(), ruvia::http_status::ok);
            EXPECT_EQ(head.header("cache-control"), "public, no-transform");
            EXPECT_TRUE(unwrap_client(co_await head.bytes()).empty());
            auto endpoint = unwrap_client(co_await upstream.executor().get("/source").set_header("accept-encoding", "gzip").send());
            EXPECT_FALSE(endpoint.header("content-encoding"));
            const auto decoded = unwrap_client(co_await endpoint.bytes());
            EXPECT_EQ(decoded.text(), "plain representation");
        } catch (...) {
            failure = std::current_exception();
        }
        co_await downstream.shutdown();
        co_await upstream.shutdown();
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

// policy() fields reach the CONNECT 2xx head committed by accept_tunnel().
TEST(Ruvia, request_stream_policy_reaches_accepted_tunnel_head) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    ruvia::test::tcp_port_reservation port(io);
    const auto run = [&]() -> ruvia::task<void> {
        const auto origin = "http://127.0.0.1:" + std::to_string(port.endpoint().port());
        ruvia::http_server server(attachment.loop(), {.request_stream_ = [&](ruvia::request_stream& request) -> ruvia::task<void> {
            request.response_overrides().header("x-tunnel-policy", "applied");
            auto* tunnel = co_await request.accept_tunnel(ruvia::http_status::ok);
            co_await echo_tunnel(*tunnel);
        }});
        server.append_listener({.address_ = "127.0.0.1", .http_ = port.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});
        ruvia::http_client client(attachment.loop(), {.base_url_ = origin, .versions_ = {.http2_ = false}});
        std::exception_ptr failure;
        try {
            co_await server.start();
            auto opened = unwrap_client(co_await client.executor().connect("policy.test:443").open());
            auto* tunnel = opened.tunnel();
            EXPECT_TRUE(tunnel != nullptr);
            if (tunnel != nullptr) {
                EXPECT_EQ(tunnel->status().value(), 200);
                EXPECT_EQ(tunnel->header("x-tunnel-policy").value_or(""), "applied");
                co_await tunnel->stream().write(std::string_view("policy"));
                co_await tunnel->stream().finish();
                std::string echoed;
                while (auto chunk = co_await tunnel->stream().read_text()) {
                    echoed.append(*chunk);
                }
                EXPECT_EQ(echoed, "policy");
            }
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

// The response builders a request_stream callback shares with context: the
// answer is built from the request and handed to respond(), and policy()
// fields join whichever response is delivered.
TEST(Ruvia, request_stream_builders_answer_from_request_state) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    ruvia::test::tcp_port_reservation port(io);
    const auto run = [&]() -> ruvia::task<void> {
        const auto origin = "http://127.0.0.1:" + std::to_string(port.endpoint().port());
        ruvia::http_server server(attachment.loop(), {.request_stream_ = [](ruvia::request_stream& request) -> ruvia::task<void> {
            request.response_overrides().header("x-policy", "applied");
            const auto tenant = request.request().header("x-tenant");
            if (!tenant) {
                request.respond(request.error_response({.status_ = ruvia::http_status::unprocessable_content, .code_ = "tenant_required", .message_ = "x-tenant is required"}));
                co_return;
            }
            request_stream_builder_reply reply;
            reply.set<"path">(request.request().path());
            reply.set<"tenant">(*tenant);
            request.respond(request.json(reply, {.status_ = ruvia::http_status::created}));
        }});
        server.append_listener({.address_ = "127.0.0.1", .http_ = port.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});
        ruvia::http_client client(attachment.loop(), {.base_url_ = origin, .versions_ = {.http2_ = false}});
        std::exception_ptr failure;
        try {
            co_await server.start();
            auto created = unwrap_client(co_await client.executor().get("/items/7").set_header("x-tenant", "acme").send());
            EXPECT_EQ(created.status(), ruvia::http_status::created);
            EXPECT_EQ(created.header("content-type").value_or(""), "application/json");
            EXPECT_EQ(created.header("x-policy").value_or(""), "applied");
            const auto created_body = unwrap_client(co_await created.bytes());
            EXPECT_EQ(created_body.text(), std::string_view(R"({"path":"/items/7","tenant":"acme"})"));

            auto refused = unwrap_client(co_await client.executor().get("/items/7").send());
            EXPECT_EQ(refused.status(), ruvia::http_status::unprocessable_content);
            EXPECT_EQ(refused.header("content-type").value_or(""), "application/problem+json");
            EXPECT_EQ(refused.header("x-policy").value_or(""), "applied");
            const auto refused_body = unwrap_client(co_await refused.bytes());
            EXPECT_NE(refused_body.text().find(R"("status":422)"), std::string_view::npos);
            EXPECT_NE(refused_body.text().find(R"("detail":"x-tenant is required","code":"tenant_required")"), std::string_view::npos);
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

// stream_text() and stream_sse() stage the same default head for a
// request_stream callback as for a route, and the caller's status is kept.
TEST(Ruvia, request_stream_text_and_event_streams_stage_their_default_head) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    ruvia::test::tcp_port_reservation port(io);
    const auto run = [&]() -> ruvia::task<void> {
        const auto origin = "http://127.0.0.1:" + std::to_string(port.endpoint().port());
        ruvia::http_server server(attachment.loop(), {.request_stream_ = [](ruvia::request_stream& request) -> ruvia::task<void> {
            if (request.request().path() == "/events") {
                auto events = request.stream_sse();
                if (co_await events.commit() == ruvia::stream_commit_result::body) {
                    co_await request.stream().write(": keep-alive\n\n");
                    co_await events.write({.data_ = " caf\xc3\xa9\r\n\xf0\x9f\x98\x80\r", .event_ = "update", .id_ = "\xe2\x82\xac", .retry_ = std::chrono::milliseconds{25}});
                    auto resumed = request.stream_sse();
                    co_await resumed.write({.id_ = std::string_view{}, .retry_ = std::chrono::milliseconds{0}});
                    co_await resumed.write({.data_ = ""});
                    co_await resumed.finish();
                }
                co_return;
            }
            if (request.request().path() == "/events-params") {
                request.response_overrides().header("Content-Type", "Text/Event-Stream; charset=UTF-8");
                auto& raw = request.stream();
                if (co_await raw.commit() == ruvia::stream_commit_result::body) {
                    auto events = request.stream_sse();
                    co_await events.write({.data_ = "tick"});
                    co_await events.finish();
                }
                co_return;
            }
            if (request.request().path() == "/events-end") {
                auto events = request.stream_sse({.status_ = ruvia::http_status::no_content});
                EXPECT_EQ(co_await events.commit(), ruvia::stream_commit_result::completed);
                co_return;
            }
            auto& text = request.stream_text({.status_ = ruvia::http_status::accepted});
            if (co_await text.commit() == ruvia::stream_commit_result::body) {
                EXPECT_THROW((void)request.stream_sse(), std::logic_error);
                co_await text.write("streamed-text");
                co_await text.finish();
            }
        }});
        server.append_listener({.address_ = "127.0.0.1", .http_ = port.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});
        ruvia::http_client client(attachment.loop(), {.base_url_ = origin, .versions_ = {.http2_ = false}});
        std::exception_ptr failure;
        try {
            co_await server.start();
            auto text = unwrap_client(co_await client.executor().get("/text").send());
            EXPECT_EQ(text.status(), ruvia::http_status::accepted);
            EXPECT_EQ(text.header("content-type").value_or(""), "text/plain; charset=UTF-8");
            EXPECT_EQ(text.header("x-content-type-options").value_or(""), "nosniff");
            const auto text_body = unwrap_client(co_await text.bytes());
            EXPECT_EQ(text_body.text(), "streamed-text");

            auto events = unwrap_client(co_await client.executor().get("/events").send());
            EXPECT_EQ(events.status(), ruvia::http_status::ok);
            EXPECT_EQ(events.header("content-type").value_or(""), "text/event-stream");
            EXPECT_EQ(events.header("cache-control").value_or(""), "no-cache");
            const auto events_body = unwrap_client(co_await events.bytes());
            EXPECT_EQ(events_body.text(),
                ": keep-alive\n\n"
                "event: update\nid: \xe2\x82\xac\nretry: 25\n"
                "data:  caf\xc3\xa9\ndata: \xf0\x9f\x98\x80\ndata: \n\n"
                "id:\nretry: 0\n\n"
                "data: \n\n");

            auto parameterized = unwrap_client(co_await client.executor().get("/events-params").send());
            EXPECT_EQ(parameterized.status(), ruvia::http_status::ok);
            EXPECT_EQ(parameterized.header("content-type").value_or(""), "Text/Event-Stream; charset=UTF-8");
            const auto parameterized_body = unwrap_client(co_await parameterized.bytes());
            EXPECT_EQ(parameterized_body.text(), "data: tick\n\n");

            auto end = unwrap_client(co_await client.executor().get("/events-end").send());
            EXPECT_EQ(end.status(), ruvia::http_status::no_content);
            const auto end_body = unwrap_client(co_await end.bytes());
            EXPECT_TRUE(end_body.empty());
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

#if defined(RUVIA_ENABLE_HTTP2)
TEST(Ruvia, response_pipe_retains_blocked_body_when_upstream_pool_shuts_down) {
    asio::io_context io;
    auto attachment = ruvia::event_loop_attachment(io);
    ruvia::test::tcp_port_reservation port(io);
    const auto loop_for_worker = attachment.loop();
    const auto worker = loop_for_worker.worker();
    ruvia::worker_signal head_seen(worker), peer_done(worker);
    std::binary_semaphore ready(0), pool_stopped(0);
    std::exception_ptr peer_failure;
    std::string payload(65536, '\0');
    for (std::size_t index = 0; index < payload.size(); ++index) {
        payload[index] = static_cast<char>('A' + (index / 257) % 23);
    }
    const auto origin = "http://127.0.0.1:" + std::to_string(port.endpoint().port());
    ruvia::http_client upstream(attachment.loop(), {.base_url_ = origin, .versions_ = {.http2_ = false}});
    ruvia::http_server server(attachment.loop(), {.request_stream_ = [&](ruvia::request_stream& request) -> ruvia::task<void> {
        if (request.request().path() == "/source") {
            const auto length = std::to_string(payload.size());
            const std::array fields{ruvia::http_header_view{"content-length", length}};
            (void)co_await request.stream({.headers_ = fields}).commit();
            co_await request.stream().write(payload);
            co_await request.stream().finish();
        } else {
            auto response = unwrap_client(co_await upstream.executor().get("/source").send());
            check_client(co_await response.pipe_to(request));
        }
    }});
    server.append_listener({.address_ = "127.0.0.1", .http_ = port.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});
    std::thread peer([&] {
        ready.acquire();
        try {
            asio::io_context peer_io;
            asio::ip::tcp::socket socket(peer_io);
            socket.connect(port.endpoint());
            const auto deadline = std::chrono::steady_clock::now() + 5s;
            std::string wire = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
            // Zero stream credit holds the forwarded input across pool retirement.
            ruvia::test::append_frame(wire, ruvia::http2_frame_type::settings, 0, 0, std::string_view("\0\4\0\0\0\0", 6));
            constexpr std::string_view request_headers = "\x82\x86\x01\x09localhost\x04\x06/proxy";
            ruvia::test::append_frame(wire, ruvia::http2_frame_type::headers, 5, 1, request_headers);
            asio::write(socket, asio::buffer(wire));
            for (;;) {
                const auto frame = ruvia::test::read_frame(socket, deadline);
                if (frame.header_.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::settings) && (frame.header_.flags_ & 1U) == 0) {
                    wire.clear();
                    ruvia::test::append_frame(wire, ruvia::http2_frame_type::settings, 1, 0, {});
                    asio::write(socket, asio::buffer(wire));
                }
                if (frame.header_.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::headers) && frame.header_.stream_id_ == 1) {
                    EXPECT_EQ(frame.header_.flags_ & 1U, 0U);
                    break;
                }
            }
            asio::post(io, [&] {
                head_seen.notify();
            });
            pool_stopped.acquire();
            wire.clear();
            ruvia::test::append_frame(wire, ruvia::http2_frame_type::window_update, 0, 0, std::string_view("\0\1\0\1", 4));
            ruvia::test::append_frame(wire, ruvia::http2_frame_type::window_update, 0, 1, std::string_view("\0\1\0\1", 4));
            asio::write(socket, asio::buffer(wire));
            std::string received;
            bool reset = false;
            for (;;) {
                const auto frame = ruvia::test::read_frame(socket, deadline);
                if (frame.header_.stream_id_ != 1) {
                    continue;
                }
                if (frame.header_.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::data)) {
                    auto content = std::string_view(frame.payload_);
                    if ((frame.header_.flags_ & 8U) != 0) {
                        if (content.empty() || static_cast<unsigned char>(content.front()) >= content.size()) {
                            throw std::runtime_error("invalid padded HTTP/2 DATA");
                        }
                        const auto padding = static_cast<unsigned char>(content.front());
                        content.remove_prefix(1);
                        content.remove_suffix(padding);
                    }
                    received.append(content);
                    if ((frame.header_.flags_ & 1U) != 0) {
                        break;
                    }
                } else if (frame.header_.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::rst_stream)) {
                    reset = true;
                    break;
                }
            }
            EXPECT_FALSE(received.empty());
            EXPECT_LE(received.size(), payload.size());
            EXPECT_EQ(received, payload.substr(0, received.size()));
            if (!reset) {
                EXPECT_EQ(received, payload);
            }
        } catch (...) {
            peer_failure = std::current_exception();
        }
        asio::post(io, [&] {
            head_seen.notify();
            peer_done.notify();
        });
    });
    const auto run = [&]() -> ruvia::task<void> {
        std::exception_ptr failure;
        bool ready_sent = false, stopped_sent = false;
        try {
            co_await server.start();
            ready.release();
            ready_sent = true;
            co_await head_seen.wait();
            co_await upstream.shutdown();
            pool_stopped.release();
            stopped_sent = true;
            co_await peer_done.wait();
        } catch (...) {
            failure = std::current_exception();
        }
        if (!ready_sent) {
            ready.release();
        }
        if (!stopped_sent) {
            pool_stopped.release();
        }
        co_await upstream.shutdown();
        co_await server.shutdown();
        attachment.request_stop();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    peer.join();
    std::move(root).take_value();
    if (peer_failure) {
        std::rethrow_exception(peer_failure);
    }
}
#endif

}  // namespace request_stream_pipe_test
