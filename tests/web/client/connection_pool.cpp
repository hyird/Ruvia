#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <initializer_list>
#include <limits>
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
#include <asio/post.hpp>
#include <asio/read.hpp>
#include <asio/read_until.hpp>
#include <asio/redirect_error.hpp>
#include <asio/steady_timer.hpp>
#include <asio/streambuf.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>
#include <tl/expected.hpp>

#include "content_decoding_fixture.h"
#include "http_client_fixture.h"
#include "http_server_fixture.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/event_loop.h"
#include "ruvia/http1_chunked_body.h"
#include "ruvia/http1_server_response.h"
#include "ruvia/http_client.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_connect_udp.h"
#include "ruvia/http_header.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/stop_token.h"
#include "ruvia/streaming.h"
#include "ruvia/task.h"
#include "ruvia/task_scope.h"
#include "ruvia/worker_runtime.h"
#include "ruvia/worker_signal.h"
#include "worker_task_fixture.h"

namespace connection_pool_test {
using namespace ruvia::http_client_test;

template <typename value_type>
[[nodiscard]] value_type unwrap_client(tl::expected<value_type, ruvia::http_client_failure> result) {
    if (!result) {
        const auto& error = result.error();
        throw ruvia::http_client_error(error.code(), error.message(), error.status(), error.connection_info(), error.request_written(), error.redirect_hops());
    }
    return *std::move(result);
}

inline void check_client(tl::expected<void, ruvia::http_client_failure> result) {
    if (!result) {
        const auto& error = result.error();
        throw ruvia::http_client_error(error.code(), error.message(), error.status(), error.connection_info(), error.request_written(), error.redirect_hops());
    }
}

// Answers one request per connection with the next scripted response head and
// records every request head.
class scripted_head_peer final {
public:
    scripted_head_peer(asio::io_context& io, const ruvia::worker_ref& worker_value, std::initializer_list<std::string_view> heads) :
        acceptor_(io, {asio::ip::tcp::v4(), std::uint16_t{0}}),
        deadline_(io),
        done_(worker_value),
        heads_(heads.begin(), heads.end()),
        io_(io) {}

    [[nodiscard]] std::uint16_t port() const {
        return acceptor_.local_endpoint().port();
    }

    void start() {
        deadline_.expires_after(std::chrono::seconds(5));
        deadline_.async_wait([this](const std::error_code& error) {
            if (!error) {
                std::error_code ignored;
                acceptor_.close(ignored);
            }
        });
        asio::co_spawn(io_, serve(), [this](std::exception_ptr failure) {
            failure_ = std::move(failure);
            complete_ = true;
            deadline_.cancel();
            done_.notify();
        });
    }

    [[nodiscard]] ruvia::task<void> wait() {
        while (!complete_) {
            co_await done_.wait();
        }
        if (failure_) {
            std::rethrow_exception(failure_);
        }
    }

    std::vector<std::string> requests_{};

private:
    asio::awaitable<void> serve() {
        for (const auto& head : heads_) {
            auto socket = co_await acceptor_.async_accept(asio::use_awaitable);
            auto& request = requests_.emplace_back();
            co_await asio::async_read_until(socket, asio::dynamic_buffer(request), "\r\n\r\n", asio::use_awaitable);
            co_await asio::async_write(socket, asio::buffer(head), asio::use_awaitable);
        }
    }

    asio::ip::tcp::acceptor acceptor_;
    asio::steady_timer deadline_;
    ruvia::worker_signal done_;
    std::vector<std::string> heads_{};
    asio::io_context& io_;
    std::exception_ptr failure_;
    bool complete_{false};
};

TEST(Ruvia, http_client_construction_on_stopping_worker_rejects_stop_registration) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::event_loop_attachment attachment(io, {.blocking_pool_ = nullptr});
    const auto loop = attachment.loop();
    attachment.request_stop();

    const ruvia::http_client_config config{.base_url_ = "http://127.0.0.1:1"};
    EXPECT_THROW((void)ruvia::http_client(loop, config), std::runtime_error);
    attachment.run();
}

// A response on a connection that is not reused completes even when trailing
// bytes arrive with it: they are discarded with the connection, not parsed.
TEST(Ruvia, http1_response_on_a_closing_connection_discards_trailing_bytes) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    scripted_head_peer peer(io, worker.worker_, {"HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: 5\r\n\r\nhelloXjunk", "HTTP/1.1 407 Proxy Authentication Required\r\nContent-Length: 6\r\n\r\ndeniedHTTP/1.1 200 OK\r\n\r\n"});
    peer.start();
    const std::string config_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(peer.port())));
    auto config = local_http_client_config(config_url);
    config.request_timeout_ = std::chrono::seconds(3);
    ruvia::http_client client(worker.attachment_.loop(), config);
    auto operation = [&]() -> ruvia::task<void> {
        {
            auto response = unwrap_client(co_await client.ref().get("/closing").send());
            const auto bytes_value = unwrap_client(co_await response.bytes());
            EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(bytes_value.bytes().data()), bytes_value.size()), "hello");
        }
        {
            auto result = unwrap_client(co_await client.ref().connect("target.test:443").open());
            auto* response = result.response();
            EXPECT_TRUE(response != nullptr);
            if (response != nullptr) {
                EXPECT_EQ(response->status().value(), std::uint16_t{407});
                const auto bytes_value = unwrap_client(co_await response->bytes());
                EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(bytes_value.bytes().data()), bytes_value.size()), "denied");
            }
        }
        co_await peer.wait();
        EXPECT_EQ(client.ref().stats().failed_requests_, std::size_t{0});
        co_await client.shutdown();
    };
    run_operation(worker, io, operation);
}

TEST(Ruvia, http1_client_reuses_connection_after_buffering_redirect_with_empty_fragment) {
    using namespace http_client_pool_test;
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    scripted_origin origin(io, worker.worker_);
    asio::ip::tcp::socket socket(io);
    // Transparent content decoding makes the redirect body fully buffered
    // before the policy runs, regardless of where the socket reads split.
    const auto encoded = ruvia::test::gzip_compress("moved");
    ASSERT_FALSE(encoded.empty());
    const auto redirect = "HTTP/1.1 302 Found\r\nLocation: /landed?view=brief#\r\nContent-Encoding: gzip\r\nContent-Length: " + std::to_string(encoded.size()) + "\r\n\r\n" + encoded;
    origin.watch(socket.lowest_layer());
    const auto serve = [&]() -> asio::awaitable<void> {
        co_await origin.acceptor().async_accept(socket, asio::use_awaitable);
        origin.stop_accepting();
        constexpr std::array request_lines{
            std::string_view("GET /start HTTP/1.1\r\n"),
            std::string_view("GET /middle HTTP/1.1\r\n"),
            std::string_view("GET /landed?view=brief HTTP/1.1\r\n"),
        };
        const std::array replies{
            std::string_view("HTTP/1.1 302 Found\r\nLocation: /middle#section\r\nContent-Length: 0\r\n\r\n"),
            std::string_view(redirect),
            std::string_view("HTTP/1.1 200 OK\r\nContent-Length: 6\r\nConnection: close\r\n\r\nlanded"),
        };
        std::string input;
        for (std::size_t index = 0; index < request_lines.size(); ++index) {
            const auto size = co_await asio::async_read_until(socket, asio::dynamic_buffer(input), "\r\n\r\n", asio::use_awaitable);
            EXPECT_TRUE(input.starts_with(request_lines[index]));
            input.erase(0, size);
            co_await asio::async_write(socket, asio::buffer(replies[index]), asio::use_awaitable);
        }
    };
    origin.start(serve());

    const auto url = "http://127.0.0.1:" + std::to_string(origin.port());
    ruvia::http_client client(worker.loop_, {.base_url_ = url, .connection_limits_ = {.max_open_ = 1}, .request_timeout_ = std::chrono::seconds(2), .versions_ = {.http2_ = false}});
    ruvia::task_scope requests(worker.worker_);
    run_operation(worker, io, [&]() -> ruvia::task<void> {
        co_await run_against(client, origin, requests, [&]() -> ruvia::task<void> {
            auto request = client.ref().get("/start");
            std::size_t hops = 0;
            request.on_redirect([&](const ruvia::http_client_redirect_hop& hop, ruvia::stop_token stop) -> ruvia::task<bool> {
                EXPECT_FALSE(hop.cross_origin());
                if (++hops == 2) {
                    const auto delay = co_await ruvia::sleep_for(worker.worker_, std::chrono::milliseconds(1), stop);
                    EXPECT_EQ(hop.source_url(), url + "/middle#section");
                    EXPECT_EQ(hop.target_url(), url + "/landed?view=brief#");
                    EXPECT_EQ(hop.target(), "/landed?view=brief");
                    co_return delay == ruvia::sleep_status::elapsed;
                }
                co_return true;
            });
            auto response = unwrap_client(co_await std::move(request).send());
            EXPECT_EQ(hops, 2U);
            EXPECT_EQ(response.status(), ruvia::http_status::ok);
            EXPECT_TRUE(response.connection_info().reused_);
            const auto body = unwrap_client(co_await response.bytes());
            EXPECT_EQ(body.text(), "landed");
        });
    });
}

TEST(Ruvia, http1_client_reuses_connection_after_head_and_get_of_the_same_representation) {
    using namespace http_client_pool_test;
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    scripted_origin origin(io, worker.worker_);
    asio::ip::tcp::socket socket(io);
    origin.watch(socket);
    const auto serve = [&]() -> asio::awaitable<void> {
        co_await origin.acceptor().async_accept(socket, asio::use_awaitable);
        origin.stop_accepting();
        constexpr std::array<std::string_view, 3> request_lines{
            "HEAD /guide HTTP/1.1\r\n",
            "GET /guide HTTP/1.1\r\n",
            "GET /summary HTTP/1.1\r\n",
        };
        constexpr std::array<std::string_view, 3> replies{
            "HTTP/1.1 200 OK\r\nContent-Length: 6\r\nContent-Type: text/plain\r\nETag: \"guide-v1\"\r\n\r\n",
            "HTTP/1.1 200 OK\r\nContent-Length: 6\r\nContent-Type: text/plain\r\nETag: \"guide-v1\"\r\n\r\nguide\n",
            "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nContent-Type: application/json\r\nETag: \"summary-v2\"\r\n\r\n{}",
        };
        std::string input;
        for (std::size_t index = 0; index < replies.size(); ++index) {
            const auto size = co_await asio::async_read_until(socket, asio::dynamic_buffer(input), "\r\n\r\n", asio::use_awaitable);
            EXPECT_TRUE(input.starts_with(request_lines[index])) << input;
            input.erase(0, size);
            co_await asio::async_write(socket, asio::buffer(replies[index]), asio::use_awaitable);
        }
    };
    origin.start(serve());

    const auto url = "http://127.0.0.1:" + std::to_string(origin.port());
    ruvia::http_client client(worker.loop_, {.base_url_ = url, .connection_limits_ = {.max_open_ = 1}, .request_timeout_ = std::chrono::seconds(2), .versions_ = {.http2_ = false}});
    ruvia::task_scope requests(worker.worker_);
    const auto operation = [&]() -> ruvia::task<void> {
        const auto origin_ref = client.ref();
        auto head = unwrap_client(co_await origin_ref.head("/guide").send());
        EXPECT_EQ(head.status(), ruvia::http_status::ok);
        EXPECT_FALSE(head.connection_info().reused_);
        const auto connection_id = head.connection_info().id_;
        EXPECT_EQ(head.framing(), ruvia::http_client_response_framing::none);
        const auto head_complete = head.body().verify_complete();
        EXPECT_TRUE(head_complete.has_value() && *head_complete);

        auto guide = unwrap_client(co_await origin_ref.get("/guide").send());
        EXPECT_EQ(guide.status(), ruvia::http_status::ok);
        EXPECT_TRUE(guide.connection_info().reused_);
        EXPECT_EQ(guide.connection_info().id_, connection_id);
        EXPECT_EQ(guide.framing(), ruvia::http_client_response_framing::fixed_length);
        const auto guide_body = unwrap_client(co_await guide.bytes());
        EXPECT_EQ(guide_body.text(), "guide\n");

        auto summary = unwrap_client(co_await origin_ref.get("/summary").send());
        EXPECT_EQ(summary.status(), ruvia::http_status::ok);
        EXPECT_TRUE(summary.connection_info().reused_);
        EXPECT_EQ(summary.connection_info().id_, connection_id);
        EXPECT_EQ(summary.content_length(), 2U);
        EXPECT_EQ(summary.header("Content-Type"), "application/json");
        EXPECT_EQ(summary.header("ETag"), "\"summary-v2\"");
        const auto summary_body = unwrap_client(co_await summary.bytes());
        EXPECT_EQ(summary_body.text(), "{}");

        // Reusing the connection for another representation must not change
        // the metadata of the retained HEAD and GET responses.
        for (const auto* response : {&head, &guide}) {
            EXPECT_EQ(response->content_length(), 6U);
            EXPECT_EQ(response->header("Content-Type"), "text/plain");
            EXPECT_EQ(response->header("ETag"), "\"guide-v1\"");
        }
        EXPECT_FALSE(unwrap_client(co_await head.body().read()).has_value());
    };
    run_operation(worker, io, [&]() -> ruvia::task<void> {
        co_await run_against(client, origin, requests, operation);
    });
}

TEST(Ruvia, http_client_retries_only_idempotent_requests_after_a_reused_connection_fails_before_its_response) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    asio::ip::tcp::acceptor acceptor(io, {asio::ip::make_address("127.0.0.1"), 0});
    unsigned connections = 0;
    unsigned retried_requests = 0;
    unsigned non_idempotent_requests = 0;
    std::exception_ptr peer_failure;
    ruvia::worker_signal peer_done(worker.worker_);
    bool peer_finished = false;
    const auto read_request = [](asio::ip::tcp::socket& socket) -> asio::awaitable<void> {
        asio::streambuf request;
        co_await asio::async_read_until(socket, request, "\r\n\r\n", asio::use_awaitable);
    };
    const auto answer = [](asio::ip::tcp::socket& socket, std::string_view body, std::string_view connection) -> asio::awaitable<void> {
        const std::string response = std::move(std::string("HTTP/1.1 200 OK\r\nContent-Length: ").append(std::to_string(body.size()))) + "\r\nConnection: " + std::string(connection) + "\r\n\r\n" + std::string(body);
        co_await asio::async_write(socket, asio::buffer(response), asio::use_awaitable);
    };
    const auto serve = [&]() -> asio::awaitable<void> {
        auto first = co_await acceptor.async_accept(asio::use_awaitable);
        ++connections;
        co_await read_request(first);
        co_await answer(first, "prime", "keep-alive");
        co_await read_request(first);
        ++retried_requests;
        std::error_code ignored;
        first.close(ignored);

        std::error_code accept_error;
        auto second = co_await acceptor.async_accept(asio::redirect_error(asio::use_awaitable, accept_error));
        if (accept_error == asio::error::operation_aborted) {
            co_return;
        }
        if (accept_error) {
            throw std::system_error(accept_error);
        }
        ++connections;
        co_await read_request(second);
        ++retried_requests;
        co_await answer(second, "retried", "keep-alive");
        co_await read_request(second);
        ++non_idempotent_requests;
        acceptor.close(ignored);
        second.close(ignored);
    };
    asio::co_spawn(io, serve(), [&](std::exception_ptr failure) {
        peer_failure = failure;
        peer_finished = true;
        peer_done.notify();
    });
    const std::string config_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(acceptor.local_endpoint().port())));
    auto config = local_http_client_config(config_url);
    config.connection_limits_.max_open_ = 1;
    config.request_timeout_ = std::chrono::seconds(3);
    ruvia::http_client client(worker.attachment_.loop(), config);
    auto operation = [&]() -> ruvia::task<void> {
        const acceptor_closer closer{acceptor};
        auto first = unwrap_client(co_await client.ref().get("/prime").send());
        const auto first_body = unwrap_client(co_await first.bytes());
        EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(first_body.bytes().data()), first_body.size()), "prime");

        std::optional<std::string> retry_body;
        try {
            auto response = unwrap_client(co_await client.ref().get("/retry").send());
            const auto bytes_value = unwrap_client(co_await response.bytes());
            retry_body.emplace(reinterpret_cast<const char*>(bytes_value.bytes().data()), bytes_value.size());
        } catch (const ruvia::http_client_error&) {
            std::error_code ignored;
            acceptor.close(ignored);
        }
        std::optional<std::error_code> post_failure;
        if (retry_body.has_value()) {
            try {
                (void)unwrap_client(co_await client.ref().request("POST", "/post").send());
            } catch (const ruvia::http_client_error& error) {
                post_failure = error.code();
            }
        }
        while (!peer_finished) {
            co_await peer_done.wait();
        }
        if (peer_failure) {
            std::rethrow_exception(peer_failure);
        }
        EXPECT_TRUE(retry_body == std::optional<std::string>(std::string("retried")));
        EXPECT_TRUE(post_failure == ruvia::make_error_code(ruvia::http_client_errc::io_error));
        const auto stats = client.ref().stats();
        EXPECT_EQ(stats.completed_requests_, std::size_t{2});
        EXPECT_EQ(stats.failed_requests_, std::size_t{1});
        co_await client.shutdown();
    };
    run_operation(worker, io, operation);
    EXPECT_EQ(connections, 2U);
    EXPECT_EQ(retried_requests, 2U);
    EXPECT_EQ(non_idempotent_requests, 1U);
}

TEST(Ruvia, http_client_abandoned_queued_request_is_never_written) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    asio::ip::tcp::acceptor acceptor(io, {asio::ip::make_address("127.0.0.1"), 0});
    std::vector<std::string> request_lines{};
    std::exception_ptr peer_failure;
    ruvia::worker_signal peer_done(worker.worker_);
    bool peer_finished = false;
    const auto serve = [&]() -> asio::awaitable<void> {
        auto socket = co_await acceptor.async_accept(asio::use_awaitable);
        std::string buffered{};
        for (unsigned index = 0; index != 2; ++index) {
            const auto head_bytes = co_await asio::async_read_until(socket, asio::dynamic_buffer(buffered), "\r\n\r\n", asio::use_awaitable);
            request_lines.emplace_back(std::string_view(buffered).substr(0, buffered.find("\r\n")));
            buffered.erase(0, head_bytes);
            if (!request_lines.back().starts_with("GET ")) {
                co_return;
            }
            if (index == 0) {
                // Keep the only slot leased while the queued request is abandoned.
                asio::steady_timer delay(socket.get_executor(), std::chrono::milliseconds(100));
                co_await delay.async_wait(asio::use_awaitable);
            }
            constexpr std::string_view response = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok";
            co_await asio::async_write(socket, asio::buffer(response), asio::use_awaitable);
        }
    };
    asio::co_spawn(io, serve(), [&](std::exception_ptr failure) {
        peer_failure = failure;
        peer_finished = true;
        peer_done.notify();
    });
    const std::string config_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(acceptor.local_endpoint().port())));
    auto config = local_http_client_config(config_url);
    config.connection_limits_.max_open_ = 1;
    config.request_timeout_ = std::chrono::seconds(3);
    ruvia::http_client client(worker.attachment_.loop(), config);
    auto operation = [&]() -> ruvia::task<void> {
        const acceptor_closer closer{acceptor};
        ruvia::task_scope first(worker.worker_);
        const auto send_first = [&]() -> ruvia::task<void> {
            auto response = unwrap_client(co_await client.ref().get("/first").send());
            (void)unwrap_client(co_await response.bytes());
        };
        first.spawn(send_first());
        {
            auto abandoned = unwrap_client(co_await client.ref().request("POST", "/abandoned").upload({}));
            // Let the request driver queue behind the leased slot.
            for (unsigned turn = 0; turn != 4; ++turn) {
                (void)co_await ruvia::async_asio([&io](auto done) {
                    asio::post(io, [done = std::move(done)]() mutable {
                        done(std::error_code{});
                    });
                });
            }
        }
        co_await first.join();
        auto response = unwrap_client(co_await client.ref().get("/third").send());
        const auto bytes_value = unwrap_client(co_await response.bytes());
        EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(bytes_value.bytes().data()), bytes_value.size()), "ok");
        while (!peer_finished) {
            co_await peer_done.wait();
        }
        if (peer_failure) {
            std::rethrow_exception(peer_failure);
        }
        co_await client.shutdown();
    };
    run_operation(worker, io, operation);
    EXPECT_EQ(request_lines.size(), std::size_t{2});
    if (request_lines.size() == 2) {
        EXPECT_EQ(request_lines[0], "GET /first HTTP/1.1");
        EXPECT_EQ(request_lines[1], "GET /third HTTP/1.1");
    }
}

// Dropping an exchange whose connection is still being established cancels
// that connect: the slot frees at once instead of after connect_timeout_.
TEST(Ruvia, http_client_abandoned_request_cancels_its_connect_in_progress) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    asio::ip::tcp::acceptor acceptor(io, {asio::ip::make_address("127.0.0.1"), 0});
    std::exception_ptr peer_failure;
    bool peer_finished = false;
    ruvia::worker_signal peer_done(worker.worker_);
    // Accepts TCP but never answers the TLS ClientHello, so the client's
    // connect stays in progress until its connect_timeout_ or a cancellation.
    const auto serve = [&]() -> asio::awaitable<void> {
        auto socket = co_await acceptor.async_accept(asio::use_awaitable);
        std::array<char, 1024> input{};
        std::error_code error;
        while (co_await socket.async_read_some(asio::buffer(input), asio::redirect_error(asio::use_awaitable, error))) {
        }
    };
    asio::co_spawn(io, serve(), [&](std::exception_ptr failure) {
        peer_failure = failure;
        peer_finished = true;
        peer_done.notify();
    });
    const std::string client_url = std::move(std::string("https://127.0.0.1:").append(std::to_string(acceptor.local_endpoint().port())));
    ruvia::http_client_config config{.base_url_ = client_url, .connection_limits_ = {.max_open_ = 1}, .connect_timeout_ = std::chrono::seconds(5), .request_timeout_ = std::chrono::seconds(10)};
    ruvia::http_client client(worker.attachment_.loop(), config);
    auto operation = [&]() -> ruvia::task<void> {
        const acceptor_closer closer{acceptor};
        {
            auto abandoned = unwrap_client(co_await client.ref().request("POST", "/abandoned").upload({}));
            // Let the driver reach the TLS handshake.
            (void)co_await ruvia::sleep_for(worker.worker_, std::chrono::milliseconds(100));
            const auto stats = client.ref().stats();
            EXPECT_EQ(stats.in_flight_requests_ + stats.buffered_requests_, std::size_t{1});
        }
        const auto started = std::chrono::steady_clock::now();
        for (;;) {
            const auto stats = client.ref().stats();
            if (stats.in_flight_requests_ + stats.buffered_requests_ == 0) {
                break;
            }
            if (std::chrono::steady_clock::now() - started > std::chrono::seconds(2)) {
                throw std::runtime_error("abandoned connect kept its pool slot leased");
            }
            (void)co_await ruvia::sleep_for(worker.worker_, std::chrono::milliseconds(10));
        }
        EXPECT_EQ(client.ref().stats().failed_requests_, std::size_t{1});
        while (!peer_finished) {
            co_await peer_done.wait();
        }
        if (peer_failure) {
            std::rethrow_exception(peer_failure);
        }
        co_await client.shutdown();
    };
    run_operation(worker, io, operation);
}

// RFC 9110 §7.5 permits the final response to finish before its request. A
// persistent final response does not cancel content that was already released.
TEST(Ruvia, http_client_finishes_upload_after_an_early_persistent_response_before_reusing_connection) {
    enum class release_mode : std::uint8_t { immediate,
        continued,
        timed_out,
        submillisecond_timeout };
    for (const auto mode : {release_mode::immediate, release_mode::continued, release_mode::timed_out, release_mode::submillisecond_timeout}) {
        const bool expect_continue = mode != release_mode::immediate;
        const bool timeout_release = mode == release_mode::timed_out || mode == release_mode::submillisecond_timeout;
        for (const bool known_length : {false, true}) {
            decltype(auto) io = ruvia::test::new_test_io_context();
            test_worker worker(io);
            asio::ip::tcp::acceptor acceptor(io, {asio::ip::make_address("127.0.0.1"), 0});
            std::exception_ptr peer_failure;
            bool peer_finished = false;
            ruvia::worker_signal peer_done(worker.worker_);
            std::string request_body{};
            ruvia::http_request_trailers request_trailers;
            std::string next_request{};
            const auto serve = [&]() -> asio::awaitable<void> {
                auto socket = co_await acceptor.async_accept(asio::use_awaitable);
                std::string buffered{};
                const auto head_bytes = co_await asio::async_read_until(socket, asio::dynamic_buffer(buffered), "\r\n\r\n", asio::use_awaitable);
                buffered.erase(0, head_bytes);
                if (timeout_release) {
                    if (buffered.empty()) {
                        co_await asio::async_read(socket, asio::dynamic_buffer(buffered), asio::transfer_at_least(1), asio::use_awaitable);
                    }
                }
                std::string response{};
                if (expect_continue && !timeout_release) {
                    response += "HTTP/1.1 100 Continue\r\n\r\n";
                }
                response += "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok";
                co_await asio::async_write(socket, asio::buffer(response), asio::use_awaitable);
                if (known_length) {
                    if (buffered.size() < 3) {
                        co_await asio::async_read(socket, asio::dynamic_buffer(buffered), asio::transfer_exactly(3 - buffered.size()), asio::use_awaitable);
                    }
                    request_body.assign(buffered.data(), 3);
                    buffered.erase(0, 3);
                } else {
                    ruvia::http1_chunked_body_decoder decoder;
                    for (;;) {
                        const auto decoded = decoder.decode(buffered);
                        if (decoded.holds<ruvia::http1_chunk_decode_failure>()) {
                            throw std::runtime_error("invalid upload chunk framing");
                        }
                        if (const auto* chunk = decoded.get_if<ruvia::decode_output>()) {
                            request_body.append(chunk->text());
                        }
                        const bool complete = decoded.holds<ruvia::http1_chunk_decode_complete>();
                        if (complete && request_trailers.append_received(decoder.extract_trailers()) != ruvia::http_request_trailer_status::accepted) {
                            throw std::runtime_error("invalid upload trailers");
                        }
                        buffered.erase(0, decoded.consumed_bytes());
                        if (complete) {
                            break;
                        }
                        if (decoded.holds<ruvia::decode_need_input>()) {
                            co_await asio::async_read(socket, asio::dynamic_buffer(buffered), asio::transfer_at_least(1), asio::use_awaitable);
                        }
                    }
                }
                const auto next_head_bytes = co_await asio::async_read_until(socket, asio::dynamic_buffer(buffered), "\r\n\r\n", asio::use_awaitable);
                next_request.assign(buffered.data(), next_head_bytes);
                constexpr std::string_view final_response = "HTTP/1.1 200 OK\r\nContent-Length: 4\r\nConnection: close\r\n\r\nnext";
                co_await asio::async_write(socket, asio::buffer(final_response), asio::use_awaitable);
            };
            asio::co_spawn(io, serve(), [&](std::exception_ptr failure) {
                peer_failure = failure;
                peer_finished = true;
                peer_done.notify();
            });
            const std::string config_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(acceptor.local_endpoint().port())));
            auto config = local_http_client_config(config_url);
            config.connection_limits_.max_open_ = 1;
            config.request_timeout_ = std::chrono::seconds(3);
            ruvia::http_client client(worker.attachment_.loop(), config);
            auto operation = [&]() -> ruvia::task<void> {
                const acceptor_closer closer{acceptor};
                ruvia::http_client_upload_config upload{.content_length_ = known_length ? std::optional<ruvia::http_content_length>{3} : std::nullopt, .expectation_ = expect_continue ? ruvia::http_client_request_expectation::continue_ : ruvia::http_client_request_expectation::none, .continue_timeout_ = std::chrono::duration<std::uint64_t, std::milli>{std::numeric_limits<std::uint64_t>::max()}};
                if (timeout_release) {
                    upload.continue_timeout_ = mode == release_mode::submillisecond_timeout ? std::chrono::microseconds(1) : std::chrono::microseconds(20000);
                }
                auto exchange = unwrap_client(co_await client.ref().request("POST", "/early").upload(upload));
                if (timeout_release) {
                    check_client(co_await exchange.body().write("a"));
                }
                auto response = unwrap_client(co_await exchange.response());
                EXPECT_EQ(response.status().value(), std::uint16_t{200});
                const auto early_body = unwrap_client(co_await response.bytes());
                EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(early_body.bytes().data()), early_body.size()), "ok");
                const auto early_complete = response.body().verify_complete();
                EXPECT_TRUE(early_complete.has_value() && *early_complete);
                EXPECT_TRUE(!exchange.body().complete());
                EXPECT_EQ(client.ref().stats().in_flight_requests_, std::size_t{1});
                check_client(co_await exchange.body().write(timeout_release ? "bc" : "abc"));
                const ruvia::http_header_view trailers[] = {{"X-End", "retained"}};
                check_client(co_await exchange.body().finish(known_length ? std::span<const ruvia::http_header_view>{} : std::span<const ruvia::http_header_view>(trailers)));
                auto next = unwrap_client(co_await client.ref().get("/next").send());
                const auto next_body = unwrap_client(co_await next.bytes());
                EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(next_body.bytes().data()), next_body.size()), "next");
                while (!peer_finished) {
                    co_await peer_done.wait();
                }
                if (peer_failure) {
                    std::rethrow_exception(peer_failure);
                }
                co_await client.shutdown();
            };
            run_operation(worker, io, operation);
            EXPECT_EQ(request_body, "abc");
            EXPECT_TRUE(request_trailers.field("x-end") == (known_length ? std::nullopt : std::optional<std::string_view>("retained")));
            ruvia::http1_server_request_parser parsed;
            const auto next_head = parsed.parse(next_request);
            EXPECT_TRUE(next_head.holds<ruvia::decode_complete>());
            EXPECT_EQ(parsed.request().method(), "GET");
            EXPECT_EQ(parsed.request().target(), "/next");
        }
    }
}

TEST(Ruvia, http1_client_empty_writes_leave_early_response_and_producer_end_independent) {
    using ruvia::http_client_test::http_client_pool_test::scripted_origin;
    for (const bool known_zero : {false, true}) {
        SCOPED_TRACE(known_zero);
        decltype(auto) io = ruvia::test::new_test_io_context();
        test_worker worker(io);
        scripted_origin origin(io, worker.worker_);
        asio::ip::tcp::socket socket(io);
        origin.watch(socket);
        const auto serve = [&]() -> asio::awaitable<void> {
            co_await origin.acceptor().async_accept(socket, asio::use_awaitable);
            std::string input;
            const auto head_bytes = co_await asio::async_read_until(socket, asio::dynamic_buffer(input), "\r\n\r\n", asio::use_awaitable);
            EXPECT_TRUE(input.starts_with("POST /empty HTTP/1.1\r\n"));
            EXPECT_NE(input.find(known_zero ? "\r\nContent-Length: 0\r\n" : "\r\nTransfer-Encoding: chunked\r\n"), std::string::npos);
            input.erase(0, head_bytes);
            // RFC 9110 §§7.5, 15.3.5: a final response can be sent before
            // request content ends, and a 204 ends at its header section.
            constexpr std::string_view early = "HTTP/1.1 204 No Content\r\n\r\n";
            co_await asio::async_write(socket, asio::buffer(early), asio::use_awaitable);
            if (!known_zero) {
                // RFC 9112 §7.1: only producer finish emits the last chunk.
                constexpr std::string_view terminal = "0\r\nx-end: retained\r\n\r\n";
                const auto end_bytes = co_await asio::async_read_until(socket, asio::dynamic_buffer(input), "\r\n\r\n", asio::use_awaitable);
                EXPECT_EQ(std::string_view(input).substr(0, end_bytes), terminal);
                input.erase(0, end_bytes);
            }
            const auto next_bytes = co_await asio::async_read_until(socket, asio::dynamic_buffer(input), "\r\n\r\n", asio::use_awaitable);
            EXPECT_TRUE(input.starts_with("POST /next HTTP/1.1\r\n"));
            EXPECT_NE(std::string_view(input).substr(0, next_bytes).find("\r\nContent-Length: 0\r\n"), std::string_view::npos);
            constexpr std::string_view next = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            co_await asio::async_write(socket, asio::buffer(next), asio::use_awaitable);
        };
        origin.start(serve());
        const auto url = "http://127.0.0.1:" + std::to_string(origin.port());
        ruvia::http_client client(worker.loop_, {.base_url_ = url, .connection_limits_ = {.max_open_ = 1}, .request_timeout_ = std::chrono::seconds(2)});
        ruvia::task_scope requests(worker.worker_);
        const auto operation = [&]() -> ruvia::task<void> {
            auto request = client.ref().post("/empty");
            if (!known_zero) {
                request.set_header("Trailer", "X-End");
            }
            auto exchange = unwrap_client(co_await std::move(request).upload({.content_length_ = known_zero ? std::optional<ruvia::http_content_length>{0} : std::nullopt, .max_chunk_bytes_ = 1}));
            auto later_empty = exchange.body().write(std::span<const std::byte>{});
            check_client(co_await exchange.body().write(""));
            auto response = unwrap_client(co_await exchange.response());
            EXPECT_EQ(response.status().value(), 204);
            EXPECT_EQ(response.framing(), ruvia::http_client_response_framing::none);
            EXPECT_FALSE(unwrap_client(co_await response.body().read()).has_value());
            EXPECT_TRUE(exchange.body().writable());
            EXPECT_FALSE(exchange.body().complete());
            check_client(co_await std::move(later_empty));
            const std::array trailers{ruvia::http_header_view{"X-End", "retained"}};
            check_client(co_await exchange.body().finish(known_zero ? std::span<const ruvia::http_header_view>{} : std::span<const ruvia::http_header_view>{trailers}));
            EXPECT_TRUE(exchange.body().complete());
            auto next = unwrap_client(co_await client.ref().post("/next").body("").send());
            EXPECT_EQ(next.connection_info().id_, response.connection_info().id_);
            EXPECT_EQ(next.framing(), ruvia::http_client_response_framing::fixed_length);
            EXPECT_TRUE(unwrap_client(co_await next.bytes(0)).empty());
            const auto next_complete = next.body().verify_complete();
            EXPECT_TRUE(next_complete.has_value() && *next_complete);
        };
        run_operation(worker, io, [&]() -> ruvia::task<void> {
            co_await ruvia::http_client_test::http_client_pool_test::run_against(client, origin, requests, operation);
        });
    }
}

TEST(Ruvia, http_client_abandoned_upload_cancels_its_retained_incomplete_response) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    asio::ip::tcp::acceptor acceptor(io, {asio::ip::make_address("127.0.0.1"), 0});
    std::exception_ptr peer_failure;
    bool peer_finished = false;
    ruvia::worker_signal peer_done(worker.worker_);
    const auto serve = [&]() -> asio::awaitable<void> {
        auto socket = co_await acceptor.async_accept(asio::use_awaitable);
        asio::streambuf request;
        co_await asio::async_read_until(socket, request, "\r\n\r\n", asio::use_awaitable);
        constexpr std::string_view head = "HTTP/1.1 200 OK\r\nContent-Length: 1\r\n\r\n";
        co_await asio::async_write(socket, asio::buffer(head), asio::use_awaitable);
        std::array<char, 1> input;
        std::error_code error;
        const auto bytes = co_await socket.async_read_some(asio::buffer(input), asio::redirect_error(asio::use_awaitable, error));
        if (bytes != 0 || (error != asio::error::eof && error != asio::error::connection_reset)) {
            throw std::runtime_error("abandoned HTTP/1 upload did not close");
        }
        auto next_socket = co_await acceptor.async_accept(asio::use_awaitable);
        asio::streambuf next_request;
        co_await asio::async_read_until(next_socket, next_request, "\r\n\r\n", asio::use_awaitable);
        constexpr std::string_view next_response = "HTTP/1.1 200 OK\r\nContent-Length: 4\r\nConnection: close\r\n\r\nnext";
        co_await asio::async_write(next_socket, asio::buffer(next_response), asio::use_awaitable);
    };
    asio::co_spawn(io, serve(), [&](std::exception_ptr failure) {
        peer_failure = failure;
        peer_finished = true;
        peer_done.notify();
    });
    const std::string config_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(acceptor.local_endpoint().port())));
    auto config = local_http_client_config(config_url);
    config.connection_limits_.max_open_ = 1;
    // A broken abandonment path fails as timeout rather than hanging the suite.
    config.request_timeout_ = std::chrono::seconds(1);
    ruvia::http_client client(worker.attachment_.loop(), config);
    auto operation = [&]() -> ruvia::task<void> {
        const acceptor_closer closer{acceptor};
        std::optional<ruvia::http_client_response> response;
        {
            auto exchange = unwrap_client(co_await client.ref().post("/abandoned").upload({.content_length_ = 6}));
            response.emplace(unwrap_client(co_await exchange.response()));
            const auto initial_complete = response->body().verify_complete();
            EXPECT_TRUE(initial_complete.has_value() && !*initial_complete);
        }
        bool cancelled = false;
        try {
            (void)unwrap_client(co_await response->bytes());
        } catch (const ruvia::http_client_error& error) {
            cancelled = error.code() == std::make_error_code(std::errc::operation_canceled);
        }
        EXPECT_TRUE(cancelled);
        auto next = unwrap_client(co_await client.ref().get("/next").send());
        const auto next_body = unwrap_client(co_await next.bytes());
        EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(next_body.bytes().data()), next_body.size()), "next");
        while (!peer_finished) {
            co_await peer_done.wait();
        }
        if (peer_failure) {
            std::rethrow_exception(peer_failure);
        }
        co_await client.shutdown();
    };
    run_operation(worker, io, operation);
}

TEST(Ruvia, http_client_bounds_unfinished_upload_after_response_body_completion) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    asio::ip::tcp::acceptor acceptor(io, {asio::ip::make_address("127.0.0.1"), 0});
    std::exception_ptr peer_failure;
    bool peer_finished = false;
    bool first_closed = false;
    ruvia::worker_signal peer_done(worker.worker_);
    const auto serve = [&]() -> asio::awaitable<void> {
        auto socket = co_await acceptor.async_accept(asio::use_awaitable);
        asio::streambuf request;
        co_await asio::async_read_until(socket, request, "\r\n\r\n", asio::use_awaitable);
        constexpr std::string_view response = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok";
        co_await asio::async_write(socket, asio::buffer(response), asio::use_awaitable);
        std::array<char, 256> input{};
        std::error_code error;
        while (co_await socket.async_read_some(asio::buffer(input), asio::redirect_error(asio::use_awaitable, error))) {
        }
        if (error != asio::error::eof && error != asio::error::connection_reset) {
            throw std::system_error(error);
        }
        first_closed = true;
        peer_done.notify();
        auto next_socket = co_await acceptor.async_accept(asio::use_awaitable);
        asio::streambuf next_request;
        co_await asio::async_read_until(next_socket, next_request, "\r\n\r\n", asio::use_awaitable);
        constexpr std::string_view next_response = "HTTP/1.1 200 OK\r\nContent-Length: 4\r\nConnection: close\r\n\r\nnext";
        co_await asio::async_write(next_socket, asio::buffer(next_response), asio::use_awaitable);
    };
    asio::co_spawn(io, serve(), [&](std::exception_ptr failure) {
        peer_failure = failure;
        peer_finished = true;
        first_closed = true;
        peer_done.notify();
    });
    const std::string config_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(acceptor.local_endpoint().port())));
    auto config = local_http_client_config(config_url);
    config.request_timeout_ = std::chrono::milliseconds(100);
    config.connection_limits_.max_open_ = 1;
    ruvia::http_client client(worker.attachment_.loop(), config);
    auto operation = [&]() -> ruvia::task<void> {
        const acceptor_closer closer{acceptor};
        auto exchange = unwrap_client(co_await client.ref().request("POST", "/unfinished").upload({}));
        auto response = unwrap_client(co_await exchange.response());
        (void)unwrap_client(co_await response.bytes());
        while (!first_closed) {
            co_await peer_done.wait();
        }
        if (peer_failure) {
            std::rethrow_exception(peer_failure);
        }
        bool stopped = false;
        try {
            check_client(co_await exchange.body().write("late"));
        } catch (const ruvia::http_client_error& error) {
            stopped = error.code() == std::make_error_code(std::errc::operation_canceled);
        }
        EXPECT_TRUE(stopped);
        auto next = unwrap_client(co_await client.ref().get("/after-timeout").send());
        const auto next_body = unwrap_client(co_await next.bytes());
        EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(next_body.bytes().data()), next_body.size()), "next");
        EXPECT_EQ(client.ref().stats().failed_requests_, std::size_t{1});
        while (!peer_finished) {
            co_await peer_done.wait();
        }
        if (peer_failure) {
            std::rethrow_exception(peer_failure);
        }
        co_await client.shutdown();
        EXPECT_TRUE(!unwrap_client(co_await response.body().read_text()).has_value());
        const auto completed = response.body().verify_complete();
        EXPECT_TRUE(completed.has_value() && *completed);
    };
    run_operation(worker, io, operation);
}

// A transport failure while the response body is still arriving is the real
// cause of the exchange failure, even though the writer sees it first and its
// cleanup cancels the receiver's read; it is reported as such, not as a
// cancellation. The response body is left unread so the receiver sits in the
// backpressure wait without a read in flight and only the upload observes the reset.
TEST(Ruvia, http_client_reports_upload_transport_failure_during_response_body) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    asio::ip::tcp::acceptor acceptor(io, {asio::ip::make_address("127.0.0.1"), 0});
    std::exception_ptr peer_failure;
    bool peer_finished = false;
    ruvia::worker_signal peer_done(worker.worker_);
    const auto serve = [&]() -> asio::awaitable<void> {
        auto socket = co_await acceptor.async_accept(asio::use_awaitable);
        asio::streambuf request;
        co_await asio::async_read_until(socket, request, "\r\n\r\n", asio::use_awaitable);
        constexpr std::string_view response = "HTTP/1.1 200 OK\r\nContent-Length: 1000\r\n\r\n0123456789012345678901234567890123456789";
        co_await asio::async_write(socket, asio::buffer(response), asio::use_awaitable);
        std::array<char, 4096> input{};
        std::size_t received = 0;
        while (received < 64 * 1024) {
            received += co_await socket.async_read_some(asio::buffer(input), asio::use_awaitable);
        }
        // SO_LINGER 0 turns close() into a reset the client's next write observes.
        socket.set_option(asio::socket_base::linger(true, 0));
        socket.close();
    };
    asio::co_spawn(io, serve(), [&](std::exception_ptr failure) {
        peer_failure = failure;
        peer_finished = true;
        peer_done.notify();
    });
    const std::string config_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(acceptor.local_endpoint().port())));
    auto config = local_http_client_config(config_url);
    config.max_response_bytes_ = 16;
    config.connection_limits_.max_open_ = 1;
    ruvia::http_client client(worker.attachment_.loop(), config);
    auto operation = [&]() -> ruvia::task<void> {
        const acceptor_closer closer{acceptor};
        auto exchange = unwrap_client(co_await client.ref().request("POST", "/reset").upload({}));
        auto response = unwrap_client(co_await exchange.response());
        EXPECT_TRUE(response.status() == ruvia::http_status::ok);
        const std::string chunk(16 * 1024, 'u');
        std::optional<std::error_code> upload_error;
        for (int i = 0; i < 1024 && !upload_error.has_value(); ++i) {
            try {
                check_client(co_await exchange.body().write(chunk));
            } catch (const ruvia::http_client_error& error) {
                upload_error = error.code();
            }
        }
        EXPECT_TRUE(upload_error.has_value());
        if (upload_error.has_value()) {
            EXPECT_TRUE(*upload_error == ruvia::make_error_code(ruvia::http_client_errc::io_error));
        }
        while (!peer_finished) {
            co_await peer_done.wait();
        }
        if (peer_failure) {
            std::rethrow_exception(peer_failure);
        }
        co_await client.shutdown();
    };
    run_operation(worker, io, operation);
}

TEST(Ruvia, http_capsule_client_retains_payloads_across_reads_and_rejects_truncated_frames) {
    for (const bool truncated : {false, true}) {
        decltype(auto) io = ruvia::test::new_test_io_context();
        test_worker worker(io);
        asio::ip::tcp::acceptor acceptor(io, {asio::ip::tcp::v4(), 0});
        ruvia::worker_signal peer_done(worker.worker_);
        std::exception_ptr peer_failure;
        std::string first_payload(128 * 1024 + 17, 'a');
        first_payload[4095] = '\0';
        first_payload[8192] = '\xff';
        const std::string second_payload(4096, 'b');
        std::string wire{"HTTP/1.1 200 Connection Established\r\n\r\n"};
        const auto append_capsule = [&](std::uint64_t type, std::string_view payload) {
            std::array<std::byte, 16> header;
            const auto encoded = ruvia::encode_http_capsule_header(header, type, payload.size());
            wire.append(ruvia::as_chars(std::span<const std::byte>(header)).data(), encoded.value());
            wire.append(payload);
        };
        append_capsule(17, first_payload);
        append_capsule(18, second_payload);
        if (truncated) {
            wire.pop_back();
        } else {
            append_capsule(19, {});
        }
        const auto serve = [&]() -> asio::awaitable<void> {
            auto socket = co_await acceptor.async_accept(asio::use_awaitable);
            asio::streambuf head;
            co_await asio::async_read_until(socket, head, "\r\n\r\n", asio::use_awaitable);
            co_await asio::async_write(socket, asio::buffer(wire), asio::use_awaitable);
            socket.shutdown(asio::ip::tcp::socket::shutdown_send);
        };
        asio::co_spawn(io, serve(), [&](std::exception_ptr failure) {
            peer_failure = failure;
            peer_done.notify();
        });
        const std::string client_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(acceptor.local_endpoint().port())));
        ruvia::http_client client(worker.attachment_.loop(), local_http_client_config(client_url));
        auto operation = [&]() -> ruvia::task<void> {
            auto result = unwrap_client(co_await client.ref().connect("target.test:443").open());
            if (result.tunnel() == nullptr) {
                throw std::runtime_error("expected an accepted tunnel");
            }
            std::optional<ruvia::http_capsule> retained;
            {
                auto stream = result.tunnel()->stream().capsules();
                retained = co_await stream.read();
                EXPECT_TRUE(retained && retained->type() == 17 && retained->text() == first_payload);
                bool rejected = false;
                try {
                    auto second = co_await stream.read();
                    EXPECT_TRUE(second && second->type() == 18 && second->text() == second_payload);
                    auto empty = co_await stream.read();
                    EXPECT_TRUE(empty && empty->type() == 19 && empty->text().empty());
                    EXPECT_TRUE(!(co_await stream.read()));
                    co_await stream.finish();
                } catch (const std::runtime_error&) {
                    rejected = true;
                }
                EXPECT_EQ(rejected, truncated);
            }
            EXPECT_TRUE(retained && retained->text() == first_payload);
            retained.reset();
            co_await client.shutdown();
            co_await peer_done.wait();
            if (peer_failure) {
                std::rethrow_exception(peer_failure);
            }
        };
        run_operation(worker, io, operation);
    }
}

// RFC 6265 section 5.4: stored and configured cookies belong to the fixed
// origin. A CONNECT-UDP tunnel to another authority carries none of them, and
// that authority's Set-Cookie does not enter the origin's jar.
TEST(Ruvia, http_client_scopes_cookies_to_the_origin_authority_for_tunnels) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    scripted_head_peer peer(io, worker.worker_,
        {"HTTP/1.1 407 Proxy Authentication Required\r\nSet-Cookie: tunnel=other\r\nContent-Length: 0\r\n"
         "Connection: close\r\n\r\n",
            "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"});
    const std::string config_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(peer.port())));
    auto config = local_http_client_config(config_url);
    config.cookies_ = {{"sid", "secret"}};
    config.received_cookies_ = ruvia::http_client_received_cookie_policy::retain_and_send;
    config.request_timeout_ = std::chrono::seconds(3);
    ruvia::http_client client(worker.attachment_.loop(), config);
    peer.start();
    auto operation = [&]() -> ruvia::task<void> {
        const std::array fields{ruvia::http_header_view{"Capsule-Protocol", "?1"}};
        auto result = unwrap_client(co_await client.ref().connect("proxy.test:8443").protocol("connect-udp").target("/.well-known/masque/udp/target.test/53/").append_headers(fields).open());
        EXPECT_TRUE(result.tunnel() == nullptr);
        if (auto* rejected = result.response()) {
            EXPECT_EQ(rejected->status().value(), std::uint16_t{407});
            EXPECT_TRUE(unwrap_client(co_await rejected->bytes()).empty());
        }
        auto origin = unwrap_client(co_await client.ref().get("/").send());
        EXPECT_TRUE(unwrap_client(co_await origin.bytes()).empty());
        co_await peer.wait();
        EXPECT_EQ(peer.requests_.size(), std::size_t{2});
        if (peer.requests_.size() == 2) {
            EXPECT_TRUE(peer.requests_[0].find("secret") == std::string::npos);
            EXPECT_TRUE(peer.requests_[1].find("sid=secret") != std::string::npos);
            EXPECT_TRUE(peer.requests_[1].find("tunnel=other") == std::string::npos);
        }
        co_await client.shutdown();
    };
    run_operation(worker, io, operation);
}

TEST(Ruvia, http_client_preserves_headers_when_cookie_merging_changes_the_wire_count) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    constexpr std::string_view reply = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
    scripted_head_peer peer(io, worker.worker_, {reply, reply});
    const auto url = "http://127.0.0.1:" + std::to_string(peer.port());
    auto config = local_http_client_config(url);
    config.user_agent_ = "automatic-agent";
    ruvia::http_client client(worker.attachment_.loop(), config);
    std::array<ruvia::http_header_view, 20> cookie_fields;
    cookie_fields.fill({"Cookie", "client=1"});
    std::array<ruvia::http_header_view, 20> ordered_fields;
    ordered_fields.fill({"X-Order", "middle"});
    ordered_fields.front() = {"X-Order", "first"};
    ordered_fields.back() = {"X-Order", "last"};
    peer.start();
    const auto operation = [&]() -> ruvia::task<void> {
        for (const bool wide : {false, true}) {
            auto request = client.ref().get("/");
            request.append_headers(cookie_fields).set_header("User-Agent", "caller-agent");
            if (wide) {
                request.append_headers(ordered_fields);
            }
            auto response = unwrap_client(co_await std::move(request).send());
            EXPECT_TRUE(response.ok());
            EXPECT_TRUE(unwrap_client(co_await response.bytes()).empty());
        }
        co_await peer.wait();
        co_await client.shutdown();
    };
    run_operation(worker, io, operation);

    ASSERT_EQ(peer.requests_.size(), 2U);
    std::string cookies = "\r\ncookie: client=1";
    for (std::size_t i = 1; i < cookie_fields.size(); ++i) {
        cookies.append("; client=1");
    }
    cookies.append("\r\n");
    for (const auto& request : peer.requests_) {
        EXPECT_NE(request.find(cookies), std::string::npos);
        EXPECT_NE(request.find("\r\nUser-Agent: caller-agent\r\n"), std::string::npos);
        EXPECT_EQ(request.find("automatic-agent"), std::string::npos);
    }
    std::string expected_order;
    for (const auto& field : ordered_fields) {
        expected_order.append("\r\nX-Order: ").append(field.value());
    }
    expected_order.append("\r\n");
    EXPECT_NE(peer.requests_.back().find(expected_order), std::string::npos);
}

TEST(Ruvia, http_client_upload_redirect_replays_only_caller_fields_and_reselects_cookies_per_path) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    scripted_head_peer peer(io, worker.worker_, {
                                                    "HTTP/1.1 303 See Other\r\nLocation: /stage/next\r\nSet-Cookie: step=2; Path=/stage\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
                                                    "HTTP/1.1 307 Temporary Redirect\r\nLocation: /done\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
                                                    "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
                                                });
    const auto url = "http://127.0.0.1:" + std::to_string(peer.port());
    auto config = local_http_client_config(url);
    config.received_cookies_ = ruvia::http_client_received_cookie_policy::retain_and_send;
    ruvia::http_client client(worker.loop_, config);
    const std::string cookie = "client=" + std::string(512, 'x');
    peer.start();
    run_operation(worker, io, [&]() -> ruvia::task<void> {
        auto exchange = unwrap_client(co_await client.ref().post("/start").append_header("X-Order", "first").append_header("Cookie", cookie).append_header("Content-Type", "text/plain").append_header("X-Order", "last").redirects(2).upload({.expectation_ = ruvia::http_client_request_expectation::continue_}));
        auto response = unwrap_client(co_await exchange.response());
        EXPECT_TRUE(response.ok());
        EXPECT_TRUE(unwrap_client(co_await response.bytes()).empty());
        co_await peer.wait();
        co_await client.shutdown();
    });

    ASSERT_EQ(peer.requests_.size(), 3U);
    EXPECT_TRUE(peer.requests_[1].starts_with("GET /stage/next HTTP/1.1\r\n"));
    EXPECT_TRUE(peer.requests_[2].starts_with("GET /done HTTP/1.1\r\n"));
    for (std::size_t i = 0; i < peer.requests_.size(); ++i) {
        const auto& head = peer.requests_[i];
        EXPECT_NE(head.find("\r\ncookie: " + cookie + (i == 1 ? "; step=2\r\n" : "\r\n")), std::string::npos);
        EXPECT_EQ(head.find("Content-Type: text/plain\r\n") != std::string::npos, i == 0);
        const auto last = head.find("\r\nX-Order: last\r\n");
        EXPECT_NE(last, std::string::npos);
        EXPECT_LT(head.find("\r\nX-Order: first\r\n"), last);
    }
}

// read_timeout_ bounds each response read rather than the exchange: a peer
// that stops sending the head, or the body after its head, fails the response
// with timeout long before request_timeout_ and loses the connection.
TEST(Ruvia, http1_client_read_timeout_bounds_a_stalled_response_head_and_body) {
    for (const bool head_sent : {false, true}) {
        decltype(auto) io = ruvia::test::new_test_io_context();
        test_worker worker(io);
        asio::ip::tcp::acceptor acceptor(io, {asio::ip::make_address("127.0.0.1"), 0});
        bool client_closed = false;
        std::exception_ptr peer_failure;
        ruvia::worker_signal peer_done(worker.worker_);
        bool peer_finished = false;
        const auto serve = [&]() -> asio::awaitable<void> {
            auto socket = co_await acceptor.async_accept(asio::use_awaitable);
            asio::streambuf request;
            co_await asio::async_read_until(socket, request, "\r\n\r\n", asio::use_awaitable);
            if (head_sent) {
                const std::string partial("HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nab");
                co_await asio::async_write(socket, asio::buffer(partial), asio::use_awaitable);
            }
            // Stall until the client abandons the read and closes.
            std::array<char, 64> input{};
            std::error_code error;
            while (!error) {
                (void)co_await socket.async_read_some(asio::buffer(input), asio::redirect_error(asio::use_awaitable, error));
            }
            client_closed = true;
        };
        asio::co_spawn(io, serve(), [&](std::exception_ptr failure) {
            peer_failure = failure;
            peer_finished = true;
            peer_done.notify();
        });
        const std::string config_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(acceptor.local_endpoint().port())));
        auto config = local_http_client_config(config_url);
        config.read_timeout_ = std::chrono::milliseconds(100);
        config.request_timeout_ = std::chrono::seconds(20);
        ruvia::http_client client(worker.attachment_.loop(), config);
        auto operation = [&]() -> ruvia::task<void> {
            const acceptor_closer closer{acceptor};
            const auto started = std::chrono::steady_clock::now();
            std::optional<std::error_code> code;
            try {
                auto response = unwrap_client(co_await client.ref().get("/stall").send());
                EXPECT_TRUE(head_sent);
                (void)unwrap_client(co_await response.bytes());
            } catch (const ruvia::http_client_error& error) {
                code = error.code();
            }
            EXPECT_TRUE(code == std::make_error_code(std::errc::timed_out));
            EXPECT_TRUE(std::chrono::steady_clock::now() - started < std::chrono::seconds(10));
            while (!peer_finished) {
                co_await peer_done.wait();
            }
            if (peer_failure) {
                std::rethrow_exception(peer_failure);
            }
            EXPECT_TRUE(client_closed);
            co_await client.shutdown();
        };
        run_operation(worker, io, operation);
    }
}

// idle_timeout_ closes a pooled keep-alive connection that no exchange reused,
// without a request; the next request opens a new connection.
TEST(Ruvia, http1_client_idle_timeout_closes_an_unused_pooled_connection) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    asio::ip::tcp::acceptor acceptor(io, {asio::ip::make_address("127.0.0.1"), 0});
    std::optional<asio::ip::tcp::socket> idle_socket;
    asio::steady_timer guard(io);
    unsigned connections = 0;
    bool idle_closed = false;
    std::chrono::steady_clock::duration idle_for{};
    ruvia::worker_signal idle_closed_signal(worker.worker_);
    std::exception_ptr peer_failure;
    ruvia::worker_signal peer_done(worker.worker_);
    bool peer_finished = false;
    const auto serve = [&]() -> asio::awaitable<void> {
        for (const std::string_view body : {std::string_view("first"), std::string_view("second")}) {
            auto socket = co_await acceptor.async_accept(asio::use_awaitable);
            ++connections;
            asio::streambuf request;
            co_await asio::async_read_until(socket, request, "\r\n\r\n", asio::use_awaitable);
            const std::string response = std::move(std::string("HTTP/1.1 200 OK\r\nContent-Length: ").append(std::to_string(body.size()))) + "\r\n\r\n" + std::string(body);
            co_await asio::async_write(socket, asio::buffer(response), asio::use_awaitable);
            if (idle_closed) {
                continue;
            }
            // Keep the connection open; only the client's idle bound ends it.
            const auto responded = std::chrono::steady_clock::now();
            idle_socket.emplace(std::move(socket));
            std::array<char, 64> input{};
            std::error_code error;
            while (!error) {
                (void)co_await idle_socket->async_read_some(asio::buffer(input), asio::redirect_error(asio::use_awaitable, error));
            }
            idle_for = std::chrono::steady_clock::now() - responded;
            idle_closed = true;
            idle_closed_signal.notify();
        }
    };
    guard.expires_after(std::chrono::seconds(10));
    guard.async_wait([&](const std::error_code& error) {
        if (!error && idle_socket) {
            std::error_code ignored;
            idle_socket->close(ignored);
        }
    });
    asio::co_spawn(io, serve(), [&](std::exception_ptr failure) {
        peer_failure = failure;
        peer_finished = true;
        guard.cancel();
        peer_done.notify();
    });
    const std::string config_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(acceptor.local_endpoint().port())));
    auto config = local_http_client_config(config_url);
    config.connection_limits_.max_open_ = 1;
    config.idle_timeout_ = std::chrono::milliseconds(100);
    config.request_timeout_ = std::chrono::seconds(3);
    ruvia::http_client client(worker.attachment_.loop(), config);
    auto operation = [&]() -> ruvia::task<void> {
        const acceptor_closer closer{acceptor};
        for (const std::string_view expected : {std::string_view("first"), std::string_view("second")}) {
            auto response = unwrap_client(co_await client.ref().get("/idle").send());
            const auto bytes_value = unwrap_client(co_await response.bytes());
            EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(bytes_value.bytes().data()), bytes_value.size()), expected);
            while (!idle_closed) {
                co_await idle_closed_signal.wait();
            }
        }
        while (!peer_finished) {
            co_await peer_done.wait();
        }
        if (peer_failure) {
            std::rethrow_exception(peer_failure);
        }
        EXPECT_TRUE(idle_for < std::chrono::seconds(5));
        const auto stats = client.ref().stats();
        EXPECT_EQ(stats.failed_requests_, std::size_t{0});
        EXPECT_EQ(stats.idle_connections_with_pending_input_, std::size_t{0});
        co_await client.shutdown();
    };
    run_operation(worker, io, operation);
    EXPECT_EQ(connections, 2U);
}

// Pingora's idle_poll: a pooled HTTP/1 connection closes as soon as its peer
// ends it or sends unsolicited bytes, even without idle_timeout_.
TEST(Ruvia, http1_client_closes_an_idle_connection_its_peer_ended_or_wrote_to) {
    for (const bool peer_writes : {false, true}) {
        using namespace http_client_pool_test;
        decltype(auto) io = ruvia::test::new_test_io_context();
        test_worker worker(io);
        scripted_origin origin(io, worker.worker_);
        std::optional<std::chrono::steady_clock::duration> closed_after;
        const auto script = [&]() -> asio::awaitable<void> {
            auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
            origin.watch(socket.lowest_layer());
            asio::streambuf request;
            co_await asio::async_read_until(socket, request, "\r\n\r\n", asio::use_awaitable);
            constexpr std::string_view response = "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nfirst";
            co_await asio::async_write(socket, asio::buffer(response), asio::use_awaitable);
            origin.advance();
            // Lets the client pool the connection first.
            asio::steady_timer pause(socket.get_executor(), std::chrono::milliseconds(50));
            co_await pause.async_wait(asio::use_awaitable);
            const auto acted = std::chrono::steady_clock::now();
            if (peer_writes) {
                co_await asio::async_write(socket, asio::buffer(std::string_view("X")), asio::use_awaitable);
            } else {
                socket.shutdown(asio::socket_base::shutdown_send);
            }
            std::array<char, 64> input{};
            std::error_code error;
            while (!error) {
                (void)co_await socket.async_read_some(asio::buffer(input), asio::redirect_error(asio::use_awaitable, error));
            }
            if (error != asio::error::operation_aborted && error != asio::error::bad_descriptor) {
                closed_after = std::chrono::steady_clock::now() - acted;
            }
        };
        origin.start(script());
        const std::string config_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(origin.port())));
        auto config = local_http_client_config(config_url);
        config.connection_limits_.max_open_ = 1;
        config.idle_timeout_ = std::nullopt;
        config.request_timeout_ = std::chrono::seconds(3);
        ruvia::http_client client(worker.attachment_.loop(), config);
        ruvia::task_scope requests(worker.worker_);
        auto operation = [&]() -> ruvia::task<void> {
            co_await run_against(client, origin, requests, [&]() -> ruvia::task<void> {
                auto response = unwrap_client(co_await client.ref().get("/first").send());
                EXPECT_EQ(response_text(unwrap_client(co_await response.bytes())), "first");
                // The origin ends only once the client closed the connection;
                // its guard would close it after 10 seconds.
                co_await origin.join();
                EXPECT_TRUE(closed_after.has_value() && *closed_after < std::chrono::seconds(2));
                EXPECT_EQ(client.ref().stats().idle_connections_with_pending_input_, peer_writes ? std::size_t{1} : std::size_t{0});
            });
        };
        run_operation(worker, io, operation);
    }
}

TEST(Ruvia, http_client_enforces_max_in_flight_bytes_across_retained_responses) {
    using namespace http_client_pool_test;
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    scripted_origin origin(io, worker.worker_);
    const std::string body_chunk(16384, 'm');
    const auto script = [&]() -> asio::awaitable<void> {
        for (int i = 0; i < 2; ++i) {
            auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
            origin.watch(socket.lowest_layer());
            asio::streambuf request;
            co_await asio::async_read_until(socket, request, "\r\n\r\n", asio::use_awaitable);
            const std::string response = "HTTP/1.1 200 OK\r\nContent-Length: 16384\r\nConnection: close\r\n\r\n" + body_chunk;
            co_await asio::async_write(socket, asio::buffer(response), asio::use_awaitable);
        }
    };
    origin.start(script());
    const std::string config_url = "http://127.0.0.1:" + std::to_string(origin.port());
    auto config = local_http_client_config(config_url);
    ruvia::http_client client(worker.attachment_.loop(), config, {.result_budget_ = {.max_in_flight_bytes_ = 28000}});
    ruvia::task_scope requests(worker.worker_);
    auto operation = [&]() -> ruvia::task<void> {
        co_await run_against(client, origin, requests, [&]() -> ruvia::task<void> {
            // Retain the first response's unread 16 KiB body in flight, so the
            // second 16 KiB response exceeds the 28000B client-wide in-flight budget.
            auto first = unwrap_client(co_await client.ref().get("/one").send());
            EXPECT_EQ(first.status(), ruvia::http_status::ok);
            std::optional<std::error_code> second_error;
            try {
                auto second = unwrap_client(co_await client.ref().get("/two").send());
                (void)unwrap_client(co_await second.bytes());
            } catch (const ruvia::http_client_error& error) {
                second_error = error.code();
            }
            EXPECT_EQ(second_error, ruvia::make_error_code(ruvia::http_client_errc::result_budget_exceeded));
            EXPECT_EQ(response_text(unwrap_client(co_await first.bytes())), body_chunk);
        });
    };
    run_operation(worker, io, operation);
}

TEST(Ruvia, http_client_recovers_max_open_one_after_orphan_reader_completion) {
    using namespace http_client_pool_test;
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    scripted_origin origin(io, worker.worker_);
    const auto script = [&]() -> asio::awaitable<void> {
        {
            auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
            origin.watch(socket.lowest_layer());
            asio::streambuf request;
            co_await asio::async_read_until(socket, request, "\r\n\r\n", asio::use_awaitable);
            constexpr std::string_view head = "HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nhello";
            co_await asio::async_write(socket, asio::buffer(head), asio::use_awaitable);
            asio::steady_timer pause(io);
            pause.expires_after(std::chrono::milliseconds(40));
            co_await pause.async_wait(asio::use_awaitable);
            std::error_code ignored;
            (void)co_await asio::async_write(socket, asio::buffer(std::string_view("world")), asio::redirect_error(asio::use_awaitable, ignored));
        }
        {
            auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
            origin.watch(socket.lowest_layer());
            asio::streambuf request;
            co_await asio::async_read_until(socket, request, "\r\n\r\n", asio::use_awaitable);
            constexpr std::string_view second = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok";
            co_await asio::async_write(socket, asio::buffer(second), asio::use_awaitable);
        }
    };
    origin.start(script());
    const std::string config_url = "http://127.0.0.1:" + std::to_string(origin.port());
    auto config = local_http_client_config(config_url);
    config.connection_limits_.max_open_ = 1;
    config.request_timeout_ = std::chrono::seconds(2);
    ruvia::http_client client(worker.attachment_.loop(), config);
    ruvia::task_scope requests(worker.worker_);
    auto operation = [&]() -> ruvia::task<void> {
        co_await run_against(client, origin, requests, [&]() -> ruvia::task<void> {
            {
                auto abandoned = unwrap_client(co_await client.ref().get("/first").send());
                EXPECT_EQ(abandoned.status(), ruvia::http_status::ok);
            }
            auto second = unwrap_client(co_await client.ref().get("/second").send());
            EXPECT_EQ(second.status(), ruvia::http_status::ok);
            EXPECT_EQ(response_text(unwrap_client(co_await second.bytes())), "ok");
        });
    };
    run_operation(worker, io, operation);
}

}  // namespace connection_pool_test
