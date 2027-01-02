#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>

#include <asio/buffer.hpp>
#include <asio/error.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/read.hpp>
#include <asio/read_until.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>

#include "http_client_result.h"
#include "http_server_fixture.h"
#include "ruvia/context.h"
#include "ruvia/router.h"
#include "ruvia/routes.h"
#include "ruvia/streaming.h"
#include "worker_task_fixture.h"

namespace streaming_bounds_tests {
using namespace std::chrono_literals;

constexpr auto idle_timeout = 350ms, msg_timeout = 350ms;
constexpr std::size_t conn_budget = 1024 * 1024, frag_size = 64 * 1024;

class streaming_bounds_routes final {
public:
    ruvia::task<void> echo_tunnel(ruvia::upgraded_context&, ruvia::http_tunnel& t) {
        for (;;) {
            const auto chunk = co_await t.read();
            if (!chunk) {
                // Idle expiry closes the socket under the pending read.
                EXPECT_TRUE(t.aborted() && (chunk.error() == asio::error::operation_aborted || chunk.error() == asio::error::bad_descriptor || chunk.error() == std::errc::operation_canceled)) << chunk.error();
                co_return;
            }
            if (!*chunk) {
                co_return;
            }
            ruvia::http_client_test::check_client(co_await t.write(**chunk));
        }
    }
    ruvia::task<void> echo_ws(ruvia::upgraded_context&, ruvia::websocket& ws) {
        while (auto message = ruvia::http_client_test::unwrap_client(co_await ws.read())) {
            ruvia::http_client_test::check_client(co_await ws.send_borrowed(std::move(*message)));
        }
    }
};

struct server_frame final {
    unsigned op_;
    std::string payload_;
};

class raw_client final {
public:
    raw_client(asio::io_context& io, const asio::ip::tcp::endpoint& ep) :
        io_(io),
        sock_(io) {
        sock_.connect(ep);
    }
    bool send(std::string_view b) {
        std::error_code ec;
        asio::write(sock_, asio::buffer(b), ec);
        return !ec;
    }
    std::optional<std::string> read_head() {
        std::optional<std::size_t> n;
        asio::async_read_until(sock_, asio::dynamic_buffer(in_), "\r\n\r\n", [&](const std::error_code& ec, std::size_t sz) {
            if (!ec) {
                n = sz;
            }
        });
        run_for(5s);
        if (!n) {
            return std::nullopt;
        }
        std::string h(in_, 0, *n);
        in_.erase(0, *n);
        return h;
    }
    std::optional<std::string> read_exact(std::size_t n, std::chrono::milliseconds to) {
        if (!fill(n, to)) {
            return std::nullopt;
        }
        std::string out(in_, 0, n);
        in_.erase(0, n);
        return out;
    }
    std::optional<server_frame> read_frame(std::chrono::milliseconds to) {
        if (!fill(2, to)) {
            return std::nullopt;
        }
        std::size_t hdr = 2;
        std::uint64_t len = static_cast<unsigned char>(in_[1]) & 0x7fU;
        if (len >= 126) {
            hdr += len == 126 ? 2 : 8;
            if (!fill(hdr, to)) {
                return std::nullopt;
            }
            len = 0;
            for (std::size_t i = 2; i != hdr; ++i) {
                len = (len << 8U) | static_cast<unsigned char>(in_[i]);
            }
        }
        if (!fill(hdr + static_cast<std::size_t>(len), to)) {
            return std::nullopt;
        }
        server_frame f{static_cast<unsigned char>(in_[0]) & 0x0fU, in_.substr(hdr, static_cast<std::size_t>(len))};
        in_.erase(0, hdr + static_cast<std::size_t>(len));
        return f;
    }
    bool closed() const noexcept {
        return closed_;
    }

private:
    bool fill(std::size_t n, std::chrono::milliseconds to) {
        if (in_.size() >= n || closed_) {
            return in_.size() >= n;
        }
        std::optional<std::error_code> ec;
        asio::async_read(sock_, asio::dynamic_buffer(in_), asio::transfer_exactly(n - in_.size()), [&](const std::error_code& e, std::size_t) {
            ec = e;
        });
        if (!run_for(to)) {
            return false;
        }
        closed_ = closed_ || (ec && *ec);
        return in_.size() >= n;
    }
    bool run_for(std::chrono::milliseconds to) {
        io_.restart();
        io_.run_for(to);
        if (io_.stopped()) {
            return true;
        }
        std::error_code ec;
        sock_.cancel(ec);
        io_.restart();
        io_.run();
        return false;
    }
    asio::io_context& io_;
    asio::ip::tcp::socket sock_;
    std::string in_{};
    bool closed_{false};
};

std::string masked_frame(unsigned first, std::string_view payload) {
    std::string f(1, static_cast<char>(first));
    const auto n = payload.size();
    if (n < 126) {
        f.push_back(static_cast<char>(0x80U | n));
    } else if (n <= 0xffffU) {
        f.append({static_cast<char>(0xfeU), static_cast<char>(n >> 8U), static_cast<char>(n)});
    } else {
        f.push_back(static_cast<char>(0xffU));
        for (int shift = 56; shift >= 0; shift -= 8) {
            f.push_back(static_cast<char>(static_cast<std::uint64_t>(n) >> static_cast<unsigned>(shift)));
        }
    }
    return f.append(4, '\0').append(payload);
}

bool open_ws(raw_client& c, std::string_view p) {
    c.send("GET " + std::string(p) + " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n");
    const auto h = c.read_head();
    return h && h->starts_with("HTTP/1.1 101 ");
}

auto since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0);
}

TEST(Ruvia, tunnel_and_websocket_idle_completion_timeouts_and_reassembly_budget) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::test::standalone_server_runner server([](ruvia::router& router) {
        struct idle_ws_controller final {
            static void routes(ruvia::routes& r) {
                const auto idle_tun = ruvia::http_tunnel_route_config{.idle_timeout_ = idle_timeout};
                r.connect("idle-tunnel.test:443", &streaming_bounds_routes::echo_tunnel, idle_tun);
                r.connect("empty-tunnel.test:443", [](ruvia::upgraded_context& c, ruvia::http_tunnel& tunnel) -> ruvia::task<void> {
                    for (int i = 0; i < 20; ++i) {
                        if (const auto result = co_await tunnel.write(""); !result) {
                            EXPECT_TRUE(tunnel.aborted() && result.error() == std::errc::operation_canceled);
                            co_return;
                        }
                        (void)co_await ruvia::sleep_for(c.worker(), 50ms);
                    }
                    ADD_FAILURE() << "Empty writes kept the idle tunnel alive";
                    tunnel.abort();
                }, idle_tun);
                const auto idle_ws = ruvia::websocket_route_config{.lifecycle_ = {.idle_timeout_ = idle_timeout}};
                r.websocket("/idle-ws", &streaming_bounds_routes::echo_ws, idle_ws);
                const auto slow_ws = ruvia::websocket_route_config{.lifecycle_ = {.heartbeat_ = {.ping_interval_ = 50ms, .pong_timeout_ = 2s}, .message_completion_timeout_ = msg_timeout}};
                r.websocket("/slow-msg", &streaming_bounds_routes::echo_ws, slow_ws);
                r.websocket("/budget-ws", &streaming_bounds_routes::echo_ws);
            }
        };
        router.controller<idle_ws_controller>();
    }, {.server_ = {.connection_scan_interval_ = 10ms, .max_inbound_buffer_bytes_per_worker_ = 4 * conn_budget, .max_inbound_buffer_bytes_per_connection_ = conn_budget}});

    {
        raw_client c(io, server.endpoint());
        c.send("CONNECT idle-tunnel.test:443 HTTP/1.1\r\nHost: idle-tunnel.test:443\r\n\r\n");
        const auto h = c.read_head();
        EXPECT_TRUE(h && h->starts_with("HTTP/1.1 200 "));
        const auto t0 = std::chrono::steady_clock::now();
        auto last = t0;
        while (since(t0) < 2 * idle_timeout) {
            last = std::chrono::steady_clock::now();
            EXPECT_TRUE(c.send("x") && c.read_exact(1, 2s) == std::optional<std::string>("x"));
            std::this_thread::sleep_for(50ms);
        }
        EXPECT_TRUE(!c.read_exact(1, 5s) && c.closed() && since(last) >= idle_timeout - 1ms);
    }
    {
        raw_client c(io, server.endpoint());
        ASSERT_TRUE(c.send("CONNECT empty-tunnel.test:443 HTTP/1.1\r\nHost: empty-tunnel.test:443\r\n\r\n"));
        const auto h = c.read_head();
        ASSERT_TRUE(h && h->starts_with("HTTP/1.1 200 "));
        EXPECT_TRUE(!c.read_exact(1, 5s) && c.closed());
    }
    {
        raw_client c(io, server.endpoint());
        EXPECT_TRUE(open_ws(c, "/idle-ws"));
        const auto t0 = std::chrono::steady_clock::now();
        auto last = t0;
        while (since(t0) < 2 * idle_timeout) {
            last = std::chrono::steady_clock::now();
            EXPECT_TRUE(c.send(masked_frame(0x81, "hi")));
            const auto e = c.read_frame(2s);
            EXPECT_TRUE(e && e->op_ == 1 && e->payload_ == "hi");
            std::this_thread::sleep_for(50ms);
        }
        EXPECT_TRUE(!c.read_frame(5s) && c.closed() && since(last) >= idle_timeout - 1ms);
    }
    {
        raw_client c(io, server.endpoint());
        EXPECT_TRUE(open_ws(c, "/slow-msg") && c.send(masked_frame(0x02, "a")));
        const auto t0 = std::chrono::steady_clock::now();
        unsigned pongs = 0;
        for (auto last = t0; !c.closed() && since(t0) < 5s;) {
            if (const auto f = c.read_frame(20ms); f && f->op_ == 0x9U && c.send(masked_frame(0x8a, f->payload_))) {
                ++pongs;
            }
            if (since(last) >= 100ms) {
                c.send(masked_frame(0x00, "b"));
                last = std::chrono::steady_clock::now();
            }
        }
        EXPECT_TRUE(c.closed() && pongs >= 2U && since(t0) >= msg_timeout - 50ms);
    }
    {
        raw_client c(io, server.endpoint());
        ASSERT_TRUE(open_ws(c, "/slow-msg") && c.send(masked_frame(0x02, "a")));
        // Pace fragments with server Pings. Each message takes one heartbeat,
        // but the uninterrupted series exceeds a single completion deadline.
        for (unsigned i = 0; i != 10; ++i) {
            const auto ping = c.read_frame(2s);
            ASSERT_TRUE(ping && ping->op_ == 0x9U);
            auto frames = masked_frame(0x8a, ping->payload_) + masked_frame(0x80, "b");
            if (i != 9) {
                frames += masked_frame(0x02, "a");
            }
            ASSERT_TRUE(c.send(frames));
            const auto echo = c.read_frame(2s);
            ASSERT_TRUE(echo && echo->op_ == 2 && echo->payload_ == "ab");
        }
    }
    {
        raw_client c(io, server.endpoint());
        EXPECT_TRUE(open_ws(c, "/budget-ws"));
        const std::string frag(frag_size, 'f');
        EXPECT_TRUE(c.send(masked_frame(0x02, frag)) && c.send(masked_frame(0x80, frag)));
        const auto echo = c.read_frame(5s);
        EXPECT_TRUE(echo && echo->op_ == 2 && echo->payload_ == frag + frag);
        EXPECT_TRUE(c.send(masked_frame(0x02, frag)));
        for (int i = 1; i != 9; ++i) {
            EXPECT_TRUE(c.send(masked_frame(0x00, frag)));
        }
        const auto cl = c.read_frame(5s);
        EXPECT_TRUE(cl && cl->op_ == 0x8U && cl->payload_.starts_with(std::string_view("\x03\xf1", 2)) && !c.read_frame(5s) && c.closed());
    }
    server.finish();
}

}  // namespace streaming_bounds_tests
