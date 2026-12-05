#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <deque>
#include <exception>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

#include <asio/co_spawn.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/read_until.hpp>
#include <asio/redirect_error.hpp>
#include <asio/ssl/stream.hpp>
#include <asio/steady_timer.hpp>
#include <asio/streambuf.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>
#include <openssl/ssl.h>

#include "content_decoding_fixture.h"
#include "http_client_fixture.h"
#include "http_server_fixture.h"
#include "ruvia/event_loop.h"
#include "ruvia/function_ref.h"
#include "ruvia/http1_server_response.h"
#include "ruvia/http2_connection.h"
#include "ruvia/http_cache.h"
#include "ruvia/http_client.h"
#include "ruvia/http_date.h"
#include "ruvia/http_representation.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/task_scope.h"
#include "ruvia/worker_signal.h"
#include "worker_task_fixture.h"

namespace {
using namespace ruvia::http_client_test;
// One prior-knowledge HTTP/2 connection served by the sans-I/O core, which
// answers PINGs as it reads. The mode decides each request's answer.
class http2_liveness_peer final {
public:
    enum class mode_type : std::uint8_t {
        answer,
        // The request is answered after the client sent two liveness PINGs.
        answer_after_pings,
        // After the request the peer reads but neither processes nor writes.
        silent_after_request,
    };

    http2_liveness_peer(asio::io_context& io, const ruvia::worker_ref& worker_value, mode_type mode) :
        acceptor_(io, {asio::ip::make_address("127.0.0.1"), 0}),
        guard_(io),
        done_(worker_value),
        io_(io),
        mode_(mode) {}

    [[nodiscard]] std::uint16_t port() const {
        return acceptor_.local_endpoint().port();
    }

    void start() {
        guard_.expires_after(std::chrono::seconds(10));
        guard_.async_wait([this](const std::error_code& error) {
            if (error) {
                return;
            }
            std::error_code ignored;
            acceptor_.close(ignored);
            if (socket_) {
                socket_->close(ignored);
            }
        });
        asio::co_spawn(io_, serve(), [this](std::exception_ptr failure) {
            failure_ = std::move(failure);
            finished_ = true;
            guard_.cancel();
            done_.notify();
        });
    }

    // Completes once the client closed the connection.
    [[nodiscard]] ruvia::task<void> wait() {
        while (!finished_) {
            co_await done_.wait();
        }
        if (failure_) {
            std::rethrow_exception(failure_);
        }
    }

    // From the last response to the client's close.
    std::chrono::steady_clock::duration idle_for_{};
    // The client sent GOAWAY before it closed (RFC 9113 section 6.8).
    bool goaway_received_{false};

private:
    // A liveness PING the client sent: length 8, type PING, no ACK flag.
    [[nodiscard]] static std::size_t count_pings(std::string_view bytes) noexcept {
        static constexpr std::string_view ping_header("\0\0\x08\x06\0", 5);
        std::size_t count = 0;
        for (auto at = bytes.find(ping_header); at != std::string_view::npos; at = bytes.find(ping_header, at + 1)) {
            ++count;
        }
        return count;
    }

    void respond(ruvia::http2_connection& connection, ruvia::http2_request_head_event&& request) {
        const auto stream_id = request.stream_id();
        const auto built = request.build_request();
        ruvia::http_response response;
        response.body("ok");
        const auto head = connection.submit_response_head(stream_id, response, ruvia::plan_buffered_http_response_write(built.known_method(), response));
        if (!std::holds_alternative<ruvia::http_buffered_response_write_plan>(head) || connection.submit_data(stream_id, response.body(), ruvia::http2_end_stream::end_stream, 65535).status_ != ruvia::http_data_submit_status::complete) {
            throw std::runtime_error("HTTP/2 liveness peer response rejected");
        }
        responded_ = std::chrono::steady_clock::now();
    }

    asio::awaitable<void> serve() {
        socket_.emplace(co_await acceptor_.async_accept(asio::use_awaitable));
        auto connection = ruvia::http2_connection::server();
        std::array<char, 16384> input{};
        std::string output;
        std::vector<ruvia::http2_request_head_event> stalled{};
        std::optional<ruvia::http2_request_head_event> pending;
        std::size_t pings = 0;
        bool silent = false;
        for (;;) {
            std::error_code error;
            if (!silent && connection.wants_write()) {
                ruvia::test::drain_output(connection, output);
                // The core answers a client GOAWAY with its own, which may
                // reach a client that already closed.
                co_await asio::async_write(*socket_, asio::buffer(output), asio::redirect_error(asio::use_awaitable, error));
            }
            std::size_t count = 0;
            if (!error) {
                count = co_await socket_->async_read_some(asio::buffer(input), asio::redirect_error(asio::use_awaitable, error));
            }
            if (error) {
                idle_for_ = std::chrono::steady_clock::now() - responded_;
                co_return;
            }
            if (silent) {
                continue;
            }
            const auto bytes = std::string_view(input.data(), count);
            if (pending) {
                pings += count_pings(bytes);
            }
            for (;;) {
                const auto status = connection.feed(bytes);
                if (status == ruvia::http2_feed_status::protocol_failure) {
                    throw std::runtime_error("invalid HTTP/2 liveness peer input");
                }
                while (auto event = connection.next_event()) {
                    if (event->goaway() != nullptr) {
                        goaway_received_ = true;
                    }
                    auto* request = event->request_head();
                    if (request == nullptr) {
                        continue;
                    }
                    switch (mode_) {
                        case mode_type::answer:
                            respond(connection, std::move(*request));
                            break;
                        case mode_type::answer_after_pings:
                            pending.emplace(std::move(*request));
                            break;
                        case mode_type::silent_after_request:
                            stalled.push_back(std::move(*request));
                            silent = true;
                            break;
                    }
                }
                if (status != ruvia::http2_feed_status::events_pending) {
                    break;
                }
            }
            if (pending && pings >= 2) {
                respond(connection, std::move(*pending));
                pending.reset();
            }
        }
    }

    asio::ip::tcp::acceptor acceptor_;
    asio::steady_timer guard_;
    ruvia::worker_signal done_;
    asio::io_context& io_;
    mode_type mode_;
    std::optional<asio::ip::tcp::socket> socket_;
    std::chrono::steady_clock::time_point responded_{std::chrono::steady_clock::now()};
    std::exception_ptr failure_;
    bool finished_{false};
};

[[nodiscard]] ruvia::http_client_config local_http2_client_config(std::string_view base_url) {
    auto config = local_http_client_config(base_url);
    config.connection_limits_.max_open_ = 1;
    config.versions_ = ruvia::http_client_versions{.http1_ = false};
    config.request_timeout_ = std::chrono::seconds(20);
    return config;
}

}  // namespace

using namespace ruvia::http_client_test;

namespace ruvia::http_client_test::http_client_pool_test {
namespace {

// One server connection of a scripted HTTP/2 origin over TCP or TLS, driven by
// the sans-I/O core, which answers SETTINGS and PING itself. Request heads
// queue in arrival order.
template <typename stream_type>
class http2_origin_connection final {
public:
    http2_origin_connection(scripted_origin& origin, stream_type stream) :
        stream_(std::move(stream)) {
        origin.watch(stream_.lowest_layer());
    }

    [[nodiscard]] ruvia::http2_connection& connection() noexcept {
        return connection_;
    }
    [[nodiscard]] bool goaway_received() const noexcept {
        return goaway_received_;
    }

    // Submit capacity settings through the protocol engine so its ACK accounting
    // stays synchronized with the peer, then write every pending frame.
    [[nodiscard]] asio::awaitable<bool> flush(std::optional<std::uint8_t> stream_limit = std::nullopt) {
        if (stream_limit && connection_.submit_max_concurrent_streams(*stream_limit) != ruvia::http_submit_status::accepted) {
            throw std::runtime_error("HTTP/2 scripted origin settings rejected");
        }
        ruvia::test::drain_output(connection_, output_);
        if (output_.empty()) {
            co_return true;
        }
        std::error_code error;
        co_await asio::async_write(stream_, asio::buffer(output_), asio::redirect_error(asio::use_awaitable, error));
        co_return !error;
    }
    [[nodiscard]] asio::awaitable<ruvia::http2_request_head_event> next_request(ruvia::function_ref<void(const ruvia::http2_event&)> receive = {}) {
        while (requests_.empty()) {
            if (!co_await read(receive)) {
                throw std::runtime_error("client ended the scripted HTTP/2 connection before a request");
            }
        }
        auto request = std::move(requests_.front());
        requests_.pop_front();
        co_return request;
    }
    [[nodiscard]] asio::awaitable<std::string> read_request_body(ruvia::http_stream_id stream_id) {
        std::string body;
        bool ended = false;
        const auto receive = [&](const ruvia::http2_event& event) {
            if (const auto* data = event.data(); data != nullptr && data->stream_id() == stream_id) {
                body.append(data->bytes());
            }
            if (const auto* end = event.message_end(); end != nullptr && end->stream_id() == stream_id) {
                ended = true;
            }
        };
        while (!ended) {
            if (!co_await read(receive)) {
                throw std::runtime_error("client ended the scripted HTTP/2 connection before request EOF");
            }
        }
        co_return body;
    }
    // Reads until the drain this side started is final and written.
    [[nodiscard]] asio::awaitable<void> finish_drain() {
        while (!connection_.drain_final() || connection_.wants_write()) {
            if (!co_await read()) {
                throw std::runtime_error("client ended the scripted HTTP/2 connection during its drain");
            }
        }
    }
    [[nodiscard]] asio::awaitable<void> read_until_end(ruvia::function_ref<void(const ruvia::http2_event&)> receive = {}) {
        while (co_await read(receive)) {
        }
    }
    void respond(ruvia::http2_request_head_event&& request, std::string_view body, ruvia::http_status_code status = ruvia::http_status::ok) {
        const auto stream_id = request.stream_id();
        const auto built = request.build_request();
        ruvia::http_response response;
        response.status(status);
        response.body(body);
        const auto head = connection_.submit_response_head(stream_id, response, ruvia::plan_buffered_http_response_write(built.known_method(), response));
        if (!std::holds_alternative<ruvia::http_buffered_response_write_plan>(head) || connection_.submit_data(stream_id, response.body(), ruvia::http2_end_stream::end_stream, 65535).status_ != ruvia::http_data_submit_status::complete) {
            throw std::runtime_error("scripted HTTP/2 response rejected");
        }
    }
    void refuse(ruvia::http2_request_head_event&& request, ruvia::http2_error_code error) {
        if (connection_.submit_reset(request.stream_id(), error) != ruvia::http_submit_status::accepted) {
            throw std::runtime_error("scripted HTTP/2 reset rejected");
        }
    }
    // An abrupt end of the connection, without GOAWAY.
    void close() {
        std::error_code ignored;
        stream_.lowest_layer().close(ignored);
    }
    // Sends FIN; reading continues until the client closes.
    void end_output() {
        std::error_code ignored;
        stream_.lowest_layer().shutdown(asio::socket_base::shutdown_send, ignored);
    }

private:
    // One read: feeds the core, queues request heads and writes its answers.
    [[nodiscard]] asio::awaitable<bool> read(ruvia::function_ref<void(const ruvia::http2_event&)> receive = {}) {
        if (!co_await flush()) {
            co_return false;
        }
        std::error_code error;
        const auto count = co_await stream_.async_read_some(asio::buffer(input_), asio::redirect_error(asio::use_awaitable, error));
        if (error) {
            co_return false;
        }
        const auto bytes = std::string_view(input_.data(), count);
        for (;;) {
            const auto status = connection_.feed(bytes);
            if (status == ruvia::http2_feed_status::protocol_failure) {
                throw std::runtime_error("invalid client HTTP/2 input");
            }
            while (auto event = connection_.next_event()) {
                if (event->goaway() != nullptr) {
                    goaway_received_ = true;
                }
                if (auto* request = event->request_head()) {
                    requests_.push_back(std::move(*request));
                }
                if (receive) {
                    receive(*event);
                }
            }
            if (status != ruvia::http2_feed_status::events_pending) {
                break;
            }
        }
        co_return co_await flush();
    }

    stream_type stream_;
    ruvia::http2_connection connection_{ruvia::http2_connection::server()};
    std::array<char, 16384> input_{};
    std::string output_;
    std::deque<ruvia::http2_request_head_event> requests_{};
    bool goaway_received_{false};
};

using tcp_origin_connection = http2_origin_connection<asio::ip::tcp::socket>;

[[nodiscard]] ruvia::http_client_config http2_client_config(std::string_view base_url) {
    auto config = local_http_client_config(base_url);
    config.connection_limits_.max_open_ = 1;
    config.versions_ = ruvia::http_client_versions{.http1_ = false};
    config.request_timeout_ = std::chrono::seconds(5);
    return config;
}

[[nodiscard]] ruvia::task<void> send_and_discard(ruvia::http_client& client, std::string_view target) {
    try {
        auto response = co_await client.ref().get(target).send();
        (void)co_await response.collect_body();
    } catch (const ruvia::http_client_error&) {
        // Ended by the client's shutdown.
    }
}

[[nodiscard]] ruvia::task<void> send_and_keep(ruvia::http_client& client, std::string_view target, std::optional<std::string>& body, bool& done, ruvia::worker_signal& done_signal) {
    try {
        auto response = co_await client.ref().get(target).send();
        const auto bytes_value = co_await response.collect_body();
        body.emplace(response_text(bytes_value));
    } catch (const ruvia::http_client_error&) {
        // `body` stays unset; the caller's check reports it.
    }
    done = true;
    done_signal.notify();
}

}  // namespace
}  // namespace ruvia::http_client_test::http_client_pool_test

TEST(Ruvia, http2_client_uses_available_stream_capacity_across_connections) {
    auto& io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    asio::ip::tcp::acceptor acceptor(io, {asio::ip::make_address("127.0.0.1"), 0});
    std::array<std::optional<asio::ip::tcp::socket>, 2> sockets;
    std::array<ruvia::http2_connection, 2> connections{ruvia::http2_connection::server(), ruvia::http2_connection::server()};
    ruvia::worker_signal peer_done(worker.handle_);
    asio::steady_timer deadline(io);
    std::exception_ptr peer_failure;
    bool peer_finished = false;

    const auto flush = [&](std::size_t index, std::optional<std::uint32_t> stream_limit = std::nullopt) -> asio::awaitable<void> {
        if (stream_limit && connections[index].submit_max_concurrent_streams(*stream_limit) != ruvia::http_submit_status::accepted) {
            throw std::runtime_error("HTTP/2 capacity settings rejected");
        }
        std::string output;
        ruvia::test::drain_output(connections[index], output);
        if (!output.empty()) {
            co_await asio::async_write(*sockets[index], asio::buffer(output), asio::use_awaitable);
        }
    };
    const auto read_request = [&](std::size_t index) -> asio::awaitable<ruvia::http2_request_head_event> {
        std::array<char, 16384> input{};
        for (;;) {
            while (auto event = connections[index].next_event()) {
                if (auto* request = event->request_head()) {
                    co_return std::move(*request);
                }
            }
            const auto count = co_await sockets[index]->async_read_some(asio::buffer(input), asio::use_awaitable);
            const auto bytes = std::string_view(input.data(), count);
            for (;;) {
                const auto status = connections[index].feed(bytes);
                if (status == ruvia::http2_feed_status::protocol_failure) {
                    throw std::runtime_error("invalid HTTP/2 capacity test input");
                }
                while (auto event = connections[index].next_event()) {
                    if (auto* request = event->request_head()) {
                        co_return std::move(*request);
                    }
                }
                if (status != ruvia::http2_feed_status::events_pending) {
                    break;
                }
            }
        }
    };
    const auto respond = [&](std::size_t index, ruvia::http2_request_head_event&& request) {
        const auto stream_id = request.stream_id();
        const auto built = request.build_request();
        ruvia::http_response response;
        const auto submitted = connections[index].submit_response_head(stream_id, response, ruvia::plan_buffered_http_response_write(built.known_method(), response));
        if (!std::holds_alternative<ruvia::http_buffered_response_write_plan>(submitted)) {
            throw std::runtime_error("HTTP/2 capacity test response rejected");
        }
    };
    const auto serve = [&]() -> asio::awaitable<void> {
        // Concurrent requests of one route share the first connection's
        // negotiation; its single stream slot then sends the next request to
        // a second connection, which has two.
        sockets[0].emplace(co_await acceptor.async_accept(asio::use_awaitable));
        co_await flush(0, 1);
        sockets[1].emplace(co_await acceptor.async_accept(asio::use_awaitable));
        co_await flush(1, 2);

        auto first_warm = co_await read_request(0);
        auto second_warm = co_await read_request(1);
        respond(1, std::move(second_warm));
        co_await flush(1);
        respond(0, std::move(first_warm));
        co_await flush(0);

        auto saturated = co_await read_request(0);
        auto available = co_await read_request(1);
        auto rerouted = co_await read_request(1);
        const auto rerouted_request = rerouted.build_request();
        if (rerouted_request.target() != "/probe") {
            throw std::runtime_error("HTTP/2 request was not routed to available stream capacity");
        }
        respond(0, std::move(saturated));
        respond(1, std::move(available));
        respond(1, std::move(rerouted));
        co_await flush(0);
        co_await flush(1);
        for (auto& socket : sockets) {
            std::error_code ignored;
            socket->close(ignored);
        }
    };
    deadline.expires_after(std::chrono::seconds(3));
    deadline.async_wait([&](const std::error_code& error) {
        if (error) {
            return;
        }
        std::error_code ignored;
        acceptor.close(ignored);
        for (auto& socket : sockets) {
            if (socket) {
                socket->close(ignored);
            }
        }
    });
    asio::co_spawn(io, serve(), [&](std::exception_ptr failure) {
        peer_failure = failure;
        peer_finished = true;
        deadline.cancel();
        peer_done.notify();
    });

    const std::string config_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(acceptor.local_endpoint().port())));
    auto config = local_http_client_config(config_url);
    config.connection_limits_.max_open_ = 2;
    config.max_concurrent_http2_streams_per_connection_ = 2;
    config.versions_ = ruvia::http_client_versions{.http1_ = false};
    config.request_timeout_ = std::chrono::seconds(2);
    ruvia::http_client client(worker.attachment_.loop(), config);
    const auto send = [&](ruvia::http_client& client_value, std::string_view target) -> ruvia::task<void> {
        auto response = co_await client_value.ref().get(target).send();
        EXPECT_TRUE(response.status() == ruvia::http_status::ok);
        EXPECT_TRUE((co_await response.collect_body()).empty());
    };
    auto operation = [&]() -> ruvia::task<void> {
        const acceptor_closer closer{acceptor};
        {
            ruvia::task_scope warm(worker.handle_);
            warm.spawn(send(client, "/warm-first"));
            warm.spawn(send(client, "/warm-second"));
            co_await warm.join();
        }
        {
            ruvia::task_scope requests(worker.handle_);
            requests.spawn(send(client, "/hold-saturated"));
            requests.spawn(send(client, "/hold-available"));
            requests.spawn(send(client, "/probe"));
            co_await requests.join();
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

TEST(Ruvia, http2_cold_start_cancelled_waiter_does_not_close_active_session) {
    auto& io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    asio::ip::tcp::acceptor acceptor(io, {asio::ip::make_address("127.0.0.1"), 0});
    ruvia::worker_signal peer_done(worker.handle_);
    std::exception_ptr peer_failure;
    bool peer_finished = false;
    ruvia::stop_source cancel_second;
    const auto serve = [&]() -> asio::awaitable<void> {
        auto socket = co_await acceptor.async_accept(asio::use_awaitable);
        // Cancel the second queued request while the first is completing the
        // HTTP/2 connection preface, so the second wakes from http1_scheduler_
        // after protocol_ is already http2.
        cancel_second.request_stop();
        auto connection = ruvia::http2_connection::server();
        std::array<char, 16384> input{};
        std::string output;
        bool answered = false;
        for (;;) {
            if (connection.wants_write()) {
                ruvia::test::drain_output(connection, output);
                co_await asio::async_write(socket, asio::buffer(output), asio::use_awaitable);
            }
            if (answered && !connection.wants_write()) {
                co_return;
            }
            const auto count = co_await socket.async_read_some(asio::buffer(input), asio::use_awaitable);
            const auto bytes = std::string_view(input.data(), count);
            for (;;) {
                const auto status = connection.feed(bytes);
                if (status == ruvia::http2_feed_status::protocol_failure) {
                    throw std::runtime_error("invalid HTTP/2 input");
                }
                while (auto event = connection.next_event()) {
                    auto* request = event->request_head();
                    if (request == nullptr) {
                        continue;
                    }
                    const auto stream_id = request->stream_id();
                    const auto built = request->build_request();
                    ruvia::http_response response;
                    response.body("first-ok");
                    const auto head = connection.submit_response_head(stream_id, response, ruvia::plan_buffered_http_response_write(built.known_method(), response));
                    if (!std::holds_alternative<ruvia::http_buffered_response_write_plan>(head) || connection.submit_data(stream_id, response.body(), ruvia::http2_end_stream::end_stream, 65535).status_ != ruvia::http_data_submit_status::complete) {
                        throw std::runtime_error("HTTP/2 response submission failed");
                    }
                    answered = true;
                }
                if (status != ruvia::http2_feed_status::events_pending) {
                    break;
                }
            }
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
    config.versions_ = ruvia::http_client_versions{.http1_ = false};
    ruvia::http_client client(worker.attachment_.loop(), config);
    const auto send_first = [](ruvia::http_client& c, bool& ok_out) -> ruvia::task<void> {
        auto response = co_await c.ref().get("/first").send();
        const auto body = co_await response.collect_body();
        ok_out = response.status() == ruvia::http_status::ok && std::string_view(reinterpret_cast<const char*>(body.bytes().data()), body.size()) == "first-ok";
    };
    const auto send_second = [](ruvia::http_client& c, ruvia::stop_token token, bool& cancelled_out) -> ruvia::task<void> {
        try {
            (void)co_await c.ref().with_options({.stop_token_ = std::move(token)}).get("/second").send();
        } catch (const ruvia::http_client_error& error) {
            cancelled_out = error.code() == std::make_error_code(std::errc::operation_canceled);
        }
    };
    auto operation = [&]() -> ruvia::task<void> {
        const acceptor_closer closer{acceptor};
        ruvia::task_scope tasks(worker.handle_);
        bool first_ok = false;
        bool second_cancelled = false;
        tasks.spawn(send_first(client, first_ok));
        tasks.spawn(send_second(client, cancel_second.token(), second_cancelled));
        co_await tasks.join();
        EXPECT_TRUE(first_ok);
        EXPECT_TRUE(second_cancelled);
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

TEST(Ruvia, http_client_alpn_renegotiates_after_http2_disconnect_and_closes_on_mismatch) {
    auto& io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    ruvia::test::tls_identity identity("localhost");
    std::atomic<bool> offer_h2{true};
    SSL_CTX_set_alpn_select_cb(identity.context_.native_handle(), [](SSL*, const unsigned char** out, unsigned char* outlen, const unsigned char* in, unsigned int inlen, void* arg) -> int {
        const bool want_h2 = static_cast<std::atomic<bool>*>(arg)->load();
        const std::string_view target = want_h2 ? "h2" : "http/1.1";
        unsigned int pos = 0;
        while (pos < inlen) {
            const unsigned int len = in[pos++];
            if (pos + len <= inlen && std::string_view(reinterpret_cast<const char*>(in + pos), len) == target) {
                *out = in + pos;
                *outlen = static_cast<unsigned char>(len);
                return SSL_TLSEXT_ERR_OK;
            }
            pos += len;
        }
        return SSL_TLSEXT_ERR_NOACK;
    }, &offer_h2);

    asio::ip::tcp::acceptor acceptor(io, {asio::ip::make_address("127.0.0.1"), 0});
    ruvia::worker_signal peer_done(worker.handle_);
    std::exception_ptr peer_failure;
    bool peer_finished = false;
    bool mismatch_socket_closed = false;
    const auto serve = [&]() -> asio::awaitable<void> {
        // 1st connection: negotiate h2, serve one request, then close.
        {
            asio::ssl::stream<asio::ip::tcp::socket> stream(co_await acceptor.async_accept(asio::use_awaitable), identity.context_);
            co_await stream.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
            auto connection = ruvia::http2_connection::server();
            std::array<char, 16384> input{};
            std::string output;
            bool answered = false;
            for (;;) {
                if (connection.wants_write()) {
                    ruvia::test::drain_output(connection, output);
                    co_await asio::async_write(stream, asio::buffer(output), asio::use_awaitable);
                }
                // The drain ends with the final GOAWAY sent after the client's
                // PING ACK, or earlier when the retiring client closes first.
                if (answered && connection.drain_final() && !connection.wants_write()) {
                    break;
                }
                std::error_code read_error;
                const auto count = co_await stream.async_read_some(asio::buffer(input), asio::redirect_error(asio::use_awaitable, read_error));
                if (read_error && answered) {
                    break;
                }
                if (read_error) {
                    throw std::system_error(read_error);
                }
                (void)connection.feed(std::string_view(input.data(), count));
                while (auto event = connection.next_event()) {
                    if (auto* request = event->request_head()) {
                        const auto stream_id = request->stream_id();
                        const auto built = request->build_request();
                        ruvia::http_response response;
                        response.body("h2-ok");
                        (void)connection.submit_response_head(stream_id, response, ruvia::plan_buffered_http_response_write(built.known_method(), response));
                        (void)connection.submit_data(stream_id, response.body(), ruvia::http2_end_stream::end_stream, 65535);
                        // GOAWAY precedes the close so the client retires this
                        // session deterministically: seen before the next send it
                        // opens a new connection; the PING round trip then
                        // advertises last_stream_id = 1 before the close.
                        EXPECT_EQ(connection.begin_drain(), ruvia::http_submit_status::accepted);
                        answered = true;
                    }
                }
            }
            offer_h2.store(false);
            std::error_code ignored;
            stream.lowest_layer().close(ignored);
        }
        // 2nd connection: negotiate http/1.1 for the negotiate client.
        {
            asio::ssl::stream<asio::ip::tcp::socket> stream(co_await acceptor.async_accept(asio::use_awaitable), identity.context_);
            co_await stream.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
            asio::streambuf request;
            co_await asio::async_read_until(stream, request, "\r\n\r\n", asio::use_awaitable);
            constexpr std::string_view reply = "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nConnection: close\r\n\r\nh1-ok";
            co_await asio::async_write(stream, asio::buffer(reply), asio::use_awaitable);
        }
        // 3rd connection: http2_only client rejects http/1.1 ALPN and closes socket.
        {
            asio::ssl::stream<asio::ip::tcp::socket> stream(co_await acceptor.async_accept(asio::use_awaitable), identity.context_);
            co_await stream.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
            std::array<char, 16> buf{};
            std::error_code read_ec;
            (void)co_await stream.next_layer().async_read_some(asio::buffer(buf), asio::redirect_error(asio::use_awaitable, read_ec));
            mismatch_socket_closed = read_ec == asio::error::eof || read_ec == asio::error::connection_reset;
        }
    };
    asio::co_spawn(io, serve(), [&](std::exception_ptr failure) {
        peer_failure = failure;
        peer_finished = true;
        peer_done.notify();
    });
    const std::string config_url = std::move(std::string("https://localhost:").append(std::to_string(acceptor.local_endpoint().port())));
    auto config = local_http_client_config(config_url);
    config.tls_.ca_file_ = identity.ca_file_;
    config.connection_limits_.max_open_ = 1;
    config.versions_ = ruvia::http_client_versions{};
    ruvia::http_client negotiate_client(worker.attachment_.loop(), config);

    auto h2_only_config = config;
    h2_only_config.versions_ = ruvia::http_client_versions{.http1_ = false};
    ruvia::http_client h2_only_client(worker.attachment_.loop(), h2_only_config);

    auto operation = [&]() -> ruvia::task<void> {
        const acceptor_closer closer{acceptor};
        {
            auto first = co_await negotiate_client.ref().get("/first").send();
            EXPECT_TRUE(first.protocol_version() == ruvia::http_protocol_version::http2);
            const auto first_body = co_await first.collect_body();
            EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(first_body.bytes().data()), first_body.size()), "h2-ok");
        }
        {
            auto second = co_await negotiate_client.ref().get("/second").send();
            EXPECT_TRUE(second.protocol_version() == ruvia::http_protocol_version::http11);
            const auto second_body = co_await second.collect_body();
            EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(second_body.bytes().data()), second_body.size()), "h1-ok");
        }
        bool protocol_unavailable = false;
        try {
            (void)co_await h2_only_client.ref().get("/mismatch").send();
        } catch (const ruvia::http_client_error& error) {
            protocol_unavailable = error.code() == ruvia::make_error_code(ruvia::http_client_errc::protocol_unavailable);
        }
        EXPECT_TRUE(protocol_unavailable);
        while (!peer_finished) {
            co_await peer_done.wait();
        }
        if (peer_failure) {
            std::rethrow_exception(peer_failure);
        }
        EXPECT_TRUE(mismatch_socket_closed);
        co_await negotiate_client.shutdown();
        co_await h2_only_client.shutdown();
    };
    run_operation(worker, io, operation);
    SSL_CTX_set_alpn_select_cb(identity.context_.native_handle(), nullptr, nullptr);
}

TEST(Ruvia, http2_client_distinguishes_bodyless_requests_from_zero_length_uploads) {
    using namespace http_client_pool_test;
    auto& io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    scripted_origin origin(io, worker.handle_);
    const auto script = [&]() -> asio::awaitable<void> {
        tcp_origin_connection peer(origin, co_await origin.acceptor().async_accept(asio::use_awaitable));
        (void)co_await peer.flush(std::uint8_t{1});
        const auto reply_no_content = [&](const ruvia::http2_request_head_event& request) {
            ruvia::http_response response;
            response.status(ruvia::http_status::no_content);
            const auto submitted = peer.connection().submit_response_head(request.stream_id(), response, ruvia::plan_buffered_http_response_write(ruvia::http_known_method::post, response));
            if (!std::holds_alternative<ruvia::http_buffered_response_write_plan>(submitted)) {
                throw std::runtime_error("scripted HTTP/2 204 response rejected");
            }
        };
        auto bodyless = co_await peer.next_request();
        EXPECT_EQ(bodyless.request_view().path_, "/bodyless");
        EXPECT_TRUE(bodyless.snapshot().initial_end_stream_);
        EXPECT_FALSE(bodyless.snapshot().declared_content_length_.has_value());
        reply_no_content(bodyless);

        auto zero = co_await peer.next_request();
        EXPECT_EQ(zero.request_view().path_, "/zero");
        EXPECT_FALSE(zero.snapshot().initial_end_stream_);
        EXPECT_EQ(zero.snapshot().declared_content_length_, 0U);
        // End the response half first. Only the producer's finish() ends the
        // still-open request half (RFC 9113 §§5.1, 8.1).
        reply_no_content(zero);
        EXPECT_TRUE((co_await peer.read_request_body(zero.stream_id())).empty());

        auto streamed = co_await peer.next_request();
        EXPECT_EQ(streamed.request_view().path_, "/streamed");
        EXPECT_FALSE(streamed.snapshot().initial_end_stream_);
        EXPECT_EQ(streamed.snapshot().declared_content_length_, 6U);
        origin.advance();
        EXPECT_EQ(co_await peer.read_request_body(streamed.stream_id()), "abcdef");
        peer.respond(std::move(streamed), "received");

        auto next = co_await peer.next_request();
        EXPECT_EQ(next.request_view().path_, "/next");
        reply_no_content(next);
        co_await peer.read_until_end();
    };
    origin.start(script());
    const auto url = "http://127.0.0.1:" + std::to_string(origin.port());
    ruvia::http_client client(worker.loop_, http2_client_config(url));
    ruvia::task_scope requests(worker.handle_);
    const auto check_eof = [](ruvia::http_client_response& response) -> ruvia::task<void> {
        EXPECT_EQ(response.protocol_version(), ruvia::http_protocol_version::http2);
        EXPECT_EQ(response.status(), ruvia::http_status::no_content);
        EXPECT_FALSE((co_await response.body().read()).has_value());
        EXPECT_TRUE(response.body().complete());
    };
    const auto operation = [&]() -> ruvia::task<void> {
        auto bodyless = co_await client.ref().post("/bodyless").send();
        co_await check_eof(bodyless);
        const auto connection_id = bodyless.connection_info().id_;

        auto zero = co_await client.ref().post("/zero").upload({.content_length_ = 0});
        co_await zero.body().write("");
        auto empty = co_await zero.response();
        EXPECT_EQ(empty.connection_info().id_, connection_id);
        co_await check_eof(empty);
        EXPECT_TRUE(zero.body().writable());
        EXPECT_FALSE(zero.body().complete());
        co_await zero.body().finish();
        EXPECT_TRUE(zero.body().complete());

        auto upload = co_await client.ref().post("/streamed").upload({.content_length_ = 6});
        co_await origin.reach(1);
        co_await upload.body().write("abc");
        co_await upload.body().write("def");
        co_await upload.body().finish();
        auto streamed = co_await upload.response();
        EXPECT_EQ(streamed.connection_info().id_, connection_id);
        EXPECT_EQ(streamed.status(), ruvia::http_status::ok);
        EXPECT_EQ(response_text(co_await streamed.collect_body()), "received");
        EXPECT_FALSE((co_await streamed.body().read()).has_value());

        auto next = co_await client.ref().post("/next").send();
        EXPECT_TRUE(next.connection_info().reused_);
        EXPECT_EQ(next.connection_info().id_, connection_id);
        co_await check_eof(next);
    };
    run_operation(worker, io, [&]() -> ruvia::task<void> {
        co_await run_against(client, origin, requests, operation);
    });
}

TEST(Ruvia, http2_client_reuses_connection_for_get_after_head_of_the_same_representation) {
    using namespace http_client_pool_test;
    auto& io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    scripted_origin origin(io, worker.handle_);
    constexpr std::string_view target = "/guide";
    constexpr std::string_view representation = "HTTP/2 guide\n";
    constexpr std::string_view content_type = "text/plain";
    constexpr std::string_view etag = "\"guide-v1\"";
    const auto length = std::to_string(representation.size());

    const auto script = [&]() -> asio::awaitable<void> {
        tcp_origin_connection peer(origin, co_await origin.acceptor().async_accept(asio::use_awaitable));
        origin.stop_accepting();
        ruvia::http_response response;
        response.header("Content-Type", content_type);
        response.header("ETag", etag);
        response.body(representation);
        for (const auto method : {ruvia::http_known_method::head, ruvia::http_known_method::get}) {
            const auto request = co_await peer.next_request();
            const auto built = request.build_request();
            EXPECT_EQ(built.known_method(), method);
            EXPECT_EQ(built.target(), target);
            auto& connection = peer.connection();
            // For HEAD only the fields are sent, but Content-Length still
            // describes the selected representation (RFC 9110 §8.6).
            const auto submitted = connection.submit_response_head(request.stream_id(), response, ruvia::plan_buffered_http_response_write(method, response));
            if (!std::holds_alternative<ruvia::http_buffered_response_write_plan>(submitted) ||
                (method == ruvia::http_known_method::get &&
                    connection.submit_data(request.stream_id(), response.body(), ruvia::http2_end_stream::end_stream, representation.size()).status_ != ruvia::http_data_submit_status::complete)) {
                throw std::runtime_error("scripted HTTP/2 guide response rejected");
            }
        }
        co_await peer.read_until_end();
    };
    origin.start(script());
    const auto url = "http://127.0.0.1:" + std::to_string(origin.port());
    ruvia::http_client client(worker.loop_, http2_client_config(url));
    ruvia::task_scope requests(worker.handle_);
    run_operation(worker, io, [&]() -> ruvia::task<void> {
        co_await run_against(client, origin, requests, [&]() -> ruvia::task<void> {
            auto head = co_await client.ref().head(target).send();
            EXPECT_EQ(head.framing(), ruvia::http_client_response_framing::none);
            EXPECT_TRUE(head.body().complete());

            // Do not read or discard HEAD before opening GET on this session.
            auto get = co_await client.ref().get(target).send();
            EXPECT_TRUE(get.connection_info().reused_);
            EXPECT_EQ(get.connection_info().id_, head.connection_info().id_);
            EXPECT_EQ(get.framing(), ruvia::http_client_response_framing::stream);
            EXPECT_EQ(response_text(co_await get.collect_body()), representation);
            EXPECT_FALSE((co_await head.body().read()).has_value());

            for (const auto* response : {&head, &get}) {
                EXPECT_EQ(response->protocol_version(), ruvia::http_protocol_version::http2);
                EXPECT_EQ(response->status(), ruvia::http_status::ok);
                EXPECT_EQ(response->content_length(), representation.size());
                EXPECT_EQ(response->header("Content-Length"), length);
                EXPECT_EQ(response->header("Content-Type"), content_type);
                EXPECT_EQ(response->header("ETag"), etag);
            }
        });
    });
}

TEST(Ruvia, http2_client_keeps_relative_content_location_on_the_post_response) {
    using namespace http_client_pool_test;
    auto& io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    scripted_origin origin(io, worker.handle_);
    constexpr std::string_view content_location = "current.txt?format=plain";
    constexpr std::string_view refreshed_body = "weekly report\n";

    const auto script = [&]() -> asio::awaitable<void> {
        tcp_origin_connection peer(origin, co_await origin.acceptor().async_accept(asio::use_awaitable));
        origin.stop_accepting();
        const auto refresh = co_await peer.next_request();
        const auto built = refresh.build_request();
        EXPECT_EQ(built.known_method(), ruvia::http_known_method::post);
        EXPECT_EQ(built.target(), "/reports/weekly/refresh");

        ruvia::http_response response;
        response.header("Content-Location", content_location);
        response.header("Content-Type", "text/plain");
        response.header("ETag", "\"weekly-v2\"");
        response.body(refreshed_body);
        auto& connection = peer.connection();
        const auto submitted = connection.submit_response_head(refresh.stream_id(), response, ruvia::plan_buffered_http_response_write(built.known_method(), response));
        if (!std::holds_alternative<ruvia::http_buffered_response_write_plan>(submitted) ||
            connection.submit_data(refresh.stream_id(), response.body(), ruvia::http2_end_stream::end_stream, refreshed_body.size()).status_ != ruvia::http_data_submit_status::complete) {
            throw std::runtime_error("scripted HTTP/2 report response rejected");
        }

        auto index = co_await peer.next_request();
        const auto next = index.build_request();
        EXPECT_EQ(next.known_method(), ruvia::http_known_method::get);
        // Content-Location identifies the representation, not a redirect.
        EXPECT_EQ(next.target(), "/reports/index");
        peer.respond(std::move(index), "report index");
        co_await peer.read_until_end();
    };
    origin.start(script());
    const auto url = "http://127.0.0.1:" + std::to_string(origin.port());
    ruvia::http_client client(worker.loop_, http2_client_config(url));
    ruvia::task_scope requests(worker.handle_);
    run_operation(worker, io, [&]() -> ruvia::task<void> {
        co_await run_against(client, origin, requests, [&]() -> ruvia::task<void> {
            auto refreshed = co_await client.ref().post("/reports/weekly/refresh").send();
            EXPECT_EQ(refreshed.protocol_version(), ruvia::http_protocol_version::http2);
            EXPECT_EQ(refreshed.status(), ruvia::http_status::ok);
            EXPECT_EQ(response_text(co_await refreshed.collect_body()), refreshed_body);

            auto index = co_await client.ref().get("/reports/index").send();
            EXPECT_TRUE(index.connection_info().reused_);
            EXPECT_EQ(index.connection_info().id_, refreshed.connection_info().id_);
            EXPECT_EQ(index.status(), ruvia::http_status::ok);
            EXPECT_EQ(response_text(co_await index.collect_body()), "report index");
            EXPECT_FALSE(index.header("content-location").has_value());
            EXPECT_FALSE(index.header("etag").has_value());
            EXPECT_EQ(refreshed.header("content-location"), content_location);
            EXPECT_EQ(refreshed.header("content-type"), "text/plain");
            EXPECT_EQ(refreshed.header("etag"), "\"weekly-v2\"");
        });
    });
}

TEST(Ruvia, http2_client_preserves_content_language_field_lines_through_body_eof) {
    using namespace http_client_pool_test;
    auto& io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    scripted_origin origin(io, worker.handle_);
    constexpr std::array<std::string_view, 2> languages{"fr-CA, en-CA", "es-419, pt-BR"};
    constexpr std::string_view body = "Bienvenue / Welcome\n";

    const auto script = [&]() -> asio::awaitable<void> {
        tcp_origin_connection peer(origin, co_await origin.acceptor().async_accept(asio::use_awaitable));
        const auto request = co_await peer.next_request();
        auto& connection = peer.connection();
        ruvia::http_response head;
        head.header("Content-Language", languages.front());
        head.header("Content-Type", "text/plain; charset=utf-8");
        head.header("Content-Language", languages.back(), {.mode_ = ruvia::http_response_header_mode::append});
        if (!std::holds_alternative<ruvia::http_response_stream_commit_plan>(connection.submit_streaming_response_head(request.stream_id(), std::move(head))) ||
            !co_await peer.flush()) {
            throw std::runtime_error("scripted HTTP/2 localized response head rejected");
        }
        // The client sees the final headers before any DATA is sent.
        co_await origin.wait_for_release();
        if (connection.submit_data(request.stream_id(), body, ruvia::http2_end_stream::end_stream, body.size()).status_ != ruvia::http_data_submit_status::complete) {
            throw std::runtime_error("scripted HTTP/2 localized response body rejected");
        }
        co_await peer.read_until_end();
    };
    origin.start(script());
    const auto url = "http://127.0.0.1:" + std::to_string(origin.port());
    ruvia::http_client client(worker.loop_, http2_client_config(url));
    ruvia::task_scope requests(worker.handle_);
    const auto expect_languages = [&](const ruvia::http_client_response& response) {
        std::size_t index = 0;
        for (const auto& field : response.headers()) {
            if (field.name() == "content-language") {
                ASSERT_LT(index, languages.size());
                EXPECT_EQ(field.value(), languages[index++]);
            }
        }
        EXPECT_EQ(index, languages.size());
        EXPECT_EQ(response.header("Content-Language"), languages.front());
        EXPECT_EQ(response.unique_header("Content-Language").status_, ruvia::unique_lookup_status::repeated);
    };
    run_operation(worker, io, [&]() -> ruvia::task<void> {
        co_await run_against(client, origin, requests, [&]() -> ruvia::task<void> {
            try {
                auto response = co_await client.ref().get("/welcome").send();
                EXPECT_EQ(response.status(), ruvia::http_status::ok);
                EXPECT_FALSE(response.body().complete());
                expect_languages(response);

                origin.release();
                EXPECT_EQ(response_text(co_await response.collect_body()), body);
                EXPECT_TRUE(response.body().complete());
                expect_languages(response);
            } catch (...) {
                origin.release();
                throw;
            }
        });
    });
}

TEST(Ruvia, http2_client_keeps_repeated_vary_separate_from_the_next_final_response) {
    using namespace http_client_pool_test;
    auto& io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    scripted_origin origin(io, worker.handle_);
    constexpr std::array<std::string_view, 2> targets{"/guide", "/index"};
    constexpr std::array<std::string_view, 2> bodies{"negotiated guide\n", "index\n"};
    constexpr std::string_view language = "Accept-Language";
    constexpr std::string_view encoding = "Accept-Encoding";

    const auto script = [&]() -> asio::awaitable<void> {
        tcp_origin_connection peer(origin, co_await origin.acceptor().async_accept(asio::use_awaitable));
        origin.stop_accepting();
        auto& connection = peer.connection();
        for (std::size_t i = 0; i < targets.size(); ++i) {
            const auto request = co_await peer.next_request();
            const auto built = request.build_request();
            EXPECT_EQ(built.known_method(), ruvia::http_known_method::get);
            EXPECT_EQ(built.target(), targets[i]);
            ruvia::http_response response;
            response.header("Vary", language);
            if (i == 0) {
                response.header("Vary", encoding, {.mode_ = ruvia::http_response_header_mode::append});
            }
            response.body(bodies[i]);
            const auto submitted = connection.submit_response_head(request.stream_id(), response, ruvia::plan_buffered_http_response_write(built.known_method(), response));
            if (!std::holds_alternative<ruvia::http_buffered_response_write_plan>(submitted) ||
                connection.submit_data(request.stream_id(), response.body(), ruvia::http2_end_stream::end_stream, bodies[i].size()).status_ != ruvia::http_data_submit_status::complete) {
                throw std::runtime_error("scripted HTTP/2 Vary response rejected");
            }
        }
        co_await peer.read_until_end();
    };
    origin.start(script());
    const auto url = "http://127.0.0.1:" + std::to_string(origin.port());
    ruvia::http_client client(worker.loop_, http2_client_config(url));
    ruvia::task_scope requests(worker.handle_);
    run_operation(worker, io, [&]() -> ruvia::task<void> {
        co_await run_against(client, origin, requests, [&]() -> ruvia::task<void> {
            auto guide = co_await client.ref().get(targets[0]).send();
            EXPECT_EQ(response_text(co_await guide.collect_body()), bodies[0]);

            auto index = co_await client.ref().get(targets[1]).send();
            EXPECT_TRUE(index.connection_info().reused_);
            EXPECT_EQ(index.connection_info().id_, guide.connection_info().id_);
            EXPECT_EQ(response_text(co_await index.collect_body()), bodies[1]);

            EXPECT_EQ(guide.header("vArY"), language);
            EXPECT_EQ(guide.unique_header("vArY").status_, ruvia::unique_lookup_status::repeated);
            const auto index_vary = index.unique_header("vArY");
            EXPECT_EQ(index_vary.status_, ruvia::unique_lookup_status::found);
            EXPECT_EQ(index_vary.value_, language);

            // The second Vary line affects cache matching only for the guide.
            constexpr std::array gzip{ruvia::http_header_view{"Accept-Encoding", "gzip"}};
            constexpr std::array brotli{ruvia::http_header_view{"Accept-Encoding", "br"}};
            EXPECT_FALSE(ruvia::http_vary_requests_match(ruvia::parse_http_vary(guide.headers()), gzip, brotli));
            EXPECT_TRUE(ruvia::http_vary_requests_match(ruvia::parse_http_vary(index.headers()), gzip, brotli));
        });
    });
}

TEST(Ruvia, http2_client_revalidates_a_representation_by_last_modified_on_the_same_connection) {
    using namespace http_client_pool_test;
    auto& io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    scripted_origin origin(io, worker.handle_);
    constexpr std::string_view target = "/edition";
    constexpr std::string_view body = R"({"edition":1})";
    constexpr std::string_view last_modified = "Sun, 06 Nov 1994 08:49:37 GMT";
    constexpr std::string_view earlier = "Sun, 06 Nov 1994 08:49:36 GMT";
    constexpr ruvia::http_selected_representation_metadata metadata{
        .length_ = body.size(),
        .last_modified_ = std::time_t{784111777},
    };

    const auto script = [&]() -> asio::awaitable<void> {
        tcp_origin_connection peer(origin, co_await origin.acceptor().async_accept(asio::use_awaitable));
        origin.stop_accepting();
        const auto modified_date = ruvia::format_http_date(*metadata.last_modified_).value();
        constexpr std::array<std::optional<std::string_view>, 3> conditions{std::nullopt, last_modified, earlier};
        auto& connection = peer.connection();
        for (const auto condition : conditions) {
            const auto request = co_await peer.next_request();
            const auto built = request.build_request();
            EXPECT_EQ(built.known_method(), ruvia::http_known_method::get);
            EXPECT_EQ(built.target(), target);
            EXPECT_EQ(built.header("If-Modified-Since"), condition);

            const auto selected = ruvia::plan_http_representation_response(built, metadata);
            ruvia::http_response response;
            response.status(selected.status());
            // Last-Modified is the sole validator, so repeat it even on 304.
            response.header("Last-Modified", std::string_view(modified_date.data(), modified_date.size()));
            response.header("Date", "Sun, 06 Nov 1994 08:51:37 GMT");
            if (selected.full() != nullptr) {
                response.content_type(ruvia::http_content_type::application_json);
                response.body(body);
            }
            const auto write_plan = ruvia::plan_buffered_http_response_write(built.known_method(), response);
            if (!std::holds_alternative<ruvia::http_buffered_response_write_plan>(connection.submit_response_head(request.stream_id(), response, write_plan)) ||
                (write_plan.send_body() &&
                    connection.submit_data(request.stream_id(), response.body(), ruvia::http2_end_stream::end_stream, body.size()).status_ != ruvia::http_data_submit_status::complete)) {
                throw std::runtime_error("scripted HTTP/2 edition response rejected");
            }
        }
        co_await peer.read_until_end();
    };
    origin.start(script());
    const auto url = "http://127.0.0.1:" + std::to_string(origin.port());
    ruvia::http_client client(worker.loop_, http2_client_config(url));
    ruvia::task_scope requests(worker.handle_);
    const auto expect_representation = [&](ruvia::http_client_response& response) -> ruvia::task<void> {
        EXPECT_EQ(response.status(), ruvia::http_status::ok);
        EXPECT_EQ(response.framing(), ruvia::http_client_response_framing::stream);
        EXPECT_EQ(response.content_length(), body.size());
        EXPECT_EQ(response.header("Content-Type"), "application/json");
        EXPECT_EQ(response.header("Last-Modified"), last_modified);
        EXPECT_EQ(response_text(co_await response.collect_body()), body);
    };
    run_operation(worker, io, [&]() -> ruvia::task<void> {
        co_await run_against(client, origin, requests, [&]() -> ruvia::task<void> {
            auto original = co_await client.ref().get(target).send();
            EXPECT_EQ(original.protocol_version(), ruvia::http_protocol_version::http2);
            co_await expect_representation(original);

            auto unchanged = co_await client.ref().get(target).header("If-Modified-Since", original.header("Last-Modified").value_or("")).send();
            EXPECT_EQ(unchanged.status(), ruvia::http_status::not_modified);
            EXPECT_EQ(unchanged.header("Last-Modified"), last_modified);
            EXPECT_EQ(unchanged.framing(), ruvia::http_client_response_framing::none);
            EXPECT_EQ(unchanged.content_length(), std::nullopt);
            EXPECT_TRUE(unchanged.body().complete());
            EXPECT_TRUE(unchanged.connection_info().reused_);
            EXPECT_EQ(unchanged.connection_info().id_, original.connection_info().id_);
            EXPECT_EQ(ruvia::match_http_cache_validators(original.headers(), unchanged.headers()), ruvia::http_cache_validator_match::strong);

            // An older validator still receives content; no need to read the 304 first.
            auto current = co_await client.ref().get(target).header("If-Modified-Since", earlier).send();
            EXPECT_TRUE(current.connection_info().reused_);
            EXPECT_EQ(current.connection_info().id_, original.connection_info().id_);
            co_await expect_representation(current);
            EXPECT_FALSE((co_await unchanged.body().read()).has_value());
        });
    });
}

namespace ruvia::http_client_test::http_client_pool_test {

void expect_continue_upload(bool accept_upload) {
    auto& io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    scripted_origin origin(io, worker.handle_);
    constexpr std::string_view preload = "</upload.css>; rel=preload";
    const auto final_status = accept_upload ? ruvia::http_status::ok : ruvia::http_status::content_too_large;
    const std::string_view final_body = accept_upload ? "received" : "too large";
    std::size_t unexpected_body_bytes = 0;
    const auto observe_data = [&](const ruvia::http2_event& event) {
        if (const auto* data = event.data()) {
            unexpected_body_bytes += data->bytes().size();
        }
    };
    const auto script = [&]() -> asio::awaitable<void> {
        tcp_origin_connection peer(origin, co_await origin.acceptor().async_accept(asio::use_awaitable));
        (void)co_await peer.flush(std::uint8_t{1});
        auto upload = co_await peer.next_request(observe_data);
        EXPECT_EQ(upload.request_view().path_, "/upload");
        EXPECT_FALSE(upload.snapshot().initial_end_stream_);
        EXPECT_EQ(upload.snapshot().declared_content_length_, 6U);
        const auto request = upload.build_request();
        EXPECT_EQ(request.header("expect"), "100-continue");
        const std::array fields{ruvia::http_header_view{"link", preload}};
        if (peer.connection().submit_interim_response_head(upload.stream_id(), ruvia::http_interim_response_head(ruvia::http_status::early_hints, fields)) != ruvia::http_submit_status::accepted) {
            throw std::runtime_error("scripted HTTP/2 103 response rejected");
        }
        if (accept_upload) {
            // Neither the hint nor the Continue depends on receiving any DATA.
            if (peer.connection().submit_interim_response_head(upload.stream_id(), ruvia::http_interim_response_head(ruvia::http_status::continue_)) != ruvia::http_submit_status::accepted) {
                throw std::runtime_error("scripted HTTP/2 100 response rejected");
            }
            EXPECT_EQ(co_await peer.read_request_body(upload.stream_id()), "abcdef");
        }
        peer.respond(std::move(upload), final_body, final_status);

        auto next = co_await peer.next_request(observe_data);
        EXPECT_EQ(next.request_view().path_, "/next");
        peer.respond(std::move(next), "next");
        co_await peer.read_until_end(observe_data);
    };
    origin.start(script());
    const auto url = "http://127.0.0.1:" + std::to_string(origin.port());
    ruvia::http_client client(worker.loop_, http2_client_config(url));
    ruvia::task_scope requests(worker.handle_);
    const std::vector expected_statuses = accept_upload
        ? std::vector{ruvia::http_status::early_hints, ruvia::http_status::continue_}
        : std::vector{ruvia::http_status::early_hints};
    std::vector<ruvia::http_status_code> delivered;
    const auto operation = [&]() -> ruvia::task<void> {
        auto request = client.ref().post("/upload");
        request.configure({.informational_ = [&](ruvia::http_status_code status, std::span<const ruvia::http_header> fields, ruvia::stop_token) -> ruvia::task<void> {
            if (status == ruvia::http_status::early_hints) {
                EXPECT_EQ(ruvia::find_unique_http_header(fields, "link").value_, preload);
            }
            delivered.push_back(status);
            co_return;
        }});
        auto exchange = co_await std::move(request).upload({.content_length_ = 6, .expectation_ = ruvia::http_client_request_expectation::continue_, .continue_timeout_ = std::chrono::minutes(1)});
        try {
            co_await exchange.body().write("abc");
            EXPECT_TRUE(accept_upload) << "body write completed without a 100 Continue";
        } catch (const ruvia::http_client_error& error) {
            if (accept_upload || error.code() != std::make_error_code(std::errc::operation_canceled)) {
                throw;
            }
        }
        if (accept_upload) {
            co_await exchange.body().write("def");
            co_await exchange.body().finish();
        }
        EXPECT_EQ(exchange.body().complete(), accept_upload);
        EXPECT_FALSE(exchange.body().writable());
        auto response = co_await exchange.response();
        EXPECT_EQ(response.protocol_version(), ruvia::http_protocol_version::http2);
        EXPECT_EQ(response.status(), final_status);
        EXPECT_EQ(delivered, expected_statuses);
        std::vector<ruvia::http_status_code> retained;
        for (const auto& interim : response.informational_responses()) {
            retained.push_back(interim.status());
            if (interim.status() == ruvia::http_status::early_hints) {
                EXPECT_EQ(ruvia::find_unique_http_header(interim.headers(), "link").value_, preload);
            }
        }
        EXPECT_EQ(retained, expected_statuses);
        EXPECT_FALSE(response.header("link").has_value());
        EXPECT_EQ(response_text(co_await response.collect_body()), final_body);
        EXPECT_FALSE((co_await response.body().read()).has_value());

        auto next = co_await client.ref().get("/next").send();
        EXPECT_TRUE(next.connection_info().reused_);
        EXPECT_EQ(next.connection_info().id_, response.connection_info().id_);
        EXPECT_EQ(response_text(co_await next.collect_body()), "next");
    };
    run_operation(worker, io, [&]() -> ruvia::task<void> {
        co_await run_against(client, origin, requests, operation);
    });
    EXPECT_EQ(unexpected_body_bytes, 0U);
}

}  // namespace ruvia::http_client_test::http_client_pool_test

TEST(Ruvia, http2_client_releases_streaming_upload_on_100_after_early_hints) {
    http_client_pool_test::expect_continue_upload(true);
}

TEST(Ruvia, http2_client_stops_streaming_upload_on_final_before_100) {
    http_client_pool_test::expect_continue_upload(false);
}

TEST(Ruvia, http2_client_keeps_early_hints_ordered_and_isolated_across_streams) {
    using namespace http_client_pool_test;
    auto& io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    scripted_origin origin(io, worker.handle_);
    constexpr std::array first_fields{
        ruvia::http_header_view{"link", "</main.css>; rel=preload; as=style"},
        ruvia::http_header_view{"link", "</app.js>; rel=preload; as=script"},
    };
    constexpr std::array second_fields{ruvia::http_header_view{"link", "</font.woff2>; rel=preload; as=font"}};
    constexpr std::string_view final_link = "</index>; rel=canonical";
    const auto script = [&]() -> asio::awaitable<void> {
        tcp_origin_connection peer(origin, co_await origin.acceptor().async_accept(asio::use_awaitable));
        const auto hinted = co_await peer.next_request();
        EXPECT_EQ(hinted.request_view().path_, "/hints");
        auto& connection = peer.connection();
        if (connection.submit_interim_response_head(hinted.stream_id(), ruvia::http_interim_response_head(ruvia::http_status::early_hints, first_fields)) != ruvia::http_submit_status::accepted ||
            !co_await peer.flush()) {
            throw std::runtime_error("first scripted HTTP/2 early hints rejected");
        }

        auto sibling = co_await peer.next_request();
        EXPECT_EQ(sibling.request_view().path_, "/sibling");
        ruvia::http_response final;
        final.header("link", final_link);
        final.body("hinted response");
        if (connection.submit_interim_response_head(hinted.stream_id(), ruvia::http_interim_response_head(ruvia::http_status::early_hints, second_fields)) != ruvia::http_submit_status::accepted ||
            !std::holds_alternative<ruvia::http_buffered_response_write_plan>(connection.submit_response_head(hinted.stream_id(), final, ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, final))) ||
            connection.submit_data(hinted.stream_id(), final.body(), ruvia::http2_end_stream::end_stream, final.body().size()).status_ != ruvia::http_data_submit_status::complete ||
            !co_await peer.flush()) {
            throw std::runtime_error("remaining scripted HTTP/2 response rejected");
        }
        peer.respond(std::move(sibling), "sibling response");
        co_await peer.read_until_end();
    };
    origin.start(script());
    const auto url = "http://127.0.0.1:" + std::to_string(origin.port());
    auto config = http2_client_config(url);
    config.max_concurrent_http2_streams_per_connection_ = 2;
    ruvia::http_client client(worker.loop_, config);
    ruvia::task_scope requests(worker.handle_);
    ruvia::worker_signal first_hint_entered(worker.handle_);
    ruvia::worker_signal release_first_hint(worker.handle_);
    ruvia::worker_signal hinted_done(worker.handle_);
    std::size_t callbacks = 0;
    bool final_received = false;
    std::optional<std::uint64_t> sibling_connection;
    std::exception_ptr failure;
    const auto expect_fields = [](std::span<const ruvia::http_header> actual, std::span<const ruvia::http_header_view> expected) {
        ASSERT_EQ(actual.size(), expected.size());
        for (std::size_t index = 0; index < expected.size(); ++index) {
            EXPECT_EQ(actual[index].name(), expected[index].name());
            EXPECT_EQ(actual[index].value(), expected[index].value());
        }
    };
    const auto send_with_hints = [&]() -> ruvia::task<void> {
        try {
            auto request = client.ref().get("/hints");
            request.configure({.informational_ = [&](ruvia::http_status_code status, std::span<const ruvia::http_header> fields, ruvia::stop_token) -> ruvia::task<void> {
                EXPECT_EQ(status, ruvia::http_status::early_hints);
                if (++callbacks == 1) {
                    first_hint_entered.notify();
                    co_await release_first_hint.wait();
                    expect_fields(fields, first_fields);
                } else {
                    expect_fields(fields, second_fields);
                }
            }});
            auto response = co_await std::move(request).send();
            final_received = true;
            first_hint_entered.notify();
            EXPECT_EQ(response.protocol_version(), ruvia::http_protocol_version::http2);
            EXPECT_EQ(sibling_connection, response.connection_info().id_);
            EXPECT_EQ(response.status(), ruvia::http_status::ok);
            const auto link = response.unique_header("link");
            EXPECT_EQ(link.status_, ruvia::unique_lookup_status::found);
            EXPECT_EQ(link.value_, final_link);
            EXPECT_EQ(response_text(co_await response.collect_body()), "hinted response");
            const auto hints = response.informational_responses();
            EXPECT_EQ(hints.size(), 2U);
            if (hints.size() == 2) {
                EXPECT_EQ(hints[0].status(), ruvia::http_status::early_hints);
                EXPECT_EQ(hints[1].status(), ruvia::http_status::early_hints);
                expect_fields(hints[0].headers(), first_fields);
                expect_fields(hints[1].headers(), second_fields);
            }
        } catch (...) {
            failure = std::current_exception();
            first_hint_entered.notify();
        }
        hinted_done.notify();
    };
    const auto operation = [&]() -> ruvia::task<void> {
        requests.spawn(send_with_hints());
        co_await first_hint_entered.wait();
        if (!failure) {
            try {
                // This stream must complete while the first observer is suspended,
                // even though the peer has already sent the other hint and final response.
                auto sibling = co_await client.ref().get("/sibling").send();
                sibling_connection = sibling.connection_info().id_;
                EXPECT_EQ(sibling.status(), ruvia::http_status::ok);
                EXPECT_FALSE(sibling.header("link"));
                EXPECT_TRUE(sibling.informational_responses().empty());
                EXPECT_EQ(response_text(co_await sibling.collect_body()), "sibling response");
                EXPECT_EQ(callbacks, 1U);
                EXPECT_FALSE(final_received);
            } catch (...) {
                release_first_hint.notify();
                throw;
            }
        }
        release_first_hint.notify();
        co_await hinted_done.wait();
        if (failure) {
            std::rethrow_exception(failure);
        }
        EXPECT_TRUE(final_received);
        EXPECT_EQ(callbacks, 2U);
    };
    run_operation(worker, io, [&]() -> ruvia::task<void> {
        co_await run_against(client, origin, requests, operation);
    });
}

TEST(Ruvia, http2_client_waits_for_trailers_after_consuming_the_declared_body_with_early_hints) {
    using namespace http_client_pool_test;
    auto& io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    scripted_origin origin(io, worker.handle_);
    const auto script = [&]() -> asio::awaitable<void> {
        tcp_origin_connection peer(origin, co_await origin.acceptor().async_accept(asio::use_awaitable));
        const auto request = co_await peer.next_request();
        const auto stream_id = request.stream_id();
        auto& connection = peer.connection();
        constexpr std::array hints{ruvia::http_header_view{"Link", "</style.css>; rel=preload; as=style"}};
        ruvia::http_response final;
        final.header("Content-Length", "1");
        final.header("Trailer", "ETag");
        if (connection.submit_interim_response_head(stream_id, ruvia::http_interim_response_head(ruvia::http_status::early_hints, hints)) != ruvia::http_submit_status::accepted ||
            !std::holds_alternative<ruvia::http_response_stream_commit_plan>(connection.submit_streaming_response_head(stream_id, std::move(final), ruvia::http_response_trailer_intent::present)) ||
            connection.submit_data(stream_id, "x", ruvia::http2_end_stream::keep_open, 1).status_ != ruvia::http_data_submit_status::complete ||
            !co_await peer.flush()) {
            throw std::runtime_error("scripted HTTP/2 response rejected");
        }

        co_await origin.wait_for_release();
        constexpr std::array trailers{ruvia::http_header_view{"ETag", "\"finished\""}};
        if (connection.finish_response(stream_id, ruvia::validate_http_response_trailers(trailers)) != ruvia::http_finish_status::accepted ||
            !co_await peer.flush()) {
            throw std::runtime_error("scripted HTTP/2 trailers rejected");
        }
        co_await peer.read_until_end();
    };
    origin.start(script());
    const auto url = "http://127.0.0.1:" + std::to_string(origin.port());
    ruvia::http_client client(worker.loop_, http2_client_config(url));
    ruvia::task_scope requests(worker.handle_);
    const auto operation = [&]() -> ruvia::task<void> {
        try {
            auto response = co_await client.ref().get("/trailered").send();
            EXPECT_EQ(response.status(), ruvia::http_status::ok);
            EXPECT_EQ(response.content_length(), 1U);
            EXPECT_EQ(co_await response.body().read_text(), "x");
            // RFC 9113 §8.1: matching Content-Length does not end the stream.
            EXPECT_FALSE(response.body().complete());
            EXPECT_FALSE(response.trailer("etag"));

            origin.release();
            EXPECT_FALSE(co_await response.body().read_text());
            EXPECT_TRUE(response.body().complete());
            EXPECT_EQ(response.trailer("etag"), "\"finished\"");
        } catch (...) {
            origin.release();
            throw;
        }
    };
    run_operation(worker, io, [&]() -> ruvia::task<void> {
        co_await run_against(client, origin, requests, operation);
    });
}

TEST(Ruvia, http2_client_drains_a_trailered_get_after_dropping_its_sibling) {
    using namespace http_client_pool_test;
    auto& io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    scripted_origin origin(io, worker.handle_);
    const std::string tail(32 * 1024, 'b');
    std::optional<ruvia::http2_error_code> dropped_reset;
    const auto script = [&]() -> asio::awaitable<void> {
        // All three requests must arrive on this one socket. The first two
        // must overlap: neither response starts until both GETs are open.
        tcp_origin_connection peer(origin, co_await origin.acceptor().async_accept(asio::use_awaitable));
        const auto dropped = co_await peer.next_request();
        origin.advance();
        const auto slow = co_await peer.next_request();
        const auto dropped_request = dropped.build_request();
        const auto slow_request = slow.build_request();
        EXPECT_EQ(dropped_request.target(), "/drop");
        EXPECT_EQ(slow_request.target(), "/slow");

        auto& connection = peer.connection();
        ruvia::http_response head;
        const auto length = std::to_string(tail.size() + 1);
        head.header("Content-Length", length);
        head.header("Trailer", "ETag");
        if (!std::holds_alternative<ruvia::http_response_stream_commit_plan>(connection.submit_streaming_response_head(slow.stream_id(), std::move(head), ruvia::http_response_trailer_intent::present)) ||
            !std::holds_alternative<ruvia::http_response_stream_commit_plan>(connection.submit_streaming_response_head(dropped.stream_id(), ruvia::http_response{})) ||
            connection.submit_data(slow.stream_id(), "a", ruvia::http2_end_stream::keep_open, 1).consumed_bytes_ != 1 ||
            connection.submit_data(dropped.stream_id(), "x", ruvia::http2_end_stream::keep_open, 1).consumed_bytes_ != 1) {
            throw std::runtime_error("scripted HTTP/2 response prefixes rejected");
        }
        const auto receive = [&](const ruvia::http2_event& event) {
            if (const auto* closed = event.stream_closed(); closed != nullptr && closed->stream_id() == dropped.stream_id() && closed->source() == ruvia::http_stream_close_source::peer) {
                dropped_reset = closed->error_as<ruvia::http2_error_code>();
            }
        };
        auto next = co_await peer.next_request(receive);
        const auto next_request = next.build_request();
        EXPECT_EQ(next_request.target(), "/after-drop");
        constexpr std::array trailers{ruvia::http_header_view{"ETag", "\"finished\""}};
        if (connection.submit_data(slow.stream_id(), tail, ruvia::http2_end_stream::keep_open, tail.size()).consumed_bytes_ != tail.size() ||
            connection.finish_response(slow.stream_id(), ruvia::validate_http_response_trailers(trailers)) != ruvia::http_finish_status::accepted ||
            !co_await peer.flush()) {
            throw std::runtime_error("scripted HTTP/2 trailing response rejected");
        }
        // The third response puts its completion after the slow stream's
        // END_STREAM, without waiting for its application to read again.
        peer.respond(std::move(next), "reused");
        co_await peer.read_until_end(receive);
    };
    origin.start(script());
    const std::string url = "http://127.0.0.1:" + std::to_string(origin.port());
    ruvia::http_client client(worker.attachment_.loop(), http2_client_config(url));
    ruvia::task_scope requests(worker.handle_);
    ruvia::worker_signal drop_finished(worker.handle_);
    std::optional<std::uint64_t> dropped_connection;
    std::exception_ptr drop_failure;
    bool drop_done = false;
    struct application_drop final : std::exception {};
    const auto drop = [&]() -> ruvia::task<void> {
        try {
            auto response = co_await client.ref().get("/drop").send();
            EXPECT_EQ(co_await response.body().read_text(), "x");
            dropped_connection = response.connection_info().id_;
            throw application_drop{};
        } catch (const application_drop&) {
            // Unwinding destroyed an incomplete response owned by the app.
        } catch (...) {
            drop_failure = std::current_exception();
        }
        drop_done = true;
        drop_finished.notify();
    };
    const auto operation = [&]() -> ruvia::task<void> {
        co_await run_against(client, origin, requests, [&]() -> ruvia::task<void> {
            requests.spawn(drop());
            co_await origin.reach(1);
            auto slow = co_await client.ref().get("/slow").send();
            EXPECT_EQ(slow.protocol_version(), ruvia::http_protocol_version::http2);
            const auto first = co_await slow.body().read_text();
            EXPECT_EQ(first, "a");
            EXPECT_FALSE(slow.trailer("etag"));

            while (!drop_done) {
                co_await drop_finished.wait();
            }
            if (drop_failure) {
                std::rethrow_exception(drop_failure);
            }
            EXPECT_EQ(dropped_connection, slow.connection_info().id_);
            auto next = co_await client.ref().get("/after-drop").send();
            EXPECT_EQ(next.connection_info().id_, slow.connection_info().id_);
            EXPECT_EQ(response_text(co_await next.collect_body()), "reused");

            EXPECT_EQ(first, "a");
            EXPECT_EQ(slow.trailer("etag"), "\"finished\"");
            EXPECT_FALSE(slow.header("etag"));
            EXPECT_FALSE(slow.body().complete());
            EXPECT_EQ(response_text(co_await slow.collect_body()), tail);
            EXPECT_FALSE(co_await slow.body().read_text());
            EXPECT_TRUE(slow.body().complete());
            EXPECT_EQ(slow.trailer("etag"), "\"finished\"");
        });
    };
    run_operation(worker, io, operation);
    EXPECT_EQ(dropped_reset, ruvia::http2_error_code::cancel);
}

// A stream timeout on a session that read nothing since the stream's head
// evicts the session: the client closes the black-holed connection instead of
// returning it to idle, and the next request opens a new one.
TEST(Ruvia, http2_client_stream_timeout_evicts_a_silent_session) {
    using namespace http_client_pool_test;
    auto& io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    scripted_origin origin(io, worker.handle_);
    unsigned connections = 0;
    const auto script = [&]() -> asio::awaitable<void> {
        {
            tcp_origin_connection silent(origin, co_await origin.acceptor().async_accept(asio::use_awaitable));
            ++connections;
            (void)co_await silent.flush();
            // A complete exchange settles the SETTINGS handshake first.
            silent.respond(co_await silent.next_request(), "prime");
            (void)co_await silent.flush();
            // Then the peer never answers or writes again. Only the client's
            // eviction ends this connection before the next one is served.
            [[maybe_unused]] const auto held = co_await silent.next_request();
            co_await silent.read_until_end();
        }
        tcp_origin_connection fresh(origin, co_await origin.acceptor().async_accept(asio::use_awaitable));
        ++connections;
        (void)co_await fresh.flush();
        fresh.respond(co_await fresh.next_request(), "fresh");
        (void)co_await fresh.flush();
        co_await fresh.read_until_end();
    };
    origin.start(script());
    const std::string config_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(origin.port())));
    auto config = http2_client_config(config_url);
    config.read_timeout_ = std::chrono::milliseconds(200);
    ruvia::http_client client(worker.attachment_.loop(), config);
    ruvia::task_scope requests(worker.handle_);
    auto operation = [&]() -> ruvia::task<void> {
        co_await run_against(client, origin, requests, [&]() -> ruvia::task<void> {
            auto prime = co_await client.ref().get("/prime").send();
            EXPECT_EQ(response_text(co_await prime.collect_body()), "prime");
            const auto started = std::chrono::steady_clock::now();
            std::optional<std::error_code> code;
            try {
                (void)co_await client.ref().get("/silent").send();
            } catch (const ruvia::http_client_error& error) {
                code = error.code();
            }
            EXPECT_TRUE(code == std::make_error_code(std::errc::timed_out));
            EXPECT_TRUE(std::chrono::steady_clock::now() - started < std::chrono::seconds(3));
            auto fresh = co_await client.ref().get("/fresh").send();
            EXPECT_EQ(response_text(co_await fresh.collect_body()), "fresh");
        });
    };
    run_operation(worker, io, operation);
    EXPECT_EQ(connections, 2U);
}

// A stream timeout on a session that delivered bytes for another stream since
// the timed-out stream's head resets only that stream: the next request
// reuses the session.
TEST(Ruvia, http2_client_stream_timeout_keeps_a_session_that_answers_other_streams) {
    using namespace http_client_pool_test;
    auto& io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    scripted_origin origin(io, worker.handle_);
    const auto script = [&]() -> asio::awaitable<void> {
        // The only connection: a second one would never be served.
        tcp_origin_connection only(origin, co_await origin.acceptor().async_accept(asio::use_awaitable));
        (void)co_await only.flush();
        [[maybe_unused]] const auto stalled = co_await only.next_request();
        origin.advance();
        only.respond(co_await only.next_request(), "answered");
        (void)co_await only.flush();
        only.respond(co_await only.next_request(), "after");
        (void)co_await only.flush();
        co_await only.read_until_end();
    };
    origin.start(script());
    const std::string config_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(origin.port())));
    auto config = http2_client_config(config_url);
    config.read_timeout_ = std::chrono::milliseconds(300);
    ruvia::http_client client(worker.attachment_.loop(), config);
    ruvia::task_scope requests(worker.handle_);
    std::optional<std::error_code> stalled_code;
    bool stalled_done = false;
    ruvia::worker_signal done_signal(worker.handle_);
    const auto send_stalled = [&]() -> ruvia::task<void> {
        try {
            (void)co_await client.ref().get("/stall").send();
        } catch (const ruvia::http_client_error& error) {
            stalled_code = error.code();
        }
        stalled_done = true;
        done_signal.notify();
    };
    auto operation = [&]() -> ruvia::task<void> {
        co_await run_against(client, origin, requests, [&]() -> ruvia::task<void> {
            requests.spawn(send_stalled());
            // The stalled head reached the peer before the answered one.
            co_await origin.reach(1);
            auto answered = co_await client.ref().get("/answer").send();
            EXPECT_EQ(response_text(co_await answered.collect_body()), "answered");
            while (!stalled_done) {
                co_await done_signal.wait();
            }
            EXPECT_TRUE(stalled_code == std::make_error_code(std::errc::timed_out));
            auto after = co_await client.ref().get("/after").send();
            EXPECT_EQ(response_text(co_await after.collect_body()), "after");
        });
    };
    run_operation(worker, io, operation);
}

// idle_timeout_ closes an HTTP/2 connection once its last stream is gone,
// with GOAWAY before the close (RFC 9113 section 6.8).
TEST(Ruvia, http2_client_idle_timeout_closes_a_connection_without_streams) {
    auto& io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    http2_liveness_peer peer(io, worker.handle_, http2_liveness_peer::mode_type::answer);
    peer.start();
    const std::string config_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(peer.port())));
    auto config = local_http2_client_config(config_url);
    config.idle_timeout_ = std::chrono::milliseconds(100);
    ruvia::http_client client(worker.attachment_.loop(), config);
    auto operation = [&]() -> ruvia::task<void> {
        auto response = co_await client.ref().get("/ok").send();
        EXPECT_EQ(response_text(co_await response.collect_body()), "ok");
        // Only the idle bound closes the connection before the guard does.
        co_await peer.wait();
        EXPECT_TRUE(peer.idle_for_ < std::chrono::seconds(5));
        EXPECT_TRUE(peer.goaway_received_);
        co_await client.shutdown();
    };
    run_operation(worker, io, operation);
}

// http2_ping_interval_: a connection that stays silent for an interval gets a
// PING, and one that stays silent for another fails with timeout.
TEST(Ruvia, http2_client_ping_fails_a_silent_connection) {
    auto& io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    http2_liveness_peer peer(io, worker.handle_, http2_liveness_peer::mode_type::silent_after_request);
    peer.start();
    const std::string config_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(peer.port())));
    auto config = local_http2_client_config(config_url);
    config.read_timeout_ = std::nullopt;
    config.http2_ping_interval_ = std::chrono::milliseconds(100);
    ruvia::http_client client(worker.attachment_.loop(), config);
    auto operation = [&]() -> ruvia::task<void> {
        const auto started = std::chrono::steady_clock::now();
        std::optional<std::error_code> code;
        try {
            (void)co_await client.ref().get("/silent").send();
        } catch (const ruvia::http_client_error& error) {
            code = error.code();
        }
        EXPECT_TRUE(code == std::make_error_code(std::errc::timed_out));
        EXPECT_TRUE(std::chrono::steady_clock::now() - started < std::chrono::seconds(10));
        // The failed session closed its transport.
        co_await peer.wait();
        co_await client.shutdown();
    };
    run_operation(worker, io, operation);
}

// A peer that acknowledges the liveness PINGs keeps a quiet connection alive
// beyond two intervals.
TEST(Ruvia, http2_client_ping_ack_keeps_a_quiet_connection_alive) {
    auto& io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    http2_liveness_peer peer(io, worker.handle_, http2_liveness_peer::mode_type::answer_after_pings);
    peer.start();
    const std::string config_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(peer.port())));
    auto config = local_http2_client_config(config_url);
    config.read_timeout_ = std::nullopt;
    config.http2_ping_interval_ = std::chrono::milliseconds(100);
    ruvia::http_client client(worker.attachment_.loop(), config);
    auto operation = [&]() -> ruvia::task<void> {
        auto response = co_await client.ref().get("/slow").send();
        EXPECT_EQ(response_text(co_await response.collect_body()), "ok");
        co_await client.shutdown();
        co_await peer.wait();
    };
    run_operation(worker, io, operation);
}

// A draining HTTP/2 session never holds a new request beyond acquire_timeout_,
// even without a request timeout: the wait for the slot's reconnect is a
// connection acquisition (Pingora never reuses a shutting-down connection).
TEST(Ruvia, http2_client_draining_session_bounds_a_new_request_by_acquire_timeout) {
    using namespace http_client_pool_test;
    auto& io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    scripted_origin origin(io, worker.handle_);
    const auto script = [&]() -> asio::awaitable<void> {
        tcp_origin_connection first(origin, co_await origin.acceptor().async_accept(asio::use_awaitable));
        (void)co_await first.flush();
        // The held request stays open across the drain.
        [[maybe_unused]] const auto held = co_await first.next_request();
        EXPECT_EQ(first.connection().begin_drain(), ruvia::http_submit_status::accepted);
        co_await first.finish_drain();
        origin.advance();
        co_await first.read_until_end();
    };
    origin.start(script());
    const std::string config_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(origin.port())));
    auto config = http2_client_config(config_url);
    config.request_timeout_ = std::nullopt;
    config.acquire_timeout_ = std::chrono::milliseconds(200);
    ruvia::http_client client(worker.attachment_.loop(), config);
    ruvia::task_scope requests(worker.handle_);
    auto operation = [&]() -> ruvia::task<void> {
        co_await run_against(client, origin, requests, [&]() -> ruvia::task<void> {
            requests.spawn(send_and_discard(client, "/hold"));
            co_await origin.reach(1);
            const auto started = std::chrono::steady_clock::now();
            std::optional<std::error_code> code;
            try {
                (void)co_await client.ref().with_options({.timeout_ = std::chrono::seconds(5)}).get("/next").send();
            } catch (const ruvia::http_client_error& error) {
                code = error.code();
            }
            EXPECT_TRUE(code == std::make_error_code(std::errc::timed_out));
            EXPECT_TRUE(std::chrono::steady_clock::now() - started < std::chrono::seconds(3));
        });
    };
    run_operation(worker, io, operation);
}

// A request routed to a draining HTTP/2 session uses a free, unconnected slot
// instead of waiting for the drain. With two connections of two streams each,
// leases alternate between the slots: /b and /c complete in that order, so
// /next takes the lease of the draining slot.
TEST(Ruvia, http2_client_draining_session_yields_to_a_free_slot) {
    using namespace http_client_pool_test;
    auto& io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    scripted_origin origin(io, worker.handle_);
    const auto script = [&]() -> asio::awaitable<void> {
        tcp_origin_connection draining(origin, co_await origin.acceptor().async_accept(asio::use_awaitable));
        (void)co_await draining.flush();
        [[maybe_unused]] const auto held = co_await draining.next_request();
        origin.advance();
        // Requests share the session while its two streams last.
        auto c = co_await draining.next_request();
        origin.advance();
        tcp_origin_connection closing(origin, co_await origin.acceptor().async_accept(asio::use_awaitable));
        (void)co_await closing.flush();
        auto b = co_await closing.next_request();
        origin.advance();
        closing.respond(std::move(b), "b");
        (void)co_await closing.flush();
        // The peer ends this connection: its slot becomes free and unconnected.
        closing.end_output();
        co_await origin.wait_for_release();
        draining.respond(std::move(c), "c");
        (void)co_await draining.flush();
        EXPECT_EQ(draining.connection().begin_drain(), ruvia::http_submit_status::accepted);
        co_await draining.finish_drain();
        origin.advance();
        tcp_origin_connection fresh(origin, co_await origin.acceptor().async_accept(asio::use_awaitable));
        (void)co_await fresh.flush();
        fresh.respond(co_await fresh.next_request(), "next");
        (void)co_await fresh.flush();
        co_await closing.read_until_end();
        co_await fresh.read_until_end();
        co_await draining.read_until_end();
    };
    origin.start(script());
    const std::string config_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(origin.port())));
    auto config = http2_client_config(config_url);
    config.connection_limits_.max_open_ = 2;
    config.max_concurrent_http2_streams_per_connection_ = 2;
    config.acquire_timeout_ = std::chrono::milliseconds(300);
    ruvia::http_client client(worker.attachment_.loop(), config);
    ruvia::task_scope requests(worker.handle_);
    std::optional<std::string> b_body;
    std::optional<std::string> c_body;
    bool b_done = false;
    bool c_done = false;
    ruvia::worker_signal done_signal(worker.handle_);
    auto operation = [&]() -> ruvia::task<void> {
        co_await run_against(client, origin, requests, [&]() -> ruvia::task<void> {
            requests.spawn(send_and_discard(client, "/hold"));
            co_await origin.reach(1);
            requests.spawn(send_and_keep(client, "/c", c_body, c_done, done_signal));
            co_await origin.reach(2);
            requests.spawn(send_and_keep(client, "/b", b_body, b_done, done_signal));
            co_await origin.reach(3);
            while (!b_done) {
                co_await done_signal.wait();
            }
            // Its driver releases the lease after the body completed.
            (void)co_await ruvia::sleep_for(worker.handle_, std::chrono::milliseconds(50));
            origin.release();
            while (!c_done) {
                co_await done_signal.wait();
            }
            co_await origin.reach(4);
            // The ended connection's session retires meanwhile.
            (void)co_await ruvia::sleep_for(worker.handle_, std::chrono::milliseconds(100));
            EXPECT_TRUE(b_body == std::optional<std::string>(std::string("b")));
            EXPECT_TRUE(c_body == std::optional<std::string>(std::string("c")));
            auto next = co_await client.ref().get("/next").send();
            EXPECT_EQ(response_text(co_await next.collect_body()), "next");
        });
    };
    run_operation(worker, io, operation);
}

// An idempotent request whose reused HTTP/2 connection fails at the transport
// after its head was sent is retried once on a new connection, like an HTTP/1
// exchange (Pingora RetryType::ReusedOnly); a non-idempotent one is not.
TEST(Ruvia, http2_client_retries_only_idempotent_requests_after_a_reused_connection_fails) {
    using namespace http_client_pool_test;
    auto& io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    scripted_origin origin(io, worker.handle_);
    unsigned connections = 0;
    const auto script = [&]() -> asio::awaitable<void> {
        {
            tcp_origin_connection first(origin, co_await origin.acceptor().async_accept(asio::use_awaitable));
            ++connections;
            (void)co_await first.flush();
            first.respond(co_await first.next_request(), "prime");
            (void)co_await first.flush();
            (void)co_await first.next_request();
            // No GOAWAY: an L4 middlebox reset, for example.
            first.close();
        }
        tcp_origin_connection second(origin, co_await origin.acceptor().async_accept(asio::use_awaitable));
        ++connections;
        (void)co_await second.flush();
        second.respond(co_await second.next_request(), "retried");
        (void)co_await second.flush();
        (void)co_await second.next_request();
        second.close();
        std::error_code accept_error;
        [[maybe_unused]] auto extra = co_await origin.acceptor().async_accept(asio::redirect_error(asio::use_awaitable, accept_error));
        if (!accept_error) {
            ++connections;
        }
    };
    origin.start(script());
    const std::string client_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(origin.port())));
    ruvia::http_client client(worker.attachment_.loop(), http2_client_config(client_url));
    ruvia::task_scope requests(worker.handle_);
    auto operation = [&]() -> ruvia::task<void> {
        co_await run_against(client, origin, requests, [&]() -> ruvia::task<void> {
            auto prime = co_await client.ref().get("/prime").send();
            EXPECT_EQ(response_text(co_await prime.collect_body()), "prime");
            auto retried = co_await client.ref().get("/retry").send();
            EXPECT_EQ(response_text(co_await retried.collect_body()), "retried");
            std::optional<std::error_code> post_failure;
            try {
                (void)co_await client.ref().request("POST", "/post").send();
            } catch (const ruvia::http_client_error& error) {
                post_failure = error.code();
            }
            EXPECT_TRUE(post_failure == ruvia::make_error_code(ruvia::http_client_errc::io_error));
            const auto stats = client.ref().stats();
            EXPECT_EQ(stats.completed_requests_, std::size_t{2});
            EXPECT_EQ(stats.failed_requests_, std::size_t{1});
        });
    };
    run_operation(worker, io, operation);
    EXPECT_EQ(connections, 2U);
}

// A peer SETTINGS_MAX_CONCURRENT_STREAMS below the local limit parks a request
// for stream capacity at most acquire_timeout_, even without a request
// timeout; a parked request proceeds once a stream closes.
TEST(Ruvia, http2_client_stream_capacity_wait_is_an_acquisition) {
    using namespace http_client_pool_test;
    auto& io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    scripted_origin origin(io, worker.handle_);
    const auto script = [&]() -> asio::awaitable<void> {
        tcp_origin_connection only(origin, co_await origin.acceptor().async_accept(asio::use_awaitable));
        (void)co_await only.flush(std::uint8_t{1});
        auto held = co_await only.next_request();
        origin.advance();
        co_await origin.wait_for_release();
        only.respond(std::move(held), "held");
        (void)co_await only.flush();
        only.respond(co_await only.next_request(), "after");
        (void)co_await only.flush();
        co_await only.read_until_end();
    };
    origin.start(script());
    const std::string config_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(origin.port())));
    auto config = http2_client_config(config_url);
    config.request_timeout_ = std::nullopt;
    config.acquire_timeout_ = std::chrono::milliseconds(500);
    ruvia::http_client client(worker.attachment_.loop(), config);
    ruvia::task_scope requests(worker.handle_);
    std::optional<std::string> held_body;
    std::optional<std::string> after_body;
    bool held_done = false;
    bool after_done = false;
    ruvia::worker_signal done_signal(worker.handle_);
    auto operation = [&]() -> ruvia::task<void> {
        co_await run_against(client, origin, requests, [&]() -> ruvia::task<void> {
            requests.spawn(send_and_keep(client, "/held", held_body, held_done, done_signal));
            co_await origin.reach(1);
            const auto started = std::chrono::steady_clock::now();
            std::optional<std::error_code> code;
            try {
                (void)co_await client.ref().with_options({.timeout_ = std::chrono::seconds(5)}).get("/blocked").send();
            } catch (const ruvia::http_client_error& error) {
                code = error.code();
            }
            EXPECT_TRUE(code == std::make_error_code(std::errc::timed_out));
            EXPECT_TRUE(std::chrono::steady_clock::now() - started < std::chrono::seconds(3));
            requests.spawn(send_and_keep(client, "/after", after_body, after_done, done_signal));
            // Parked for capacity before the held stream closes.
            (void)co_await ruvia::sleep_for(worker.handle_, std::chrono::milliseconds(50));
            origin.release();
            while (!held_done || !after_done) {
                co_await done_signal.wait();
            }
            EXPECT_TRUE(held_body == std::optional<std::string>(std::string("held")));
            EXPECT_TRUE(after_body == std::optional<std::string>(std::string("after")));
        });
    };
    run_operation(worker, io, operation);
}

// RFC 9113 section 7: RST_STREAM(HTTP_1_1_REQUIRED) before any response head
// makes a negotiate client retry the request over HTTP/1.1, and every later
// connection offers only http/1.1 (Pingora's prefer_h1).
TEST(Ruvia, http_client_retries_over_http11_after_http11_required) {
    using namespace http_client_pool_test;
    auto& io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    ruvia::test::tls_identity identity("localhost");
    // Whether each handshake offered h2; the origin selects it when offered.
    std::vector<bool> offered_h2;
    SSL_CTX_set_alpn_select_cb(identity.context_.native_handle(), [](SSL*, const unsigned char** out, unsigned char* outlen, const unsigned char* in, unsigned int inlen, void* arg) -> int {
        bool h2 = false;
        const unsigned char* http11 = nullptr;
        for (unsigned int pos = 0; pos < inlen;) {
            const unsigned int len = in[pos++];
            if (pos + len > inlen) {
                break;
            }
            const std::string_view protocol(reinterpret_cast<const char*>(in + pos), len);
            if (protocol == "h2") {
                h2 = true;
                *out = in + pos;
                *outlen = static_cast<unsigned char>(len);
            } else if (protocol == "http/1.1") {
                http11 = in + pos;
            }
            pos += len;
        }
        static_cast<std::vector<bool>*>(arg)->push_back(h2);
        if (h2) {
            return SSL_TLSEXT_ERR_OK;
        }
        if (http11 != nullptr) {
            *out = http11;
            *outlen = 8;
            return SSL_TLSEXT_ERR_OK;
        }
        return SSL_TLSEXT_ERR_NOACK;
    }, &offered_h2);
    scripted_origin origin(io, worker.handle_);
    using tls_stream = asio::ssl::stream<asio::ip::tcp::socket>;
    const auto script = [&]() -> asio::awaitable<void> {
        {
            tls_stream stream(co_await origin.acceptor().async_accept(asio::use_awaitable), identity.context_);
            co_await stream.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
            http2_origin_connection<tls_stream> refusing(origin, std::move(stream));
            (void)co_await refusing.flush();
            refusing.refuse(co_await refusing.next_request(), ruvia::http2_error_code::http11_required);
            (void)co_await refusing.flush();
            co_await refusing.read_until_end();
        }
        tls_stream stream(co_await origin.acceptor().async_accept(asio::use_awaitable), identity.context_);
        origin.watch(stream.lowest_layer());
        co_await stream.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
        for (const std::string_view body : {std::string_view("h1-ok"), std::string_view("h1-again")}) {
            std::string request{};
            co_await asio::async_read_until(stream, asio::dynamic_buffer(request), "\r\n\r\n", asio::use_awaitable);
            const std::string response = std::move(std::string("HTTP/1.1 200 OK\r\nContent-Length: ").append(std::to_string(body.size()))) + "\r\n\r\n" + std::string(body);
            co_await asio::async_write(stream, asio::buffer(response), asio::use_awaitable);
        }
        std::array<char, 64> input{};
        std::error_code error;
        while (!error) {
            (void)co_await stream.async_read_some(asio::buffer(input), asio::redirect_error(asio::use_awaitable, error));
        }
    };
    origin.start(script());
    const std::string config_url = std::move(std::string("https://localhost:").append(std::to_string(origin.port())));
    auto config = local_http_client_config(config_url);
    config.tls_.ca_file_ = identity.ca_file_;
    config.connection_limits_.max_open_ = 1;
    config.request_timeout_ = std::chrono::seconds(5);
    ruvia::http_client client(worker.attachment_.loop(), config);
    ruvia::task_scope requests(worker.handle_);
    auto operation = [&]() -> ruvia::task<void> {
        co_await run_against(client, origin, requests, [&]() -> ruvia::task<void> {
            auto first = co_await client.ref().get("/first").send();
            EXPECT_TRUE(first.protocol_version() == ruvia::http_protocol_version::http11);
            EXPECT_EQ(response_text(co_await first.collect_body()), "h1-ok");
            auto second = co_await client.ref().get("/second").send();
            EXPECT_TRUE(second.protocol_version() == ruvia::http_protocol_version::http11);
            EXPECT_EQ(response_text(co_await second.collect_body()), "h1-again");
        });
    };
    run_operation(worker, io, operation);
    SSL_CTX_set_alpn_select_cb(identity.context_.native_handle(), nullptr, nullptr);
    EXPECT_TRUE(offered_h2 == std::vector<bool>({true, false}));
}
