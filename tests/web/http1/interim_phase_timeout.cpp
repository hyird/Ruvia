#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <asio/buffer.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/read.hpp>
#include <asio/ssl/stream.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>

#include "http_server_fixture.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/context.h"
#include "ruvia/http_response.h"
#include "ruvia/http_server.h"
#include "ruvia/request_stream.h"
#include "ruvia/router.h"
#include "ruvia/routes.h"
#include "ruvia/server_observation.h"
#include "ruvia/streaming.h"
#include "ruvia/tls_config.h"
#include "ruvia/worker_pool.h"

namespace interim_phase_timeout_test {
using namespace std::chrono_literals;

constexpr auto write_timeout = 100ms;
constexpr auto handler_pause = 400ms;
constexpr std::size_t bulk_bytes = std::size_t{8} * 1024 * 1024;
std::atomic<std::chrono::milliseconds::rep> bulk_write_duration_ms{0};

class interim_phase_routes final {
public:
    static void routes(ruvia::routes& r) {
        r.get("/interim-phase/item", &interim_phase_routes::item);
        r.get("/interim-phase/hinted", &interim_phase_routes::hinted);
        r.get("/interim-phase/stream", &interim_phase_routes::stream);
        r.get("/interim-phase/bulk", &interim_phase_routes::bulk);
        r.get("/interim-phase/bulk-fixed", &interim_phase_routes::bulk);
    }

private:
    ruvia::task<ruvia::http_response> item(ruvia::buffered_context&) {
        co_return ruvia::response::text("item");
    }
    ruvia::task<ruvia::http_response> hinted(ruvia::buffered_context& c) {
        co_await c.transport().inform(ruvia::http_interim_response_head(ruvia::http_status::early_hints));
        (void)co_await ruvia::sleep_for(c.worker(), handler_pause);
        co_return ruvia::response::text("hinted");
    }
    ruvia::task<void> stream(ruvia::stream_context& c) {
        auto writer = co_await c.response().stream().commit();
        if (!writer) {
            co_return;
        }
        co_await writer->write("first-chunk");
        (void)co_await ruvia::sleep_for(c.worker(), handler_pause);
        co_await writer->write("second-chunk");
    }
    ruvia::task<void> bulk(ruvia::stream_context& c) {
        const auto len = std::to_string(bulk_bytes);
        const std::array headers{ruvia::http_header_view{"content-length", len}};
        auto head = c.response().stream({.headers_ = std::span(headers).first(c.request().path() == "/interim-phase/bulk-fixed" ? 1 : 0)});
        const auto t0 = std::chrono::steady_clock::now();
        auto out = co_await std::move(head).commit();
        if (!out) {
            co_return;
        }
        co_await out->write(std::string(bulk_bytes, 'b'));
        bulk_write_duration_ms.store(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count(), std::memory_order_relaxed);
    }
};

std::string exchange_tls(asio::io_context& io, const asio::ip::tcp::endpoint& ep, std::string_view reqs, std::chrono::milliseconds read_pause = 0ms, std::chrono::milliseconds initial_pause = 0ms) {
    asio::ssl::context ctx(asio::ssl::context::tls_client);
    ctx.set_verify_mode(asio::ssl::verify_none);
    asio::ssl::stream<asio::ip::tcp::socket> s(io, ctx);
    asio::error_code ec;
    s.next_layer().open(ep.protocol());
    s.next_layer().set_option(asio::socket_base::receive_buffer_size(64 * 1024));
    s.next_layer().connect(ep, ec);
    if (!ec) {
        s.handshake(asio::ssl::stream_base::client, ec);
    }
    if (!ec) {
        asio::write(s, asio::buffer(reqs), ec);
    }
    std::string resp;
    std::array<char, 64 * 1024> buf{};
    std::this_thread::sleep_for(initial_pause);
    while (!ec) {
        const auto n = read_pause == 0ms ? s.read_some(asio::buffer(buf), ec) : asio::read(s, asio::buffer(buf), ec);
        resp.append(buf.data(), n);
        std::this_thread::sleep_for(read_pause);
    }
    return resp;
}

TEST(Ruvia, a_handler_after_its_interim_head_is_timed_as_a_handler_not_a_write) {
    ruvia::test::tls_identity identity("localhost");
    const auto private_key = identity.private_key_file();
    asio::io_context io;
    ruvia::test::tcp_port_reservation res(io);
    const auto ep = res.endpoint();
    ruvia::test::standalone_server_runner server(
        [](ruvia::router& routes) {
        routes.on_error([](ruvia::context& c, ruvia::http_error_view err) -> ruvia::task<ruvia::http_response> {
            (void)co_await ruvia::sleep_for(c.worker(), handler_pause);
            co_return ruvia::response::text("refused", {.status_ = err.status()});
        });
        routes.controller<interim_phase_routes>();
    },
        {.server_ = {.connection_scan_interval_ = 5ms, .write_timeout_ = write_timeout}, .listener_ = ruvia::listen_config{.address_ = "127.0.0.1", .service_ = ruvia::https_service{.port_ = ep.port(), .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.identity_ = {.source_ = ruvia::tls_identity_files{.certificate_chain_file_ = identity.ca_file_, .private_key_file_ = private_key}}}}}}}});

    const auto out = exchange_tls(io, ep, "GET /interim-phase/item HTTP/1.1\r\nHost: localhost\r\n\r\nGET /interim-phase/hinted HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    const auto item = out.find("item"), interim = out.find("HTTP/1.1 103 ");
    EXPECT_TRUE(item != std::string::npos && interim != std::string::npos && item < interim && out.ends_with("hinted"));

    const auto streamed = exchange_tls(io, ep, "GET /interim-phase/stream HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    EXPECT_TRUE(streamed.find("first-chunk") != std::string::npos && streamed.find("second-chunk") != std::string::npos && streamed.ends_with("0\r\n\r\n"));

    for (const bool fixed : {false, true}) {
        bulk_write_duration_ms.store(0, std::memory_order_relaxed);
        const auto bulk = exchange_tls(io, ep, fixed ? "GET /interim-phase/bulk-fixed HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n" : "GET /interim-phase/bulk HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n", 2ms);
        if (fixed) {
            const auto he = bulk.find("\r\n\r\n");
            ASSERT_NE(he, std::string::npos);
            const auto body = std::string_view(bulk).substr(he + 4);
            EXPECT_TRUE(body.size() == bulk_bytes && body.find_first_not_of('b') == std::string_view::npos && bulk.substr(0, he).find("Content-Length: " + std::to_string(bulk_bytes)) != std::string::npos);
        } else {
            EXPECT_TRUE(bulk.size() > bulk_bytes && bulk.ends_with("0\r\n\r\n"));
        }
        EXPECT_GT(bulk_write_duration_ms.load(std::memory_order_relaxed), write_timeout.count());
    }
    const auto stalled = exchange_tls(io, ep, "GET /interim-phase/bulk HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n", 0ms, handler_pause);
    EXPECT_TRUE(stalled.starts_with("HTTP/1.1 200 ") && stalled.find("\r\n\r\n") != std::string::npos && stalled.size() < bulk_bytes && !stalled.ends_with("0\r\n\r\n"));

    const auto refused = exchange_tls(io, ep, "GET /interim-phase/item HTTP/1.1\r\nHost: localhost\r\nAccept-Encoding: identity;q=0, *;q=0\r\nConnection: close\r\n\r\n");
    EXPECT_TRUE(refused.starts_with("HTTP/1.1 406 ") && refused.ends_with("refused"));
    server.shutdown();
}

void trickle_response(bool segmented) {
    static constexpr int sock_buf = 16 * 1024;
    static constexpr std::size_t body_bytes = std::size_t{16} * 1024 * 1024;
    static constexpr auto patient_timeout = 20s;
    const ruvia::test::tls_identity identity("localhost");
    const auto private_key = identity.private_key_file();
    asio::io_context io;
    asio::ip::tcp::acceptor acceptor(io, {asio::ip::address_v4::loopback(), 0});
    const auto ep = acceptor.local_endpoint();
    asio::ssl::context tls(asio::ssl::context::tls_client);
    asio::ssl::stream<asio::ip::tcp::socket> client(io, tls);
    client.next_layer().open(ep.protocol());
    client.next_layer().set_option(asio::socket_base::receive_buffer_size(sock_buf));
    client.next_layer().connect(ep);
    auto accepted = acceptor.accept();
    accepted.set_option(asio::socket_base::send_buffer_size(sock_buf));

    std::optional<ruvia::connection_close_reason> close_reason;
    ruvia::blocking_pool prep({.thread_count_ = 1});
    ruvia::worker_pool loops({.worker_count_ = 1, .blocking_pool_ = &prep});
    const auto loop = loops.worker(0);
    loops.start();
    auto server = loop.submit([](ruvia::worker_ref l, asio::ip::tcp::socket sock, std::uint16_t port, ruvia::server_tls_config cfg, std::optional<ruvia::connection_close_reason>& reason) -> ruvia::task<void> {
        ruvia::http_server srv(l, {.request_stream_ = [](ruvia::request_stream& s) -> ruvia::task<void> {
            ruvia::http_response r;
            if (s.request().path() == "/segments") {
                // Each gather can drain within the deadline, but the entire
                // in-memory response cannot while the peer trickles credit.
                auto block = std::make_shared<const std::string>(1024, 'w');
                ruvia::response_body_sequence body;
                for (std::size_t i = 0; i < body_bytes; i += block->size()) {
                    body.append_shared(block, 0, block->size());
                }
                r.body(std::move(body));
            } else {
                r.body(std::string(body_bytes, 'w'));
            }
            s.response().set(std::move(r));
            co_return;
        }, .connection_close_ = [&reason](const ruvia::connection_event&, const std::shared_ptr<void>&, const ruvia::connection_close_info& info) noexcept {
            reason = info.reason_;
        }},
            {.connection_scan_interval_ = 5ms, .write_timeout_ = patient_timeout, .write_completion_timeout_ = 300ms});
        co_await srv.add_connection_service({.address_ = "127.0.0.1", .service_ = ruvia::https_service{.port_ = port, .tls_ = std::move(cfg), .dispatch_ = ruvia::http_dispatch::request_stream}});
        co_await srv.start();
        const ruvia::listener_endpoint lep{.address_ = "127.0.0.1", .port_ = port};
        co_await srv.adopt(lep, sock.release());
        co_await srv.wait_connections_closed(lep, {.timeout_ = patient_timeout});
        co_await srv.shutdown();
    }(loop, std::move(accepted), ep.port(), {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.identity_ = {.source_ = ruvia::tls_identity_files{.certificate_chain_file_ = identity.ca_file_, .private_key_file_ = private_key}}}}}, close_reason))
                      .take_value();

    std::string resp;
    std::array<char, 4096> buf{};
    asio::error_code ec;
    client.handshake(asio::ssl::stream_base::client, ec);
    EXPECT_FALSE(ec);
    const auto t0 = std::chrono::steady_clock::now();
    if (!ec) {
        const std::string_view request = segmented ? "GET /segments HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n" : "GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
        asio::write(client, asio::buffer(request), ec);
    }
    while (!ec) {
        resp.append(buf.data(), client.read_some(asio::buffer(buf), ec));
        if (std::chrono::steady_clock::now() - t0 < 1500ms) {
            std::this_thread::sleep_for(10ms);
        }
    }
    const auto elapsed = std::chrono::steady_clock::now() - t0;
    client.next_layer().close(ec);
    std::move(server).take_value();
    loops.join();

    EXPECT_EQ(close_reason, ruvia::connection_close_reason::timeout);
    const auto he = resp.find("\r\n\r\n");
    ASSERT_TRUE(resp.starts_with("HTTP/1.1 200 ") && he != std::string::npos);
    const auto n = resp.size() - (he + 4);
    EXPECT_TRUE(n > 0U && n < body_bytes && elapsed < patient_timeout);
}

TEST(Ruvia, a_trickling_reader_cannot_hold_a_write_past_write_completion_timeout) {
    trickle_response(false);
    trickle_response(true);
}

}  // namespace interim_phase_timeout_test
