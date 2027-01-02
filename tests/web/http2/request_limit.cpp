#include <chrono>
#include <cstdint>
#include <exception>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

#include <asio/error.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>

#include "http_server_fixture.h"
#include "ruvia/context.h"
#include "ruvia/http2_connection.h"
#include "ruvia/http_tunnel.h"
#include "ruvia/router.h"
#include "ruvia/streaming.h"
#include "ruvia/websocket.h"
#include "support/http2_hpack_fixture.h"

namespace http2_request_limit_test {
using namespace std::chrono_literals;
using ruvia::test::append_frame;
using ruvia::test::read_frame;

std::uint32_t uint32(std::string_view bytes) {
    if (bytes.size() < 4) {
        throw std::runtime_error("truncated HTTP/2 frame");
    }
    std::uint32_t value = 0;
    for (unsigned i = 0; i != 4; ++i) {
        value = (value << 8) | static_cast<unsigned char>(bytes[i]);
    }
    return value;
}

struct stream_outcome final {
    std::string answer_{};
    std::optional<std::uint32_t> goaway_last_stream_id_;
};

stream_outcome open_upgrade(const asio::ip::tcp::endpoint& endpoint, bool websocket) {
    asio::io_context io;
    ruvia::test::hpack_decoder decoder;
    asio::ip::tcp::socket socket(io);
    socket.connect(endpoint);
    std::string wire(ruvia::http2_client_preface);
    append_frame(wire, ruvia::http2_frame_type::settings, 0, 0, {});
    std::string block;
    ruvia::test::hpack_encoder::encode_header(block, ":method", "CONNECT");
    if (websocket) {
        ruvia::test::hpack_encoder::encode_header(block, ":protocol", "websocket");
        ruvia::test::hpack_encoder::encode_header(block, ":scheme", "http");
        ruvia::test::hpack_encoder::encode_header(block, ":authority", "localhost");
        ruvia::test::hpack_encoder::encode_header(block, ":path", "/socket");
        ruvia::test::hpack_encoder::encode_header(block, "sec-websocket-version", "13");
    } else {
        ruvia::test::hpack_encoder::encode_header(block, ":authority", "target.test:443");
    }
    append_frame(wire, ruvia::http2_frame_type::headers, 0x4, 1, block);
    asio::write(socket, asio::buffer(wire));
    stream_outcome outcome;
    for (;;) {
        const auto value = read_frame(socket);
        if (value.header_.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::goaway)) {
            outcome.goaway_last_stream_id_ = uint32(value.payload_) & 0x7fffffffU;
            continue;
        }
        if (value.header_.stream_id_ != 1) {
            continue;
        }
        if (value.header_.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::rst_stream)) {
            outcome.answer_ = "RST_STREAM:" + std::to_string(uint32(value.payload_));
            break;
        }
        if (value.header_.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::headers)) {
            if (decoder.decode(value.payload_, [&](std::string_view name, std::string_view field) {
                if (name == ":status") {
                    outcome.answer_ = field;
                }
                return true;
            }) != ruvia::test::hpack_decode_status::accepted) {
                throw std::runtime_error("invalid HPACK response block");
            }
            break;
        }
    }
    socket.close();
    return outcome;
}

// The peer closes its socket immediately after the upgrade response.
ruvia::task<void> await_disconnect(auto& stream) {
    for (;;) {
        const auto input = co_await stream.read();
        if (!input) {
            const auto error = input.error();
            EXPECT_TRUE(error == asio::error::eof || error == asio::error::connection_reset || error == asio::error::operation_aborted || error == std::errc::connection_reset || error == std::errc::operation_canceled) << error;
            co_return;
        }
        if (!*input) {
            co_return;
        }
    }
}

TEST(Ruvia, http2_upgrade_on_the_request_that_reaches_the_connection_limit_is_served) {
    ruvia::test::standalone_server_runner server(
        [](ruvia::router& router) {
        struct socket_controller final {
            static void routes(ruvia::routes& r) {
                r.connect("target.test:443", [](ruvia::upgraded_context&, ruvia::http_tunnel& t) -> ruvia::task<void> {
                    return await_disconnect(t);
                });
                r.websocket("/socket", [](ruvia::upgraded_context&, ruvia::websocket& ws) -> ruvia::task<void> {
                    return await_disconnect(ws);
                });
            }
        };
        router.controller<socket_controller>();
    },
        {.server_ = {.connection_scan_interval_ = 5ms, .max_requests_per_connection_ = 1}});
    const auto endpoint = server.endpoint();
    const auto tunnel = open_upgrade(endpoint, false);
    const auto websocket = open_upgrade(endpoint, true);
    server.shutdown();
    EXPECT_EQ(tunnel.answer_, "200");
    EXPECT_EQ(tunnel.goaway_last_stream_id_, std::optional<std::uint32_t>(0x7fffffffU));
    EXPECT_EQ(websocket.answer_, "200");
    EXPECT_EQ(websocket.goaway_last_stream_id_, std::optional<std::uint32_t>(0x7fffffffU));
}

}  // namespace http2_request_limit_test
