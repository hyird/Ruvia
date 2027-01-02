#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <asio.hpp>
#include <gtest/gtest.h>

#include "http_client_result.h"
#include "http_server_fixture.h"
#include "route_test_state.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/context.h"
#include "ruvia/http_response.h"
#include "ruvia/router.h"
#include "ruvia/routes.h"
#include "ruvia/streaming.h"
#include "ruvia/task_group.h"
#include "ruvia/websocket_handshake.h"
#include "ruvia/worker_ref.h"
#include "transport/asio_ip_endpoint.h"
#include "worker_task_fixture.h"

namespace http1_websocket_test {
using namespace std::chrono_literals;
using ruvia::http_client_test::check_client;
using ruvia::http_client_test::unwrap_client;

struct ws_obs final {
    std::atomic<bool> first_msg_{}, eof_{}, read_ov_{}, write_ov_{}, failed_{};
    std::atomic<bool> send_read_rej_{}, send_close_rej_{}, send_during_read_rej_{}, send_done_{}, close_done_{};
    std::promise<unsigned> close_rej_;
};

constexpr std::size_t stalled_payload_size = std::size_t{16} << 20;
constexpr std::size_t fair_handoff_messages = 33;

class http1_websocket_routes final {
public:
    static void routes(ruvia::routes& r) {
        const auto max_hb = ruvia::websocket_route_config{.lifecycle_ = {.heartbeat_ = {.ping_interval_ = std::chrono::duration<std::uint64_t, std::milli>{(std::numeric_limits<std::uint64_t>::max)()}}}};
        const auto req_sub = ruvia::websocket_route_config{.subprotocols_ = {"chat.v1"}, .require_subprotocol_ = true};
        const auto takeover = ruvia::websocket_route_config{.deflate_ = {.context_takeover_ = true, .deflater_ = {.mem_level_ = 4}}};
        const auto short_hb = ruvia::websocket_route_config{.lifecycle_ = {.heartbeat_ = {.ping_interval_ = 100ms, .pong_timeout_ = 150ms}}};
        const auto small_msg = ruvia::websocket_route_config{.max_message_bytes_ = ruvia::protocol_byte_limit::limited(256)};
        r.websocket("/http1-ws-eof", &http1_websocket_routes::read_until_eof);
        r.websocket("/http1-ws-close-lanes", &http1_websocket_routes::close_exclusively);
        r.websocket("/http1-ws-write-hb", &http1_websocket_routes::write_without_reading, short_hb);
        r.websocket("/http1-ws-fair", &http1_websocket_routes::write_with_pending_read, max_hb);
        r.websocket("/http1-ws-subproto", &http1_websocket_routes::accept_only, req_sub);
        r.websocket("/http1-ws-reset", &http1_websocket_routes::fail_on_reset);
        r.websocket("/http1-ws-echo-send", &http1_websocket_routes::echo_send);
        r.websocket("/http1-ws-deflate", &http1_websocket_routes::echo_all);
        r.websocket("/http1-ws-deflate-to", &http1_websocket_routes::echo_all, takeover);
        r.websocket("/http1-ws-small", &http1_websocket_routes::echo_all, small_msg);
    }

private:
    ruvia::task<void> echo_all(ruvia::upgraded_context&, ruvia::websocket& ws) {
        while (auto message = unwrap_client(co_await ws.read())) {
            check_client(co_await ws.send_borrowed(*message));
        }
    }
    ruvia::task<void> accept_only(ruvia::upgraded_context&, ruvia::websocket&) {
        co_return;
    }
    ruvia::task<void> fail_on_reset(ruvia::upgraded_context&, ruvia::websocket& ws) {
        if (unwrap_client(co_await ws.read())) {
            throw std::system_error(asio::error::make_error_code(asio::error::connection_reset), "upstream");
        }
    }
    ruvia::task<void> write_with_pending_read(ruvia::upgraded_context& c, ruvia::websocket& ws) {
        ruvia::task_group writes(c.worker());
        writes.spawn([](ruvia::websocket& w) -> ruvia::task<void> {
            check_client(co_await w.binary(std::string(stalled_payload_size, 'w')));
            for (std::size_t i = 1; i != fair_handoff_messages; ++i) {
                const auto sent = co_await w.text("tick");
                if (!sent && sent.error() == std::errc::not_connected && w.termination() == ruvia::websocket_termination::peer_close) {
                    co_return;
                }
                check_client(sent);
            }
        }(ws));
        std::exception_ptr err;
        try {
            while (unwrap_client(co_await ws.read())) {
            }
        } catch (...) {
            err = std::current_exception();
            ws.abort();
        }
        co_await writes.join();
        if (err) {
            std::rethrow_exception(err);
        }
    }
    ruvia::task<void> write_without_reading(ruvia::upgraded_context& c, ruvia::websocket& ws) {
        if (co_await ruvia::sleep_for(c.worker(), 260ms) != ruvia::sleep_status::elapsed) {
            co_return;
        }
        for (int i = 0; i < 10; ++i) {
            check_client(co_await ws.text("tick"));
            if (co_await ruvia::sleep_for(c.worker(), 10ms) != ruvia::sleep_status::elapsed) {
                co_return;
            }
        }
        check_client(co_await ws.close());
    }
    ruvia::task<void> echo_send(ruvia::upgraded_context& c, ruvia::websocket& ws) {
        auto& o = *c.state().get<ws_obs*>();
        try {
            auto first = unwrap_client(co_await ws.read());
            if (!first) {
                throw std::runtime_error("expected first WebSocket message");
            }
            auto echo = ws.send_borrowed(std::move(*first));
            try {
                check_client(co_await ws.read());
            } catch (const std::logic_error&) {
                o.send_read_rej_ = true;
            }
            try {
                check_client(co_await ws.close());
            } catch (const std::logic_error&) {
                o.send_close_rej_ = true;
            }
            check_client(co_await std::move(echo));
            (void)ws.send_borrowed(ruvia::websocket_message::borrow(ruvia::websocket_opcode::text, "dropped"));
            std::optional<ruvia::websocket_message> second;
            ruvia::task_group reads(c.worker());
            reads.spawn([](ruvia::websocket& w, std::optional<ruvia::websocket_message>& out) -> ruvia::task<void> {
                out = unwrap_client(co_await w.read());
            }(ws, second));
            try {
                (void)ws.send_borrowed(ruvia::websocket_message::borrow(ruvia::websocket_opcode::text, "overlap"));
            } catch (const std::logic_error&) {
                o.send_during_read_rej_ = true;
            }
            co_await reads.join();
            if (!second) {
                throw std::runtime_error("expected second WebSocket message");
            }
            check_client(co_await ws.send_borrowed(std::move(*second)));
            o.send_done_ = !unwrap_client(co_await ws.read());
        } catch (...) {
            o.failed_ = true;
            throw;
        }
    }
    ruvia::task<void> close_exclusively(ruvia::upgraded_context& c, ruvia::websocket& ws) {
        auto& o = *c.state().get<ws_obs*>();
        ruvia::task_group closing(c.worker());
        closing.spawn([](ruvia::websocket& w) -> ruvia::task<void> {
            check_client(co_await w.close());
        }(ws));
        unsigned rej = 0;
        const auto check = [&rej](auto op) -> ruvia::task<void> {
            try {
                check_client(co_await std::move(op));
            } catch (const std::logic_error&) {
                ++rej;
            }
        };
        std::exception_ptr failure;
        try {
            co_await check(ws.read());
            co_await check(ws.text("no"));
            co_await check(ws.close());
        } catch (...) {
            failure = std::current_exception();
            ws.abort();
        }
        o.close_rej_.set_value(rej);
        co_await closing.join();
        if (failure) {
            std::rethrow_exception(failure);
        }
        o.close_done_ = true;
    }
    ruvia::task<void> read_until_eof(ruvia::upgraded_context& c, ruvia::websocket& ws) {
        auto& o = *c.state().get<ws_obs*>();
        static_assert([]<typename ctx>(ctx*) {
            return !requires(ctx& u) { u.transport().inform(ruvia::http_interim_response_head(ruvia::http_status::early_hints)); };
        }(static_cast<ruvia::upgraded_context*>(nullptr)));
        try {
            auto r1 = ws.read(), r2 = ws.read();
            std::string payload("ready");
            auto w1 = ws.text(payload), w2 = ws.text("ack");
            payload.assign("changed");
            (void)ws.text("discarded");
            ruvia::task_group operations(c.worker());
            std::exception_ptr failure;
            try {
                operations.spawn([](ruvia::task<tl::expected<std::optional<ruvia::websocket_message>, std::error_code>> r, ws_obs& ob) -> ruvia::task<void> {
                    const auto f = unwrap_client(co_await std::move(r));
                    ob.first_msg_ = f && f->text() == "hi";
                }(std::move(r1), o));
                try {
                    check_client(co_await ws.read());
                } catch (const std::logic_error&) {
                    o.read_ov_ = true;
                }
                operations.spawn([](ruvia::task<tl::expected<void, std::error_code>> w) -> ruvia::task<void> {
                    check_client(co_await std::move(w));
                }(std::move(w1)));
                try {
                    check_client(co_await ws.ping("ov"));
                } catch (const std::logic_error&) {
                    o.write_ov_ = true;
                }
            } catch (...) {
                failure = std::current_exception();
                ws.abort();
            }
            co_await operations.join();
            if (failure) {
                std::rethrow_exception(failure);
            }
            check_client(co_await std::move(w2));
            o.eof_ = !unwrap_client(co_await std::move(r2));
        } catch (...) {
            o.failed_ = true;
            throw;
        }
    }
};

bool zero_mask(void*, ruvia::websocket_mask_key& k) noexcept {
    k = {};
    return true;
}

std::string sample_message(std::size_t n, unsigned seed) {
    std::string m(n, '\0');
    unsigned s = seed * 2654435761U + 7U;
    for (std::size_t i = 0; i < n; ++i) {
        s = s * 1103515245U + 12345U;
        m[i] = static_cast<char>('a' + ((s >> 16U) % 5U) + ((i / 32U) % 4U));
    }
    return m;
}

std::string noise_message(std::size_t n) {
    std::string m(n, '\0');
    std::uint32_t s = 1234567;
    for (auto& b : m) {
        s ^= s << 13;
        s ^= s >> 17;
        s ^= s << 5;
        b = static_cast<char>(s);
    }
    return m;
}

std::string ws_upgrade(std::string_view path, std::string_view extra = {}) {
    return "GET " + std::string(path) + " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n" + std::string(extra) + "\r\n";
}

std::string read_head_sync(asio::ip::tcp::socket& s) {
    std::string h;
    for (char b{}; !h.ends_with("\r\n\r\n");) {
        asio::read(s, asio::buffer(&b, 1));
        h.push_back(b);
    }
    return h;
}

ruvia::task<void> send_all(asio::ip::tcp::socket& s, std::string_view bytes) {
    if (const auto r = co_await ruvia::async_asio<std::size_t>([&](auto h) {
        asio::async_write(s, asio::buffer(bytes), std::move(h));
    });
        r.code()) {
        throw std::system_error(r.code());
    }
}

ruvia::task<void> read_exact(asio::ip::tcp::socket& s, char* buf, std::size_t n) {
    if (const auto r = co_await ruvia::async_asio<std::size_t>([&](auto h) {
        asio::async_read(s, asio::buffer(buf, n), std::move(h));
    });
        r.code()) {
        throw std::system_error(r.code());
    }
}

ruvia::task<std::string> read_head_async(asio::ip::tcp::socket& s) {
    std::string h;
    for (char b{}; !h.ends_with("\r\n\r\n");) {
        co_await read_exact(s, &b, 1);
        h.push_back(b);
    }
    co_return h;
}

ruvia::task<void> drain_to_eof(asio::ip::tcp::socket& s) {
    std::array<char, 256> buf{};
    for (;;) {
        const auto read = co_await ruvia::async_asio<std::size_t>([&](auto h) {
            s.async_read_some(asio::buffer(buf), std::move(h));
        });
        if (read.code() == asio::error::eof) {
            co_return;
        }
        if (read.code()) {
            throw std::system_error(read.code(), "draining WebSocket to EOF");
        }
    }
}

template <typename fn_type>
void run_socket(ruvia::test::standalone_server_runner& server, fn_type&& fn, std::chrono::seconds timeout = 5s) {
    ruvia::test::run_on_loop([&](asio::io_context& io, const ruvia::worker_ref&, const ruvia::worker_ref&) -> ruvia::task<void> {
        asio::ip::tcp::socket cli(io);
        cli.connect(server.endpoint());
        asio::steady_timer wd(io, timeout);
        wd.async_wait([&](std::error_code ec) {
            if (!ec) {
                ruvia::close_socket(cli);
            }
        });
        std::exception_ptr err;
        try {
            co_await fn(io, cli);
        } catch (...) {
            err = std::current_exception();
        }
        ruvia::close_socket(cli);
        (void)wd.cancel();
        server.finish();
        if (err) {
            std::rethrow_exception(err);
        }
    });
}

TEST(Ruvia, http1_websocket_fair_handoff_and_heartbeats) {
    ws_obs obs;
    ruvia::test::standalone_server_runner server([&obs](ruvia::http_server& host) {
        host.use(ruvia::test::provide_state{&obs}).controller<http1_websocket_routes>();
    });
    for (const bool peer_close : {false, true}) {
        std::size_t msgs = 0;
        std::optional<std::size_t> pong_at, close_at;
        run_socket(server, [&](asio::io_context&, asio::ip::tcp::socket& c) -> ruvia::task<void> {
            constexpr std::array<char, 10> ping{'\x89', '\x84', 0, 0, 0, 0, 'f', 'a', 'i', 'r'};
            constexpr std::array<char, 8> close{'\x88', '\x82', 0, 0, 0, 0, '\x03', '\xe8'};
            std::string req = ws_upgrade("/http1-ws-fair");
            req.append(ping.data(), ping.size());
            if (peer_close) {
                req.append(close.data(), close.size());
            }
            co_await send_all(c, req);
            EXPECT_TRUE((co_await read_head_async(c)).starts_with("HTTP/1.1 101 "));
            std::array<char, 65536> buf{};
            bool close_sent = peer_close;
            while (!close_at) {
                std::array<unsigned char, 2> fh{};
                co_await read_exact(c, reinterpret_cast<char*>(fh.data()), 2);
                std::uint64_t len = fh[1] & 0x7fU;
                if (len >= 126) {
                    const std::size_t n = len == 126 ? 2 : 8;
                    std::array<unsigned char, 8> ext{};
                    co_await read_exact(c, reinterpret_cast<char*>(ext.data()), n);
                    len = 0;
                    for (std::size_t i = 0; i != n; ++i) {
                        len = (len << 8U) | ext[i];
                    }
                }
                const auto op = fh[0] & 0x0fU;
                if (op == 2) {
                    EXPECT_TRUE(msgs == 0U && len == stalled_payload_size);
                    while (len != 0) {
                        const auto sz = static_cast<std::size_t>((std::min<std::uint64_t>)(buf.size(), len));
                        co_await read_exact(c, buf.data(), sz);
                        len -= sz;
                    }
                    ++msgs;
                } else {
                    co_await read_exact(c, buf.data(), static_cast<std::size_t>(len));
                    const std::string_view p(buf.data(), static_cast<std::size_t>(len));
                    if (op == 1) {
                        EXPECT_EQ(p, "tick");
                        ++msgs;
                    } else if (op == 10) {
                        EXPECT_EQ(p, "fair");
                        pong_at = msgs;
                    } else if (op == 8) {
                        close_at = msgs;
                    }
                }
                if (!close_sent && msgs == fair_handoff_messages && pong_at) {
                    co_await send_all(c, {close.data(), close.size()});
                    close_sent = true;
                }
            }
        }, 10s);
        EXPECT_TRUE(pong_at && *pong_at < fair_handoff_messages && close_at && (peer_close ? *close_at < fair_handoff_messages : msgs == fair_handoff_messages));
    }

    // Write-only heartbeat emits pings and closes cleanly.
    decltype(auto) io = ruvia::test::new_test_io_context();
    asio::ip::tcp::socket c(io);
    c.connect(server.endpoint());
    asio::write(c, asio::buffer(ws_upgrade("/http1-ws-write-hb")));
    EXPECT_TRUE(read_head_sync(c).starts_with("HTTP/1.1 101 "));
    ruvia::http_io_buffer in_buf;
    ruvia::websocket_protocol peer(in_buf, {.role_ = ruvia::websocket_protocol_role::client, .mask_key_generator_ = &zero_mask});
    std::size_t msgs = 0, pings = 0;
    std::optional<std::uint16_t> code;
    std::array<char, 4096> raw{};
    asio::error_code end;
    while (!code && !end) {
        if (const auto ev = peer.next_event()) {
            if (ev->message()) {
                ++msgs;
            } else if (ev->ping() || ev->close()) {
                if (ev->ping()) {
                    ++pings;
                } else if (const auto* cl = ev->close(); cl->close_code()) {
                    code = cl->close_code()->value();
                }
                const std::string out(peer.output_plan().frame_text());
                if (!out.empty()) {
                    asio::write(c, asio::buffer(out));
                    (void)peer.consume_output(out.size());
                }
            }
            continue;
        }
        if (const auto n = c.read_some(asio::buffer(raw), end); !end) {
            in_buf.append(std::string_view(raw.data(), n));
        }
    }
    EXPECT_TRUE(msgs == 10U && pings != 0U && code == std::optional<std::uint16_t>(1000));
    c.close();
    server.finish();
}

TEST(Ruvia, http1_websocket_lanes_subprotocols_limits_stats_and_deflate) {
    ws_obs obs;
    ruvia::test::standalone_server_runner server([&obs](ruvia::http_server& host) {
        host.use(ruvia::test::provide_state{&obs}).controller<http1_websocket_routes>();
    });
    run_socket(server, [](asio::io_context&, asio::ip::tcp::socket& c) -> ruvia::task<void> {
        co_await send_all(c, ws_upgrade("/http1-ws-eof"));
        EXPECT_TRUE((co_await read_head_async(c)).starts_with("HTTP/1.1 101 "));
        std::array<char, 7> ready{};
        co_await read_exact(c, ready.data(), 7);
        EXPECT_EQ(std::string_view(ready.data(), 7), std::string_view("\x81\x05ready", 7));
        co_await send_all(c, std::string_view("\x81\x82\0\0\0\0hi", 8));
        c.shutdown(asio::ip::tcp::socket::shutdown_send);
        co_await drain_to_eof(c);
    });
    EXPECT_TRUE(obs.first_msg_ && obs.eof_ && obs.read_ov_ && obs.write_ov_ && !obs.failed_);

    obs.send_read_rej_ = obs.send_close_rej_ = obs.send_during_read_rej_ = obs.send_done_ = obs.failed_ = false;
    run_socket(server, [](asio::io_context&, asio::ip::tcp::socket& c) -> ruvia::task<void> {
        co_await send_all(c, ws_upgrade("/http1-ws-echo-send"));
        EXPECT_TRUE((co_await read_head_async(c)).starts_with("HTTP/1.1 101 "));
        co_await send_all(c, std::string_view("\x81\x82\0\0\0\0hi", 8));
        std::string r1(4, '\0'), r2(5, '\0');
        co_await read_exact(c, r1.data(), 4);
        co_await send_all(c, std::string_view("\x82\x83\0\0\0\0"
                                              "abc",
                                 9));
        co_await read_exact(c, r2.data(), 5);
        EXPECT_TRUE(r1 == std::string_view("\x81\x02hi", 4) && r2 == std::string_view("\x82\x03"
                                                                                      "abc",
                                                                         5));
        c.shutdown(asio::ip::tcp::socket::shutdown_send);
        co_await drain_to_eof(c);
    });
    EXPECT_TRUE(obs.send_read_rej_ && obs.send_close_rej_ && obs.send_during_read_rej_ && obs.send_done_ && !obs.failed_);

    decltype(auto) io = ruvia::test::new_test_io_context();
    // Close exclusivity.
    {
        obs.close_rej_ = std::promise<unsigned>();
        auto fut = obs.close_rej_.get_future();
        obs.close_done_ = false;
        asio::ip::tcp::socket c(io);
        c.connect(server.endpoint());
        asio::write(c, asio::buffer(ws_upgrade("/http1-ws-close-lanes")));
        std::string resp;
        asio::read_until(c, asio::dynamic_buffer(resp), "\r\n\r\n");
        ASSERT_TRUE(resp.starts_with("HTTP/1.1 101 ") && fut.wait_for(5s) == std::future_status::ready);
        EXPECT_EQ(fut.get(), 3U);
        const auto he = resp.find("\r\n\r\n") + 4;
        asio::write(c, asio::buffer(std::string_view("\x88\x82\0\0\0\0\x03\xe8", 8)));
        c.shutdown(asio::ip::tcp::socket::shutdown_send);
        std::error_code ec;
        asio::read(c, asio::dynamic_buffer(resp), ec);
        EXPECT_TRUE(ec == asio::error::eof && std::string_view(resp).substr(he) == std::string_view("\x88\x02\x03\xe8", 4));
    }
    // Subprotocol, 100-continue, receive limit (1009), upstream reset stats, and deflate shared vs takeover.
    for (const auto& [offer, ok] : std::array<std::pair<std::string_view, bool>, 2>{{{"Sec-WebSocket-Protocol: other\r\n", false}, {"Sec-WebSocket-Protocol: other, chat.v1\r\n", true}}}) {
        asio::ip::tcp::socket c(io);
        c.connect(server.endpoint());
        asio::write(c, asio::buffer(ws_upgrade("/http1-ws-subproto", offer)));
        const auto h = read_head_sync(c);
        EXPECT_TRUE(ok ? (h.starts_with("HTTP/1.1 101 ") && h.find("Sec-WebSocket-Protocol: chat.v1") != std::string::npos) : h.starts_with("HTTP/1.1 400 "));
    }
    {
        asio::ip::tcp::socket c(io);
        c.connect(server.endpoint());
        asio::write(c, asio::buffer(ws_upgrade("/http1-ws-subproto", "Expect: 100-continue\r\nSec-WebSocket-Protocol: chat.v1\r\n")));
        EXPECT_TRUE(read_head_sync(c) == "HTTP/1.1 100 Continue\r\n\r\n" && read_head_sync(c).starts_with("HTTP/1.1 101 "));
    }
    {
        asio::ip::tcp::socket c(io);
        c.connect(server.endpoint());
        asio::write(c, asio::buffer(ws_upgrade("/http1-ws-small")));
        EXPECT_TRUE(read_head_sync(c).starts_with("HTTP/1.1 101 "));
        asio::write(c, asio::buffer(std::string("\x82\xfe\x01\x01\0\0\0\0", 8)));
        std::array<unsigned char, 4> cl{};
        asio::read(c, asio::buffer(cl));
        EXPECT_TRUE(cl[0] == 0x88 && cl[1] == 2 && ((static_cast<unsigned>(cl[2]) << 8) | cl[3]) == 1009U);
    }
    server.finish();
    const auto fails0 = server.stats().connection_failures_;
    {
        asio::ip::tcp::socket c(io);
        c.connect(server.endpoint());
        asio::write(c, asio::buffer(ws_upgrade("/http1-ws-reset")));
        EXPECT_TRUE(read_head_sync(c).starts_with("HTTP/1.1 101 "));
        asio::write(c, asio::buffer(std::string_view("\x81\x82\0\0\0\0go", 8)));
        std::array<char, 4> cl{};
        asio::read(c, asio::buffer(cl));
        EXPECT_TRUE(cl[0] == '\x88' && cl[2] == '\x03' && cl[3] == '\xf3');
        c.set_option(asio::socket_base::linger(true, 0));
        c.close();
    }
    for (const bool takeover : {false, true}) {
        asio::ip::tcp::socket c(io);
        c.connect(server.endpoint());
        asio::write(c, asio::buffer(ws_upgrade(takeover ? "/http1-ws-deflate-to" : "/http1-ws-deflate", "Sec-WebSocket-Extensions: permessage-deflate\r\n")));
        const auto h = read_head_sync(c);
        EXPECT_TRUE(h.starts_with("HTTP/1.1 101 ") && (h.find("server_no_context_takeover") == std::string::npos) == takeover);
        ruvia::http_io_buffer in_buf;
        ruvia::websocket_protocol peer(in_buf, {.receive_message_limit_ = ruvia::protocol_byte_limit::unlimited(), .send_message_limit_ = ruvia::protocol_byte_limit::unlimited(), .compression_ = {.enabled_ = true, .server_no_context_takeover_ = !takeover, .client_no_context_takeover_ = !takeover}, .role_ = ruvia::websocket_protocol_role::client, .mask_key_generator_ = &zero_mask});
        const auto echo = [&](const std::string& p) {
            (void)peer.submit_frame(ruvia::websocket_opcode::binary, p);
            const std::string out(peer.output_plan().frame_text());
            asio::write(c, asio::buffer(out));
            (void)peer.consume_output(out.size());
            std::size_t wb = 0;
            std::array<char, 16384> raw{};
            for (;;) {
                if (const auto ev = peer.next_event()) {
                    if (const auto* m = ev->message()) {
                        EXPECT_EQ(m->text(), p);
                        return wb;
                    }
                    continue;
                }
                const auto n = c.read_some(asio::buffer(raw));
                wb += n;
                in_buf.append(std::string_view(raw.data(), n));
            }
        };
        for (const auto& p : {sample_message(32, 1), sample_message(70'000, 3), noise_message(70'000)}) {
            (void)echo(p);
        }
        const auto rep = sample_message(2000, 5);
        const auto w1 = echo(rep), w2 = echo(rep);
        EXPECT_TRUE(takeover ? w2 < w1 : w2 == w1);
        c.shutdown(asio::ip::tcp::socket::shutdown_send);
        std::error_code end;
        EXPECT_TRUE(ruvia::test::read_to_end(c, end).empty());
        EXPECT_EQ(end, asio::error::eof);
    }
    server.finish();
    EXPECT_TRUE(obs.close_done_);
    EXPECT_EQ(server.stats().connection_failures_, fails0 + 1);
}

}  // namespace http1_websocket_test

namespace http1_connect_websocket_tests {
using http1_websocket_test::read_head_async;
using http1_websocket_test::run_socket;
using http1_websocket_test::send_all;

struct tunnel_obs final {
    std::mutex mutex_;
    std::string bytes_{};
    std::atomic<bool> finish_first_{}, ended_{}, stable_{true};
};

class http1_tunnel_routes final {
public:
    static void routes(ruvia::routes& r) {
        r.connect("http1-target.test:443", &http1_tunnel_routes::tunnel);
        r.get("/http1-early-hints", &http1_tunnel_routes::hints);
        r.get("/http1-cold-hints", &http1_tunnel_routes::cold_hints);
    }

private:
    ruvia::task<void> tunnel(ruvia::upgraded_context& c, ruvia::http_tunnel& t) {
        auto& o = *c.state().get<tunnel_obs*>();
        if (o.finish_first_) {
            ruvia::http_client_test::check_client(co_await t.finish());
        }
        std::optional<std::string> retained;
        while (auto b = ruvia::http_client_test::unwrap_client(co_await t.read())) {
            {
                std::lock_guard lock(o.mutex_);
                o.bytes_.append(reinterpret_cast<const char*>(b->data()), b->size());
            }
            if (!retained) {
                retained.emplace(reinterpret_cast<const char*>(b->data()), b->size());
            }
            if (!o.finish_first_) {
                ruvia::http_client_test::check_client(co_await t.write(*b));
            }
            o.stable_ = o.stable_ && retained->find_first_not_of('t') == std::string_view::npos;
        }
        o.ended_ = true;
        ruvia::http_client_test::check_client(co_await t.finish());
    }
    ruvia::task<ruvia::http_response> hints(ruvia::buffered_context& c) {
        std::string link("</asset>; rel=preload");
        const std::array links{ruvia::http_header_view{"link", link}};
        auto first = c.transport().inform(ruvia::http_interim_response_head(ruvia::http_status::early_hints, links));
        auto second = c.transport().inform(ruvia::http_interim_response_head(ruvia::http_status::processing));
        link.assign("changed");
        if (c.request().protocol_version() == ruvia::http_protocol_version::http11) {
            ruvia::task_group out(c.worker());
            out.spawn(std::move(first));
            bool rejected = false;
            try {
                co_await c.transport().inform(ruvia::http_interim_response_head(ruvia::http_status::processing));
            } catch (const std::logic_error&) {
                rejected = true;
            }
            co_await out.join();
            if (!rejected) {
                throw std::logic_error("concurrent inform accepted");
            }
        } else {
            co_await std::move(first);
        }
        co_await std::move(second);
        co_return ruvia::response::text("final");
    }
    ruvia::task<void> cold_hints(ruvia::stream_context& c) {
        auto cold = c.transport().inform(ruvia::http_interim_response_head(ruvia::http_status::early_hints));
        (void)c.transport().inform(ruvia::http_interim_response_head(ruvia::http_status::processing));
        auto writer = co_await c.response().stream().commit();
        if (!writer) {
            co_return;
        }
        co_await writer->write("cold-final");
        bool rej = false;
        try {
            co_await std::move(cold);
        } catch (const std::logic_error&) {
            rej = true;
        }
        if (!rej) {
            throw std::logic_error("late inform accepted");
        }
    }
};

TEST(Ruvia, http1_connect_duplex_and_interim_responses) {
    tunnel_obs obs;
    ruvia::test::standalone_server_runner server([&obs](ruvia::router& router) {
        router.use(ruvia::test::provide_state{&obs});
        router.controller<http1_tunnel_routes>();
    });
    const std::string initial(5007, 't'), additional(100003, 't');
    for (const bool finish_first : {false, true}) {
        {
            std::lock_guard lock(obs.mutex_);
            obs.bytes_.clear();
        }
        obs.finish_first_ = finish_first;
        obs.ended_ = false;
        obs.stable_ = true;
        run_socket(server, [&](asio::io_context&, asio::ip::tcp::socket& c) -> ruvia::task<void> {
            co_await send_all(c, "CONNECT HTTP1-TARGET.TEST:0443 HTTP/1.1\r\nHost: HTTP1-TARGET.TEST:0443\r\n\r\n" + initial);
            const auto head = co_await read_head_async(c);
            EXPECT_TRUE(head.starts_with("HTTP/1.1 200 ") && head.find("Content-Length:") == std::string::npos && head.find("Transfer-Encoding:") == std::string::npos);
            if (!finish_first) {
                co_await send_all(c, additional);
                c.shutdown(asio::ip::tcp::socket::shutdown_send);
            }
            std::array<char, 4096> in{};
            std::string echoed;
            for (;;) {
                const auto r = co_await ruvia::async_asio<std::size_t>([&](auto h) {
                    c.async_read_some(asio::buffer(in), std::move(h));
                });
                if (r.code() == asio::error::eof) {
                    break;
                }
                if (r.code()) {
                    throw std::system_error(r.code());
                }
                echoed.append(in.data(), r.value());
            }
            EXPECT_EQ(echoed, finish_first ? std::string{} : initial + additional);
            if (finish_first) {
                co_await send_all(c, additional);
                c.shutdown(asio::ip::tcp::socket::shutdown_send);
            }
        });
        std::lock_guard lock(obs.mutex_);
        EXPECT_TRUE(obs.ended_ && obs.stable_ && obs.bytes_ == initial + additional);
    }

    decltype(auto) io = ruvia::test::new_test_io_context();
    const auto h11 = ruvia::test::exchange(io, server.endpoint(), "GET /http1-early-hints HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    EXPECT_TRUE(h11.starts_with("HTTP/1.1 103 ") && h11.find("link: </asset>; rel=preload\r\n") != std::string::npos && h11.find("\r\n\r\nHTTP/1.1 102 ") != std::string::npos && h11.find("\r\n\r\nHTTP/1.1 200 ") != std::string::npos && h11.ends_with("final"));
    const auto h10 = ruvia::test::exchange(io, server.endpoint(), "GET /http1-early-hints HTTP/1.0\r\nHost: localhost\r\n\r\n");
    EXPECT_TRUE(h10.find(" 103 ") == std::string::npos && h10.find(" 102 ") == std::string::npos && h10.ends_with("final"));
    const auto cold = ruvia::test::exchange(io, server.endpoint(), "GET /http1-cold-hints HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    EXPECT_TRUE(cold.starts_with("HTTP/1.1 200 ") && cold.find(" 103 ") == std::string::npos && cold.find("cold-final") != std::string::npos);
    server.finish();
}

}  // namespace http1_connect_websocket_tests
