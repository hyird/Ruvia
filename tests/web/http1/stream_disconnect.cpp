#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <asio/bind_cancellation_slot.hpp>
#include <asio/cancellation_signal.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/ssl/stream.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>
#include <openssl/ssl.h>

#include "http_server_fixture.h"
#include "route_test_state.h"
#include "ruvia/context.h"
#include "ruvia/http_server.h"
#include "ruvia/router.h"
#include "ruvia/routes.h"
#include "ruvia/streaming.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_pool.h"
#if defined(RUVIA_ENABLE_HTTP2)
#include "ruvia/http2_connection.h"
#include "support/http2_hpack_fixture.h"
#endif

namespace stream_disconnect_test {
namespace {
using namespace std::chrono_literals;
using clock_type = std::chrono::steady_clock;

constexpr std::size_t stalled_upgrade_bytes = std::size_t{16} << 20;

struct counters final {
    std::atomic<std::size_t> finished{}, cancelled{}, errors{}, ctx_cancelled{}, body_cancelled{}, body_complete{};
    std::atomic<std::size_t> pipe_cancelled{}, write_entered{}, stalled_writes{}, stalled_failures{};
    std::atomic<std::size_t> released_snapshots{};
    ruvia::stop_source explicit_stop{};
};

class disconnect_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.get("/disconnect/events", &disconnect_controller::events);
        r.get("/disconnect/pipeline", &disconnect_controller::pipeline);
        r.get("/disconnect/body", &disconnect_controller::body);
        r.post("/disconnect/post-sse", &disconnect_controller::post_sse);
        r.post("/disconnect/echo", &disconnect_controller::echo);
        r.post("/disconnect/duplex", &disconnect_controller::duplex);
        r.get("/disconnect/health", &disconnect_controller::health);
        r.get("/disconnect/slow", &disconnect_controller::slow);
        r.get("/disconnect/segments", &disconnect_controller::segments);
        r.get("/disconnect/h2-bulk", &disconnect_controller::h2_bulk);
        r.websocket("/disconnect/ws-stall", &disconnect_controller::ws_stall);
        r.connect("stall.test:443", &disconnect_controller::tunnel_stall);
    }

private:
    ruvia::task<void> events(ruvia::stream_context& c) {
        const auto& ctrs = c.state().get<std::shared_ptr<counters>>();
        struct guard final {
            counters& c_;
            ~guard() {
                c_.finished.fetch_add(1);
            }
        } done{*ctrs};
        const auto mode = c.request().query("mode").value_or("token");
        const auto orig = c.stop_token();
        auto w = co_await c.response().stream_sse().commit();
        if (!w) {
            co_return;
        }
        const ruvia::stop_group grp{orig, mode == "explicit" ? ctrs->explicit_stop.token() : ruvia::stop_token{}};
        co_await w->write({.data_ = "first"});
        if (mode == "write" || mode == "timeout") {
            ctrs->write_entered.fetch_add(1);
            const std::string payload(8 * 1024 * 1024, 'x');
            co_await w->write({.data_ = payload});
            co_return;
        }
        const auto huge = std::chrono::duration<std::uint64_t, std::milli>{(std::numeric_limits<std::uint64_t>::max)()};
        const auto sleep_res = mode == "writer" ? co_await w->sleep(huge, orig) : co_await ruvia::sleep_for(c.worker(), 10s, grp.token());
        if (sleep_res == ruvia::sleep_status::cancelled) {
            ctrs->cancelled.fetch_add(1);
        }
        if (orig.stop_requested()) {
            ctrs->ctx_cancelled.fetch_add(1);
            if (mode == "writer") {
                throw std::system_error(std::make_error_code(std::errc::operation_canceled));
            }
        }
    }
    ruvia::task<void> pipeline(ruvia::stream_context& c) {
        const auto& ctrs = c.state().get<std::shared_ptr<counters>>();
        const bool wait_mode = c.request().query("wait").has_value();
        auto w = co_await c.response().stream().commit();
        if (!w) {
            co_return;
        }
        co_await w->write(wait_mode ? "wait-first" : "pipeline-first");
        if (co_await ruvia::sleep_for(c.worker(), wait_mode ? 150ms : 100ms, c.stop_token()) == ruvia::sleep_status::cancelled) {
            ctrs->pipe_cancelled.fetch_add(1);
        }
        co_await w->write(wait_mode ? "wait-last" : "pipeline-last");
    }
    ruvia::task<void> body(ruvia::stream_context& c) {
        const auto& ctrs = c.state().get<std::shared_ptr<counters>>();
        const bool early = c.request().query("early").has_value();
        std::string_view rx;
        if (!early) {
            rx = co_await c.body().read_text();
            ctrs->body_complete.fetch_add(1);
        }
        auto w = co_await c.response().stream().commit();
        if (early) {
            if (w) {
                co_await w->write("early");
            }
            rx = co_await c.body().read_text();
            if (w) {
                ctrs->body_complete.fetch_add(1);
            }
        }
        if (!w) {
            co_return;
        }
        co_await w->write(rx);
        if (c.request().query("wait").has_value()) {
            if (co_await ruvia::sleep_for(c.worker(), 10s, c.stop_token()) == ruvia::sleep_status::cancelled) {
                ctrs->body_cancelled.fetch_add(1);
            }
        }
    }
    ruvia::task<void> post_sse(ruvia::stream_context& c) {
        const auto rx = co_await c.body().read_text();
        if (auto w = co_await c.response().stream_sse().commit()) {
            co_await w->write({.data_ = rx});
        }
    }
    ruvia::task<void> duplex(ruvia::stream_context& c) {
        auto writer = co_await c.response().stream().commit();
        if (!writer) {
            co_return;
        }
        auto read = c.body().stream().read();
        ruvia::task_group writes(c.worker());
        writes.spawn(writer->write(std::string(stalled_upgrade_bytes, 'd')));
        std::exception_ptr failure;
        try {
            (void)co_await std::move(read);
        } catch (...) {
            failure = std::current_exception();
        }
        co_await writes.join();
        if (failure) {
            std::rethrow_exception(failure);
        }
    }
    ruvia::task<ruvia::http_response> echo(ruvia::buffered_context& c) {
        co_return ruvia::response::text(co_await c.body().read_text());
    }
    ruvia::task<ruvia::http_response> health(ruvia::buffered_context&) {
        co_return ruvia::response::text("healthy");
    }
    ruvia::task<ruvia::http_response> slow(ruvia::buffered_context& c) {
        (void)co_await ruvia::sleep_for(c.worker(), 100ms);
        co_return ruvia::response::text("slow-done");
    }
    ruvia::task<ruvia::http_response> segments(ruvia::buffered_context& c) {
        const auto& ctrs = c.state().get<std::shared_ptr<counters>>();
        struct snapshot final {
            std::atomic<std::size_t>& released_;
            std::string data_ = std::string(65536, 's');
            ~snapshot() {
                ++released_;
            }
        };
        auto owner = std::make_shared<snapshot>(ctrs->released_snapshots);
        const std::shared_ptr<const std::string> block(owner, &owner->data_);
        ruvia::response_body_sequence body;
        body.append(std::string("start:"));
        for (std::size_t i = 0; i < stalled_upgrade_bytes; i += block->size()) {
            body.append_shared(block, 0, block->size());
        }
        co_return ruvia::response::body(std::move(body));
    }
    ruvia::task<ruvia::http_response> h2_bulk(ruvia::buffered_context&) {
        co_return ruvia::response::text(std::string(stalled_upgrade_bytes, 'b'));
    }
    ruvia::task<void> ws_stall(ruvia::upgraded_context& c, ruvia::websocket& ws) {
        const auto& ctrs = c.state().get<std::shared_ptr<counters>>();
        ctrs->stalled_writes.fetch_add(1);
        if (!(co_await ws.binary(std::string(stalled_upgrade_bytes, 'w'))).has_value()) {
            ctrs->stalled_failures.fetch_add(1);
        }
    }
    ruvia::task<void> tunnel_stall(ruvia::upgraded_context& c, ruvia::http_tunnel& t) {
        const auto& ctrs = c.state().get<std::shared_ptr<counters>>();
        ctrs->stalled_writes.fetch_add(1);
        if (!(co_await t.write(std::string(stalled_upgrade_bytes, 't'))).has_value()) {
            ctrs->stalled_failures.fetch_add(1);
        }
    }
};

void register_routes(ruvia::router& router, const std::shared_ptr<counters>& ctrs) {
    router.on_error([ctrs](ruvia::context&, ruvia::http_error_view e) -> ruvia::task<ruvia::http_response> {
        ctrs->errors.fetch_add(1);
        co_return ruvia::response::text("unexpected-error", {.status_ = e.status()});
    });
    router.use(ruvia::test::provide_state{ctrs});
    router.controller<disconnect_controller>();
}

#if defined(RUVIA_ENABLE_HTTP2)
std::string http2_stalled_request(bool tunnel) {
    std::string wire(ruvia::http2_client_preface);
    ruvia::test::append_frame(wire, ruvia::http2_frame_type::settings, 0, 0, std::string_view("\x00\x04\x7f\xff\xff\xff", 6));
    ruvia::test::append_frame(wire, ruvia::http2_frame_type::window_update, 0, 0, std::string_view("\x7f\xff\x00\x00", 4));
    std::string blk;
    if (tunnel) {
        ruvia::test::hpack_encoder::encode_header(blk, ":method", "CONNECT");
        ruvia::test::hpack_encoder::encode_header(blk, ":authority", "stall.test:443");
        ruvia::test::append_frame(wire, ruvia::http2_frame_type::headers, 0x4, 1, blk);
    } else {
        ruvia::test::hpack_encoder::encode_header(blk, ":method", "GET");
        ruvia::test::hpack_encoder::encode_header(blk, ":scheme", "http");
        ruvia::test::hpack_encoder::encode_header(blk, ":authority", "localhost");
        ruvia::test::hpack_encoder::encode_header(blk, ":path", "/disconnect/h2-bulk");
        ruvia::test::append_frame(wire, ruvia::http2_frame_type::headers, 0x5, 1, blk);
    }
    return wire;
}
#endif

class peer final {
public:
    peer(asio::io_context& io, const asio::ip::tcp::endpoint& ep, bool tls) :
        io_(io),
        ctx_(asio::ssl::context::tls_client),
        stream_(io, ctx_),
        tls_(tls) {
        ctx_.set_verify_mode(asio::ssl::verify_none);
        run_checked("connect", [&](auto cb) {
            stream_.next_layer().async_connect(ep, cb);
        });
        if (tls_) {
            run_checked("TLS handshake", [&](auto cb) {
                stream_.async_handshake(asio::ssl::stream_base::client, cb);
            });
        }
    }
    void send(std::string_view bytes) {
        run_checked("write", [&](auto cb) {
            auto done = [cb](asio::error_code ec, std::size_t) {
                cb(ec);
            };
            tls_ ? asio::async_write(stream_, asio::buffer(bytes), done) : asio::async_write(stream_.next_layer(), asio::buffer(bytes), done);
        });
    }
    std::string read_until(std::string_view marker, std::chrono::milliseconds timeout = 2s) {
        std::string out;
        std::array<char, 16384> buf{};
        for (const auto deadline = clock_type::now() + timeout; clock_type::now() < deadline;) {
            asio::error_code ec;
            std::size_t n = 0;
            bool read = false;
            auto done = [&](asio::error_code err, std::size_t count) {
                ec = err;
                n = count;
                read = true;
            };
            tls_ ? stream_.async_read_some(asio::buffer(buf), done) : stream_.next_layer().async_read_some(asio::buffer(buf), done);
            const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - clock_type::now());
            const bool ok = wait_for(read, (std::max)(rem, 0ms));
            out.append(buf.data(), n);
            if ((!marker.empty() && out.find(marker) != std::string::npos) || !ok || ec) {
                return out;
            }
        }
        return out;
    }
    void half_close() {
        asio::error_code ec;
        stream_.next_layer().shutdown(asio::ip::tcp::socket::shutdown_send, ec);
    }
    void end_requests() {
        if (!tls_) {
            half_close();
            return;
        }
        asio::cancellation_signal cancel;
        bool completed = false;
        asio::error_code ec;
        stream_.async_shutdown(asio::bind_cancellation_slot(cancel.slot(), [&](asio::error_code err) {
            ec = err;
            completed = true;
        }));
        io_.restart();
        io_.run_for(20ms);
        if (!completed) {
            cancel.emit(asio::cancellation_type::terminal);
            wait_for(completed, 2s);
        }
        if ((SSL_get_shutdown(stream_.native_handle()) & SSL_SENT_SHUTDOWN) == 0) {
            throw std::runtime_error("TLS close_notify not sent");
        }
    }
    void request_key_update() {
        if (SSL_key_update(stream_.native_handle(), SSL_KEY_UPDATE_REQUESTED) != 1) {
            throw std::runtime_error("TLS key update failed");
        }
    }
    void close(bool notify = false, bool reset = false) {
        if (notify && tls_) {
            end_requests();
        }
        asio::error_code ec;
        if (reset) {
            stream_.next_layer().set_option(asio::socket_base::linger(true, 0), ec);
        }
        stream_.next_layer().close(ec);
    }

private:
    template <typename fn_type>
    void run_checked(const char* op, fn_type&& start) {
        bool done = false;
        asio::error_code ec;
        start([&](asio::error_code err) {
            ec = err;
            done = true;
        });
        if (!wait_for(done, 2s)) {
            throw std::runtime_error(std::string("disconnect ") + op + " timed out");
        }
        if (ec) {
            throw std::system_error(ec);
        }
    }
    bool wait_for(bool& done, std::chrono::milliseconds timeout) {
        io_.restart();
        io_.run_for(timeout);
        if (done) {
            return true;
        }
        asio::error_code ec;
        stream_.next_layer().close(ec);
        io_.restart();
        io_.run();
        return false;
    }
    asio::io_context& io_;
    asio::ssl::context ctx_;
    asio::ssl::stream<asio::ip::tcp::socket> stream_;
    bool tls_;
};

std::string event_req(std::string_view mode) {
    return "GET /disconnect/events?mode=" + std::string(mode) + " HTTP/1.1\r\nHost: localhost\r\n\r\n";
}

#ifdef __linux__
std::size_t fd_count() {
    std::error_code ec;
    std::size_t n = 0;
    for (std::filesystem::directory_iterator it("/proc/self/fd", ec), end; !ec && it != end; it.increment(ec)) {
        ++n;
    }
    return n;
}
#endif

}  // namespace

TEST(Ruvia, http1_retried_body_reads_do_not_extend_connection_deadlines) {
    class retry_controller final {
    public:
        static void routes(ruvia::routes& r) {
            r.post("/retry", &retry_controller::retry);
        }

    private:
        ruvia::task<ruvia::http_response> retry(ruvia::buffered_context& c) {
            const bool buffered = c.request().query("buffered").has_value();
            for (int i = 0; i < 100; ++i) {
                try {
                    if (buffered) {
                        (void)co_await c.body().read_text({.timeout_ = 30ms});
                    } else {
                        (void)co_await c.body().stream().read({.timeout_ = 30ms});
                    }
                    break;
                } catch (const std::system_error& error) {
                    if (error.code() != std::errc::timed_out) {
                        throw;
                    }
                }
            }
            co_return ruvia::response::text("unexpected");
        }
    };
    asio::io_context io;
    for (const bool buffered : {false, true}) {
        ruvia::test::standalone_server_runner server(
            [](ruvia::router& router) {
            router.controller<retry_controller>();
        },
            {.server_ = {.connection_scan_interval_ = 5ms, .request_body_timeout_ = buffered ? 10s : 150ms, .body_completion_timeout_ = buffered ? 150ms : 10s}});
        peer client(io, server.endpoint(), false);
        client.send(buffered ? "POST /retry?buffered=1 HTTP/1.1\r\nHost: localhost\r\nContent-Length: 1\r\nExpect: 100-continue\r\n\r\n" : "POST /retry HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\nExpect: 100-continue\r\n\r\n");
        ASSERT_TRUE(client.read_until("\r\n\r\n").starts_with("HTTP/1.1 100 "));
        ruvia::test::wait_until([&server] {
            return server.stats().active_connections_ == 0;
        }, 1500ms);
        EXPECT_TRUE(client.read_until({}).empty());
        server.finish();
    }
}

TEST(Ruvia, http1_handler_timeout_closes_buffered_and_truncates_committed_streams) {
    std::atomic<int> cancelled{};
    ruvia::test::standalone_server_runner server([&cancelled](ruvia::router& router) {
        class timeout_controller final {
        public:
            static void routes(ruvia::routes& r) {
                r.get("/buffered", &timeout_controller::buffered);
                r.get("/stream", &timeout_controller::stream);
            }

        private:
            ruvia::task<ruvia::http_response> buffered(ruvia::buffered_context& c) {
                if (co_await ruvia::sleep_for(c.worker(), 3s, c.stop_token()) == ruvia::sleep_status::cancelled) {
                    ++*c.state().get<std::atomic<int>*>();
                }
                co_return ruvia::response::text("late");
            }
            ruvia::task<void> stream(ruvia::stream_context& c) {
                if (auto writer = co_await c.response().stream_text().commit()) {
                    co_await writer->write("started");
                    if (co_await ruvia::sleep_for(c.worker(), 3s, c.stop_token()) == ruvia::sleep_status::cancelled) {
                        ++*c.state().get<std::atomic<int>*>();
                    }
                }
            }
        };
        router.use(ruvia::test::provide_state{&cancelled});
        router.controller<timeout_controller>();
    }, {.server_ = {.handler_timeout_ = 100ms}});
    asio::io_context io;
    peer buffered(io, server.endpoint(), false), stream(io, server.endpoint(), false);
    buffered.send("GET /buffered HTTP/1.1\r\nHost: localhost\r\n\r\n");
    stream.send("GET /stream HTTP/1.1\r\nHost: localhost\r\n\r\n");
    EXPECT_TRUE(buffered.read_until({}).empty());
    const auto wire = stream.read_until({});
    EXPECT_TRUE(wire.starts_with("HTTP/1.1 200 ") && wire.find("started") != std::string::npos);
    EXPECT_FALSE(wire.ends_with("\r\n0\r\n\r\n"));
    ruvia::test::wait_until([&cancelled] {
        return cancelled.load() == 2;
    }, 1s);
}

TEST(Ruvia, http1_handler_timeout_ends_at_sse_commit_or_successful_upgrade) {
    static constexpr auto budget = 100ms;
    ruvia::test::standalone_server_runner server([](ruvia::router& router) {
        class events_controller final {
        public:
            static void routes(ruvia::routes& r) {
                r.get("/events", &events_controller::events);
                r.websocket("/ws", &events_controller::ws);
                r.connect("live.test:443", &events_controller::tunnel);
            }

        private:
            ruvia::task<void> events(ruvia::stream_context& c) {
                const auto stop = c.stop_token();
                const auto services = c.worker_services();
                EXPECT_TRUE(services.handler_deadline().deadline().has_value());
                if (auto writer = co_await c.response().stream_sse().commit()) {
                    EXPECT_FALSE(services.handler_deadline().deadline().has_value());
                    EXPECT_EQ(co_await writer->sleep(2 * budget, stop), ruvia::sleep_status::elapsed);
                    co_await writer->write({.data_ = "live"});
                }
            }
            ruvia::task<void> ws(ruvia::upgraded_context& c, ruvia::websocket& ws) {
                EXPECT_EQ(co_await ruvia::sleep_for(c.worker(), 2 * budget, c.stop_token()), ruvia::sleep_status::elapsed);
                EXPECT_TRUE((co_await ws.text("live")).has_value());
            }
            ruvia::task<void> tunnel(ruvia::upgraded_context& c, ruvia::http_tunnel& tunnel) {
                EXPECT_EQ(co_await ruvia::sleep_for(c.worker(), 2 * budget, c.stop_token()), ruvia::sleep_status::elapsed);
                EXPECT_TRUE((co_await tunnel.write("live")).has_value());
            }
        };
        router.controller<events_controller>();
    }, {.server_ = {.connection_scan_interval_ = 5ms, .handler_timeout_ = budget}});

    asio::io_context io;
    peer events(io, server.endpoint(), false), ws(io, server.endpoint(), false), tunnel(io, server.endpoint(), false);
    events.send("GET /events HTTP/1.1\r\nHost: localhost\r\n\r\n");
    ws.send("GET /ws HTTP/1.1\r\nHost: localhost\r\nConnection: Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n");
    tunnel.send("CONNECT live.test:443 HTTP/1.1\r\nHost: live.test:443\r\n\r\n");
    const auto expect_live = [](peer& client, std::string_view status, std::string_view marker) {
        const auto response = client.read_until(marker);
        EXPECT_TRUE(response.starts_with(status));
        EXPECT_NE(response.find(marker), std::string::npos);
    };
    expect_live(events, "HTTP/1.1 200 ", "data: live");
    expect_live(ws, "HTTP/1.1 101 ", "\x81\x04live");
    expect_live(tunnel, "HTTP/1.1 200 ", "\r\n\r\nlive");
}

TEST(Ruvia, http1_stream_peer_close_stops_request_and_recycles_connections) {
    ruvia::test::tls_identity id("localhost");
    const auto key = id.private_key_file();
    asio::io_context io;
    ruvia::test::tcp_port_reservation plain_res(io), tls_res(io);
    const auto plain_ep = plain_res.endpoint(), tls_ep = tls_res.endpoint();
    const auto ctrs = std::make_shared<counters>();

    ruvia::worker_pool pool({.worker_count_ = 2});
    pool.start();
    const std::array<ruvia::worker_ref, 2> loops{pool.worker(0), pool.worker(1)};
    ruvia::http_server_group group(
        loops,
        [ctrs](const ruvia::worker_ref& worker) -> ruvia::http_server_callbacks {
        auto r = std::make_shared<ruvia::router>(worker);
        register_routes(*r, ctrs);
        r->freeze();
        return {.request_stream_ = [r](ruvia::request_stream& s) {
            return r->dispatch(s);
        }};
    },
        {.idle_timeout_ = 15s, .connection_scan_interval_ = 5ms, .write_timeout_ = 150ms});
    group.append_listener({.address_ = "127.0.0.1", .service_ = ruvia::mixed_http_service{.http_port_ = plain_ep.port(), .https_ = {.port_ = tls_ep.port(), .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.identity_ = {.source_ = ruvia::tls_identity_files{.certificate_chain_file_ = id.ca_file_, .private_key_file_ = key}}}}}, .dispatch_ = ruvia::http_dispatch::request_stream}}});

    const auto wait_idle = [&](std::chrono::milliseconds limit = 2s) {
        ruvia::test::wait_until([&] {
            return group.stats().active_connections_ == 0;
        }, limit);
    };

    const auto loop0 = pool.worker(0);
    loop0.submit(group.start(loop0)).take_value().take_value();
    std::exception_ptr err;
    try {
        for (const bool tls : {false, true}) {
            const auto ep = tls ? tls_ep : plain_ep;
            // 1. Peer close (FIN / TLS close_notify / RST) wakes stop_token and writer.sleep().
            for (const auto& [mode, notify, reset] : std::array<std::tuple<std::string_view, bool, bool>, 4>{{{"token", false, false}, {"token", true, false}, {"token", false, true}, {"writer", false, false}}}) {
                if (notify && !tls) {
                    continue;
                }
                peer c(io, ep, tls);
                const auto cb = ctrs->cancelled.load(), xcb = ctrs->ctx_cancelled.load();
                c.send(event_req(mode));
                EXPECT_NE(c.read_until("data: first").find("data: first"), std::string::npos);
                c.close(notify, reset);
                ruvia::test::wait_until([&] {
                    return ctrs->cancelled.load() == cb + 1;
                }, 2s);
                EXPECT_EQ(ctrs->ctx_cancelled.load(), xcb + 1);
                wait_idle();
            }
            // 2. Deferred body, early-commit body + cancel, POST SSE, and pipelined request blocked after early commit.
            {
                peer bc(io, ep, tls);
                const auto cb = ctrs->body_complete.load();
                bc.send("GET /disconnect/body HTTP/1.1\r\nHost: localhost\r\nContent-Length: 11\r\nConnection: close\r\n\r\n");
                std::this_thread::sleep_for(20ms);
                bc.send("hello-world");
                EXPECT_TRUE(bc.read_until("0\r\n\r\n").find("hello-world") != std::string::npos && ctrs->body_complete.load() == cb + 1);

                peer wc(io, ep, tls);
                const auto bcb = ctrs->body_cancelled.load();
                wc.send("GET /disconnect/body?early=1&wait=1 HTTP/1.1\r\nHost: localhost\r\nContent-Length: 11\r\n\r\n");
                EXPECT_NE(wc.read_until("early").find("early"), std::string::npos);
                wc.send("hello-world");
                EXPECT_NE(wc.read_until("hello-world").find("hello-world"), std::string::npos);
                wc.close();
                ruvia::test::wait_until([&] {
                    return ctrs->body_cancelled.load() == bcb + 1;
                }, 2s);

                peer pc(io, ep, tls);
                pc.send("POST /disconnect/post-sse HTTP/1.1\r\nHost: localhost\r\nContent-Length: 10\r\nConnection: close\r\n\r\n{\"id\":\"1\"}");
                const auto po = pc.read_until("0\r\n\r\n");
                EXPECT_TRUE(po.find("text/event-stream") != std::string::npos && po.find("data: {\"id\":\"1\"}") != std::string::npos);

                peer ec(io, ep, tls);
                ec.send("GET /disconnect/body?early=1 HTTP/1.1\r\nHost: localhost\r\nContent-Length: 11\r\n\r\n");
                EXPECT_NE(ec.read_until("early").find("early"), std::string::npos);
                ec.send("hello-worldGET /disconnect/health HTTP/1.1\r\nHost: localhost\r\n\r\n");
                const auto eo = ec.read_until({});
                EXPECT_TRUE(eo.find("hello-world") != std::string::npos && eo.find("healthy") == std::string::npos);
                wait_idle();
            }
            // 3. Pipelined large upload + TLS key update + pipelined half-close + TLS truncation + single-stream FIN.
            {
                const auto pb = ctrs->pipe_cancelled.load();
                peer c(io, ep, tls);
                c.send("GET /disconnect/pipeline HTTP/1.1\r\nHost: localhost\r\n\r\n");
                EXPECT_NE(c.read_until("pipeline-first").find("pipeline-first"), std::string::npos);
                if (tls) {
                    c.request_key_update();
                }
                const std::string payload(256 * 1024, 'p');
                const auto split = tls ? payload.size() / 2 : payload.size();
                c.send("POST /disconnect/echo HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\nContent-Length: " + std::to_string(payload.size()) + "\r\n\r\n" + payload.substr(0, split));
                std::string out;
                if (tls) {
                    out = c.read_until("pipeline-last");
                    c.send(std::string_view(payload).substr(split));
                }
                out += c.read_until({}, 3s);
                EXPECT_TRUE(out.find("pipeline-last") != std::string::npos && out.ends_with(payload) && ctrs->pipe_cancelled.load() == pb);
            }
            {
                const auto pb = ctrs->pipe_cancelled.load();
                peer c(io, ep, tls);
                c.send("GET /disconnect/pipeline HTTP/1.1\r\nHost: localhost\r\n\r\n");
                EXPECT_NE(c.read_until("pipeline-first").find("pipeline-first"), std::string::npos);
                c.send("GET /disconnect/pipeline?wait=1 HTTP/1.1\r\nHost: localhost\r\n\r\nGET /disconnect/health HTTP/1.1\r\nHost: localhost\r\n\r\n");
                c.end_requests();
                const auto out = c.read_until({}, 3s);
                const auto f = out.find("pipeline-last"), w = out.find("wait-last"), h = out.find("healthy");
                EXPECT_TRUE(f != std::string::npos && w != std::string::npos && h != std::string::npos && f < w && w < h && ctrs->pipe_cancelled.load() == pb);
            }
            if (tls) {
                peer trunc(io, ep, true);
                trunc.send("GET /disconnect/slow HTTP/1.1\r\nHost: localhost\r\n\r\nGET /disconnect/pipeline?wait=1 HTTP/1.1\r\nHost: localhost\r\n\r\n");
                std::string out = trunc.read_until("wait-first");
                trunc.half_close();
                out += trunc.read_until({}, 3s);
                EXPECT_TRUE(out.find("slow-done") != std::string::npos && out.find("wait-first") != std::string::npos && out.find("wait-last") == std::string::npos);
            }
            {
                peer single(io, ep, tls);
                const auto cb = ctrs->cancelled.load(), xcb = ctrs->ctx_cancelled.load();
                single.send(event_req("token"));
                EXPECT_NE(single.read_until("data: first").find("data: first"), std::string::npos);
                single.end_requests();
                ruvia::test::wait_until([&] {
                    return ctrs->cancelled.load() == cb + 1;
                }, 2s);
                EXPECT_TRUE(ctrs->ctx_cancelled.load() == xcb + 1 && single.read_until("0\r\n\r\n", 400ms).find("0\r\n\r\n") == std::string::npos);
                single.close();
            }
            wait_idle();
            // 4. A stalled ordinary response holds the snapshot until reset or timeout.
            for (const bool reset : {true, false}) {
                peer stalled(io, ep, tls);
                const auto released = ctrs->released_snapshots.load();
                stalled.send("GET /disconnect/segments HTTP/1.1\r\nHost: localhost\r\n\r\n");
                EXPECT_NE(stalled.read_until("start:ss").find("start:ss"), std::string::npos);
                EXPECT_EQ(ctrs->released_snapshots.load(), released);
                if (reset) {
                    stalled.close(false, true);
                }
                wait_idle();
                EXPECT_EQ(ctrs->released_snapshots.load(), released + 1);
            }
            // Write timeout on stream, WebSocket, and CONNECT.
            {
                // The handler starts reading the missing request byte while
                // its response write is stalled. Only the write expires here.
                peer duplex(io, ep, tls);
                duplex.send("POST /disconnect/duplex HTTP/1.1\r\nHost: localhost\r\nContent-Length: 1\r\n\r\n");
                EXPECT_NE(duplex.read_until("dddd").find("dddd"), std::string::npos);
                wait_idle();
            }
            for (const std::string_view mode : {"write", "timeout"}) {
                peer r(io, ep, tls);
                const auto wb = ctrs->write_entered.load();
                r.send(event_req(mode));
                EXPECT_NE(r.read_until("data: first").find("data: first"), std::string::npos);
                ruvia::test::wait_until([&] {
                    return ctrs->write_entered.load() == wb + 1;
                }, 2s);
                if (mode == "timeout") {
                    wait_idle();
                }
                r.close(false, true);
                wait_idle();
            }
            for (const std::string_view upg : {"GET /disconnect/ws-stall HTTP/1.1\r\nHost: localhost\r\nConnection: Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n", "CONNECT stall.test:443 HTTP/1.1\r\nHost: stall.test:443\r\n\r\n"}) {
                peer st(io, ep, tls);
                const auto wb = ctrs->stalled_writes.load(), fb = ctrs->stalled_failures.load();
                st.send(upg);
                EXPECT_TRUE(st.read_until("\r\n\r\n").starts_with(upg.starts_with("GET") ? "HTTP/1.1 101 " : "HTTP/1.1 200 "));
                ruvia::test::wait_until([&] {
                    return ctrs->stalled_writes.load() == wb + 1;
                }, 2s);
                wait_idle(5s);
                ruvia::test::wait_until([&] {
                    return ctrs->stalled_failures.load() == fb + 1;
                }, 2s);
                st.close(false, true);
            }
        }
#if defined(RUVIA_ENABLE_HTTP2)
        for (const bool tunnel : {false, true}) {
            peer st(io, plain_ep, false);
            const auto wb = ctrs->stalled_writes.load(), fb = ctrs->stalled_failures.load();
            st.send(http2_stalled_request(tunnel));
            if (tunnel) {
                ruvia::test::wait_until([&] {
                    return ctrs->stalled_writes.load() == wb + 1;
                }, 2s);
            }
            wait_idle(5s);
            if (tunnel) {
                ruvia::test::wait_until([&] {
                    return ctrs->stalled_failures.load() == fb + 1;
                }, 2s);
            }
            st.close(false, true);
        }
#endif
        // 5. Explicit stop_source, FD recycle stress, recovery, and stop-vs-EOF race.
        {
            peer exp(io, plain_ep, false);
            const auto eb = ctrs->cancelled.load(), ecb = ctrs->ctx_cancelled.load();
            exp.send(event_req("explicit"));
            EXPECT_NE(exp.read_until("data: first").find("data: first"), std::string::npos);
            ctrs->explicit_stop.request_stop();
            ruvia::test::wait_until([&] {
                return ctrs->cancelled.load() == eb + 1;
            }, 2s);
            EXPECT_EQ(ctrs->ctx_cancelled.load(), ecb);
            exp.close();
            wait_idle();
        }
#ifdef __linux__
        const auto fd_base = fd_count();
#endif
        std::size_t peak = 0;
        constexpr std::size_t batch = 16;
        for (std::size_t b = 0; b < 4; ++b) {
            std::vector<std::unique_ptr<peer>> cls;
            for (std::size_t i = 0; i < batch; ++i) {
                auto cl = std::make_unique<peer>(io, plain_ep, false);
                cl->send(event_req("token"));
                EXPECT_NE(cl->read_until("data: first").find("data: first"), std::string::npos);
                cls.push_back(std::move(cl));
            }
            peak = (std::max)(peak, group.stats().active_connections_);
            const auto cb = ctrs->cancelled.load(), xcb = ctrs->ctx_cancelled.load();
            for (auto& cl : cls) {
                cl->close();
            }
            wait_idle();
            EXPECT_TRUE(ctrs->cancelled.load() == cb + batch && ctrs->ctx_cancelled.load() == xcb + batch);
        }
        EXPECT_EQ(peak, batch);
#ifdef __linux__
        EXPECT_LE(fd_count(), fd_base);
#endif
        {
            peer rec(io, plain_ep, false);
            rec.send("GET /disconnect/health HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
            EXPECT_NE(rec.read_until("healthy").find("healthy"), std::string::npos);
            rec.close();
            wait_idle();
        }
        {
            peer stopping(io, plain_ep, false);
            const auto fb = ctrs->finished.load();
            stopping.send(event_req("token"));
            EXPECT_NE(stopping.read_until("data: first").find("data: first"), std::string::npos);
            group.request_stop();
            stopping.close();
            ruvia::test::wait_until([&] {
                return ctrs->finished.load() == fb + 1;
            }, 2s);
        }
    } catch (...) {
        err = std::current_exception();
    }
    loop0.submit(group.shutdown(loop0)).take_value().take_value();
    const auto stats = group.stats();
    pool.request_stop();
    pool.join();
    EXPECT_TRUE(ctrs->errors.load() == 0U && stats.connections_refused_ == 0U && stats.connection_failures_ == 0U && stats.accept_failures_ == 0U && stats.worker_failures_ == 0U);
    if (err) {
        std::rethrow_exception(err);
    }
}

}  // namespace stream_disconnect_test
