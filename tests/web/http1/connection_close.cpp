#include <array>
#include <chrono>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>

#include <asio/buffer.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/ssl/error.hpp>
#include <asio/ssl/stream.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>
#include <openssl/ssl.h>

#include "http_server_fixture.h"
#include "ruvia/context.h"
#include "ruvia/router.h"
#include "ruvia/routes.h"
#include "ruvia/streaming.h"

namespace connection_close_test {
using namespace std::chrono_literals;
using tls_stream = asio::ssl::stream<asio::ip::tcp::socket>;
using ruvia::test::read_to_end;

constexpr auto idle_timeout = 300ms;
constexpr std::size_t large_response_bytes = std::size_t{4} * 1024 * 1024;

class connection_close_routes final {
public:
    ruvia::task<ruvia::http_response> item(ruvia::buffered_context&) {
        co_return ruvia::response::text("item");
    }
    ruvia::task<ruvia::http_response> large(ruvia::buffered_context&) {
        co_return ruvia::response::text(std::string(large_response_bytes, 'L'));
    }
    ruvia::task<void> ws_close(ruvia::upgraded_context&, ruvia::websocket&) {
        co_return;
    }
    ruvia::task<void> ws_read(ruvia::upgraded_context&, ruvia::websocket& ws) {
        const auto result = co_await ws.read();
        EXPECT_TRUE(result && !*result);
        EXPECT_EQ(ws.termination(), ruvia::websocket_termination::eof);
    }
};

std::unique_ptr<tls_stream> connect_tls(asio::io_context& io, asio::ssl::context& ctx, const asio::ip::tcp::endpoint& ep) {
    ctx.set_verify_mode(asio::ssl::verify_none);
    auto s = std::make_unique<tls_stream>(io, ctx);
    s->next_layer().connect(ep);
    s->handshake(asio::ssl::stream_base::client);
    return s;
}

std::string ws_upgrade(std::string_view path) {
    return "GET " + std::string(path) + " HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
}

TEST(Ruvia, server_closes_connections_gracefully) {
    ruvia::test::tls_identity identity("localhost");
    const auto private_key = identity.private_key_file();
    asio::io_context io;
    ruvia::test::tcp_port_reservation plain_res(io), tls_res(io);
    const auto plain_ep = plain_res.endpoint(), tls_ep = tls_res.endpoint();

    ruvia::test::standalone_server_runner server(
        [](ruvia::router& routes) {
        struct close_controller final {
            static void routes(ruvia::routes& r) {
                r.get("/close/item", &connection_close_routes::item);
                r.post("/close/large", &connection_close_routes::large);
                r.websocket("/close/ws", &connection_close_routes::ws_close);
                r.websocket("/close/ws-read", &connection_close_routes::ws_read);
            }
        };
        routes.controller<close_controller>();
    },
        {.server_ = {.idle_timeout_ = idle_timeout, .connection_scan_interval_ = 5ms}, .listener_ = ruvia::listen_config{.address_ = "127.0.0.1", .service_ = ruvia::mixed_http_service{.http_port_ = plain_ep.port(), .https_ = {.port_ = tls_ep.port(), .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.identity_ = {.source_ = ruvia::tls_identity_files{.certificate_chain_file_ = identity.ca_file_, .private_key_file_ = private_key}}}}}}}}});

    // 1. Lingering close preserves final response despite unread request content.
    {
        asio::ip::tcp::socket s(io);
        s.open(plain_ep.protocol());
        s.set_option(asio::socket_base::receive_buffer_size(64 * 1024));
        s.connect(plain_ep);
        asio::write(s, asio::buffer("POST /close/large HTTP/1.1\r\nHost: localhost\r\nContent-Length: 1048576\r\n\r\n" + std::string(64 * 1024, 'u')));
        std::this_thread::sleep_for(200ms);
        asio::error_code end;
        const auto r = read_to_end(s, end);
        const auto he = r.find("\r\n\r\n");
        EXPECT_TRUE(r.starts_with("HTTP/1.1 200 ") && he != std::string::npos && r.size() - he - 4 == large_response_bytes && end == asio::error::eof);
    }
    // 2. Idle TLS keep-alive ends with close_notify.
    {
        asio::ssl::context ctx(asio::ssl::context::tls_client);
        const auto s = connect_tls(io, ctx, tls_ep);
        const auto t0 = std::chrono::steady_clock::now();
        asio::write(*s, asio::buffer(std::string_view("GET /close/item HTTP/1.1\r\nHost: localhost\r\n\r\n")));
        asio::error_code end;
        const auto r = read_to_end(*s, end);
        EXPECT_TRUE(r.starts_with("HTTP/1.1 200 ") && r.ends_with("item") && std::chrono::steady_clock::now() - t0 >= idle_timeout && end == asio::error::eof);
    }
#if defined(RUVIA_ENABLE_HTTP2)
    // 3. Idle HTTP/2 sends GOAWAY then close_notify.
    {
        asio::ssl::context ctx(asio::ssl::context::tls_client);
        static constexpr unsigned char alpn[] = {2, 'h', '2'};
        EXPECT_EQ(SSL_CTX_set_alpn_protos(ctx.native_handle(), alpn, sizeof(alpn)), 0);
        const auto s = connect_tls(io, ctx, tls_ep);
        std::string open(ruvia::http2_client_preface);
        ruvia::test::append_frame(open, ruvia::http2_frame_type::settings, 0, 0, {});
        asio::write(*s, asio::buffer(open));
        std::string recv;
        std::size_t parsed = 0;
        bool goaway = false;
        std::array<char, 16 * 1024> buf{};
        std::error_code end;
        while (!end) {
            recv.append(buf.data(), s->read_some(asio::buffer(buf), end));
            while (recv.size() - parsed >= 9) {
                const auto* f = reinterpret_cast<const unsigned char*>(recv.data() + parsed);
                const std::size_t len = (std::size_t{f[0]} << 16) | (std::size_t{f[1]} << 8) | f[2];
                if (recv.size() - parsed < 9 + len) {
                    break;
                }
                std::error_code ignored;
                if (f[3] == 4 && (f[4] & 1) == 0) {
                    constexpr std::array<char, 9> ack{0, 0, 0, 4, 1, 0, 0, 0, 0};
                    asio::write(*s, asio::buffer(ack), ignored);
                } else if (f[3] == 6 && (f[4] & 1) == 0 && len == 8) {
                    std::string ack(recv, parsed, 9 + len);
                    ack[4] = 1;
                    asio::write(*s, asio::buffer(ack), ignored);
                } else if (f[3] == 7) {
                    goaway = true;
                }
                parsed += 9 + len;
            }
        }
        EXPECT_TRUE(goaway && end == asio::error::eof);
    }
#endif
    // 4. Clean WSS close sends close_notify; truncated WSS omits close_notify.
    {
        asio::ssl::context ctx(asio::ssl::context::tls_client);
        const auto s = connect_tls(io, ctx, tls_ep);
        asio::write(*s, asio::buffer(ws_upgrade("/close/ws")));
        std::string recv;
        std::array<char, 1024> buf{};
        std::error_code ec;
        while (recv.find('\x88') == std::string::npos && !ec) {
            recv.append(buf.data(), s->read_some(asio::buffer(buf), ec));
        }
        constexpr std::array<unsigned char, 8> cclose{0x88, 0x82, 0, 0, 0, 0, 0x03, 0xe8};
        asio::write(*s, asio::buffer(cclose), ec);
        EXPECT_FALSE(ec);
        while (!ec) {
            (void)s->read_some(asio::buffer(buf), ec);
        }
        EXPECT_EQ(ec, asio::error::eof);
    }
    {
        asio::ssl::context ctx(asio::ssl::context::tls_client);
        const auto s = connect_tls(io, ctx, tls_ep);
        asio::write(*s, asio::buffer(ws_upgrade("/close/ws-read")));
        std::string head;
        std::array<char, 1024> buf{};
        std::error_code ec;
        while (head.find("\r\n\r\n") == std::string::npos && !ec) {
            head.append(buf.data(), s->read_some(asio::buffer(buf), ec));
        }
        constexpr std::array<char, 1> partial{'\x81'};
        asio::write(*s, asio::buffer(partial), ec);
        s->next_layer().shutdown(asio::ip::tcp::socket::shutdown_send, ec);
        EXPECT_FALSE(ec);
        std::string rest;
        while (!ec) {
            rest.append(buf.data(), s->read_some(asio::buffer(buf), ec));
        }
        EXPECT_TRUE(rest.empty() && ec == asio::ssl::error::stream_truncated);
    }
    // 5. Direct disconnect on stop omits close_notify.
    {
        asio::ssl::context ctx(asio::ssl::context::tls_client);
        const auto unused = connect_tls(io, ctx, tls_ep);
        std::this_thread::sleep_for(50ms);
        std::thread stopper([&server] {
            server.request_stop();
        });
        asio::error_code end;
        const auto recv = read_to_end(*unused, end);
        stopper.join();
        EXPECT_TRUE(recv.empty() && (end == asio::ssl::error::stream_truncated || end == asio::error::connection_reset));
    }
    server.shutdown();
}

}  // namespace connection_close_test
