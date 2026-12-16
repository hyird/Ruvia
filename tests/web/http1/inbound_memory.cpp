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

#include "http_server_fixture.h"
#include "ruvia/app.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/context.h"
#include "ruvia/controller.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/http_client.h"
#include "ruvia/http_content_codec.h"
#include "ruvia/http_server.h"
#include "ruvia/inbound_buffer.h"
#include "ruvia/request_stream.h"
#include "ruvia/router.h"
#include "ruvia/server_observation.h"
#include "ruvia/streaming.h"
#include "ruvia/worker_timer.h"
#include "worker_task_fixture.h"
#if defined(RUVIA_ENABLE_HTTP2)
#include "ruvia/http2_frame.h"
#include "ruvia/http2_hpack.h"
#endif
// Inbound buffer budgets exercised through HTTP/1 routes and raw clients.

namespace inbound_memory_tests {

constexpr auto scan_interval = std::chrono::milliseconds(10);
// An ordinary head and one more read window fit together; a grown head
// occupies the connection's budget. Five ordinary heads fit on one Worker.
constexpr std::size_t connection_budget = 8 * 1024;
constexpr std::size_t worker_budget = 21000;

constexpr auto no_overload_log = (std::numeric_limits<std::uint64_t>::max)();

[[nodiscard]] std::atomic<std::uint64_t>& overload_duration() {
    static std::atomic<std::uint64_t> value{no_overload_log};
    return value;
}

[[maybe_unused]] const bool access_log_configured = [] {
    ruvia::app().set_callbacks({.access_ = [](const ruvia::access_log_record& record) noexcept {
        if (record.protocol_version() == ruvia::http_protocol_version::http11 && record.status() == ruvia::http_status::service_unavailable) {
            overload_duration().store(record.duration_micros());
        }
    }});
    return true;
}();

[[nodiscard]] ruvia::server_config inbound_memory_config() {
    return {
        .connection_scan_interval_ = scan_interval,
        .max_inbound_buffer_bytes_per_worker_ = worker_budget,
        .max_inbound_buffer_bytes_per_connection_ = connection_budget,
    };
}

// What the held-view route saw: the size of its first read, the test's
// release, and whether the view of that read still held its bytes then.
struct held_view_observation final {
    std::atomic<std::size_t> first_read_bytes_{};
    std::atomic<bool> release_{};
    std::atomic<bool> intact_{};
};
held_view_observation& held_view() {
    static held_view_observation value;
    return value;
}

// Releases the held-view route when its case ends, also by a failed assertion
// or a throwing read, so the handler is never left parked.
struct held_view_release final {
    ~held_view_release() {
        held_view().release_ = true;
    }
};

#if defined(RUVIA_ENABLE_HTTP2)
std::atomic<bool>& release_tunnel_read() {
    static std::atomic<bool> released;
    return released;
}
#endif

class inbound_memory_routes final {
    RUVIA_ROUTES_BEGIN(inbound_memory_routes)
    RUVIA_POST("/inbound-buffered", buffered_body);
    RUVIA_POST("/inbound-stream", stream_body);
    RUVIA_POST("/inbound-held-view", held_view_body);
    RUVIA_CONNECT("inbound-tunnel.test:443", tunnel);
#if defined(RUVIA_ENABLE_HTTP2)
    RUVIA_CONNECT("inbound-budget.test:443", gated_echo_tunnel);
#endif
    RUVIA_POST("/inbound-bounded", buffered_body, ruvia::body_limit<16>);
    RUVIA_GET("/inbound-hold", hold_head);
    RUVIA_GET("/inbound-stream-response", stream_response);
    RUVIA_ROUTES_END

    ruvia::task<ruvia::http_response> buffered_body(ruvia::context& context_value) {
        const auto body = co_await context_value.read_body_text_view();
        co_return context_value.text(std::string(std::to_string(body.size())));
    }

    ruvia::task<ruvia::http_response> stream_body(ruvia::context& context_value) {
        auto& reader = context_value.body_stream();
        std::size_t received = 0;
        while (const auto chunk = co_await reader.read()) {
            received += chunk->size();
        }
        co_return context_value.text(std::string(std::to_string(received)));
    }

    // Keeps the view of its first read until the test has seen the rest of
    // the body exhaust the inbound budget, then reads again.
    ruvia::task<ruvia::http_response> held_view_body(ruvia::context& context_value) {
        auto& reader = context_value.body_stream();
        const auto first = co_await reader.read();
        if (!first || first->empty()) {
            throw std::runtime_error("held view request carried no content");
        }
        const std::string_view view(reinterpret_cast<const char*>(first->data()), first->size());
        const std::string copy(view);
        held_view().first_read_bytes_ = view.size();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!held_view().release_.load()) {
            if (std::chrono::steady_clock::now() >= deadline || co_await ruvia::sleep_for(context_value.worker(), std::chrono::milliseconds(1), context_value.stop_token()) != ruvia::sleep_status::elapsed) {
                throw std::runtime_error("held view was not released");
            }
        }
        held_view().intact_ = view == copy;
        // The body failed meanwhile: this read reports the exhausted budget.
        (void)co_await reader.read();
        co_return context_value.text("unreachable");
    }

    ruvia::task<void> hold_head(ruvia::context& context_value) {
        auto& writer = context_value.stream();
        if (co_await writer.commit() == ruvia::stream_commit_result::completed) {
            co_return;
        }
        co_await writer.write("holding");
        (void)co_await ruvia::sleep_for(context_value.worker(), std::chrono::seconds(5), context_value.stop_token());
    }

    ruvia::task<void> stream_response(ruvia::context& context_value) {
        auto& writer = context_value.stream();
        if (co_await writer.commit() == ruvia::stream_commit_result::completed) {
            co_return;
        }
        co_await writer.write("first-stream-chunk");
        (void)co_await ruvia::sleep_for(context_value.worker(), std::chrono::seconds(1), context_value.stop_token());
        co_await writer.write("last-stream-chunk");
    }

    // Acknowledges each borrowed chunk and reports inbound budget exhaustion.
    ruvia::task<void> tunnel(ruvia::upgraded_context&, ruvia::http_tunnel& tunnel_value) {
        bool limited = false;
        for (;;) {
            std::optional<std::span<const std::byte>> chunk;
            try {
                chunk = co_await tunnel_value.read();
            } catch (const std::bad_alloc&) {
                limited = true;
            }
            if (!chunk) {
                break;
            }
            const std::string expected(reinterpret_cast<const char*>(chunk->data()), chunk->size());
            co_await tunnel_value.write("ok\n");
            if (std::string_view(reinterpret_cast<const char*>(chunk->data()), chunk->size()) != expected) {
                throw std::runtime_error("tunnel read view changed during write");
            }
        }
        co_await tunnel_value.write(limited ? "limited\n" : "end\n");
    }

#if defined(RUVIA_ENABLE_HTTP2)
    ruvia::task<void> gated_echo_tunnel(ruvia::upgraded_context& context_value, ruvia::http_tunnel& stream) {
        while (!release_tunnel_read().load()) {
            if (co_await ruvia::sleep_for(context_value.worker(), std::chrono::milliseconds(1), context_value.stop_token()) != ruvia::sleep_status::elapsed) {
                co_return;
            }
        }
        while (const auto chunk = co_await stream.read()) {
            co_await stream.write(*chunk);
        }
        co_await stream.finish();
    }
#endif
};

class test_client final {
public:
    test_client(asio::io_context& io, const asio::ip::tcp::endpoint& server_endpoint) :
        io_(io),
        socket_(io) {
        socket_.connect(server_endpoint);
    }

    void send(std::string_view bytes) {
        asio::write(socket_, asio::buffer(bytes));
    }

    void finish_sending() {
        socket_.shutdown(asio::ip::tcp::socket::shutdown_send);
    }

    // Everything up to and including `delimiter`, or nullopt when the stream
    // ends or 5 s pass first.
    [[nodiscard]] std::optional<std::string> read_until(std::string_view delimiter) {
        std::optional<std::size_t> found;
        asio::async_read_until(socket_, asio::dynamic_buffer(input_), delimiter, [&found](const std::error_code& error, std::size_t bytes) {
            if (!error) {
                found = bytes;
            }
        });
        run();
        if (!found) {
            return std::nullopt;
        }
        std::string result(std::string_view(input_).substr(0, *found));
        input_.erase(0, *found);
        return result;
    }

    // Everything until the server ends the stream (or 5 s pass).
    [[nodiscard]] std::string read_to_end() {
        asio::async_read(socket_, asio::dynamic_buffer(input_), [](const std::error_code&, std::size_t) {});
        run();
        return std::exchange(input_, std::string{});
    }

    void close() {
        std::error_code ignored;
        socket_.close(ignored);
    }

private:
    void run() {
        io_.restart();
        io_.run_for(std::chrono::seconds(5));
        if (!io_.stopped()) {
            std::error_code ignored;
            socket_.cancel(ignored);
            io_.restart();
            io_.run();
        }
    }

    asio::io_context& io_;
    asio::ip::tcp::socket socket_;
    std::string input_{};
};

constexpr std::string_view connect_request = "CONNECT inbound-tunnel.test:443 HTTP/1.1\r\nHost: inbound-tunnel.test:443\r\n\r\n";

[[nodiscard]] bool open_tunnel(test_client& client) {
    client.send(connect_request);
    const auto head = client.read_until("\r\n\r\n");
    return head && head->starts_with("HTTP/1.1 200 ");
}

// A rejection decided from the request head outlives the scope that decided
// it: the error body must carry its own diagnostic text, not bytes of a stack
// slot that died before the error handler ran.
TEST(Ruvia, http1_head_rejections_answer_with_their_complete_error_text) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::test::http_server_fixture server(inbound_memory_config());
    {
        test_client client(io, server.endpoint());
        client.send("POST /inbound-bounded HTTP/1.1\r\nHost: localhost\r\nContent-Length: 64\r\nConnection: close\r\n\r\n");
        const auto response = client.read_to_end();
        EXPECT_TRUE(response.starts_with("HTTP/1.1 413 "));
        EXPECT_NE(response.find(R"("detail":"request body is too large","code":"request_body_too_large")"), std::string::npos);
        client.close();
    }
    {
        test_client client(io, server.endpoint());
        client.send("POST /inbound-buffered HTTP/1.1\r\nHost: localhost\r\nExpect: unknown-extension\r\nContent-Length: 4\r\nConnection: close\r\n\r\n");
        const auto response = client.read_to_end();
        EXPECT_TRUE(response.starts_with("HTTP/1.1 417 "));
        EXPECT_NE(response.find(R"("detail":"unsupported Expect header","code":"unsupported_expectation")"), std::string::npos);
        client.close();
    }
    server.finish();
}

constexpr std::string_view small_request =
    "POST /inbound-buffered HTTP/1.1\r\nHost: localhost\r\nContent-Length: 1\r\nConnection: close\r\n\r\nx";

TEST(Ruvia, http1_request_head_growth_uses_the_connection_inbound_budget) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::test::http_server_fixture server(inbound_memory_config());
    test_client client(io, server.endpoint());
    client.send("POST /inbound-buffered HTTP/1.1\r\nHost: localhost\r\nContent-Length: 1\r\nConnection: close\r\nX-Example: " +
        std::string(9000, 'x') + "\r\n\r\nx");
    const auto rejected = client.read_to_end();
    EXPECT_TRUE(rejected.starts_with("HTTP/1.1 503 "));
    EXPECT_NE(rejected.find("inbound_buffer_limit"), std::string::npos);

    test_client next(io, server.endpoint());
    next.send(small_request);
    const auto response = next.read_to_end();
    EXPECT_TRUE(response.starts_with("HTTP/1.1 200 "));
    EXPECT_TRUE(response.ends_with("\r\n\r\n1"));
    server.finish();
}

TEST(Ruvia, http1_active_request_heads_share_the_worker_inbound_budget) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::test::http_server_fixture server(inbound_memory_config());
    std::array<std::optional<test_client>, 5> holding;
    for (auto& client : holding) {
        client.emplace(io, server.endpoint());
        client->send("GET /inbound-hold HTTP/1.1\r\nHost: localhost\r\n\r\n");
        ASSERT_TRUE(client->read_until("holding\r\n"));
    }
    overload_duration().store(no_overload_log);
    test_client third(io, server.endpoint());
    const auto requested_at = std::chrono::steady_clock::now();
    third.send(small_request);
    const auto rejected = third.read_to_end();
    EXPECT_TRUE(rejected.starts_with("HTTP/1.1 503 "));
    EXPECT_NE(rejected.find("inbound_buffer_limit"), std::string::npos);
    // Client EOF does not synchronize with the worker's access callback.
    ruvia::test::wait_until([] {
        return overload_duration().load() != no_overload_log;
    }, std::chrono::seconds(5));
    const auto elapsed = std::chrono::ceil<std::chrono::microseconds>(std::chrono::steady_clock::now() - requested_at);
    EXPECT_LE(overload_duration().load(), static_cast<std::uint64_t>(elapsed.count()));

    holding.front()->finish_sending();
    (void)holding.front()->read_to_end();
    test_client next(io, server.endpoint());
    next.send(small_request);
    const auto response = next.read_to_end();
    EXPECT_TRUE(response.starts_with("HTTP/1.1 200 "));
    EXPECT_TRUE(response.ends_with("\r\n\r\n1"));
    for (auto& client : holding) {
        client->close();
    }
    server.finish();
}

TEST(Ruvia, http1_stream_pipeline_hands_over_charged_input_at_the_connection_limit) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::test::http_server_fixture server(inbound_memory_config());
    test_client client(io, server.endpoint());
    client.send("GET /inbound-stream-response HTTP/1.1\r\nHost: localhost\r\n\r\n");
    ASSERT_TRUE(client.read_until("first-stream-chunk\r\n"));
    client.send(small_request);
    client.finish_sending();
    const auto response = client.read_to_end();
    EXPECT_NE(response.find("last-stream-chunk\r\n"), std::string::npos);
    EXPECT_NE(response.find("HTTP/1.1 200 "), std::string::npos);
    EXPECT_TRUE(response.ends_with("\r\n\r\n1"));
    server.finish();
}

TEST(Ruvia, http1_pipeline_merges_preread_and_monitored_input_within_budget) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::test::http_server_fixture server(inbound_memory_config());
    // With the short first head, the suffix outlasts the consumed prefix
    // and the destination grows. With the long head, compaction suffices.
    for (const auto [head_padding, suffix_prefix] : std::array<std::pair<std::size_t, std::size_t>, 2>{{{620, 2300}, {2650, 900}}}) {
        SCOPED_TRACE(head_padding);
        test_client client(io, server.endpoint());
        client.send("GET /inbound-stream-response HTTP/1.1\r\nHost: localhost\r\nX-Padding: " + std::string(head_padding, 'p') +
            "\r\n\r\nPOST /inbound-buffered HTTP/1.1\r\nHost: localhost\r\nContent-Length: 1\r\nConnection: close\r\nX-Padding: " +
            std::string(suffix_prefix, 'q'));
        ASSERT_TRUE(client.read_until("first-stream-chunk\r\n"));
        client.send(std::string(1500, 'r') + "\r\n\r\nx");
        client.finish_sending();
        const auto response = client.read_to_end();
        EXPECT_NE(response.find("last-stream-chunk\r\n"), std::string::npos);
        EXPECT_NE(response.find("HTTP/1.1 200 "), std::string::npos);
        EXPECT_TRUE(response.ends_with("\r\n\r\n1"));
    }
    server.finish();
}

TEST(Ruvia, http1_peer_lookahead_uses_the_inbound_budget_after_stream_commit) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::test::http_server_fixture server(inbound_memory_config());
    test_client client(io, server.endpoint());
    client.send("GET /inbound-stream-response HTTP/1.1\r\nHost: localhost\r\nX-Large: " + std::string(4500, 'x') + "\r\n\r\n");
    ASSERT_TRUE(client.read_until("first-stream-chunk\r\n"));
    client.send(small_request);
    const auto truncated = client.read_to_end();
    EXPECT_EQ(truncated.find("last-stream-chunk\r\n"), std::string::npos);
    EXPECT_EQ(truncated.find("HTTP/1.1 503 "), std::string::npos);
    EXPECT_EQ(truncated.find("\r\n0\r\n\r\n"), std::string::npos);

    test_client next(io, server.endpoint());
    next.send(small_request);
    const auto response = next.read_to_end();
    EXPECT_TRUE(response.starts_with("HTTP/1.1 200 "));
    EXPECT_TRUE(response.ends_with("\r\n\r\n1"));
    server.finish();
}

TEST(Ruvia, streamed_request_body_reads_count_against_the_connection_inbound_budget) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::test::http_server_fixture server(inbound_memory_config());
    {
        // Uncoded chunked buffered body charges the connection inbound budget.
        test_client client(io, server.endpoint());
        const std::string chunk_payload(8192, 'c');
        client.send(
            "POST /inbound-buffered HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
            "2000\r\n" +
            chunk_payload + "\r\n0\r\n\r\n");
        const auto response = client.read_to_end();
        EXPECT_TRUE(response.starts_with("HTTP/1.1 503 "));
        EXPECT_NE(response.find("inbound_buffer_limit"), std::string::npos);
        client.close();
    }
    {
        // A body that arrives with its head needs no reader buffer.
        test_client client(io, server.endpoint());
        client.send(
            "POST /inbound-stream HTTP/1.1\r\nHost: localhost\r\nContent-Length: 16\r\nConnection: close\r\n\r\n"
            "0123456789abcdef");
        const auto response = client.read_to_end();
        EXPECT_TRUE(response.starts_with("HTTP/1.1 200 "));
        EXPECT_TRUE(response.ends_with("\r\n\r\n16"));
        client.close();
    }
    {
        // The reader's 8 KiB socket buffer exceeds the connection budget.
        test_client client(io, server.endpoint());
        client.send("POST /inbound-stream HTTP/1.1\r\nHost: localhost\r\nContent-Length: 20000\r\nConnection: close\r\n\r\n" + std::string(20000, 'b'));
        const auto response = client.read_to_end();
        EXPECT_TRUE(response.starts_with("HTTP/1.1 503 "));
        EXPECT_TRUE(response.find("inbound_buffer_limit") != std::string::npos);
        client.close();
    }
    server.finish();
}

TEST(Ruvia, tunnel_reads_reuse_one_window_within_the_connection_inbound_budget) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::test::http_server_fixture server(inbound_memory_config());
    test_client client(io, server.endpoint());
    EXPECT_TRUE(open_tunnel(client));
    client.send(std::string(20000, 't'));
    client.finish_sending();
    const auto output = client.read_to_end();
    EXPECT_TRUE(output.starts_with("ok\n"));
    EXPECT_TRUE(output.ends_with("end\n"));
    client.close();
    server.finish();
}

TEST(Ruvia, tunnel_reads_count_against_the_worker_inbound_budget) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::test::http_server_fixture server(inbound_memory_config());
    // Two tunnels each hold their read window, within their own connection
    // budgets; a third tunnel's first read exceeds the worker's.
    test_client first(io, server.endpoint());
    test_client second(io, server.endpoint());
    for (auto* const client : {&first, &second}) {
        EXPECT_TRUE(open_tunnel(*client));
        client->send("a");
        EXPECT_TRUE(client->read_until("\n") == std::optional<std::string>(std::in_place, "ok\n"));
    }
    test_client third(io, server.endpoint());
    EXPECT_TRUE(open_tunnel(third));
    EXPECT_TRUE(third.read_to_end() == "limited\n");
    third.close();
    for (auto* const client : {&first, &second}) {
        client->finish_sending();
        EXPECT_TRUE(client->read_to_end() == "end\n");
        client->close();
    }
    server.finish();
}

TEST(Ruvia, inbound_buffer_accounts_charge_worker_and_connection_budgets) {
    ruvia::inbound_buffer_budget shared_budget(1024);
    ruvia::inbound_buffer_account conn_a(shared_budget, 600);
    ruvia::inbound_buffer_account conn_b(shared_budget, 600);

    auto res_a = conn_a.reserve(400);
    EXPECT_EQ(conn_a.used(), std::size_t{400});
    EXPECT_EQ(shared_budget.used(), std::size_t{400});
    EXPECT_EQ(conn_a.available(), std::size_t{200});

    auto res_b = conn_b.reserve(500);
    EXPECT_EQ(shared_budget.used(), std::size_t{900});
    // Worker budget has 124 left, tighter than conn_b's 100? conn_b has 100 left; conn_a has 200 own vs 124 worker -> 124!
    EXPECT_EQ(conn_a.available(), std::size_t{124});
    EXPECT_EQ(conn_b.available(), std::size_t{100});

    EXPECT_THROW(res_a.resize_to(550), ruvia::inbound_buffer_limit_error);
    EXPECT_EQ(res_a.bytes(), std::size_t{400});
    EXPECT_EQ(shared_budget.used(), std::size_t{900});

    res_b.shrink_to(200);
    EXPECT_EQ(shared_budget.used(), std::size_t{600});
    res_a.resize_to(550);
    EXPECT_EQ(conn_a.used(), std::size_t{550});

    auto moved = std::move(res_a);
    EXPECT_EQ(res_a.bytes(), std::size_t{0});
    moved.release();
    res_b.clear();
    EXPECT_EQ(shared_budget.used(), std::size_t{0});
}

TEST(Ruvia, http1_offloaded_content_decoding_enforces_connection_inbound_budget) {
    const std::string fits_inflated(72 * 1024, 'a');
    const auto fits_compressed = ruvia::encode_http_content(ruvia::http_content_coding::gzip, fits_inflated);
    ASSERT_TRUE(fits_compressed.has_value());

    // RFC 1952 FNAME makes the intermediate representation larger than the
    // connection budget. The decoded body and both live dictionaries fit.
    auto named = *fits_compressed;
    named[3] |= 0x08;
    named.insert(10, std::string(256 * 1024, 'n') + '\0');
    const auto stacked = ruvia::encode_http_content(ruvia::http_content_coding::gzip, named);
    ASSERT_TRUE(stacked);
    const std::array<std::pair<std::string_view, std::string_view>, 2> accepted{{
        {"gzip", *fits_compressed},
        {"gzip, gzip", *stacked},
    }};

    const std::string bomb_inflated(256 * 1024, 'z');
    const auto bomb_compressed = ruvia::encode_http_content(ruvia::http_content_coding::gzip, bomb_inflated);
    ASSERT_TRUE(bomb_compressed.has_value());
    ASSERT_LT(bomb_compressed->size(), std::size_t{4096});

    asio::io_context io;
    ruvia::blocking_pool pool({.thread_count_ = 1, .queue_capacity_ = 8});
    auto attachment = ruvia::event_loop_attachment(io, {.blocking_pool_ = &pool});
    ruvia::test::tcp_port_reservation port(io);
    const auto run = [&]() -> ruvia::task<void> {
        const auto loop = attachment.loop();
        ruvia::router routes(loop.worker());
        routes.post("/inbound-buffered", [](ruvia::context& ctx) -> ruvia::task<ruvia::http_response> {
            const auto body = co_await ctx.read_body_text_view();
            co_return ctx.text(std::to_string(body.size()));
        });
        routes.freeze();
        ruvia::http_server server(
            attachment.loop(),
            {.request_stream_ = [&routes](ruvia::request_stream& stream) -> ruvia::task<void> {
            co_await routes.dispatch(stream);
        }},
            {
                .max_buffered_body_bytes_ = 512 * 1024,
                .max_inbound_buffer_bytes_per_worker_ = 512 * 1024,
                .max_inbound_buffer_bytes_per_connection_ = 192 * 1024,
            });
        server.append_listener({.address_ = "127.0.0.1", .http_ = port.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});
        const std::string origin = "http://127.0.0.1:" + std::to_string(port.endpoint().port());
        ruvia::http_client client(attachment.loop(), {.base_url_ = origin, .versions_ = ruvia::http_client_versions{.http2_ = false}});
        std::exception_ptr failure;
        try {
            co_await server.start();

            for (const auto& [coding, payload] : accepted) {
                auto ok_resp = co_await client.executor().post("/inbound-buffered").set_header("Content-Encoding", coding).body(payload).send();
                EXPECT_TRUE(ok_resp.has_value());
                if (ok_resp.has_value()) {
                    EXPECT_EQ(ok_resp->status(), ruvia::http_status::ok) << coding;
                    const auto body = co_await ok_resp->bytes();
                    EXPECT_TRUE(body.has_value());
                    if (body.has_value()) {
                        EXPECT_EQ(body->text(), std::to_string(fits_inflated.size())) << coding;
                    }
                }
            }

            auto bomb_resp = co_await client.executor().post("/inbound-buffered").set_header("Content-Encoding", "gzip").body(*bomb_compressed).send();
            EXPECT_TRUE(bomb_resp.has_value());
            if (bomb_resp.has_value()) {
                EXPECT_EQ(bomb_resp->status(), ruvia::http_status::service_unavailable);
                const auto body = co_await bomb_resp->bytes();
                EXPECT_TRUE(body.has_value());
                if (body.has_value()) {
                    EXPECT_NE(body->text().find("inbound_buffer_limit"), std::string_view::npos) << body->text();
                }
            }
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        co_await server.shutdown();
        attachment.request_stop();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
    pool.request_stop();
    pool.join();
}

#if defined(RUVIA_ENABLE_HTTP2)
TEST(Ruvia, http2_tunnel_read_transfers_the_queued_input_budget) {
    release_tunnel_read() = false;
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto config = inbound_memory_config();
    constexpr std::size_t payload_size = connection_budget / 2;
    // Either the receive queue or the read window fits, not both.
    config.max_inbound_buffer_bytes_per_connection_ = 2 * payload_size - 1;
    ruvia::test::http_server_fixture server(config);
    asio::ip::tcp::socket socket(io);
    socket.connect(server.endpoint());
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    std::string wire(ruvia::http2_client_preface);
    ruvia::test::append_frame(wire, ruvia::http2_frame_type::settings, 0, 0, {});
    asio::write(socket, asio::buffer(wire));
    for (;;) {
        const auto frame = ruvia::test::read_frame(socket, deadline);
        if (frame.header_.type_ == static_cast<unsigned>(ruvia::http2_frame_type::settings) && (frame.header_.flags_ & 1U) == 0) {
            break;
        }
    }
    wire.clear();
    ruvia::test::append_frame(wire, ruvia::http2_frame_type::settings, 1, 0, {});
    std::string block;
    ruvia::hpack_encoder::encode_header(block, ":method", "CONNECT");
    ruvia::hpack_encoder::encode_header(block, ":authority", "inbound-budget.test:443");
    ruvia::test::append_frame(wire, ruvia::http2_frame_type::headers, 4, 1, block);
    asio::write(socket, asio::buffer(wire));
    for (;;) {
        const auto frame = ruvia::test::read_frame(socket, deadline);
        if (frame.header_.stream_id_ == 1) {
            ASSERT_EQ(frame.header_.type_, static_cast<unsigned>(ruvia::http2_frame_type::headers));
            ASSERT_EQ(frame.header_.flags_ & 1U, 0U);
            break;
        }
    }

    const std::string payload(payload_size, 't');
    wire.clear();
    ruvia::test::append_frame(wire, ruvia::http2_frame_type::data, 1, 1, payload);
    ruvia::test::append_frame(wire, ruvia::http2_frame_type::ping, 0, 0, "budgeted");
    asio::write(socket, asio::buffer(wire));
    // The PING acknowledgement guarantees the entire input arrived before
    // the handler starts reading, independently of TCP segmentation.
    for (;;) {
        const auto frame = ruvia::test::read_frame(socket, deadline);
        ASSERT_NE(frame.header_.type_, static_cast<unsigned>(ruvia::http2_frame_type::rst_stream));
        if (frame.header_.type_ == static_cast<unsigned>(ruvia::http2_frame_type::ping) && (frame.header_.flags_ & 1U) != 0) {
            break;
        }
    }
    release_tunnel_read() = true;
    std::string echoed;
    for (;;) {
        const auto frame = ruvia::test::read_frame(socket, deadline);
        if (frame.header_.stream_id_ != 1 || frame.header_.type_ == static_cast<unsigned>(ruvia::http2_frame_type::window_update)) {
            continue;
        }
        ASSERT_EQ(frame.header_.type_, static_cast<unsigned>(ruvia::http2_frame_type::data));
        echoed.append(frame.payload_);
        if ((frame.header_.flags_ & 1U) != 0) {
            break;
        }
    }
    EXPECT_EQ(echoed, payload);
    std::error_code ignored;
    socket.close(ignored);
    server.finish();
}

TEST(Ruvia, http2_request_body_inbound_budget_exhaustion_answers_with_503) {
    ruvia::test::http_server_fixture server(inbound_memory_config());

    decltype(auto) client_io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(client_io);
    const auto url = "http://127.0.0.1:" + std::to_string(server.endpoint().port());

    const auto run = [&]() -> ruvia::task<void> {
        ruvia::http_client client(attachment.loop(), {.base_url_ = url, .versions_ = {.http1_ = false, .http2_ = true}});
        const std::string payload(12000, 'h');
        for (const std::string_view path : {"/inbound-buffered", "/inbound-stream"}) {
            auto response = (co_await client.executor().post(path).body(payload).send()).value();
            EXPECT_EQ(response.status(), ruvia::http_status::service_unavailable);
            const auto body = (co_await response.bytes()).value();
            EXPECT_NE(body.text().find("inbound_buffer_limit"), std::string_view::npos);
        }
        co_await client.shutdown();
        attachment.request_stop();
    };
    auto root = attachment.loop().submit(run()).take_value();
    std::jthread driver([&] {
        attachment.run();
    });
    driver.join();
    std::move(root).take_value();
    server.finish();
}

// The view of a streamed body read stays valid until the next read starts
// (body_reader::read). Exhausting the inbound budget meanwhile fails the body
// and frees the content nobody read, not the chunk the handler still holds.
// The request is written as frames: a PING sent after the body is
// acknowledged only once the session has handled every frame before it.
TEST(Ruvia, http2_inbound_budget_exhaustion_keeps_the_last_body_view_valid) {
    auto& state = held_view();
    state.first_read_bytes_ = 0;
    state.release_ = false;
    state.intact_ = false;
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::test::http_server_fixture server(inbound_memory_config());
    const held_view_release release_at_exit{};
    asio::ip::tcp::socket socket(io);
    socket.connect(server.endpoint());
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    std::string wire(ruvia::http2_client_preface);
    ruvia::test::append_frame(wire, ruvia::http2_frame_type::settings, 0, 0, {});
    asio::write(socket, asio::buffer(wire));
    for (;;) {
        const auto frame = ruvia::test::read_frame(socket, deadline);
        if (frame.header_.type_ == static_cast<unsigned>(ruvia::http2_frame_type::settings) && (frame.header_.flags_ & 1U) == 0) {
            break;
        }
    }
    wire.clear();
    ruvia::test::append_frame(wire, ruvia::http2_frame_type::settings, 1, 0, {});
    std::string block;
    for (const auto& field : std::array<std::pair<std::string_view, std::string_view>, 4>{{{":method", "POST"}, {":scheme", "http"}, {":authority", "localhost"}, {":path", "/inbound-held-view"}}}) {
        ruvia::hpack_encoder::encode_header(block, field.first, field.second);
    }
    // END_HEADERS, then the chunk the handler reads and keeps.
    ruvia::test::append_frame(wire, ruvia::http2_frame_type::headers, 4, 1, block);
    ruvia::test::append_frame(wire, ruvia::http2_frame_type::data, 0, 1, std::string(512, 'v'));
    asio::write(socket, asio::buffer(wire));
    while (state.first_read_bytes_.load() == 0) {
        ASSERT_LT(std::chrono::steady_clock::now(), deadline);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    // The rest outgrows the connection budget while the handler is parked.
    wire.clear();
    const std::string rest(4096, 'r');
    for (unsigned sent = 0; sent != 4; ++sent) {
        ruvia::test::append_frame(wire, ruvia::http2_frame_type::data, sent == 3 ? 1 : 0, 1, rest);
    }
    ruvia::test::append_frame(wire, ruvia::http2_frame_type::ping, 0, 0, "heldview");
    asio::write(socket, asio::buffer(wire));
    for (;;) {
        const auto frame = ruvia::test::read_frame(socket, deadline);
        if (frame.header_.type_ == static_cast<unsigned>(ruvia::http2_frame_type::ping) && (frame.header_.flags_ & 1U) != 0) {
            break;
        }
    }
    state.release_ = true;

    block.clear();
    for (bool complete = false; !complete;) {
        const auto frame = ruvia::test::read_frame(socket, deadline);
        const auto type = frame.header_.type_;
        // Credit of the dropped content returns as WINDOW_UPDATE.
        if (frame.header_.stream_id_ != 1 || type == static_cast<unsigned>(ruvia::http2_frame_type::window_update)) {
            continue;
        }
        ASSERT_TRUE(type == static_cast<unsigned>(ruvia::http2_frame_type::headers) || type == static_cast<unsigned>(ruvia::http2_frame_type::continuation));
        block.append(frame.payload_);
        complete = (frame.header_.flags_ & 4U) != 0;
    }
    std::string status;
    ruvia::hpack_decoder decoder;
    const auto error = decoder.decode(block, [&status](std::string_view name, std::string_view value) {
        if (name == ":status") {
            status = value;
        }
        return true;
    });
    EXPECT_EQ(error, ruvia::hpack_decode_status::accepted);
    EXPECT_EQ(status, "503");
    EXPECT_TRUE(state.intact_.load());
    std::error_code ignored;
    socket.close(ignored);
    server.finish();
}
#endif

TEST(Ruvia, proxy_adopted_prefix_shares_connection_inbound_budget_and_releases_on_close) {
    decltype(auto) server_io = ruvia::test::new_test_io_context();
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(server_io);
    auto loop = attachment.loop();
    std::jthread server_thread([&] {
        attachment.run();
    });
    struct stop_loop final {
        ruvia::event_loop_attachment& attachment_;
        ~stop_loop() {
            attachment_.request_stop();
        }
    } stop_guard{attachment};

    ruvia::test::tcp_port_reservation port(io);
    std::unique_ptr<ruvia::http_server> server;

    const auto setup = [&]() -> ruvia::task<void> {
        auto routes = std::make_shared<ruvia::router>(loop.worker());
        routes->add("GET", "/", [](ruvia::context& context) -> ruvia::task<ruvia::http_response> {
            co_return context.text("ok");
        });
        routes->freeze();
        server = std::make_unique<ruvia::http_server>(
            loop,
            ruvia::http_server_callbacks{.request_stream_ = [routes](ruvia::request_stream& stream) {
            return routes->dispatch(stream);
        }},
            ruvia::server_config{
                .connection_scan_interval_ = scan_interval,
                .max_inbound_buffer_bytes_per_worker_ = 10240,
                .max_inbound_buffer_bytes_per_connection_ = 6144,
            });
        server->append_listener({.address_ = "127.0.0.1", .http_ = port.endpoint().port(), .proxy_protocol_ = true});
        co_await server->start();
    };
    loop.submit(setup()).take_value().take_value();

    const std::string proxy_header = "PROXY TCP4 203.0.113.10 127.0.0.1 4567 " + std::to_string(port.endpoint().port()) + "\r\n";

    // A partial prefix sent with the PROXY header must be accounted for on close so
    // the worker budget recovers completely for subsequent connections.
    {
        test_client aborted(io, port.endpoint());
        aborted.send(proxy_header + "GET / HTTP/1.1\r\nHost: localhost\r\nX-Pad: " + std::string(4000, 'a'));
        aborted.finish_sending();
        (void)aborted.read_to_end();
        aborted.close();
    }

    // Adopted prefix bytes plus subsequent header bytes on the same connection
    // share max_inbound_buffer_bytes_per_connection_ (6144) and reject with 503.
    {
        test_client over_limit(io, port.endpoint());
        over_limit.send(proxy_header + "GET / HTTP/1.1\r\nHost: localhost\r\nX-Part1: " + std::string(4200, 'b'));
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        over_limit.send(std::string(2600, 'c') + "\r\n\r\n");
        const auto response = over_limit.read_to_end();
        EXPECT_TRUE(response.starts_with("HTTP/1.1 503 "));
        EXPECT_NE(response.find("inbound_buffer_limit"), std::string::npos);
        over_limit.close();
    }

    // After closing both connections, a normal proxied request succeeds.
    {
        test_client clean(io, port.endpoint());
        clean.send(proxy_header + "GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\nX-Part1: " + std::string(3500, 'd') + "\r\n\r\n");
        const auto response = clean.read_to_end();
        EXPECT_TRUE(response.starts_with("HTTP/1.1 200 "));
        EXPECT_TRUE(response.ends_with("\r\n\r\nok"));
        clean.close();
    }

    loop.submit(server->shutdown()).take_value().take_value();
}

}  // namespace inbound_memory_tests
