#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <asio/co_spawn.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/read.hpp>
#include <asio/redirect_error.hpp>
#include <asio/use_awaitable.hpp>
#include <gtest/gtest.h>

#include "content_decoding_fixture.h"
#include "http_client_fixture.h"
#include "http_client_result.h"
#include "http_server_fixture.h"
#include "response_body_fixture.h"
#include "ruvia/app.h"
#if defined(RUVIA_ENABLE_HTTP2)
#include "ruvia/http2_connection.h"
#endif
#include "ruvia/http_client.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_content_codec.h"
#include "ruvia/http_content_coding.h"
#include "ruvia/http_header.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_response.h"
#include "ruvia/routes.h"
#include "ruvia/streaming.h"
#include "ruvia/task_group.h"
#include "worker_task_fixture.h"

namespace response_body_test {
using namespace ruvia::http_client_test;
using namespace ruvia::http_client_test::http_client_pool_test;
using namespace std::chrono_literals;

TEST(Ruvia, client_response_body_collectors_and_streaming_identity_body) {
    const std::string expected("\0\xff\xc3", 3);
    run_with_head_peer({http_ok(expected, true)}, [&](ruvia::http_client& client) -> ruvia::task<void> {
        auto response = unwrap_client(co_await client.executor().get("/collect").send());
        EXPECT_FALSE(unwrap_client(response.body().verify_complete()));
        auto cold_read = response.body().read();
        auto cold_text = response.body().read_text();
        auto collected = unwrap_client(co_await response.bytes());
        EXPECT_TRUE(unwrap_client(response.body().verify_complete()));
        EXPECT_TRUE(std::ranges::equal(collected.bytes(), std::as_bytes(std::span(expected))));
        const std::string_view view = collected.text();
        EXPECT_TRUE(unwrap_client(co_await response.bytes()).empty());
        EXPECT_FALSE(unwrap_client(co_await std::move(cold_read)).has_value());
        EXPECT_FALSE(unwrap_client(co_await std::move(cold_text)).has_value());
        co_await client.shutdown();
        EXPECT_EQ(view, expected);
    });

    for (const bool explicit_identity : {false, true}) {
        run_scripted(
            [explicit_identity](scripted_origin& origin) -> asio::awaitable<void> {
            auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
            auto watched = origin.watch_scoped(socket.lowest_layer());
            std::string input;
            (void)co_await read_http_head(socket, input);
            if (input.size() < 3) {
                co_await asio::async_read(socket, asio::dynamic_buffer(input), asio::transfer_exactly(3 - input.size()), asio::use_awaitable);
            }
            EXPECT_EQ(input, "put");
            co_await write_bytes(socket, explicit_identity ? "HTTP/1.1 200 OK\r\nContent-Encoding: identity\r\nContent-Length: 3\r\nConnection: close\r\n\r\na" : "HTTP/1.1 200 OK\r\nContent-Length: 3\r\nConnection: close\r\n\r\na");
            co_await origin.wait_for_release();
            co_await write_bytes(socket, "bc");
        },
            [explicit_identity](ruvia::http_client_config& cfg) {
            cfg.decode_content_ = explicit_identity;
            cfg.max_response_bytes_ = 2;
        },
            [explicit_identity](ruvia::http_client& client, scripted_origin& origin) -> ruvia::task<void> {
            release_on_exit unblock{origin};
            auto response = unwrap_client(co_await client.executor().post("/identity").body("put").send());
            auto collect_rest = response.bytes(2);
            EXPECT_EQ(unwrap_client(co_await response.body().read_text()), std::optional<std::string_view>("a"));
            EXPECT_FALSE(unwrap_client(response.body().verify_complete()));
            EXPECT_EQ(response.header("Content-Encoding"), explicit_identity ? std::optional<std::string_view>("identity") : std::nullopt);
            origin.release();
            EXPECT_EQ(response_text(unwrap_client(co_await std::move(collect_rest))), "bc");
            EXPECT_TRUE(unwrap_client(response.body().verify_complete()));
        });
    }
}

TEST(Ruvia, http1_client_distinguishes_empty_framed_responses_from_empty_eof_delimited_responses) {
    using framing = ruvia::http_client_response_framing;
    run_scripted(
        [](scripted_origin& origin) -> asio::awaitable<void> {
        const auto exchange = [](asio::ip::tcp::socket& socket, std::string_view reply) -> asio::awaitable<void> {
            (void)co_await read_http_head(socket);
            co_await write_bytes(socket, reply);
        };
        {
            auto persistent = co_await origin.acceptor().async_accept(asio::use_awaitable);
            auto watched = origin.watch_scoped(persistent.lowest_layer());
            co_await exchange(persistent, http_ok(""));
            co_await exchange(persistent, "HTTP/1.1 204 No Content\r\n\r\n");
            co_await exchange(persistent, "HTTP/1.1 205 Reset Content\r\nContent-Length: 0\r\n\r\n");
            co_await exchange(persistent, http_ok("after"));
            co_await exchange(persistent, "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n");
            co_await origin.wait_for_release();
        }
        auto fresh = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto watched = origin.watch_scoped(fresh.lowest_layer());
        co_await exchange(fresh, http_ok("next", true));
    },
        [](ruvia::http_client_config& cfg) {
        cfg.connection_limits_.max_open_ = 1;
        cfg.versions_ = {.http2_ = false};
    },
        [](ruvia::http_client& client, scripted_origin& origin) -> ruvia::task<void> {
        release_on_exit unblock{origin};
        auto empty = unwrap_client(co_await client.executor().get("/empty").send());
        const auto id = empty.connection_info().id_;
        EXPECT_EQ(empty.framing(), framing::fixed_length);
        EXPECT_TRUE(unwrap_client(empty.body().verify_complete()));

        auto no_content = unwrap_client(co_await client.executor().get("/no-content").send());
        EXPECT_EQ(no_content.framing(), framing::none);
        EXPECT_EQ(no_content.connection_info().id_, id);

        auto reset = unwrap_client(co_await client.executor().post("/reset").send());
        EXPECT_EQ(reset.framing(), framing::fixed_length);
        EXPECT_EQ(reset.connection_info().id_, id);

        auto after_reset = unwrap_client(co_await client.executor().get("/after-reset").send());
        EXPECT_TRUE(after_reset.connection_info().reused_);
        EXPECT_EQ(response_text(unwrap_client(co_await after_reset.bytes())), "after");

        auto until_close = unwrap_client(co_await client.executor().get("/until-close").send());
        EXPECT_EQ(until_close.framing(), framing::close_delimited);
        EXPECT_FALSE(unwrap_client(until_close.body().verify_complete()));

        origin.release();
        EXPECT_TRUE(unwrap_client(co_await until_close.bytes(0)).empty());
        EXPECT_TRUE(unwrap_client(until_close.body().verify_complete()));

        auto next = unwrap_client(co_await client.executor().get("/next").send());
        EXPECT_FALSE(next.connection_info().reused_);
        EXPECT_EQ(response_text(unwrap_client(co_await next.bytes())), "next");
    });
}

#if defined(RUVIA_ENABLE_HTTP2)
namespace encoded_revalidation_test {
constexpr std::string_view representation = "the selected representation for conditional requests";
constexpr std::string_view etag = "\"gzip-v1\"";

const std::string& encoded_representation() {
    static const auto encoded = ruvia::encode_http_content(ruvia::http_content_coding::gzip, representation, {.max_encoded_bytes_ = 128}).value();
    return encoded;
}

class encoded_revalidation_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.get("/client-encoded-revalidation", &encoded_revalidation_controller::retrieve);
        r.head("/client-encoded-revalidation", &encoded_revalidation_controller::retrieve);
        r.get("/client-empty-response-writes", &encoded_revalidation_controller::stream);
    }

private:
    ruvia::task<ruvia::http_response> retrieve(ruvia::buffered_context& c) {
        ruvia::http_response response;
        response.header("ETag", etag);
        response.header("Content-Encoding", "gzip");
        response.header("Content-Length", std::to_string(encoded_representation().size()));
        if (c.request().header("If-None-Match") == etag) {
            response.status(ruvia::http_status::not_modified);
        } else {
            response.body(encoded_representation());
        }
        co_return response;
    }

    ruvia::task<void> stream(ruvia::stream_context& c) {
        const bool with_trailers = c.request().query("end") != "data";
        const std::array headers{ruvia::http_header_view{"Trailer", "X-Finished"}};
        auto output = co_await c.response().stream_text({.headers_ = with_trailers ? std::span<const ruvia::http_header_view>(headers) : std::span<const ruvia::http_header_view>{}}).commit();
        if (!output) {
            throw std::logic_error("expected an open response body");
        }
        co_await output->write("");
        if (!c.request().query("empty")) {
            co_await output->write("first");
            co_await output->write("");
            co_await output->write("second");
        }
        co_await output->write("");
        const std::array trailers{ruvia::http_header_view{"X-Finished", "yes"}};
        co_await std::move(*output).finish(with_trailers ? std::span<const ruvia::http_header_view>(trailers) : std::span<const ruvia::http_header_view>{});
    }
};

[[maybe_unused]] const bool encoded_revalidation_registered = [] {
    ruvia::app().controller<encoded_revalidation_controller>();
    return true;
}();
}  // namespace encoded_revalidation_test

TEST(Ruvia, http2_client_keeps_encoded_304_head_and_empty_stream_writes_on_reused_connection) {
    using namespace encoded_revalidation_test;
    ruvia::test::http_server_fixture server;
    const auto url = make_url(server.endpoint().port());
    ruvia::test::run_on_loop([&](const ruvia::worker_ref& loop) {
        return with_http_client(
            loop, {.base_url_ = url, .decode_content_ = true, .connection_limits_ = {.max_open_ = 1}, .request_timeout_ = 3s, .versions_ = {.http1_ = false}},
            [](ruvia::http_client& client) -> ruvia::task<void> {
            const auto wire_len = std::to_string(encoded_representation().size());
            auto original = unwrap_client(co_await client.executor().get("/client-encoded-revalidation").set_header("Accept-Encoding", "gzip").configure({.decode_content_ = false}).send());
            EXPECT_EQ(original.protocol_version(), ruvia::http_protocol_version::http2);
            EXPECT_EQ(response_text(unwrap_client(co_await original.bytes())), encoded_representation());
            const auto id = original.connection_info().id_;

            auto reval = unwrap_client(co_await client.executor().get("/client-encoded-revalidation").set_header("Accept-Encoding", "gzip").set_header("If-None-Match", etag).send());
            auto head = unwrap_client(co_await client.executor().head("/client-encoded-revalidation").set_header("Accept-Encoding", "gzip").send());
            for (auto* r : {&reval, &head}) {
                EXPECT_EQ(r->framing(), ruvia::http_client_response_framing::none);
                EXPECT_EQ(r->header("Content-Length"), wire_len);
                EXPECT_EQ(r->header("Content-Encoding"), "gzip");
                EXPECT_TRUE(unwrap_client(r->body().verify_complete()));
                EXPECT_EQ(r->connection_info().id_, id);
            }
            auto decoded = unwrap_client(co_await client.executor().get("/client-encoded-revalidation").set_header("Accept-Encoding", "gzip").send());
            EXPECT_EQ(decoded.connection_info().id_, id);
            EXPECT_FALSE(decoded.header("Content-Encoding"));
            EXPECT_EQ(response_text(unwrap_client(co_await decoded.bytes())), representation);

            auto streamed = unwrap_client(co_await client.executor().get("/client-empty-response-writes").send());
            std::string received;
            while (const auto chunk = unwrap_client(co_await streamed.body().read_text())) {
                EXPECT_FALSE(chunk->empty());
                received.append(*chunk);
            }
            EXPECT_EQ(received, "firstsecond");
            EXPECT_EQ(streamed.trailer("X-Finished"), "yes");
            for (const bool with_trailers : {true, false}) {
                auto empty = unwrap_client(co_await client.executor().get("/client-empty-response-writes").query("empty", "1").query("end", with_trailers ? "trailers" : "data").send());
                EXPECT_EQ(empty.connection_info().id_, id);
                EXPECT_FALSE(unwrap_client(co_await empty.body().read()).has_value());
                EXPECT_EQ(empty.trailer("X-Finished"), with_trailers ? std::optional<std::string_view>{"yes"} : std::nullopt);
            }
        });
    });
    server.finish();
}
#endif

TEST(Ruvia, client_body_deadline_truncation_limit_and_trailer_ownership) {
    // 1. Expired deadline fails even with buffered bytes and leaves body intact.
    run_with_head_peer({http_ok("buffered", true)}, [](ruvia::http_client& client) -> ruvia::task<void> {
        auto response = unwrap_client(co_await client.executor().get("/").send());
        const ruvia::operation_options expired{.timeout_ = ruvia::operation_timeout((std::chrono::steady_clock::time_point::min)())};
        EXPECT_EQ(co_await client_error_code(response.body().read(expired)), std::make_error_code(std::errc::timed_out));
        EXPECT_EQ(co_await client_error_code(response.bytes(64, expired)), std::make_error_code(std::errc::timed_out));
        EXPECT_EQ(response_text(unwrap_client(co_await response.bytes())), "buffered");
    });

    // 2. Truncation preserved after reading buffered prefix.
    run_with_head_peer({"HTTP/1.1 200 OK\r\nContent-Length: 10\r\nConnection: close\r\n\r\nabcd"}, [](ruvia::http_client& client) -> ruvia::task<void> {
        auto response = unwrap_client(co_await client.executor().get("/trunc").send());
        EXPECT_EQ(unwrap_client(co_await response.body().read_text()), "abcd");
        const auto read = co_await response.body().read();
        const auto completion = response.body().verify_complete();
        EXPECT_FALSE(read);
        EXPECT_FALSE(completion);
        if (!read && !completion) {
            EXPECT_EQ(read.error().code(), ruvia::make_error_code(ruvia::http_client_errc::protocol_error));
            EXPECT_EQ(completion.error().code(), read.error().code());
            EXPECT_FALSE(read.error().message().empty());
            EXPECT_EQ(completion.error().message(), read.error().message());
        }
    });

    // 3. Collection limit rejects before end and preserves remaining bytes.
    run_with_head_peer({http_ok("abcdef", true)}, [](ruvia::http_client& client) -> ruvia::task<void> {
        auto response = unwrap_client(co_await client.executor().get("/limit").send());
        EXPECT_EQ(co_await client_error_code(response.bytes(3)), ruvia::make_error_code(ruvia::http_client_errc::response_too_large));
        EXPECT_EQ(response_text(unwrap_client(co_await response.bytes(6))), "abcdef");
        EXPECT_TRUE(unwrap_client(response.body().verify_complete()));
    });

    // 4. Chunked trailer ownership after read() or bytes() and client shutdown (kept on worker).
    constexpr std::string_view wire = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nTrailer: X-Receipt\r\nConnection: close\r\n\r\n4\r\nbody\r\n0\r\nX-Receipt: verified\r\n\r\n";
    for (const bool collect_all : {false, true}) {
        run_with_head_peer({std::string(wire)}, [collect_all](ruvia::http_client& client) -> ruvia::task<void> {
            auto response = unwrap_client(co_await client.executor().get("/trailers").send());
            if (collect_all) {
                EXPECT_EQ(response_text(unwrap_client(co_await response.bytes())), "body");
            } else {
                EXPECT_EQ(unwrap_client(co_await response.body().read_text()), "body");
                EXPECT_FALSE(unwrap_client(co_await response.body().read()).has_value());
            }
            EXPECT_TRUE(unwrap_client(response.body().verify_complete()));
            co_await client.shutdown();
            EXPECT_EQ(response.trailer("x-receipt"), "verified");
            const auto taken = std::move(response).take_trailers();
            EXPECT_TRUE(response.trailers().empty());
            EXPECT_EQ(ruvia::find_first_http_header(taken, "x-receipt"), "verified");
        });
    }
}

TEST(Ruvia, client_response_body_claims_its_shared_lane_only_when_started) {
    run_scripted(
        [](scripted_origin& origin) -> asio::awaitable<void> {
        auto sock = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto watched = origin.watch_scoped(sock.lowest_layer());
        (void)co_await read_http_head(sock);
        co_await write_bytes(sock, "HTTP/1.1 200 OK\r\nContent-Length: 4\r\nConnection: close\r\n\r\n");
        co_await origin.wait_for_release();
        co_await write_bytes(sock, "done");
    },
        [](ruvia::http_client_config&) {},
        [](ruvia::http_client& client, scripted_origin& origin, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        release_on_exit unblock{origin};
        auto response = unwrap_client(co_await client.executor().get("/lane").send());
        auto first_read = response.body().read_text();
        auto second_read = response.body().read();
        auto cold_bytes = response.bytes();
        std::string body;
        ruvia::task_group readers(worker);
        readers.spawn([](auto op, std::string& out) -> ruvia::task<void> {
            if (const auto chunk = unwrap_client(co_await std::move(op))) {
                out.append(*chunk);
            }
        }(std::move(first_read), body));
        (void)co_await ruvia::sleep_for(worker, 5ms);
        EXPECT_TRUE(co_await throws_on_await<std::logic_error>(std::move(second_read)));
        EXPECT_TRUE(co_await throws_on_await<std::logic_error>(std::move(cold_bytes)));
        origin.release();
        co_await readers.join();
        EXPECT_EQ(body, "done");
    });
}

TEST(Ruvia, http_client_retains_final_head_cookies_and_ignores_slow_body_rollback) {
    // 1. Final-head cookies retained before body completion & after abandonment (H1 + H2).
    const auto exercise = [](ruvia::http_client_versions versions) {
        const bool h2 = !versions.http1_;
        std::array<std::string, 2> received{};
        run_scripted(
            [&, h2](scripted_origin& origin) -> asio::awaitable<void> {
#if defined(RUVIA_ENABLE_HTTP2)
            if (h2) {
                auto sock = co_await origin.acceptor().async_accept(asio::use_awaitable);
                auto watched = origin.watch_scoped(sock.lowest_layer());
                auto conn = ruvia::http2_connection::server();
                std::optional<ruvia::http_stream_request_head_event> held;
                std::array<char, 16384> in{};
                std::string out;
                std::size_t n = 0;
                for (;;) {
                    if (conn.wants_write()) {
                        ruvia::test::drain_output(conn, out);
                        co_await write_bytes(sock, out);
                    }
                    if (n == 2) {
                        co_return;
                    }
                    const auto cnt = co_await sock.async_read_some(asio::buffer(in), asio::use_awaitable);
                    (void)conn.feed(std::string_view(in.data(), cnt));
                    while (auto ev = conn.next_event()) {
                        auto* req = ev->request_head();
                        if (req == nullptr) {
                            continue;
                        }
                        ruvia::http_response resp;
                        if (!held) {
                            const std::array f{ruvia::http_header_view{"set-cookie", "informational=ignored; Path=/"}};
                            (void)conn.submit_interim_response_head(req->stream_id(), ruvia::http_interim_response_head(ruvia::http_status::early_hints, f));
                            resp.header("set-cookie", "session=ready; Path=/");
                            (void)conn.submit_streaming_response_head(req->stream_id(), std::move(resp));
                            held.emplace(std::move(*req));
                        } else {
                            const auto built = req->build_request();
                            received[n++].assign(built.header("cookie").value_or(""));
                            (void)conn.submit_response_head(req->stream_id(), resp);
                        }
                    }
                }
            }
#else
            (void)h2;
#endif
            auto s0 = co_await origin.acceptor().async_accept(asio::use_awaitable);
            auto w0 = origin.watch_scoped(s0.lowest_layer());
            (void)co_await read_http_head(s0);
            co_await write_bytes(s0, "HTTP/1.1 103 Early Hints\r\nSet-Cookie: informational=ignored; Path=/\r\n\r\nHTTP/1.1 200 OK\r\nContent-Length: 1\r\nSet-Cookie: session=ready; Path=/\r\n\r\n");
            for (std::size_t i = 0; i != 2; ++i) {
                auto si = co_await origin.acceptor().async_accept(asio::use_awaitable);
                auto wi = origin.watch_scoped(si.lowest_layer());
                received[i] = co_await read_http_head(si);
                co_await write_bytes(si, http_ok("", true));
            }
        },
            [versions](ruvia::http_client_config& cfg) {
            cfg.connection_limits_.max_open_ = 2;
            cfg.versions_ = versions;
            cfg.received_cookies_ = ruvia::http_client_received_cookie_policy::retain_and_send;
        },
            [](ruvia::http_client& client) -> ruvia::task<void> {
            {
                auto streaming = unwrap_client(co_await client.executor().get("/stream").send());
                EXPECT_FALSE(unwrap_client(streaming.body().verify_complete()));
                auto while_open = unwrap_client(co_await client.executor().get("/while-open").send());
                EXPECT_TRUE(unwrap_client(co_await while_open.bytes()).empty());
            }
            auto after = unwrap_client(co_await client.executor().get("/after-abandon").send());
            EXPECT_TRUE(unwrap_client(co_await after.bytes()).empty());
        });
        for (const auto& req : received) {
            EXPECT_NE(req.find("session=ready"), std::string::npos);
            EXPECT_EQ(req.find("informational=ignored"), std::string::npos);
        }
    };
    exercise(ruvia::http_client_versions{});
#if defined(RUVIA_ENABLE_HTTP2)
    exercise(ruvia::http_client_versions{.http1_ = false});
#endif

    // 2. Slow body completion does not roll back newer final-head cookies.
    std::array<std::string, 2> replacement_reqs{};
    run_scripted(
        [&replacement_reqs](scripted_origin& origin) -> asio::awaitable<void> {
        auto s0 = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto w0 = origin.watch_scoped(s0.lowest_layer());
        (void)co_await read_http_head(s0);
        co_await write_bytes(s0, "HTTP/1.1 200 OK\r\nContent-Length: 1\r\nConnection: close\r\nSet-Cookie: sid=old\r\n\r\n");
        auto s1 = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto w1 = origin.watch_scoped(s1.lowest_layer());
        replacement_reqs[0] = co_await read_http_head(s1);
        co_await write_bytes(s1, "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\nSet-Cookie: sid=new; Path=/scope\r\nSet-Cookie: legacy; Path=/\r\n\r\n");
        co_await origin.wait_for_release();
        co_await write_bytes(s0, "x");
        auto s2 = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto w2 = origin.watch_scoped(s2.lowest_layer());
        replacement_reqs[1] = co_await read_http_head(s2);
        co_await write_bytes(s2, http_ok("", true));
    },
        [](ruvia::http_client_config& cfg) {
        cfg.connection_limits_.max_open_ = 2;
        cfg.received_cookies_ = ruvia::http_client_received_cookie_policy::retain_and_send;
    },
        [](ruvia::http_client& client, scripted_origin& origin) -> ruvia::task<void> {
        release_on_exit unblock{origin};
        auto slow = unwrap_client(co_await client.executor().get("/scope/stream").send());
        auto upd = unwrap_client(co_await client.executor().get("/scope/update").send());
        EXPECT_TRUE(unwrap_client(co_await upd.bytes()).empty());
        origin.release();
        EXPECT_EQ(response_text(unwrap_client(co_await slow.bytes())), "x");
        auto chk = unwrap_client(co_await client.executor().get("/scope/check").send());
        EXPECT_TRUE(unwrap_client(co_await chk.bytes()).empty());
    });
    EXPECT_NE(replacement_reqs[0].find("sid=old"), std::string::npos);
    EXPECT_NE(replacement_reqs[1].find("\r\ncookie: sid=new; legacy\r\n"), std::string::npos);
    EXPECT_EQ(replacement_reqs[1].find("sid=old"), std::string::npos);
}

TEST(Ruvia, http_client_merges_cookies_preserves_headers_and_omits_stored_cookies_from_trace) {
    ruvia::test::run_on_loop([](const ruvia::worker_ref& loop) -> ruvia::task<void> {
        ruvia::http_client_config bad{.base_url_ = "http://127.0.0.1:1"};
        bad.cookies_ = {{"sid", "bad value"}};
        EXPECT_THROW((void)ruvia::http_client(loop, bad), std::invalid_argument);
        co_return;
    });
    const auto reply = http_ok("", true);
    run_with_head_peer(
        std::vector<std::string>{reply, reply, reply},
        [](ruvia::http_client_config& cfg) {
        cfg.max_cookies_ = 2;
        cfg.max_cookie_bytes_ = 16;
        cfg.user_agent_ = "automatic-agent";
        cfg.cookies_ = {{"sid", "obsolete-long-value"}, {"mode", "1"}, {"sid", "stored"}};
    },
        [](ruvia::http_client& client, scripted_head_peer& peer) -> ruvia::task<void> {
        const std::array fields{ruvia::http_header_view{"Cookie", "a=1"}, ruvia::http_header_view{"X-Test", "present"}, ruvia::http_header_view{"Cookie", ""}, ruvia::http_header_view{"cOoKiE", "b=2"}};
        auto r1 = unwrap_client(co_await client.executor().get("/").headers(fields).set_header("User-Agent", "caller-agent").send());
        EXPECT_TRUE(unwrap_client(co_await r1.bytes()).empty());

        std::array<ruvia::http_header_view, 20> cookie_fields;
        cookie_fields.fill({"Cookie", "c=1"});
        std::array<ruvia::http_header_view, 20> ordered_fields;
        ordered_fields.fill({"X-Order", "mid"});
        ordered_fields.front() = {"X-Order", "first"};
        ordered_fields.back() = {"X-Order", "last"};
        ruvia::request_headers headers(cookie_fields);
        headers.append(ordered_fields);
        auto r2 = unwrap_client(co_await client.executor().get("/").headers(std::move(headers)).send());
        EXPECT_TRUE(unwrap_client(co_await r2.bytes()).empty());

        // RFC 9110 §9.3.8: stored cookies stay out of TRACE.
        auto r3 = unwrap_client(co_await client.executor().request("TRACE", "/").send());
        EXPECT_TRUE(unwrap_client(co_await r3.bytes()).empty());
        co_await peer.wait();
        EXPECT_EQ(peer.requests_.size(), 3U);
        if (peer.requests_.size() != 3U) {
            co_return;
        }
        EXPECT_NE(peer.requests_[0].find("\r\ncookie: a=1; b=2; sid=stored; mode=1\r\n"), std::string::npos);
        EXPECT_NE(peer.requests_[0].find("\r\nX-Test: present\r\n"), std::string::npos);
        EXPECT_NE(peer.requests_[0].find("\r\nUser-Agent: caller-agent\r\n"), std::string::npos);
        EXPECT_EQ(peer.requests_[0].find("automatic-agent"), std::string::npos);
        EXPECT_LT(peer.requests_[1].find("\r\nX-Order: first\r\n"), peer.requests_[1].find("\r\nX-Order: last\r\n"));
        EXPECT_EQ(peer.requests_[2].find("sid=stored"), std::string::npos);
    });
}

TEST(Ruvia, http_client_passes_partial_identity_and_unsupported_content_codings_through) {
    const std::string gzip_prefix("\x1f\x8b\x08\x00\x00\x00\x00\x00\x00\x03", 10);
    const std::string opaque("\x01opaque\xff", 8);
    run_with_head_peer(
        std::vector<std::string>{
            "HTTP/1.1 206 Partial Content\r\nContent-Encoding: gzip\r\nContent-Range: bytes 0-9/100\r\nContent-Length: 10\r\nConnection: close\r\n\r\n" + gzip_prefix,
            http_ok(opaque, true, "Content-Encoding: identity\r\n"),
            http_ok(opaque, true, "Content-Encoding: x-custom\r\n"),
            http_ok(opaque, true, "Content-Encoding: gzip, compress\r\n"),
        },
        [](ruvia::http_client_config&) {},
        [&](ruvia::http_client& client) -> ruvia::task<void> {
        auto partial = unwrap_client(co_await client.executor().get("/range").send());
        EXPECT_EQ(partial.status().value(), 206U);
        EXPECT_EQ(response_text(unwrap_client(co_await partial.bytes())), gzip_prefix);
        for (const std::string_view coding : {"identity", "x-custom", "gzip, compress"}) {
            auto response = unwrap_client(co_await client.executor().get("/coded").send());
            EXPECT_EQ(response.header("Content-Encoding"), std::optional<std::string_view>(coding));
            EXPECT_EQ(response_text(unwrap_client(co_await response.bytes())), opaque);
        }
    });
}

TEST(Ruvia, http_client_first_decode_failure_retains_connection_info) {
    const auto wire = http_ok(ruvia::test::gzip_compress("ordinary gzip response body"), true, "Content-Encoding: gzip\r\n");
    run_with_head_peer(
        std::vector<std::string>{wire, wire},
        [](ruvia::http_client_config& cfg) {
        cfg.decode_content_ = true;
        cfg.max_decompressed_response_bytes_ = 16;
    },
        [](ruvia::http_client& client) -> ruvia::task<void> {
        for (const bool streaming : {false, true}) {
            SCOPED_TRACE(streaming ? "read_text" : "bytes");
            auto response = unwrap_client(co_await client.executor().get("/encoded").send());
            const auto& snapshot = response.connection_info();
            const auto expect_failure = [&snapshot](const ruvia::http_client_failure& failure) {
                EXPECT_EQ(failure.code(), ruvia::make_error_code(ruvia::http_client_errc::response_too_large));
                EXPECT_TRUE(failure.request_written());
                const auto* connection = failure.connection_info();
                EXPECT_NE(connection, nullptr);
                if (connection != nullptr) {
                    EXPECT_EQ(connection->id_, snapshot.id_);
                    EXPECT_EQ(connection->remote_, snapshot.remote_);
                }
            };
            if (streaming) {
                for (;;) {
                    const auto result = co_await response.body().read_text();
                    if (!result) {
                        expect_failure(result.error());
                        break;
                    }
                    if (!*result) {
                        ADD_FAILURE() << "decoded body reached EOF without reporting its byte limit";
                        break;
                    }
                }
            } else {
                const auto result = co_await response.bytes();
                EXPECT_FALSE(result.has_value());
                if (!result) {
                    expect_failure(result.error());
                }
            }
        }
    });
}

TEST(Ruvia, http1_client_decodes_stacked_content_and_reuses_connection_after_eof) {
    const std::string expected = std::string(20 * 1024, 'a') + '\n' + std::string(20 * 1024, 'b');
    const auto encoded = ruvia::test::brotli_compress(ruvia::test::gzip_compress(expected));
    ASSERT_FALSE(encoded.empty());
    const auto wire = http_ok(encoded, false, "Content-Encoding: gzip\r\nContent-Encoding: br\r\nContent-Type: text/plain\r\nETag: \"stacked\"\r\n");
    run_scripted(
        [&](scripted_origin& origin) -> asio::awaitable<void> {
        auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto watched = origin.watch_scoped(socket.lowest_layer());
        origin.stop_accepting();
        std::string input;
        (void)co_await read_http_head(socket, input);
        co_await write_bytes(socket, wire);
        (void)co_await read_http_head(socket, input);
        co_await write_bytes(socket, http_ok("next", true));
    },
        [](ruvia::http_client_config& cfg) {
        cfg.request_timeout_ = 2s;
    },
        [&](ruvia::http_client& client) -> ruvia::task<void> {
        auto response = unwrap_client(co_await client.executor().get("/stacked").send());
        EXPECT_EQ(response.header("ETag"), std::optional<std::string_view>{"\"stacked\""});
        EXPECT_FALSE(response.header("Content-Encoding"));
        EXPECT_FALSE(response.header("Content-Length"));
        std::string_view remaining(expected);
        while (!remaining.empty()) {
            const auto chunk = unwrap_client(co_await response.body().read_text({.timeout_ = 2s}));
            if (!chunk || chunk->empty() || chunk->size() > remaining.size()) {
                ADD_FAILURE() << "invalid decoded chunk";
                co_return;
            }
            EXPECT_EQ(*chunk, remaining.substr(0, chunk->size()));
            remaining.remove_prefix(chunk->size());
        }
        EXPECT_FALSE(unwrap_client(co_await response.body().read_text({.timeout_ = 2s})).has_value());
        EXPECT_TRUE(unwrap_client(response.body().verify_complete()));
        auto next = unwrap_client(co_await client.executor().get("/next").send());
        EXPECT_TRUE(next.connection_info().reused_);
        EXPECT_EQ(next.connection_info().id_, response.connection_info().id_);
        EXPECT_EQ(response_text(unwrap_client(co_await next.bytes())), "next");
    });
}

}  // namespace response_body_test
