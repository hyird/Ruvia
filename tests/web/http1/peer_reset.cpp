#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <exception>
#include <semaphore>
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
#include "ruvia/app.h"
#include "ruvia/context.h"
#include "ruvia/controller.h"
#include "ruvia/model_binding.h"
#include "ruvia/streaming.h"
#include "ruvia/task_group.h"
// A peer that resets its connection while a buffered handler is still running
// makes that handler's own transport write -- an interim head, or the 100
// Continue its body read sends -- fail. That is the connection ending, not the
// handler failing: the error handler does not see it, nothing is counted as a
// connection failure, and no 500 is attempted. A connection this server closes
// itself (here: idle_timeout during a stream handler's pause) ends just as
// normally for the handler's next write. This executable owns its application
// because the error handler is registered application-wide.

namespace peer_reset_test {

using namespace std::chrono_literals;

// Far above the reset cases' handler waits, so it never closes those first.
constexpr auto idle_timeout = 1s;

std::atomic<bool> peer_closed{false};
std::atomic<std::size_t> error_handler_calls{0};
std::atomic<std::size_t> handlers_finished{0};
std::atomic<bool> head_write_failed{false};
std::atomic<bool> head_write_aborted{false};
std::atomic<std::size_t> tunnel_failures{0};

ruvia::task<void> wait_for_peer_close(ruvia::context& c) {
    while (!peer_closed.load()) {
        (void)co_await ruvia::sleep_for(c.worker(), 10ms);
    }
    // The reset has reached this side by now; the next transport write
    // observes it.
    (void)co_await ruvia::sleep_for(c.worker(), 50ms);
}

class peer_reset_routes final {
    RUVIA_ROUTES_BEGIN(peer_reset_routes)
    RUVIA_GET("/peer-reset/inform", inform);
    RUVIA_POST("/peer-reset/body", body);
    RUVIA_GET("/peer-reset/idle-stream", idle_stream);
    RUVIA_GET("/peer-reset/head-only", head_only);
    RUVIA_CONNECT("throwing.test:443", throwing_tunnel);
    RUVIA_ROUTES_END

    ruvia::task<ruvia::http_response> inform(ruvia::context& c) {
        co_await wait_for_peer_close(c);
        for (int attempt = 0; attempt < 4; ++attempt) {
            co_await c.inform(ruvia::http_interim_response_head(ruvia::http_status::early_hints));
            (void)co_await ruvia::sleep_for(c.worker(), 20ms);
        }
        handlers_finished.fetch_add(1);
        co_return c.text("informed");
    }

    ruvia::task<void> body(ruvia::context& c) {
        if (!c.request().query("during-read")) {
            // The lazy read sends 100 Continue only after the peer has reset.
            co_await wait_for_peer_close(c);
        }
        const auto parsed = co_await c.read_json<ruvia::json_object>();
        if (!parsed) {
            co_await c.respond_error(parsed.error());
            co_return;
        }
        handlers_finished.fetch_add(1);
        c.respond(c.text("read"));
    }

    // Pauses past idle_timeout, so the server closes the connection before the
    // second write starts.
    ruvia::task<void> idle_stream(ruvia::context& c) {
        if (co_await c.stream_text().commit() == ruvia::stream_commit_result::completed) {
            co_return;
        }
        co_await c.stream().write("first");
        (void)co_await ruvia::sleep_for(c.worker(), idle_timeout + 500ms);
        co_await c.stream().write("second");
        handlers_finished.fetch_add(1);
    }

    ruvia::task<void> head_only(ruvia::context& c) {
        // A local timeout guarantees a closed socket; a peer RST alone need
        // not make the first small write fail on every supported transport.
        (void)co_await ruvia::sleep_for(c.worker(), idle_timeout + 500ms);
        auto& writer = c.stream({.status_ = ruvia::http_status::no_content});
        try {
            co_await writer.finish();
        } catch (const std::exception&) {
            head_write_failed.store(true);
            head_write_aborted.store(writer.aborted());
            throw;
        }
        handlers_finished.fetch_add(1);
    }

    ruvia::task<void> throwing_tunnel(ruvia::upgraded_context&, ruvia::http_tunnel& tunnel) {
        (void)co_await tunnel.read();
        throw std::runtime_error("tunnel handler failed");
    }
};

ruvia::task<ruvia::http_response> count_error(ruvia::context& c, ruvia::http_error_view error) {
    error_handler_calls.fetch_add(1);
    co_return c.text("error", {.status_ = error.status()});
}

void count_connection_failure(const ruvia::connection_failure_record&) noexcept {
    tunnel_failures.fetch_add(1);
}

// Sends `request`, then closes with a zero linger so the close is a reset.
void send_and_reset(asio::io_context& io, const asio::ip::tcp::endpoint& endpoint, std::string_view request) {
    asio::ip::tcp::socket socket(io);
    socket.connect(endpoint);
    asio::write(socket, asio::buffer(request));
    // Let the server read the request before the reset follows it.
    std::this_thread::sleep_for(100ms);
    socket.set_option(asio::socket_base::linger(true, 0));
    std::error_code ignored;
    socket.close(ignored);
}

void wait_until_idle(ruvia::application& app) {
    ruvia::test::wait_until([&app] {
        return app.stats().active_connections_ == 0;
    }, 10s);
}

// Reads until the server closes the connection.
void send_and_read_to_close(asio::io_context& io, const asio::ip::tcp::endpoint& endpoint, std::string_view request) {
    (void)ruvia::test::exchange(io, endpoint, request);
}

TEST(Ruvia, a_peer_reset_during_a_handlers_transport_write_is_a_normal_connection_end) {
    asio::io_context io;
    ruvia::test::tcp_port_reservation reservation(io);
    const auto endpoint = reservation.endpoint();

    auto& app = ruvia::app();
    static std::binary_semaphore started{0};
    app.set_workers({.worker_count_ = 1})
        .set_server_config({.idle_timeout_ = idle_timeout, .connection_scan_interval_ = 5ms})
        .set_listeners({{.address_ = "127.0.0.1", .http_ = endpoint.port()}})
        .on_error(&count_error)
        .set_callbacks({.connection_failure_ = &count_connection_failure})
        .add_start_hook([] {
        started.release();
    });
    ruvia::test::app_run runner(app);
    const bool ready = started.try_acquire_for(10s);
    EXPECT_TRUE(ready);
    if (ready) {
        send_and_reset(io, endpoint, "GET /peer-reset/inform HTTP/1.1\r\nHost: localhost\r\n\r\n");
        peer_closed.store(true);
        wait_until_idle(app);
        EXPECT_EQ(app.stats().active_connections_, std::size_t{0});

        peer_closed.store(false);
        send_and_reset(io, endpoint, "POST /peer-reset/body HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/json\r\nContent-Length: 4\r\nExpect: 100-continue\r\n\r\n");
        peer_closed.store(true);
        wait_until_idle(app);
        EXPECT_EQ(app.stats().active_connections_, std::size_t{0});

        for (const std::string_view framing : {"Content-Length: 4", "Transfer-Encoding: chunked"}) {
            asio::ip::tcp::socket socket(io);
            socket.connect(endpoint);
            std::string request = "POST /peer-reset/body?during-read HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/json\r\nExpect: 100-continue\r\n";
            request.append(framing).append("\r\n\r\n");
            asio::write(socket, asio::buffer(request));
            std::string head;
            asio::read_until(socket, asio::dynamic_buffer(head), "\r\n\r\n");
            EXPECT_TRUE(head.starts_with("HTTP/1.1 100 "));
            socket.set_option(asio::socket_base::linger(true, 0));
            socket.close();
            wait_until_idle(app);
        }

        send_and_read_to_close(io, endpoint, "GET /peer-reset/idle-stream HTTP/1.1\r\nHost: localhost\r\n\r\n");
        wait_until_idle(app);
        EXPECT_EQ(app.stats().active_connections_, std::size_t{0});

        send_and_read_to_close(io, endpoint, "GET /peer-reset/head-only HTTP/1.1\r\nHost: localhost\r\n\r\n");
        wait_until_idle(app);
        EXPECT_EQ(app.stats().active_connections_, std::size_t{0});
        EXPECT_TRUE(head_write_failed.load());
        EXPECT_TRUE(head_write_aborted.load());

        EXPECT_EQ(error_handler_calls.load(), std::size_t{0});
        EXPECT_EQ(app.stats().connection_failures_, std::size_t{0});
        // The failed write ended each handler; none ran to its end.
        EXPECT_EQ(handlers_finished.load(), std::size_t{0});

        asio::ip::tcp::socket tunnel(io);
        tunnel.connect(endpoint);
        asio::write(tunnel, asio::buffer(std::string_view("CONNECT throwing.test:443 HTTP/1.1\r\nHost: throwing.test:443\r\n\r\n")));
        std::string head;
        asio::read_until(tunnel, asio::dynamic_buffer(head), "\r\n\r\n");
        EXPECT_TRUE(head.starts_with("HTTP/1.1 200 "));
        asio::write(tunnel, asio::buffer(std::string_view("x")));
        asio::error_code end;
        EXPECT_TRUE(ruvia::test::read_to_end(tunnel, end).empty());
        wait_until_idle(app);
        EXPECT_EQ(tunnel_failures.load(), std::size_t{1});
        EXPECT_EQ(app.stats().connection_failures_, std::size_t{1});
    }
    app.request_stop();
    runner.join();
    app.set_callbacks({});
    EXPECT_TRUE(runner.failure() == nullptr);
}

}  // namespace peer_reset_test
