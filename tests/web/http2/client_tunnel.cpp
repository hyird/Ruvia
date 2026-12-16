#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <asio.hpp>
#include <gtest/gtest.h>

#include "content_decoding_fixture.h"
#include "http_server_fixture.h"
#include "ruvia/app.h"
#include "ruvia/channel.h"
#include "ruvia/connection_info.h"
#include "ruvia/context.h"
#include "ruvia/controller.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/http2_connection.h"
#include "ruvia/http_client.h"
#include "ruvia/http_response.h"
#include "ruvia/http_server.h"
#include "ruvia/request_stream.h"
#include "ruvia/streaming.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_signal.h"
#include "worker_task_fixture.h"
namespace client_tunnel_stream_tests {
struct tunnel_observation final {
    std::mutex mutex_;
    std::string bytes_{};
    std::atomic<bool> finish_first_{};
    std::atomic<bool> eof_{};
    [[nodiscard]] std::string received() {
        std::lock_guard lock(mutex_);
        return std::string(bytes_);
    }
};
const auto observation = std::make_shared<tunnel_observation>();
[[maybe_unused]] const bool observation_registered = [] {
    ruvia::app().use_worker_state<std::shared_ptr<tunnel_observation>>([] {
        return observation;
    });
    return true;
}();

class client_tunnel_routes final {
public:
    RUVIA_ROUTES_BEGIN(client_tunnel_routes)
    RUVIA_CONNECT("client-target.test:443", echo);
    RUVIA_CONNECT_PROTOCOL("test-protocol", "/tunnel", echo);
    const ruvia::http_tunnel_route_config capsule_route{.datagrams_ = true};
    RUVIA_CONNECT_PROTOCOL("test-capsules", "/capsules", capsules, capsule_route);
    RUVIA_CONNECT_PROTOCOL("test-no-datagrams", "/no-datagrams", no_datagrams);
    RUVIA_GET("/sibling", sibling);
    RUVIA_ROUTES_END

    ruvia::task<void> echo(ruvia::upgraded_context& c, ruvia::http_tunnel& tunnel);
    ruvia::task<void> capsules(ruvia::upgraded_context&, ruvia::http_tunnel& tunnel);
    ruvia::task<void> no_datagrams(ruvia::upgraded_context&, ruvia::http_tunnel& tunnel);
    ruvia::task<ruvia::http_response> sibling(ruvia::context& c) {
        co_return c.text("sibling");
    }
};
ruvia::task<void> client_tunnel_routes::echo(ruvia::upgraded_context& c, ruvia::http_tunnel& tunnel) {
    auto& observation_value = *c.worker_state<std::shared_ptr<tunnel_observation>>();
    {
        std::lock_guard lock(observation_value.mutex_);
        observation_value.bytes_.clear();
    }
    observation_value.eof_ = false;
    if (observation_value.finish_first_) {
        co_await tunnel.write("greeting");
        co_await tunnel.finish();
    }
    while (auto bytes = co_await tunnel.read()) {
        {
            std::lock_guard lock(observation_value.mutex_);
            observation_value.bytes_.append(reinterpret_cast<const char*>(bytes->data()), bytes->size());
        }
        if (!observation_value.finish_first_) {
            co_await tunnel.write(*bytes);
        }
    }
    observation_value.eof_ = true;
    co_await tunnel.finish();
}
TEST(Ruvia, http2_client_tunnel_owns_cold_input_half_closes_and_preserves_siblings) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    std::exception_ptr failure;
    std::optional<ruvia::http_client_tunnel> retained_tunnel;
    ruvia::test::http_server_fixture server;
    auto run = [&]() -> ruvia::task<void> {
        const auto loop_for_worker_value = attachment.loop();
        const auto& worker_value = loop_for_worker_value.worker();
        auto& observation_value = *observation;
        const std::string client_url("http://127.0.0.1:" + std::string(std::to_string(server.endpoint().port())));
        ruvia::http_client client(attachment.loop(), {.base_url_ = client_url, .connection_limits_ = {.max_open_ = 1}, .request_timeout_ = std::chrono::seconds(5), .max_response_bytes_ = 16384, .versions_ = ruvia::http_client_versions{.http1_ = false}});
        const auto client_origin = client.executor();
        try {
            for (unsigned round = 0; round != 4; ++round) {
                observation_value.finish_first_ = round >= 2;
                std::string authority(round == 1 ? "proxy.test" : "client-target.test:443");
                auto cold = client_origin.connect(authority).protocol(round == 1 ? "test-protocol" : "").target(round == 1 ? "/tunnel" : "").open();
                authority.assign("mutated");
                auto result_value = (co_await std::move(cold)).value();
                EXPECT_TRUE(result_value.response() == nullptr && result_value.tunnel() != nullptr);
                if (!result_value.tunnel()) {
                    throw std::runtime_error("CONNECT was rejected");
                }
                auto tunnel = std::move(*result_value.tunnel());
                EXPECT_TRUE(tunnel.status() == ruvia::http_status::ok);
                EXPECT_TRUE(!tunnel.header("content-length"));
                std::string echoed{};
                const auto receive = [&]() -> ruvia::task<void> {
                    while (auto bytes = co_await tunnel.stream().read()) {
                        echoed.append(reinterpret_cast<const char*>(bytes->data()), bytes->size());
                    }
                };
                if (observation_value.finish_first_) {
                    co_await receive();
                    EXPECT_TRUE(echoed == "greeting");
                }
                ruvia::task_group readers(worker_value);
                if (round == 3) {
                    tunnel.stream().abort();
                    bool half_closed_write_rejected = false;
                    try {
                        auto late_write = tunnel.stream().write("late");
                        static_cast<void>(late_write);
                    } catch (const ruvia::http_client_error& error) {
                        half_closed_write_rejected = error.code() == std::make_error_code(std::errc::operation_canceled);
                    }
                    EXPECT_TRUE(half_closed_write_rejected);
                    co_await readers.join();
                    auto sibling = (co_await client_origin.get("/sibling").send()).value();
                    std::string sibling_body{};
                    while (true) {
                        auto bytes = (co_await sibling.body().read_text()).value();
                        if (!bytes.has_value()) {
                            break;
                        }
                        sibling_body.append(*bytes);
                    }
                    EXPECT_TRUE(sibling_body == "sibling");
                    retained_tunnel.emplace(std::move(tunnel));
                    continue;
                }
                if (!observation_value.finish_first_) {
                    readers.spawn(receive());
                }
                std::string payload_value(100003, 't');
                for (std::size_t offset = 0; offset != payload_value.size();) {
                    const auto count = (std::min<std::size_t>)(16384, payload_value.size() - offset);
                    auto output = offset == 0
                        ? tunnel.stream().write(std::vector<std::byte>(count, std::byte{'t'}))
                        : tunnel.stream().write(std::string_view(payload_value).substr(offset, count));
                    {
                        // Discarding a cold finish does not claim the write lane.
                        auto unused_finish = tunnel.stream().finish();
                        static_cast<void>(unused_finish);
                    }
                    co_await std::move(output);
                    offset += count;
                }
                co_await tunnel.stream().finish();
                co_await readers.join();
                if (!observation_value.finish_first_) {
                    EXPECT_TRUE(echoed == payload_value);
                }
                auto sibling = (co_await client_origin.get("/sibling").send()).value();
                std::string sibling_body{};
                while (true) {
                    auto bytes = (co_await sibling.body().read_text()).value();
                    if (!bytes.has_value()) {
                        break;
                    }
                    sibling_body.append(*bytes);
                }
                EXPECT_TRUE(sibling_body == "sibling");
                EXPECT_TRUE(observation_value.received() == payload_value && observation_value.eof_);
            }
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        if (retained_tunnel) {
            retained_tunnel->stream().abort();
            retained_tunnel->stream().abort();
            bool late_write_rejected = false;
            try {
                auto late_write = retained_tunnel->stream().write("late");
                static_cast<void>(late_write);
            } catch (const ruvia::http_client_error&) {
                late_write_rejected = true;
            }
            EXPECT_TRUE(late_write_rejected);
            retained_tunnel.reset();
        }
        server.finish();
        attachment.request_stop();
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
    if (failure) {
        std::rethrow_exception(failure);
    }
}

ruvia::task<void> client_tunnel_routes::capsules(ruvia::upgraded_context&, ruvia::http_tunnel& tunnel) {
    auto stream = tunnel.capsules();
    while (auto capsule = co_await stream.read()) {
        co_await stream.write(capsule->type(), capsule->text());
    }
    co_await stream.finish();
}

// The route protocol owns Capsule Protocol negotiation (RFC 9297 section 3.4):
// a route that did not declare datagrams cannot open a capsule facade, and the
// raw tunnel stays usable.
ruvia::task<void> client_tunnel_routes::no_datagrams(ruvia::upgraded_context&, ruvia::http_tunnel& tunnel) {
    unsigned rejected = 0;
    try {
        static_cast<void>(tunnel.datagrams());
    } catch (const std::logic_error&) {
        ++rejected;
    }
    try {
        static_cast<void>(tunnel.udp());
    } catch (const std::logic_error&) {
        ++rejected;
    }
    try {
        static_cast<void>(tunnel.capsules());
    } catch (const std::logic_error&) {
        ++rejected;
    }
    co_await tunnel.write(rejected == 3 ? std::string_view("rejected") : std::string_view("accepted"));
    co_await tunnel.finish();
}
TEST(Ruvia, http2_client_capsule_stream_retains_results_and_cold_operations_after_shutdown) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    std::exception_ptr failure;
    ruvia::test::http_server_fixture server;
    auto run = [&]() -> ruvia::task<void> {
        std::optional<ruvia::http_capsule> retained;
        std::unique_ptr<ruvia::task<void>> cold;
        {
            const std::string client_url("http://127.0.0.1:" + std::string(std::to_string(server.endpoint().port())));
            ruvia::http_client client(attachment.loop(), {.base_url_ = client_url, .connection_limits_ = {.max_open_ = 1}, .request_timeout_ = std::chrono::seconds(5), .max_response_bytes_ = 16384, .versions_ = ruvia::http_client_versions{.http1_ = false}});
            const auto client_origin = client.executor();
            try {
                auto result_value = (co_await client_origin.connect("proxy.test").protocol("test-capsules").target("/capsules").open({.max_chunk_bytes_ = 1024})).value();
                if (!result_value.tunnel()) {
                    throw std::runtime_error("capsule CONNECT rejected");
                }
                // RFC 9297 section 3.4: the datagram route's 2xx advertises it.
                EXPECT_EQ(result_value.tunnel()->header("Capsule-Protocol"), std::string_view("?1"));
                {
                    auto stream = result_value.tunnel()->stream().capsules();
                    std::string bytes_value(4099, 'c');
                    auto write = stream.write(0x123456789ULL, bytes_value);
                    bytes_value.assign("mutated");
                    co_await std::move(write);
                    retained = co_await stream.read();
                    EXPECT_TRUE(retained && retained->type() == 0x123456789ULL && retained->text() == std::string(4099, 'c') && retained->bytes().size() == 4099);
                    std::string owned(4099, '\0');
                    owned.front() = 'a';
                    owned.back() = 'z';
                    owned.reserve(owned.size() + 16);
                    co_await stream.write(63, std::move(owned));
                    const auto binary = co_await stream.read();
                    EXPECT_TRUE(binary && binary->type() == 63 && binary->text() == std::string("a").append(4097, '\0').append("z"));
                    co_await stream.write(0, "");
                    auto empty = co_await stream.read();
                    EXPECT_TRUE(empty && empty->type() == 0 && empty->text().empty() && empty->bytes().empty());
                    co_await stream.finish();
                    EXPECT_TRUE(!(co_await stream.read()));
                    // Discarding a cold read expires its scope without running it.
                    auto pending = stream.read();
                }
                {
                    // Without declared datagrams: no Capsule-Protocol, and the
                    // handler's datagrams()/udp()/capsules() throw std::logic_error.
                    auto plain_result = (co_await client_origin.connect("proxy.test").protocol("test-no-datagrams").target("/no-datagrams").open()).value();
                    if (!plain_result.tunnel()) {
                        throw std::runtime_error("protocol CONNECT without datagrams rejected");
                    }
                    auto plain = std::move(*plain_result.tunnel());
                    EXPECT_TRUE(!plain.header("Capsule-Protocol"));
                    std::string answer{};
                    while (auto text_chunk = co_await plain.stream().read_text()) {
                        answer.append(*text_chunk);
                    }
                    EXPECT_EQ(answer, std::string("rejected"));
                    co_await plain.stream().finish();
                }
                auto second = (co_await client_origin.connect("proxy.test").protocol("test-capsules").target("/capsules").open()).value();
                if (!second.tunnel()) {
                    throw std::runtime_error("second capsule CONNECT rejected");
                }
                {
                    auto stream = second.tunnel()->stream().capsules();
                    cold.reset(new ruvia::task<void>(stream.write(12, std::string(4099, 'x'))));
                }
            } catch (...) {
                failure = std::current_exception();
            }
            co_await client.shutdown();
        }
        EXPECT_TRUE(retained && retained->text() == std::string(4099, 'c'));
        cold.reset();
        retained.reset();
        server.finish();
        attachment.request_stop();
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
    if (failure) {
        std::rethrow_exception(failure);
    }
}

// A capsule stream borrows its client tunnel. Destroying the owner first
// closes the stream: later and already created operations are rejected with
// std::logic_error, received capsules stay valid, and the connection keeps
// serving other requests.
TEST(Ruvia, http2_client_capsule_stream_closes_when_its_tunnel_owner_is_destroyed_first) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    std::exception_ptr failure;
    ruvia::test::http_server_fixture server;
    auto run = [&]() -> ruvia::task<void> {
        const std::string client_url("http://127.0.0.1:" + std::string(std::to_string(server.endpoint().port())));
        ruvia::http_client client(attachment.loop(), {.base_url_ = client_url, .connection_limits_ = {.max_open_ = 1}, .request_timeout_ = std::chrono::seconds(5), .max_response_bytes_ = 16384, .versions_ = ruvia::http_client_versions{.http1_ = false}});
        const auto client_origin = client.executor();
        try {
            std::optional<ruvia::http_client_tunnel_result> opened;
            opened.emplace((co_await client_origin.connect("proxy.test").protocol("test-capsules").target("/capsules").open()).value());
            if (!opened->tunnel()) {
                throw std::runtime_error("capsule CONNECT rejected");
            }
            auto stream = opened->tunnel()->stream().capsules();
            co_await stream.write(7, "kept");
            const auto retained = co_await stream.read();
            EXPECT_TRUE(retained && retained->type() == 7 && retained->text() == "kept");
            auto cold_read = stream.read();
            auto cold_write = stream.write(8, "late");
            opened.reset();
            EXPECT_TRUE(retained && retained->type() == 7 && retained->text() == "kept" && retained->bytes().size() == 4);
            EXPECT_THROW((void)stream.read(), std::logic_error);
            EXPECT_THROW((void)stream.write(9, "lost"), std::logic_error);
            EXPECT_THROW((void)stream.finish(), std::logic_error);
            bool cold_read_rejected = false;
            try {
                (void)co_await std::move(cold_read);
            } catch (const std::logic_error&) {
                cold_read_rejected = true;
            }
            EXPECT_TRUE(cold_read_rejected);
            bool cold_write_rejected = false;
            try {
                co_await std::move(cold_write);
            } catch (const std::logic_error&) {
                cold_write_rejected = true;
            }
            EXPECT_TRUE(cold_write_rejected);
            stream.abort();
            auto sibling = (co_await client_origin.get("/sibling").send()).value();
            const auto sibling_body = (co_await sibling.bytes()).value();
            EXPECT_EQ(sibling_body.text(), std::string_view("sibling"));
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        server.finish();
        attachment.request_stop();
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
    if (failure) {
        std::rethrow_exception(failure);
    }
}

// RFC 9297 section 3.2: an unknown capsule type and a DATAGRAM with an
// unknown Context ID (RFC 9298 section 4) are skipped even beyond the reader's
// max_capsule_bytes_. A malformed DATAGRAM then fails the tunnel as a
// malformed message (RFC 9297 section 3.3): RST_STREAM(PROTOCOL_ERROR) per
// RFC 9113 section 8.1.1, not CANCEL.
TEST(Ruvia, http2_client_udp_tunnel_skips_dropped_capsules_and_resets_malformed_input_with_protocol_error) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    asio::ip::tcp::acceptor peer(io, {asio::ip::make_address("127.0.0.1"), 0});
    std::exception_ptr peer_failure;
    std::optional<ruvia::http2_error_code> reset_error;
    const auto serve = [&]() -> asio::awaitable<void> {
        auto socket = co_await peer.async_accept(asio::use_awaitable);
        auto connection = ruvia::http2_connection::server();
        std::optional<ruvia::http_stream_request_head_event> request;
        std::array<char, 16384> input{};
        std::string output;
        while (!reset_error) {
            if (connection.wants_write()) {
                ruvia::test::drain_output(connection, output);
                co_await asio::async_write(socket, asio::buffer(output), asio::use_awaitable);
            }
            std::size_t count = 0;
            try {
                count = co_await socket.async_read_some(asio::buffer(input), asio::use_awaitable);
            } catch (const std::system_error&) {
                break;
            }
            const auto bytes_value = std::string_view(input.data(), count);
            for (;;) {
                const auto fed = connection.feed(bytes_value);
                EXPECT_TRUE(fed != ruvia::http2_feed_status::protocol_failure);
                while (auto event = connection.next_event()) {
                    if (auto* head = event->request_head()) {
                        ruvia::http_response accepted;
                        accepted.status(ruvia::http_status::ok);
                        accepted.header("capsule-protocol", "?1");
                        EXPECT_TRUE(connection.submit_connect_response_head(head->stream_id(), accepted) == ruvia::http_submit_status::accepted);
                        std::string capsules{};
                        capsules.append("\x17\x40\xc8", 3).append(200, 'u');
                        capsules.append("\x00\x40\xc9\x03", 4).append(200, 'c');
                        capsules.append(
                            "\x00\x06\x00"
                            "after",
                            8);
                        capsules.append("\x00\x00", 2);
                        EXPECT_TRUE(connection.submit_data(head->stream_id(), capsules, ruvia::http_stream_end::keep_open, 65535).status_ == ruvia::http_data_submit_status::complete);
                        request.emplace(std::move(*head));
                    } else if (auto* closed = event->stream_closed()) {
                        if (closed->source() == ruvia::http_stream_close_source::peer) {
                            reset_error = closed->try_http2_error();
                        }
                    } else if (auto* data = event->data(); data != nullptr && data->kind() == ruvia::http_stream_data_kind::tunnel) {
                        (void)std::move(*data).take_credit();
                    }
                }
                if (fed != ruvia::http2_feed_status::events_pending) {
                    break;
                }
            }
        }
        request.reset();
    };
    asio::co_spawn(io, serve(), [&](std::exception_ptr failure) {
        peer_failure = failure;
    });
    std::string first{};
    bool malformed_rejected = false;
    std::exception_ptr failure;
    auto run = [&]() -> ruvia::task<void> {
        const std::string client_url("http://127.0.0.1:" + std::string(std::to_string(peer.local_endpoint().port())));
        ruvia::http_client client(attachment.loop(), {.base_url_ = client_url, .connection_limits_ = {.max_open_ = 1}, .request_timeout_ = std::chrono::seconds(5), .versions_ = ruvia::http_client_versions{.http1_ = false}});
        try {
            auto opened = (co_await client.executor().connect_udp("/.well-known/masque/udp/target.test/53/").open()).value();
            if (!opened.tunnel()) {
                throw std::runtime_error("CONNECT-UDP rejected");
            }
            auto udp = opened.tunnel()->stream().udp({.max_capsule_bytes_ = 100});
            auto datagram = co_await udp.read();
            if (datagram) {
                first.assign(reinterpret_cast<const char*>(datagram->bytes().data()), datagram->bytes().size());
            }
            try {
                (void)co_await udp.read();
            } catch (const std::runtime_error&) {
                malformed_rejected = true;
            }
            // The reset is queued with the abort; let the session write it
            // before shutdown closes the connection.
            const auto loop_for_worker_value = attachment.loop();
            const auto& worker_value = loop_for_worker_value.worker();
            for (unsigned attempt = 0; !reset_error && attempt != 200; ++attempt) {
                (void)co_await ruvia::sleep_for(worker_value, std::chrono::milliseconds(10));
            }
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        attachment.request_stop();
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
    if (failure) {
        std::rethrow_exception(failure);
    }
    if (peer_failure) {
        std::rethrow_exception(peer_failure);
    }
    EXPECT_EQ(first, std::string("after"));
    EXPECT_TRUE(malformed_rejected);
    EXPECT_TRUE(reset_error == ruvia::http2_error_code::protocol_error);
}

// A truncated capsule remains an application error after both HTTP/2 stream
// directions close; a closed stream need not emit another reset frame.
TEST(Ruvia, http2_client_half_closed_tunnel_rejects_truncated_capsule_on_end_stream) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    asio::ip::tcp::acceptor peer(io, {asio::ip::make_address("127.0.0.1"), 0});
    bool server_done = false;
    const auto serve = [&]() -> asio::awaitable<void> {
        auto socket = co_await peer.async_accept(asio::use_awaitable);
        auto connection = ruvia::http2_connection::server();
        std::optional<ruvia::http_stream_request_head_event> request;
        std::array<char, 16384> input{};
        std::string output;
        while (!server_done) {
            if (connection.wants_write()) {
                ruvia::test::drain_output(connection, output);
                co_await asio::async_write(socket, asio::buffer(output), asio::use_awaitable);
            }
            std::size_t count = 0;
            try {
                count = co_await socket.async_read_some(asio::buffer(input), asio::use_awaitable);
            } catch (const std::system_error&) {
                break;
            }
            const auto bytes_value = std::string_view(input.data(), count);
            for (;;) {
                const auto fed = connection.feed(bytes_value);
                while (auto event = connection.next_event()) {
                    if (auto* head = event->request_head()) {
                        ruvia::http_response accepted;
                        accepted.status(ruvia::http_status::ok);
                        accepted.header("capsule-protocol", "?1");
                        (void)connection.submit_connect_response_head(head->stream_id(), accepted);
                        request.emplace(std::move(*head));
                    } else if (auto* end = event->tunnel_end()) {
                        std::string truncated(
                            "\x00\x0a"
                            "ab",
                            4);
                        (void)connection.submit_data(end->stream_id(), truncated, ruvia::http_stream_end::end_stream, 65535);
                    } else if (auto* data = event->data(); data != nullptr && data->kind() == ruvia::http_stream_data_kind::tunnel) {
                        (void)std::move(*data).take_credit();
                    }
                }
                if (fed != ruvia::http2_feed_status::events_pending) {
                    break;
                }
            }
        }
        request.reset();
    };
    asio::co_spawn(io, serve(), asio::detached);

    bool client_threw = false;

    auto run = [&]() -> ruvia::task<void> {
        const std::string client_url("http://127.0.0.1:" + std::string(std::to_string(peer.local_endpoint().port())));
        ruvia::http_client client(attachment.loop(), {.base_url_ = client_url, .connection_limits_ = {.max_open_ = 1}, .request_timeout_ = std::chrono::seconds(5), .versions_ = ruvia::http_client_versions{.http1_ = false}});
        auto opened = (co_await client.executor().connect_udp("/.well-known/masque/udp/target.test/53/").open()).value();
        EXPECT_TRUE(opened.tunnel() != nullptr);
        auto udp = opened.tunnel()->stream().udp({.max_capsule_bytes_ = 100});
        co_await udp.finish();
        try {
            (void)co_await udp.read();
        } catch (const std::runtime_error&) {
            client_threw = true;
        }
        server_done = true;
        co_await client.shutdown();
        attachment.request_stop();
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
    EXPECT_TRUE(client_threw);
}

// A5H2-04: A malformed capsule detected on a completed tunnel from an earlier
// HTTP/2 connection generation must not submit RST_STREAM(PROTOCOL_ERROR) on
// the same stream ID of a newly reconnected HTTP/2 session.
TEST(Ruvia, http2_client_stale_tunnel_malformed_abort_does_not_reset_reconnected_session_stream) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    asio::ip::tcp::acceptor peer(io, {asio::ip::make_address("127.0.0.1"), 0});
    ruvia::http_stream_id second_conn_rst_stream_id = 0;
    std::uint32_t second_conn_rst_code = 0;
    bool server_done = false;

    const auto serve = [&]() -> asio::awaitable<void> {
        {
            auto socket1 = co_await peer.async_accept(asio::use_awaitable);
            auto conn1 = ruvia::http2_connection::server();
            std::optional<ruvia::http_stream_request_head_event> req1;
            std::array<char, 16384> input{};
            std::string output;
            bool sent_truncated = false;
            while (!sent_truncated) {
                if (conn1.wants_write()) {
                    ruvia::test::drain_output(conn1, output);
                    co_await asio::async_write(socket1, asio::buffer(output), asio::use_awaitable);
                }
                const auto count = co_await socket1.async_read_some(asio::buffer(input), asio::use_awaitable);
                (void)conn1.feed(std::string_view(input.data(), count));
                while (auto ev = conn1.next_event()) {
                    if (auto* head = ev->request_head()) {
                        ruvia::http_response accepted;
                        accepted.status(ruvia::http_status::ok);
                        accepted.header("capsule-protocol", "?1");
                        (void)conn1.submit_connect_response_head(head->stream_id(), accepted);
                        req1.emplace(std::move(*head));
                    } else if (auto* end = ev->tunnel_end()) {
                        (void)conn1.submit_data(end->stream_id(),
                            std::string_view("\x00\x0a"
                                             "ab",
                                4),
                            ruvia::http_stream_end::end_stream, 65535);
                        sent_truncated = true;
                    }
                }
            }
            if (conn1.wants_write()) {
                ruvia::test::drain_output(conn1, output);
                co_await asio::async_write(socket1, asio::buffer(output), asio::use_awaitable);
            }
            req1.reset();
            std::error_code ec;
            socket1.close(ec);
        }

        {
            auto socket2 = co_await peer.async_accept(asio::use_awaitable);
            auto conn2 = ruvia::http2_connection::server();
            std::optional<ruvia::http_stream_request_head_event> req2;
            std::array<char, 16384> input{};
            std::string output;
            while (!server_done) {
                if (conn2.wants_write()) {
                    ruvia::test::drain_output(conn2, output);
                    co_await asio::async_write(socket2, asio::buffer(output), asio::use_awaitable);
                }
                std::size_t count = 0;
                try {
                    count = co_await socket2.async_read_some(asio::buffer(input), asio::use_awaitable);
                } catch (const std::system_error&) {
                    break;
                }
                (void)conn2.feed(std::string_view(input.data(), count));
                while (auto ev = conn2.next_event()) {
                    if (auto* head = ev->request_head()) {
                        ruvia::http_response accepted;
                        accepted.status(ruvia::http_status::ok);
                        accepted.header("capsule-protocol", "?1");
                        (void)conn2.submit_connect_response_head(head->stream_id(), accepted);
                        req2.emplace(std::move(*head));
                    } else if (auto* closed = ev->stream_closed()) {
                        second_conn_rst_stream_id = closed->stream_id();
                        second_conn_rst_code = static_cast<std::uint32_t>(closed->error_code());
                    }
                }
            }
            req2.reset();
        }
    };
    asio::co_spawn(io, serve(), asio::detached);

    bool udp1_threw = false;
    auto run = [&]() -> ruvia::task<void> {
        const auto loop_for_worker_value = attachment.loop();
        const auto& worker_value = loop_for_worker_value.worker();
        const std::string client_url("http://127.0.0.1:" + std::string(std::to_string(peer.local_endpoint().port())));
        ruvia::http_client client(attachment.loop(), {.base_url_ = client_url, .connection_limits_ = {.max_open_ = 1}, .request_timeout_ = std::chrono::seconds(5), .versions_ = ruvia::http_client_versions{.http1_ = false}});
        auto opened1 = (co_await client.executor().connect_udp("/.well-known/masque/udp/target.test/53/").open()).value();
        EXPECT_TRUE(opened1.tunnel() != nullptr);
        auto udp1 = opened1.tunnel()->stream().udp({.max_capsule_bytes_ = 100});
        co_await udp1.finish();
        (void)co_await ruvia::sleep_for(worker_value, std::chrono::milliseconds(30));

        auto opened2 = (co_await client.executor().connect_udp("/.well-known/masque/udp/target.test/53/").open()).value();
        EXPECT_TRUE(opened2.tunnel() != nullptr);
        auto udp2 = opened2.tunnel()->stream().udp({.max_capsule_bytes_ = 100});
        (void)udp2;

        try {
            (void)co_await udp1.read();
        } catch (const std::runtime_error&) {
            udp1_threw = true;
        }
        for (unsigned attempt = 0; second_conn_rst_stream_id == 0 && attempt != 30; ++attempt) {
            (void)co_await ruvia::sleep_for(worker_value, std::chrono::milliseconds(10));
        }
        server_done = true;
        co_await client.shutdown();
        attachment.request_stop();
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
    EXPECT_TRUE(udp1_threw);
    EXPECT_EQ(second_conn_rst_stream_id, ruvia::http_stream_id{0});
    EXPECT_EQ(second_conn_rst_code, std::uint32_t{0});
}

}  // namespace client_tunnel_stream_tests

namespace client_tunnel_budget_tests {
struct held_tunnel_read final {
    std::size_t bytes_{};
    bool limited_{};
};

void exercise_http2_held_tunnel_budget(bool worker_budget) {
    asio::io_context io;
    auto attachment = ruvia::event_loop_attachment(io);
    ruvia::test::tcp_port_reservation port(io);
    const auto run = [&]() -> ruvia::task<void> {
        const auto loop_for_worker = attachment.loop();
        const auto& worker = loop_for_worker.worker();
        auto [read_sender, reads] = ruvia::make_channel<held_tunnel_read>(worker, {.capacity_ = 7});
        auto [exit_sender, exits] = ruvia::make_channel<unsigned>(worker, {.capacity_ = 7});
        ruvia::worker_signal permit_read(worker), release_views(worker);
        bool releasing = false;
        bool stopping = false;
        unsigned entered = 0;
        unsigned retired = 0;
        unsigned intact = 0;
        std::uint64_t connection_id = 0;
        std::exception_ptr handler_failure;
        constexpr std::size_t payload_bytes = 8192;
        // Two retained reads fit even while the next queue grows. Six held
        // reads cannot fit, irrespective of queue capacity or socket splits.
        // Each consumed queue is above the small-storage retention threshold.
        constexpr std::size_t budget = 40000;
        ruvia::http_server server(attachment.loop(),
            {.request_stream_ = [&](ruvia::request_stream& request) -> ruvia::task<void> {
            if (!request.tunnel_requested()) {
                EXPECT_EQ(request.connection().connection_id(), connection_id);
                request.respond(request.text("barrier"));
                co_return;
            }
            ++entered;
            if (connection_id == 0) {
                connection_id = request.connection().connection_id();
            }
            EXPECT_EQ(request.connection().connection_id(), connection_id);
            try {
                auto* tunnel = co_await request.accept_tunnel();
                if (tunnel == nullptr) {
                    throw std::runtime_error("tunnel handshake was not accepted");
                }
                co_await permit_read.wait();
                if (!stopping) {
                    std::optional<std::span<const std::byte>> view;
                    bool limited = false;
                    try {
                        view = co_await tunnel->read({.timeout_ = std::chrono::seconds(5)});
                    } catch (const std::bad_alloc&) {
                        limited = true;
                    } catch (const std::system_error& error) {
                        // A queue allocation can hit the same budget before
                        // this read: after 2xx that failure resets the stream.
                        if (error.code() != std::make_error_code(std::errc::connection_reset) && error.code() != std::make_error_code(std::errc::operation_canceled)) {
                            throw;
                        }
                        limited = true;
                    }
                    EXPECT_TRUE(read_sender.send({view ? view->size() : 0, limited}).accepted());
                    if (limited) {
                        request.reset_stream();
                    } else if (view) {
                        co_await tunnel->write("held", {.timeout_ = std::chrono::seconds(5)});
                        if (!releasing) {
                            co_await release_views.wait();
                        }
                        const auto text = std::string_view(reinterpret_cast<const char*>(view->data()), view->size());
                        EXPECT_TRUE(std::all_of(text.begin(), text.end(), [](char byte) {
                            return byte == 'v';
                        }));
                        ++intact;
                        co_await tunnel->finish({.timeout_ = std::chrono::seconds(5)});
                    }
                }
            } catch (...) {
                handler_failure = std::current_exception();
                request.reset_stream();
            }
            ++retired;
            EXPECT_TRUE(exit_sender.send(retired).accepted());
        }},
            {.connection_scan_interval_ = std::chrono::milliseconds(5),
                .max_inbound_buffer_bytes_per_worker_ = worker_budget ? budget : 1024 * 1024,
                .max_inbound_buffer_bytes_per_connection_ = worker_budget ? 1024 * 1024 : budget});
        server.append_listener({.address_ = "127.0.0.1", .http_ = port.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});
        const std::string client_url = "http://127.0.0.1:" + std::to_string(port.endpoint().port());
        ruvia::http_client client(attachment.loop(),
            {.base_url_ = client_url,
                .connection_limits_ = {.max_open_ = 1},
                .request_timeout_ = std::chrono::seconds(5),
                .versions_ = ruvia::http_client_versions{.http1_ = false}});
        std::vector<ruvia::http_client_tunnel> tunnels;
        tunnels.reserve(7);
        std::exception_ptr failure;
        try {
            co_await server.start();
            const auto origin = client.executor();
            const auto queue_and_read = [&](std::size_t bytes) -> ruvia::task<held_tunnel_read> {
                auto opened = (co_await origin.connect("held-budget.test:443").open()).value();
                if (!opened.tunnel()) {
                    throw std::runtime_error("held-view CONNECT rejected");
                }
                EXPECT_TRUE(opened.tunnel()->protocol_version() == ruvia::http_protocol_version::http2);
                tunnels.emplace_back(std::move(*opened.tunnel()));
                co_await tunnels.back().stream().write(std::string(bytes, 'v'), {.timeout_ = std::chrono::seconds(5)});
                // A later request on this same HTTP/2 connection proves the
                // complete DATA was processed before the handler starts its
                // read. This removes socket fragmentation from the test.
                auto barrier = (co_await origin.get("/held-budget-barrier").send()).value();
                const auto barrier_body = (co_await barrier.bytes()).value();
                EXPECT_EQ(barrier_body.text(), std::string_view("barrier"));
                permit_read.notify();
                const auto read = co_await reads.receive({.timeout_ = std::chrono::seconds(5)});
                if (!read.has_value()) {
                    throw std::runtime_error("held-view read did not report its result");
                }
                co_return read.value();
            };
            const auto acknowledge = [&](ruvia::http_client_tunnel& tunnel) -> ruvia::task<void> {
                const auto bytes = co_await tunnel.stream().read_text({.timeout_ = std::chrono::seconds(5)});
                EXPECT_TRUE(bytes && *bytes == "held");
            };
            unsigned held = 0;
            bool limited = false;
            for (unsigned index = 0; index != 6; ++index) {
                const auto read = co_await queue_and_read(payload_bytes);
                if (index < 2) {
                    EXPECT_FALSE(read.limited_);
                }
                if (read.limited_) {
                    EXPECT_EQ(read.bytes_, 0U);
                    limited = true;
                    break;
                }
                EXPECT_EQ(read.bytes_, payload_bytes);
                co_await acknowledge(tunnels.back());
                ++held;
            }
            EXPECT_TRUE(limited) << "six handler-held HTTP/2 read views escaped the inbound budget";
            if (limited) {
                bool reset = false;
                try {
                    const auto bytes = co_await tunnels.back().stream().read({.timeout_ = std::chrono::seconds(5)});
                    EXPECT_FALSE(bytes);
                } catch (const ruvia::http_client_error& error) {
                    reset = error.code() != std::make_error_code(std::errc::timed_out);
                }
                EXPECT_TRUE(reset);
            }
            for (auto& tunnel : tunnels) {
                try {
                    co_await tunnel.stream().finish({.timeout_ = std::chrono::seconds(5)});
                } catch (const ruvia::http_client_error&) {
                    // The budget-limited stream has already been reset.
                }
            }
            releasing = true;
            release_views.notify();
            for (std::size_t index = 0; index != tunnels.size(); ++index) {
                const auto exited = co_await exits.receive({.timeout_ = std::chrono::seconds(5)});
                if (!exited.has_value()) {
                    throw std::runtime_error("held-view handler did not retire");
                }
            }
            EXPECT_EQ(intact, held);
            for (unsigned index = 0; index != held; ++index) {
                EXPECT_FALSE(co_await tunnels[index].stream().read({.timeout_ = std::chrono::seconds(5)}));
            }
            // Released storage must permit another read on the same connection.
            const auto recovered = co_await queue_and_read(64);
            EXPECT_FALSE(recovered.limited_);
            EXPECT_EQ(recovered.bytes_, 64U);
            co_await acknowledge(tunnels.back());
            co_await tunnels.back().stream().finish({.timeout_ = std::chrono::seconds(5)});
            EXPECT_FALSE(co_await tunnels.back().stream().read({.timeout_ = std::chrono::seconds(5)}));
            const auto exited = co_await exits.receive({.timeout_ = std::chrono::seconds(5)});
            EXPECT_TRUE(exited.has_value());
            EXPECT_EQ(intact, held + 1);
        } catch (...) {
            failure = std::current_exception();
        }
        stopping = true;
        releasing = true;
        permit_read.notify();
        release_views.notify();
        for (auto& tunnel : tunnels) {
            tunnel.stream().abort();
        }
        co_await client.shutdown();
        co_await server.shutdown();
        EXPECT_EQ(entered, retired);
        EXPECT_EQ(server.stats().active_connections_, 0U);
        attachment.request_stop();
        if (failure) {
            std::rethrow_exception(failure);
        }
        if (handler_failure) {
            std::rethrow_exception(handler_failure);
        }
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
}

TEST(Ruvia, http2_tunnel_held_read_views_count_against_connection_inbound_budget) {
    exercise_http2_held_tunnel_budget(false);
}

TEST(Ruvia, http2_tunnel_held_read_views_count_against_worker_inbound_budget) {
    exercise_http2_held_tunnel_budget(true);
}

}  // namespace client_tunnel_budget_tests
