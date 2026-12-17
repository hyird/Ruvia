#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <future>
#include <initializer_list>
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
#include <variant>
#include <vector>

#include <asio/co_spawn.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/post.hpp>
#include <asio/read.hpp>
#include <asio/read_until.hpp>
#include <asio/redirect_error.hpp>
#include <asio/ssl/stream.hpp>
#include <asio/steady_timer.hpp>
#include <asio/streambuf.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>
#include <openssl/err.h>
#include <openssl/ssl.h>

#include "content_decoding_fixture.h"
#include "http_client_fixture.h"
#include "http_client_result.h"
#include "http_server_fixture.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/controller.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/http1_chunked_body.h"
#if defined(RUVIA_ENABLE_HTTP2)
#include "ruvia/http2_connection.h"
#endif
#include "response_body_fixture.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http_client.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_content_codec.h"
#include "ruvia/http_content_coding.h"
#include "ruvia/http_header.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_stream.h"
#include "ruvia/model_json.h"
#include "ruvia/move_only_function.h"
#include "ruvia/streaming.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_signal.h"
#include "worker_task_fixture.h"

namespace response_body_lifecycle_test {
using namespace ruvia::http_client_test;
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
        acceptor_(io, {asio::ip::tcp::v4(), std::uint16_t{0}}),
        socket_(io),
        response_release_(io, asio::steady_timer::time_point::max()),
        done_(worker_value),
        mode_(mode) {}
    std::uint16_t port() const {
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
    void stop() {
        std::error_code ignored;
        acceptor_.close(ignored);
        socket_.close(ignored);
        response_release_.cancel();
    }
    void release_response() {
        response_release_.expires_at(asio::steady_timer::time_point::min());
    }
    ruvia::task<void> wait() {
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
        auto& socket = socket_;
        co_await acceptor_.async_accept(socket, asio::use_awaitable);
        std::string input{};
        const auto head_size = co_await asio::async_read_until(socket, asio::dynamic_buffer(input), "\r\n\r\n", asio::use_awaitable);
        head_.assign(input.data(), head_size);
        input.erase(0, head_size);
        if (mode_ == mode_type::early_final) {
            constexpr std::string_view reply = "HTTP/1.1 413 Content Too Large\r\nContent-Length: 2\r\nConnection: close\r\n\r\nno";
            co_await asio::async_write(socket, asio::buffer(reply), asio::use_awaitable);
            co_return;
        }
        if (mode_ == mode_type::early_final_while_uploading || mode_ == mode_type::early_final_orderly_while_uploading) {
            // Prove that a large upload is already in progress before sending
            // a final response. The client's small response queue exercises
            // body delivery while the upload is stopped.
            if (input.empty()) {
                co_await asio::async_read(socket, asio::dynamic_buffer(input), asio::transfer_exactly(1), asio::use_awaitable);
            }
            uploaded_bytes_ = input.size();
            const std::string body(rejected_body_size, 'r');
            const std::string head = "HTTP/1.1 413 Content Too Large\r\nContent-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n";
            co_await asio::async_write(socket, asio::buffer(head), asio::use_awaitable);
            co_await asio::async_write(socket, asio::buffer(body), asio::use_awaitable);
            if (mode_ == mode_type::early_final_orderly_while_uploading) {
                // Keep the socket open until the client consumes the response.
                // Closing with unread request bytes can reset the connection and
                // discard response bytes on Windows.
                socket.shutdown(asio::ip::tcp::socket::shutdown_send);
                std::error_code ignored;
                co_await response_release_.async_wait(asio::redirect_error(asio::use_awaitable, ignored));
                co_return;
            }
            asio::steady_timer response_visible(io_, std::chrono::milliseconds(10));
            co_await response_visible.async_wait(asio::use_awaitable);
            std::error_code ignored;
            socket.shutdown(asio::ip::tcp::socket::shutdown_receive, ignored);
            co_return;
        }
        if (mode_ == mode_type::continue_) {
            if (!input.empty()) {
                throw std::runtime_error("upload arrived before 100 Continue");
            }
            constexpr std::string_view early_hint = "HTTP/1.1 103 Early Hints\r\nLink: </asset>; rel=preload\r\n\r\n";
            std::string reply{};
            reply.reserve(early_hint_count * early_hint.size() + 25);
            for (std::size_t i = 0; i < early_hint_count; ++i) {
                reply.append(early_hint);
            }
            reply.append("HTTP/1.1 100 Continue\r\n\r\n");
            co_await asio::async_write(socket, asio::buffer(reply), asio::use_awaitable);
        }
        if (mode_ == mode_type::known_length) {
            if (input.size() < 6) {
                co_await asio::async_read(socket, asio::dynamic_buffer(input), asio::transfer_exactly(6 - input.size()), asio::use_awaitable);
            }
            body_ = std::move(input);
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
                    co_await asio::async_read(socket, asio::dynamic_buffer(input), asio::transfer_at_least(1), asio::use_awaitable);
                }
            }
        }
        if (mode_ == mode_type::known_length) {
            asio::steady_timer completed(io_, std::chrono::milliseconds(2));
            co_await completed.async_wait(asio::use_awaitable);
        }
        constexpr std::string_view reply = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok";
        co_await asio::async_write(socket, asio::buffer(reply), asio::use_awaitable);
    }
    asio::io_context& io_;
    asio::ip::tcp::acceptor acceptor_;
    asio::ip::tcp::socket socket_;
    asio::steady_timer response_release_;
    ruvia::worker_signal done_;
    mode_type mode_;
    std::exception_ptr failure_;
    bool complete_{};
};

TEST(Ruvia, http_client_preserves_large_unsigned_timeout_bounds) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    loopback_response_server server(io, worker.worker_, {"first", "second"}, std::chrono::milliseconds(10));
    const std::string config_url = "http://127.0.0.1:" + std::to_string(server.port());
    ruvia::http_client_config config{.base_url_ = config_url};
    const auto large = std::chrono::duration<std::uint64_t, std::milli>{std::numeric_limits<std::uint64_t>::max()};
    config.connect_timeout_ = large;
    config.write_timeout_ = large;
    config.read_timeout_ = large;
    config.request_timeout_ = large;
    config.acquire_timeout_ = large;
    config.idle_timeout_ = large;
    config.http2_ping_interval_ = large;
    config.push_.timeout_ = large;
    ruvia::http_client client(worker.attachment_.loop(), config);
    server.start();
    auto operation = [&]() -> ruvia::task<void> {
        auto first = unwrap_client(co_await client.executor().get("/large-config").send());
        auto first_body = unwrap_client(co_await first.bytes());
        EXPECT_EQ(first_body.text(), std::string_view("first"));
        auto second = unwrap_client(co_await client.executor().with_options({.timeout_ = large}).get("/large-operation").send());
        auto second_body = unwrap_client(co_await second.bytes());
        EXPECT_EQ(second_body.text(), std::string_view("second"));
        co_await server.wait();
        co_await client.shutdown();
    };
    run_operation(worker, io, operation);
}

TEST(Ruvia, http_client_ref_options_only_tighten_pool_timeout_and_start_when_operation_runs) {
    {
        decltype(auto) io = ruvia::test::new_test_io_context();
        test_worker worker(io);
        loopback_response_server server(io, worker.worker_, {"slow"}, std::chrono::milliseconds(350));
        const std::string config_url = "http://127.0.0.1:" + std::to_string(server.port());
        ruvia::http_client_config config{.base_url_ = config_url};
        config.request_timeout_ = std::chrono::milliseconds(50);
        ruvia::http_client client(worker.attachment_.loop(), config);
        server.start();

        auto operation = [&]() -> ruvia::task<void> {
            auto origin_ref = client.executor().with_options({.timeout_ = std::chrono::seconds(2)});
            auto cold = origin_ref.get("/configured-upper-bound").send();
            (void)co_await ruvia::sleep_for(worker.worker_, std::chrono::milliseconds(250));
            const auto start = std::chrono::steady_clock::now();
            bool timed_out = false;
            try {
                (void)unwrap_client(co_await std::move(cold));
            } catch (const ruvia::http_client_error& error) {
                timed_out = error.code() == std::errc::timed_out;
            }
            const auto elapsed = std::chrono::steady_clock::now() - start;
            EXPECT_TRUE(timed_out);
            EXPECT_TRUE(elapsed >= std::chrono::milliseconds(25));
            EXPECT_TRUE(elapsed < std::chrono::seconds(2));
            server.stop_accepting();
            try {
                co_await server.wait();
            } catch (const std::system_error&) {
                // A delayed response may reach the already timed-out socket.
            }
            co_await client.shutdown();
        };
        run_operation(worker, io, operation);
    }

    {
        decltype(auto) io = ruvia::test::new_test_io_context();
        test_worker worker(io);
        loopback_response_server server(io, worker.worker_, {"late"}, std::chrono::milliseconds(350));
        const std::string config_url = "http://127.0.0.1:" + std::to_string(server.port());
        ruvia::http_client_config config{.base_url_ = config_url};
        config.request_timeout_ = std::chrono::seconds(5);
        ruvia::http_client client(worker.attachment_.loop(), config);
        server.start();

        auto operation = [&]() -> ruvia::task<void> {
            auto base = client.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            auto shortened = base.with_options({.timeout_ = std::chrono::milliseconds(100)});
            auto extended = shortened.with_options({.timeout_ = std::chrono::seconds(5)});
            auto cold = extended.get("/successive-minimum").send();
            (void)co_await ruvia::sleep_for(worker.worker_, std::chrono::milliseconds(250));
            const auto start = std::chrono::steady_clock::now();
            bool timed_out = false;
            try {
                (void)unwrap_client(co_await std::move(cold));
            } catch (const ruvia::http_client_error& error) {
                timed_out = error.code() == std::make_error_code(std::errc::timed_out);
            }
            const auto elapsed = std::chrono::steady_clock::now() - start;
            EXPECT_TRUE(timed_out);
            EXPECT_TRUE(elapsed >= std::chrono::milliseconds(50));
            EXPECT_TRUE(elapsed < std::chrono::seconds(2));
            // The deadline may expire before the connection reaches the peer.
            server.stop_accepting();
            try {
                co_await server.wait();
            } catch (const std::system_error&) {
                // The peer's delayed response is expected to hit the timed-out socket.
            }
            co_await client.shutdown();
        };
        run_operation(worker, io, operation);
    }

    for (const bool stop_base : {true, false}) {
        decltype(auto) io = ruvia::test::new_test_io_context();
        test_worker worker(io);
        loopback_response_server server(io, worker.worker_, {"cancelled"}, std::chrono::milliseconds(350));
        const std::string client_url = "http://127.0.0.1:" + std::to_string(server.port());
        ruvia::http_client client(worker.attachment_.loop(), ruvia::http_client_config{.base_url_ = client_url});
        ruvia::stop_source base_stop;
        ruvia::stop_source derived_stop;
        server.start();

        auto operation = [&]() -> ruvia::task<void> {
            // Stop the in-flight exchange once the peer holds its request.
            server.on_request([&base_stop, &derived_stop, stop_base] {
                (stop_base ? base_stop : derived_stop).request_stop();
            });
            ruvia::stop_group cancellation{base_stop.token(), derived_stop.token()};
            auto base = client.executor().with_options({.stop_token_ = base_stop.token()});
            auto copied = base;
            auto derived = copied.with_options({.stop_token_ = cancellation.token()});
            bool cancelled = false;
            try {
                (void)unwrap_client(co_await derived.get(stop_base ? "/stop-base" : "/stop-derived").send());
            } catch (const ruvia::http_client_error& error) {
                cancelled = error.code() == std::make_error_code(std::errc::operation_canceled);
            }
            EXPECT_TRUE(cancelled);
            try {
                co_await server.wait();
            } catch (const std::system_error&) {
                // The peer's delayed response is expected to hit the cancelled socket.
            }
            co_await client.shutdown();
        };
        run_operation(worker, io, operation);
    }

    {
        decltype(auto) io = ruvia::test::new_test_io_context();
        test_worker worker(io);
        loopback_response_server server(io, worker.worker_, {"retiring"}, std::chrono::milliseconds(350));
        const std::string client_url = "http://127.0.0.1:" + std::to_string(server.port());
        ruvia::http_client client(worker.attachment_.loop(), ruvia::http_client_config{.base_url_ = client_url});
        server.start();

        auto operation = [&]() -> ruvia::task<void> {
            server.on_request([&worker] {
                worker.attachment_.request_stop();
            });
            bool cancelled = false;
            try {
                (void)unwrap_client(co_await client.executor().get("/event-loop-stop").send());
            } catch (const ruvia::http_client_error& error) {
                cancelled = error.code() == ruvia::make_error_code(ruvia::http_client_errc::closing);
            }
            EXPECT_TRUE(cancelled);
            try {
                co_await server.wait();
            } catch (const std::system_error&) {
                // Retirement closes the in-flight TCP exchange.
            }
        };
        run_operation(worker, io, operation);
    }

    {
        decltype(auto) io = ruvia::test::new_test_io_context();
        test_worker worker(io);
        loopback_response_server server(io, worker.worker_, {"closing"}, std::chrono::milliseconds(350));
        const std::string client_url = "http://127.0.0.1:" + std::to_string(server.port());
        ruvia::http_client client(worker.attachment_.loop(), ruvia::http_client_config{.base_url_ = client_url});
        server.start();

        auto operation = [&]() -> ruvia::task<void> {
            server.on_request([&client] {
                client.request_stop();
            });
            auto cold = client.executor().get("/active-close").send();
            bool closing = false;
            try {
                (void)unwrap_client(co_await std::move(cold));
            } catch (const ruvia::http_client_error& error) {
                closing = error.code() == ruvia::make_error_code(ruvia::http_client_errc::closing);
            }
            EXPECT_TRUE(closing);
            co_await client.shutdown();
            try {
                co_await server.wait();
            } catch (const std::system_error&) {
                // Pool shutdown closes the in-flight TCP exchange before its delayed reply.
            }
        };
        run_operation(worker, io, operation);
    }
}

TEST(Ruvia, http1_full_response_queue_cancellation_and_deadline_finish_without_reading) {
    for (const bool deadline : {false, true}) {
        decltype(auto) io = ruvia::test::new_test_io_context();
        test_worker worker(io);
        loopback_response_server server(io, worker.worker_, {std::string(65536, 'q')});
        const std::string config_url = "http://127.0.0.1:" + std::to_string(server.port());
        ruvia::http_client_config config{.base_url_ = config_url};
        config.max_response_bytes_ = 1024;
        ruvia::http_client client(worker.attachment_.loop(), config);
        ruvia::stop_source stop;
        server.start();

        auto operation = [&]() -> ruvia::task<void> {
            auto origin_ref = client.executor().with_options({
                .timeout_ = deadline ? std::optional(std::chrono::milliseconds(40)) : std::nullopt,
                .stop_token_ = stop.token(),
            });
            auto response = unwrap_client(co_await origin_ref.get("/backpressure").send());
            EXPECT_EQ(response.status(), ruvia::http_status::ok);
            EXPECT_EQ(client.executor().stats().in_flight_requests_, std::size_t{1});
            // Keep the response alive without reading or abandoning it. The
            // producer must leave its full-queue wait using the terminal event.
            if (deadline) {
                (void)co_await ruvia::sleep_for(worker.worker_, std::chrono::milliseconds(80));
            } else {
                stop.request_stop();
            }
            // Ordered worker turns drain cancellation publication and the
            // producer's scheduled wake, without body-reader side effects.
            for (unsigned turn = 0; turn != 4; ++turn) {
                (void)co_await ruvia::async_asio([&io](auto done) {
                    asio::post(io, [done = std::move(done)]() mutable {
                        done(std::error_code{});
                    });
                });
            }
            EXPECT_EQ(client.executor().stats().failed_requests_, std::size_t{1});
            EXPECT_EQ(client.executor().stats().in_flight_requests_, std::size_t{0});
            co_await client.shutdown();
            try {
                co_await server.wait();
            } catch (const std::system_error&) {
                // Cancellation can race the peer's final socket write.
            }
        };
        run_operation(worker, io, operation);
    }
}

TEST(Ruvia, http1_full_response_queue_loop_stop_joins_without_reading) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    loopback_response_server server(io, worker.worker_, {std::string(65536, 'q')});
    const std::string config_url = "http://127.0.0.1:" + std::to_string(server.port());
    ruvia::http_client_config config{.base_url_ = config_url};
    config.max_response_bytes_ = 1024;
    ruvia::http_client client(worker.attachment_.loop(), config);
    server.start();
    bool joined = false;
    auto operation = [&]() -> ruvia::task<void> {
        auto response = unwrap_client(co_await client.executor().get("/backpressure-stop").send());
        EXPECT_EQ(response.status(), ruvia::http_status::ok);
        worker.attachment_.request_stop();
        // The response remains alive across shutdown; its destructor/read()
        // cannot be the event that wakes the producer.
        co_await client.shutdown();
        joined = true;
        try {
            co_await server.wait();
        } catch (const std::system_error&) {
        }
    };
    run_operation(worker, io, operation);
    EXPECT_TRUE(joined);
    EXPECT_TRUE(!worker.worker_.valid());
}

TEST(Ruvia, http1_transfer_gzip_full_queue_cancel_and_deadline_without_reading) {
    const auto encoded = large_gzip_response_body();
    for (const bool deadline : {false, true}) {
        decltype(auto) io = ruvia::test::new_test_io_context();
        test_worker worker(io);
        http1_chunked_response_peer peer(io, encoded, http1_chunked_response_peer::end_mode_type::wait_for_client_close);
        const std::string config_url = "http://127.0.0.1:" + std::to_string(peer.port());
        ruvia::http_client_config config{.base_url_ = config_url};
        config.max_response_bytes_ = 1024;
        ruvia::http_client client(worker.attachment_.loop(), config);
        ruvia::stop_source stop;
        peer.start();

        auto operation = [&]() -> ruvia::task<void> {
            auto origin_ref = client.executor().with_options({
                .timeout_ = deadline ? std::optional(std::chrono::milliseconds(200)) : std::nullopt,
                .stop_token_ = stop.token(),
            });
            auto response = unwrap_client(co_await origin_ref.get("/transfer-gzip-backpressure").send());
            EXPECT_EQ(response.status(), ruvia::http_status::ok);
            EXPECT_EQ(client.executor().stats().in_flight_requests_, std::size_t{1});
            for (unsigned turn = 0; turn != 4; ++turn) {
                (void)co_await ruvia::async_asio([&io](auto done) {
                    asio::post(io, [done = std::move(done)]() mutable {
                        done(std::error_code{});
                    });
                });
            }
            EXPECT_TRUE(client.executor().stats().plaintext_bytes_received_ >= encoded.size());

            if (deadline) {
                (void)co_await ruvia::sleep_for(worker.worker_, std::chrono::milliseconds(300));
            } else {
                stop.request_stop();
            }
            for (unsigned turn = 0; turn != 4; ++turn) {
                (void)co_await ruvia::async_asio([&io](auto done) {
                    asio::post(io, [done = std::move(done)]() mutable {
                        done(std::error_code{});
                    });
                });
            }
            EXPECT_EQ(client.executor().stats().failed_requests_, std::size_t{1});
            EXPECT_EQ(client.executor().stats().in_flight_requests_, std::size_t{0});
            // Keep response alive through join. No body read or response
            // destruction may be what releases the producer's full queue.
            co_await client.shutdown();
        };
        run_operation(worker, io, operation);
        peer.wait();
        EXPECT_TRUE(peer.observed_client_close());
    }
}

TEST(Ruvia, http1_transfer_gzip_full_queue_loop_stop_joins_without_reading) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    const auto encoded = large_gzip_response_body();
    http1_chunked_response_peer peer(io, encoded, http1_chunked_response_peer::end_mode_type::wait_for_client_close);
    const std::string config_url = "http://127.0.0.1:" + std::to_string(peer.port());
    ruvia::http_client_config config{.base_url_ = config_url};
    config.max_response_bytes_ = 1024;
    ruvia::http_client client(worker.attachment_.loop(), config);
    peer.start();
    bool joined = false;
    auto operation = [&]() -> ruvia::task<void> {
        auto response = unwrap_client(co_await client.executor().get("/transfer-gzip-stop").send());
        EXPECT_EQ(response.status(), ruvia::http_status::ok);
        EXPECT_EQ(client.executor().stats().in_flight_requests_, std::size_t{1});
        for (unsigned turn = 0; turn != 4; ++turn) {
            (void)co_await ruvia::async_asio([&io](auto done) {
                asio::post(io, [done = std::move(done)]() mutable {
                    done(std::error_code{});
                });
            });
        }
        EXPECT_TRUE(client.executor().stats().plaintext_bytes_received_ >= encoded.size());
        worker.attachment_.request_stop();
        co_await client.shutdown();
        joined = true;
    };
    run_operation(worker, io, operation);
    peer.wait();
    EXPECT_TRUE(joined);
    EXPECT_TRUE(peer.observed_client_close());
    EXPECT_TRUE(!worker.worker_.valid());
}

TEST(Ruvia, http1_transfer_gzip_chunked_streams_before_terminal_chunk_and_bounds_each_decode) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    const std::string expected(128 * 1024, 'z');
    auto encoded_result = ruvia::encode_http_content(ruvia::http_content_coding::gzip, expected, {.max_encoded_bytes_ = expected.size()});
    EXPECT_TRUE(encoded_result.has_value());
    if (!encoded_result.has_value()) {
        return;
    }
    http1_chunked_response_peer peer(io, std::string(encoded_result->data(), encoded_result->size()));
    const std::string config_url = "http://127.0.0.1:" + std::to_string(peer.port());
    ruvia::http_client_config config{.base_url_ = config_url};
    config.max_response_bytes_ = 1024;
    ruvia::http_client client(worker.attachment_.loop(), config);
    peer.start();

    std::size_t decoded_bytes = 0;
    auto operation = [&]() -> ruvia::task<void> {
        auto response = unwrap_client(co_await client.executor().get("/transfer-gzip").send());
        EXPECT_EQ(response.status(), ruvia::http_status::ok);
        EXPECT_EQ(client.executor().stats().in_flight_requests_, std::size_t{1});

        const auto first = unwrap_client(co_await response.body().read());
        EXPECT_TRUE(first.has_value());
        EXPECT_TRUE(first->size() <= config.max_response_bytes_);
        EXPECT_FALSE(unwrap_client(response.body().verify_complete()));
        const auto first_view = std::string_view(reinterpret_cast<const char*>(first->data()), first->size());
        decoded_bytes += first->size();

        // Let the producer decode already-buffered compressed bytes while the
        // consumer's borrowed view remains live; only pending storage may grow.
        for (unsigned turn = 0; turn != 4; ++turn) {
            (void)co_await ruvia::async_asio([&io](auto done) {
                asio::post(io, [done = std::move(done)]() mutable {
                    done(std::error_code{});
                });
            });
        }
        EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(first->data()), first->size()), first_view);
        peer.release_terminal_chunk();

        while (const auto chunk = unwrap_client(co_await response.body().read())) {
            EXPECT_TRUE(chunk->size() <= config.max_response_bytes_);
            decoded_bytes += chunk->size();
        }
        EXPECT_TRUE(unwrap_client(response.body().verify_complete()));
        EXPECT_EQ(response.trailer("x-end"), std::optional<std::string_view>("retained"));
        EXPECT_EQ(client.executor().stats().in_flight_requests_, std::size_t{0});
        co_await client.shutdown();
    };
    run_operation(worker, io, operation);
    peer.wait();
    EXPECT_EQ(decoded_bytes, expected.size());
    EXPECT_TRUE(decoded_bytes > config.max_response_bytes_);
}

TEST(Ruvia, http1_response_storage_remains_worker_owned_after_client_destruction) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    const std::string expected(128 * 1024, 'z');
    const auto encoded = large_gzip_response_body();
    const std::string long_header(32 * 1024, 'h');
    http1_chunked_response_peer peer(io, encoded, http1_chunked_response_peer::end_mode_type::terminal_gate, long_header);
    peer.start();

    auto operation = [&]() -> ruvia::task<void> {
        std::optional<ruvia::http_client_response> response;
        std::optional<ruvia::http_client_response_bytes> retained_body;
        std::string collected{};
        {
            const std::string client_url = "http://127.0.0.1:" + std::to_string(peer.port());
            ruvia::http_client client(worker.attachment_.loop(), ruvia::http_client_config{.base_url_ = client_url});
            response.emplace(unwrap_client(co_await client.executor().get("/retained-response").send()));
            const auto first = unwrap_client(co_await response->body().read());
            EXPECT_TRUE(first.has_value());
            if (first) {
                collected.append(reinterpret_cast<const char*>(first->data()), first->size());
            }
            peer.release_terminal_chunk();
            retained_body.emplace(unwrap_client(co_await response->bytes()));
            co_await client.shutdown();
        }

        const auto* header_storage = response->headers().storage_view().data();
        const auto long_value = response->header("x-long");
        EXPECT_TRUE(long_value.has_value());
        EXPECT_EQ(long_value->size(), long_header.size());
        EXPECT_TRUE(std::ranges::all_of(*long_value, [](char value) {
            return value == 'h';
        }));
        auto headers = std::move(*response).take_headers();
        EXPECT_EQ(headers.storage_view().data(), header_storage);
        EXPECT_TRUE(!headers.empty());
        EXPECT_TRUE(response->headers().empty());
        const auto text = unwrap_client(co_await response->body().read_text());
        EXPECT_TRUE(!text.has_value());
        EXPECT_TRUE(!unwrap_client(co_await response->body().read()).has_value());
        const auto remaining = unwrap_client(co_await response->bytes());
        EXPECT_TRUE(remaining.empty());
        const auto retained_view = retained_body->bytes();
        collected.append(reinterpret_cast<const char*>(retained_view.data()), retained_view.size());
        EXPECT_EQ(collected, expected);
        EXPECT_EQ(response->trailer("x-end"), std::optional<std::string_view>("retained"));
        const auto owned = std::move(*retained_body);
        EXPECT_EQ(owned.bytes().data(), retained_view.data());
        EXPECT_EQ(owned.size(), retained_view.size());
        EXPECT_TRUE(retained_body->empty());
        retained_body.reset();
        response.reset();
        EXPECT_EQ(owned.text(), std::string_view(expected).substr(expected.size() - retained_view.size()));
        EXPECT_EQ(headers.find("x-long"), std::optional<std::string_view>(long_header));
    };
    run_operation(worker, io, operation);
    peer.wait();
}

TEST(Ruvia, client_response_cold_collection_survives_client_and_expires_with_response) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    loopback_response_server server(io, worker.worker_, {"cold-body"});
    server.start();

    auto operation = [&]() -> ruvia::task<void> {
        const std::string client_url = "http://127.0.0.1:" + std::to_string(server.port());
        auto client = std::make_unique<ruvia::http_client>(worker.attachment_.loop(), ruvia::http_client_config{.base_url_ = client_url});
        std::optional<ruvia::http_client_response> response;
        response.emplace(unwrap_client(co_await client->executor().get("/cold-body").send()));
        auto cold = response->bytes();
        co_await client->shutdown();
        client.reset();

        auto retained = unwrap_client(co_await std::move(cold));
        EXPECT_EQ(retained.text(), std::string_view("cold-body"));
        auto expired = response->bytes();
        response.reset();
        bool rejected = false;
        try {
            (void)unwrap_client(co_await std::move(expired));
        } catch (const std::logic_error&) {
            rejected = true;
        }
        EXPECT_TRUE(rejected);
        co_await server.wait();
    };
    run_operation(worker, io, operation);
}

TEST(Ruvia, client_json_cold_read_follows_response_moves_and_owns_its_result) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    const std::string payload(32 * 1024, 'x');
    const std::string text = '"' + payload + '"';
    loopback_response_server server(io, worker.worker_, {text});
    server.start();
    const auto operation = [&]() -> ruvia::task<void> {
        const std::string url = "http://127.0.0.1:" + std::to_string(server.port());
        ruvia::http_client client(worker.attachment_.loop(), ruvia::http_client_config{.base_url_ = url}, {.result_budget_ = {.max_retained_bytes_ = text.size()}});
        std::optional<ruvia::http_client_response> response(unwrap_client(co_await client.executor().get("/json").send()));
        auto cold = response->json<ruvia::model_string>(text.size());
        auto moved = std::move(*response);
        response.reset();
        response.emplace(std::move(moved));
        auto parsed = unwrap_client(co_await std::move(cold));
        EXPECT_TRUE(unwrap_client(response->body().verify_complete()));
        auto expired = response->json<ruvia::model_string>();
        response.reset();
        bool rejected = false;
        try {
            (void)unwrap_client(co_await std::move(expired));
        } catch (const std::logic_error&) {
            rejected = true;
        }
        EXPECT_TRUE(rejected);
        co_await client.shutdown();
        EXPECT_EQ(parsed.value().view(), payload);
        co_await server.wait();
    };
    run_operation(worker, io, operation);
}

TEST(Ruvia, http_client_sends_heads_beyond_the_retained_buffer_and_rejects_oversized_heads) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    loopback_response_server server(io, worker.worker_, {"large-head", "small-head"});
    server.start();

    auto operation = [&]() -> ruvia::task<void> {
        const std::string client_url = "http://127.0.0.1:" + std::to_string(server.port());
        ruvia::http_client client(worker.attachment_.loop(), ruvia::http_client_config{.base_url_ = client_url});
        const auto body_text = [](const ruvia::http_client_response_bytes& bytes_value) {
            return std::string(reinterpret_cast<const char*>(bytes_value.bytes().data()), bytes_value.bytes().size());
        };
        // Larger than the head buffer a connection retains, within the limit.
        const std::string large_value(20 * 1024, 'v');
        const std::array large_headers{ruvia::http_header_view{"X-Large", large_value}};
        auto large = unwrap_client(co_await client.executor().get("/large").append_headers(large_headers).send());
        EXPECT_TRUE(large.status() == ruvia::http_status::ok);
        EXPECT_EQ(body_text(unwrap_client(co_await large.bytes())), std::string("large-head"));
        auto small = unwrap_client(co_await client.executor().get("/small").send());
        EXPECT_TRUE(small.status() == ruvia::http_status::ok);
        EXPECT_EQ(body_text(unwrap_client(co_await small.bytes())), std::string("small-head"));
        co_await server.wait();

        const std::string oversized_value(ruvia::max_http_header_bytes + 2048, 'o');
        const std::array oversized_headers{ruvia::http_header_view{"X-Oversized", oversized_value}};
        std::optional<std::error_code> rejected;
        try {
            (void)unwrap_client(co_await client.executor().get("/oversized").append_headers(oversized_headers).send());
        } catch (const ruvia::http_client_error& error) {
            rejected = error.code();
        }
        EXPECT_TRUE(rejected == ruvia::make_error_code(ruvia::http_client_errc::invalid_request));
        co_await client.shutdown();
    };
    run_operation(worker, io, operation);
}

TEST(Ruvia, client_shutdown_keeps_incomplete_response_error_observable) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    http1_chunked_response_peer peer(io, large_gzip_response_body(), http1_chunked_response_peer::end_mode_type::wait_for_client_close);
    peer.start();
    const std::string config_url = "http://127.0.0.1:" + std::to_string(peer.port());
    ruvia::http_client_config config{.base_url_ = config_url};

    auto operation = [&]() -> ruvia::task<void> {
        std::optional<ruvia::http_client_response> response;
        bool running_read_failed = false;
        {
            ruvia::http_client client(worker.attachment_.loop(), config);
            response.emplace(unwrap_client(co_await client.executor().get("/incomplete-after-close").send()));
            asio::steady_timer close_timer(io);
            close_timer.expires_after(std::chrono::milliseconds(50));
            close_timer.async_wait([&client](const std::error_code& error) {
                if (!error) {
                    client.request_stop();
                }
            });
            try {
                (void)unwrap_client(co_await response->bytes());
            } catch (const ruvia::http_client_error& error) {
                running_read_failed = error.code() == ruvia::make_error_code(ruvia::http_client_errc::closing) || error.code() == std::make_error_code(std::errc::operation_canceled) || error.code() == ruvia::make_error_code(ruvia::http_client_errc::io_error);
            }
            EXPECT_TRUE(running_read_failed);
            co_await client.shutdown();
        }
        bool retained_response_failed = false;
        try {
            (void)unwrap_client(co_await response->bytes());
        } catch (const ruvia::http_client_error& error) {
            retained_response_failed = error.code() == ruvia::make_error_code(ruvia::http_client_errc::closing) || error.code() == std::make_error_code(std::errc::operation_canceled) || error.code() == ruvia::make_error_code(ruvia::http_client_errc::io_error);
        }
        EXPECT_TRUE(retained_response_failed);
        std::optional<std::error_code> read_error;
        try {
            while (unwrap_client(co_await response->body().read())) {
            }
        } catch (const ruvia::http_client_error& error) {
            read_error = error.code();
        }
        EXPECT_TRUE(read_error.has_value());
        const auto completion = response->body().verify_complete();
        EXPECT_FALSE(completion.has_value());
        if (!completion) {
            EXPECT_EQ(completion.error().code(), read_error);
        }
        response.reset();
    };
    run_operation(worker, io, operation);
    peer.wait();
    EXPECT_TRUE(peer.observed_client_close());
}

TEST(Ruvia, client_body_result_uses_pool_budget_after_client_and_worker_teardown) {
    std::optional<ruvia::http_client_response_bytes> retained;
    std::string expected(
        "\0\xff"
        "data",
        6);
    {
        decltype(auto) io = ruvia::test::new_test_io_context();
        {
            test_worker worker(io);
            asio::ip::tcp::acceptor acceptor(io, {asio::ip::tcp::v4(), std::uint16_t{0}});
            asio::ip::tcp::socket server_socket(io);
            ruvia::worker_signal server_done(worker.worker_);
            std::exception_ptr server_failure;
            const std::string response_wire = "HTTP/1.1 200 OK\r\nContent-Length: 6\r\nConnection: close\r\n\r\n" + expected;
            acceptor.async_accept(server_socket, [&](const std::error_code& error) {
                if (error) {
                    server_failure = std::make_exception_ptr(std::system_error(error));
                    server_done.notify();
                    return;
                }
                asio::async_write(server_socket, asio::buffer(response_wire), [&](const std::error_code& write_error, std::size_t) {
                    if (write_error) {
                        server_failure = std::make_exception_ptr(std::system_error(write_error));
                    }
                    server_done.notify();
                });
            });
            {
                const std::string client_url = "http://127.0.0.1:" + std::to_string(acceptor.local_endpoint().port());
                ruvia::http_client client(worker.attachment_.loop(), {.base_url_ = client_url}, {.result_budget_ = {.max_retained_bytes_ = expected.size()}});
                auto operation = [&]() -> ruvia::task<void> {
                    auto send = client.executor().get("/").send();
                    auto response = unwrap_client(co_await std::move(send));
                    auto bytes_value = unwrap_client(co_await response.bytes());
                    const auto* storage = bytes_value.bytes().data();
                    retained.emplace(std::move(bytes_value));
                    EXPECT_EQ(retained->bytes().data(), storage);
                    co_await server_done.wait();
                    if (server_failure != nullptr) {
                        std::rethrow_exception(server_failure);
                    }
                    EXPECT_EQ(retained->size(), expected.size());
                    co_await client.shutdown();
                };
                run_operation(worker, io, operation);
            }
        }
    }

    std::atomic_bool contents_matched{false};
    std::thread destroyer([bytes = std::move(*retained), expected = std::move(expected), &contents_matched]() {
        const auto actual = bytes.bytes();
        const auto wanted = std::as_bytes(std::span(expected.data(), expected.size()));
        contents_matched.store(actual.size() == wanted.size() && std::equal(actual.begin(), actual.end(), wanted.begin()), std::memory_order_release);
    });
    destroyer.join();
    EXPECT_TRUE(contents_matched.load(std::memory_order_acquire));
}

TEST(Ruvia, client_moved_body_keeps_its_budget_until_the_owner_is_destroyed) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    std::string payload(96 * 1024 + 13, 'x');
    payload.front() = '\0';
    payload.back() = '\xff';
    loopback_response_server server(io, worker.worker_, {payload, payload});
    server.start();
    auto operation = [&]() -> ruvia::task<void> {
        const std::string url = "http://127.0.0.1:" + std::to_string(server.port());
        ruvia::http_client client(worker.attachment_.loop(), ruvia::http_client_config{.base_url_ = url}, {.result_budget_ = {.max_retained_bytes_ = payload.size()}});
        auto response = unwrap_client(co_await client.executor().get("/first").send());
        auto body = unwrap_client(co_await response.bytes());
        const auto view = body.text();
        std::optional retained(std::move(body));
        EXPECT_TRUE(body.empty());
        EXPECT_EQ(view.data(), retained->text().data());
        EXPECT_EQ(view, payload);
        auto blocked = unwrap_client(co_await client.executor().get("/blocked").send());
        bool exceeded = false;
        try {
            (void)unwrap_client(co_await blocked.bytes());
        } catch (const ruvia::http_client_error& error) {
            exceeded = error.code() == ruvia::make_error_code(ruvia::http_client_errc::result_budget_exceeded);
        }
        EXPECT_TRUE(exceeded);
        retained.reset();
        // The failed collection must leave both streaming and collection
        // available, without returning the consumed prefix a second time.
        const auto prefix = unwrap_client(co_await blocked.body().read_text()).value();
        const auto remaining = std::string_view(payload).substr(prefix.size());
        EXPECT_EQ(prefix, std::string_view(payload).substr(0, prefix.size()));
        auto collected = unwrap_client(co_await blocked.bytes(remaining.size()));
        const auto suffix = std::move(collected).take_bytes();
        EXPECT_TRUE(std::ranges::equal(suffix, std::as_bytes(std::span(remaining))));
        EXPECT_TRUE(unwrap_client(blocked.body().verify_complete()));
        co_await client.shutdown();
        co_await server.wait();
    };
    run_operation(worker, io, operation);
}

TEST(Ruvia, client_text_and_json_hold_the_shared_result_budget_until_released) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    constexpr std::string_view input = R"("abc")";
    loopback_response_server server(io, worker.worker_, {input, input, input});
    server.start();
    const auto operation = [&]() -> ruvia::task<void> {
        const auto url = "http://127.0.0.1:" + std::to_string(server.port());
        ruvia::http_client client(worker.loop_, ruvia::http_client_config{.base_url_ = url}, {.result_budget_ = {.max_retained_bytes_ = input.size()}});
        auto json_response = unwrap_client(co_await client.executor().get("/json").send());
        std::optional json(unwrap_client(co_await json_response.json<ruvia::model_string>()));
        auto text_response = unwrap_client(co_await client.executor().get("/text").send());
        const auto blocked_text = co_await text_response.bytes();
        EXPECT_FALSE(blocked_text.has_value());
        if (!blocked_text) {
            EXPECT_EQ(blocked_text.error().code(), ruvia::make_error_code(ruvia::http_client_errc::result_budget_exceeded));
        }
        EXPECT_EQ(json->value().view(), "abc");
        json.reset();
        std::optional text(unwrap_client(co_await text_response.bytes()));
        auto bytes_response = unwrap_client(co_await client.executor().get("/bytes").send());
        const auto blocked_bytes = co_await bytes_response.bytes();
        EXPECT_FALSE(blocked_bytes.has_value());
        if (!blocked_bytes) {
            EXPECT_EQ(blocked_bytes.error().code(), ruvia::make_error_code(ruvia::http_client_errc::result_budget_exceeded));
        }
        EXPECT_EQ(text->text(), input);
        text.reset();
        const auto bytes = unwrap_client(co_await bytes_response.bytes());
        EXPECT_EQ(bytes.text(), input);
        co_await client.shutdown();
        co_await server.wait();
    };
    run_operation(worker, io, operation);
}

TEST(Ruvia, client_result_budget_rejects_zero_limit_at_client_startup) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    bool rejected_at_client_startup = false;
    try {
        ruvia::http_client client(worker.attachment_.loop(), {.base_url_ = "http://127.0.0.1"}, {.result_budget_ = {.max_retained_bytes_ = 0}});
    } catch (const std::invalid_argument&) {
        rejected_at_client_startup = true;
    }
    EXPECT_TRUE(rejected_at_client_startup);
}

TEST(Ruvia, http_client_connect_failure_message_is_utf8) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    // Bound but not listening: connections are refused, and no other process
    // can claim the port meanwhile.
    asio::ip::tcp::acceptor unavailable(io);
    unavailable.open(asio::ip::tcp::v4());
    unavailable.bind({asio::ip::tcp::v4(), 0});
    const std::string config_url = "http://127.0.0.1:" + std::to_string(unavailable.local_endpoint().port());
    ruvia::http_client_config config{.base_url_ = config_url};
    // Windows retries a refused loopback connect for about two seconds.
    config.connect_timeout_ = std::chrono::seconds(20);
    config.acquire_timeout_ = std::chrono::seconds(20);
    config.request_timeout_ = std::chrono::seconds(20);
    ruvia::http_client client(worker.attachment_.loop(), config);
    std::optional<std::error_code> code;
    std::string message{};
    auto operation = [&]() -> ruvia::task<void> {
        try {
            (void)unwrap_client(co_await client.executor().get("/").send());
        } catch (const ruvia::http_client_error& error) {
            code = error.code();
            message = error.what();
        }
        co_await client.shutdown();
    };
    run_operation(worker, io, operation);
    EXPECT_TRUE(code == ruvia::make_error_code(ruvia::http_client_errc::connect_failed));
    EXPECT_TRUE(!message.empty());
    // The OS describes the refusal in the user's language; the text must be
    // UTF-8 whatever the system code page is, so it can travel in a JSON or
    // text/plain; charset=UTF-8 body. The strict JSON parser rejects ill-formed
    // UTF-8, and the message holds no characters that need escaping.
    EXPECT_TRUE(message.find_first_of("\"\\") == std::string::npos);
    const auto decoded = std::move(ruvia::parse_json<ruvia::model_string>(std::string("\"") + message + "\"")).value();
    EXPECT_EQ(decoded.view(), std::string_view(message));
}

TEST(Ruvia, http_client_upload_exchange_owns_chunks_and_trailers_and_drives_continue) {
    constexpr std::string_view trailer_name = "X-End";
    constexpr auto max_trailer_value = ruvia::max_http_header_bytes - trailer_name.size() - std::string_view(": \r\n\r\n").size();
    for (const auto mode : {upload_peer::mode_type::chunked, upload_peer::mode_type::known_length, upload_peer::mode_type::continue_, upload_peer::mode_type::continue_timeout}) {
        decltype(auto) io = ruvia::test::new_test_io_context();
        test_worker worker(io);
        upload_peer peer(io, worker.worker_, mode);
        const std::string config_url = "http://127.0.0.1:" + std::to_string(peer.port());
        ruvia::http_client_config config{.base_url_ = config_url};
        config.request_timeout_ = std::chrono::seconds(3);
        ruvia::http_client client(worker.attachment_.loop(), config);
        peer.start();
        auto operation = [&]() -> ruvia::task<void> {
            const bool known = mode == upload_peer::mode_type::known_length;
            const bool expect_continue = mode == upload_peer::mode_type::continue_ || mode == upload_peer::mode_type::continue_timeout;
            auto exchange_value = unwrap_client(co_await client.executor().request("POST", "/upload").upload({.content_length_ = known ? std::optional<ruvia::http_content_length>{6} : std::nullopt, .expectation_ = expect_continue ? ruvia::http_client_request_expectation::continue_ : ruvia::http_client_request_expectation::none, .max_chunk_bytes_ = 3, .continue_timeout_ = std::chrono::milliseconds(20)}));
            {
                auto cold = exchange_value.body().write("bad");
            }
            {
                auto cold = exchange_value.response();
            }
            bool too_large = false;
            try {
                auto rejected = exchange_value.body().write("four");
            } catch (const std::length_error&) {
                too_large = true;
            }
            EXPECT_TRUE(too_large);
            std::string input{"abc"};
            auto first = exchange_value.body().write(input);
            auto second = exchange_value.body().write(std::vector<std::byte>{std::byte{'d'}, std::byte{0}, std::byte{0xff}});
            input.assign("xxx");
            std::string trailer_value{"retained"};
            if (mode == upload_peer::mode_type::chunked) {
                trailer_value.resize(max_trailer_value, 'v');
            }
            const std::array fields_value{ruvia::http_header_view{trailer_name, trailer_value}};
            auto ending = exchange_value.body().finish(known ? std::span<const ruvia::http_header_view>{} : std::span<const ruvia::http_header_view>(fields_value));
            trailer_value.assign("changed");
            auto receiving = exchange_value.response();
            auto receiving_overlap = exchange_value.response();
            auto receiving_again = exchange_value.response();
            std::optional<ruvia::http_client_response> received;
            bool response_overlap_rejected = false;
            ruvia::task_group receivers(worker.worker_);
            const auto receive = [&]() -> ruvia::task<void> {
                received.emplace(unwrap_client(co_await std::move(receiving)));
            };
            const auto reject_response_overlap = [&]() -> ruvia::task<void> {
                try {
                    auto duplicate = unwrap_client(co_await std::move(receiving_overlap));
                } catch (const std::logic_error&) {
                    response_overlap_rejected = true;
                }
            };
            receivers.spawn(receive());
            receivers.spawn(reject_response_overlap());
            ruvia::task_group writers(worker.worker_);
            const auto write_first = [&]() -> ruvia::task<void> {
                check_client(co_await std::move(first));
            };
            writers.spawn(write_first());
            bool write_overlap_rejected = false;
            bool end_overlap_rejected = false;
            try {
                check_client(co_await exchange_value.body().write("bad"));
            } catch (const std::logic_error&) {
                write_overlap_rejected = true;
            }
            try {
                check_client(co_await exchange_value.body().finish());
            } catch (const std::logic_error&) {
                end_overlap_rejected = true;
            }
            co_await writers.join();
            EXPECT_TRUE(write_overlap_rejected && end_overlap_rejected);
            auto moved = std::move(exchange_value);
            check_client(co_await std::move(second));
            check_client(co_await std::move(ending));
            EXPECT_TRUE(moved.body().complete());
            co_await receivers.join();
            EXPECT_TRUE(response_overlap_rejected);
            bool transferred_twice = false;
            try {
                auto duplicate = unwrap_client(co_await std::move(receiving_again));
            } catch (const std::logic_error&) {
                transferred_twice = true;
            }
            EXPECT_TRUE(transferred_twice);
            auto& response = *received;
            auto bytes_value = unwrap_client(co_await response.bytes(16));
            EXPECT_EQ(bytes_value.text(), "ok");
            const auto informational = response.informational_responses();
            EXPECT_EQ(informational.size(), mode == upload_peer::mode_type::continue_ ? upload_peer::early_hint_count + 1 : std::size_t{0});
            if (mode == upload_peer::mode_type::continue_ && informational.size() == upload_peer::early_hint_count + 1) {
                for (std::size_t i = 0; i < upload_peer::early_hint_count; ++i) {
                    EXPECT_EQ(informational[i].status().value(), std::uint16_t{103});
                    const auto& fields = informational[i].headers();
                    EXPECT_EQ(fields.size(), std::size_t{1});
                    if (fields.size() == 1) {
                        EXPECT_EQ(fields[0].value(), "</asset>; rel=preload");
                    }
                }
                EXPECT_EQ(informational.back().status().value(), std::uint16_t{100});
            }
            co_await peer.wait();
            EXPECT_EQ(peer.body_, std::string("abcd\0\xff", 6));
            const auto received_trailer = peer.trailers_.field(trailer_name);
            if (mode == upload_peer::mode_type::chunked) {
                const auto value = received_trailer.value_or("");
                EXPECT_EQ(value.size(), max_trailer_value);
                EXPECT_TRUE(value.starts_with("retained"));
                EXPECT_EQ(value.find_first_not_of('v', std::string_view("retained").size()), std::string_view::npos);
            } else {
                EXPECT_EQ(received_trailer, known ? std::nullopt : std::optional<std::string_view>("retained"));
            }
            EXPECT_TRUE((peer.head_.find("Expect: 100-continue") != std::string::npos) == expect_continue);
            co_await client.shutdown();
        };
        run_operation(worker, io, operation);
    }
}

TEST(Ruvia, http1_small_upload_completes_with_a_bounded_response_budget) {
    for (const auto mode : {upload_peer::mode_type::known_length, upload_peer::mode_type::chunked}) {
        const bool known = mode == upload_peer::mode_type::known_length;
        decltype(auto) io = ruvia::test::new_test_io_context();
        test_worker worker(io);
        upload_peer peer(io, worker.worker_, mode);
        const std::string config_url = "http://127.0.0.1:" + std::to_string(peer.port());
        ruvia::http_client_config config{.base_url_ = config_url};
        config.max_response_bytes_ = 1024;
        // Completing a six-byte upload (with or without trailers) must not
        // require a header-section-sized buffer from the response budget.
        ruvia::http_client client(worker.attachment_.loop(), config, {.result_budget_ = {.max_retained_bytes_ = 4096, .max_in_flight_bytes_ = 32 * 1024}});
        peer.start();
        auto operation = [&]() -> ruvia::task<void> {
            std::exception_ptr failure;
            try {
                auto exchange = unwrap_client(co_await client.executor().post("/upload").upload({.content_length_ = known ? std::optional<ruvia::http_content_length>{6} : std::nullopt, .max_chunk_bytes_ = 3}));
                check_client(co_await exchange.body().write("abc"));
                check_client(co_await exchange.body().write("def"));
                const std::array<ruvia::http_header_view, 1> trailers{{{"X-End", "retained"}}};
                check_client(co_await exchange.body().finish(known ? std::span<const ruvia::http_header_view>{} : std::span<const ruvia::http_header_view>(trailers)));
                EXPECT_TRUE(exchange.body().complete());
                auto response = unwrap_client(co_await exchange.response());
                EXPECT_TRUE(response.status() == ruvia::http_status::ok);
                auto bytes = unwrap_client(co_await response.bytes(16));
                EXPECT_EQ(bytes.text(), "ok");
            } catch (...) {
                failure = std::current_exception();
            }
            co_await client.shutdown();
            if (failure) {
                peer.stop();
            }
            try {
                co_await peer.wait();
            } catch (...) {
                if (!failure) {
                    failure = std::current_exception();
                }
            }
            if (failure) {
                std::rethrow_exception(failure);
            }
            EXPECT_EQ(peer.body_, "abcdef");
            EXPECT_TRUE(peer.trailers_.field("x-end") == (known ? std::nullopt : std::optional<std::string_view>("retained")));
        };
        run_operation(worker, io, operation);
    }
}

TEST(Ruvia, http_client_response_failure_stops_a_waiting_upload_writer) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    loopback_response_server server(io, worker.worker_, {}, std::chrono::milliseconds::zero(), true);
    const std::string config_url = "http://127.0.0.1:" + std::to_string(server.port());
    ruvia::http_client_config config{.base_url_ = config_url};
    config.request_timeout_ = std::chrono::seconds(3);
    ruvia::http_client client(worker.attachment_.loop(), config);
    server.start();
    auto operation = [&]() -> ruvia::task<void> {
        auto exchange = unwrap_client(co_await client.executor().post("/upload").upload());
        bool response_failed = false;
        try {
            (void)unwrap_client(co_await exchange.response());
        } catch (const ruvia::http_client_error&) {
            response_failed = true;
        }
        EXPECT_TRUE(response_failed);
        co_await client.shutdown();
        co_await server.wait();
    };
    run_operation(worker, io, operation);
}

TEST(Ruvia, http_client_tunnel_claims_output_when_started_and_retires_after_abort) {
    for (const bool aborting : {false, true}) {
        decltype(auto) io = ruvia::test::new_test_io_context();
        test_worker worker(io);
        asio::ip::tcp::acceptor acceptor(io, {asio::ip::tcp::v4(), 0});
        ruvia::worker_signal peer_done(worker.worker_);
        std::exception_ptr peer_failure;
        std::string received{};
        const auto serve = [&]() -> asio::awaitable<void> {
            auto socket = co_await acceptor.async_accept(asio::use_awaitable);
            asio::streambuf head;
            co_await asio::async_read_until(socket, head, "\r\n\r\n", asio::use_awaitable);
            constexpr std::string_view accepted = "HTTP/1.1 200 Connection Established\r\n\r\n";
            co_await asio::async_write(socket, asio::buffer(accepted), asio::use_awaitable);
            if (!aborting) {
                co_await asio::async_read(socket, asio::dynamic_buffer(received), asio::transfer_exactly(6), asio::use_awaitable);
                co_await asio::async_write(socket, asio::buffer(received), asio::use_awaitable);
            }
            std::array<char, 64> discarded;
            std::error_code error;
            while (co_await socket.async_read_some(asio::buffer(discarded), asio::redirect_error(asio::use_awaitable, error))) {
            }
            if (error != asio::error::eof && error != asio::error::connection_reset) {
                throw std::system_error(error);
            }
        };
        asio::co_spawn(io, serve(), [&](std::exception_ptr failure) {
            peer_failure = failure;
            peer_done.notify();
        });
        const std::string config_url = "http://127.0.0.1:" + std::to_string(acceptor.local_endpoint().port());
        ruvia::http_client_config config{.base_url_ = config_url};
        config.request_timeout_ = std::chrono::seconds(3);
        ruvia::http_client client(worker.attachment_.loop(), config);
        auto operation = [&]() -> ruvia::task<void> {
            auto result = unwrap_client(co_await client.executor().connect("target.test:443").open());
            auto* tunnel = result.tunnel();
            EXPECT_TRUE(tunnel != nullptr);
            if (tunnel == nullptr) {
                co_return;
            }
            unsigned datagram_adapters_rejected = 0;
            try {
                auto datagrams = tunnel->stream().datagrams();
                static_cast<void>(datagrams);
            } catch (const std::logic_error&) {
                ++datagram_adapters_rejected;
            }
            try {
                auto udp = tunnel->stream().udp();
                static_cast<void>(udp);
            } catch (const std::logic_error&) {
                ++datagram_adapters_rejected;
            }
            EXPECT_EQ(datagram_adapters_rejected, 2U);
            EXPECT_TRUE(tunnel->status() == ruvia::http_status::ok);
            std::string input{"abc"};
            auto first = tunnel->stream().write(input);
            auto second = tunnel->stream().write("def");
            auto ending = tunnel->stream().finish();
            auto reading = tunnel->stream().read();
            auto reading_again = tunnel->stream().read();
            input.assign("changed");
            bool first_cancelled = false;
            ruvia::task_group writers(worker.worker_);
            const auto send_first = [&]() -> ruvia::task<void> {
                try {
                    co_await std::move(first);
                } catch (const ruvia::http_client_error&) {
                    first_cancelled = true;
                }
            };
            writers.spawn(send_first());
            if (aborting) {
                tunnel->stream().abort();
                co_await writers.join();
                EXPECT_TRUE(first_cancelled);
                unsigned cancelled = 0;
                try {
                    co_await std::move(second);
                } catch (const ruvia::http_client_error&) {
                    ++cancelled;
                }
                try {
                    co_await std::move(ending);
                } catch (const ruvia::http_client_error&) {
                    ++cancelled;
                }
                EXPECT_EQ(cancelled, 2U);
            } else {
                unsigned rejected = 0;
                try {
                    co_await tunnel->stream().write("bad");
                } catch (const std::logic_error&) {
                    ++rejected;
                }
                try {
                    co_await tunnel->stream().finish();
                } catch (const std::logic_error&) {
                    ++rejected;
                }
                co_await writers.join();
                EXPECT_EQ(rejected, 2U);
                EXPECT_TRUE(!first_cancelled);
                co_await std::move(second);
                co_await std::move(ending);
                std::string echoed{};
                if (const auto bytes_value = co_await std::move(reading)) {
                    echoed.append(reinterpret_cast<const char*>(bytes_value->data()), bytes_value->size());
                }
                if (const auto bytes_value = co_await std::move(reading_again)) {
                    echoed.append(reinterpret_cast<const char*>(bytes_value->data()), bytes_value->size());
                }
                while (const auto bytes_value = co_await tunnel->stream().read()) {
                    echoed.append(reinterpret_cast<const char*>(bytes_value->data()), bytes_value->size());
                }
                EXPECT_EQ(echoed, "abcdef");
                co_await tunnel->stream().finish();
                auto cold_read = tunnel->stream().read();
                auto cold_text = tunnel->stream().read_text();
                auto owner = std::move(result).take_tunnel();
                owner.reset();
                co_await client.shutdown();
                EXPECT_THROW((void)co_await std::move(cold_read), std::logic_error);
                EXPECT_THROW((void)co_await std::move(cold_text), std::logic_error);
            }
            co_await peer_done.wait();
            if (peer_failure) {
                std::rethrow_exception(peer_failure);
            }
            co_await client.shutdown();
        };
        run_operation(worker, io, operation);
        if (!aborting) {
            EXPECT_EQ(received, "abcdef");
        }
    }
}

TEST(Ruvia, http_client_upload_exchange_preserves_early_final_response_and_stops_upload) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    upload_peer peer(io, worker.worker_, upload_peer::mode_type::early_final);
    const std::string client_url = "http://127.0.0.1:" + std::to_string(peer.port());
    std::optional<ruvia::http_client> client(std::in_place, worker.attachment_.loop(), ruvia::http_client_config{.base_url_ = client_url});
    peer.start();
    auto operation = [&]() -> ruvia::task<void> {
        auto exchange_value = unwrap_client(co_await client->executor().request("POST", "/upload").upload({.expectation_ = ruvia::http_client_request_expectation::continue_}));
        auto cold_empty = exchange_value.body().write("");
        auto cold_end = exchange_value.body().finish();
        auto response = unwrap_client(co_await exchange_value.response());
        EXPECT_EQ(response.status().value(), std::uint16_t{413});
        bool cancelled = false;
        try {
            check_client(co_await exchange_value.body().write("rejected"));
        } catch (const ruvia::http_client_error& error) {
            cancelled = error.code() == std::make_error_code(std::errc::operation_canceled);
        }
        EXPECT_TRUE(cancelled);
        for (auto* pending : {&cold_empty, &cold_end}) {
            std::error_code error;
            try {
                check_client(co_await std::move(*pending));
            } catch (const ruvia::http_client_error& stopped) {
                error = stopped.code();
            }
            EXPECT_EQ(error, std::errc::operation_canceled);
        }
        EXPECT_FALSE(exchange_value.body().complete());
        auto bytes_value = unwrap_client(co_await response.bytes(16));
        EXPECT_EQ(bytes_value.text(), "no");
        co_await peer.wait();
        co_await client->shutdown();
        client.reset();
        // The response domain keeps the exchange's output signals alive after
        // client destruction, including the stopped, unfinished upload path.
        EXPECT_EQ(response.status().value(), std::uint16_t{413});
        EXPECT_EQ(bytes_value.text(), "no");
    };
    run_operation(worker, io, operation);
}

namespace early_upload_response_tests {
void exercise_early_response_during_upload(upload_peer::mode_type mode) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    upload_peer peer(io, worker.worker_, mode);
    const std::string config_url = "http://127.0.0.1:" + std::to_string(peer.port());
    ruvia::http_client_config config{.base_url_ = config_url};
    config.max_response_bytes_ = 1024;
    config.request_timeout_ = std::chrono::seconds(3);
    ruvia::http_client client(worker.attachment_.loop(), config);
    peer.start();
    auto operation = [&]() -> ruvia::task<void> {
        constexpr std::size_t upload_size = 8 * 1024 * 1024;
        auto exchange = unwrap_client(co_await client.executor().post("/upload").upload({.max_chunk_bytes_ = upload_size}));
        std::string upload(upload_size, 'u');
        bool upload_failed = false;
        ruvia::task_group writers(worker.worker_);
        const auto write = [&]() -> ruvia::task<void> {
            try {
                check_client(co_await exchange.body().write(upload));
            } catch (const ruvia::http_client_error&) {
                upload_failed = true;
            }
        };
        writers.spawn(write());
        auto response = unwrap_client(co_await exchange.response());
        EXPECT_EQ(response.status().value(), std::uint16_t{413});
        co_await writers.join();
        EXPECT_TRUE(upload_failed);
        if (mode == upload_peer::mode_type::early_final_while_uploading) {
            // Let the transport write observe the peer close before resuming
            // response body consumption.
            (void)co_await ruvia::sleep_for(worker.worker_, std::chrono::milliseconds(100));
        }
        std::size_t response_bytes = 0;
        while (const auto chunk = unwrap_client(co_await response.body().read())) {
            response_bytes += chunk->size();
            EXPECT_TRUE(std::all_of(chunk->begin(), chunk->end(), [](std::byte value) {
                return value == std::byte{'r'};
            }));
        }
        EXPECT_EQ(response_bytes, upload_peer::rejected_body_size);
        EXPECT_TRUE(unwrap_client(response.body().verify_complete()));
        peer.release_response();
        co_await peer.wait();
        EXPECT_TRUE(client.executor().stats().plaintext_bytes_sent_ >= peer.head_.size() + peer.uploaded_bytes_);
        co_await client.shutdown();
    };
    run_operation(worker, io, operation);
}
}  // namespace early_upload_response_tests
using namespace early_upload_response_tests;

TEST(Ruvia, http_client_early_response_stops_upload_and_preserves_body) {
    exercise_early_response_during_upload(upload_peer::mode_type::early_final_orderly_while_uploading);
}

#if !defined(_WIN32)
TEST(Ruvia, http_client_upload_write_failure_preserves_complete_early_response) {
    exercise_early_response_during_upload(upload_peer::mode_type::early_final_while_uploading);
}
#endif

}  // namespace response_body_lifecycle_test
