#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <asio/buffer.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/read.hpp>
#include <asio/read_until.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>

#include "http_client_result.h"
#include "http_server_fixture.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/context.h"
#include "ruvia/http_client.h"
#include "ruvia/http_content_codec.h"
#include "ruvia/http_server.h"
#include "ruvia/request_stream.h"
#include "ruvia/router.h"
#include "ruvia/routes.h"
#include "ruvia/server_observation.h"
#include "ruvia/streaming.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"
#include "transport/inbound_buffer.h"
#include "worker_task_fixture.h"
#if defined(RUVIA_ENABLE_HTTP2)
#include "ruvia/http2_frame.h"
#include "support/http2_hpack_fixture.h"
#endif

namespace inbound_memory_tests {
using namespace std::chrono_literals;

constexpr auto scan_interval = 10ms;
constexpr std::size_t connection_budget = 12 * 1024, worker_budget = 21000;
constexpr auto no_overload = (std::numeric_limits<std::uint64_t>::max)();

std::atomic<std::uint64_t> overload_duration{no_overload};
std::atomic<std::size_t> held_first_bytes{0};
std::atomic<bool> held_release{false}, held_intact{false};
#if defined(RUVIA_ENABLE_HTTP2)
std::atomic<bool> release_tunnel_read{false};
#endif

ruvia::server_config inbound_cfg() {
    return {.connection_scan_interval_ = scan_interval, .max_inbound_buffer_bytes_per_worker_ = worker_budget, .max_inbound_buffer_bytes_per_connection_ = connection_budget};
}

class inbound_memory_routes final {
public:
    ruvia::task<ruvia::http_response> buffered_body(ruvia::buffered_context& c) {
        co_return ruvia::response::text(std::to_string((co_await c.body().read_text()).size()));
    }
    ruvia::task<ruvia::http_response> stream_body(ruvia::buffered_context& c) {
        std::size_t n = 0;
        while (const auto chunk = co_await c.body().stream().read()) {
            n += chunk->size();
        }
        co_return ruvia::response::text(std::to_string(n));
    }
    ruvia::task<ruvia::http_response> held_view_body(ruvia::buffered_context& c) {
        auto& r = c.body().stream();
        const auto first = co_await r.read();
        const std::string_view v(reinterpret_cast<const char*>(first->data()), first->size());
        const std::string copy(v);
        held_first_bytes = v.size();
        for (const auto d = std::chrono::steady_clock::now() + 5s; !held_release.load();) {
            if (std::chrono::steady_clock::now() >= d) {
                throw std::runtime_error("held view timeout");
            }
            if (co_await ruvia::sleep_for(c.worker(), 1ms, c.stop_token()) != ruvia::sleep_status::elapsed) {
                throw std::runtime_error("held view timeout");
            }
        }
        held_intact = v == copy;
        (void)co_await r.read();
        co_return ruvia::response::text("unreachable");
    }
    ruvia::task<void> hold_head(ruvia::stream_context& c) {
        if (auto writer = co_await c.response().stream().commit()) {
            co_await writer->write("holding");
            (void)co_await ruvia::sleep_for(c.worker(), 5s, c.stop_token());
        }
    }
    ruvia::task<void> stream_response(ruvia::stream_context& c) {
        if (auto writer = co_await c.response().stream().commit()) {
            co_await writer->write("first-stream-chunk");
            (void)co_await ruvia::sleep_for(c.worker(), 1s, c.stop_token());
            co_await writer->write("last-stream-chunk");
        }
    }
    ruvia::task<void> tunnel(ruvia::upgraded_context&, ruvia::http_tunnel& t) {
        bool limited = false;
        for (;;) {
            std::optional<std::span<const std::byte>> chunk;
            try {
                chunk = ruvia::http_client_test::unwrap_client(co_await t.read());
            } catch (const std::bad_alloc&) {
                limited = true;
            }
            if (!chunk) {
                break;
            }
            const std::string exp(reinterpret_cast<const char*>(chunk->data()), chunk->size());
            ruvia::http_client_test::check_client(co_await t.write("ok\n"));
            if (std::string_view(reinterpret_cast<const char*>(chunk->data()), chunk->size()) != exp) {
                throw std::runtime_error("tunnel read view mutated");
            }
        }
        ruvia::http_client_test::check_client(co_await t.write(limited ? "limited\n" : "end\n"));
    }
#if defined(RUVIA_ENABLE_HTTP2)
    ruvia::task<void> gated_echo_tunnel(ruvia::upgraded_context& c, ruvia::http_tunnel& s) {
        while (!release_tunnel_read.load()) {
            if (co_await ruvia::sleep_for(c.worker(), 1ms, c.stop_token()) != ruvia::sleep_status::elapsed) {
                co_return;
            }
        }
        while (const auto chunk = ruvia::http_client_test::unwrap_client(co_await s.read())) {
            ruvia::http_client_test::check_client(co_await s.write(*chunk));
        }
        ruvia::http_client_test::check_client(co_await s.finish());
    }
#endif
};

ruvia::test::standalone_server_runner make_inbound_server(ruvia::server_config cfg = inbound_cfg()) {
    return ruvia::test::standalone_server_runner([](ruvia::router& router) {
        struct local_inbound_buffered_controller final {
            static void routes(ruvia::routes& r) {
                r.post("/inbound-buffered", &inbound_memory_routes::buffered_body);
                r.post("/inbound-stream", &inbound_memory_routes::stream_body);
                r.post("/inbound-held-view", &inbound_memory_routes::held_view_body);
                r.connect("inbound-tunnel.test:443", &inbound_memory_routes::tunnel);
#if defined(RUVIA_ENABLE_HTTP2)
                r.connect("inbound-budget.test:443", &inbound_memory_routes::gated_echo_tunnel);
#endif
                r.post("/inbound-bounded", &inbound_memory_routes::buffered_body, ruvia::body_limit{16});
                r.get("/inbound-hold", &inbound_memory_routes::hold_head);
                r.get("/inbound-stream-response", &inbound_memory_routes::stream_response);
            }
        };
        router.controller<local_inbound_buffered_controller>();
    }, {.server_ = std::move(cfg), .callbacks_ = {.access_ = [](const ruvia::access_log_record& rec) noexcept {
        if (rec.protocol_version() == ruvia::http_protocol_version::http11 && rec.status() == ruvia::http_status::service_unavailable) {
            overload_duration.store(rec.duration_micros());
        }
    }}});
}

class test_client final {
public:
    test_client(asio::io_context& io, const asio::ip::tcp::endpoint& ep) :
        io_(io),
        sock_(io) {
        sock_.connect(ep);
    }
    void send(std::string_view b) {
        asio::write(sock_, asio::buffer(b));
    }
    void finish_sending() {
        sock_.shutdown(asio::ip::tcp::socket::shutdown_send);
    }
    std::optional<std::string> read_until(std::string_view d) {
        std::optional<std::size_t> n;
        asio::async_read_until(sock_, asio::dynamic_buffer(in_), d, [&](const std::error_code& ec, std::size_t sz) {
            if (!ec) {
                n = sz;
            }
        });
        run();
        if (!n) {
            return std::nullopt;
        }
        std::string res(in_, 0, *n);
        in_.erase(0, *n);
        return res;
    }
    std::string read_to_end() {
        asio::async_read(sock_, asio::dynamic_buffer(in_), [](const std::error_code&, std::size_t) {});
        run();
        return std::exchange(in_, {});
    }
    void close() {
        std::error_code ec;
        sock_.close(ec);
    }

private:
    void run() {
        io_.restart();
        io_.run_for(5s);
        if (!io_.stopped()) {
            std::error_code ec;
            sock_.cancel(ec);
            io_.restart();
            io_.run();
        }
    }
    asio::io_context& io_;
    asio::ip::tcp::socket sock_;
    std::string in_{};
};

constexpr std::string_view small_req = "POST /inbound-buffered HTTP/1.1\r\nHost: localhost\r\nContent-Length: 1\r\nConnection: close\r\n\r\nx";

bool open_tunnel(test_client& c) {
    c.send("CONNECT inbound-tunnel.test:443 HTTP/1.1\r\nHost: inbound-tunnel.test:443\r\n\r\n");
    const auto h = c.read_until("\r\n\r\n");
    return h && h->starts_with("HTTP/1.1 200 ");
}

TEST(Ruvia, inbound_buffer_budget_and_http1_head_pipeline_body_tunnel_limits) {
    // 1. Account unit contract.
    {
        ruvia::inbound_buffer_budget shared(1024);
        ruvia::inbound_buffer_account a(shared, 600), b(shared, 600);
        auto ra = a.reserve(400), rb = b.reserve(500);
        EXPECT_TRUE(shared.used() == 900U && a.available() == 124U && b.available() == 100U);
        EXPECT_THROW(ra.resize_to(550), ruvia::inbound_buffer_limit_error);
        rb.shrink_to(200);
        ra.resize_to(550);
        auto moved = std::move(ra);
        EXPECT_EQ(ra.bytes(), 0U);
        moved.release();
        rb.clear();
        EXPECT_EQ(shared.used(), 0U);
    }

    decltype(auto) io = ruvia::test::new_test_io_context();
    auto server = make_inbound_server();
    // 2. 413 / 417 error text + connection head 503 + worker shared head 503 & access log duration + recovery.
    {
        test_client c1(io, server.endpoint()), c2(io, server.endpoint()), c3(io, server.endpoint());
        c1.send("POST /inbound-bounded HTTP/1.1\r\nHost: localhost\r\nContent-Length: 64\r\nConnection: close\r\n\r\n");
        const auto r1 = c1.read_to_end();
        EXPECT_TRUE(r1.starts_with("HTTP/1.1 413 ") && r1.find(R"("code":"request_body_too_large")") != std::string::npos);
        c2.send("POST /inbound-buffered HTTP/1.1\r\nHost: localhost\r\nExpect: unknown-ext\r\nContent-Length: 4\r\nConnection: close\r\n\r\n");
        const auto r2 = c2.read_to_end();
        EXPECT_TRUE(r2.starts_with("HTTP/1.1 417 ") && r2.find(R"("code":"unsupported_expectation")") != std::string::npos);
        c3.send("POST /inbound-buffered HTTP/1.1\r\nHost: localhost\r\nContent-Length: 1\r\nConnection: close\r\nX-Example: " + std::string(9000, 'x') + "\r\n\r\nx");
        const auto r3 = c3.read_to_end();
        EXPECT_TRUE(r3.starts_with("HTTP/1.1 503 ") && r3.find("inbound_buffer_limit") != std::string::npos);
    }
    {
        std::array<std::optional<test_client>, 5> holding;
        for (auto& h : holding) {
            h.emplace(io, server.endpoint());
            h->send("GET /inbound-hold HTTP/1.1\r\nHost: localhost\r\n\r\n");
            ASSERT_TRUE(h->read_until("holding\r\n"));
        }
        overload_duration.store(no_overload);
        test_client sixth(io, server.endpoint());
        const auto t0 = std::chrono::steady_clock::now();
        sixth.send(small_req);
        const auto rej = sixth.read_to_end();
        ruvia::test::wait_until([] {
            return overload_duration.load() != no_overload;
        }, 5s);
        EXPECT_TRUE(rej.starts_with("HTTP/1.1 503 ") && overload_duration.load() <= static_cast<std::uint64_t>(std::chrono::ceil<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count()));
        holding.front()->finish_sending();
        (void)holding.front()->read_to_end();
        test_client next(io, server.endpoint());
        next.send(small_req);
        EXPECT_TRUE(next.read_to_end().ends_with("\r\n\r\n1"));
        for (auto& h : holding) {
            h->close();
        }
    }
    // 3. Pipeline handover (preread + monitored) + lookahead budget truncation + chunked/stream 503 + tunnel budgets.
    {
        test_client c(io, server.endpoint());
        c.send("GET /inbound-stream-response HTTP/1.1\r\nHost: localhost\r\nX-Padding: " + std::string(620, 'p') + "\r\n\r\nPOST /inbound-buffered HTTP/1.1\r\nHost: localhost\r\nContent-Length: 1\r\nConnection: close\r\nX-Padding: " + std::string(1500, 'q'));
        ASSERT_TRUE(c.read_until("first-stream-chunk\r\n"));
        c.send(std::string(1000, 'r') + "\r\n\r\nx");
        c.finish_sending();
        const auto r = c.read_to_end();
        EXPECT_TRUE(r.find("last-stream-chunk\r\n") != std::string::npos && r.ends_with("\r\n\r\n1"));
    }
    {
        test_client c(io, server.endpoint());
        c.send("GET /inbound-stream-response HTTP/1.1\r\nHost: localhost\r\nX-Large: " + std::string(4500, 'x') + "\r\n\r\n");
        ASSERT_TRUE(c.read_until("first-stream-chunk\r\n"));
        c.send("POST /inbound-buffered HTTP/1.1\r\nHost: localhost\r\nContent-Length: 1\r\nConnection: close\r\nX-Pad: " + std::string(4200, 'y') + "\r\n\r\nx");
        const auto trunc = c.read_to_end();
        EXPECT_TRUE(trunc.find("last-stream-chunk\r\n") == std::string::npos && trunc.find("HTTP/1.1 503 ") == std::string::npos);
    }
    {
        test_client c1(io, server.endpoint()), c2(io, server.endpoint()), c3(io, server.endpoint());
        c1.send("POST /inbound-buffered HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n2000\r\n" + std::string(8192, 'c') + "\r\n0\r\n\r\n");
        EXPECT_TRUE(c1.read_to_end().starts_with("HTTP/1.1 503 "));
        c2.send("POST /inbound-stream HTTP/1.1\r\nHost: localhost\r\nContent-Length: 16\r\nConnection: close\r\n\r\n0123456789abcdef");
        EXPECT_TRUE(c2.read_to_end().ends_with("\r\n\r\n16"));
        c3.send("POST /inbound-stream HTTP/1.1\r\nHost: localhost\r\nX-Pad: " + std::string(4500, 'p') + "\r\nContent-Length: 20000\r\nConnection: close\r\n\r\n" + std::string(20000, 'b'));
        EXPECT_TRUE(c3.read_to_end().starts_with("HTTP/1.1 503 "));
    }
    {
        test_client t1(io, server.endpoint()), t2(io, server.endpoint()), t3(io, server.endpoint());
        EXPECT_TRUE(open_tunnel(t1));
        t1.send(std::string(20000, 't'));
        t1.finish_sending();
        const auto out = t1.read_to_end();
        EXPECT_TRUE(out.starts_with("ok\n") && out.ends_with("end\n"));
        t1.close();

        test_client a(io, server.endpoint()), b(io, server.endpoint());
        for (auto* t : {&a, &b}) {
            EXPECT_TRUE(open_tunnel(*t));
            t->send("a");
            EXPECT_EQ(t->read_until("\n"), std::optional<std::string>("ok\n"));
        }
        EXPECT_TRUE(open_tunnel(t3));
        EXPECT_EQ(t3.read_to_end(), "limited\n");
        t3.close();
        for (auto* t : {&a, &b}) {
            t->finish_sending();
            EXPECT_EQ(t->read_to_end(), "end\n");
            t->close();
        }
    }
    server.finish();
}

TEST(Ruvia, http1_offloaded_decoding_and_proxy_adopted_prefix_budgets) {
    const std::string fits_inflated(72 * 1024, 'a');
    const auto fits_gz = ruvia::encode_http_content(ruvia::http_content_coding::gzip, fits_inflated);
    ASSERT_TRUE(fits_gz);
    auto named = *fits_gz;
    named[3] |= 0x08;
    named.insert(10, std::string(256 * 1024, 'n') + '\0');
    const auto stacked = ruvia::encode_http_content(ruvia::http_content_coding::gzip, named);
    const auto bomb_gz = ruvia::encode_http_content(ruvia::http_content_coding::gzip, std::string(256 * 1024, 'z'));
    ASSERT_TRUE(stacked && bomb_gz && bomb_gz->size() < 4096U);

    ruvia::blocking_pool pool({.thread_count_ = 1, .queue_capacity_ = 8});
    ruvia::test::run_on_loop([&](asio::io_context& io, const ruvia::worker_ref& loop, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        ruvia::test::tcp_port_reservation port(io);
        ruvia::router routes(worker);
        struct inbound_buffered_controller final {
            static void routes(ruvia::routes& r) {
                r.post("/inbound-buffered", [](ruvia::buffered_context& c) -> ruvia::task<ruvia::http_response> {
                    co_return ruvia::response::text(std::to_string((co_await c.body().read_text()).size()));
                });
            }
        };
        routes.controller<inbound_buffered_controller>();
        routes.freeze();
        ruvia::http_server server(loop, {.request_stream_ = [&routes](ruvia::request_stream& s) {
            return routes.dispatch(s);
        }},
            {.max_buffered_body_bytes_ = 512 * 1024, .max_inbound_buffer_bytes_per_worker_ = 512 * 1024, .max_inbound_buffer_bytes_per_connection_ = 224 * 1024});
        server.append_listener({.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = port.endpoint().port(), .dispatch_ = ruvia::http_dispatch::request_stream}});
        const std::string url = "http://127.0.0.1:" + std::to_string(port.endpoint().port());
        ruvia::http_client client(loop, {.base_url_ = url, .versions_ = {.http2_ = false}});
        co_await server.start();
        for (const auto& [coding, payload] : std::array<std::pair<std::string_view, std::string_view>, 2>{{{"gzip", *fits_gz}, {"gzip, gzip", *stacked}}}) {
            auto ok = ruvia::http_client_test::unwrap_client(co_await client.executor().post("/inbound-buffered").set_header("Content-Encoding", coding).body(payload).send());
            const auto b = ruvia::http_client_test::unwrap_client(co_await ok.bytes());
            EXPECT_TRUE(ok.status() == ruvia::http_status::ok && b.text() == std::to_string(fits_inflated.size()));
        }
        auto bomb = ruvia::http_client_test::unwrap_client(co_await client.executor().post("/inbound-buffered").set_header("Content-Encoding", "gzip").body(*bomb_gz).send());
        const auto bb = ruvia::http_client_test::unwrap_client(co_await bomb.bytes());
        EXPECT_TRUE(bomb.status() == ruvia::http_status::service_unavailable && bb.text().find("inbound_buffer_limit") != std::string_view::npos);
        co_await client.shutdown();
        co_await server.shutdown();
    }, {.blocking_pool_ = &pool});
    pool.request_stop();
    pool.join();

    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::test::tcp_port_reservation pport(io);
    const auto pep = pport.endpoint();
    ruvia::test::standalone_server_runner pserver([](ruvia::router& router) {
        struct route_controller final {
            static void routes(ruvia::routes& r) {
                r.get("/", [](ruvia::buffered_context&) -> ruvia::task<ruvia::http_response> {
                    co_return ruvia::response::text("ok");
                });
            }
        };
        router.controller<route_controller>();
    }, {.server_ = {.connection_scan_interval_ = scan_interval, .max_inbound_buffer_bytes_per_worker_ = 10240, .max_inbound_buffer_bytes_per_connection_ = 6144}, .listener_ = ruvia::listen_config{.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = pep.port(), .proxy_protocol_ = true}}});
    const std::string hdr = "PROXY TCP4 203.0.113.10 127.0.0.1 4567 " + std::to_string(pep.port()) + "\r\n";
    {
        test_client ab(io, pep);
        ab.send(hdr + "GET / HTTP/1.1\r\nHost: localhost\r\nX-Pad: " + std::string(4000, 'a'));
        ab.finish_sending();
        (void)ab.read_to_end();
    }
    {
        test_client over(io, pep);
        over.send(hdr + "GET / HTTP/1.1\r\nHost: localhost\r\nX-Part1: " + std::string(4200, 'b'));
        std::this_thread::sleep_for(15ms);
        over.send(std::string(2600, 'c') + "\r\n\r\n");
        EXPECT_TRUE(over.read_to_end().starts_with("HTTP/1.1 503 "));
    }
    {
        test_client clean(io, pep);
        clean.send(hdr + "GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\nX-Part1: " + std::string(3500, 'd') + "\r\n\r\n");
        EXPECT_TRUE(clean.read_to_end().ends_with("\r\n\r\nok"));
    }
    pserver.finish();
}

#if defined(RUVIA_ENABLE_HTTP2)
TEST(Ruvia, http2_inbound_budgets_tunnel_transfer_body_503_and_held_view) {
    const auto h2_connect = [](asio::ip::tcp::socket& sock, const asio::ip::tcp::endpoint& ep, auto deadline) {
        sock.connect(ep);
        std::string w(ruvia::http2_client_preface);
        ruvia::test::append_frame(w, ruvia::http2_frame_type::settings, 0, 0, {});
        asio::write(sock, asio::buffer(w));
        while (true) {
            const auto f = ruvia::test::read_frame(sock, deadline);
            if (f.header_.type_ == static_cast<unsigned>(ruvia::http2_frame_type::settings) && (f.header_.flags_ & 1U) == 0) {
                break;
            }
        }
        w.clear();
        ruvia::test::append_frame(w, ruvia::http2_frame_type::settings, 1, 0, {});
        asio::write(sock, asio::buffer(w));
    };
    const auto wait_ping = [](asio::ip::tcp::socket& sock, auto deadline) {
        for (;;) {
            const auto f = ruvia::test::read_frame(sock, deadline);
            ASSERT_NE(f.header_.type_, static_cast<unsigned>(ruvia::http2_frame_type::rst_stream));
            if (f.header_.type_ == static_cast<unsigned>(ruvia::http2_frame_type::ping) && (f.header_.flags_ & 1U) != 0) {
                return;
            }
        }
    };

    // 1. H2 tunnel read transfers queued input budget.
    {
        release_tunnel_read = false;
        auto cfg = inbound_cfg();
        constexpr std::size_t psz = 4 * 1024;
        cfg.max_inbound_buffer_bytes_per_connection_ = 2 * psz;
        auto server = make_inbound_server(cfg);
        decltype(auto) io = ruvia::test::new_test_io_context();
        asio::ip::tcp::socket sock(io);
        const auto dl = std::chrono::steady_clock::now() + 5s;
        h2_connect(sock, server.endpoint(), dl);
        std::string blk, wire;
        ruvia::test::hpack_encoder::encode_header(blk, ":method", "CONNECT");
        ruvia::test::hpack_encoder::encode_header(blk, ":authority", "inbound-budget.test:443");
        ruvia::test::append_frame(wire, ruvia::http2_frame_type::headers, 4, 1, blk);
        asio::write(sock, asio::buffer(wire));
        while (ruvia::test::read_frame(sock, dl).header_.stream_id_ != 1) {
        }
        const std::string payload(psz, 't');
        wire.clear();
        ruvia::test::append_frame(wire, ruvia::http2_frame_type::data, 1, 1, payload);
        ruvia::test::append_frame(wire, ruvia::http2_frame_type::ping, 0, 0, "budgeted");
        asio::write(sock, asio::buffer(wire));
        wait_ping(sock, dl);
        release_tunnel_read = true;
        std::string echoed;
        for (;;) {
            const auto f = ruvia::test::read_frame(sock, dl);
            if (f.header_.stream_id_ != 1 || f.header_.type_ == static_cast<unsigned>(ruvia::http2_frame_type::window_update)) {
                continue;
            }
            echoed.append(f.payload_);
            if ((f.header_.flags_ & 1U) != 0) {
                break;
            }
        }
        EXPECT_EQ(echoed, payload);
        std::error_code ignored;
        sock.close(ignored);
        server.finish();
    }

    // 2. H2 buffered/stream 503 + held-view survival on budget exhaustion.
    auto server = make_inbound_server();
    ruvia::test::run_on_loop([&](const ruvia::worker_ref& loop) -> ruvia::task<void> {
        const std::string url = "http://127.0.0.1:" + std::to_string(server.endpoint().port());
        ruvia::http_client client(loop, {.base_url_ = url, .versions_ = {.http1_ = false, .http2_ = true}});
        const std::string payload(16000, 'h');
        for (const std::string_view p : {"/inbound-buffered", "/inbound-stream"}) {
            auto r = ruvia::http_client_test::unwrap_client(co_await client.executor().post(p).body(payload).send());
            const auto b = ruvia::http_client_test::unwrap_client(co_await r.bytes());
            EXPECT_TRUE(r.status() == ruvia::http_status::service_unavailable && b.text().find("inbound_buffer_limit") != std::string_view::npos);
        }
        co_await client.shutdown();
    });
    {
        held_first_bytes = 0;
        held_release = held_intact = false;
        struct guard final {
            ~guard() {
                held_release = true;
            }
        } rel;
        decltype(auto) io = ruvia::test::new_test_io_context();
        asio::ip::tcp::socket sock(io);
        const auto dl = std::chrono::steady_clock::now() + 5s;
        h2_connect(sock, server.endpoint(), dl);
        std::string blk, wire;
        for (const auto& [k, v] : std::array<std::pair<std::string_view, std::string_view>, 4>{{{":method", "POST"}, {":scheme", "http"}, {":authority", "localhost"}, {":path", "/inbound-held-view"}}}) {
            ruvia::test::hpack_encoder::encode_header(blk, k, v);
        }
        ruvia::test::append_frame(wire, ruvia::http2_frame_type::headers, 4, 1, blk);
        ruvia::test::append_frame(wire, ruvia::http2_frame_type::data, 0, 1, std::string(512, 'v'));
        asio::write(sock, asio::buffer(wire));
        ruvia::test::wait_until([] {
            return held_first_bytes.load() != 0;
        }, 5s);
        wire.clear();
        const std::string rest(4096, 'r');
        for (unsigned i = 0; i != 4; ++i) {
            ruvia::test::append_frame(wire, ruvia::http2_frame_type::data, i == 3 ? 1 : 0, 1, rest);
        }
        ruvia::test::append_frame(wire, ruvia::http2_frame_type::ping, 0, 0, "heldview");
        asio::write(sock, asio::buffer(wire));
        wait_ping(sock, dl);
        held_release = true;
        blk.clear();
        for (bool done = false; !done;) {
            const auto f = ruvia::test::read_frame(sock, dl);
            if (f.header_.stream_id_ == 1 && f.header_.type_ == static_cast<unsigned>(ruvia::http2_frame_type::headers)) {
                blk.append(f.payload_);
                done = (f.header_.flags_ & 4U) != 0;
            }
        }
        std::string status;
        ruvia::test::hpack_decoder dec;
        (void)dec.decode(blk, [&](std::string_view n, std::string_view v) {
            status = n == ":status" ? std::string(v) : status;
            return true;
        });
        EXPECT_TRUE(status == "503" && held_intact.load());
        std::error_code ignored;
        sock.close(ignored);
    }
    server.finish();
}
#endif

}  // namespace inbound_memory_tests
