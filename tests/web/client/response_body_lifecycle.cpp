#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <asio/co_spawn.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/read.hpp>
#include <asio/redirect_error.hpp>
#include <asio/steady_timer.hpp>
#include <asio/use_awaitable.hpp>
#include <gtest/gtest.h>

#include "http_client_fixture.h"
#include "http_client_result.h"
#include "response_body_fixture.h"
#include "ruvia/http1_chunked_body.h"
#include "ruvia/http_client.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_content_codec.h"
#include "ruvia/http_content_coding.h"
#include "ruvia/http_header.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_request.h"
#include "ruvia/model_json.h"
#include "ruvia/stop_token.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_signal.h"
#include "worker_task_fixture.h"

namespace response_body_lifecycle_test {
using namespace ruvia::http_client_test;
using namespace ruvia::http_client_test::http_client_pool_test;
using namespace std::chrono_literals;
using response_body_test::http1_chunked_response_peer;
using response_body_test::large_gzip_response_body;
using response_body_test::loopback_response_server;

class upload_peer final {
public:
    static constexpr std::size_t early_hint_count = 300;
    static constexpr std::size_t rejected_body_size = 32 * 1024;
    enum class mode_type : std::uint8_t { chunked,
        known_length,
        continue_,
        continue_timeout,
        early_final,
        early_final_while_uploading,
        early_final_orderly_while_uploading };

    upload_peer(asio::io_context& io, const ruvia::worker_ref& worker_value, mode_type mode) :
        io_(io),
        acceptor_(io, {asio::ip::tcp::v4(), 0}),
        socket_(io),
        response_release_(io, asio::steady_timer::time_point::max()),
        done_(worker_value),
        mode_(mode) {}

    [[nodiscard]] std::uint16_t port() const {
        return acceptor_.local_endpoint().port();
    }
    void start() {
        asio::co_spawn(io_, serve(), [this](std::exception_ptr error) {
            std::error_code ignored;
            socket_.close(ignored);
            failure_ = error;
            complete_ = true;
            done_.notify();
        });
    }
    void release_response() {
        response_release_.expires_at(asio::steady_timer::time_point::min());
    }
    [[nodiscard]] ruvia::task<void> wait() {
        while (!complete_) {
            co_await done_.wait();
        }
        if (failure_) {
            std::rethrow_exception(failure_);
        }
    }

    std::string head_{};
    std::string body_{};
    ruvia::http_request_trailers trailers_;
    std::size_t uploaded_bytes_{0};

private:
    asio::awaitable<void> serve() {
        co_await acceptor_.async_accept(socket_, asio::use_awaitable);
        std::string input;
        head_ = co_await read_http_head(socket_, input);
        if (mode_ == mode_type::early_final) {
            co_await write_bytes(socket_, "HTTP/1.1 413 Content Too Large\r\nContent-Length: 2\r\nConnection: close\r\n\r\nno");
            co_return;
        }
        if (mode_ == mode_type::early_final_while_uploading || mode_ == mode_type::early_final_orderly_while_uploading) {
            if (input.empty()) {
                co_await asio::async_read(socket_, asio::dynamic_buffer(input), asio::transfer_exactly(1), asio::use_awaitable);
            }
            uploaded_bytes_ = input.size();
            const std::string body(rejected_body_size, 'r');
            co_await write_bytes(socket_, "HTTP/1.1 413 Content Too Large\r\nContent-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body);
            std::error_code ignored;
            if (mode_ == mode_type::early_final_orderly_while_uploading) {
                socket_.shutdown(asio::ip::tcp::socket::shutdown_send);
                co_await response_release_.async_wait(asio::redirect_error(asio::use_awaitable, ignored));
                co_return;
            }
            asio::steady_timer visible(io_, 10ms);
            co_await visible.async_wait(asio::use_awaitable);
            socket_.shutdown(asio::ip::tcp::socket::shutdown_receive, ignored);
            co_return;
        }
        if (mode_ == mode_type::continue_) {
            if (!input.empty()) {
                throw std::runtime_error("upload arrived before 100 Continue");
            }
            constexpr std::string_view hint = "HTTP/1.1 103 Early Hints\r\nLink: </asset>; rel=preload\r\n\r\n";
            std::string reply;
            reply.reserve(early_hint_count * hint.size() + 25);
            for (std::size_t i = 0; i < early_hint_count; ++i) {
                reply.append(hint);
            }
            reply.append("HTTP/1.1 100 Continue\r\n\r\n");
            co_await write_bytes(socket_, reply);
        }
        if (mode_ == mode_type::known_length) {
            if (input.size() < 6) {
                co_await asio::async_read(socket_, asio::dynamic_buffer(input), asio::transfer_exactly(6 - input.size()), asio::use_awaitable);
            }
            body_ = std::move(input);
            // Wait for the client to finish() its known-length upload before sending Connection: close.
            std::error_code ignored;
            co_await response_release_.async_wait(asio::redirect_error(asio::use_awaitable, ignored));
        } else {
            ruvia::http1_chunked_body_decoder decoder;
            for (;;) {
                const auto decoded = decoder.decode(input);
                if (decoded.holds<ruvia::http1_chunk_decode_failure>()) {
                    throw std::runtime_error("invalid upload chunk framing");
                }
                if (const auto* chunk = decoded.get_if<ruvia::decode_output>()) {
                    body_.append(chunk->text());
                }
                if (decoded.holds<ruvia::http1_chunk_decode_complete>()) {
                    if (trailers_.append_received(decoder.extract_trailers()) != ruvia::http_request_trailer_status::accepted) {
                        throw std::runtime_error("invalid upload trailers");
                    }
                    break;
                }
                input.erase(0, decoded.consumed_bytes());
                if (decoded.holds<ruvia::decode_need_input>()) {
                    co_await asio::async_read(socket_, asio::dynamic_buffer(input), asio::transfer_at_least(1), asio::use_awaitable);
                }
            }
        }
        co_await write_bytes(socket_, http_ok("ok", true));
    }

    asio::io_context& io_;
    asio::ip::tcp::acceptor acceptor_;
    asio::ip::tcp::socket socket_;
    asio::steady_timer response_release_;
    ruvia::worker_signal done_;
    mode_type mode_;
    std::exception_ptr failure_;
    bool complete_{false};
};

TEST(Ruvia, http_client_timeout_bounds_tightening_and_stop_composition) {
    // 1. Large unsigned timeouts never overflow.
    ruvia::test::run_on_loop([](asio::io_context& io, const ruvia::event_loop_ref& loop, const ruvia::worker_ref& worker) {
        return [](asio::io_context& io_ref, ruvia::event_loop_ref loop_ref, ruvia::worker_ref worker_val) -> ruvia::task<void> {
            loopback_response_server server(io_ref, worker_val, {"first", "second"}, 10ms);
            const auto url = make_url(server.port());
            const auto large = std::chrono::duration<std::uint64_t, std::milli>{(std::numeric_limits<std::uint64_t>::max)()};
            ruvia::http_client_config cfg{.base_url_ = url, .connect_timeout_ = large, .write_timeout_ = large, .read_timeout_ = large, .request_timeout_ = large, .acquire_timeout_ = large, .idle_timeout_ = large, .http2_ping_interval_ = large};
            cfg.push_.timeout_ = large;
            server.start();
            co_await with_http_client(loop_ref, cfg, [&](ruvia::http_client& client) -> ruvia::task<void> {
                auto first = unwrap_client(co_await client.executor().get("/large-config").send());
                EXPECT_EQ(response_text(unwrap_client(co_await first.bytes())), "first");
                auto second = unwrap_client(co_await client.executor().with_options({.timeout_ = large}).get("/large-operation").send());
                EXPECT_EQ(response_text(unwrap_client(co_await second.bytes())), "second");
            });
            co_await server.wait();
        }(io, loop, worker);
    });

    // 2. Options only tighten pool timeout, start when awaited, compose stop tokens, and report closing on stop.
    const auto run_stalled = [](std::chrono::milliseconds request_timeout, auto fn) {
        ruvia::test::run_on_loop([&](asio::io_context& io, ruvia::event_loop_attachment& att, const ruvia::event_loop_ref& loop, const ruvia::worker_ref& worker) {
            return [](asio::io_context& io_ref, ruvia::event_loop_attachment& att_ref, ruvia::event_loop_ref loop_ref, ruvia::worker_ref worker_val, std::chrono::milliseconds req_to, auto& body_fn) -> ruvia::task<void> {
                loopback_response_server server(io_ref, worker_val, {"slow"}, 350ms);
                const auto url = make_url(server.port());
                server.start();
                co_await with_http_client(loop_ref, {.base_url_ = url, .request_timeout_ = req_to}, [&](ruvia::http_client& client) -> ruvia::task<void> {
                    co_await body_fn(client, server, att_ref, worker_val);
                });
                server.stop_accepting();
                try {
                    co_await server.wait();
                } catch (const std::system_error&) {
                }
            }(io, att, loop, worker, request_timeout, fn);
        });
    };
    for (const bool tighten : {false, true}) {
        run_stalled(tighten ? 5000ms : 50ms, [tighten](ruvia::http_client& client, loopback_response_server&, ruvia::event_loop_attachment&, const ruvia::worker_ref& worker) -> ruvia::task<void> {
            auto ref = tighten ? client.executor().with_options({.timeout_ = 5s}).with_options({.timeout_ = 100ms}).with_options({.timeout_ = 5s}) : client.executor().with_options({.timeout_ = 2s});
            auto cold = ref.get("/tighten").send();
            (void)co_await ruvia::sleep_for(worker, 250ms);
            const auto start = std::chrono::steady_clock::now();
            EXPECT_EQ(co_await client_error_code(std::move(cold)), std::make_error_code(std::errc::timed_out));
            EXPECT_GE(std::chrono::steady_clock::now() - start, tighten ? 50ms : 25ms);
        });
    }
    for (const bool stop_base : {true, false}) {
        run_stalled(5000ms, [stop_base](ruvia::http_client& client, loopback_response_server& server, ruvia::event_loop_attachment&, const ruvia::worker_ref&) -> ruvia::task<void> {
            ruvia::stop_source base_stop;
            ruvia::stop_source derived_stop;
            server.on_request([&base_stop, &derived_stop, stop_base] {
                (stop_base ? base_stop : derived_stop).request_stop();
            });
            ruvia::stop_group group{base_stop.token(), derived_stop.token()};
            auto derived = client.executor().with_options({.stop_token_ = base_stop.token()}).with_options({.stop_token_ = group.token()});
            EXPECT_EQ(co_await client_error_code(derived.get("/stop").send()), std::make_error_code(std::errc::operation_canceled));
        });
    }
    for (const bool stop_loop : {true, false}) {
        run_stalled(5000ms, [stop_loop](ruvia::http_client& client, loopback_response_server& server, ruvia::event_loop_attachment& att, const ruvia::worker_ref&) -> ruvia::task<void> {
            server.on_request([&att, &client, stop_loop] {
                stop_loop ? att.request_stop() : client.request_stop();
            });
            EXPECT_EQ(co_await client_error_code(client.executor().get("/closing").send()), ruvia::make_error_code(ruvia::http_client_errc::closing));
        });
    }
}

TEST(Ruvia, http1_full_response_queue_cancel_deadline_and_loop_stop_join_without_reading) {
    const auto encoded = large_gzip_response_body();
    enum class stop_mode : std::uint8_t { cancel,
        deadline,
        loop_stop };
    for (const bool is_gzip : {false, true}) {
        for (const auto mode : {stop_mode::cancel, stop_mode::deadline, stop_mode::loop_stop}) {
            bool observed_close = false;
            ruvia::test::run_on_loop([&](asio::io_context& io, ruvia::event_loop_attachment& att, const ruvia::event_loop_ref& loop, const ruvia::worker_ref& worker) {
                return [](asio::io_context& io_ref, ruvia::event_loop_attachment& att_ref, ruvia::event_loop_ref loop_ref, ruvia::worker_ref worker_val, const std::string& enc, bool gzip, stop_mode m, bool& close_out) -> ruvia::task<void> {
                    std::optional<loopback_response_server> plain;
                    std::optional<http1_chunked_response_peer> gzip_peer;
                    std::uint16_t port = 0;
                    if (gzip) {
                        gzip_peer.emplace(io_ref, enc, http1_chunked_response_peer::end_mode_type::wait_for_client_close);
                        port = gzip_peer->port();
                        gzip_peer->start();
                    } else {
                        plain.emplace(io_ref, worker_val, std::initializer_list<std::string_view>{std::string(65536, 'q')});
                        port = plain->port();
                        plain->start();
                    }
                    const auto url = make_url(port);
                    co_await with_http_client(loop_ref, {.base_url_ = url, .max_response_bytes_ = 1024}, [&](ruvia::http_client& client) -> ruvia::task<void> {
                        ruvia::stop_source stop;
                        auto ref = client.executor().with_options({.timeout_ = m == stop_mode::deadline ? std::optional(gzip ? 200ms : 40ms) : std::nullopt, .stop_token_ = stop.token()});
                        auto response = unwrap_client(co_await ref.get("/backpressure").send());
                        EXPECT_EQ(response.status(), ruvia::http_status::ok);
                        if (gzip) {
                            co_await yield_turns(io_ref);
                            EXPECT_GE(client.executor().stats().plaintext_bytes_received_, enc.size());
                        }
                        if (m == stop_mode::loop_stop) {
                            att_ref.request_stop();
                            co_return;
                        }
                        if (m == stop_mode::deadline) {
                            (void)co_await ruvia::sleep_for(worker_val, gzip ? 300ms : 80ms);
                        } else {
                            stop.request_stop();
                        }
                        co_await yield_turns(io_ref);
                        EXPECT_EQ(client.executor().stats().failed_requests_, 1U);
                        EXPECT_EQ(client.executor().stats().in_flight_requests_, 0U);
                    });
                    if (gzip_peer) {
                        gzip_peer->wait();
                        close_out = gzip_peer->observed_client_close();
                    } else {
                        try {
                            co_await plain->wait();
                        } catch (const std::system_error&) {
                        }
                        close_out = true;
                    }
                }(io, att, loop, worker, encoded, is_gzip, mode, observed_close);
            });
            EXPECT_TRUE(observed_close);
        }
    }
}

TEST(Ruvia, http1_transfer_gzip_chunked_streams_before_terminal_chunk_and_bounds_each_decode) {
    const std::string expected(128 * 1024, 'z');
    const auto encoded = ruvia::encode_http_content(ruvia::http_content_coding::gzip, expected, {.max_encoded_bytes_ = expected.size()});
    ASSERT_TRUE(encoded.has_value());
    std::size_t decoded_bytes = 0;
    ruvia::test::run_on_loop([&](asio::io_context& io, const ruvia::event_loop_ref& loop, const ruvia::worker_ref&) {
        return [](asio::io_context& io_ref, ruvia::event_loop_ref loop_ref, const std::string& enc, std::size_t& decoded_out) -> ruvia::task<void> {
            http1_chunked_response_peer peer(io_ref, enc);
            peer.start();
            const auto url = make_url(peer.port());
            co_await with_http_client(loop_ref, {.base_url_ = url, .max_response_bytes_ = 1024}, [&](ruvia::http_client& client) -> ruvia::task<void> {
                auto response = unwrap_client(co_await client.executor().get("/transfer-gzip").send());
                const auto first = unwrap_client(co_await response.body().read());
                EXPECT_TRUE(first && first->size() <= 1024U);
                EXPECT_FALSE(unwrap_client(response.body().verify_complete()));
                decoded_out += first->size();
                peer.release_terminal_chunk();
                while (const auto chunk = unwrap_client(co_await response.body().read())) {
                    EXPECT_LE(chunk->size(), 1024U);
                    decoded_out += chunk->size();
                }
                EXPECT_TRUE(unwrap_client(response.body().verify_complete()));
                EXPECT_EQ(response.trailer("x-end"), std::optional<std::string_view>("retained"));
            });
            peer.wait();
        }(io, loop, *encoded, decoded_bytes);
    });
    EXPECT_EQ(decoded_bytes, expected.size());
}

TEST(Ruvia, http1_response_storage_and_cold_collectors_survive_client_and_expire_with_response) {
    const std::string expected(128 * 1024, 'z');
    const auto encoded = large_gzip_response_body();
    const std::string long_header(32 * 1024, 'h');
    ruvia::test::run_on_loop([&](asio::io_context& io, const ruvia::event_loop_ref& loop, const ruvia::worker_ref&) {
        return [](asio::io_context& io_ref, ruvia::event_loop_ref loop_ref, const std::string& exp, const std::string& enc, const std::string& lhdr) -> ruvia::task<void> {
            http1_chunked_response_peer peer(io_ref, enc, http1_chunked_response_peer::end_mode_type::terminal_gate, lhdr);
            peer.start();
            std::optional<ruvia::http_client_response> response;
            std::optional<ruvia::http_client_response_bytes> retained_body;
            std::string collected;
            {
                const auto url = make_url(peer.port());
                co_await with_http_client(loop_ref, {.base_url_ = url}, [&](ruvia::http_client& client) -> ruvia::task<void> {
                    response.emplace(unwrap_client(co_await client.executor().get("/retained").send()));
                    if (const auto first = unwrap_client(co_await response->body().read())) {
                        collected.append(reinterpret_cast<const char*>(first->data()), first->size());
                    }
                    peer.release_terminal_chunk();
                    retained_body.emplace(unwrap_client(co_await response->bytes()));
                });
            }
            const auto* hdr_ptr = response->headers().storage_view().data();
            auto headers = std::move(*response).take_headers();
            EXPECT_EQ(headers.storage_view().data(), hdr_ptr);
            EXPECT_TRUE(response->headers().empty());
            collected.append(retained_body->text());
            EXPECT_EQ(collected, exp);
            EXPECT_EQ(response->trailer("x-end"), std::optional<std::string_view>("retained"));
            auto expired = response->bytes();
            response.reset();
            EXPECT_TRUE(co_await throws_on_await<std::logic_error>(std::move(expired)));
            EXPECT_EQ(headers.find("x-long"), std::optional<std::string_view>(lhdr));
            peer.wait();
        }(io, loop, expected, encoded, long_header);
    });

    // Cold bytes() created before client teardown still collects buffered body and expires with response.
    ruvia::test::run_on_loop([](asio::io_context& io, const ruvia::event_loop_ref& loop, const ruvia::worker_ref& worker) {
        return [](asio::io_context& io_ref, ruvia::event_loop_ref loop_ref, ruvia::worker_ref worker_val) -> ruvia::task<void> {
            loopback_response_server server(io_ref, worker_val, {"cold-body"});
            server.start();
            std::optional<ruvia::http_client_response> response;
            std::optional<ruvia::task<tl::expected<ruvia::http_client_response_bytes, ruvia::http_client_failure>>> cold_bytes;
            const auto url = make_url(server.port());
            co_await with_http_client(loop_ref, {.base_url_ = url}, [&](ruvia::http_client& client) -> ruvia::task<void> {
                response.emplace(unwrap_client(co_await client.executor().get("/cold").send()));
                cold_bytes.emplace(response->bytes());
            });
            EXPECT_EQ(response_text(unwrap_client(co_await std::move(*cold_bytes))), "cold-body");
            auto expired = response->bytes();
            response.reset();
            EXPECT_TRUE(co_await throws_on_await<std::logic_error>(std::move(expired)));
            co_await server.wait();
        }(io, loop, worker);
    });

    // Cold JSON read follows response moves and expires with owner.
    const std::string payload(32 * 1024, 'x');
    const std::string text = '"' + payload + '"';
    run_with_head_peer(
        std::vector<std::string>{http_ok(text, true)},
        [](ruvia::http_client_config&) {},
        [&](ruvia::http_client& client) -> ruvia::task<void> {
        std::optional response(unwrap_client(co_await client.executor().get("/json").send()));
        auto cold = response->json<ruvia::model_string>(text.size());
        auto moved = std::move(*response);
        response.emplace(std::move(moved));
        auto parsed = unwrap_client(co_await std::move(cold));
        auto expired = response->json<ruvia::model_string>();
        response.reset();
        EXPECT_TRUE(co_await throws_on_await<std::logic_error>(std::move(expired)));
        co_await client.shutdown();
        EXPECT_EQ(parsed.value().view(), payload);
    },
        {.result_budget_ = {.max_retained_bytes_ = text.size()}});
}

TEST(Ruvia, http_client_heads_utf8_connect_error_and_incomplete_shutdown_error) {
    // 1. Large vs oversized request heads.
    run_with_head_peer({http_ok("large-head", true), http_ok("small-head", true)}, [](ruvia::http_client& client) -> ruvia::task<void> {
        const std::string large_value(20 * 1024, 'v');
        const std::array large_hdr{ruvia::http_header_view{"X-Large", large_value}};
        auto large = unwrap_client(co_await client.executor().get("/large").append_headers(large_hdr).send());
        EXPECT_EQ(response_text(unwrap_client(co_await large.bytes())), "large-head");
        auto small = unwrap_client(co_await client.executor().get("/small").send());
        EXPECT_EQ(response_text(unwrap_client(co_await small.bytes())), "small-head");
        const std::string oversized(ruvia::max_http_header_bytes + 2048, 'o');
        const std::array over_hdr{ruvia::http_header_view{"X-Over", oversized}};
        EXPECT_EQ(co_await client_error_code(client.executor().get("/over").append_headers(over_hdr).send()), ruvia::make_error_code(ruvia::http_client_errc::invalid_request));
    });

    // 2. Connect failure error message is valid UTF-8.
    std::string message;
    ruvia::test::run_on_loop([&](asio::io_context& io, const ruvia::event_loop_ref& loop, const ruvia::worker_ref&) {
        return [](asio::io_context& io_ref, ruvia::event_loop_ref loop_ref, std::string& msg_out) -> ruvia::task<void> {
            // Bound but not listening: connections are refused, and Windows retries loopback SYN for ~2s.
            asio::ip::tcp::acceptor unavailable(io_ref);
            unavailable.open(asio::ip::tcp::v4());
            unavailable.bind({asio::ip::tcp::v4(), 0});
            const auto url = make_url(unavailable.local_endpoint().port());
            co_await with_http_client(loop_ref, {.base_url_ = url, .connect_timeout_ = 20s, .request_timeout_ = 20s, .acquire_timeout_ = 20s}, [&](ruvia::http_client& client) -> ruvia::task<void> {
                const auto res = co_await client.executor().get("/").send();
                EXPECT_FALSE(res.has_value());
                if (!res) {
                    EXPECT_EQ(res.error().code(), ruvia::make_error_code(ruvia::http_client_errc::connect_failed));
                    msg_out = res.error().message();
                }
            });
        }(io, loop, message);
    });
    EXPECT_FALSE(message.empty());
    const auto parsed_msg = std::move(ruvia::parse_json<ruvia::model_string>('"' + message + '"')).value();
    EXPECT_EQ(parsed_msg.view(), message);

    // 3. Shutdown keeps incomplete response error observable.
    const auto encoded = large_gzip_response_body();
    bool observed_close = false;
    ruvia::test::run_on_loop([&](asio::io_context& io, const ruvia::event_loop_ref& loop, const ruvia::worker_ref&) {
        return [](asio::io_context& io_ref, ruvia::event_loop_ref loop_ref, const std::string& enc, bool& close_out) -> ruvia::task<void> {
            http1_chunked_response_peer peer(io_ref, enc, http1_chunked_response_peer::end_mode_type::wait_for_client_close);
            peer.start();
            const auto url = make_url(peer.port());
            const auto is_close = [](const std::optional<std::error_code>& c) {
                return c == ruvia::make_error_code(ruvia::http_client_errc::closing) || c == std::make_error_code(std::errc::operation_canceled) || c == ruvia::make_error_code(ruvia::http_client_errc::io_error);
            };
            std::optional<ruvia::http_client_response> response;
            co_await with_http_client(loop_ref, {.base_url_ = url}, [&](ruvia::http_client& client) -> ruvia::task<void> {
                response.emplace(unwrap_client(co_await client.executor().get("/incomplete").send()));
                asio::steady_timer t(io_ref, 50ms);
                t.async_wait([&client](const std::error_code& e) {
                    if (!e) {
                        client.request_stop();
                    }
                });
                EXPECT_TRUE(is_close(co_await client_error_code(response->bytes())));
            });
            EXPECT_TRUE(is_close(co_await client_error_code(response->bytes())));
            std::optional<std::error_code> read_error;
            for (;;) {
                const auto chunk = co_await response->body().read();
                if (!chunk) {
                    read_error = chunk.error().code();
                    break;
                }
                if (!*chunk) {
                    break;
                }
            }
            EXPECT_TRUE(read_error.has_value());
            const auto completion = response->body().verify_complete();
            EXPECT_FALSE(completion.has_value());
            if (!completion) {
                EXPECT_EQ(completion.error().code(), read_error);
            }
            response.reset();
            peer.wait();
            close_out = peer.observed_client_close();
        }(io, loop, encoded, observed_close);
    });
    EXPECT_TRUE(observed_close);
}

TEST(Ruvia, client_result_budget_tracks_bytes_json_moves_and_teardown) {
    ruvia::test::run_on_loop([](const ruvia::event_loop_ref& loop) -> ruvia::task<void> {
        EXPECT_THROW((void)ruvia::http_client(loop, {.base_url_ = "http://127.0.0.1"}, {.result_budget_ = {.max_retained_bytes_ = 0}}), std::invalid_argument);
        co_return;
    });

    // 1. Retained bytes survive worker teardown & cross-thread destruction.
    std::optional<ruvia::http_client_response_bytes> retained;
    std::string small_expected(
        "\0\xff"
        "data",
        6);
    run_with_head_peer(
        std::vector<std::string>{http_ok(small_expected, true)},
        [](ruvia::http_client_config&) {},
        [&](ruvia::http_client& client) -> ruvia::task<void> {
        auto resp = unwrap_client(co_await client.executor().get("/").send());
        auto bytes = unwrap_client(co_await resp.bytes());
        const auto* ptr = bytes.bytes().data();
        retained.emplace(std::move(bytes));
        EXPECT_EQ(retained->bytes().data(), ptr);
    },
        {.result_budget_ = {.max_retained_bytes_ = small_expected.size()}});
    std::atomic_bool matched{false};
    std::thread([b = std::move(*retained), exp = small_expected, &matched] {
        matched.store(std::ranges::equal(b.bytes(), std::as_bytes(std::span(exp))), std::memory_order_release);
    }).join();
    EXPECT_TRUE(matched.load(std::memory_order_acquire));

    // 2. JSON & moved bytes share the result budget until released.
    constexpr std::string_view input = R"("abc")";
    const auto wire = http_ok(input, true);
    run_with_head_peer(
        std::vector<std::string>{wire, wire, wire},
        [](ruvia::http_client_config&) {},
        [input](ruvia::http_client& client) -> ruvia::task<void> {
        auto j_resp = unwrap_client(co_await client.executor().get("/json").send());
        std::optional json(unwrap_client(co_await j_resp.json<ruvia::model_string>()));
        auto t_resp = unwrap_client(co_await client.executor().get("/text").send());
        EXPECT_EQ(co_await client_error_code(t_resp.bytes()), ruvia::make_error_code(ruvia::http_client_errc::result_budget_exceeded));
        EXPECT_EQ(json->value().view(), "abc");
        json.reset();
        auto body = unwrap_client(co_await t_resp.bytes());
        std::optional moved(std::move(body));
        EXPECT_TRUE(body.empty());
        auto b_resp = unwrap_client(co_await client.executor().get("/bytes").send());
        EXPECT_EQ(co_await client_error_code(b_resp.bytes()), ruvia::make_error_code(ruvia::http_client_errc::result_budget_exceeded));
        moved.reset();
        EXPECT_EQ(response_text(unwrap_client(co_await b_resp.bytes())), input);
    },
        {.result_budget_ = {.max_retained_bytes_ = input.size()}});
}

TEST(Ruvia, http_client_upload_exchange_owns_chunks_trailers_and_drives_continue) {
    static constexpr std::string_view trailer_name = "X-End";
    static constexpr auto max_trailer_value = ruvia::max_http_header_bytes - trailer_name.size() - std::string_view(": \r\n\r\n").size();
    for (const auto mode : {upload_peer::mode_type::chunked, upload_peer::mode_type::known_length, upload_peer::mode_type::continue_, upload_peer::mode_type::continue_timeout}) {
        ruvia::test::run_on_loop([mode](asio::io_context& io, const ruvia::event_loop_ref& loop, const ruvia::worker_ref& worker) {
            return [](asio::io_context& io_ref, ruvia::event_loop_ref loop_ref, ruvia::worker_ref worker_val, upload_peer::mode_type m) -> ruvia::task<void> {
                upload_peer peer(io_ref, worker_val, m);
                const auto url = make_url(peer.port());
                peer.start();
                const bool known = m == upload_peer::mode_type::known_length;
                const bool expect_continue = m == upload_peer::mode_type::continue_ || m == upload_peer::mode_type::continue_timeout;
                co_await with_http_client(loop_ref, {.base_url_ = url, .request_timeout_ = 3s}, [&](ruvia::http_client& client) -> ruvia::task<void> {
                    const auto continue_timeout = m == upload_peer::mode_type::continue_timeout ? ruvia::timeout_duration{20ms} : ruvia::timeout_duration{1s};
                    auto exchange = unwrap_client(co_await client.executor().request("POST", "/upload").upload({.content_length_ = known ? std::optional<ruvia::http_content_length>{6} : std::nullopt, .expectation_ = expect_continue ? ruvia::http_client_request_expectation::continue_ : ruvia::http_client_request_expectation::none, .max_chunk_bytes_ = 3, .continue_timeout_ = continue_timeout}));
                    EXPECT_THROW((void)exchange.body().write("four"), std::length_error);

                    std::string input{"abc"};
                    auto first = exchange.body().write(input);
                    auto second = exchange.body().write(std::vector<std::byte>{std::byte{'d'}, std::byte{0}, std::byte{0xff}});
                    input.assign("xxx");
                    std::string tval{"retained"};
                    if (m == upload_peer::mode_type::chunked) {
                        tval.resize(max_trailer_value, 'v');
                    }
                    const std::array fields{ruvia::http_header_view{trailer_name, tval}};
                    auto ending = exchange.body().finish(known ? std::span<const ruvia::http_header_view>{} : std::span<const ruvia::http_header_view>(fields));
                    tval.assign("changed");
                    auto receiving = exchange.response();
                    auto receiving_overlap = exchange.response();

                    std::optional<ruvia::http_client_exchange> moved;
                    std::optional<ruvia::http_client_response> received;
                    bool overlap_rejected = false;
                    ruvia::task_group receivers(worker_val);
                    receivers.spawn([](auto op, std::optional<ruvia::http_client_response>& out) -> ruvia::task<void> {
                        out.emplace(unwrap_client(co_await std::move(op)));
                    }(std::move(receiving), received));
                    receivers.spawn([](auto op, bool& rej) -> ruvia::task<void> {
                        rej = co_await throws_on_await<std::logic_error>(std::move(op));
                    }(std::move(receiving_overlap), overlap_rejected));

                    std::exception_ptr write_failure;
                    try {
                        ruvia::task_group writers(worker_val);
                        writers.spawn([](auto op) -> ruvia::task<void> {
                            check_client(co_await std::move(op));
                        }(std::move(first)));
                        std::exception_ptr first_overlap_failure;
                        try {
                            EXPECT_TRUE(co_await throws_on_await<std::logic_error>(exchange.body().write("bad")));
                        } catch (...) {
                            first_overlap_failure = std::current_exception();
                        }
                        co_await writers.join();
                        if (first_overlap_failure) {
                            std::rethrow_exception(first_overlap_failure);
                        }

                        moved.emplace(std::move(exchange));
                        check_client(co_await std::move(second));
                        check_client(co_await std::move(ending));
                        EXPECT_TRUE(moved->body().complete());
                    } catch (...) {
                        write_failure = std::current_exception();
                    }
                    peer.release_response();
                    co_await receivers.join();
                    if (write_failure) {
                        std::rethrow_exception(write_failure);
                    }
                    EXPECT_TRUE(overlap_rejected);
                    EXPECT_EQ(response_text(unwrap_client(co_await received->bytes(16))), "ok");
                    const auto infos = received->informational_responses();
                    EXPECT_EQ(infos.size(), m == upload_peer::mode_type::continue_ ? upload_peer::early_hint_count + 1 : 0U);
                    co_await peer.wait();
                    EXPECT_EQ(peer.body_, std::string("abcd\0\xff", 6));
                    const auto tr = peer.trailers_.field(trailer_name);
                    if (m == upload_peer::mode_type::chunked) {
                        EXPECT_EQ(tr.value_or("").size(), max_trailer_value);
                    } else {
                        EXPECT_EQ(tr, known ? std::nullopt : std::optional<std::string_view>("retained"));
                    }
                });
            }(io, loop, worker, mode);
        });
    }
}

TEST(Ruvia, http_client_tunnel_claims_output_when_started_and_retires_after_abort) {
    for (const bool aborting : {false, true}) {
        std::string received;
        run_scripted(
            [&, aborting](scripted_origin& origin) -> asio::awaitable<void> {
            auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
            auto watched = origin.watch_scoped(socket.lowest_layer());
            (void)co_await read_http_head(socket);
            co_await write_bytes(socket, "HTTP/1.1 200 Connection Established\r\n\r\n");
            if (!aborting) {
                co_await asio::async_read(socket, asio::dynamic_buffer(received), asio::transfer_exactly(6), asio::use_awaitable);
                co_await write_bytes(socket, received);
            }
            const auto ec = co_await drain_until_error(socket);
            if (ec != asio::error::eof && ec != asio::error::connection_reset) {
                throw std::system_error(ec);
            }
        },
            [](ruvia::http_client_config&) {},
            [aborting](ruvia::http_client& client, scripted_origin&, const ruvia::worker_ref& worker) -> ruvia::task<void> {
            auto result = unwrap_client(co_await client.executor().connect("target.test:443").open());
            auto* tunnel = result.tunnel();
            EXPECT_NE(tunnel, nullptr);
            if (tunnel == nullptr) {
                co_return;
            }
            EXPECT_THROW((void)tunnel->stream().datagrams(), std::logic_error);
            EXPECT_THROW((void)tunnel->stream().udp(), std::logic_error);
            std::string input{"abc"};
            auto first = tunnel->stream().write(input);
            auto second = tunnel->stream().write("def");
            auto ending = tunnel->stream().finish();
            auto reading = tunnel->stream().read();
            input.assign("changed");
            bool first_cancelled = false;
            ruvia::task_group writers(worker);
            writers.spawn([](auto op, bool& cancelled) -> ruvia::task<void> {
                cancelled = (co_await system_error_code(std::move(op))).has_value();
            }(std::move(first), first_cancelled));
            if (aborting) {
                tunnel->stream().abort();
                co_await writers.join();
                EXPECT_TRUE(first_cancelled);
                EXPECT_TRUE((co_await system_error_code(std::move(second))).has_value());
                EXPECT_TRUE((co_await system_error_code(std::move(ending))).has_value());
            } else {
                EXPECT_TRUE(co_await throws_on_await<std::logic_error>(tunnel->stream().write("bad")));
                co_await writers.join();
                co_await std::move(second);
                co_await std::move(ending);
                std::string echoed;
                if (const auto bytes = co_await std::move(reading)) {
                    echoed.append(reinterpret_cast<const char*>(bytes->data()), bytes->size());
                }
                while (const auto bytes = co_await tunnel->stream().read()) {
                    echoed.append(reinterpret_cast<const char*>(bytes->data()), bytes->size());
                }
                EXPECT_EQ(echoed, "abcdef");
                auto cold_read = tunnel->stream().read();
                auto owner = std::move(result).take_tunnel();
                owner.reset();
                co_await client.shutdown();
                EXPECT_TRUE(co_await throws_on_await<std::logic_error>(std::move(cold_read)));
            }
        });
        if (!aborting) {
            EXPECT_EQ(received, "abcdef");
        }
    }
}

TEST(Ruvia, http_client_early_final_response_stops_upload_and_preserves_body) {
    // 1. Response failure stops waiting upload writer.
    ruvia::test::run_on_loop([](asio::io_context& io, const ruvia::event_loop_ref& loop, const ruvia::worker_ref& worker) {
        return [](asio::io_context& io_ref, ruvia::event_loop_ref loop_ref, ruvia::worker_ref worker_val) -> ruvia::task<void> {
            loopback_response_server server(io_ref, worker_val, {}, 0ms, true);
            const auto url = make_url(server.port());
            server.start();
            co_await with_http_client(loop_ref, {.base_url_ = url, .request_timeout_ = 3s}, [](ruvia::http_client& client) -> ruvia::task<void> {
                auto ex = unwrap_client(co_await client.executor().post("/upload").upload());
                EXPECT_TRUE((co_await client_error_code(ex.response())).has_value());
            });
            co_await server.wait();
        }(io, loop, worker);
    });

    // 2. Early 413 before 100-Continue & during active streaming upload.
    const std::vector modes{
        upload_peer::mode_type::early_final,
        upload_peer::mode_type::early_final_orderly_while_uploading,
#if !defined(_WIN32)
        upload_peer::mode_type::early_final_while_uploading,
#endif
    };
    for (const auto mode : modes) {
        ruvia::test::run_on_loop([mode](asio::io_context& io, const ruvia::event_loop_ref& loop, const ruvia::worker_ref& worker) {
            return [](asio::io_context& io_ref, ruvia::event_loop_ref loop_ref, ruvia::worker_ref worker_val, upload_peer::mode_type m) -> ruvia::task<void> {
                upload_peer peer(io_ref, worker_val, m);
                const auto url = make_url(peer.port());
                peer.start();
                co_await with_http_client(loop_ref, {.base_url_ = url, .request_timeout_ = 3s, .max_response_bytes_ = 1024}, [&](ruvia::http_client& client) -> ruvia::task<void> {
                    if (m == upload_peer::mode_type::early_final) {
                        auto ex = unwrap_client(co_await client.executor().post("/upload").upload({.expectation_ = ruvia::http_client_request_expectation::continue_}));
                        auto cold_end = ex.body().finish();
                        auto resp = unwrap_client(co_await ex.response());
                        EXPECT_EQ(resp.status().value(), 413U);
                        EXPECT_EQ(co_await client_error_code(ex.body().write("rejected")), std::make_error_code(std::errc::operation_canceled));
                        EXPECT_EQ(co_await client_error_code(std::move(cold_end)), std::make_error_code(std::errc::operation_canceled));
                        EXPECT_EQ(response_text(unwrap_client(co_await resp.bytes(16))), "no");
                        co_await peer.wait();
                        co_return;
                    }
                    constexpr std::size_t upload_size = 8 * 1024 * 1024;
                    auto ex = unwrap_client(co_await client.executor().post("/upload").upload({.max_chunk_bytes_ = upload_size}));
                    std::string upload(upload_size, 'u');
                    bool failed = false;
                    ruvia::task_group writers(worker_val);
                    writers.spawn([](ruvia::http_client_exchange& e, const std::string& d, bool& f) -> ruvia::task<void> {
                        f = (co_await client_error_code(e.body().write(d))).has_value();
                    }(ex, upload, failed));
                    auto resp = unwrap_client(co_await ex.response());
                    EXPECT_EQ(resp.status().value(), 413U);
                    co_await writers.join();
                    EXPECT_TRUE(failed);
                    std::size_t got = 0;
                    while (const auto chunk = unwrap_client(co_await resp.body().read())) {
                        got += chunk->size();
                    }
                    EXPECT_EQ(got, upload_peer::rejected_body_size);
                    EXPECT_TRUE(unwrap_client(resp.body().verify_complete()));
                    peer.release_response();
                    co_await peer.wait();
                });
            }(io, loop, worker, mode);
        });
    }
}

}  // namespace response_body_lifecycle_test
