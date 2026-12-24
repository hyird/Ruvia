#include <chrono>
#include <string>
#include <string_view>

#include <asio/buffer.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/read_until.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>

#include "http_server_fixture.h"
#include "ruvia/context.h"
#include "ruvia/controller.h"
#include "ruvia/router.h"
#include "worker_task_fixture.h"

namespace known_length_budget_test {

class body_routes final {
    RUVIA_ROUTES_BEGIN(body_routes)
    RUVIA_POST("/body", read_body);
    RUVIA_ROUTES_END

    ruvia::task<ruvia::http_response> read_body(ruvia::buffered_context& context) {
        const auto body = co_await context.read_body_text_view();
        co_return context.text(std::to_string(body.size()));
    }
};

TEST(Ruvia, http1_known_length_body_grows_to_its_declared_length_within_budget) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::test::standalone_server_runner server(
        [](ruvia::router& routes) {
        routes.controllers<body_routes>();
    },
        {.server_ = {
             .connection_scan_interval_ = std::chrono::milliseconds(10),
             .max_inbound_buffer_bytes_per_worker_ = 120000,
             .max_inbound_buffer_bytes_per_connection_ = 120000,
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
