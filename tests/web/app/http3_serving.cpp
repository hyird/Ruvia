#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <memory>
#include <new>
#include <optional>
#include <semaphore>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/ssl.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>
#include <ngtcp2/ngtcp2.h>
#include <openssl/ssl.h>

#include "http3_test_client.h"
#include "http_client_result.h"
#include "http_server_fixture.h"
#include "ruvia/app.h"
#include "ruvia/async_event.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/context.h"
#include "ruvia/http_client.h"
#include "ruvia/http_connect_udp.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_response.h"
#include "ruvia/http_tunnel.h"
#include "ruvia/middleware.h"
#include "ruvia/request_stream.h"
#include "ruvia/routes.h"
#include "ruvia/stop_token.h"
#include "ruvia/streaming.h"
#include "ruvia/task_group.h"
#include "ruvia/websocket.h"
#include "ruvia/worker_pool.h"
#include "ruvia/worker_signal.h"
#include "ruvia/worker_timer.h"
#include "web/client/client_operations_fixture.h"
#include "worker_task_fixture.h"

namespace http3_serving_test {
using namespace std::chrono_literals;
using ruvia::http_client_test::check_client;
using ruvia::http_client_test::unwrap_client;

constexpr auto client_timeout = 5s;
constexpr std::size_t echo_bytes = 1536 * 1024;
constexpr std::size_t file_bytes = 300 * 1024;
constexpr int stream_chunks = 6;
constexpr std::size_t refused_connect_budget = 64 * 1024;
constexpr std::size_t refused_connect_bytes = 4 * refused_connect_budget;
constexpr std::string_view refused_connect_authority = "refused-tunnel.test:443";

std::atomic<bool> slow_entered{false};
std::atomic<bool> release_refused_connect{false};
std::filesystem::path served_file_path{};

struct refused_connect_hold final {
    static constexpr bool ruvia_runs_on_unmatched_requests = true;
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next) {
        if (c.request().known_method() == ruvia::http_known_method::connect && c.request().authority() == refused_connect_authority) {
            for (const auto deadline = std::chrono::steady_clock::now() + client_timeout; !release_refused_connect.load();) {
                if (std::chrono::steady_clock::now() >= deadline || co_await ruvia::sleep_for(c.worker(), 1ms, c.stop_token()) != ruvia::sleep_status::elapsed) {
                    throw std::runtime_error("refused CONNECT handler not released");
                }
            }
        }
        co_await next();
    }
};

[[nodiscard]] std::span<const std::byte> byte_view(std::string_view v) {
    return std::as_bytes(std::span(v.data(), v.size()));
}

[[nodiscard]] std::string udp_capsule(std::string_view payload) {
    std::array<std::byte, 16> prefix{};
    const auto n = ruvia::encode_http_capsule_header(prefix, ruvia::http_datagram_capsule_type, payload.size() + 1);
    if (!n) {
        throw std::runtime_error("UDP capsule header encoding failed: " + testing::PrintToString(n.error()));
    }
    std::string out(reinterpret_cast<const char*>(prefix.data()), *n);
    return out.append(1, '\0').append(payload);
}

[[nodiscard]] std::string masked_frame(unsigned char op, std::string_view payload) {
    std::string f{static_cast<char>(0x80U | op), static_cast<char>(0x80U | payload.size()), 1, 2, 3, 4};
    for (std::size_t i = 0; i < payload.size(); ++i) {
        f.push_back(static_cast<char>(payload[i] ^ f[2 + (i % 4)]));
    }
    return f;
}

[[nodiscard]] std::string read_tunnel_bytes(ruvia::test::http3_test_client& client, ruvia::http_stream_id s, std::size_t size) {
    std::string out;
    while (out.size() < size) {
        auto c = client.read_body_chunk(s, client_timeout);
        if (!c) {
            throw std::runtime_error("tunnel ended before echo");
        }
        out.append(*c);
    }
    return out;
}

ruvia::task<std::string> read_text(ruvia::http_client_response& resp) {
    auto bytes = unwrap_client(co_await resp.bytes());
    co_return std::string(bytes.text());
}

ruvia::task<std::string> get_text(ruvia::http_executor client, std::string_view path) {
    auto resp = unwrap_client(co_await client.get(path).send());
    EXPECT_TRUE(resp.ok());
    co_return co_await read_text(resp);
}

[[nodiscard]] std::string file_content() {
    std::string content(file_bytes, '\0');
    for (std::size_t i = 0; i < content.size(); ++i) {
        content[i] = static_cast<char>('a' + i % 26);
    }
    return content;
}

[[nodiscard]] std::string expected_stream_text() {
    std::string out;
    for (int i = 0; i < stream_chunks; ++i) {
        out += "chunk-" + std::to_string(i) + ";";
    }
    return out;
}

class http3_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.get("/hello", &http3_controller::hello);
        r.post("/echo", &http3_controller::echo);
        r.get("/stream", &http3_controller::stream);
        r.post("/upload-trailer", &http3_controller::upload_trailer);
        r.get("/events", &http3_controller::events);
        r.get("/push-and-origin", &http3_controller::push_and_origin);
        r.get("/file", &http3_controller::file);
        r.get("/worker", &http3_controller::worker);
        r.get("/slow", &http3_controller::slow);
        r.connect("echo.test:443", &http3_controller::tcp_tunnel);
        r.connect("abort.test:443", &http3_controller::abort_tunnel);
        r.connect_protocol("connect-udp", "/.well-known/masque/udp/echo.test/53/", &http3_controller::udp_tunnel);
        r.websocket("/websocket", &http3_controller::websocket, ruvia::websocket_route_config{.deflate_ = {.enabled_ = true}});
    }

private:
    ruvia::task<ruvia::http_response> hello(ruvia::buffered_context&) {
        co_return ruvia::response::text("hello over http/3");
    }
    ruvia::task<ruvia::http_response> echo(ruvia::buffered_context& c) {
        co_return ruvia::response::text(std::string(co_await c.body().read_text()));
    }
    ruvia::task<void> stream(ruvia::stream_context& c) {
        auto w = co_await c.response().stream_text().commit();
        if (!w) {
            co_return;
        }
        for (int i = 0; i < stream_chunks; ++i) {
            co_await w->write("chunk-" + std::to_string(i) + ";");
            (void)co_await w->sleep(2ms);
        }
        co_await std::move(*w).finish();
    }
    ruvia::task<void> upload_trailer(ruvia::stream_context& c) {
        const std::array<ruvia::http_header_view, 1> hints{{{"link", "</app.css>; rel=preload"}}};
        co_await c.transport().inform(ruvia::http_interim_response_head(ruvia::http_status::early_hints, hints));
        std::size_t bytes = 0;
        while (auto chunk = co_await c.body().stream().read()) {
            bytes += chunk->size();
        }
        const auto checksum = c.body().trailer("x-upload-checksum").value_or("missing");
        const std::array th{ruvia::http_header_view{"Trailer", "x-response-trailer"}};
        auto out = co_await c.response().stream_text({.headers_ = th}).commit();
        if (!out) {
            co_return;
        }
        co_await out->write("uploaded:" + std::to_string(bytes) + ":" + std::string(checksum));
        const ruvia::http_header_view trailers[] = {{"x-response-trailer", "verified"}};
        co_await std::move(*out).finish(trailers);
    }
    ruvia::task<void> events(ruvia::stream_context& c) {
        auto w = co_await c.response().stream_sse().commit();
        if (!w) {
            co_return;
        }
        for (int i = 0; i < 3; ++i) {
            const auto id = std::to_string(i), data = "item-" + id;
            co_await w->write({.data_ = data, .event_ = "tick", .id_ = id});
        }
        co_await std::move(*w).finish();
    }
    ruvia::task<ruvia::http_response> push_and_origin(ruvia::buffered_context& c) {
        const std::string origin("https://" + std::string(c.request().authority()));
        const std::array<std::string_view, 1> origins{origin};
        (void)c.transport().advertise_origins(origins);
        if (c.request().protocol_version() == ruvia::http_protocol_version::http2) {
            const std::array<ruvia::http_header_view, 1> ph{{{"x-pushed", "1"}}};
            (void)c.transport().push({.scheme_ = "https", .authority_ = c.request().authority(), .target_ = "/hello", .headers_ = ph});
        }
        co_return ruvia::response::text("origin-and-push");
    }
    ruvia::task<ruvia::http_response> file(ruvia::buffered_context& c) {
        co_return co_await c.response().file({.path_ = served_file_path});
    }
    ruvia::task<ruvia::http_response> worker(ruvia::buffered_context& c) {
        co_return ruvia::response::text(std::to_string(c.worker().id()));
    }
    ruvia::task<ruvia::http_response> slow(ruvia::buffered_context& c) {
        slow_entered = true;
        (void)co_await ruvia::sleep_for(c.worker(), 1h, c.stop_token());
        co_return ruvia::response::text("slow-done");
    }
    ruvia::task<void> abort_tunnel(ruvia::upgraded_context&, ruvia::http_tunnel& tunnel) {
        // Wait until the client has observed the accepted tunnel, then
        // abort locally while the next read is suspended.
        const auto ready = unwrap_client(co_await tunnel.read_text());
        EXPECT_TRUE(ready && *ready == "x");
        ruvia::task_group readers(tunnel.worker());
        readers.spawn([](ruvia::http_tunnel& stream) -> ruvia::task<void> {
            const auto read = co_await stream.read({.timeout_ = client_timeout});
            EXPECT_TRUE(!read && read.error() == std::errc::operation_canceled);
        }(tunnel));
        tunnel.abort();
        co_await readers.join();
    }
    ruvia::task<void> tcp_tunnel(ruvia::upgraded_context&, ruvia::http_tunnel& tunnel) {
        while (auto chunk = unwrap_client(co_await tunnel.read())) {
            check_client(co_await tunnel.write(*chunk));
        }
        check_client(co_await tunnel.finish());
    }
    ruvia::task<void> websocket(ruvia::upgraded_context&, ruvia::websocket& socket) {
        while (auto msg = unwrap_client(co_await socket.read())) {
            check_client(co_await socket.send_borrowed(std::move(*msg)));
        }
    }
    ruvia::task<void> udp_tunnel(ruvia::upgraded_context&, ruvia::http_tunnel& raw) {
        auto tunnel = raw.udp();
        for (;;) {
            const auto packet = co_await tunnel.read();
            if (!packet) {
                // The malformed context ID case must reset only this tunnel.
                EXPECT_EQ(packet.error(), std::make_error_code(std::errc::protocol_error));
                co_return;
            }
            if (!*packet) {
                check_client(co_await tunnel.finish());
                co_return;
            }
            check_client(co_await tunnel.write((*packet)->text()));
        }
    }
};

// One loopback port number free for both TCP (HTTPS) and UDP (HTTP/3).
class shared_port_reservation final {
public:
    explicit shared_port_reservation(asio::io_context& io) {
        // Reserve TCP first: Windows Hyper-V / WinNAT commonly excludes large
        // contiguous TCP port ranges that are still free on UDP, so asking the
        // OS for an ephemeral TCP port skips TCP excluded ranges immediately.
        // Holding rejected TCP leases across attempts prevents the OS from
        // handing back the same port on consecutive iterations.
        std::vector<std::unique_ptr<ruvia::test::tcp_port_reservation>> rejected;
        for (int attempt = 0; attempt < 128; ++attempt) {
            auto tcp = std::make_unique<ruvia::test::tcp_port_reservation>(io);
            const auto port = tcp->endpoint().port();
            if (auto udp = ruvia::test::udp_port_reservation::try_reserve(io, port)) {
                tcp_ = std::move(tcp);
                udp_ = std::move(udp);
                port_ = port;
                return;
            }
            rejected.push_back(std::move(tcp));
        }
        throw std::runtime_error("no loopback port is free for both TCP and UDP");
    }
    [[nodiscard]] std::uint16_t port() const noexcept {
        return port_;
    }

private:
    std::unique_ptr<ruvia::test::tcp_port_reservation> tcp_;
    std::optional<ruvia::test::udp_port_reservation> udp_;
    std::uint16_t port_{0};
};

std::string https_head(asio::io_context& io, std::uint16_t port, const std::filesystem::path& ca_file, std::string_view path = "/hello") {
    asio::ssl::context ctx(asio::ssl::context::tls_client);
    ctx.load_verify_file(ca_file.string());
    ctx.set_verify_mode(asio::ssl::verify_peer);
    static constexpr unsigned char alpn[] = {8, 'h', 't', 't', 'p', '/', '1', '.', '1'};
    SSL_CTX_set_alpn_protos(ctx.native_handle(), alpn, sizeof(alpn));
    asio::ssl::stream<asio::ip::tcp::socket> stream(io, ctx);
    SSL_set_tlsext_host_name(stream.native_handle(), "localhost");
    stream.next_layer().connect({asio::ip::address_v4::loopback(), port});
    stream.handshake(asio::ssl::stream_base::client);
    asio::write(stream, asio::buffer("GET " + std::string(path) + " HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"));
    std::string resp;
    std::error_code err;
    std::array<char, 4096> buf{};
    while (!err && resp.find("\r\n\r\n") == std::string::npos) {
        resp.append(buf.data(), stream.read_some(asio::buffer(buf), err));
    }
    return resp.substr(0, resp.find("\r\n\r\n"));
}

ruvia::test::http3_test_client connect(std::uint16_t port, const ruvia::test::tls_identity& id) {
    return ruvia::test::http3_test_client({asio::ip::address_v4::loopback(), port}, id.ca_file_, "localhost", client_timeout);
}

ruvia::test::http3_raw_request_client connect_raw(std::uint16_t port, const ruvia::test::tls_identity& id) {
    return ruvia::test::http3_raw_request_client({asio::ip::address_v4::loopback(), port}, id.ca_file_, "localhost", client_timeout);
}

ruvia::task<void> run_protocol_lane(ruvia::http_executor client, ruvia::http_protocol_version expected_version, std::size_t loop_idx, const std::string& expected_stream, const std::string& expected_file, std::atomic<std::size_t>& completed_ops) {
    auto hello = unwrap_client(co_await client.get("/hello").send());
    EXPECT_TRUE(hello.ok() && hello.protocol_version() == expected_version && co_await read_text(hello) == "hello over http/3");

    auto stream_resp = unwrap_client(co_await client.get("/stream").set_header("priority", "u=5").send());
    if (expected_version != ruvia::http_protocol_version::http11) {
        check_client(stream_resp.reprioritize({.urgency_ = ruvia::http_priority_urgency(2), .incremental_ = true}));
    }
    EXPECT_EQ(co_await read_text(stream_resp), expected_stream);

    auto file_resp = unwrap_client(co_await client.get("/file").send());
    EXPECT_EQ(co_await read_text(file_resp), expected_file);

    auto sse = unwrap_client(co_await client.get("/events").send());
    EXPECT_NE((co_await read_text(sse)).find("event: tick\nid: 2\ndata: item-2\n\n"), std::string::npos);

    if (expected_version != ruvia::http_protocol_version::http11) {
        EXPECT_EQ(co_await get_text(client, "/push-and-origin"), "origin-and-push");
        while (auto pushed = client.next_push()) {
            auto pr = unwrap_client(co_await pushed->response());
            EXPECT_EQ(co_await read_text(pr), "hello over http/3");
        }
    }
    auto upload = unwrap_client(co_await client.post("/upload-trailer").set_header("trailer", "x-upload-checksum").upload({.expectation_ = ruvia::http_client_request_expectation::continue_}));
    check_client(co_await upload.body().write("part-1:part-2"));
    const std::array<ruvia::http_header_view, 1> req_trailers{{{"x-upload-checksum", "crc-ok"}}};
    check_client(co_await upload.body().finish(req_trailers));
    auto up_resp = unwrap_client(co_await upload.response());
    EXPECT_TRUE(up_resp.informational_responses().size() >= 1U && co_await read_text(up_resp) == "uploaded:13:crc-ok" && up_resp.trailer("x-response-trailer") == std::optional<std::string_view>{"verified"});

    auto ws = unwrap_client(co_await client.websocket("/websocket").deflate({.compression_ = {.enabled_ = true}}).connect());
    const std::string msg("ws-" + std::to_string(loop_idx));
    check_client(co_await ws.text(msg, {.compress_ = true}));
    const auto reply = unwrap_client(co_await ws.read());
    EXPECT_TRUE(reply && reply->text() == msg);
    check_client(co_await ws.close());

    auto tun = unwrap_client(co_await client.connect("echo.test:443").open());
    EXPECT_NE(tun.tunnel(), nullptr);
    if (tun.tunnel() != nullptr) {
        const std::string tmsg(4096, '7');
        check_client(co_await tun.tunnel()->stream().write(tmsg));
        check_client(co_await tun.tunnel()->stream().finish());
        std::string out;
        while (auto c = unwrap_client(co_await tun.tunnel()->stream().read_text())) {
            out.append(*c);
        }
        EXPECT_EQ(out, tmsg);
    }
    if (expected_version != ruvia::http_protocol_version::http11) {
        auto udp_res = unwrap_client(co_await client.connect_udp("/.well-known/masque/udp/echo.test/53/").open());
        EXPECT_NE(udp_res.tunnel(), nullptr);
        if (udp_res.tunnel() != nullptr) {
            auto udp = udp_res.tunnel()->stream().udp();
            const std::string dgram("udp-" + std::to_string(loop_idx));
            check_client(co_await udp.write(dgram));
            const auto got = unwrap_client(co_await udp.read());
            EXPECT_TRUE(got && got->text() == dgram);
            check_client(co_await udp.finish());
            EXPECT_FALSE(unwrap_client(co_await udp.read()).has_value());
        }
    }
    ++completed_ops;
}

ruvia::task<void> exercise_mixed_protocol_worker(ruvia::worker_ref loop, std::size_t loop_idx, std::uint16_t port, const std::filesystem::path& ca_file, const std::string& expected_stream, const std::string& expected_file, std::atomic<std::size_t>& completed_ops) {
    const std::string base_url("https://localhost:" + std::to_string(port));
    const auto make_cfg = [&](ruvia::http_client_versions protocol) {
        ruvia::http_client_config cfg{.base_url_ = base_url, .versions_ = protocol};
        cfg.connection_limits_.max_open_ = protocol == ruvia::http_client_versions{.http2_ = false} ? 4 : 1;
        cfg.connect_timeout_ = 5s;
        cfg.acquire_timeout_ = cfg.read_timeout_ = cfg.write_timeout_ = 5s;
        cfg.request_timeout_ = 10s;
        cfg.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = ca_file};
        cfg.push_.enabled_ = protocol == ruvia::http_client_versions{.http1_ = false};
        cfg.advertisements_.receive_origins_ = protocol != ruvia::http_client_versions{.http2_ = false};
        return cfg;
    };
    ruvia::http_client h1(loop, make_cfg({.http2_ = false}));
    std::optional<ruvia::http_client> h2;
#ifdef RUVIA_ENABLE_HTTP2
    h2.emplace(loop, make_cfg({.http1_ = false}));
#endif
    ruvia::http_client h3(loop, make_cfg({.http1_ = false, .http2_ = false, .http3_ = true}));
    ruvia::http_client neg(loop, make_cfg({.http3_ = true}));
    std::exception_ptr err;
    try {
        if (loop_idx == 0) {
            co_await ruvia::test::client_operations::exercise(h3.executor(), loop);
            const auto silent = co_await h3.executor().get("/slow").configure({.timeouts_ = {.read_ = 15ms}}).send();
            EXPECT_TRUE(!silent && silent.error().code() == std::make_error_code(std::errc::timed_out) && silent.error().connection_info() != nullptr);
        }
        ruvia::task_group tasks(loop);
        tasks.spawn(run_protocol_lane(h1.executor(), ruvia::http_protocol_version::http11, loop_idx, expected_stream, expected_file, completed_ops));
        if (h2) {
            tasks.spawn(run_protocol_lane(h2->executor(), ruvia::http_protocol_version::http2, loop_idx, expected_stream, expected_file, completed_ops));
        }
        tasks.spawn(run_protocol_lane(h3.executor(), ruvia::http_protocol_version::http3, loop_idx, expected_stream, expected_file, completed_ops));
        tasks.spawn([](ruvia::http_executor ex) -> ruvia::task<void> {
            (void)co_await get_text(ex, "/hello");
            auto second = unwrap_client(co_await ex.get("/hello").send());
            EXPECT_TRUE(second.protocol_version() == ruvia::http_protocol_version::http3 && co_await read_text(second) == "hello over http/3");
        }(neg.executor()));
        co_await tasks.join();
    } catch (...) {
        err = std::current_exception();
    }
    co_await neg.shutdown();
    co_await h3.shutdown();
    if (h2) {
        co_await h2->shutdown();
    }
    co_await h1.shutdown();
    if (err) {
        std::rethrow_exception(err);
    }
}

TEST(Ruvia, independent_http3_connect_retained_read_views_obey_inbound_budget) {
    constexpr std::size_t payload_bytes = 6 * 1024, inbound_limit = 32 * 1024, stream_count = 8;
    ruvia::blocking_pool prep({.thread_count_ = 1});
    const ruvia::test::tls_identity id("localhost", "DNS:localhost,IP:127.0.0.1");
    ruvia::test::run_on_loop([&](asio::io_context& io, const ruvia::worker_ref& loop, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        shared_port_reservation res(io);
        ruvia::worker_signal read_sig(worker), rel_sig(worker);
        std::array<std::optional<std::string_view>, stream_count> held_views{};
        std::size_t entered = 0, exited = 0;
        bool stopping = false;
        ruvia::http_server server(
            loop,
            {.request_stream_ = [&](ruvia::request_stream& req) -> ruvia::task<void> {
            if (!req.tunnel_requested()) {
                if (req.request().path() == "/read") {
                    read_sig.notify();
                    req.response().set(ruvia::response::text("ready"));
                } else {
                    std::size_t held = 0;
                    for (std::size_t i = 0; i < held_views.size(); ++i) {
                        if (const auto v = held_views[i]) {
                            EXPECT_TRUE(v->size() == payload_bytes && std::ranges::all_of(*v, [i](char b) {
                                return b == static_cast<char>('a' + i);
                            }));
                            ++held;
                        }
                    }
                    stopping = true;
                    read_sig.notify();
                    rel_sig.notify();
                    req.response().set(ruvia::response::text(std::to_string(held)));
                }
                co_return;
            }
            const auto idx = entered++;
            struct guard final {
                std::array<std::optional<std::string_view>, stream_count>& h_;
                std::size_t& ex_;
                std::size_t idx_;
                ~guard() {
                    if (idx_ < h_.size()) {
                        h_[idx_].reset();
                    }
                    ++ex_;
                }
            } g{held_views, exited, idx};
            auto accepted = co_await req.accept_tunnel();
            auto& t = accepted.tunnel();
            if (stopping) {
                if (const auto b = unwrap_client(co_await t.read_text())) {
                    check_client(co_await t.write(*b));
                }
                check_client(co_await t.finish());
                co_return;
            }
            co_await read_sig.wait();
            if (stopping) {
                t.abort();
                co_return;
            }
            try {
                const auto b = co_await t.read_text();
                if (!b) {
                    req.transport().reset_stream();
                    co_return;
                }
                if (!*b) {
                    throw std::runtime_error("unexpected EOF before retained tunnel data");
                }
                held_views[idx] = **b;
                check_client(co_await t.write("held"));
                co_await rel_sig.wait();
                check_client(co_await t.finish());
            } catch (const std::bad_alloc&) {
                req.transport().reset_stream();
            }
        }},
            {.max_inbound_buffer_bytes_per_worker_ = inbound_limit, .max_inbound_buffer_bytes_per_connection_ = inbound_limit});
        server.append_listener({.address_ = "127.0.0.1", .service_ = ruvia::https_service{.port_ = res.port(), .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.identity_ = {.source_ = ruvia::tls_identity_files{.certificate_chain_file_ = id.ca_file_, .private_key_file_ = id.private_key_file()}}}}}, .dispatch_ = ruvia::http_dispatch::request_stream, .transport_ = ruvia::http3_service{.port_ = res.port()}}});
        std::exception_ptr err;
        try {
            co_await server.start();
            auto done = co_await ruvia::run_blocking(worker, [&] {
                auto client = connect(res.port(), id);
                std::vector<ruvia::http_stream_id> held;
                bool limited = false;
                for (std::size_t i = 0; i < stream_count; ++i) {
                    const auto s = client.start_tunnel({.method_ = "CONNECT", .authority_ = "budget.test:443"});
                    EXPECT_EQ(client.wait_for_response_head(s).status_, 200);
                    client.send_stream_data(s, byte_view(std::string(payload_bytes, static_cast<char>('a' + i))), true);
                    ASSERT_TRUE(client.wait_until([&] {
                        return client.request_closed(s) || client.unacknowledged_data_bytes(s) == 0;
                    }, client_timeout));
                    EXPECT_EQ(client.request("GET", "/read").body_, "ready");
                    const auto ack = client.read_body_chunk(s, client_timeout);
                    if (!ack) {
                        EXPECT_TRUE(client.finish_response(s).reset_error_.has_value());
                        limited = true;
                        break;
                    }
                    EXPECT_EQ(*ack, "held");
                    held.push_back(s);
                }
                EXPECT_TRUE(held.size() >= 2U && limited && held.size() * payload_bytes <= inbound_limit);
                EXPECT_EQ(client.request("GET", "/release").body_, std::to_string(held.size()));
                for (const auto s : held) {
                    EXPECT_FALSE(client.finish_response(s).reset_error_.has_value());
                }
                const auto rec = client.start_tunnel({.method_ = "CONNECT", .authority_ = "recover.test:443"});
                EXPECT_EQ(client.wait_for_response_head(rec).status_, 200);
                const std::string small(128, 'r');
                client.send_stream_data(rec, byte_view(small), true);
                EXPECT_EQ(client.finish_response(rec).body_, small);
                client.close();
            });
            done.value();
        } catch (...) {
            err = std::current_exception();
        }
        stopping = true;
        read_sig.notify();
        rel_sig.notify();
        co_await server.shutdown();
        EXPECT_TRUE(entered == exited && server.stats().active_connections_ == 0U);
        if (err) {
            std::rethrow_exception(err);
        }
    }, {.queue_capacity_ = 8, .blocking_pool_ = &prep});
    prep.join();
}

TEST(Ruvia, a_multi_worker_app_serves_http3_and_closes_it_on_stop) {
    ruvia::test::tls_identity id("localhost", "DNS:localhost,IP:127.0.0.1");
    served_file_path = id.ca_file_.parent_path() / "body.txt";
    std::ofstream(served_file_path, std::ios::binary) << file_content();
    asio::io_context io;
    shared_port_reservation res(io);
    const auto port = res.port();
    auto& app = ruvia::app();
    std::binary_semaphore started{0};
    app.clear_routes()
        .controller<ruvia::test::client_operations::controller>()
        .controller<http3_controller>()
        .use<refused_connect_hold>()
        .set_workers({.worker_count_ = 4})
        .set_server_config({.max_buffered_body_bytes_ = 4 * 1024 * 1024})
        .set_listeners({{.address_ = "127.0.0.1", .service_ = ruvia::https_service{.port_ = port, .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.identity_ = {.source_ = ruvia::tls_identity_files{.certificate_chain_file_ = id.ca_file_, .private_key_file_ = id.private_key_file()}}}}}, .transport_ = ruvia::http3_service{.port_ = port}}}})
        .add_start_hook([&started] {
        started.release();
    });
    ruvia::test::app_run run(app);
    ASSERT_TRUE(started.try_acquire_for(10s));

    // 1. Direct H3 requests: buffered, 1.5 MiB echo, stream, file, 404, malformed Host/path.
    {
        auto client = connect(port, id);
        const auto hello = client.request("GET", "/hello");
        EXPECT_TRUE(hello.status_ == 200 && hello.body_ == "hello over http/3" && !hello.header("alt-svc"));
        std::string upload(echo_bytes, '\0');
        for (std::size_t i = 0; i < upload.size(); ++i) {
            upload[i] = static_cast<char>('0' + i % 10);
        }
        EXPECT_EQ(client.request("POST", "/echo", {{"content-type", "application/octet-stream"}}, upload).body_, upload);
        const auto sid = client.start_request("GET", "/stream");
        EXPECT_EQ(client.wait_for_response_head(sid).status_, 200);
        std::string streamed;
        while (auto chunk = client.read_body_chunk(sid, client_timeout)) {
            streamed += *chunk;
        }
        EXPECT_EQ(streamed + client.finish_response(sid).body_, expected_stream_text());
        EXPECT_EQ(client.request("GET", "/file").body_, file_content());
        EXPECT_EQ(client.request("GET", "/missing").status_, 404);

        auto raw = connect_raw(port, id);
        const auto auth = "localhost:" + std::to_string(port);
        EXPECT_EQ(raw.request({{":method", "GET"}, {":scheme", "https"}, {":authority", auth}, {":path", "/hello"}, {"host", "attacker.example"}}).reset_error_, std::optional(ruvia::http3_error_code::message_error));
        EXPECT_EQ(raw.request({{":method", "GET"}, {":scheme", "https"}, {":authority", auth}, {":path", "/hello"}}).status_, 200);
        auto bad = connect_raw(port, id);
        EXPECT_THROW((void)bad.request({{":method", "GET"}, {":scheme", "https"}, {":authority", "localhost"}, {":path", "hello"}}), std::runtime_error);
        const auto* ccerr = ngtcp2_conn_get_ccerr2(bad.native());
        EXPECT_TRUE(bad.closed() && ccerr != nullptr && ccerr->error_code == static_cast<std::uint64_t>(ruvia::http3_error_code::message_error));
    }

    // 2. CONNECT TCP, RFC 9220 WS, CONNECT-UDP (datagrams + capsules + oversize + malformed + capsule-only).
    constexpr std::array udp_fields{ruvia::http_header_view{"capsule-protocol", "?1"}};
    const ruvia::http_request_head_view udp_head{.method_ = "CONNECT", .protocol_ = "connect-udp", .authority_ = "localhost", .target_ = "/.well-known/masque/udp/echo.test/53/", .headers_ = udp_fields};
    {
        auto client = connect(port, id);
        EXPECT_TRUE(client.peer_settings().enable_connect_protocol_ && client.peer_settings().h3_datagram_);
        const auto tun = client.start_tunnel({.method_ = "CONNECT", .authority_ = "echo.test:443"});
        EXPECT_EQ(client.wait_for_response_head(tun).status_, 200);
        const std::string payload(128 * 1024, 't');
        client.send_stream_data(tun, byte_view(payload), true);
        EXPECT_EQ(client.finish_response(tun).body_, payload);

        const auto aborted = client.start_tunnel({.method_ = "CONNECT", .authority_ = "abort.test:443"});
        ASSERT_EQ(client.wait_for_response_head(aborted).status_, 200);
        client.send_stream_data(aborted, byte_view("x"));
        EXPECT_TRUE(client.finish_response(aborted).reset_error_.has_value());

        constexpr std::array ws_fields{ruvia::http_header_view{"sec-websocket-version", "13"}};
        const auto ws = client.start_tunnel({.method_ = "CONNECT", .protocol_ = "websocket", .authority_ = "localhost", .target_ = "/websocket", .headers_ = ws_fields});
        const auto& head = client.wait_for_response_head(ws);
        EXPECT_TRUE(head.status_ == 200 && !head.header("sec-websocket-accept"));
        client.send_stream_data(ws, byte_view(masked_frame(1, "websocket-echo")));
        EXPECT_EQ(read_tunnel_bytes(client, ws, 16), std::string("\x81\x0e"
                                                                 "websocket-echo",
                                                         16));
        client.send_stream_data(ws, byte_view(masked_frame(8, std::string("\x03\xe8", 2))), true);
        EXPECT_EQ(client.finish_response(ws).body_, std::string("\x88\x02\x03\xe8", 4));

        const auto udp = client.start_tunnel(udp_head);
        EXPECT_EQ(client.wait_for_response_head(udp).header("capsule-protocol").value_or(""), "?1");
        client.send_datagram(udp, byte_view(std::string("\x01ignored", 8)));
        const auto cap = udp_capsule("capsule");
        client.send_stream_data(udp, byte_view(std::string_view(cap).substr(0, 1)));
        const std::string native("\0native", 7);
        client.send_datagram(udp, byte_view(native));
        EXPECT_EQ(client.receive_datagram(udp), native);
        client.send_stream_data(udp, byte_view(std::string_view(cap).substr(1)));
        EXPECT_EQ(client.receive_datagram(udp), std::string("\0capsule", 8));
        const auto large_cap = udp_capsule(std::string(4096, 'u'));
        client.send_stream_data(udp, byte_view(large_cap));
        EXPECT_EQ(read_tunnel_bytes(client, udp, large_cap.size()), large_cap);
        client.send_stream_data(udp, {}, true);
        EXPECT_FALSE(client.finish_response(udp).reset_error_.has_value());

        const auto bad = client.start_tunnel(udp_head);
        EXPECT_EQ(client.wait_for_response_head(bad).status_, 200);
        client.send_datagram(bad, byte_view(std::string(1, static_cast<char>(0xff))));
        EXPECT_TRUE(client.finish_response(bad).reset_error_.has_value() && client.request("GET", "/hello").status_ == 200);
    }
    {
        ruvia::test::http3_test_client cap_only({asio::ip::address_v4::loopback(), port}, id.ca_file_, "localhost", client_timeout, nullptr, false, false);
        const auto tun = cap_only.start_tunnel(udp_head);
        EXPECT_EQ(cap_only.wait_for_response_head(tun).status_, 200);
        const auto cap = udp_capsule("capsule-only");
        cap_only.send_stream_data(tun, byte_view(cap), true);
        EXPECT_EQ(cap_only.finish_response(tun).body_, cap);
    }

    // 3. Active migration + NAT rebind + CID prefix diversity + HTTPS Alt-Svc + 4-worker spread.
    {
        auto client = connect(port, id);
        auto prev = client.start_request("GET", "/worker");
        const auto initial = client.finish_response(prev);
        std::set<std::uint16_t> prefixes;
        const auto rec_prefix = [&] {
            const auto* dcid = ngtcp2_conn_get_dcid2(client.native());
            ASSERT_TRUE(dcid != nullptr && dcid->datalen >= 2U);
            prefixes.insert(static_cast<std::uint16_t>((static_cast<std::uint16_t>(dcid->data[0]) << 8) | dcid->data[1]));
        };
        rec_prefix();
        for (const bool active : {true, false}) {
            for (int i = 0; i < 3; ++i) {
                const auto old_port = client.local_port();
                active ? (client.migrate(), rec_prefix()) : client.rebind();
                EXPECT_NE(client.local_port(), old_port);
                const auto s = client.start_request("GET", "/worker");
                EXPECT_TRUE(s == prev + 4 && client.finish_response(s).body_ == initial.body_);
                prev = s;
            }
        }
        EXPECT_GT(prefixes.size(), 1U);
    }
    const auto expected_alt = "h3=\":" + std::to_string(port) + "\"; ma=86400";
    const auto head = https_head(io, port, id.ca_file_, "/hello");
    EXPECT_TRUE(head.starts_with("HTTP/1.1 200 OK") && (head.find("\r\nalt-svc: " + expected_alt) != std::string::npos || head.find("\r\nAlt-Svc: " + expected_alt) != std::string::npos));
    std::set<std::string> workers;
    for (int i = 0; i < 16; ++i) {
        auto c = connect(port, id);
        workers.insert(c.request("GET", "/worker").body_);
        c.close();
    }
    EXPECT_GT(workers.size(), 1U);

    // 4. Multi-worker mixed-protocol E2E (H1/H2/H3 + Alt-Svc + client_operations).
    {
        const auto exp_file = file_content(), exp_stream = expected_stream_text();
        ruvia::blocking_pool blocking;
        ruvia::worker_pool loops({.worker_count_ = 2, .blocking_pool_ = &blocking});
        loops.start();
        std::exception_ptr err;
        std::atomic<std::size_t> completed_ops{0};
        try {
            std::vector<ruvia::root_task<void>> futures;
            for (std::size_t i = 0; i < 2; ++i) {
                auto l = loops.worker(i);
                futures.push_back(l.submit(exercise_mixed_protocol_worker(l, i, port, id.ca_file_, exp_stream, exp_file, completed_ops)).take_value());
            }
            for (auto& f : futures) {
                std::move(f).take_value();
            }
        } catch (...) {
            err = std::current_exception();
        }
        loops.request_stop();
        loops.join();
        if (err) {
            std::rethrow_exception(err);
        }
#ifdef RUVIA_ENABLE_HTTP2
        EXPECT_EQ(completed_ops.load(), 6U);
#else
        EXPECT_EQ(completed_ops.load(), 4U);
#endif
    }

    // 5. Direct disconnect on stop, max_requests_per_connection_ GOAWAY drain, and Rapid Reset H3_EXCESSIVE_LOAD.
    {
        auto client = connect(port, id);
        (void)client.start_request("GET", "/slow");
        EXPECT_TRUE(client.wait_until([] {
            return slow_entered.load();
        }, client_timeout));
        std::thread stopper([&app] {
            app.request_stop();
        });
        EXPECT_TRUE(client.wait_until([&] {
            return client.closed();
        }, client_timeout));
        stopper.join();
        EXPECT_TRUE(client.goaway_ids().empty() && client.application_error() == std::optional(ruvia::http3_error_code::no_error));
    }
    run.join();

    app.set_workers({.worker_count_ = 4}).set_server_config({.max_requests_per_connection_ = 2});
    ruvia::test::app_run capped(app);
    ASSERT_TRUE(started.try_acquire_for(10s));
    {
        auto client = connect(port, id);
        EXPECT_EQ(client.request("GET", "/hello").status_, 200);
        const auto last = client.start_request("GET", "/hello");
        EXPECT_EQ(client.finish_response(last).status_, 200);
        EXPECT_TRUE(client.wait_until([&] {
            return client.closed();
        }, client_timeout));
        ASSERT_EQ(client.goaway_ids().size(), 2U);
        EXPECT_TRUE(!client.goaway_ids().front() && client.goaway_ids().back() && *client.goaway_ids().back() > last && client.application_error() == std::optional(ruvia::http3_error_code::no_error));
    }
    {
        ruvia::blocking_pool blocking;
        ruvia::test::run_on_loop([&](ruvia::worker_ref loop) -> ruvia::task<void> {
            const std::string base_url = "https://localhost:" + std::to_string(port);
            ruvia::http_client_config cfg{.base_url_ = base_url, .connection_limits_ = {.max_open_ = 1}, .request_timeout_ = 10s, .versions_ = {.http1_ = false, .http2_ = false, .http3_ = true}};
            cfg.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = id.ca_file_};
            ruvia::http_client owner(loop, cfg);
            for (int r = 0; r < 4; ++r) {
                EXPECT_EQ(co_await get_text(owner.executor(), "/hello"), "hello over http/3");
            }
            co_await owner.shutdown();
        }, {.queue_capacity_ = 8, .blocking_pool_ = &blocking});
    }
    app.request_stop();
    capped.join();

    app.set_workers({.worker_count_ = 1}).set_server_config({.max_requests_per_connection_ = std::nullopt, .max_inbound_buffer_bytes_per_connection_ = refused_connect_budget});
    ruvia::test::app_run resetting(app);
    ASSERT_TRUE(started.try_acquire_for(10s));
    // RFC 9114 §4.4: routed unmatched CONNECT discards optimistic tunnel bytes while refusal is held.
    {
        release_refused_connect = false;
        struct release_guard final {
            ~release_guard() {
                release_refused_connect = true;
            }
        } rel;
        auto raw = connect_raw(port, id);
        raw.start_request({{":method", "CONNECT"}, {":authority", refused_connect_authority}}, std::string(refused_connect_bytes, 't'));
        EXPECT_TRUE(raw.wait_until([&] {
            return raw.acknowledged_bytes() >= refused_connect_bytes || raw.response_head_received() || raw.reset_error().has_value();
        }));
        EXPECT_TRUE(raw.acknowledged_bytes() >= refused_connect_bytes && !raw.response_head_received() && !raw.reset_error());
        release_refused_connect = true;
        const auto refusal = raw.finish_response();
        EXPECT_TRUE(refusal.status_ >= 400 && refusal.status_ < 500 && refusal.reset_error_ != std::optional(ruvia::http3_error_code::request_cancelled));
        EXPECT_EQ(raw.request({{":method", "GET"}, {":scheme", "https"}, {":authority", "localhost"}, {":path", "/hello"}}).status_, 200);
    }
    {
        auto client = connect(port, id);
        EXPECT_EQ(client.request("GET", "/hello").status_, 200);
        const auto abandon = [&] {
            client.reset_request(client.start_streaming_request("POST", "/echo"), ruvia::http3_error_code::request_cancelled);
        };
        for (std::uint32_t i = 0; i != ruvia::max_unprocessed_stream_resets; ++i) {
            abandon();
        }
        EXPECT_EQ(client.request("GET", "/hello").status_, 200);
        for (int i = 0; i != 2 && !client.closed(); ++i) {
            abandon();
        }
        EXPECT_TRUE(client.wait_until([&] {
            return client.closed();
        }, client_timeout));
        EXPECT_EQ(client.application_error(), std::optional(ruvia::http3_error_code::excessive_load));
    }
    app.request_stop();
    resetting.join();
}

TEST(Ruvia, http3_client_udp_tunnel_shutdown_and_reused_connection_retry) {
    const ruvia::test::tls_identity id("localhost", "DNS:localhost,IP:127.0.0.1");
    ruvia::test::run_on_loop([&](asio::io_context& io, const ruvia::worker_ref& loop, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        shared_port_reservation res(io);
        std::size_t retry_attempts = 0, reset_attempts = 0, post_attempts = 0;
        ruvia::async_event release_handler, tunnel_cancelled, disconnect_after_response;
        ruvia::stop_token upload_stop;
        ruvia::http_server server(
            loop,
            {.request_stream_ = [&](ruvia::request_stream& s) -> ruvia::task<void> {
            const auto path = s.request().path();
            if (s.tunnel_requested()) {
                const bool cancelled_by_request = path.ends_with("/54/");
                auto accepted = co_await s.accept_tunnel();
                auto udp = accepted.tunnel().udp();
                for (;;) {
                    const auto packet = co_await udp.read();
                    if (!packet) {
                        if (cancelled_by_request) {
                            EXPECT_EQ(packet.error(), std::make_error_code(std::errc::connection_reset));
                            tunnel_cancelled.set();
                        } else {
                            // Client shutdown aborts all three live tunnels.
                            EXPECT_EQ(packet.error(), std::make_error_code(std::errc::connection_aborted));
                        }
                        co_return;
                    }
                    if (!*packet) {
                        co_return;
                    }
                    check_client(co_await udp.write((*packet)->text()));
                }
            }
            if (path == "/hello") {
                s.response().set(ruvia::response::text("hello"));
            } else if (path == "/early-response") {
                // Keep the handler alive so it cannot send STOP_SENDING on return.
                upload_stop = s.stop_token();
                const auto sent = co_await s.response().send(ruvia::response::text("early"));
                EXPECT_EQ(sent.body_bytes_, 5U);
                (void)co_await release_handler.wait(s.worker(), {.stop_token_ = upload_stop});
            } else if (path == "/early-disconnect") {
                const auto sent = co_await s.response().send(ruvia::response::text("received"));
                EXPECT_EQ(sent.body_bytes_, 8U);
                EXPECT_EQ(co_await disconnect_after_response.wait(s.worker(), {.timeout_ = client_timeout, .stop_token_ = s.stop_token()}), ruvia::wait_status::value);
                s.transport().abort();
            } else if (path == "/retry-once") {
                ++retry_attempts == 1 ? s.transport().abort() : s.response().set(ruvia::response::text("retried-ok"));
            } else if (path == "/single-reset") {
                ++reset_attempts;
                s.transport().reset_stream();
            } else if (path == "/no-retry") {
                ++post_attempts;
                s.transport().abort();
            } else {
                s.response().set(ruvia::response::text("missing", {.status_ = ruvia::http_status::not_found}));
            }
        }});
        server.append_listener({.address_ = "127.0.0.1", .service_ = ruvia::https_service{.port_ = res.port(), .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.identity_ = {.source_ = ruvia::tls_identity_files{.certificate_chain_file_ = id.ca_file_, .private_key_file_ = id.private_key_file()}}}}}, .dispatch_ = ruvia::http_dispatch::request_stream, .transport_ = ruvia::http3_service{.port_ = res.port()}}});
        const std::string base_url = "https://localhost:" + std::to_string(res.port());
        const auto make_cfg = [&] {
            ruvia::http_client_config cfg{.base_url_ = base_url, .connection_limits_ = {.max_open_ = 1}, .versions_ = {.http1_ = false, .http2_ = false, .http3_ = true}};
            cfg.connect_timeout_ = 5s;
            cfg.acquire_timeout_ = cfg.read_timeout_ = cfg.write_timeout_ = 5s;
            cfg.request_timeout_ = 10s;
            cfg.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = id.ca_file_};
            return cfg;
        };
        std::exception_ptr err;
        try {
            co_await server.start();
            {
                ruvia::http_client udp_client(loop, make_cfg());
                auto o1 = unwrap_client(co_await udp_client.executor().connect_udp("/.well-known/masque/udp/echo.test/53/").open());
                auto o2 = unwrap_client(co_await udp_client.executor().connect_udp("/.well-known/masque/udp/echo.test/53/").open());
                auto o3 = unwrap_client(co_await udp_client.executor().connect_udp("/.well-known/masque/udp/echo.test/53/").open());
                EXPECT_TRUE(o1.tunnel() && o2.tunnel() && o3.tunnel());
                if (o1.tunnel() && o2.tunnel() && o3.tunnel()) {
                    auto u1 = o1.tunnel()->stream().udp(), u2 = o2.tunnel()->stream().udp(), u3 = o3.tunnel()->stream().udp();
                    check_client(co_await u1.write("ping"));
                    const auto ping = unwrap_client(co_await u1.read());
                    EXPECT_TRUE(ping && ping->text() == "ping");
                    auto def_read = u2.read();
                    auto def_write = u3.write("after-shutdown");
                    std::optional<std::error_code> suspended_err;
                    ruvia::task_group readers(worker);
                    readers.spawn([](ruvia::http_datagram_stream& u, std::optional<std::error_code>& out) -> ruvia::task<void> {
                        if (const auto res = co_await u.read(); !res) {
                            out = res.error();
                        }
                    }(u1, suspended_err));
                    co_await udp_client.shutdown();
                    co_await readers.join();
                    EXPECT_TRUE(suspended_err == std::make_error_code(std::errc::operation_canceled) || suspended_err == ruvia::make_error_code(ruvia::http_client_errc::closing));
                    EXPECT_THROW((void)co_await std::move(def_read), std::logic_error);
                    EXPECT_THROW((void)co_await std::move(def_write), std::logic_error);
                } else {
                    co_await udp_client.shutdown();
                }
            }
            {
                ruvia::http_client rc(loop, make_cfg());
                std::exception_ptr rerr;
                try {
                    auto warm = unwrap_client(co_await rc.executor().get("/hello").send());
                    const auto id1 = warm.connection_info().id_;
                    EXPECT_EQ(co_await read_text(warm), "hello");
                    ruvia::stop_source stop;
                    auto cancelled = unwrap_client(co_await rc.executor().with_options({.stop_token_ = stop.token()}).connect_udp("/.well-known/masque/udp/echo.test/54/").open());
                    if (!cancelled.tunnel()) {
                        throw std::runtime_error("CONNECT-UDP rejected");
                    }
                    auto udp = cancelled.tunnel()->stream().udp();
                    auto late = udp.write("after-cancel");
                    stop.request_stop();
                    EXPECT_EQ(co_await tunnel_cancelled.wait(worker, {.timeout_ = client_timeout}), ruvia::wait_status::value);
                    const auto result = co_await std::move(late);
                    EXPECT_TRUE(!result && result.error() == std::errc::operation_canceled);
                    auto upload = unwrap_client(co_await rc.executor().post("/early-response").upload());
                    auto early = unwrap_client(co_await upload.response());
                    EXPECT_EQ(co_await read_text(early), "early");
                    EXPECT_FALSE(upload.body().writable());
                    EXPECT_EQ(co_await release_handler.wait(worker, {.timeout_ = client_timeout, .stop_token_ = upload_stop}), ruvia::wait_status::cancelled);
                    release_handler.set();
                    auto sibling = unwrap_client(co_await rc.executor().get("/hello").send());
                    EXPECT_EQ(sibling.connection_info().id_, id1);
                    EXPECT_EQ(co_await read_text(sibling), "hello");
                    auto retried = unwrap_client(co_await rc.executor().get("/retry-once").send());
                    EXPECT_TRUE(retry_attempts == 2U && retried.connection_info().id_ != id1 && co_await read_text(retried) == "retried-ok");
                    EXPECT_FALSE((co_await rc.executor().get("/single-reset").send()).has_value());
                    auto same = unwrap_client(co_await rc.executor().get("/hello").send());
                    EXPECT_TRUE(reset_attempts == 1U && same.connection_info().id_ == retried.connection_info().id_ && same.connection_info().reused_);
                    (void)co_await read_text(same);
                    EXPECT_FALSE((co_await rc.executor().post("/no-retry").body("payload").send()).has_value());
                    EXPECT_EQ(post_attempts, 1U);
                    // Leave the request larger than the unread stream window
                    // and the client's output budget. The only slot must be
                    // released on peer close, not by the later write timeout.
                    auto partial = unwrap_client(co_await rc.executor().post("/early-disconnect").body(std::string(2 * 1024 * 1024, 'x')).send());
                    EXPECT_EQ(co_await read_text(partial), "received");
                    disconnect_after_response.set();
                    auto next = unwrap_client(co_await rc.executor().with_options({.timeout_ = 2s}).get("/hello").configure({.fresh_connection_ = true}).send());
                    EXPECT_NE(next.connection_info().id_, partial.connection_info().id_);
                    EXPECT_EQ(co_await read_text(next), "hello");
                } catch (...) {
                    rerr = std::current_exception();
                }
                co_await rc.shutdown();
                if (rerr) {
                    std::rethrow_exception(rerr);
                }
            }
        } catch (...) {
            err = std::current_exception();
        }
        co_await server.shutdown();
        if (err) {
            std::rethrow_exception(err);
        }
    });
}

}  // namespace http3_serving_test
