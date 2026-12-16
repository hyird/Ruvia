#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <exception>
#include <optional>
#include <span>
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
#include "ruvia/controller.h"
#include "ruvia/http_server.h"
#include "ruvia/rate_limiting.h"
#include "ruvia/router.h"
#include "ruvia/streaming.h"
#include "worker_task_fixture.h"
// Multiple client connections share one server rate-limit budget.
// Each case runs an isolated standalone http_server + router.

namespace server_admission_tests {

constexpr std::size_t admitted_requests = 4;
constexpr auto phase_timeout = std::chrono::milliseconds(200);

[[nodiscard]] ruvia::server_config admission_server_config() {
    return {.idle_timeout_ = phase_timeout, .connection_scan_interval_ = std::chrono::milliseconds(5), .request_header_timeout_ = phase_timeout, .request_body_timeout_ = phase_timeout};
}

// Error-handler calls of the request in flight; the server worker writes, the
// client coroutine reads after the response arrives.
std::atomic<int> error_handler_calls{0};

ruvia::task<ruvia::http_response> counted_error(ruvia::context& c, ruvia::http_error_view error) {
    ++error_handler_calls;
    co_return c.text("rejected", {.status_ = error.status()});
}

class admission_routes final {
    RUVIA_ROUTES_BEGIN(admission_routes)
    RUVIA_GET("/plain", plain);
    RUVIA_POST("/upload", upload);
    RUVIA_GET("/events", events);
    RUVIA_GET("/boom", boom);
    RUVIA_GET("/limited", plain, ruvia::rate_limit<1, 600000>);
    // Answer without reading the request body.
    RUVIA_POST("/ignore", plain);
    RUVIA_POST("/stream-ignore", events);
    RUVIA_ROUTES_END

    ruvia::task<ruvia::http_response> plain(ruvia::context& context_value) {
        co_return context_value.text("plain");
    }

    ruvia::task<ruvia::http_response> upload(ruvia::context& context_value) {
        (void)co_await context_value.read_body_text_view();
        co_return context_value.text("uploaded");
    }

    ruvia::task<ruvia::http_response> boom(ruvia::context&) {
        throw std::runtime_error("boom");
        co_return ruvia::http_response{};
    }

    ruvia::task<void> events(ruvia::context& context_value) {
        if (co_await context_value.stream().commit() == ruvia::stream_commit_result::completed) {
            co_return;
        }
        co_await context_value.stream().write("event");
    }
};

[[nodiscard]] ruvia::test::standalone_server_runner make_admission_server() {
    return ruvia::test::standalone_server_runner(
        [](ruvia::router& routes) {
        routes.set_rate_limit(ruvia::rate_limit_config{.rule_ = {.max_requests_ = admitted_requests, .window_ = std::chrono::minutes(10)}});
        routes.on_error(&counted_error);
        routes.controllers<admission_routes>();
    },
        {
            .server_ = admission_server_config(),
            .trusted_proxies_ = ruvia::trusted_proxy_config{.cidrs_ = {"127.0.0.1/32"}},
        });
}

// Sends one GET on a fresh connection that the server closes after its
// response; returns everything the server wrote.
std::string exchange(asio::io_context& io, const asio::ip::tcp::endpoint& server_endpoint, std::string_view target, std::string_view headers) {
    std::string request{"GET "};
    request.append(target).append(" HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n");
    request.append(headers).append("\r\n");
    return ruvia::test::exchange(io, server_endpoint, request);
}

std::string lowercase(std::string_view text) {
    std::string lowered(text);
    for (auto& character : lowered) {
        if (character >= 'A' && character <= 'Z') {
            character = static_cast<char>(character - 'A' + 'a');
        }
    }
    return lowered;
}

// Sends `prefix` on a fresh HTTP/1.1 connection, then stalls. Returns the
// bytes the server wrote before closing, or nullopt when it is still open
// after 5 s.
std::optional<std::string> stalled_connection_output(const asio::ip::tcp::endpoint& server_endpoint, const asio::ip::address_v4& local_address, std::string_view prefix) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    asio::ip::tcp::socket socket(io);
    socket.open(asio::ip::tcp::v4());
    socket.bind({local_address, 0});
    socket.connect(server_endpoint);
    if (!prefix.empty()) {
        asio::write(socket, asio::buffer(prefix));
    }
    std::string output{};
    std::error_code result;
    bool closed = false;
    asio::async_read(socket, asio::dynamic_buffer(output), [&](const std::error_code& error, std::size_t) {
        result = error;
        closed = true;
    });
    io.run_for(std::chrono::seconds(5));
    if (!closed || (result != asio::error::eof && result != asio::error::connection_reset)) {
        return std::nullopt;
    }
    return output;
}

// The status codes of the HTTP/1.1 responses in `output`, concatenated.
std::string status_codes(std::string_view output) {
    constexpr std::string_view status_line = "HTTP/1.1 ";
    std::string codes{};
    for (auto position = output.find(status_line); position != std::string_view::npos; position = output.find(status_line, position + status_line.size())) {
        codes.append(output.substr(position + status_line.size(), 3));
    }
    return codes;
}

TEST(Ruvia, http1_clients_share_406_admission_and_rate_limit_budget) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto server = make_admission_server();
    constexpr std::string_view refuse_every_coding = "Accept-Encoding: identity;q=0, *;q=0\r\n";
    // Each exchange runs on its own connection from the same client address.
    // A response stream commits its representation before a status can be
    // inspected, so a client that accepts no coding gets 406 first. The
    // rejection is a terminal error: the error handler runs once and its
    // answer is not negotiated again.
    for (int connection = 0; connection != 2; ++connection) {
        error_handler_calls = 0;
        const auto response = exchange(io, server.endpoint(), "/events", refuse_every_coding);
        EXPECT_TRUE(response.starts_with("HTTP/1.1 406 "));
        EXPECT_TRUE(response.ends_with("rejected"));
        EXPECT_EQ(error_handler_calls.load(), 1);
    }
    for (int connection = 0; connection != 2; ++connection) {
        const auto response = exchange(io, server.endpoint(), "/plain", {});
        EXPECT_TRUE(response.starts_with("HTTP/1.1 200 "));
        EXPECT_TRUE(response.ends_with("plain"));
    }
    // Every connection drew on the same client-address budget; it is spent. A
    // client that accepts no coding still learns why.
    const auto admitted_limit = std::move(std::string("x-ratelimit-limit: ").append(std::to_string(admitted_requests))) + "\r\n";
    for (int connection = 0; connection != 2; ++connection) {
        for (const auto headers : {std::string_view{}, refuse_every_coding}) {
            error_handler_calls = 0;
            const auto response = exchange(io, server.endpoint(), "/plain", headers);
            const auto head = lowercase(response);
            EXPECT_TRUE(response.starts_with("HTTP/1.1 429 "));
            constexpr std::string_view retry_field = "\r\nretry-after: ";
            const auto retry_header = head.find(retry_field);
            ASSERT_NE(retry_header, std::string::npos);
            const auto retry_begin = retry_header + retry_field.size();
            const auto retry_end = head.find("\r\n", retry_begin);
            ASSERT_NE(retry_end, std::string::npos);
            unsigned delay_seconds = 0;
            const auto [end, error] = std::from_chars(head.data() + retry_begin, head.data() + retry_end, delay_seconds);
            EXPECT_EQ(error, std::errc{});
            EXPECT_EQ(end, head.data() + retry_end);
            EXPECT_GT(delay_seconds, 0U);
            EXPECT_LE(delay_seconds, 601U);
            EXPECT_EQ(head.find(retry_field, retry_end), std::string::npos);
            EXPECT_NE(head.find("\r\ncache-control: no-store\r\n"), std::string::npos);
            EXPECT_TRUE(head.find(std::string("\r\n") + admitted_limit) != std::string::npos);
            EXPECT_TRUE(response.ends_with("rejected"));
            EXPECT_EQ(error_handler_calls.load(), 1);
        }
    }
    server.finish();
}

TEST(Ruvia, http1_server_closes_connections_stalled_past_request_phase_timeouts) {
    auto server = make_admission_server();
    const auto loopback = asio::ip::address_v4::loopback();
    // Idle: a connection that never sends a request.
    const auto idle = stalled_connection_output(server.endpoint(), loopback, "");
    EXPECT_TRUE(idle.has_value());
    // Initial read: a request head that never completes.
    const auto head = stalled_connection_output(server.endpoint(), loopback, "GET /plain HTTP/1.1\r\nHost: a\r\n");
    EXPECT_TRUE(head.has_value());
    EXPECT_TRUE((head ? std::string_view(*head) : std::string_view{}).find("plain") == std::string_view::npos);
    // Payload read: an admitted request whose body stalls. A distinct loopback
    // source address keeps it outside the rate-limit budget of the other case.
    const auto upload = stalled_connection_output(server.endpoint(), asio::ip::make_address_v4("127.0.0.2"), "POST /upload HTTP/1.1\r\nHost: a\r\nContent-Length: 10\r\n\r\nab");
    EXPECT_TRUE(upload.has_value());
    EXPECT_TRUE((upload ? std::string_view(*upload) : std::string_view{}).find("uploaded") == std::string_view::npos);
    EXPECT_TRUE((upload ? std::string_view(*upload) : std::string_view{}).find(" 429 ") == std::string_view::npos);
    server.finish();
}

TEST(Ruvia, http1_failed_handler_error_response_is_not_renegotiated_into_406) {
    // The 500 for a throwing handler carries no representation of the target
    // resource, so a refused coding must neither replace it with a 406 nor run
    // the error handler again. No compression is configured, so
    // "gzip, identity;q=0" cannot be satisfied either. Distinct loopback source
    // addresses keep these requests outside the other cases' rate-limit budgets.

    auto server = make_admission_server();
    const std::array<std::pair<std::string_view, std::string_view>, 2> cases{{
        {"127.0.0.3", "identity;q=0, *;q=0"},
        {"127.0.0.4", "gzip, identity;q=0"},
    }};
    for (const auto& [source, refused] : cases) {
        error_handler_calls = 0;
        std::string request("GET /boom HTTP/1.1\r\nHost: a\r\nConnection: close\r\nAccept-Encoding: ");
        request.append(refused);
        request.append("\r\n\r\n");
        const auto output = stalled_connection_output(server.endpoint(), asio::ip::make_address_v4(source), request);
        EXPECT_TRUE(output.has_value());
        EXPECT_TRUE((output ? std::string_view(*output) : std::string_view{}).starts_with("HTTP/1.1 500 "));
        EXPECT_TRUE((output ? std::string_view(*output) : std::string_view{}).find("rejected") != std::string_view::npos);
        EXPECT_EQ(error_handler_calls.load(), 1);
    }
    server.finish();
}

TEST(Ruvia, http1_rate_limits_canonicalize_forwarded_client_addresses) {
    auto server = make_admission_server();
    const auto loopback = asio::ip::address_v4::loopback();
    // Each pair has its own address budget. The second spelling must consume
    // the first spelling's budget through both independently enforced rules.
    const std::array<std::pair<std::string_view, std::string_view>, 6> equivalent{{
        {"fe80::a%12", "fe80:0:0:0:0:0:0:a%12"},
        {"fe80::b%12", "FE80::B%12"},
        {"fe80::c%12", "FE80:0:0:0:0:0:0:C%12"},
        {"2001:db8:10::1", "2001:db8:10::ffff"},
        {"192.0.2.10", "::ffff:192.0.2.10"},
        {"::ffff:192.0.2.11", "192.0.2.11"},
    }};
    auto send = [&](std::string_view target, std::string_view address) {
        std::string request("GET ");
        request.append(target);
        request.append(" HTTP/1.1\r\nHost: a\r\nConnection: close\r\nX-Forwarded-For: ");
        request.append(address);
        request.append("\r\n\r\n");
        auto output = stalled_connection_output(server.endpoint(), loopback, request);
        EXPECT_TRUE(output.has_value());
        return std::move(output).value_or(std::string{});
    };
    for (const auto& [first, alternate] : equivalent) {
        EXPECT_TRUE(send("/limited", first).starts_with("HTTP/1.1 200 "));
        const auto route_rejection = send("/limited", alternate);
        EXPECT_TRUE(route_rejection.starts_with("HTTP/1.1 429 "));
        EXPECT_TRUE(route_rejection.find("X-RateLimit-Limit: 1\r\n") != std::string::npos);
        // The two requests above also consumed two of the four app-wide
        // admissions. Spend the rest without the route-specific middleware.
        for (std::size_t i = 2; i < admitted_requests; ++i) {
            EXPECT_TRUE(send("/plain", first).starts_with("HTTP/1.1 200 "));
        }
        const auto app_rejection = send("/plain", alternate);
        EXPECT_TRUE(app_rejection.starts_with("HTTP/1.1 429 "));
        EXPECT_TRUE(app_rejection.find("X-RateLimit-Limit: 4\r\n") != std::string::npos);
    }
    // Scoped identities preserve all 128 address bits and the numeric scope.
    // The /64 starting with the four bytes of 192.0.2.10 is a separate key.
    for (const auto address : {"fe80::a%13", "fe80::a%268", "fe80::d%12", "fe80::a", "2001:db8:11::1", "192.0.2.12", "c000:20a::1", "::ffff:192.0.2.10%12"}) {
        EXPECT_TRUE(send("/limited", address).starts_with("HTTP/1.1 200 "));
        EXPECT_TRUE(send("/limited", address).starts_with("HTTP/1.1 429 "));
        for (std::size_t i = 2; i < admitted_requests; ++i) {
            EXPECT_TRUE(send("/plain", address).starts_with("HTTP/1.1 200 "));
        }
        EXPECT_TRUE(send("/plain", address).starts_with("HTTP/1.1 429 "));
    }
    server.finish();
}

// A request body that arrived in full with its head costs no keep-alive when
// the response never reads it -- an unresolved target, a handler or stream
// that ignores it, or an app-wide 429 -- so the request pipelined behind it is
// still answered. A body still incomplete closes the connection instead.
// Distinct loopback source addresses give each case its own rate-limit budget.
TEST(Ruvia, http1_unread_buffered_body_keeps_the_connection) {
    auto server = make_admission_server();
    const auto output_from = [&](std::string_view source, std::string_view requests) {
        auto output = stalled_connection_output(server.endpoint(), asio::ip::make_address_v4(source), requests);
        EXPECT_TRUE(output.has_value());
        return std::move(output).value_or(std::string{});
    };
    const std::string next("GET /plain HTTP/1.1\r\nHost: a\r\n\r\n");
    const std::string length_body("Content-Length: 5\r\n\r\nhello");

    EXPECT_EQ(status_codes(output_from("127.0.0.10", std::string("POST /missing HTTP/1.1\r\nHost: a\r\n") + length_body + next)), std::string("404200"));
    EXPECT_EQ(status_codes(output_from("127.0.0.11",
                  std::string("POST /plain HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked\r\n\r\n"
                              "5\r\nhello\r\n0\r\n\r\n") +
                      next)),
        std::string("405200"));
    EXPECT_EQ(status_codes(output_from("127.0.0.12", std::string("POST /ignore HTTP/1.1\r\nHost: a\r\n") + length_body + next)), std::string("200200"));
    const auto streamed = output_from("127.0.0.13", std::string("POST /stream-ignore HTTP/1.1\r\nHost: a\r\n") + length_body + next);
    EXPECT_EQ(status_codes(streamed), std::string("200200"));
    EXPECT_TRUE(streamed.find("event") != std::string::npos);

    // Body bytes still to come: the response closes the connection.
    const auto partial = output_from("127.0.0.14", "POST /missing HTTP/1.1\r\nHost: a\r\nContent-Length: 100\r\n\r\nab");
    EXPECT_EQ(status_codes(partial), std::string("404"));
    EXPECT_TRUE(partial.find("Connection: close\r\n") != std::string::npos);

    // The app-wide limit admits four requests; the 429s that follow keep the
    // connection while the body is in hand, and close it when it is not.
    std::string spent{};
    for (std::size_t i = 0; i < admitted_requests; ++i) {
        spent.append(next);
    }
    EXPECT_EQ(status_codes(output_from("127.0.0.15", std::string(spent) + "POST /upload HTTP/1.1\r\nHost: a\r\n" + length_body + next)), std::string("200200200200429429"));
    const auto limited_partial = output_from("127.0.0.16", std::string(spent) + "POST /upload HTTP/1.1\r\nHost: a\r\nContent-Length: 100\r\n\r\nab");
    EXPECT_EQ(status_codes(limited_partial), std::string("200200200200429"));
    EXPECT_TRUE(limited_partial.find("Connection: close\r\n") != std::string::npos);
    server.finish();
}

TEST(Ruvia, sliding_window_rate_limiter_enforces_zero_rule_default_rule_and_moved_from_contracts) {
    using namespace std::chrono_literals;

    // Invalid capacity or zero/non-positive rule parameters throw std::invalid_argument.
    EXPECT_THROW((void)ruvia::sliding_window_rate_limiter(std::size_t{0}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::sliding_window_rate_limiter(std::size_t{3}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::sliding_window_rate_limiter(ruvia::rate_limit_config{
                     .rule_ = {.max_requests_ = 0, .window_ = 1s},
                     .capacity_per_worker_ = 64,
                 }),
        std::invalid_argument);
    EXPECT_THROW((void)ruvia::sliding_window_rate_limiter(ruvia::rate_limit_config{
                     .rule_ = {.max_requests_ = 2, .window_ = 0ms},
                     .capacity_per_worker_ = 64,
                 }),
        std::invalid_argument);
    EXPECT_THROW((void)ruvia::sliding_window_rate_limiter(ruvia::rate_limit_config{
                     .rule_ = {.max_requests_ = 2, .window_ = -5ms},
                     .capacity_per_worker_ = 64,
                 }),
        std::invalid_argument);

    // Without a default rule, single-argument decide(key) / decide(ip) throws std::logic_error.
    ruvia::sliding_window_rate_limiter keyless_default(64);
    EXPECT_FALSE(keyless_default.has_default_rule());
    EXPECT_EQ(keyless_default.capacity(), std::size_t{64});
    EXPECT_THROW((void)keyless_default.decide("user-1"), std::logic_error);
    EXPECT_THROW((void)keyless_default.decide(ruvia::ip_address("127.0.0.1")), std::logic_error);

    // Explicit zero/invalid rule passed to decide(key, rule) throws std::invalid_argument.
    EXPECT_THROW((void)keyless_default.decide("user-1", {.max_requests_ = 0, .window_ = 1s}), std::invalid_argument);
    EXPECT_THROW((void)keyless_default.decide("user-1", {.max_requests_ = 1, .window_ = 0ms}), std::invalid_argument);

    const ruvia::rate_limit_rule explicit_rule{.max_requests_ = 1, .window_ = 10s};
    const auto now = std::chrono::steady_clock::now();
    EXPECT_TRUE(keyless_default.decide("user-1", explicit_rule, 1, now).allowed());
    EXPECT_FALSE(keyless_default.decide("user-1", explicit_rule, 1, now).allowed());

    // Moved-from empty state throws std::logic_error on decide(), while target keeps state.
    ruvia::sliding_window_rate_limiter with_default(ruvia::rate_limit_config{
        .rule_ = {.max_requests_ = 1, .window_ = 10s},
        .capacity_per_worker_ = 64,
    });
    EXPECT_TRUE(with_default.has_default_rule());
    EXPECT_TRUE(with_default.decide("user-2", now).allowed());

    ruvia::sliding_window_rate_limiter moved(std::move(with_default));
    EXPECT_TRUE(moved.has_default_rule());
    EXPECT_FALSE(moved.decide("user-2", now).allowed());

    EXPECT_FALSE(with_default.has_default_rule());
    EXPECT_EQ(with_default.capacity(), std::size_t{0});
    EXPECT_THROW((void)with_default.decide("user-2", now), std::logic_error);
    EXPECT_THROW((void)with_default.decide(ruvia::ip_address("127.0.0.1"), now), std::logic_error);
    EXPECT_THROW((void)with_default.decide("user-2", explicit_rule, 1, now), std::logic_error);
    EXPECT_THROW((void)with_default.decide(ruvia::ip_address("127.0.0.1"), explicit_rule, 1, now), std::logic_error);
}

}  // namespace server_admission_tests
