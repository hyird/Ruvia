#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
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
#include "ruvia/context.h"
#include "ruvia/http_server.h"
#include "ruvia/middleware.h"
#include "ruvia/router.h"
#include "ruvia/routes.h"
#include "ruvia/security_middleware.h"
#include "ruvia/session.h"
#include "ruvia/streaming.h"
#include "worker_task_fixture.h"

namespace response_policy_tests {
using namespace std::chrono_literals;

struct access_entry final {
    std::string method_{}, path_{};
    ruvia::http_status_code status_;
};

std::mutex access_mutex, raw_body_mutex;
std::vector<access_entry> access_entries{};
std::atomic<bool> head_loop_ok{false}, read_after_write_done{false};
std::string read_after_write_body{};

std::vector<access_entry> take_access_entries() {
    std::lock_guard lock(access_mutex);
    return std::exchange(access_entries, {});
}

class connect_denying_mw final {
public:
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next&) {
        co_await c.response().respond_error({.status_ = ruvia::http_status::forbidden, .message_ = "denied"});
    }
};

class noop_session_store final : public ruvia::session_store {
public:
    ruvia::task<std::optional<std::string>> load(std::string, ruvia::operation_options) override {
        co_return std::nullopt;
    }
    ruvia::task<bool> save(std::string, std::string, std::chrono::seconds, ruvia::operation_options) override {
        co_return true;
    }
    ruvia::task<bool> update(std::string, std::string, std::chrono::seconds, ruvia::operation_options) override {
        co_return true;
    }
    ruvia::task<bool> rotate(std::string, std::string, std::string, std::chrono::seconds, ruvia::operation_options) override {
        co_return true;
    }
    ruvia::task<bool> destroy(std::string, ruvia::operation_options) override {
        co_return true;
    }
};

class noop_session_mw final {
public:
    noop_session_mw() :
        inner_(std::make_shared<noop_session_store>()) {}
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next) {
        return inner_.invoke(c, next);
    }

private:
    ruvia::session_middleware inner_;
};

class session_clearing_mw final {
public:
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next) {
        ruvia::session(c).clear();
        co_await next();
    }
};

class exception_converting_mw final {
public:
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next) {
        bool convert = false;
        try {
            co_await next();
        } catch (...) {
            if (c.response().committed()) {
                throw;
            }
            convert = true;
        }
        if (convert) {
            co_await c.response().respond_error({.status_ = ruvia::http_status::internal_server_error, .message_ = "converted"});
        }
    }
};

class response_policy_routes final {
public:
    ruvia::task<void> stream(ruvia::stream_context& c) {
        if (c.request().query("fail").has_value()) {
            const std::array h{ruvia::http_header_view{"Content-Range", "bytes 0-2/10"}};
            (void)c.response().stream({.headers_ = h});
            auto err = [&c] {
                const std::string val = "owned before the error task starts";
                const std::array extra{ruvia::http_header_view{"X-Error", val}, ruvia::http_header_view{"X-Reason", "conflict"}};
                return c.response().invoke_error({.status_ = ruvia::http_status::conflict}, {.headers_ = extra});
            }();
            (void)co_await c.response().send(co_await std::move(err));
            co_return;
        }
        if (auto writer = co_await c.response().stream().commit()) {
            co_await writer->write("chunk");
        }
    }
    ruvia::task<void> stream_fail_after_commit(ruvia::stream_context& c) {
        auto out = co_await c.response().stream_text().commit();
        if (!out || !c.response().committed()) {
            co_return;
        }
        co_await out->write("partial");
        throw std::runtime_error("failed after commit");
    }
    ruvia::task<void> head_loop(ruvia::stream_context& c) {
        const auto status = c.request().query("not-modified").has_value() ? std::optional(ruvia::http_status::not_modified) : std::nullopt;
        auto out = co_await c.response().stream_text({.status_ = status}).commit();
        head_loop_ok = !out && c.response().committed() && !c.stop_token().stop_requested();
        if (out) {
            co_await std::move(*out).finish();
        }
    }
    ruvia::task<void> head_read_after_write(ruvia::stream_context& c) {
        if (auto out = co_await c.response().stream_text().commit()) {
            co_await out->write("first");
        }
        const auto body = co_await c.body().read_text();
        {
            std::lock_guard lock(raw_body_mutex);
            read_after_write_body.assign(body);
        }
        read_after_write_done = true;
    }
    ruvia::task<void> trailer_stream(ruvia::stream_context& c) {
        const std::array th{ruvia::http_header_view{"Trailer", "X-Complete"}};
        auto out = co_await c.response().stream_text({.headers_ = th}).commit();
        if (!out) {
            co_return;
        }
        co_await out->write("body");
        const std::array trailers{ruvia::http_header_view{"X-Complete", "yes"}};
        co_await std::move(*out).finish(trailers);
    }
    ruvia::task<void> duplicate_etag(ruvia::stream_context& c) {
        constexpr std::array headers{ruvia::http_header_view{"ETag", "\"head\""}};
        constexpr std::array trailers{ruvia::http_header_view{"etag", "\"tail\""}};
        auto head = c.response().stream_text({.headers_ = headers});
        if (c.request().query("commit")) {
            if (auto writer = co_await std::move(head).commit()) {
                co_await writer->write("partial");
                co_await std::move(*writer).finish(trailers);
            }
        } else {
            co_await std::move(head).finish(trailers);
        }
    }
    ruvia::task<ruvia::http_response> plain(ruvia::buffered_context&) {
        co_return ruvia::response::text("plain");
    }
    ruvia::task<void> websocket(ruvia::upgraded_context&, ruvia::websocket&) {
        co_return;
    }
    ruvia::task<void> tunnel(ruvia::upgraded_context&, ruvia::http_tunnel& t) {
        ruvia::http_client_test::check_client(co_await t.finish());
    }
};

std::optional<std::string> exchange_http(const asio::ip::tcp::endpoint& ep, std::string_view req) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    asio::ip::tcp::socket sock(io);
    sock.connect(ep);
    asio::write(sock, asio::buffer(req));
    std::string out;
    bool closed = false;
    asio::async_read_until(sock, asio::dynamic_buffer(out), "\r\n\r\n", [&](const std::error_code& ec, std::size_t) {
        if (ec) {
            closed = true;
            return;
        }
        if (out.starts_with("HTTP/1.1 101 ") || (req.starts_with("CONNECT ") && out.starts_with("HTTP/1.1 2"))) {
            std::error_code ignored;
            sock.shutdown(asio::ip::tcp::socket::shutdown_send, ignored);
        }
        asio::async_read(sock, asio::dynamic_buffer(out), [&closed](const std::error_code&, std::size_t) {
            closed = true;
        });
    });
    io.run_for(5s);
    return closed ? std::optional(std::move(out)) : std::nullopt;
}

std::string lower_head(std::string_view resp) {
    std::string h(resp.substr(0, resp.find("\r\n\r\n")));
    std::ranges::transform(h, h.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return h;
}

TEST(Ruvia, cors_middleware_enforces_one_dynamic_decision_at_stream_commit) {
    std::atomic<unsigned> calls{};
    ruvia::test::standalone_server_runner server([&](ruvia::router& router) {
        router.use<ruvia::cors_middleware>(ruvia::http_cors_policy_options{}, [&calls](std::string_view origin) {
            ++calls;
            return origin == "https://app.test";
        });
        struct stream_controller final {
            static void routes(ruvia::routes& r) {
                r.get("/stream", [](ruvia::stream_context& c) -> ruvia::task<void> {
                    c.response().overrides().header("Access-Control-Allow-Origin", "*");
                    c.response().overrides().header("Access-Control-Allow-Credentials", "true");
                    if (auto writer = co_await c.response().stream().commit()) {
                        co_await writer->write("data");
                    }
                });
            }
        };
        router.controller<stream_controller>();
    });
    for (const bool allowed : {true, false}) {
        const auto response = exchange_http(server.endpoint(), std::string("GET /stream HTTP/1.1\r\nHost: localhost\r\nOrigin: ") + (allowed ? "https://app.test" : "https://other.test") + "\r\nConnection: close\r\n\r\n");
        ASSERT_TRUE(response && response->starts_with("HTTP/1.1 200 ") && response->find("data") != std::string::npos);
        const auto head = lower_head(*response);
        EXPECT_EQ(head.find("\r\naccess-control-allow-origin: https://app.test") != std::string::npos, allowed);
        EXPECT_EQ(head.find("\r\naccess-control-allow-origin: *"), std::string::npos);
        EXPECT_EQ(head.find("\r\naccess-control-allow-credentials:"), std::string::npos);
        EXPECT_NE(head.find("\r\nvary: origin"), std::string::npos);
    }
    server.finish();
    EXPECT_EQ(calls.load(), 2U);
}

TEST(Ruvia, http1_response_policy_cors_trailers_head_304_connect_and_access_log) {
    ruvia::test::standalone_server_runner server(
        [](ruvia::router& router) {
        router.use<ruvia::cors_middleware>(ruvia::http_cors_policy_options{.allowed_origins_ = ruvia::cors_origins{}.any(), .allowed_headers_ = ruvia::cors_request_headers::reflect()});
        struct policy_stream_controller final {
            static void routes(ruvia::routes& r) {
                r.get("/policy-stream", &response_policy_routes::stream);
                r.get("/policy-secure-stream", &response_policy_routes::stream, ruvia::security_headers_middleware{});
                r.get("/policy-trailer-stream", &response_policy_routes::trailer_stream);
                r.get("/duplicate-etag", &response_policy_routes::duplicate_etag);
                r.get("/policy-plain", &response_policy_routes::plain);
                r.get("/policy-head-loop", &response_policy_routes::head_loop);
                r.get("/policy-head-read-after-write", &response_policy_routes::head_read_after_write);
                r.get("/policy-head-convert", &response_policy_routes::stream, exception_converting_mw{});
                r.get("/policy-stream-fail-after-commit", &response_policy_routes::stream_fail_after_commit, exception_converting_mw{});
                r.websocket("/policy-websocket", &response_policy_routes::websocket);
                r.connect("policy-target.test:443", &response_policy_routes::tunnel);
                r.connect("denied-target.test:443", &response_policy_routes::tunnel, connect_denying_mw{});
                r.connect("session-target.test:443", &response_policy_routes::tunnel, noop_session_mw{}, session_clearing_mw{});
            }
        };
        router.controller<policy_stream_controller>();
    },
        {.server_ = {.connection_scan_interval_ = 5ms}, .callbacks_ = {.access_ = [](const ruvia::access_log_record& rec) noexcept {
        try {
            std::lock_guard lock(access_mutex);
            access_entries.push_back({std::string(rec.method()), std::string(rec.path()), rec.status()});
        } catch (...) {
        }
    }}});
    const auto ep = server.endpoint();

    // 1. CORS + Vary, HTTP/1.0 vs 1.1 trailers, security headers + error response override.
    for (const bool valid : {true, false}) {
        const auto resp = exchange_http(ep, std::string("GET /policy-stream HTTP/1.1\r\nHost: localhost\r\nOrigin: ") + (valid ? "https://client.test" : "https://client.test/path") + "\r\nConnection: close\r\n\r\n");
        ASSERT_TRUE(resp && resp->starts_with("HTTP/1.1 200 "));
        const auto h = lower_head(*resp);
        EXPECT_TRUE((h.find("\r\naccess-control-allow-origin: *\r\n") != std::string::npos) == valid && h.find("\r\nvary: origin\r\n") != std::string::npos && resp->find("chunk") != std::string::npos);
    }
    const auto h10 = exchange_http(ep, "GET /policy-trailer-stream HTTP/1.0\r\nHost: localhost\r\n\r\n");
    const auto h11 = exchange_http(ep, "GET /policy-trailer-stream HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    EXPECT_TRUE(h10 && lower_head(*h10).find("\r\ntrailer:") == std::string::npos && h10->ends_with("\r\n\r\nbody"));
    EXPECT_TRUE(h11 && lower_head(*h11).find("\r\ntrailer: x-complete") != std::string::npos && h11->ends_with("0\r\nX-Complete: yes\r\n\r\n"));
    const auto before = exchange_http(ep, "GET /duplicate-etag HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    ASSERT_TRUE(before && before->starts_with("HTTP/1.1 500 "));
    EXPECT_EQ(before->find("\"head\""), std::string::npos);
    const auto after = exchange_http(ep, "GET /duplicate-etag?commit=1 HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    ASSERT_TRUE(after && after->starts_with("HTTP/1.1 200 "));
    EXPECT_NE(lower_head(*after).find("\r\netag: \"head\"\r\n"), std::string::npos);
    EXPECT_TRUE(after->ends_with("partial\r\n"));
    for (const std::string_view req : {"GET /policy-secure-stream HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n", "HEAD /policy-secure-stream HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n", "GET /policy-secure-stream?fail HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"}) {
        const auto out = exchange_http(ep, req);
        EXPECT_TRUE(out && out->find("X-Frame-Options: DENY\r\n") != std::string::npos && out->find("Content-Range:") == std::string::npos);
        if (req.find("?fail") != std::string_view::npos) {
            EXPECT_TRUE(out->find("X-Error: owned before the error task starts\r\n") != std::string::npos && out->find("X-Reason: conflict\r\n") != std::string::npos);
        }
    }

    // 2. HEAD/304 stream commit, WS HEAD 405, error conversion, post-commit throw, and HEAD read-after-write.
    const auto piped = exchange_http(ep, "HEAD /policy-stream HTTP/1.1\r\nHost: localhost\r\nOrigin: https://client.test\r\n\r\nHEAD /policy-trailer-stream HTTP/1.1\r\nHost: localhost\r\n\r\nGET /policy-plain HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    EXPECT_TRUE(piped && piped->starts_with("HTTP/1.1 200 ") && piped->find("chunk") == std::string::npos && piped->find("body") == std::string::npos && piped->ends_with("\r\n\r\nplain"));
    const auto ws_head = exchange_http(ep, "HEAD /policy-websocket HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    EXPECT_TRUE(ws_head && ws_head->starts_with("HTTP/1.1 405 ") && lower_head(*ws_head).find("\r\nallow: get, options") != std::string::npos);

    head_loop_ok = false;
    const auto hloop = exchange_http(ep, "HEAD /policy-head-loop HTTP/1.1\r\nHost: localhost\r\n\r\nGET /policy-plain HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    EXPECT_TRUE(hloop && hloop->starts_with("HTTP/1.1 200 ") && hloop->ends_with("\r\n\r\nplain") && head_loop_ok);
    head_loop_ok = false;
    const auto nm = exchange_http(ep, "GET /policy-head-loop?not-modified HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    EXPECT_TRUE(nm && nm->starts_with("HTTP/1.1 304 ") && nm->ends_with("\r\n\r\n") && head_loop_ok);
    const auto conv = exchange_http(ep, "HEAD /policy-head-convert HTTP/1.1\r\nHost: localhost\r\n\r\nGET /policy-plain HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    EXPECT_TRUE(conv && conv->starts_with("HTTP/1.1 200 ") && conv->find("HTTP/1.1 500 ") == std::string::npos && conv->ends_with("\r\n\r\nplain"));
    const auto fail_after = exchange_http(ep, "GET /policy-stream-fail-after-commit HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    EXPECT_TRUE(fail_after && fail_after->starts_with("HTTP/1.1 200 ") && fail_after->find("partial") != std::string::npos && fail_after->find("0\r\n\r\n") == std::string::npos);
    {
        read_after_write_done = false;
        decltype(auto) io = ruvia::test::new_test_io_context();
        asio::ip::tcp::socket s(io);
        s.connect(ep);
        asio::write(s, asio::buffer(std::string_view("HEAD /policy-head-read-after-write HTTP/1.1\r\nHost: localhost\r\nContent-Length: 5\r\n\r\n")));
        std::string head;
        asio::read_until(s, asio::dynamic_buffer(head), "\r\n\r\n");
        EXPECT_TRUE(head.starts_with("HTTP/1.1 200 "));
        asio::write(s, asio::buffer(std::string_view("hello")));
    }
    ruvia::test::wait_until([] {
        return read_after_write_done.load();
    }, 3s);
    {
        std::lock_guard lock(raw_body_mutex);
        EXPECT_EQ(read_after_write_body, "hello");
    }

    // 3. CONNECT denial/smuggling close, session cookie clear, and access log ordering.
    for (const std::string_view auth : {"unrouted-target.test:443", "denied-target.test:443"}) {
        const auto out = exchange_http(ep, "CONNECT " + std::string(auth) + " HTTP/1.1\r\nHost: " + std::string(auth) + "\r\n\r\nGET /policy-plain HTTP/1.1\r\nHost: smuggled\r\n\r\n");
        EXPECT_TRUE(out && !out->starts_with("HTTP/1.1 2") && lower_head(*out).find("\r\nconnection: close") != std::string::npos && out->find("HTTP/1.1 ", 1) == std::string::npos);
    }
    const auto sess = exchange_http(ep, "CONNECT session-target.test:443 HTTP/1.1\r\nHost: session-target.test:443\r\n\r\n");
    EXPECT_TRUE(sess && sess->starts_with("HTTP/1.1 200 ") && lower_head(*sess).find("\r\nset-cookie: sid=;") != std::string::npos);

    (void)take_access_entries();
    EXPECT_TRUE(exchange_http(ep, "CONNECT policy-target.test:443 HTTP/1.1\r\nHost: policy-target.test:443\r\n\r\n").value_or("").starts_with("HTTP/1.1 200 "));
    EXPECT_TRUE(exchange_http(ep, "GET /policy-websocket HTTP/1.1\r\nHost: localhost\r\nConnection: Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n").value_or("").starts_with("HTTP/1.1 101 "));
    const auto pipe = exchange_http(ep, "GET /policy-plain HTTP/1.1\r\nHost: localhost\r\n\r\nHEAD /policy-plain HTTP/1.1\r\nHost: localhost\r\n\r\nGET /policy-missing HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    EXPECT_TRUE(pipe && pipe->starts_with("HTTP/1.1 200 "));
    server.finish();
    const auto log = take_access_entries();
    ASSERT_EQ(log.size(), 5U);
    EXPECT_TRUE(log[0].method_ == "CONNECT" && log[0].status_ == ruvia::http_status::ok && log[1].path_ == "/policy-websocket" && log[1].status_ == ruvia::http_status::switching_protocols && log[2].method_ == "GET" && log[3].method_ == "HEAD" && log[4].status_ == ruvia::http_status::not_found);
}

}  // namespace response_policy_tests
