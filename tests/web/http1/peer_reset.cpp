#include <atomic>
#include <chrono>
#include <cstddef>
#include <exception>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>

#include <asio/buffer.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/read_until.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>

#include "http_server_fixture.h"
#include "ruvia/context.h"
#include "ruvia/model_binding.h"
#include "ruvia/router.h"
#include "ruvia/routes.h"
#include "ruvia/streaming.h"

namespace peer_reset_test {
using namespace std::chrono_literals;

constexpr auto idle_timeout = 1s;
std::atomic<bool> peer_closed{false}, head_write_failed{false}, head_write_aborted{false};
std::atomic<std::size_t> error_handler_calls{0}, handlers_finished{0}, tunnel_failures{0};

template <typename context_type>
ruvia::task<void> wait_for_peer_close(context_type& c) {
    while (!peer_closed.load()) {
        (void)co_await ruvia::sleep_for(c.worker(), 10ms);
    }
    (void)co_await ruvia::sleep_for(c.worker(), 50ms);
}

class peer_reset_routes final {
public:
    ruvia::task<ruvia::http_response> inform(ruvia::buffered_context& c) {
        co_await wait_for_peer_close(c);
        for (int i = 0; i < 4; ++i) {
            co_await c.transport().inform(ruvia::http_interim_response_head(ruvia::http_status::early_hints));
            (void)co_await ruvia::sleep_for(c.worker(), 20ms);
        }
        handlers_finished.fetch_add(1);
        co_return ruvia::response::text("informed");
    }
    ruvia::task<void> body(ruvia::stream_context& c) {
        if (!c.request().query("during-read")) {
            co_await wait_for_peer_close(c);
        }
        const auto parsed = co_await ruvia::read_json<ruvia::json_object>(c);
        if (!parsed) {
            (void)co_await c.response().send(co_await c.response().invoke_error(parsed.error()));
            co_return;
        }
        handlers_finished.fetch_add(1);
        (void)co_await c.response().send(ruvia::response::text("read"));
    }
    ruvia::task<void> idle_stream(ruvia::stream_context& c) {
        auto writer = co_await c.response().stream_text().commit();
        if (!writer) {
            co_return;
        }
        co_await writer->write("first");
        (void)co_await ruvia::sleep_for(c.worker(), idle_timeout + 500ms);
        co_await writer->write("second");
        handlers_finished.fetch_add(1);
    }
    ruvia::task<void> head_only(ruvia::stream_context& c) {
        (void)co_await ruvia::sleep_for(c.worker(), idle_timeout + 500ms);
        try {
            co_await c.response().stream({.status_ = ruvia::http_status::no_content}).finish();
        } catch (const std::exception&) {
            head_write_failed = true;
            head_write_aborted = c.stop_token().stop_requested();
            throw;
        }
        handlers_finished.fetch_add(1);
    }
    ruvia::task<void> throwing_tunnel(ruvia::upgraded_context&, ruvia::http_tunnel& t) {
        const auto chunk = co_await t.read_text();
        if (!chunk) {
            ADD_FAILURE() << "reading tunnel payload: " << chunk.error();
            co_return;
        }
        EXPECT_EQ(*chunk, "x");
        throw std::runtime_error("tunnel handler failed");
    }
};

TEST(Ruvia, a_peer_reset_during_a_handlers_transport_write_is_a_normal_connection_end) {
    asio::io_context io;
    ruvia::test::standalone_server_runner server(
        [](ruvia::router& routes) {
        routes.on_error([](ruvia::context&, ruvia::http_error_view err) -> ruvia::task<ruvia::http_response> {
            error_handler_calls.fetch_add(1);
            co_return ruvia::response::text("error", {.status_ = err.status()});
        });
        struct peer_reset_controller final {
            static void routes(ruvia::routes& r) {
                r.get("/peer-reset/inform", &peer_reset_routes::inform);
                r.post("/peer-reset/body", &peer_reset_routes::body);
                r.get("/peer-reset/idle-stream", &peer_reset_routes::idle_stream);
                r.get("/peer-reset/head-only", &peer_reset_routes::head_only);
                r.connect("throwing.test:443", &peer_reset_routes::throwing_tunnel);
            }
        };
        routes.controller<peer_reset_controller>();
    },
        {.server_ = {.idle_timeout_ = idle_timeout, .connection_scan_interval_ = 5ms}, .callbacks_ = {.connection_failure_ = [](const ruvia::connection_failure_record&) noexcept {
        tunnel_failures.fetch_add(1);
    }}});
    const auto ep = server.endpoint();
    const auto wait_idle = [&] {
        ruvia::test::wait_until([&] {
            return server.stats().active_connections_ == 0;
        }, 10s);
        EXPECT_EQ(server.stats().active_connections_, 0U);
    };
    const auto send_and_reset = [&](std::string_view req) {
        asio::ip::tcp::socket s(io);
        s.connect(ep);
        asio::write(s, asio::buffer(req));
        std::this_thread::sleep_for(100ms);
        s.set_option(asio::socket_base::linger(true, 0));
        std::error_code ec;
        s.close(ec);
    };

    peer_closed = false;
    send_and_reset("GET /peer-reset/inform HTTP/1.1\r\nHost: localhost\r\n\r\n");
    peer_closed = true;
    wait_idle();

    peer_closed = false;
    send_and_reset("POST /peer-reset/body HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/json\r\nContent-Length: 4\r\nExpect: 100-continue\r\n\r\n");
    peer_closed = true;
    wait_idle();

    for (const std::string_view framing : {"Content-Length: 4", "Transfer-Encoding: chunked"}) {
        asio::ip::tcp::socket s(io);
        s.connect(ep);
        asio::write(s, asio::buffer("POST /peer-reset/body?during-read HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/json\r\nExpect: 100-continue\r\n" + std::string(framing) + "\r\n\r\n"));
        std::string head;
        asio::read_until(s, asio::dynamic_buffer(head), "\r\n\r\n");
        EXPECT_TRUE(head.starts_with("HTTP/1.1 100 "));
        s.set_option(asio::socket_base::linger(true, 0));
        s.close();
        wait_idle();
    }

    (void)ruvia::test::exchange(io, ep, "GET /peer-reset/idle-stream HTTP/1.1\r\nHost: localhost\r\n\r\n");
    wait_idle();
    (void)ruvia::test::exchange(io, ep, "GET /peer-reset/head-only HTTP/1.1\r\nHost: localhost\r\n\r\n");
    wait_idle();
    EXPECT_TRUE(head_write_failed && head_write_aborted && error_handler_calls == 0U && server.stats().connection_failures_ == 0U && handlers_finished == 0U);

    asio::ip::tcp::socket tun(io);
    tun.connect(ep);
    asio::write(tun, asio::buffer(std::string_view("CONNECT throwing.test:443 HTTP/1.1\r\nHost: throwing.test:443\r\n\r\n")));
    std::string head;
    asio::read_until(tun, asio::dynamic_buffer(head), "\r\n\r\n");
    EXPECT_TRUE(head.starts_with("HTTP/1.1 200 "));
    asio::write(tun, asio::buffer(std::string_view("x")));
    asio::error_code end;
    EXPECT_TRUE(ruvia::test::read_to_end(tun, end).empty());
    wait_idle();
    EXPECT_TRUE(tunnel_failures == 1U && server.stats().connection_failures_ == 1U);
    server.shutdown();
}

}  // namespace peer_reset_test
