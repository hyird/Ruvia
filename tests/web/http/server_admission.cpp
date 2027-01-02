#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <asio/buffer.hpp>
#include <asio/error.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/read.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>

#include "http_server_fixture.h"
#include "ruvia/context.h"
#include "ruvia/http_server.h"
#include "ruvia/rate_limiting.h"
#include "ruvia/router.h"
#include "ruvia/routes.h"
#include "ruvia/streaming.h"
#include "worker_task_fixture.h"

namespace server_admission_tests {

constexpr std::size_t admitted_requests = 4;
constexpr auto phase_timeout = std::chrono::milliseconds(200);
std::atomic<int> error_handler_calls{0};

ruvia::task<ruvia::http_response> counted_error(ruvia::context&, ruvia::http_error_view e) {
    ++error_handler_calls;
    co_return ruvia::response::text("rejected", {.status_ = e.status()});
}

class admission_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.get("/plain", &admission_controller::plain);
        r.post("/upload", &admission_controller::upload);
        r.get("/events", &admission_controller::events);
        r.get("/boom", &admission_controller::boom);
        r.get("/limited", &admission_controller::plain, ruvia::rate_limit({.max_requests_ = 1, .window_ = std::chrono::minutes(10)}));
        r.post("/ignore", &admission_controller::plain);
        r.post("/stream-ignore", &admission_controller::events);
    }

    ruvia::task<ruvia::http_response> plain(ruvia::buffered_context&) {
        co_return ruvia::response::text("plain");
    }
    ruvia::task<ruvia::http_response> upload(ruvia::buffered_context& c) {
        (void)co_await c.body().read_text();
        co_return ruvia::response::text("uploaded");
    }
    ruvia::task<ruvia::http_response> boom(ruvia::buffered_context&) {
        throw std::runtime_error("boom");
        co_return ruvia::http_response{};
    }
    ruvia::task<void> events(ruvia::stream_context& c) {
        auto writer = co_await c.response().stream().commit();
        if (!writer) {
            co_return;
        }
        co_await writer->write("event");
    }
};

[[nodiscard]] ruvia::test::standalone_server_runner make_admission_server() {
    return ruvia::test::standalone_server_runner(
        [](ruvia::router& r) {
        r.set_rate_limit({.rule_ = {.max_requests_ = admitted_requests, .window_ = std::chrono::minutes(10)}}).on_error(&counted_error).controller<admission_controller>();
    },
        {.server_ = {.idle_timeout_ = phase_timeout, .connection_scan_interval_ = std::chrono::milliseconds(5), .request_header_timeout_ = phase_timeout, .request_body_timeout_ = phase_timeout}, .trusted_proxies_ = ruvia::trusted_proxy_config{.cidrs_ = {"127.0.0.1/32"}}});
}

std::string get_close(asio::io_context& io, const asio::ip::tcp::endpoint& ep, std::string_view target, std::string_view hdrs = {}) {
    return ruvia::test::exchange(io, ep, "GET " + std::string(target) + " HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n" + std::string(hdrs) + "\r\n");
}

std::optional<std::string> stalled_output(const asio::ip::tcp::endpoint& ep, std::string_view prefix) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    asio::ip::tcp::socket s(io);
    s.connect(ep);
    if (!prefix.empty()) {
        asio::write(s, asio::buffer(prefix));
    }
    std::string out;
    std::error_code res;
    bool closed = false;
    asio::async_read(s, asio::dynamic_buffer(out), [&](const std::error_code& ec, std::size_t) {
        res = ec;
        closed = true;
    });
    io.run_for(std::chrono::seconds(5));
    return (closed && (res == asio::error::eof || res == asio::error::connection_reset)) ? std::optional{std::move(out)} : std::nullopt;
}

std::string status_codes(std::string_view out) {
    std::string codes;
    for (auto p = out.find("HTTP/1.1 "); p != std::string_view::npos; p = out.find("HTTP/1.1 ", p + 9)) {
        codes.append(out.substr(p + 9, 3));
    }
    return codes;
}

TEST(Ruvia, http1_admission_query_requires_media_type_before_continue_or_dispatch) {
    ruvia::test::standalone_server_runner server([](ruvia::router& router) {
        struct search_controller final {
            static void routes(ruvia::routes& routes) {
                routes.add("QUERY", "/search", &admission_controller::upload);
                routes.add("query", "/search", &admission_controller::plain);
            }
        };
        router.controller<search_controller>();
    });
    decltype(auto) io = ruvia::test::new_test_io_context();
    const auto send = [&](std::string_view method, std::string_view fields_and_body) {
        return ruvia::test::exchange(io, server.endpoint(), std::string(method) + " /search HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n" + std::string(fields_and_body));
    };
    EXPECT_EQ(status_codes(send("QUERY", "\r\n")), "400");
    EXPECT_EQ(status_codes(send("QUERY", "Expect: 100-continue\r\nContent-Length: 1\r\n\r\nx")), "400");
    EXPECT_EQ(status_codes(send("QUERY", "Content-Type: invalid\r\n\r\n")), "400");
    EXPECT_EQ(status_codes(send("QUERY", "Content-Type: multipart/mixed\r\nExpect: 100-continue\r\nContent-Length: 1\r\n\r\nx")), "400");
    const auto accepted = send("QUERY", "Early-Data: 1\r\nContent-Type: application/sql\r\nContent-Length: 8\r\n\r\nSELECT 1");
    EXPECT_TRUE(accepted.starts_with("HTTP/1.1 200 ") && accepted.ends_with("uploaded"));
    EXPECT_EQ(status_codes(send("query", "\r\n")), "200");
    server.finish();
}

TEST(Ruvia, http1_admission_406_rate_limit_phase_timeouts_and_error_non_renegotiation) {
    decltype(auto) io = ruvia::test::new_test_io_context();

    // 1. Shared 406/200/429 budget + Retry-After/Cache-Control/X-RateLimit-Limit.
    {
        auto srv = make_admission_server();
        constexpr std::string_view refuse = "Accept-Encoding: identity;q=0, *;q=0\r\n";
        for (int i = 0; i < 2; ++i) {
            error_handler_calls = 0;
            const auto r = get_close(io, srv.endpoint(), "/events", refuse);
            EXPECT_TRUE(r.starts_with("HTTP/1.1 406 ") && r.ends_with("rejected") && error_handler_calls.load() == 1);
        }
        for (int i = 0; i < 2; ++i) {
            const auto r = get_close(io, srv.endpoint(), "/plain");
            EXPECT_TRUE(r.starts_with("HTTP/1.1 200 ") && r.ends_with("plain"));
        }
        for (int i = 0; i < 2; ++i) {
            for (const auto h : {std::string_view{}, refuse}) {
                error_handler_calls = 0;
                const auto r = get_close(io, srv.endpoint(), "/plain", h);
                std::string low(r);
                for (auto& ch : low) {
                    if (ch >= 'A' && ch <= 'Z') {
                        ch = static_cast<char>(ch - 'A' + 'a');
                    }
                }
                const auto ra = low.find("\r\nretry-after: ");
                ASSERT_NE(ra, std::string::npos);
                const auto ra_end = low.find("\r\n", ra + 15);
                ASSERT_NE(ra_end, std::string::npos);
                unsigned delay = 0;
                const auto [end, ec] = std::from_chars(low.data() + ra + 15, low.data() + ra_end, delay);
                EXPECT_TRUE(r.starts_with("HTTP/1.1 429 ") && r.ends_with("rejected") && ec == std::errc{} && end == low.data() + ra_end && delay > 0U && delay <= 601U && low.find("\r\nretry-after: ", ra_end) == std::string::npos && low.find("\r\ncache-control: no-store\r\n") != std::string::npos && low.find("\r\nx-ratelimit-limit: 4\r\n") != std::string::npos && error_handler_calls.load() == 1);
            }
        }
        srv.finish();
    }

    // 2. Phase timeouts (idle, partial head, partial body) + failed handler 500 not renegotiated into 406.
    {
        auto srv = make_admission_server();
        EXPECT_TRUE(stalled_output(srv.endpoint(), "").has_value());
        const auto head = stalled_output(srv.endpoint(), "GET /plain HTTP/1.1\r\nHost: a\r\n");
        const auto upload = stalled_output(srv.endpoint(), "POST /upload HTTP/1.1\r\nHost: a\r\nX-Forwarded-For: 192.0.2.2\r\nContent-Length: 10\r\n\r\nab");
        EXPECT_TRUE(head && head->find("plain") == std::string::npos && upload && upload->find("uploaded") == std::string::npos && upload->find(" 429 ") == std::string::npos);

        for (const auto& [src, enc] : {std::pair{"127.0.0.3", "identity;q=0, *;q=0"}, std::pair{"127.0.0.4", "gzip, identity;q=0"}}) {
            error_handler_calls = 0;
            const auto out = stalled_output(srv.endpoint(), "GET /boom HTTP/1.1\r\nHost: a\r\nX-Forwarded-For: " + std::string(src) + "\r\nConnection: close\r\nAccept-Encoding: " + std::string(enc) + "\r\n\r\n");
            EXPECT_TRUE(out && out->starts_with("HTTP/1.1 500 ") && out->find("rejected") != std::string::npos && error_handler_calls.load() == 1);
        }
        srv.finish();
    }
}

TEST(Ruvia, http1_canonical_forwarded_rate_limits_and_unread_buffered_body_keepalive) {
    // 1. Canonicalized forwarded IPv4/IPv6 and peer fallback for local zones.
    {
        auto srv = make_admission_server();
        const auto send = [&](std::string_view target, std::string_view addr) {
            auto o = stalled_output(srv.endpoint(), "GET " + std::string(target) + " HTTP/1.1\r\nHost: a\r\nConnection: close\r\nX-Forwarded-For: " + std::string(addr) + "\r\n\r\n");
            EXPECT_TRUE(o.has_value());
            return std::move(o).value_or(std::string{});
        };
        for (const auto& [a, b] : {std::pair{"fe80::a%12", "127.0.0.1"}, std::pair{"2001:db8:10::1", "2001:db8:10::ffff"}, std::pair{"192.0.2.10", "::ffff:192.0.2.10"}, std::pair{"::ffff:192.0.2.11", "192.0.2.11"}}) {
            EXPECT_TRUE(send("/limited", a).starts_with("HTTP/1.1 200 "));
            const auto r_rej = send("/limited", b);
            EXPECT_TRUE(r_rej.starts_with("HTTP/1.1 429 ") && r_rej.find("X-RateLimit-Limit: 1\r\n") != std::string::npos);
            for (std::size_t i = 2; i < admitted_requests; ++i) {
                EXPECT_TRUE(send("/plain", a).starts_with("HTTP/1.1 200 "));
            }
            const auto a_rej = send("/plain", b);
            EXPECT_TRUE(a_rej.starts_with("HTTP/1.1 429 ") && a_rej.find("X-RateLimit-Limit: 4\r\n") != std::string::npos);
        }
        // Zone IDs belong to the forwarding host, not to the server. None
        // of these headers can create a new quota after the peer exhausted it.
        for (const auto* addr : {"fe80:0:0:0:0:0:0:a%12", "fe80::b%12", "FE80::B%12", "fe80::c%12", "FE80:0:0:0:0:0:0:C%12", "fe80::a%13", "fe80::a%268", "fe80::d%12", "::ffff:192.0.2.10%12"}) {
            const auto rejected = send("/limited", addr);
            EXPECT_TRUE(rejected.starts_with("HTTP/1.1 429 ") && rejected.find("X-RateLimit-Limit: 4\r\n") != std::string::npos) << addr;
        }
        for (const auto* addr : {"fe80::a", "2001:db8:11::1", "192.0.2.12", "c000:20a::1"}) {
            EXPECT_TRUE(send("/limited", addr).starts_with("HTTP/1.1 200 ") && send("/limited", addr).starts_with("HTTP/1.1 429 "));
            for (std::size_t i = 2; i < admitted_requests; ++i) {
                EXPECT_TRUE(send("/plain", addr).starts_with("HTTP/1.1 200 "));
            }
            EXPECT_TRUE(send("/plain", addr).starts_with("HTTP/1.1 429 "));
        }
        srv.finish();
    }

    // 2. Unread buffered bodies keep pipeline alive; incomplete bodies close.
    {
        auto srv = make_admission_server();
        const auto from = [&](std::string_view src, std::string reqs) {
            const auto header = "X-Forwarded-For: " + std::string(src) + "\r\n";
            for (auto pos = reqs.find("Host: "); pos != std::string::npos; pos = reqs.find("Host: ", pos + header.size() + 1)) {
                reqs.insert(pos, header);
            }
            auto o = stalled_output(srv.endpoint(), reqs);
            EXPECT_TRUE(o.has_value());
            return std::move(o).value_or(std::string{});
        };
        const std::string next = "GET /plain HTTP/1.1\r\nHost: a\r\n\r\n", cl5 = "Content-Length: 5\r\n\r\nhello";
        std::string spent;
        for (std::size_t i = 0; i < admitted_requests; ++i) {
            spent.append(next);
        }
        EXPECT_EQ(status_codes(from("127.0.0.10", "POST /missing HTTP/1.1\r\nHost: a\r\n" + cl5 + next)), "404200");
        EXPECT_EQ(status_codes(from("127.0.0.11", "POST /plain HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n0\r\n\r\n" + next)), "405200");
        EXPECT_EQ(status_codes(from("127.0.0.12", "POST /ignore HTTP/1.1\r\nHost: a\r\n" + cl5 + next)), "200200");
        const auto strm = from("127.0.0.13", "POST /stream-ignore HTTP/1.1\r\nHost: a\r\n" + cl5 + next);
        EXPECT_TRUE(status_codes(strm) == "200200" && strm.find("event") != std::string::npos);
        const auto part = from("127.0.0.14", "POST /missing HTTP/1.1\r\nHost: a\r\nContent-Length: 100\r\n\r\nab");
        EXPECT_TRUE(status_codes(part) == "404" && part.find("Connection: close\r\n") != std::string::npos);
        EXPECT_EQ(status_codes(from("127.0.0.15", spent + "POST /upload HTTP/1.1\r\nHost: a\r\n" + cl5 + next)), "200200200200429429");
        const auto lim_p = from("127.0.0.16", spent + "POST /upload HTTP/1.1\r\nHost: a\r\nContent-Length: 100\r\n\r\nab");
        EXPECT_TRUE(status_codes(lim_p) == "200200200200429" && lim_p.find("Connection: close\r\n") != std::string::npos);
        srv.finish();
    }
}

TEST(Ruvia, sliding_window_rate_limiter_enforces_zero_rule_default_rule_and_moved_from_contracts) {
    using namespace std::chrono_literals;
    EXPECT_THROW((void)ruvia::sliding_window_rate_limiter(std::size_t{0}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::sliding_window_rate_limiter(std::size_t{3}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::sliding_window_rate_limiter(ruvia::rate_limit_config{.rule_ = {.max_requests_ = 0, .window_ = 1s}, .capacity_per_worker_ = 64}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::sliding_window_rate_limiter(ruvia::rate_limit_config{.rule_ = {.max_requests_ = 2, .window_ = 0ms}, .capacity_per_worker_ = 64}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::sliding_window_rate_limiter(ruvia::rate_limit_config{.rule_ = {.max_requests_ = 2, .window_ = -5ms}, .capacity_per_worker_ = 64}), std::invalid_argument);

    ruvia::sliding_window_rate_limiter keyless(64);
    EXPECT_TRUE(!keyless.has_default_rule() && keyless.capacity() == 64U);
    EXPECT_THROW((void)keyless.decide("u1"), std::logic_error);
    EXPECT_THROW((void)keyless.decide(ruvia::ip_address("127.0.0.1")), std::logic_error);
    EXPECT_THROW((void)keyless.decide("u1", {.max_requests_ = 0, .window_ = 1s}), std::invalid_argument);
    EXPECT_THROW((void)keyless.decide("u1", {.max_requests_ = 1, .window_ = 0ms}), std::invalid_argument);

    const ruvia::rate_limit_rule rule{.max_requests_ = 1, .window_ = 10s};
    const auto now = std::chrono::steady_clock::now();
    EXPECT_TRUE(keyless.decide("u1", rule, 1, now).allowed() && !keyless.decide("u1", rule, 1, now).allowed());

    ruvia::sliding_window_rate_limiter with_def(ruvia::rate_limit_config{.rule_ = rule, .capacity_per_worker_ = 64});
    EXPECT_TRUE(with_def.has_default_rule() && with_def.decide("u2", now).allowed());
    ruvia::sliding_window_rate_limiter moved(std::move(with_def));
    EXPECT_TRUE(moved.has_default_rule() && !moved.decide("u2", now).allowed() && !with_def.has_default_rule() && with_def.capacity() == 0U);
    EXPECT_THROW((void)with_def.decide("u2", now), std::logic_error);
    EXPECT_THROW((void)with_def.decide(ruvia::ip_address("127.0.0.1"), now), std::logic_error);
    EXPECT_THROW((void)with_def.decide("u2", rule, 1, now), std::logic_error);
    EXPECT_THROW((void)with_def.decide(ruvia::ip_address("127.0.0.1"), rule, 1, now), std::logic_error);
}

}  // namespace server_admission_tests
