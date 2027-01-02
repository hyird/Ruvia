#include <chrono>
#include <string>
#include <string_view>
#include <utility>

#include <asio/buffer.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/read_until.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>

#include "http_server_fixture.h"
#include "ruvia/context.h"
#include "ruvia/router.h"
#include "ruvia/routes.h"
#include "ruvia/stop_token.h"
#include "ruvia/streaming.h"
#include "worker_task_fixture.h"

namespace known_length_budget_test {

class body_routes final {
public:
    static void routes(ruvia::routes& r) {
        r.post("/body", &body_routes::read_body);
    }

private:
    ruvia::task<ruvia::http_response> read_body(ruvia::buffered_context& context) {
        const auto body = co_await context.body().read_text();
        co_return ruvia::response::text(std::to_string(body.size()));
    }
};

template <typename context_type>
ruvia::task<bool> cancelled_discard(context_type& request) {
    ruvia::stop_source stop;
    stop.request_stop();
    return request.body().discard_or_close({.stop_token_ = stop.token()});
}

TEST(Ruvia, http1_failed_discard_forbids_reuse_even_with_a_preread_body) {
    ruvia::test::standalone_server_runner server([](ruvia::router& router) {
        router.controller<body_routes>();
        class buffered_controller final {
        public:
            static void routes(ruvia::routes& r) {
                r.post("/buffered", &buffered_controller::buffered);
                r.post("/stream", &buffered_controller::stream);
                r.post("/committed", &buffered_controller::committed);
                r.post("/drain", &buffered_controller::drain);
            }

        private:
            ruvia::task<ruvia::http_response> buffered(ruvia::buffered_context& c) {
                const auto drained = co_await cancelled_discard(c);
                co_return ruvia::response::text(drained ? "unexpected" : "rejected");
            }
            ruvia::task<void> stream(ruvia::stream_context& c) {
                const auto drained = co_await cancelled_discard(c);
                // A subsequent successful drain cannot restore permission to reuse.
                co_await c.body().discard();
                (void)co_await c.response().send(ruvia::response::text(drained ? "unexpected" : "rejected"));
            }
            ruvia::task<void> committed(ruvia::stream_context& c) {
                auto writer = co_await c.response().stream().commit();
                const auto drained = co_await cancelled_discard(c);
                co_await writer->write(drained ? "unexpected" : "rejected");
                co_await std::move(*writer).finish();
            }
            ruvia::task<ruvia::http_response> drain(ruvia::buffered_context& c) {
                const auto drained = co_await c.body().discard_or_close();
                co_return ruvia::response::text(drained ? "drained" : "unexpected");
            }
        };
        router.controller<buffered_controller>();
    });
    decltype(auto) io = ruvia::test::new_test_io_context();
    const auto pipeline = [&io, &server](std::string path) {
        return ruvia::test::exchange(io, server.endpoint(), "POST /" + path +
                " HTTP/1.1\r\nHost: localhost\r\nContent-Length: 4\r\n\r\nbody"
                "POST /body HTTP/1.1\r\nHost: localhost\r\nContent-Length: 3\r\nConnection: close\r\n\r\nabc");
    };
    for (const std::string_view route : {"buffered", "stream", "committed"}) {
        const auto response = pipeline(std::string(route));
        EXPECT_TRUE(response.starts_with("HTTP/1.1 200 ")) << response;
        EXPECT_NE(response.find("rejected"), std::string::npos) << response;
        EXPECT_EQ(response.find("HTTP/1.1 ", 1), std::string::npos) << response;
        if (route != "committed") {
            EXPECT_NE(response.find("Connection: close\r\n"), std::string::npos) << response;
        }
    }
    const auto reused = pipeline("drain");
    EXPECT_NE(reused.find("drainedHTTP/1.1 200 "), std::string::npos) << reused;
    EXPECT_TRUE(reused.ends_with("\r\n\r\n3")) << reused;
    server.finish();
}

TEST(Ruvia, http1_known_length_body_grows_to_its_declared_length_within_budget) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::test::standalone_server_runner server(
        [](ruvia::router& routes) {
        routes.controller<body_routes>();
    },
        {.server_ = {
             .connection_scan_interval_ = std::chrono::milliseconds(10),
             .max_inbound_buffer_bytes_per_worker_ = 160000,
             .max_inbound_buffer_bytes_per_connection_ = 160000,
         }});
    asio::ip::tcp::socket socket(io);
    socket.connect(server.endpoint());
    asio::write(socket, asio::buffer(std::string_view("POST /body HTTP/1.1\r\nHost: localhost\r\nContent-Length: 90000\r\nExpect: 100-continue\r\nConnection: close\r\n\r\n")));
    std::string interim;
    asio::read_until(socket, asio::dynamic_buffer(interim), "\r\n\r\n");
    ASSERT_TRUE(interim.starts_with("HTTP/1.1 100 ")) << interim;

    // Fill the initial 64 KiB read window before growing to the final length.
    asio::write(socket, asio::buffer(std::string(64 * 1024, 'a')));
    asio::write(socket, asio::buffer(std::string(90000 - 64 * 1024, 'b')));
    const auto response = ruvia::test::read_to_end(socket);
    EXPECT_TRUE(response.starts_with("HTTP/1.1 200 ")) << response;
    EXPECT_TRUE(response.ends_with("\r\n\r\n90000")) << response;
    server.finish();
}

}  // namespace known_length_budget_test
