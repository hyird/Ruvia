#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <asio/ip/tcp.hpp>
#include <asio/read.hpp>
#include <asio/redirect_error.hpp>
#include <asio/steady_timer.hpp>
#include <asio/use_awaitable.hpp>
#include <gtest/gtest.h>

#include "http_client_fixture.h"
#include "http_client_result.h"
#include "ruvia/http1_chunked_body.h"
#include "ruvia/http1_server_response.h"
#include "ruvia/http_client.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_connect_udp.h"
#include "ruvia/http_header.h"
#include "ruvia/http_request.h"
#include "ruvia/json_value.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/task_group.h"
#include "worker_task_fixture.h"

namespace connection_pool_test {
using namespace ruvia::http_client_test;
using namespace ruvia::http_client_test::http_client_pool_test;
using namespace std::chrono_literals;

asio::awaitable<void> read_chunked_upload(asio::ip::tcp::socket& socket, std::string& buffered, std::string& body_out, ruvia::http_request_trailers& trailers_out) {
    ruvia::http1_chunked_body_decoder decoder;
    for (;;) {
        const auto decoded = decoder.decode(buffered);
        if (decoded.holds<ruvia::http1_chunk_decode_failure>()) {
            throw std::runtime_error("invalid upload chunk framing");
        }
        if (const auto* chunk = decoded.get_if<ruvia::decode_output>()) {
            body_out.append(chunk->text());
        }
        const bool complete = decoded.holds<ruvia::http1_chunk_decode_complete>();
        if (complete && trailers_out.append_received(decoder.extract_trailers()) != ruvia::http_request_trailer_status::accepted) {
            throw std::runtime_error("invalid upload trailers");
        }
        buffered.erase(0, decoded.consumed_bytes());
        if (complete) {
            co_return;
        }
        if (decoded.holds<ruvia::decode_need_input>()) {
            co_await asio::async_read(socket, asio::dynamic_buffer(buffered), asio::transfer_at_least(1), asio::use_awaitable);
        }
    }
}

TEST(Ruvia, http_client_construction_on_stopping_worker_rejects_stop_registration) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::worker_attachment attachment(io, {.blocking_pool_ = nullptr});
    const auto loop = attachment.worker();
    attachment.request_stop();
    EXPECT_THROW((void)ruvia::http_client(loop, {.base_url_ = "http://127.0.0.1:1"}), std::runtime_error);
    attachment.run();
}

// Trailing bytes arriving on a non-reused connection are discarded with the connection.
TEST(Ruvia, http1_response_on_a_closing_connection_discards_trailing_bytes) {
    run_with_head_peer(
        {"HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: 5\r\n\r\nhelloXjunk",
            "HTTP/1.1 407 Proxy Authentication Required\r\nContent-Length: 6\r\n\r\ndeniedHTTP/1.1 200 OK\r\n\r\n"},
        [](ruvia::http_client& client) -> ruvia::task<void> {
        auto response = unwrap_client(co_await client.executor().get("/closing").send());
        EXPECT_EQ(response_text(unwrap_client(co_await response.bytes())), "hello");
        auto result = unwrap_client(co_await client.executor().connect("target.test:443").open());
        EXPECT_NE(result.response(), nullptr);
        if (auto* r = result.response()) {
            EXPECT_TRUE(r->status().value() == 407U && response_text(unwrap_client(co_await r->bytes())) == "denied");
        }
        EXPECT_EQ(client.executor().stats().failed_requests_, 0U);
    });
}

TEST(Ruvia, http1_connect_udp_reports_a_malformed_switch_as_a_protocol_error) {
    run_with_head_peer({"HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: connect-udp\r\nContent-Type: text/plain\r\n\r\n"}, [](ruvia::http_client& client) -> ruvia::task<void> {
        const auto failure = co_await client_error_code(client.executor().connect_udp("/.well-known/masque/udp/target.test/53/").open());
        EXPECT_EQ(failure, ruvia::make_error_code(ruvia::http_client_errc::protocol_error));
    });
}

TEST(Ruvia, http_client_retries_only_idempotent_non_streaming_requests_after_reused_connection_closes) {
    unsigned connections = 0;
    unsigned retried = 0;
    unsigned non_retried = 0;
    run_scripted(
        [&](scripted_origin& origin) -> asio::awaitable<void> {
        {
            auto first = co_await origin.acceptor().async_accept(asio::use_awaitable);
            auto watched = origin.watch_scoped(first.lowest_layer());
            ++connections;
            std::string buf;
            (void)co_await read_http_head(first, buf);
            co_await write_bytes(first, http_ok("prime"));
            (void)co_await read_http_head(first, buf);
            ++retried;
        }
        {
            auto second = co_await origin.acceptor().async_accept(asio::use_awaitable);
            auto watched = origin.watch_scoped(second.lowest_layer());
            ++connections;
            std::string buf;
            (void)co_await read_http_head(second, buf);
            ++retried;
            co_await write_bytes(second, http_ok("retried"));
            (void)co_await read_http_head(second, buf);
            ++non_retried;
        }
        {
            auto third = co_await origin.acceptor().async_accept(asio::use_awaitable);
            auto watched = origin.watch_scoped(third.lowest_layer());
            ++connections;
            std::string buf;
            (void)co_await read_http_head(third, buf);
            co_await write_bytes(third, http_ok("reprime"));
            (void)co_await read_http_head(third, buf);
            if (buf.size() < 6) {
                co_await asio::async_read(third, asio::dynamic_buffer(buf), asio::transfer_exactly(6 - buf.size()), asio::use_awaitable);
            }
            ++non_retried;
            origin.stop_accepting();
        }
    },
        [](ruvia::http_client_config& cfg) {
        cfg.connection_limits_.max_open_ = 1;
    },
        [](ruvia::http_client& client) -> ruvia::task<void> {
        const auto origin = client.executor();
        auto prime = unwrap_client(co_await origin.get("/prime").send());
        EXPECT_EQ(response_text(unwrap_client(co_await prime.bytes())), "prime");
        auto retry = unwrap_client(co_await origin.get("/retry").send());
        EXPECT_EQ(response_text(unwrap_client(co_await retry.bytes())), "retried");
        EXPECT_EQ(co_await client_error_code(origin.request("POST", "/post").send()), ruvia::make_error_code(ruvia::http_client_errc::io_error));
        auto reprime = unwrap_client(co_await origin.get("/reprime").send());
        EXPECT_EQ(response_text(unwrap_client(co_await reprime.bytes())), "reprime");
        // Streaming PUT must not retry even though PUT is idempotent.
        auto upload = unwrap_client(co_await origin.request("PUT", "/stream").upload({.content_length_ = ruvia::http_content_length(6)}));
        check_client(co_await upload.body().write("abc"));
        check_client(co_await upload.body().write("def"));
        if (const auto error = co_await client_error_code(upload.body().finish())) {
            EXPECT_TRUE(*error == ruvia::http_client_errc::io_error || *error == std::errc::operation_canceled);
        }
        EXPECT_EQ(co_await client_error_code(upload.response()), ruvia::make_error_code(ruvia::http_client_errc::io_error));
        const auto stats = origin.stats();
        EXPECT_TRUE(stats.completed_requests_ == 3U && stats.failed_requests_ == 2U);
    });
    EXPECT_TRUE(connections == 3U && retried == 2U && non_retried == 2U);
}

TEST(Ruvia, http_client_abandoned_queued_request_is_never_written) {
    std::vector<std::string> request_lines;
    run_scripted(
        [&](scripted_origin& origin) -> asio::awaitable<void> {
        auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto watched = origin.watch_scoped(socket.lowest_layer());
        std::string buf;
        for (unsigned i = 0; i != 2; ++i) {
            const auto head = co_await read_http_head(socket, buf);
            request_lines.emplace_back(head.substr(0, head.find("\r\n")));
            if (!request_lines.back().starts_with("GET ")) {
                co_return;
            }
            if (i == 0) {
                asio::steady_timer delay(socket.get_executor(), 100ms);
                co_await delay.async_wait(asio::use_awaitable);
            }
            co_await write_bytes(socket, http_ok("ok"));
        }
    },
        [](ruvia::http_client_config& cfg) {
        cfg.connection_limits_.max_open_ = 1;
    },
        [](ruvia::http_client& client, scripted_origin&, asio::io_context& io, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        ruvia::task_group tasks(worker);
        tasks.spawn([](ruvia::http_client& c) -> ruvia::task<void> {
            auto response = unwrap_client(co_await c.executor().get("/first").send());
            (void)unwrap_client(co_await response.bytes());
        }(client));
        {
            auto abandoned = unwrap_client(co_await client.executor().request("POST", "/abandoned").upload({}));
            co_await yield_turns(io);
        }
        co_await tasks.join();
        auto response = unwrap_client(co_await client.executor().get("/third").send());
        EXPECT_EQ(response_text(unwrap_client(co_await response.bytes())), "ok");
    });
    EXPECT_EQ(request_lines, (std::vector<std::string>{"GET /first HTTP/1.1", "GET /third HTTP/1.1"}));
}

TEST(Ruvia, http_client_abandoned_request_cancels_its_connect_in_progress) {
    run_scripted(
        [](scripted_origin& origin) -> asio::awaitable<void> {
        auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto watched = origin.watch_scoped(socket.lowest_layer());
        // Accept TCP but stall TLS ClientHello until client cancels.
        (void)co_await drain_until_error(socket);
    },
        [](ruvia::http_client_config& cfg, const scripted_origin& origin, std::string& url) {
        url = origin.url(true);
        cfg.base_url_ = url;
        cfg.connection_limits_.max_open_ = 1;
        cfg.connect_timeout_ = 5s;
        cfg.request_timeout_ = 10s;
    },
        [](ruvia::http_client& client, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        {
            auto abandoned = unwrap_client(co_await client.executor().request("POST", "/abandoned").upload({}));
            (void)co_await ruvia::sleep_for(worker, 100ms);
            const auto stats = client.executor().stats();
            EXPECT_EQ(stats.in_flight_requests_ + stats.buffered_requests_, 1U);
        }
        const auto started = std::chrono::steady_clock::now();
        while (client.executor().stats().in_flight_requests_ + client.executor().stats().buffered_requests_ != 0) {
            if (std::chrono::steady_clock::now() - started >= 2s) {
                throw std::runtime_error("abandoned connect kept its pool slot leased");
            }
            (void)co_await ruvia::sleep_for(worker, 10ms);
        }
        EXPECT_EQ(client.executor().stats().failed_requests_, 1U);
    });
}

TEST(Ruvia, http1_client_local_close_keeps_upload_writable_while_receiving_an_early_response) {
    run_scripted(
        [](scripted_origin& origin) -> asio::awaitable<void> {
        auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto watched = origin.watch_scoped(socket.lowest_layer());
        (void)co_await read_http_head(socket);
        co_await write_bytes(socket, "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\n");
        std::array<char, 3> body;
        co_await asio::async_read(socket, asio::buffer(body), asio::use_awaitable);
        EXPECT_EQ(std::string_view(body.data(), body.size()), "abc");
        co_await write_bytes(socket, "ok");
        EXPECT_EQ(co_await drain_until_error(socket), asio::error::eof);
    },
        [](ruvia::http_client_config& cfg) {
        cfg.versions_.http2_ = false;
    },
        [](ruvia::http_client& client) -> ruvia::task<void> {
        auto exchange = unwrap_client(co_await client.executor().post("/early").set_header("Connection", "close").upload({.content_length_ = 3}));
        auto response = unwrap_client(co_await exchange.response());
        check_client(co_await exchange.body().write("abc"));
        check_client(co_await exchange.body().finish());
        EXPECT_EQ(response_text(unwrap_client(co_await response.bytes())), "ok");
    });
}

// RFC 9110 §7.5: a persistent early final response does not cancel content that was already released.
TEST(Ruvia, http_client_finishes_upload_after_an_early_persistent_response_before_reusing_connection) {
    enum class release_mode : std::uint8_t { immediate,
        continued,
        timed_out,
        redirect_without_location };
    for (const auto mode : {release_mode::immediate, release_mode::continued, release_mode::timed_out, release_mode::redirect_without_location}) {
        const bool timeout_release = mode == release_mode::timed_out;
        const bool expect_continue = mode == release_mode::continued || timeout_release;
        const bool missing_location = mode == release_mode::redirect_without_location;
        for (const bool known_length : {false, true}) {
            std::string request_body;
            ruvia::http_request_trailers request_trailers;
            std::string next_request;
            run_scripted(
                [&](scripted_origin& origin) -> asio::awaitable<void> {
                auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
                auto watched = origin.watch_scoped(socket.lowest_layer());
                std::string buf;
                (void)co_await read_http_head(socket, buf);
                if (timeout_release && buf.empty()) {
                    co_await asio::async_read(socket, asio::dynamic_buffer(buf), asio::transfer_at_least(1), asio::use_awaitable);
                }
                std::string reply = (expect_continue && !timeout_release) ? "HTTP/1.1 100 Continue\r\n\r\n" : "";
                reply += missing_location ? "HTTP/1.1 303 See Other\r\nContent-Length: 2\r\n\r\nok" : http_ok("ok");
                co_await write_bytes(socket, reply);
                if (known_length) {
                    if (buf.size() < 3) {
                        co_await asio::async_read(socket, asio::dynamic_buffer(buf), asio::transfer_exactly(3 - buf.size()), asio::use_awaitable);
                    }
                    request_body.assign(buf.data(), 3);
                    buf.erase(0, 3);
                } else {
                    co_await read_chunked_upload(socket, buf, request_body, request_trailers);
                }
                next_request = co_await read_http_head(socket, buf);
                co_await write_bytes(socket, http_ok("next", true));
            },
                [](ruvia::http_client_config& cfg) {
                cfg.connection_limits_.max_open_ = 1;
            },
                [&](ruvia::http_client& client) -> ruvia::task<void> {
                ruvia::http_client_upload_config upload{
                    .content_length_ = known_length ? std::optional<ruvia::http_content_length>{3} : std::nullopt,
                    .expectation_ = expect_continue ? ruvia::http_client_request_expectation::continue_ : ruvia::http_client_request_expectation::none,
                    .continue_timeout_ = timeout_release ? ruvia::timeout_duration{20ms} : std::chrono::duration<std::uint64_t, std::milli>{(std::numeric_limits<std::uint64_t>::max)()},
                };
                auto exchange = unwrap_client(co_await client.executor().request("POST", "/early").upload(upload));
                if (timeout_release) {
                    check_client(co_await exchange.body().write("a"));
                } else {
                    check_client(co_await exchange.body().write(""));
                }
                auto response = unwrap_client(co_await exchange.response());
                EXPECT_EQ(response.status().value(), missing_location ? 303U : 200U);
                EXPECT_EQ(response_text(unwrap_client(co_await response.bytes())), "ok");
                EXPECT_TRUE(unwrap_client(response.body().verify_complete()));
                EXPECT_TRUE(!exchange.body().complete() && client.executor().stats().in_flight_requests_ == 1U);
                check_client(co_await exchange.body().write(timeout_release ? "bc" : "abc"));
                const std::array trailers{ruvia::http_header_view{"X-End", "retained"}};
                check_client(co_await exchange.body().finish(known_length ? std::span<const ruvia::http_header_view>{} : std::span<const ruvia::http_header_view>(trailers)));
                const auto late = co_await exchange.body().write("late");
                EXPECT_FALSE(late);
                if (!late) {
                    const auto& failure = late.error();
                    EXPECT_EQ(failure.code(), std::errc::operation_canceled);
                    EXPECT_TRUE(failure.request_written());
                    const auto* info = failure.connection_info();
                    EXPECT_TRUE(info && info->id_ == response.connection_info().id_);
                }
                auto next = unwrap_client(co_await client.executor().get("/next").send());
                EXPECT_EQ(response_text(unwrap_client(co_await next.bytes())), "next");
            });
            EXPECT_EQ(request_body, "abc");
            EXPECT_EQ(request_trailers.field("x-end"), known_length ? std::nullopt : std::optional<std::string_view>("retained"));
            EXPECT_TRUE(next_request.starts_with("GET /next HTTP/1.1\r\n"));
        }
    }
}

TEST(Ruvia, http1_client_continue_wait_preserves_read_timeout_for_pending_upload) {
    run_scripted(
        [](scripted_origin& origin) -> asio::awaitable<void> {
        auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto watched = origin.watch_scoped(socket.lowest_layer());
        (void)co_await read_http_head(socket);
        EXPECT_EQ(co_await drain_until_error(socket), asio::error::eof);
    },
        [](ruvia::http_client_config& cfg) {
        cfg.versions_.http2_ = false;
        cfg.read_timeout_ = 100ms;
    },
        [](ruvia::http_client& client) -> ruvia::task<void> {
        auto exchange = unwrap_client(co_await client.executor().post("/continue").upload({.expectation_ = ruvia::http_client_request_expectation::continue_, .continue_timeout_ = 10s}));
        const auto timeout = std::make_error_code(std::errc::timed_out);
        EXPECT_EQ(co_await client_error_code(exchange.body().write("pending")), timeout);
        EXPECT_EQ(co_await client_error_code(exchange.response()), timeout);
    });
}

TEST(Ruvia, http1_client_final_chunk_restarts_response_inactivity_after_continue_wait) {
    run_scripted(
        [](scripted_origin& origin) -> asio::awaitable<void> {
        auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto watched = origin.watch_scoped(socket.lowest_layer());
        std::string buffered;
        (void)co_await read_http_head(socket, buffered);
        std::string body;
        ruvia::http_request_trailers trailers;
        co_await read_chunked_upload(socket, buffered, body, trailers);
        EXPECT_EQ(trailers.field("x-end"), std::optional<std::string_view>("done"));
        // Each wait fits the inactivity budget, but their sum does not.
        asio::steady_timer delay(socket.get_executor(), 300ms);
        co_await delay.async_wait(asio::use_awaitable);
        co_await write_bytes(socket, http_ok("received", true));
    },
        [](ruvia::http_client_config& cfg) {
        cfg.versions_.http2_ = false;
        cfg.read_timeout_ = 500ms;
    },
        [](ruvia::http_client& client) -> ruvia::task<void> {
        auto exchange = unwrap_client(co_await client.executor().post("/continue").upload({.expectation_ = ruvia::http_client_request_expectation::continue_, .continue_timeout_ = 300ms}));
        const std::array trailers{ruvia::http_header_view{"X-End", "done"}};
        check_client(co_await exchange.body().finish(trailers));
        auto response = unwrap_client(co_await exchange.response());
        EXPECT_EQ(response_text(unwrap_client(co_await response.bytes())), "received");
    });
}

TEST(Ruvia, http1_client_fixed_length_finish_restarts_response_inactivity_without_a_final_chunk) {
    run_scripted(
        [](scripted_origin& origin) -> asio::awaitable<void> {
        auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto watched = origin.watch_scoped(socket.lowest_layer());
        std::string buffered;
        (void)co_await read_http_head(socket, buffered);
        if (buffered.empty()) {
            co_await asio::async_read(socket, asio::dynamic_buffer(buffered), asio::transfer_exactly(1), asio::use_awaitable);
        }
        EXPECT_EQ(buffered, "x");
        origin.advance();
        co_await origin.wait_for_release();
        asio::steady_timer delay(socket.get_executor(), 300ms);
        co_await delay.async_wait(asio::use_awaitable);
        co_await write_bytes(socket, http_ok("received", true));
    },
        [](ruvia::http_client_config& cfg) {
        cfg.versions_.http2_ = false;
        cfg.read_timeout_ = 500ms;
    },
        [](ruvia::http_client& client, scripted_origin& origin, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        auto exchange = unwrap_client(co_await client.executor().post("/fixed").upload({.content_length_ = 1}));
        check_client(co_await exchange.body().write("x"));
        co_await origin.reach(1);
        (void)co_await ruvia::sleep_for(worker, 300ms);
        check_client(co_await exchange.body().finish());
        origin.release();
        auto response = unwrap_client(co_await exchange.response());
        EXPECT_EQ(response_text(unwrap_client(co_await response.bytes())), "received");
    });
}

TEST(Ruvia, http1_client_reports_upload_length_failure_after_complete_early_response) {
    run_scripted(
        [](scripted_origin& origin) -> asio::awaitable<void> {
        auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto watched = origin.watch_scoped(socket.lowest_layer());
        (void)co_await read_http_head(socket);
        co_await write_bytes(socket, http_ok("ok"));
        EXPECT_EQ(co_await drain_until_error(socket), asio::error::eof);
    },
        [](ruvia::http_client_config& cfg) {
        cfg.versions_.http2_ = false;
    },
        [](ruvia::http_client& client) -> ruvia::task<void> {
        auto exchange = unwrap_client(co_await client.executor().post("/short").upload({.content_length_ = 3}));
        auto response = unwrap_client(co_await exchange.response());
        EXPECT_EQ(response_text(unwrap_client(co_await response.bytes())), "ok");
        EXPECT_EQ(co_await client_error_code(exchange.body().finish()), ruvia::make_error_code(ruvia::http_client_errc::invalid_request));
        EXPECT_TRUE(unwrap_client(response.body().verify_complete()));
    });
}

TEST(Ruvia, http1_client_short_upload_releases_slot_with_unread_early_response) {
    run_scripted(
        [](scripted_origin& origin) -> asio::awaitable<void> {
        auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto watched = origin.watch_scoped(socket.lowest_layer());
        (void)co_await read_http_head(socket);
        co_await write_bytes(socket, "HTTP/1.1 200 OK\r\nContent-Length: 1000\r\n\r\n01234567890123456789");
        const auto ec = co_await drain_until_error(socket);
        EXPECT_TRUE(ec == asio::error::eof || ec == asio::error::connection_reset) << ec.message();
        auto next = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto next_watch = origin.watch_scoped(next.lowest_layer());
        (void)co_await read_http_head(next);
        co_await write_bytes(next, http_ok("next", true));
    },
        [](ruvia::http_client_config& cfg) {
        cfg.versions_.http2_ = false;
        cfg.max_response_bytes_ = 16;
        cfg.connection_limits_.max_open_ = 1;
        cfg.request_timeout_ = 5s;
    },
        [](ruvia::http_client& client) -> ruvia::task<void> {
        auto exchange = unwrap_client(co_await client.executor().post("/short").upload({.content_length_ = 3}));
        auto response = unwrap_client(co_await exchange.response());
        EXPECT_EQ(response.status(), ruvia::http_status::ok);
        const auto invalid = ruvia::make_error_code(ruvia::http_client_errc::invalid_request);
        EXPECT_EQ(co_await client_error_code(exchange.body().finish()), invalid);
        auto next = unwrap_client(co_await client.executor().with_options({.timeout_ = 1s}).get("/next").send());
        EXPECT_EQ(response_text(unwrap_client(co_await next.bytes())), "next");
    });
}

TEST(Ruvia, http1_client_cancelled_upload_releases_blocked_socket_after_complete_response) {
    ruvia::stop_source stop;
    run_scripted(
        [&stop](scripted_origin& origin) -> asio::awaitable<void> {
        auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto watched = origin.watch_scoped(socket.lowest_layer());
        socket.set_option(asio::socket_base::receive_buffer_size(64 * 1024));
        (void)co_await read_http_head(socket);
        co_await write_bytes(socket, http_ok("ok"));
        std::array<char, 1> prefix;
        co_await asio::async_read(socket, asio::buffer(prefix), asio::use_awaitable);
        stop.request_stop();
        // Keep the first socket open without draining the rest of the chunk.
        auto next = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto next_watch = origin.watch_scoped(next.lowest_layer());
        (void)co_await read_http_head(next);
        co_await write_bytes(next, http_ok("next", true));
    },
        [](ruvia::http_client_config& cfg) {
        cfg.versions_.http2_ = false;
        cfg.connection_limits_.max_open_ = 1;
        cfg.request_timeout_ = 5s;
    },
        [&stop](ruvia::http_client& client) -> ruvia::task<void> {
        constexpr std::size_t size = 16 * 1024 * 1024;
        auto exchange = unwrap_client(co_await client.executor().post("/early").upload({.max_chunk_bytes_ = size}));
        auto response = unwrap_client(co_await exchange.response());
        EXPECT_EQ(response_text(unwrap_client(co_await response.bytes())), "ok");
        EXPECT_EQ(co_await client_error_code(exchange.body().write(std::string(size, 'x'), {.stop_token_ = stop.token()})), std::make_error_code(std::errc::operation_canceled));
        auto next = unwrap_client(co_await client.executor().with_options({.timeout_ = 1s}).get("/next").send());
        EXPECT_EQ(response_text(unwrap_client(co_await next.bytes())), "next");
    });
}

TEST(Ruvia, http_client_upload_abandonment_timeout_and_transport_reset_during_response) {
    // 1. Abandoned upload cancels retained incomplete response and recovers slot.
    run_scripted(
        [](scripted_origin& origin) -> asio::awaitable<void> {
        {
            auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
            auto watched = origin.watch_scoped(socket.lowest_layer());
            (void)co_await read_http_head(socket);
            co_await write_bytes(socket, "HTTP/1.1 200 OK\r\nContent-Length: 1\r\n\r\n");
            const auto ec = co_await drain_until_error(socket);
            if (ec != asio::error::eof && ec != asio::error::connection_reset) {
                throw std::runtime_error("abandoned HTTP/1 upload did not close");
            }
        }
        auto next = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto watched = origin.watch_scoped(next.lowest_layer());
        (void)co_await read_http_head(next);
        co_await write_bytes(next, http_ok("next", true));
    },
        [](ruvia::http_client_config& cfg) {
        cfg.connection_limits_.max_open_ = 1;
        cfg.request_timeout_ = 1s;
    },
        [](ruvia::http_client& client) -> ruvia::task<void> {
        std::optional<ruvia::http_client_response> response;
        {
            auto exchange = unwrap_client(co_await client.executor().post("/abandoned").upload({.content_length_ = 6}));
            response.emplace(unwrap_client(co_await exchange.response()));
            EXPECT_FALSE(unwrap_client(response->body().verify_complete()));
        }
        EXPECT_EQ(co_await client_error_code(response->bytes()), std::make_error_code(std::errc::operation_canceled));
        auto next = unwrap_client(co_await client.executor().get("/next").send());
        EXPECT_EQ(response_text(unwrap_client(co_await next.bytes())), "next");
    });

    // 2. Request timeout bounds an unfinished upload even after response completion.
    run_scripted(
        [](scripted_origin& origin) -> asio::awaitable<void> {
        {
            auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
            auto watched = origin.watch_scoped(socket.lowest_layer());
            (void)co_await read_http_head(socket);
            co_await write_bytes(socket, http_ok("ok"));
            (void)co_await drain_until_error(socket);
            origin.advance();
        }
        auto next = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto watched = origin.watch_scoped(next.lowest_layer());
        (void)co_await read_http_head(next);
        co_await write_bytes(next, http_ok("next", true));
    },
        [](ruvia::http_client_config& cfg) {
        cfg.connection_limits_.max_open_ = 1;
        cfg.request_timeout_ = 100ms;
    },
        [](ruvia::http_client& client, scripted_origin& origin) -> ruvia::task<void> {
        auto exchange = unwrap_client(co_await client.executor().request("POST", "/unfinished").upload({}));
        auto response = unwrap_client(co_await exchange.response());
        (void)unwrap_client(co_await response.bytes());
        co_await origin.reach(1);
        auto next = unwrap_client(co_await client.executor().get("/after-timeout").send());
        EXPECT_TRUE(response_text(unwrap_client(co_await next.bytes())) == "next" && client.executor().stats().failed_requests_ == 1U);
        EXPECT_EQ(co_await client_error_code(exchange.body().write("late")), std::make_error_code(std::errc::timed_out));
    });

    // 3. Peer RST during unread response reports io_error to upload writer.
    run_scripted(
        [](scripted_origin& origin) -> asio::awaitable<void> {
        auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto watched = origin.watch_scoped(socket.lowest_layer());
        (void)co_await read_http_head(socket);
        co_await write_bytes(socket, "HTTP/1.1 200 OK\r\nContent-Length: 1000\r\n\r\n0123456789012345678901234567890123456789");
        std::array<char, 4096> input{};
        for (std::size_t received = 0; received < 64 * 1024;) {
            received += co_await socket.async_read_some(asio::buffer(input), asio::use_awaitable);
        }
        socket.set_option(asio::socket_base::linger(true, 0));
        socket.close();
    },
        [](ruvia::http_client_config& cfg) {
        cfg.max_response_bytes_ = 16;
        cfg.connection_limits_.max_open_ = 1;
    },
        [](ruvia::http_client& client) -> ruvia::task<void> {
        auto exchange = unwrap_client(co_await client.executor().request("POST", "/reset").upload({}));
        auto response = unwrap_client(co_await exchange.response());
        EXPECT_EQ(response.status(), ruvia::http_status::ok);
        const std::string chunk(16 * 1024, 'u');
        std::optional<std::error_code> upload_error;
        for (int i = 0; i < 1024 && !upload_error; ++i) {
            upload_error = co_await client_error_code(exchange.body().write(chunk));
        }
        EXPECT_EQ(upload_error, ruvia::make_error_code(ruvia::http_client_errc::io_error));
    });
}

TEST(Ruvia, http_client_tunnel_abort_discards_unread_input_after_wire_retirement) {
    for (const bool shutdown : {false, true}) {
        run_with_head_peer(
            {"HTTP/1.1 200 Connection Established\r\n\r\nunread", http_ok("next", true)},
            [](ruvia::http_client_config& cfg) {
            cfg.connection_limits_.max_open_ = 1;
        },
            [shutdown](ruvia::http_client& client) -> ruvia::task<void> {
            auto result = unwrap_client(co_await client.executor().connect("target.test:443").open());
            if (!result.tunnel()) {
                throw std::runtime_error("CONNECT rejected");
            }
            auto& tunnel = result.tunnel()->stream();
            check_client(co_await tunnel.finish());
            // Reusing the only slot requires the tunnel driver to have retired.
            auto next = unwrap_client(co_await client.executor().get("/next").send());
            EXPECT_EQ(response_text(unwrap_client(co_await next.bytes())), "next");
            auto pending = tunnel.read();
            if (shutdown) {
                co_await client.shutdown();
            }
            tunnel.abort();
            tunnel.abort();
            EXPECT_TRUE(tunnel.aborted());
            const auto read = co_await std::move(pending);
            EXPECT_TRUE(!read && read.error() == std::errc::operation_canceled);
            EXPECT_EQ(co_await system_error_code(tunnel.finish()), std::make_error_code(std::errc::operation_canceled));
        });
    }
}

TEST(Ruvia, http_capsule_tunnel_abort_overrides_cached_peer_eof) {
    run_with_head_peer({"HTTP/1.1 200 Connection Established\r\n\r\n"}, [](ruvia::http_client& client) -> ruvia::task<void> {
        auto result = unwrap_client(co_await client.executor().connect("target.test:443").open());
        if (!result.tunnel()) {
            throw std::runtime_error("CONNECT rejected");
        }
        auto& tunnel = result.tunnel()->stream();
        auto capsules = tunnel.capsules();
        EXPECT_FALSE(unwrap_client(co_await capsules.read()));
        auto pending = capsules.read();
        tunnel.abort();
        const auto read = co_await std::move(pending);
        EXPECT_TRUE(!read && read.error() == std::errc::operation_canceled);
        const auto repeated = co_await capsules.read();
        EXPECT_TRUE(!repeated && repeated.error() == std::errc::operation_canceled);
    });
}

TEST(Ruvia, http_capsule_tunnel_abort_overrides_cached_finish) {
    run_with_head_peer({"HTTP/1.1 200 Connection Established\r\n\r\n"}, [](ruvia::http_client& client) -> ruvia::task<void> {
        auto result = unwrap_client(co_await client.executor().connect("target.test:443").open());
        if (!result.tunnel()) {
            throw std::runtime_error("CONNECT rejected");
        }
        auto& tunnel = result.tunnel()->stream();
        auto capsules = tunnel.capsules();
        check_client(co_await capsules.finish());
        EXPECT_FALSE(unwrap_client(co_await capsules.read()));
        check_client(co_await capsules.finish());
        auto late_finish = capsules.finish();
        tunnel.abort();
        const auto finished = co_await std::move(late_finish);
        EXPECT_TRUE(!finished && finished.error() == std::errc::operation_canceled);
    });
}

TEST(Ruvia, http1_client_explicit_close_during_informational_delivery_preserves_close_reason) {
    run_scripted(
        [](scripted_origin& origin) -> asio::awaitable<void> {
        auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto watched = origin.watch_scoped(socket.lowest_layer());
        (void)co_await read_http_head(socket);
        co_await write_bytes(socket, http_ok("first"));
        (void)co_await read_http_head(socket);
        co_await write_bytes(socket, "HTTP/1.1 103 Early Hints\r\n\r\n");
        EXPECT_EQ(co_await drain_until_error(socket), asio::error::eof);
        auto next = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto next_watch = origin.watch_scoped(next.lowest_layer());
        (void)co_await read_http_head(next);
        co_await write_bytes(next, http_ok("next", true));
    },
        [](ruvia::http_client_config& cfg) {
        cfg.versions_.http2_ = false;
        cfg.connection_limits_.max_open_ = 1;
    },
        [](ruvia::http_client& client) -> ruvia::task<void> {
        const auto executor = client.executor();
        auto first = unwrap_client(co_await executor.get("/first").send());
        EXPECT_EQ(response_text(unwrap_client(co_await first.bytes())), "first");
        const auto id = first.connection_info().id_;
        auto request = executor.get("/hints");
        request.configure({.informational_ = [&executor, id](ruvia::http_status_code, const ruvia::http_header_block&, ruvia::stop_token stop) -> ruvia::task<void> {
            EXPECT_TRUE(executor.close_connection(id));
            EXPECT_TRUE(stop.stop_requested());
            co_return;
        }});
        EXPECT_EQ(co_await client_error_code(std::move(request).send()), ruvia::make_error_code(ruvia::http_client_errc::closing));
        auto next = unwrap_client(co_await executor.get("/next").send());
        EXPECT_NE(next.connection_info().id_, id);
        EXPECT_EQ(response_text(unwrap_client(co_await next.bytes())), "next");
    });
}

TEST(Ruvia, http1_client_explicit_close_retires_half_closed_tunnel) {
    run_with_head_peer(
        {"HTTP/1.1 200 Connection Established\r\n\r\n", http_ok("next", true)},
        [](ruvia::http_client_config& cfg) {
        cfg.connection_limits_.max_open_ = 1;
    },
        [](ruvia::http_client& client) -> ruvia::task<void> {
        const auto executor = client.executor();
        auto result = unwrap_client(co_await executor.connect("target.test:443").open());
        if (!result.tunnel()) {
            throw std::runtime_error("CONNECT rejected");
        }
        auto& tunnel = result.tunnel()->stream();
        EXPECT_FALSE(unwrap_client(co_await tunnel.read()));
        const auto id = result.tunnel()->connection_info().id_;
        EXPECT_TRUE(executor.close_connection(id));
        EXPECT_FALSE(executor.close_connection(id));
        // Read before yielding the worker to the retiring tunnel driver.
        EXPECT_EQ(co_await system_error_code(tunnel.read()), ruvia::make_error_code(ruvia::http_client_errc::closing));
        EXPECT_EQ(co_await system_error_code(tunnel.finish()), ruvia::make_error_code(ruvia::http_client_errc::closing));
        auto next = unwrap_client(co_await executor.get("/next").send());
        EXPECT_EQ(response_text(unwrap_client(co_await next.bytes())), "next");
        EXPECT_EQ(co_await system_error_code(tunnel.read()), ruvia::make_error_code(ruvia::http_client_errc::closing));
        EXPECT_EQ(executor.stats().failed_requests_, 1U);
    });
}

TEST(Ruvia, http_capsule_cached_fin_observes_explicit_connection_close) {
    run_with_head_peer({"HTTP/1.1 200 Connection Established\r\n\r\n"}, [](ruvia::http_client& client) -> ruvia::task<void> {
        const auto executor = client.executor();
        auto result = unwrap_client(co_await executor.connect("target.test:443").open());
        if (!result.tunnel()) {
            throw std::runtime_error("CONNECT rejected");
        }
        auto capsules = result.tunnel()->stream().capsules();
        EXPECT_FALSE(unwrap_client(co_await capsules.read()));
        auto pending = capsules.read();
        EXPECT_TRUE(executor.close_connection(result.tunnel()->connection_info().id_));
        EXPECT_EQ(co_await system_error_code(std::move(pending)), ruvia::make_error_code(ruvia::http_client_errc::closing));
    });
}

TEST(Ruvia, http_capsule_and_datagram_reads_report_tunnel_timeout_after_peer_fin) {
    for (const bool datagrams : {false, true}) {
        run_with_head_peer(
            {"HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: connect-udp\r\nCapsule-Protocol: ?1\r\n\r\n", http_ok("next", true)},
            [](ruvia::http_client_config& cfg) {
            cfg.connection_limits_.max_open_ = 1;
        },
            [datagrams](ruvia::http_client& client) -> ruvia::task<void> {
            auto opened = unwrap_client(co_await client.executor().connect_udp("/.well-known/masque/udp/target.test/53/").open({.idle_timeout_ = 100ms}));
            if (!opened.tunnel()) {
                throw std::runtime_error("CONNECT-UDP rejected");
            }
            auto& tunnel = opened.tunnel()->stream();
            const auto exercise = [&client](auto stream) -> ruvia::task<void> {
                EXPECT_FALSE(unwrap_client(co_await stream.read()));
                auto pending = stream.read();
                // The next request needs the only slot, held until the tunnel times out.
                auto next = unwrap_client(co_await client.executor().get("/next").send());
                EXPECT_EQ(response_text(unwrap_client(co_await next.bytes())), "next");
                const auto timeout = std::make_error_code(std::errc::timed_out);
                EXPECT_EQ(co_await system_error_code(std::move(pending)), timeout);
                // Failed output aborts the adapter, not the original timeout.
                EXPECT_EQ(co_await system_error_code(stream.finish()), timeout);
                EXPECT_EQ(co_await system_error_code(stream.read()), timeout);
            };
            if (datagrams) {
                co_await exercise(tunnel.udp());
            } else {
                co_await exercise(tunnel.capsules());
            }
        });
    }
}

TEST(Ruvia, http_capsule_client_charges_partial_payload_before_frame_completion) {
    std::string wire{"HTTP/1.1 200 Connection Established\r\n\r\n"};
    std::array<std::byte, 16> header;
    const auto encoded = ruvia::encode_http_capsule_header(header, 17, 65536);
    ASSERT_TRUE(encoded);
    wire.append(ruvia::as_chars(std::span<const std::byte>(header)).data(), *encoded);
    wire.append(49152, 'x');
    run_with_head_peer(
        {wire, http_ok("next", true)},
        [](ruvia::http_client_config& cfg) {
        cfg.max_response_bytes_ = 4096;
        cfg.connection_limits_.max_open_ = 1;
    },
        [](ruvia::http_client& client) -> ruvia::task<void> {
        auto result = unwrap_client(co_await client.executor().connect("target.test:443").open());
        if (!result.tunnel()) {
            throw std::runtime_error("CONNECT rejected");
        }
        {
            auto stream = result.tunnel()->stream().capsules();
            const auto read = co_await stream.read();
            EXPECT_TRUE(!read && read.error() == ruvia::http_client_errc::result_budget_exceeded);
        }
        auto next = unwrap_client(co_await client.executor().get("/next").send());
        EXPECT_EQ(response_text(unwrap_client(co_await next.bytes())), "next");
    },
        {.result_budget_ = {.max_in_flight_bytes_ = 32768}});
}

TEST(Ruvia, http_capsule_client_retains_payloads_across_reads_and_rejects_truncated_frames) {
    for (const bool truncated : {false, true}) {
        std::string first_payload(128 * 1024 + 17, 'a');
        first_payload[4095] = '\0';
        first_payload[8192] = '\xff';
        const std::string second_payload(4096, 'b');
        std::string wire{"HTTP/1.1 200 Connection Established\r\n\r\n"};
        const auto append_capsule = [&](std::uint64_t type, std::string_view payload) {
            std::array<std::byte, 16> header;
            const auto encoded = ruvia::encode_http_capsule_header(header, type, payload.size());
            if (!encoded) {
                throw std::runtime_error("invalid test capsule header");
            }
            wire.append(ruvia::as_chars(std::span<const std::byte>(header)).data(), *encoded);
            wire.append(payload);
        };
        append_capsule(17, first_payload);
        append_capsule(18, second_payload);
        if (truncated) {
            wire.pop_back();
        } else {
            append_capsule(19, {});
        }
        run_with_head_peer({wire}, [&](ruvia::http_client& client) -> ruvia::task<void> {
            auto result = unwrap_client(co_await client.executor().connect("target.test:443").open());
            EXPECT_NE(result.tunnel(), nullptr);
            if (result.tunnel() == nullptr) {
                co_return;
            }
            std::optional<ruvia::http_capsule> retained;
            {
                auto stream = result.tunnel()->stream().capsules();
                retained = unwrap_client(co_await stream.read());
                EXPECT_TRUE(retained && retained->type() == 17 && retained->text() == first_payload);
                const auto second_res = co_await stream.read();
                if (truncated) {
                    EXPECT_TRUE(!second_res && second_res.error() == std::errc::protocol_error);
                } else {
                    EXPECT_TRUE(second_res && *second_res && (*second_res)->type() == 18 && (*second_res)->text() == second_payload);
                    const ruvia::operation_options expired{.timeout_ = ruvia::operation_timeout(std::chrono::steady_clock::time_point{})};
                    const auto missed = co_await stream.read(expired);
                    EXPECT_TRUE(!missed && missed.error() == std::errc::timed_out);
                    const auto empty = unwrap_client(co_await stream.read());
                    EXPECT_TRUE(empty && empty->type() == 19 && empty->text().empty());
                    EXPECT_FALSE(unwrap_client(co_await stream.read()).has_value());
                    const auto late = co_await stream.finish(expired);
                    EXPECT_TRUE(!late && late.error() == std::errc::timed_out);
                    check_client(co_await stream.finish());
                }
            }
            EXPECT_TRUE(retained && retained->text() == first_payload);
        });
    }
}

// RFC 10025 §5.8: CONNECT-UDP tunnels to another authority carry no origin cookies.
TEST(Ruvia, http_client_scopes_cookies_to_the_origin_authority_for_tunnels) {
    run_with_head_peer(
        std::vector<std::string>{
            "HTTP/1.1 407 Proxy Authentication Required\r\nSet-Cookie: tunnel=other\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
            http_ok("", true),
        },
        [](ruvia::http_client_config& cfg) {
        cfg.cookies_ = {{"sid", "secret"}};
        cfg.received_cookies_ = ruvia::http_client_received_cookie_policy::retain_and_send;
    },
        [](ruvia::http_client& client, scripted_head_peer& peer) -> ruvia::task<void> {
        const std::array fields{ruvia::http_header_view{"Capsule-Protocol", "?1"}};
        auto result = unwrap_client(co_await client.executor().connect("proxy.test:8443").protocol("Connect-Udp").target("/.well-known/masque/udp/target.test/53/").headers(fields).open());
        EXPECT_TRUE(result.tunnel() == nullptr && result.response() != nullptr);
        if (auto* r = result.response()) {
            EXPECT_TRUE(r->status().value() == 407U && unwrap_client(co_await r->bytes()).empty());
        }
        auto origin = unwrap_client(co_await client.executor().get("/").send());
        EXPECT_TRUE(unwrap_client(co_await origin.bytes()).empty());
        co_await peer.wait();
        EXPECT_EQ(peer.requests_.size(), 2U);
        if (peer.requests_.size() == 2U) {
            EXPECT_EQ(peer.requests_[0].find("secret"), std::string::npos);
            EXPECT_NE(peer.requests_[1].find("sid=secret"), std::string::npos);
            EXPECT_EQ(peer.requests_[1].find("tunnel=other"), std::string::npos);
        }
    });
}

TEST(Ruvia, http_client_redirect_body_failures_keep_final_connection_and_hop_count) {
    run_scripted(
        [](scripted_origin& origin) -> asio::awaitable<void> {
        for (const bool truncate : {true, false}) {
            auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
            auto watched = origin.watch_scoped(socket.lowest_layer());
            std::string buffered;
            (void)co_await read_http_head(socket, buffered);
            co_await write_bytes(socket, "HTTP/1.1 302 Found\r\nLocation: /next\r\nContent-Length: 0\r\n\r\n");
            (void)co_await read_http_head(socket, buffered);
            co_await write_bytes(socket, "HTTP/1.1 307 Temporary Redirect\r\nLocation: /final\r\nContent-Length: 0\r\n\r\n");
            (void)co_await read_http_head(socket, buffered);
            if (truncate) {
                co_await write_bytes(socket, "HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\nx");
            } else {
                co_await write_bytes(socket, http_ok("not-json", true));
            }
        }
    },
        [](ruvia::http_client_config& cfg) {
        cfg.connection_limits_.max_open_ = 1;
    },
        [](ruvia::http_client& client) -> ruvia::task<void> {
        std::uint64_t previous_id = 0;
        for (const bool truncate : {true, false}) {
            auto response = unwrap_client(co_await client.executor().get("/start").redirects(2).send());
            const auto& info = response.connection_info();
            EXPECT_TRUE(info.reused_);
            EXPECT_NE(info.id_, previous_id);
            previous_id = info.id_;
            const auto result = co_await response.json<ruvia::json_value>();
            EXPECT_FALSE(result);
            if (!result) {
                const auto& failure = result.error();
                EXPECT_EQ(failure.code(), truncate ? ruvia::http_client_errc::protocol_error : ruvia::http_client_errc::invalid_json);
                EXPECT_EQ(failure.redirect_hops(), 2U);
                EXPECT_TRUE(failure.request_written());
                const auto* connection = failure.connection_info();
                EXPECT_TRUE(connection && connection->id_ == info.id_ && connection->reused_);
            }
        }
    });
}

TEST(Ruvia, http_client_upload_redirect_replays_only_caller_fields_and_reselects_cookies_per_path) {
    const std::string cookie = "client=" + std::string(512, 'x');
    run_with_head_peer(
        std::vector<std::string>{
            "HTTP/1.1 303 See Other\r\nLocation: /stage/next\r\nSet-Cookie: step=2; Path=/stage\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
            "HTTP/1.1 307 Temporary Redirect\r\nLocation: /done\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
            http_ok("", true),
        },
        [](ruvia::http_client_config& cfg) {
        cfg.received_cookies_ = ruvia::http_client_received_cookie_policy::retain_and_send;
    },
        [&](ruvia::http_client& client, scripted_head_peer& peer) -> ruvia::task<void> {
        auto exchange = unwrap_client(co_await client.executor().post("/start").append_header("X-Order", "first").append_header("Cookie", cookie).append_header("Content-Type", "text/plain").append_header("X-Order", "last").redirects(2).upload({.expectation_ = ruvia::http_client_request_expectation::continue_}));
        auto response = unwrap_client(co_await exchange.response());
        EXPECT_TRUE(response.ok() && unwrap_client(co_await response.bytes()).empty());
        co_await peer.wait();
        EXPECT_EQ(peer.requests_.size(), 3U);
        if (peer.requests_.size() != 3U) {
            co_return;
        }
        EXPECT_TRUE(peer.requests_[1].starts_with("GET /stage/next HTTP/1.1\r\n") && peer.requests_[2].starts_with("GET /done HTTP/1.1\r\n"));
        for (std::size_t i = 0; i < peer.requests_.size(); ++i) {
            const auto& head = peer.requests_[i];
            EXPECT_NE(head.find("\r\ncookie: " + cookie + (i == 1 ? "; step=2\r\n" : "\r\n")), std::string::npos);
            EXPECT_EQ(head.find("Content-Type: text/plain\r\n") != std::string::npos, i == 0);
            const auto last = head.find("\r\nX-Order: last\r\n");
            EXPECT_TRUE(last != std::string::npos && head.find("\r\nX-Order: first\r\n") < last);
        }
    });
}

TEST(Ruvia, http1_client_read_timeout_bounds_a_stalled_response_head_and_body) {
    for (const bool head_sent : {false, true}) {
        bool client_closed = false;
        run_scripted(
            [&, head_sent](scripted_origin& origin) -> asio::awaitable<void> {
            auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
            auto watched = origin.watch_scoped(socket.lowest_layer());
            (void)co_await read_http_head(socket);
            if (head_sent) {
                co_await write_bytes(socket, "HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nab");
            }
            (void)co_await drain_until_error(socket);
            client_closed = true;
        },
            [](ruvia::http_client_config& cfg) {
            cfg.read_timeout_ = 100ms;
            cfg.request_timeout_ = 20s;
        },
            [head_sent](ruvia::http_client& client) -> ruvia::task<void> {
            const auto started = std::chrono::steady_clock::now();
            auto res = co_await client.executor().get("/stall").send();
            const auto code = res ? co_await client_error_code(res->bytes()) : std::optional(res.error().code());
            EXPECT_EQ(res.has_value(), head_sent);
            EXPECT_EQ(code, std::make_error_code(std::errc::timed_out));
            EXPECT_LT(std::chrono::steady_clock::now() - started, 10s);
        });
        EXPECT_TRUE(client_closed);
    }
}

TEST(Ruvia, http1_client_idle_timeout_and_peer_activity_retire_pooled_connections) {
    // 1. Idle timeout closes unused pooled connection.
    unsigned connections = 0;
    std::chrono::steady_clock::duration idle_for{};
    run_scripted(
        [&](scripted_origin& origin) -> asio::awaitable<void> {
        for (const std::string_view body : {"first", "second"}) {
            auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
            auto watched = origin.watch_scoped(socket.lowest_layer());
            ++connections;
            (void)co_await read_http_head(socket);
            co_await write_bytes(socket, http_ok(body));
            if (body == "first") {
                const auto responded = std::chrono::steady_clock::now();
                (void)co_await drain_until_error(socket);
                idle_for = std::chrono::steady_clock::now() - responded;
                origin.advance();
            }
        }
    },
        [](ruvia::http_client_config& cfg) {
        cfg.connection_limits_.max_open_ = 1;
        cfg.idle_timeout_ = 100ms;
    },
        [](ruvia::http_client& client, scripted_origin& origin) -> ruvia::task<void> {
        for (const std::string_view expected : {"first", "second"}) {
            auto response = unwrap_client(co_await client.executor().get("/idle").send());
            EXPECT_EQ(response_text(unwrap_client(co_await response.bytes())), expected);
            if (expected == "first") {
                co_await origin.reach(1);
            }
        }
        const auto stats = client.executor().stats();
        EXPECT_TRUE(stats.failed_requests_ == 0U && stats.idle_connections_with_pending_input_ == 0U);
    });
    EXPECT_TRUE(connections == 2U && idle_for < 5s);

    // 2. Peer half-close or unexpected bytes on idle socket closes it promptly.
    for (const bool peer_writes : {false, true}) {
        std::optional<std::chrono::steady_clock::duration> closed_after;
        run_scripted(
            [&, peer_writes](scripted_origin& origin) -> asio::awaitable<void> {
            auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
            auto watched = origin.watch_scoped(socket.lowest_layer());
            (void)co_await read_http_head(socket);
            co_await write_bytes(socket, http_ok("first"));
            asio::steady_timer pause(socket.get_executor(), 50ms);
            co_await pause.async_wait(asio::use_awaitable);
            const auto acted = std::chrono::steady_clock::now();
            if (peer_writes) {
                co_await write_bytes(socket, "X");
            } else {
                socket.shutdown(asio::socket_base::shutdown_send);
            }
            const auto ec = co_await drain_until_error(socket);
            if (ec != asio::error::operation_aborted && ec != asio::error::bad_descriptor) {
                closed_after = std::chrono::steady_clock::now() - acted;
            }
        },
            [](ruvia::http_client_config& cfg) {
            cfg.connection_limits_.max_open_ = 1;
            cfg.idle_timeout_ = std::nullopt;
        },
            [&, peer_writes](ruvia::http_client& client, scripted_origin& origin) -> ruvia::task<void> {
            auto response = unwrap_client(co_await client.executor().get("/first").send());
            EXPECT_EQ(response_text(unwrap_client(co_await response.bytes())), "first");
            co_await origin.join();
            EXPECT_TRUE(closed_after && *closed_after < 2s);
            EXPECT_EQ(client.executor().stats().idle_connections_with_pending_input_, peer_writes ? 1U : 0U);
        });
    }
}

TEST(Ruvia, http_client_enforces_max_in_flight_bytes_across_retained_responses) {
    const std::string body_chunk(16384, 'm');
    const auto wire = http_ok(body_chunk, true);
    run_with_head_peer(
        std::vector<std::string>{wire, wire},
        [](ruvia::http_client_config&) {},
        [&](ruvia::http_client& client) -> ruvia::task<void> {
        auto first = unwrap_client(co_await client.executor().get("/one").send());
        EXPECT_EQ(first.status(), ruvia::http_status::ok);
        auto second = co_await client.executor().get("/two").send();
        const auto err = second ? co_await client_error_code(second->bytes()) : std::optional(second.error().code());
        EXPECT_EQ(err, ruvia::make_error_code(ruvia::http_client_errc::result_budget_exceeded));
        EXPECT_EQ(response_text(unwrap_client(co_await first.bytes())), body_chunk);
    },
        {.result_budget_ = {.max_in_flight_bytes_ = 28000}});
}

TEST(Ruvia, http_client_recovers_max_open_one_after_orphan_reader) {
    run_scripted(
        [](asio::io_context& io, scripted_origin& origin) -> asio::awaitable<void> {
        {
            auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
            auto watched = origin.watch_scoped(socket.lowest_layer());
            (void)co_await read_http_head(socket);
            co_await write_bytes(socket, "HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nhello");
            asio::steady_timer pause(io, 40ms);
            co_await pause.async_wait(asio::use_awaitable);
            std::error_code ignored;
            (void)co_await asio::async_write(socket, asio::buffer(std::string_view("world")), asio::redirect_error(asio::use_awaitable, ignored));
        }
        auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto watched = origin.watch_scoped(socket.lowest_layer());
        (void)co_await read_http_head(socket);
        co_await write_bytes(socket, http_ok("ok"));
    },
        [](ruvia::http_client_config& cfg) {
        cfg.connection_limits_.max_open_ = 1;
        cfg.request_timeout_ = 2s;
    },
        [](ruvia::http_client& client) -> ruvia::task<void> {
        {
            auto abandoned = unwrap_client(co_await client.executor().get("/first").send());
            EXPECT_EQ(abandoned.status(), ruvia::http_status::ok);
        }
        auto second = unwrap_client(co_await client.executor().get("/second").send());
        EXPECT_EQ(response_text(unwrap_client(co_await second.bytes())), "ok");
    });
}

TEST(Ruvia, http1_client_keeps_submission_across_failed_redial_and_never_replays_a_partial_response) {
    for (const bool partial : {false, true}) {
        SCOPED_TRACE(partial);
        run_scripted(
            [partial](scripted_origin& origin) -> asio::awaitable<void> {
            auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
            auto watched = origin.watch_scoped(socket.lowest_layer());
            std::string buf;
            (void)co_await read_http_head(socket, buf);
            co_await write_bytes(socket, http_ok("ok"));
            (void)co_await read_http_head(socket, buf);
            origin.stop_accepting();
            if (partial) {
                co_await write_bytes(socket, "HTTP/1.1 200 OK\r\nContent-Len");
            } else {
                socket.set_option(asio::socket_base::linger(true, 0));
            }
        },
            [](ruvia::http_client_config& cfg) {
            cfg.connection_limits_.max_open_ = 1;
        },
            [partial](ruvia::http_client& client) -> ruvia::task<void> {
            auto first = unwrap_client(co_await client.executor().get("/first").send());
            EXPECT_EQ(response_text(unwrap_client(co_await first.bytes())), "ok");
            const auto second = co_await client.executor().get("/second").send();
            EXPECT_FALSE(second);
            if (!second) {
                const auto& failure = second.error();
                EXPECT_TRUE(failure.request_written());
                const auto* connection = failure.connection_info();
                if (partial) {
                    EXPECT_EQ(failure.code(), ruvia::http_client_errc::io_error);
                    EXPECT_TRUE(connection && connection->reused_ && connection->id_ == first.connection_info().id_);
                } else {
                    EXPECT_EQ(failure.code(), ruvia::http_client_errc::connect_failed);
                    EXPECT_EQ(connection, nullptr);
                }
            }
        });
    }
}

}  // namespace connection_pool_test
