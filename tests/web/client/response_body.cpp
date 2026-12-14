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
#include <tl/expected.hpp>

#include "content_decoding_fixture.h"
#include "http_client_fixture.h"
#include "http_server_fixture.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/controller.h"
#include "ruvia/event_loop.h"
#include "ruvia/http1_chunked_body.h"
#if defined(RUVIA_ENABLE_HTTP2)
#include "ruvia/http2_connection.h"
#endif
#include "ruvia/http_client.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_content_codec.h"
#include "ruvia/http_content_coding.h"
#include "ruvia/http_header.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_stream.h"
#include "ruvia/model_json.h"
#include "ruvia/move_only_function.h"
#include "ruvia/streaming.h"
#include "ruvia/task_scope.h"
#include "ruvia/worker_signal.h"
#include "worker_task_fixture.h"
namespace response_body_test {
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

class loopback_response_server final {
public:
    loopback_response_server(asio::io_context& io_context, const ruvia::worker_ref& worker_value, std::initializer_list<std::string_view> bodies, std::chrono::milliseconds response_delay = std::chrono::milliseconds::zero(), bool close_without_response = false, std::size_t responses_before_close = 0) :
        io_context_(io_context),
        acceptor_(io_context, {asio::ip::tcp::v4(), std::uint16_t{0}}),
        done_(worker_value),
        response_delay_(response_delay),
        close_without_response_(close_without_response),
        responses_before_close_(responses_before_close) {
        responses_.reserve(bodies.size());
        for (const auto& body : bodies) {
            responses_.emplace_back("HTTP/1.1 200 OK\r\nContent-Length: ");
            responses_.back().append(std::to_string(body.size())).append("\r\nX-Peer: retained\r\nConnection: close\r\n\r\n").append(body);
        }
    }

    [[nodiscard]] std::uint16_t port() const {
        return acceptor_.local_endpoint().port();
    }

    void start() {
        accept_next();
    }

    // Runs once on the worker when the next request head has arrived, while its
    // (possibly delayed) response is still pending: an in-flight exchange.
    void on_request(ruvia::move_only_function<void()> callback) {
        on_request_ = std::move(callback);
    }

    // A client that ended before its connection reached this server would
    // otherwise leave the pending accept, and wait(), unfinished forever.
    void stop_accepting() {
        std::error_code ignored;
        acceptor_.close(ignored);
    }

    [[nodiscard]] ruvia::task<void> wait() {
        co_await done_.wait();
        if (failure_ != nullptr) {
            std::rethrow_exception(failure_);
        }
    }

private:
    void accept_next() {
        auto socket = std::make_shared<asio::ip::tcp::socket>(io_context_);
        acceptor_.async_accept(*socket, [this, socket](const std::error_code& error) {
            if (error) {
                fail(error);
                return;
            }
            auto request = std::make_shared<asio::streambuf>();
            asio::async_read_until(*socket, *request, "\r\n\r\n", [this, socket, request](const std::error_code& read_error, std::size_t) {
                if (read_error) {
                    fail(read_error);
                    return;
                }
                if (auto callback = std::exchange(on_request_, {})) {
                    callback();
                }
                if (close_without_response_ && next_response_ >= responses_before_close_) {
                    std::error_code ignored;
                    socket->close(ignored);
                    done_.notify();
                    return;
                }
                const auto response_index = next_response_++;
                auto write_response = [this, socket, response_index] {
                    asio::async_write(*socket, asio::buffer(responses_[response_index]), [this, socket](const std::error_code& write_error, std::size_t) {
                        if (write_error) {
                            fail(write_error);
                            return;
                        }
                        if (next_response_ == responses_.size()) {
                            done_.notify();
                        } else {
                            accept_next();
                        }
                    });
                };
                if (response_delay_ == std::chrono::milliseconds::zero()) {
                    write_response();
                } else {
                    auto timer = std::make_shared<asio::steady_timer>(io_context_, response_delay_);
                    timer->async_wait([timer, write_response = std::move(write_response)](const std::error_code& timer_error) mutable {
                        if (!timer_error) {
                            write_response();
                        }
                    });
                }
            });
        });
    }

    void fail(const std::error_code& error) {
        if (failure_ == nullptr) {
            failure_ = std::make_exception_ptr(std::system_error(error));
            done_.notify();
        }
    }

    asio::io_context& io_context_;
    asio::ip::tcp::acceptor acceptor_;
    std::vector<std::string> responses_{};
    ruvia::worker_signal done_;
    std::exception_ptr failure_;
    ruvia::move_only_function<void()> on_request_;
    std::size_t next_response_{0};
    std::chrono::milliseconds response_delay_;
    bool close_without_response_;
    std::size_t responses_before_close_;
};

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
            const std::string head = std::move(std::string("HTTP/1.1 413 Content Too Large\r\nContent-Length: ").append(std::to_string(body.size()))) + "\r\nConnection: close\r\n\r\n";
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

enum class cookie_peer_mode : std::uint8_t { http1,
    http1_replacement,
    http2 };

class cookie_stream_peer final {
public:
    cookie_stream_peer(asio::io_context& io, const ruvia::worker_ref& worker_value, cookie_peer_mode mode = cookie_peer_mode::http1) :
        io_(io),
        acceptor_(io, {asio::ip::tcp::v4(), std::uint16_t{0}}),
        deadline_(io),
        gate_(io),
        done_(worker_value),
        mode_(mode) {}

    [[nodiscard]] std::uint16_t port() const {
        return acceptor_.local_endpoint().port();
    }

    void start() {
        deadline_.expires_after(std::chrono::seconds(5));
        deadline_.async_wait([this](const std::error_code& error) {
            if (!error) {
                stop();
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

    void release_terminal_body() {
        release_requested_ = true;
        gate_.cancel();
    }

    std::array<std::string, 2> requests_{std::string{}, std::string{}};

private:
    void stop() noexcept {
        std::error_code ignored;
        acceptor_.close(ignored);
        gate_.cancel();
        for (auto& socket : sockets_) {
            if (socket) {
                socket->close(ignored);
            }
        }
    }

    asio::awaitable<void> serve() {
#if defined(RUVIA_ENABLE_HTTP2)
        if (mode_ == cookie_peer_mode::http2) {
            co_await serve_http2();
            co_return;
        }
#endif
        sockets_[0].emplace(co_await acceptor_.async_accept(asio::use_awaitable));
        std::string request{};
        co_await asio::async_read_until(*sockets_[0], asio::dynamic_buffer(request), "\r\n\r\n", asio::use_awaitable);
        const std::string_view streaming_head = mode_ == cookie_peer_mode::http1_replacement
            ? "HTTP/1.1 200 OK\r\nContent-Length: 1\r\nConnection: close\r\nSet-Cookie: sid=old\r\n\r\n"
            : "HTTP/1.1 103 Early Hints\r\nSet-Cookie: informational=ignored; Path=/\r\n\r\nHTTP/1.1 200 OK\r\nContent-Length: 1\r\nSet-Cookie: session=ready; Path=/\r\n\r\n";
        co_await asio::async_write(*sockets_[0], asio::buffer(streaming_head), asio::use_awaitable);
        for (std::size_t index = 0; index != requests_.size(); ++index) {
            auto& socket = sockets_[index + 1];
            socket.emplace(co_await acceptor_.async_accept(asio::use_awaitable));
            co_await asio::async_read_until(*socket, asio::dynamic_buffer(requests_[index]), "\r\n\r\n", asio::use_awaitable);
            const std::string_view response = mode_ == cookie_peer_mode::http1_replacement && index == 0 ? "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\nSet-Cookie: sid=new; Path=/scope\r\n\r\n" : "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            co_await asio::async_write(*socket, asio::buffer(response), asio::use_awaitable);
            std::error_code ignored;
            socket->close(ignored);
            if (mode_ == cookie_peer_mode::http1_replacement && index == 0) {
                if (!release_requested_) {
                    gate_.expires_at(std::chrono::steady_clock::time_point::max());
                    std::error_code error;
                    co_await gate_.async_wait(asio::redirect_error(asio::use_awaitable, error));
                    if (!release_requested_) {
                        throw std::runtime_error("cookie response completion gate expired");
                    }
                }
                constexpr std::string_view body = "x";
                co_await asio::async_write(*sockets_[0], asio::buffer(body), asio::use_awaitable);
                sockets_[0]->close(ignored);
            }
        }
    }

#if defined(RUVIA_ENABLE_HTTP2)
    asio::awaitable<void> serve_http2() {
        sockets_[0].emplace(co_await acceptor_.async_accept(asio::use_awaitable));
        auto& socket = *sockets_[0];
        auto connection = ruvia::http2_connection::server();
        std::optional<ruvia::http_stream_request_head_event> streaming_request;
        std::array<char, 16384> input{};
        std::string output;
        std::size_t received = 0;
        for (;;) {
            if (connection.wants_write()) {
                ruvia::test::drain_output(connection, output);
                co_await asio::async_write(socket, asio::buffer(output), asio::use_awaitable);
            }
            if (received == requests_.size()) {
                co_return;
            }
            const auto count = co_await socket.async_read_some(asio::buffer(input), asio::use_awaitable);
            const auto bytes = std::string_view(input.data(), count);
            for (;;) {
                const auto status = connection.feed(bytes);
                if (status == ruvia::http2_feed_status::protocol_failure) {
                    throw std::runtime_error("invalid cookie test HTTP/2 input");
                }
                while (auto event = connection.next_event()) {
                    auto* request = event->request_head();
                    if (request == nullptr) {
                        continue;
                    }
                    const auto stream_id = request->stream_id();
                    ruvia::http_response response;
                    if (!streaming_request) {
                        const std::array fields{ruvia::http_header_view{"set-cookie", "informational=ignored; Path=/"}};
                        if (connection.submit_interim_response_head(stream_id, ruvia::http_interim_response_head(ruvia::http_status::early_hints, fields)) != ruvia::http_submit_status::accepted) {
                            throw std::runtime_error("cookie test interim head rejected");
                        }
                        response.header("set-cookie", "session=ready; Path=/");
                        if (!connection.submit_streaming_response_head(stream_id, std::move(response))) {
                            throw std::runtime_error("cookie test streaming head rejected");
                        }
                        streaming_request.emplace(std::move(*request));
                    } else {
                        if (received == requests_.size()) {
                            throw std::runtime_error("unexpected cookie test request");
                        }
                        const auto built = request->build_request();
                        requests_[received++].assign(built.header("cookie").value_or(std::string_view{}));
                        const auto head = connection.submit_response_head(stream_id, response, ruvia::plan_buffered_http_response_write(built.known_method(), response));
                        if (!head) {
                            throw std::runtime_error("cookie test response rejected");
                        }
                    }
                }
                if (status != ruvia::http2_feed_status::events_pending) {
                    break;
                }
            }
        }
    }

#endif
    asio::io_context& io_;
    asio::ip::tcp::acceptor acceptor_;
    asio::steady_timer deadline_;
    asio::steady_timer gate_;
    ruvia::worker_signal done_;
    cookie_peer_mode mode_;
    std::array<std::optional<asio::ip::tcp::socket>, 3> sockets_;
    std::exception_ptr failure_;
    bool complete_{false};
    bool release_requested_{false};
};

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

[[nodiscard]] std::string large_gzip_response_body() {
    const std::string body(128 * 1024, 'z');
    auto result_value = ruvia::encode_http_content(ruvia::http_content_coding::gzip, body, {.max_encoded_bytes_ = body.size()});
    if (!result_value.has_value()) {
        throw std::runtime_error("could not encode fake HTTP response body");
    }
    return std::string(result_value->data(), result_value->size());
}

class http1_chunked_response_peer final {
public:
    enum class end_mode_type : unsigned char { terminal_gate,
        wait_for_client_close };

    explicit http1_chunked_response_peer(asio::io_context& io, std::string_view encoded, end_mode_type end_mode = end_mode_type::terminal_gate, std::string_view long_header = {}) :
        io_(io),
        acceptor_(io, {asio::ip::make_address("127.0.0.1"), 0}),
        gate_(io),
        encoded_(encoded),
        long_header_(long_header),
        end_mode_(end_mode),
        done_(done_promise_.get_future()) {}

    void start() {
        asio::co_spawn(io_, serve(), [this](std::exception_ptr failure) {
            failure_ = failure;
            done_promise_.set_value();
        });
    }

    [[nodiscard]] std::uint16_t port() const {
        return acceptor_.local_endpoint().port();
    }

    void release_terminal_chunk() {
        release_requested_ = true;
        gate_.cancel();
    }

    [[nodiscard]] bool observed_client_close() const noexcept {
        return observed_client_close_;
    }

    void wait() {
        if (done_.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
            throw std::runtime_error("HTTP/1 peer did not finish");
        }
        done_.get();
        if (failure_ != nullptr) {
            std::rethrow_exception(failure_);
        }
    }

private:
    asio::awaitable<void> serve() {
        auto socket = co_await acceptor_.async_accept(asio::use_awaitable);
        asio::streambuf request;
        co_await asio::async_read_until(socket, request, "\r\n\r\n", asio::use_awaitable);
        std::array<char, 2 * sizeof(std::size_t)> chunk_size{};
        const auto [chunk_end, chunk_error] = std::to_chars(chunk_size.data(), chunk_size.data() + chunk_size.size(), encoded_.size(), 16);
        if (chunk_error != std::errc{}) {
            throw std::runtime_error("HTTP/1 peer could not format chunk size");
        }
        std::string response{
            "HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip, chunked\r\n"
            "Trailer: X-End\r\nConnection: close\r\n"
        };
        if (!long_header_.empty()) {
            response.append("X-Long: ").append(long_header_).append("\r\n");
        }
        response += "\r\n";
        response.append(chunk_size.data(), chunk_end);
        response.append("\r\n").append(encoded_).append("\r\n");
        co_await asio::async_write(socket, asio::buffer(response), asio::use_awaitable);

        if (end_mode_ == end_mode_type::wait_for_client_close) {
            std::array<char, 1024> input{};
            std::error_code error;
            while (co_await socket.async_read_some(asio::buffer(input), asio::redirect_error(asio::use_awaitable, error))) {
            }
            observed_client_close_ = error == asio::error::eof || error == asio::error::connection_reset || error == asio::error::operation_aborted;
            co_return;
        }

        if (!release_requested_) {
            gate_.expires_after(std::chrono::seconds(5));
            std::error_code gate_error;
            co_await gate_.async_wait(asio::redirect_error(asio::use_awaitable, gate_error));
            if (gate_error != asio::error::operation_aborted) {
                throw std::runtime_error("HTTP/1 terminal-chunk gate expired");
            }
        }

        constexpr std::string_view terminal = "0\r\nX-End: retained\r\n\r\n";
        co_await asio::async_write(socket, asio::buffer(terminal), asio::use_awaitable);
        std::error_code ignored;
        socket.shutdown(asio::ip::tcp::socket::shutdown_send, ignored);
    }

    asio::io_context& io_;
    asio::ip::tcp::acceptor acceptor_;
    asio::steady_timer gate_;
    std::string encoded_{};
    std::string long_header_{};
    end_mode_type end_mode_;
    std::promise<void> done_promise_;
    std::future<void> done_;
    std::exception_ptr failure_;
    bool release_requested_{false};
    bool observed_client_close_{false};
};

TEST(Ruvia, client_response_body_collectors_return_public_results) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    const std::string expected("\0\xff\xc3", 3);
    loopback_response_server server(io, worker.worker_, {expected});
    const std::string client_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(server.port())));
    ruvia::http_client client(worker.attachment_.loop(), local_http_client_config(client_url));
    server.start();
    auto operation = [&]() -> ruvia::task<void> {
        auto response = unwrap_client(co_await client.ref().get("/collect").send());
        EXPECT_FALSE(unwrap_client(response.body().verify_complete()));
        auto cold_read = response.body().read();
        auto cold_text = response.body().read_text();
        auto collected = unwrap_client(co_await response.bytes());
        EXPECT_TRUE(unwrap_client(response.body().verify_complete()));
        EXPECT_EQ(collected.size(), expected.size());
        EXPECT_TRUE(std::ranges::equal(collected.bytes(), std::as_bytes(std::span(expected))));
        const std::string_view collected_view = collected.text();
        EXPECT_EQ(collected_view, expected);
        const auto remaining = unwrap_client(co_await response.bytes());
        EXPECT_TRUE(remaining.empty());
        EXPECT_TRUE(remaining.bytes().empty());
        EXPECT_TRUE(!unwrap_client(co_await std::move(cold_read)));
        EXPECT_TRUE(!unwrap_client(co_await std::move(cold_text)));
        EXPECT_TRUE(!unwrap_client(co_await response.body().read_text()));
        co_await client.shutdown();
        EXPECT_TRUE(unwrap_client(response.body().verify_complete()));
        EXPECT_EQ(collected_view, expected);
    };
    run_operation(worker, io, operation);
}

TEST(Ruvia, http1_buffered_request_exposes_identity_body_before_response_end) {
    using ruvia::http_client_test::http_client_pool_test::scripted_origin;
    for (const bool explicit_identity : {false, true}) {
        for (const bool decode : {false, true}) {
            SCOPED_TRACE(::testing::Message() << "identity field: " << explicit_identity << ", decode: " << decode);
            decltype(auto) io = ruvia::test::new_test_io_context();
            test_worker worker(io);
            scripted_origin origin(io, worker.worker_);
            asio::ip::tcp::socket socket(io);
            origin.watch(socket);
            asio::steady_timer suffix_gate(io);
            suffix_gate.expires_after(std::chrono::seconds(3));
            const auto serve = [&]() -> asio::awaitable<void> {
                co_await origin.acceptor().async_accept(socket, asio::use_awaitable);
                std::string input;
                const auto head_size = co_await asio::async_read_until(socket, asio::dynamic_buffer(input), "\r\n\r\n", asio::use_awaitable);
                EXPECT_TRUE(input.starts_with("POST /identity HTTP/1.1\r\n"));
                EXPECT_NE(std::string_view(input).substr(0, head_size).find("\r\nContent-Length: 3\r\n"), std::string_view::npos);
                input.erase(0, head_size);
                if (input.size() < 3) {
                    co_await asio::async_read(socket, asio::dynamic_buffer(input), asio::transfer_exactly(3 - input.size()), asio::use_awaitable);
                }
                EXPECT_EQ(input, "put");
                // RFC 9110 §8.4.1 says senders SHOULD NOT use identity here.
                // For compatibility, receiving an explicit identity is still a no-op.
                constexpr std::string_view plain = "HTTP/1.1 200 OK\r\nContent-Length: 3\r\nConnection: close\r\n\r\na";
                constexpr std::string_view identity = "HTTP/1.1 200 OK\r\nContent-Encoding: identity\r\nContent-Length: 3\r\nConnection: close\r\n\r\na";
                co_await asio::async_write(socket, asio::buffer(explicit_identity ? identity : plain), asio::use_awaitable);
                std::error_code gate_error;
                co_await suffix_gate.async_wait(asio::redirect_error(asio::use_awaitable, gate_error));
                co_await asio::async_write(socket, asio::buffer(std::string_view("bc")), asio::use_awaitable);
            };
            origin.start(serve());
            const auto url = "http://127.0.0.1:" + std::to_string(origin.port());
            ruvia::http_client client(worker.loop_, {.base_url_ = url, .decode_content_ = explicit_identity, .request_timeout_ = std::chrono::seconds(2), .max_response_bytes_ = 2});
            ruvia::task_scope requests(worker.worker_);
            const auto operation = [&]() -> ruvia::task<void> {
                auto response = unwrap_client(co_await client.ref().post("/identity").body("put").configure({.decode_content_ = decode == explicit_identity ? std::nullopt : std::optional<bool>{decode}}).send());
                auto collect_rest = response.bytes(2);
                const auto prefix = unwrap_client(co_await response.body().read_text());
                EXPECT_EQ(prefix, std::optional<std::string_view>("a"));
                EXPECT_FALSE(unwrap_client(response.body().verify_complete()));
                EXPECT_EQ(response.header("Content-Encoding"), explicit_identity ? std::optional<std::string_view>("identity") : std::nullopt);
                EXPECT_EQ(response.content_length(), std::optional<std::uint64_t>{3});
                suffix_gate.expires_at(asio::steady_timer::time_point::min());
                const auto rest = unwrap_client(co_await std::move(collect_rest));
                EXPECT_EQ(rest.text(), "bc");
                EXPECT_FALSE(unwrap_client(co_await response.body().read()).has_value());
                EXPECT_TRUE(unwrap_client(response.body().verify_complete()));
            };
            run_operation(worker, io, [&]() -> ruvia::task<void> {
                co_await ruvia::http_client_test::http_client_pool_test::run_against(client, origin, requests, operation);
            });
        }
    }
}

TEST(Ruvia, http1_client_keeps_encoded_head_metadata_and_reuses_connection) {
    using ruvia::http_client_test::http_client_pool_test::run_against;
    using ruvia::http_client_test::http_client_pool_test::scripted_origin;
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    scripted_origin origin(io, worker.worker_);
    asio::ip::tcp::socket socket(io);
    origin.watch(socket);
    constexpr std::size_t body_limit = 16;
    const auto encoded = ruvia::encode_http_content(ruvia::http_content_coding::gzip, "selected representation", {.max_encoded_bytes_ = 128});
    ASSERT_TRUE(encoded.has_value());
    ASSERT_GT(encoded->size(), body_limit);
    const auto wire_length = std::to_string(encoded->size());
    // RFC 9110 §§8.6, 9.3.2: these fields describe the selected GET
    // representation, even though the HEAD response ends at the blank line.
    const auto head_reply = "HTTP/1.1 200 OK\r\nContent-Encoding: gzip\r\nContent-Length: " + wire_length + "\r\n\r\n";
    const auto serve = [&]() -> asio::awaitable<void> {
        co_await origin.acceptor().async_accept(socket, asio::use_awaitable);
        origin.stop_accepting();
        constexpr std::array<std::string_view, 3> request_lines{"GET /before HTTP/1.1\r\n", "HEAD /encoded HTTP/1.1\r\n", "GET /after HTTP/1.1\r\n"};
        const std::array<std::string_view, 3> replies{
            "HTTP/1.1 200 OK\r\nContent-Length: 6\r\n\r\nbefore",
            head_reply,
            "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nConnection: close\r\n\r\nafter"
        };
        std::string input;
        for (std::size_t index = 0; index < replies.size(); ++index) {
            const auto head_size = co_await asio::async_read_until(socket, asio::dynamic_buffer(input), "\r\n\r\n", asio::use_awaitable);
            EXPECT_TRUE(input.starts_with(request_lines[index])) << input;
            input.erase(0, head_size);
            co_await asio::async_write(socket, asio::buffer(replies[index]), asio::use_awaitable);
        }
    };
    const auto url = "http://127.0.0.1:" + std::to_string(origin.port());
    ruvia::http_client client(worker.loop_, {.base_url_ = url, .decode_content_ = true, .connection_limits_ = {.max_open_ = 1}, .request_timeout_ = std::chrono::seconds(2), .max_response_bytes_ = body_limit});
    ruvia::task_scope requests(worker.worker_);
    origin.start(serve());
    const auto operation = [&]() -> ruvia::task<void> {
        auto before = unwrap_client(co_await client.ref().get("/before").send());
        const auto before_body = unwrap_client(co_await before.bytes());
        EXPECT_EQ(before_body.text(), "before");
        const auto connection_id = before.connection_info().id_;

        auto head = unwrap_client(co_await client.ref().head("/encoded").send());
        EXPECT_EQ(head.status().value(), std::uint16_t{200});
        EXPECT_EQ(head.protocol_version(), ruvia::http_protocol_version::http11);
        EXPECT_EQ(head.framing(), ruvia::http_client_response_framing::none);
        EXPECT_EQ(head.content_length(), std::optional<std::uint64_t>{encoded->size()});
        EXPECT_EQ(head.header("Content-Length"), std::optional<std::string_view>{wire_length});
        EXPECT_EQ(head.header("Content-Encoding"), std::optional<std::string_view>{"gzip"});
        EXPECT_TRUE(unwrap_client(head.body().verify_complete()));
        EXPECT_TRUE(head.connection_info().reused_);
        EXPECT_EQ(head.connection_info().id_, connection_id);

        // The peer sends nothing after the HEAD fields until this GET arrives.
        // Keep the HEAD response alive without reading or discarding its body.
        auto after = unwrap_client(co_await client.ref().get("/after").send());
        const auto after_body = unwrap_client(co_await after.bytes());
        EXPECT_EQ(after_body.text(), "after");
        EXPECT_TRUE(after.connection_info().reused_);
        EXPECT_EQ(after.connection_info().id_, connection_id);
        EXPECT_FALSE(unwrap_client(co_await head.body().read()).has_value());
    };
    run_operation(worker, io, [&]() -> ruvia::task<void> {
        co_await run_against(client, origin, requests, operation);
    });
}

TEST(Ruvia, http1_client_distinguishes_empty_framed_responses_from_empty_eof_delimited_responses) {
    using ruvia::http_client_test::http_client_pool_test::run_against;
    using ruvia::http_client_test::http_client_pool_test::scripted_origin;
    using framing = ruvia::http_client_response_framing;
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    scripted_origin origin(io, worker.worker_);
    asio::ip::tcp::socket persistent(io);
    asio::ip::tcp::socket fresh(io);
    origin.watch(persistent);
    origin.watch(fresh);
    const auto serve = [&]() -> asio::awaitable<void> {
        const auto exchange = [](asio::ip::tcp::socket& socket, std::string_view request_line, std::string_view reply) -> asio::awaitable<void> {
            std::string input;
            co_await asio::async_read_until(socket, asio::dynamic_buffer(input), "\r\n\r\n", asio::use_awaitable);
            EXPECT_TRUE(input.starts_with(request_line)) << input;
            co_await asio::async_write(socket, asio::buffer(reply), asio::use_awaitable);
        };
        co_await origin.acceptor().async_accept(persistent, asio::use_awaitable);
        co_await exchange(persistent, "GET /empty HTTP/1.1\r\n", "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
        co_await exchange(persistent, "GET /no-content HTTP/1.1\r\n", "HTTP/1.1 204 No Content\r\n\r\n");
        co_await exchange(persistent, "POST /reset HTTP/1.1\r\n", "HTTP/1.1 205 Reset Content\r\nContent-Length: 0\r\n\r\n");
        co_await exchange(persistent, "GET /after-reset HTTP/1.1\r\n", "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nafter");
        co_await exchange(persistent, "GET /until-close HTTP/1.1\r\n", "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n");
        co_await origin.wait_for_release();
        persistent.close();

        co_await origin.acceptor().async_accept(fresh, asio::use_awaitable);
        co_await exchange(fresh, "GET /next HTTP/1.1\r\n", "HTTP/1.1 200 OK\r\nContent-Length: 4\r\nConnection: close\r\n\r\nnext");
    };
    const auto url = "http://127.0.0.1:" + std::to_string(origin.port());
    ruvia::http_client client(worker.loop_, {.base_url_ = url, .connection_limits_ = {.max_open_ = 1}, .request_timeout_ = std::chrono::seconds(2), .versions_ = {.http2_ = false}});
    ruvia::task_scope requests(worker.worker_);
    origin.start(serve());
    const auto operation = [&]() -> ruvia::task<void> {
        try {
            auto empty = unwrap_client(co_await client.ref().get("/empty").send());
            EXPECT_EQ(empty.status(), ruvia::http_status::ok);
            EXPECT_EQ(empty.framing(), framing::fixed_length);
            EXPECT_EQ(empty.content_length(), std::optional<std::uint64_t>{0});
            EXPECT_TRUE(unwrap_client(empty.body().verify_complete()));

            // Keep the empty responses alive and send the next request without
            // first reading their bodies or waiting for a TCP EOF.
            auto no_content = unwrap_client(co_await client.ref().get("/no-content").send());
            EXPECT_EQ(no_content.status(), ruvia::http_status::no_content);
            EXPECT_EQ(no_content.framing(), framing::none);
            EXPECT_FALSE(no_content.content_length());
            EXPECT_TRUE(unwrap_client(no_content.body().verify_complete()));
            EXPECT_EQ(no_content.connection_info().id_, empty.connection_info().id_);

            auto reset = unwrap_client(co_await client.ref().post("/reset").send());
            EXPECT_EQ(reset.status(), ruvia::http_status::reset_content);
            EXPECT_EQ(reset.framing(), framing::fixed_length);
            EXPECT_EQ(reset.content_length(), std::optional<std::uint64_t>{0});
            EXPECT_TRUE(unwrap_client(reset.body().verify_complete()));
            EXPECT_EQ(reset.connection_info().id_, empty.connection_info().id_);

            auto after_reset = unwrap_client(co_await client.ref().get("/after-reset").send());
            EXPECT_TRUE(after_reset.connection_info().reused_);
            EXPECT_EQ(after_reset.connection_info().id_, reset.connection_info().id_);
            const auto after_reset_body = unwrap_client(co_await after_reset.bytes());
            EXPECT_EQ(after_reset_body.text(), "after");

            auto until_close = unwrap_client(co_await client.ref().get("/until-close").send());
            EXPECT_EQ(until_close.status(), ruvia::http_status::ok);
            EXPECT_EQ(until_close.framing(), framing::close_delimited);
            EXPECT_FALSE(until_close.content_length());
            EXPECT_EQ(until_close.connection_info().id_, empty.connection_info().id_);
            EXPECT_FALSE(unwrap_client(until_close.body().verify_complete()));

            origin.release();
            EXPECT_FALSE(unwrap_client(co_await empty.body().read()).has_value());
            EXPECT_FALSE(unwrap_client(co_await no_content.body().read_text()).has_value());
            EXPECT_FALSE(unwrap_client(co_await reset.body().read()).has_value());
            EXPECT_TRUE(unwrap_client(co_await until_close.bytes(0)).empty());
            EXPECT_TRUE(unwrap_client(until_close.body().verify_complete()));
            EXPECT_FALSE(unwrap_client(co_await until_close.body().read()).has_value());

            auto next = unwrap_client(co_await client.ref().get("/next").send());
            EXPECT_FALSE(next.connection_info().reused_);
            EXPECT_NE(next.connection_info().id_, empty.connection_info().id_);
            const auto next_body = unwrap_client(co_await next.bytes());
            EXPECT_EQ(next_body.text(), "next");
        } catch (...) {
            origin.release();
            throw;
        }
    };
    run_operation(worker, io, [&]() -> ruvia::task<void> {
        co_await run_against(client, origin, requests, operation);
    });
}

TEST(Ruvia, http1_client_follows_query_only_options_asterisk_redirect) {
    using ruvia::http_client_test::http_client_pool_test::run_against;
    using ruvia::http_client_test::http_client_pool_test::scripted_origin;
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    scripted_origin origin(io, worker.worker_);
    asio::ip::tcp::socket socket(io);
    origin.watch(socket);
    const auto url = "http://127.0.0.1:" + std::to_string(origin.port());
    constexpr std::string_view location = "?view=routes%2Factive&empty=#scope";
    constexpr std::string_view destination = "/?view=routes%2Factive&empty=";
    const auto redirect = "HTTP/1.1 302 Found\r\nContent-Length: 0\r\nLocation: " + std::string(location) + "\r\n\r\n";
    const auto serve = [&]() -> asio::awaitable<void> {
        co_await origin.acceptor().async_accept(socket, asio::use_awaitable);
        origin.stop_accepting();
        std::string input;
        const auto head_size = co_await asio::async_read_until(socket, asio::dynamic_buffer(input), "\r\n\r\n", asio::use_awaitable);
        EXPECT_TRUE(input.starts_with("OPTIONS * HTTP/1.1\r\n")) << input;
        input.erase(0, head_size);
        co_await asio::async_write(socket, asio::buffer(redirect), asio::use_awaitable);

        std::error_code error;
        co_await asio::async_read_until(socket, asio::dynamic_buffer(input), "\r\n\r\n", asio::redirect_error(asio::use_awaitable, error));
        if (error == asio::error::eof) {
            co_return;
        }
        if (error) {
            throw std::system_error(error);
        }
        EXPECT_TRUE(input.starts_with("OPTIONS " + std::string(destination) + " HTTP/1.1\r\n")) << input;
        constexpr std::string_view reply = "HTTP/1.1 204 No Content\r\nAllow: GET, HEAD\r\n\r\n";
        co_await asio::async_write(socket, asio::buffer(reply), asio::use_awaitable);
    };
    ruvia::http_client client(worker.loop_, {.base_url_ = url, .connection_limits_ = {.max_open_ = 1}, .request_timeout_ = std::chrono::seconds(2), .versions_ = {.http2_ = false}});
    ruvia::task_scope requests(worker.worker_);
    origin.start(serve());
    const auto operation = [&]() -> ruvia::task<void> {
        // RFC 9110 §10.2.2 resolves Location against the target URI; RFC
        // 9112 §3.3 gives OPTIONS * an empty path and query, not a path of "*".
        std::size_t hops = 0;
        auto response = unwrap_client(co_await client.ref().options("*").on_redirect([&](const ruvia::http_client_redirect_hop& hop) {
            ++hops;
            EXPECT_FALSE(hop.cross_origin());
            EXPECT_EQ(hop.source_target(), "*");
            EXPECT_EQ(hop.source_url(), url);
            EXPECT_EQ(hop.target(), destination);
            EXPECT_EQ(hop.target_url(), url + std::string(location));
            return true;
        }).send());
        EXPECT_EQ(hops, 1U);
        EXPECT_EQ(response.status(), ruvia::http_status::no_content);
        EXPECT_EQ(response.header("Allow"), "GET, HEAD");
    };
    run_operation(worker, io, [&]() -> ruvia::task<void> {
        co_await run_against(client, origin, requests, operation);
    });
}

#if defined(RUVIA_ENABLE_HTTP2)
namespace encoded_revalidation_test {
constexpr std::string_view representation = "the selected representation for conditional requests";
constexpr std::string_view etag = "\"gzip-v1\"";
constexpr std::string_view path = "/client-encoded-revalidation";

const std::string& encoded_representation() {
    static const auto encoded = ruvia::encode_http_content(ruvia::http_content_coding::gzip, representation, {.max_encoded_bytes_ = 128}).value();
    return encoded;
}

class encoded_revalidation_routes final {
    RUVIA_ROUTES_BEGIN(encoded_revalidation_routes)
    RUVIA_GET("/client-encoded-revalidation", retrieve);
    RUVIA_HEAD("/client-encoded-revalidation", retrieve);
    RUVIA_ROUTES_END

    ruvia::task<ruvia::http_response> retrieve(ruvia::context& context_value) {
        ruvia::http_response response;
        response.header("ETag", etag);
        response.header("Vary", "Accept-Encoding");
        response.header("Content-Encoding", "gzip");
        response.header("Content-Length", std::to_string(encoded_representation().size()));
        if (context_value.request().header("If-None-Match") == etag) {
            response.status(ruvia::http_status::not_modified);
        } else {
            response.body(encoded_representation());
        }
        co_return response;
    }
};
}  // namespace encoded_revalidation_test

TEST(Ruvia, http2_client_keeps_encoded_304_and_head_metadata_on_reused_connection) {
    using namespace encoded_revalidation_test;
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::test::http_server_fixture server;
    test_worker worker(io);
    const auto url = "http://127.0.0.1:" + std::to_string(server.endpoint().port());
    ruvia::http_client client(worker.loop_, {.base_url_ = url, .decode_content_ = true, .connection_limits_ = {.max_open_ = 1}, .request_timeout_ = std::chrono::seconds(3), .versions_ = {.http1_ = false}});
    const auto exchange = [&]() -> ruvia::task<void> {
        const auto wire_length = std::to_string(encoded_representation().size());
        auto original = unwrap_client(co_await client.ref().get(path).set_header("Accept-Encoding", "gzip").configure({.decode_content_ = false}).send());
        EXPECT_EQ(original.status(), ruvia::http_status::ok);
        EXPECT_EQ(original.protocol_version(), ruvia::http_protocol_version::http2);
        EXPECT_EQ(original.header("ETag"), etag);
        EXPECT_EQ(original.header("Content-Length"), wire_length);
        EXPECT_EQ(original.header("Content-Encoding"), "gzip");
        const auto original_body = unwrap_client(co_await original.bytes());
        EXPECT_EQ(original_body.text(), encoded_representation());
        const auto connection_id = original.connection_info().id_;

        auto revalidated = unwrap_client(co_await client.ref().get(path).set_header("Accept-Encoding", "gzip").set_header("If-None-Match", etag).send());
        EXPECT_EQ(revalidated.status(), ruvia::http_status::not_modified);
        EXPECT_EQ(revalidated.header("ETag"), etag);
        auto head = unwrap_client(co_await client.ref().head(path).set_header("Accept-Encoding", "gzip").send());
        EXPECT_EQ(head.status(), ruvia::http_status::ok);
        // RFC 9110 §§8.6, 9.3.2, 15.4.5: the fields describe the selected
        // GET representation, not bytes to read or decompress on these streams.
        for (auto* response : {&revalidated, &head}) {
            EXPECT_EQ(response->protocol_version(), ruvia::http_protocol_version::http2);
            EXPECT_EQ(response->framing(), ruvia::http_client_response_framing::none);
            EXPECT_EQ(response->content_length(), std::optional<std::uint64_t>{encoded_representation().size()});
            EXPECT_EQ(response->header("Content-Length"), wire_length);
            EXPECT_EQ(response->header("Content-Encoding"), "gzip");
            EXPECT_TRUE(unwrap_client(response->body().verify_complete()));
            EXPECT_TRUE(response->connection_info().reused_);
            EXPECT_EQ(response->connection_info().id_, connection_id);
        }

        // Neither response needs to be read or discarded before a subsequent
        // GET decodes the same representation on the same connection.
        auto decoded = unwrap_client(co_await client.ref().get(path).set_header("Accept-Encoding", "gzip").send());
        EXPECT_EQ(decoded.status(), ruvia::http_status::ok);
        EXPECT_EQ(decoded.protocol_version(), ruvia::http_protocol_version::http2);
        EXPECT_TRUE(decoded.connection_info().reused_);
        EXPECT_EQ(decoded.connection_info().id_, connection_id);
        EXPECT_FALSE(decoded.header("Content-Encoding"));
        const auto decoded_body = unwrap_client(co_await decoded.bytes());
        EXPECT_EQ(decoded_body.text(), representation);
        EXPECT_FALSE(unwrap_client(co_await revalidated.body().read()).has_value());
        EXPECT_FALSE(unwrap_client(co_await head.body().read()).has_value());
    };
    run_operation(worker, io, [&]() -> ruvia::task<void> {
        std::exception_ptr failure;
        try {
            co_await exchange();
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        if (failure) {
            std::rethrow_exception(failure);
        }
    });
    server.finish();
}

namespace empty_response_writes_test {
class empty_response_writes_routes final {
    RUVIA_ROUTES_BEGIN(empty_response_writes_routes)
    RUVIA_GET("/client-empty-response-writes", stream);
    RUVIA_GET("/client-after-empty-response-writes", after);
    RUVIA_ROUTES_END

    ruvia::task<void> stream(ruvia::context& context_value) {
        const bool with_trailers = context_value.request().query("end") != "data";
        const std::array headers{ruvia::http_header_view{"Trailer", "X-Finished"}};
        auto& output = context_value.stream_text({.headers_ = with_trailers ? std::span<const ruvia::http_header_view>(headers) : std::span<const ruvia::http_header_view>{}});
        if (co_await output.commit() != ruvia::stream_commit_result::body) {
            throw std::logic_error("expected an open response body");
        }
        co_await output.write("");
        if (!context_value.request().query("empty")) {
            co_await output.write("first");
            co_await output.write("");
            co_await output.write("second");
        }
        co_await output.write("");
        const std::array trailers{ruvia::http_header_view{"X-Finished", "yes"}};
        co_await output.finish(with_trailers ? std::span<const ruvia::http_header_view>(trailers) : std::span<const ruvia::http_header_view>{});
    }

    ruvia::task<ruvia::http_response> after(ruvia::context& context_value) {
        co_return context_value.text("next");
    }
};
}  // namespace empty_response_writes_test

TEST(Ruvia, http2_client_empty_stream_writes_preserve_body_and_trailers_until_eof) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::test::http_server_fixture server;
    test_worker worker(io);
    const auto url = "http://127.0.0.1:" + std::to_string(server.endpoint().port());
    ruvia::http_client client(worker.loop_, {.base_url_ = url, .connection_limits_ = {.max_open_ = 1}, .request_timeout_ = std::chrono::seconds(3), .versions_ = {.http1_ = false}});
    const auto exchange = [&]() -> ruvia::task<void> {
        auto response = unwrap_client(co_await client.ref().get("/client-empty-response-writes").send());
        EXPECT_EQ(response.status(), ruvia::http_status::ok);
        EXPECT_EQ(response.protocol_version(), ruvia::http_protocol_version::http2);
        EXPECT_FALSE(unwrap_client(response.body().verify_complete()));
        constexpr std::string_view expected = "firstsecond";
        std::string received;
        while (const auto chunk = unwrap_client(co_await response.body().read_text())) {
            if (chunk->empty() || chunk->size() > expected.size() - received.size()) {
                ADD_FAILURE() << "expected a nonempty chunk fitting the remaining body";
                break;
            }
            received.append(*chunk);
        }
        EXPECT_EQ(received, expected);
        EXPECT_TRUE(unwrap_client(response.body().verify_complete()));
        EXPECT_EQ(response.trailer("X-Finished"), "yes");
        EXPECT_FALSE(unwrap_client(co_await response.body().read()).has_value());

        // An all-empty producer can finish with either trailers or a bare end
        // of stream; neither form should surface a data chunk.
        for (const bool with_trailers : {true, false}) {
            auto empty = unwrap_client(co_await client.ref().get("/client-empty-response-writes").query("empty", "1").query("end", with_trailers ? "trailers" : "data").send());
            EXPECT_EQ(empty.status(), ruvia::http_status::ok);
            EXPECT_EQ(empty.connection_info().id_, response.connection_info().id_);
            EXPECT_FALSE(unwrap_client(co_await empty.body().read()).has_value());
            EXPECT_TRUE(unwrap_client(empty.body().verify_complete()));
            EXPECT_EQ(empty.trailer("X-Finished"), with_trailers ? std::optional<std::string_view>{"yes"} : std::nullopt);
        }

        auto next = unwrap_client(co_await client.ref().get("/client-after-empty-response-writes").send());
        EXPECT_EQ(next.status(), ruvia::http_status::ok);
        EXPECT_TRUE(next.connection_info().reused_);
        EXPECT_EQ(next.connection_info().id_, response.connection_info().id_);
        const auto next_body = unwrap_client(co_await next.bytes());
        EXPECT_EQ(next_body.text(), "next");
        EXPECT_TRUE(next.trailers().empty());
    };
    run_operation(worker, io, [&]() -> ruvia::task<void> {
        std::exception_ptr failure;
        try {
            co_await exchange();
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        if (failure) {
            std::rethrow_exception(failure);
        }
    });
    server.finish();
}
#endif

TEST(Ruvia, client_body_operations_honor_expired_deadline_with_buffered_body) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    constexpr std::string_view body = R"("buffered")";
    const auto encoded = ruvia::encode_http_content(ruvia::http_content_coding::gzip, body, {.max_encoded_bytes_ = 128});
    ASSERT_TRUE(encoded.has_value());
    scripted_head_peer peer(io, worker.worker_, {"HTTP/1.1 200 OK\r\nContent-Encoding: gzip\r\nContent-Length: " + std::to_string(encoded->size()) + "\r\nConnection: close\r\n\r\n" + *encoded});
    const auto url = "http://127.0.0.1:" + std::to_string(peer.port());
    ruvia::http_client client(worker.attachment_.loop(), local_http_client_config(url));
    peer.start();
    auto operation = [&]() -> ruvia::task<void> {
        // A decoded response is returned only after the encoded body has arrived.
        auto response = unwrap_client(co_await client.ref().get("/").send());
        const ruvia::operation_options expired{.timeout_ = ruvia::operation_timeout((std::chrono::steady_clock::time_point::min)())};
        std::error_code read_error;
        try {
            (void)unwrap_client(co_await response.body().read_text(expired));
        } catch (const ruvia::http_client_error& error) {
            read_error = error.code();
        }
        EXPECT_EQ(read_error, std::errc::timed_out);
        std::error_code collect_error;
        try {
            (void)unwrap_client(co_await response.bytes(body.size(), expired));
        } catch (const ruvia::http_client_error& error) {
            collect_error = error.code();
        }
        EXPECT_EQ(collect_error, std::errc::timed_out);
        std::error_code json_error;
        try {
            (void)unwrap_client(co_await response.json<ruvia::string>(body.size(), expired));
        } catch (const ruvia::http_client_error& error) {
            json_error = error.code();
        }
        EXPECT_EQ(json_error, std::errc::timed_out);
        const auto collected = unwrap_client(co_await response.bytes());
        EXPECT_EQ(collected.text(), body);
        co_await client.shutdown();
        co_await peer.wait();
    };
    run_operation(worker, io, operation);
}

TEST(Ruvia, client_response_body_completion_preserves_truncation_after_buffered_bytes) {
    for (const auto& prefix : {std::string{}, std::string("abc")}) {
        decltype(auto) io = ruvia::test::new_test_io_context();
        test_worker worker(io);
        scripted_head_peer peer(io, worker.worker_, {std::string("HTTP/1.1 200 OK\r\nContent-Length: 4\r\nConnection: close\r\n\r\n") + prefix});
        const std::string client_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(peer.port())));
        ruvia::http_client client(worker.attachment_.loop(), local_http_client_config(client_url));
        peer.start();
        auto operation = [&]() -> ruvia::task<void> {
            auto response = unwrap_client(co_await client.ref().get("/truncated").send());
            std::optional<std::error_code> response_error;
            try {
                (void)unwrap_client(co_await response.bytes());
            } catch (const ruvia::http_client_error& error) {
                response_error = error.code();
            }
            EXPECT_TRUE(response_error.has_value());
            std::string received{};
            while (received.size() < prefix.size()) {
                EXPECT_FALSE(unwrap_client(response.body().verify_complete()));
                const auto chunk = unwrap_client(co_await response.body().read_text());
                if (!chunk) {
                    break;
                }
                received.append(*chunk);
            }
            EXPECT_EQ(received, prefix);
            const auto completion = response.body().verify_complete();
            EXPECT_FALSE(completion.has_value());
            if (!completion) {
                EXPECT_EQ(completion.error().code(), response_error);
            }
            std::optional<std::error_code> read_error;
            try {
                (void)unwrap_client(co_await response.body().read());
            } catch (const ruvia::http_client_error& error) {
                read_error = error.code();
            }
            EXPECT_TRUE(read_error == response_error);
            co_await peer.wait();
            co_await client.shutdown();
        };
        run_operation(worker, io, operation);
    }
}

// A response is complete at its declared Content-Length. Bytes beyond that
// boundary belong to no requested response: retain the complete response and
// retire the connection instead of turning the valid message into a failure.
TEST(Ruvia, http_client_preserves_fixed_length_response_before_unsolicited_bytes) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    scripted_head_peer peer(io, worker.worker_, {"HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nokunsolicited"});
    const std::string client_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(peer.port())));
    ruvia::http_client client(worker.attachment_.loop(), local_http_client_config(client_url));
    peer.start();
    auto operation = [&]() -> ruvia::task<void> {
        auto response = unwrap_client(co_await client.ref().get("/overlong").send());
        const auto body = unwrap_client(co_await response.bytes());
        EXPECT_EQ(body.text(), std::string_view("ok"));
        co_await peer.wait();
        co_await client.shutdown();
    };
    run_operation(worker, io, operation);
}

TEST(Ruvia, http_client_chunked_body_preserves_trailer_ownership_after_read_or_collect) {
    for (const bool with_trailers : {false, true}) {
        for (const bool collect : {false, true}) {
            SCOPED_TRACE(::testing::Message() << "with_trailers=" << with_trailers << ", collect=" << collect);
            decltype(auto) io = ruvia::test::new_test_io_context();
            test_worker worker(io);
            constexpr std::string_view head = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n";
            std::string wire(head);
            if (with_trailers) {
                wire += "Trailer: X-Result, X-Note\r\n";
            }
            wire += "\r\n2\r\nab\r\n3\r\ncde\r\n0\r\n";
            if (with_trailers) {
                // X-Note is list-valued; preserve its separate lines in wire order.
                wire += "X-Note: Finished\r\nx-ReSuLt: Accepted\r\nx-NOTE: Reviewed\r\n";
            }
            wire += "\r\n";
            scripted_head_peer peer(io, worker.worker_, {wire});
            const auto url = "http://127.0.0.1:" + std::to_string(peer.port());
            ruvia::http_client client(worker.attachment_.loop(), local_http_client_config(url));
            peer.start();
            auto operation = [&]() -> ruvia::task<void> {
                auto response = unwrap_client(co_await client.ref().get("/chunked").send());
                if (collect) {
                    const auto body = unwrap_client(co_await response.bytes());
                    EXPECT_EQ(body.text(), "abcde");
                } else {
                    std::string body;
                    while (const auto piece = unwrap_client(co_await response.body().read_text())) {
                        EXPECT_FALSE(piece->empty());
                        body.append(*piece);
                    }
                    EXPECT_EQ(body, "abcde");
                }
                EXPECT_TRUE(unwrap_client(response.body().verify_complete()));
                EXPECT_FALSE(unwrap_client(co_await response.body().read()));
                EXPECT_FALSE(response.header("X-Result"));
                EXPECT_FALSE(response.header("X-Note"));
                EXPECT_EQ(response.trailers().size(), with_trailers ? 3U : 0U);
                if (with_trailers) {
                    EXPECT_EQ(response.trailer("X-RESULT"), "Accepted");
                    EXPECT_EQ(response.trailer("x-note"), "Finished");
                } else {
                    EXPECT_FALSE(response.trailer("X-Result"));
                }
                const auto owned = std::move(response).take_trailers();
                if (with_trailers) {
                    EXPECT_EQ(owned.size(), 3U);
                    EXPECT_EQ(ruvia::find_first_http_header(owned, "X-Result"), "Accepted");
                    if (owned.size() == 3U) {
                        EXPECT_TRUE(ruvia::http_ascii_equals_ignore_case(owned[0].name(), "X-Note"));
                        EXPECT_EQ(owned[0].value(), "Finished");
                        EXPECT_TRUE(ruvia::http_ascii_equals_ignore_case(owned[2].name(), "X-Note"));
                        EXPECT_EQ(owned[2].value(), "Reviewed");
                    }
                } else {
                    EXPECT_TRUE(owned.empty());
                }
                EXPECT_TRUE(response.trailers().empty());
                EXPECT_FALSE(response.trailer("X-Result"));
                co_await peer.wait();
                co_await client.shutdown();
            };
            run_operation(worker, io, operation);
        }
    }
}

TEST(Ruvia, client_body_collection_limit_rejects_before_end_and_preserves_bytes) {
    for (const bool parse_json : {false, true}) {
        decltype(auto) io = ruvia::test::new_test_io_context();
        test_worker worker(io);
        const auto encoded = large_gzip_response_body();
        http1_chunked_response_peer peer(io, encoded);
        peer.start();
        const auto operation = [&]() -> ruvia::task<void> {
            const auto url = "http://127.0.0.1:" + std::to_string(peer.port());
            ruvia::http_client client(worker.attachment_.loop(), local_http_client_config(url));
            auto response = unwrap_client(co_await client.ref().get("/limit").send());
            const ruvia::operation_options bounded{.timeout_ = ruvia::timeout_duration(std::chrono::milliseconds(500))};
            std::error_code error;
            try {
                if (parse_json) {
                    (void)unwrap_client(co_await response.json<ruvia::string>(8, bounded));
                } else {
                    (void)unwrap_client(co_await response.bytes(8, bounded));
                }
            } catch (const ruvia::http_client_error& failure) {
                error = failure.code();
            }
            EXPECT_EQ(error, ruvia::make_error_code(ruvia::http_client_errc::response_too_large));
            EXPECT_FALSE(unwrap_client(response.body().verify_complete()));
            const auto prefix = unwrap_client(co_await response.body().read_text());
            EXPECT_TRUE(prefix && !prefix->empty());
            const auto prefix_size = prefix ? prefix->size() : 0;
            peer.release_terminal_chunk();
            constexpr std::size_t total = 128 * 1024;
            const auto rest = unwrap_client(co_await response.bytes(total - prefix_size));
            EXPECT_EQ(rest.text(), std::string(total - prefix_size, 'z'));
            EXPECT_EQ(response.trailer("x-end"), "retained");
            EXPECT_TRUE(unwrap_client(response.body().verify_complete()));
            co_await client.shutdown();
        };
        run_operation(worker, io, operation);
        peer.wait();
    }
}

TEST(Ruvia, client_response_body_claims_its_shared_lane_only_when_started) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    http1_chunked_response_peer peer(io, large_gzip_response_body());
    peer.start();
    const std::string client_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(peer.port())));
    ruvia::http_client client(worker.attachment_.loop(), local_http_client_config(client_url));
    auto operation = [&]() -> ruvia::task<void> {
        auto response = unwrap_client(co_await client.ref().get("/body-lane").send());
        auto collect = response.bytes();
        auto read = response.body().read();
        auto text = response.body().read_text();
        bool collected = false;
        ruvia::task_scope readers(worker.worker_);
        const auto consume = [&]() -> ruvia::task<void> {
            const auto bytes_value = unwrap_client(co_await std::move(collect));
            collected = bytes_value.size() == 128 * 1024;
        };
        readers.spawn(consume());
        bool read_rejected = false;
        bool text_rejected = false;
        bool collect_rejected = false;
        try {
            (void)unwrap_client(co_await std::move(read));
        } catch (const std::logic_error&) {
            read_rejected = true;
        }
        try {
            (void)unwrap_client(co_await std::move(text));
        } catch (const std::logic_error&) {
            text_rejected = true;
        }
        try {
            (void)unwrap_client(co_await response.bytes());
        } catch (const std::logic_error&) {
            collect_rejected = true;
        }
        peer.release_terminal_chunk();
        co_await readers.join();
        EXPECT_TRUE(read_rejected && text_rejected && collect_rejected);
        EXPECT_TRUE(collected);
        EXPECT_TRUE(!unwrap_client(co_await response.body().read_text()));
        co_await client.shutdown();
    };
    run_operation(worker, io, operation);
    peer.wait();
}

namespace response_cookie_head_tests {
void exercise_final_head_cookies(ruvia::http_client_versions protocol) {
    for (const auto policy : {ruvia::http_client_received_cookie_policy::retain_and_send, ruvia::http_client_received_cookie_policy::ignore}) {
        decltype(auto) io = ruvia::test::new_test_io_context();
        test_worker worker(io);
        const bool http2 = protocol == ruvia::http_client_versions{.http1_ = false};
        cookie_stream_peer peer(io, worker.worker_, http2 ? cookie_peer_mode::http2 : cookie_peer_mode::http1);
        const std::string config_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(peer.port())));
        auto config = local_http_client_config(config_url);
        config.connection_limits_.max_open_ = http2 ? 1 : 2;
        config.versions_ = protocol;
        config.received_cookies_ = policy;
        config.request_timeout_ = std::chrono::seconds(3);
        ruvia::http_client client(worker.attachment_.loop(), config);
        peer.start();
        auto operation = [&]() -> ruvia::task<void> {
            std::optional<ruvia::http_client_response> streaming;
            streaming.emplace(unwrap_client(co_await client.ref().get("/stream").send()));
            EXPECT_FALSE(unwrap_client(streaming->body().verify_complete()));
            EXPECT_TRUE(streaming->protocol_version() == (http2 ? ruvia::http_protocol_version::http2 : ruvia::http_protocol_version::http11));
            EXPECT_EQ(streaming->informational_responses().size(), std::size_t{1});
            {
                auto response = unwrap_client(co_await client.ref().get("/before-abandonment").send());
                EXPECT_TRUE(unwrap_client(co_await response.bytes()).empty());
            }
            streaming.reset();
            {
                auto response = unwrap_client(co_await client.ref().get("/after-abandonment").send());
                EXPECT_TRUE(unwrap_client(co_await response.bytes()).empty());
            }
            co_await peer.wait();
            for (const auto& request : peer.requests_) {
                const bool received = request.find("session=ready") != std::string::npos;
                EXPECT_TRUE(received == (policy == ruvia::http_client_received_cookie_policy::retain_and_send));
                EXPECT_TRUE(request.find("informational=ignored") == std::string::npos);
            }
            co_await client.shutdown();
        };
        run_operation(worker, io, operation);
    }
}
}  // namespace response_cookie_head_tests
using namespace response_cookie_head_tests;

TEST(Ruvia, http_client_retains_final_head_cookies_before_body_completion_and_after_abandonment) {
    exercise_final_head_cookies(ruvia::http_client_versions{});
}

#if defined(RUVIA_ENABLE_HTTP2)
TEST(Ruvia, http2_client_retains_final_head_cookies_before_body_completion_and_after_abandonment) {
    exercise_final_head_cookies(ruvia::http_client_versions{.http1_ = false});
}

#endif

TEST(Ruvia, http1_slow_body_completion_does_not_roll_back_newer_final_head_cookies) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    cookie_stream_peer peer(io, worker.worker_, cookie_peer_mode::http1_replacement);
    const std::string config_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(peer.port())));
    auto config = local_http_client_config(config_url);
    config.connection_limits_.max_open_ = 2;
    config.received_cookies_ = ruvia::http_client_received_cookie_policy::retain_and_send;
    config.request_timeout_ = std::chrono::seconds(3);
    ruvia::http_client client(worker.attachment_.loop(), config);
    peer.start();
    auto operation = [&]() -> ruvia::task<void> {
        auto slow = unwrap_client(co_await client.ref().get("/scope/stream").send());
        EXPECT_FALSE(unwrap_client(slow.body().verify_complete()));
        {
            auto update = unwrap_client(co_await client.ref().get("/scope/update").send());
            EXPECT_TRUE(unwrap_client(co_await update.bytes()).empty());
        }
        // The gate opens only after the newer final head has updated the jar.
        peer.release_terminal_body();
        const auto body = unwrap_client(co_await slow.bytes());
        EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(body.bytes().data()), body.size()), std::string_view("x"));
        {
            auto check = unwrap_client(co_await client.ref().get("/scope/check").send());
            EXPECT_TRUE(unwrap_client(co_await check.bytes()).empty());
        }
        co_await peer.wait();
        EXPECT_TRUE(peer.requests_[0].find("sid=old") != std::string::npos);
        EXPECT_TRUE(peer.requests_[1].find("sid=new") != std::string::npos);
        EXPECT_TRUE(peer.requests_[1].find("sid=old") == std::string::npos);
        co_await client.shutdown();
    };
    run_operation(worker, io, operation);
}

TEST(Ruvia, http_client_merges_explicit_cookie_fields_without_losing_other_headers) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    scripted_head_peer peer(io, worker.worker_, {"HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"});
    const std::string invalid_overridden_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(peer.port())));
    auto invalid_overridden = local_http_client_config(invalid_overridden_url);
    invalid_overridden.cookies_ = {{"sid", "bad value"}, {"sid", "stored"}};
    bool rejected_invalid_overridden = false;
    try {
        ruvia::http_client rejected(worker.attachment_.loop(), invalid_overridden);
    } catch (const std::invalid_argument&) {
        rejected_invalid_overridden = true;
    }
    EXPECT_TRUE(rejected_invalid_overridden);
    const std::string config_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(peer.port())));
    auto config = local_http_client_config(config_url);
    config.max_cookies_ = 2;
    config.max_cookie_bytes_ = 16;
    config.cookies_ = {{"sid", "obsolete-long-value"}, {"mode", "1"}, {"sid", "stored"}};
    ruvia::http_client client(worker.attachment_.loop(), config);
    peer.start();
    auto operation = [&]() -> ruvia::task<void> {
        const std::array fields{ruvia::http_header_view{"Cookie", "a=1"}, ruvia::http_header_view{"X-Test", "present"}, ruvia::http_header_view{"cOoKiE", "b=2"}};
        auto response = unwrap_client(co_await client.ref().get("/").append_headers(fields).send());
        EXPECT_TRUE(unwrap_client(co_await response.bytes()).empty());
        co_await peer.wait();
        EXPECT_EQ(peer.requests_.size(), std::size_t{1});
        if (!peer.requests_.empty()) {
            const std::string_view request = peer.requests_.front();
            std::size_t cookie_count = 0;
            bool merged = false;
            bool other_header = false;
            auto line_start = request.find("\r\n") + 2;
            while (line_start < request.size()) {
                const auto line_end = request.find("\r\n", line_start);
                if (line_end == std::string_view::npos || line_end == line_start) {
                    break;
                }
                const auto line = std::string_view(request).substr(line_start, line_end - line_start);
                const auto colon = line.find(':');
                if (colon != std::string_view::npos) {
                    const auto name = line.substr(0, colon);
                    const auto value = line.substr(colon + 1);
                    if (ruvia::http_ascii_equals_ignore_case(name, "cookie")) {
                        ++cookie_count;
                        merged = value == " a=1; b=2; sid=stored; mode=1";
                    } else if (ruvia::http_ascii_equals_ignore_case(name, "x-test")) {
                        other_header = value == " present";
                    }
                }
                line_start = line_end + 2;
            }
            EXPECT_EQ(cookie_count, std::size_t{1});
            EXPECT_TRUE(merged);
            EXPECT_TRUE(other_header);
        }
        co_await client.shutdown();
    };
    run_operation(worker, io, operation);
}

// RFC 9110 section 9.3.8: stored cookies are sensitive and stay out of TRACE.
TEST(Ruvia, http_client_omits_stored_cookies_from_trace) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    scripted_head_peer peer(io, worker.worker_, {"HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n", "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"});
    const std::string config_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(peer.port())));
    auto config = local_http_client_config(config_url);
    config.cookies_ = {{"sid", "secret"}};
    config.request_timeout_ = std::chrono::seconds(3);
    ruvia::http_client client(worker.attachment_.loop(), config);
    peer.start();
    auto operation = [&]() -> ruvia::task<void> {
        for (const auto* method : {"TRACE", "GET"}) {
            auto response = unwrap_client(co_await client.ref().request(method, "/").send());
            EXPECT_TRUE(unwrap_client(co_await response.bytes()).empty());
        }
        co_await peer.wait();
        EXPECT_EQ(peer.requests_.size(), std::size_t{2});
        if (peer.requests_.size() == 2) {
            EXPECT_TRUE(peer.requests_[0].find("sid=secret") == std::string::npos);
            EXPECT_TRUE(peer.requests_[1].find("sid=secret") != std::string::npos);
        }
        co_await client.shutdown();
    };
    run_operation(worker, io, operation);
}

// RFC 9110 sections 14 and 15.3.7: a range of an encoded representation is not
// decodable alone, so a 206 body is delivered as received.
TEST(Ruvia, http_client_passes_encoded_partial_content_through) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    const std::string gzip_prefix("\x1f\x8b\x08\x00\x00\x00\x00\x00\x00\x03", 10);
    scripted_head_peer peer(io, worker.worker_,
        {"HTTP/1.1 206 Partial Content\r\nContent-Encoding: gzip\r\nContent-Range: bytes 0-9/100\r\n"
         "Content-Length: 10\r\nConnection: close\r\n\r\n" +
            gzip_prefix});
    const std::string config_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(peer.port())));
    auto config = local_http_client_config(config_url);
    config.request_timeout_ = std::chrono::seconds(3);
    ruvia::http_client client(worker.attachment_.loop(), config);
    peer.start();
    auto operation = [&]() -> ruvia::task<void> {
        auto response = unwrap_client(co_await client.ref().get("/range").send());
        EXPECT_EQ(response.status().value(), std::uint16_t{206});
        const auto bytes_value = unwrap_client(co_await response.bytes());
        EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(bytes_value.bytes().data()), bytes_value.size()), std::string_view(gzip_prefix));
        co_await peer.wait();
        co_await client.shutdown();
    };
    run_operation(worker, io, operation);
}

// RFC 9110 §8.4.1 / §12.5.3: content codings are an open registry and a request
// without Accept-Encoding accepts any of them. A stack the client cannot fully
// decode is delivered as received, with Content-Encoding kept.
TEST(Ruvia, http_client_passes_identity_and_unsupported_content_codings_through) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    const std::string opaque("\x01opaque\xff", 8);
    scripted_head_peer peer(io, worker.worker_,
        {"HTTP/1.1 200 OK\r\nContent-Encoding: identity\r\nContent-Length: 8\r\nConnection: close\r\n\r\n" + opaque,
            "HTTP/1.1 200 OK\r\nContent-Encoding: x-custom\r\nContent-Length: 8\r\nConnection: close\r\n\r\n" + opaque,
            "HTTP/1.1 200 OK\r\nContent-Encoding: gzip, compress\r\nContent-Length: 8\r\nConnection: close\r\n\r\n" + opaque});
    const std::string config_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(peer.port())));
    auto config = local_http_client_config(config_url);
    config.request_timeout_ = std::chrono::seconds(3);
    ruvia::http_client client(worker.attachment_.loop(), config);
    peer.start();
    auto operation = [&]() -> ruvia::task<void> {
        for (const std::string_view coding : {"identity", "x-custom", "gzip, compress"}) {
            auto response = unwrap_client(co_await client.ref().get("/coded").send());
            EXPECT_EQ(response.status().value(), std::uint16_t{200});
            EXPECT_TRUE(response.header("Content-Encoding") == std::optional<std::string_view>(coding));
            EXPECT_EQ(response.header("Content-Length"), "8");
            const auto bytes_value = unwrap_client(co_await response.bytes());
            EXPECT_EQ(bytes_value.text(), std::string_view(opaque));
        }
        co_await peer.wait();
        co_await client.shutdown();
    };
    run_operation(worker, io, operation);
}

TEST(Ruvia, http_client_strips_decoded_content_encoding_and_rejects_overdeep_known_stacks) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    const auto gz_hello = *ruvia::encode_http_content(ruvia::http_content_coding::gzip, "hello", {.max_encoded_bytes_ = 1024});
    // Split the encoded content across HTTP chunks, independent of TCP reads.
    std::string chunked = "HTTP/1.1 200 OK\r\nContent-Encoding: gzip\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n";
    for (const char byte : gz_hello) {
        chunked.append("1\r\n").push_back(byte);
        chunked.append("\r\n");
    }
    chunked.append("0\r\n\r\n");
    scripted_head_peer peer(io, worker.worker_,
        {std::move(chunked),
            std::move(std::string("HTTP/1.1 200 OK\r\nContent-Encoding: identity, identity, identity, identity, identity, "
                                  "identity, identity, identity, gzip\r\nContent-Length: ")
                    .append(std::to_string(gz_hello.size()))) +
                "\r\nConnection: close\r\n\r\n" + std::string(gz_hello),
            std::move(std::string("HTTP/1.1 200 OK\r\nContent-Encoding: gzip, gzip, gzip, gzip, gzip, gzip, gzip, gzip, gzip\r\n"
                                  "Content-Length: ")
                    .append(std::to_string(gz_hello.size()))) +
                "\r\nConnection: close\r\n\r\n" + std::string(gz_hello)});
    const std::string config_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(peer.port())));
    auto config = local_http_client_config(config_url);
    config.request_timeout_ = std::chrono::seconds(3);
    ruvia::http_client client(worker.attachment_.loop(), config);
    peer.start();
    auto operation = [&]() -> ruvia::task<void> {
        for (int i = 0; i < 2; ++i) {
            auto response = unwrap_client(co_await client.ref().get("/decoded").send());
            EXPECT_EQ(response.status().value(), std::uint16_t{200});
            const auto bytes_value = unwrap_client(co_await response.bytes());
            EXPECT_EQ(bytes_value.text(), std::string_view("hello"));
            EXPECT_TRUE(!response.header("Content-Encoding").has_value());
            EXPECT_TRUE(!response.header("Content-Length").has_value());
        }
        bool rejected_overdeep = false;
        try {
            auto response = unwrap_client(co_await client.ref().get("/overdeep").send());
            (void)unwrap_client(co_await response.bytes());
        } catch (const ruvia::http_client_error& error) {
            rejected_overdeep = error.code() == ruvia::make_error_code(ruvia::http_client_errc::protocol_error);
        }
        EXPECT_TRUE(rejected_overdeep);
        co_await peer.wait();
        co_await client.shutdown();
    };
    run_operation(worker, io, operation);
}

TEST(Ruvia, http_client_content_decoder_rejects_a_later_suffix_or_truncated_representation) {
    using namespace ruvia::http_client_test::http_client_pool_test;
    const std::string plain(4096, 'x');
    const auto encoded = ruvia::test::brotli_compress(plain);
    ASSERT_GT(encoded.size(), 1U);
    // The inner br stream ends before the outer gzip checksum: finishing
    // the inner coding alone must not publish EOF for the representation.
    const auto wrapped = ruvia::test::gzip_compress(encoded);
    ASSERT_GT(wrapped.size(), 1U);
    enum class ending { trailing_collect,
        trailing_read,
        truncated,
        stacked_truncated,
        transport_failure };
    for (const auto mode : {ending::trailing_collect, ending::trailing_read, ending::truncated, ending::stacked_truncated, ending::transport_failure}) {
        const auto& wire_body = mode == ending::stacked_truncated ? wrapped : encoded;
        const bool truncated = mode == ending::truncated || mode == ending::stacked_truncated;
        decltype(auto) io = ruvia::test::new_test_io_context();
        test_worker worker(io);
        scripted_origin peer(io, worker.worker_);
        asio::ip::tcp::socket socket(io);
        peer.watch(socket);
        const auto serve = [&]() -> asio::awaitable<void> {
            co_await peer.acceptor().async_accept(socket, asio::use_awaitable);
            std::string request;
            co_await asio::async_read_until(socket, asio::dynamic_buffer(request), "\r\n\r\n", asio::use_awaitable);
            const auto length = truncated ? wire_body.size() - 1 : wire_body.size() + 1;
            std::string head = "HTTP/1.1 200 OK\r\nContent-Encoding: br";
            if (mode == ending::stacked_truncated) {
                head += ", gzip";
            }
            head += "\r\nContent-Length: " + std::to_string(length) + "\r\n\r\n";
            const auto first = head + wire_body.substr(0, (std::min)(wire_body.size(), length));
            co_await asio::async_write(socket, asio::buffer(first), asio::use_awaitable);
            if (!truncated) {
                co_await peer.wait_for_release();
                if (mode != ending::transport_failure) {
                    co_await asio::async_write(socket, asio::buffer("!", 1), asio::use_awaitable);
                }
            }
            socket.close();
        };
        peer.start(serve());
        const auto url = "http://127.0.0.1:" + std::to_string(peer.port());
        ruvia::http_client client(worker.loop_, {.base_url_ = url, .request_timeout_ = std::chrono::seconds(2)});
        ruvia::task_scope requests(worker.worker_);
        const auto operation = [&]() -> ruvia::task<void> {
            struct release_on_exit {
                scripted_origin& peer_;
                ~release_on_exit() {
                    peer_.release();
                }
            } unblock{peer};
            auto response = unwrap_client(co_await client.ref().get("/content").send());
            if (!truncated) {
                const auto chunk = unwrap_client(co_await response.body().read_text());
                peer.release();
                EXPECT_TRUE(chunk && *chunk == plain);
                if (mode == ending::transport_failure) {
                    // Retire the transport while its consumer holds the only
                    // delivered slice. Neither shutdown nor verify_complete() is a read.
                    co_await client.shutdown();
                    const auto completion = response.body().verify_complete();
                    EXPECT_FALSE(completion.has_value());
                    if (chunk) {
                        EXPECT_EQ(*chunk, plain);
                    }
                    EXPECT_FALSE((co_await response.body().read()).has_value());
                    co_return;
                }
            }
            if (mode == ending::trailing_read) {
                const auto read = co_await response.body().read_text();
                EXPECT_FALSE(read.has_value());
                if (!read) {
                    EXPECT_EQ(read.error().code(), ruvia::make_error_code(ruvia::http_client_errc::protocol_error));
                }
            } else {
                const auto collected = co_await response.bytes();
                EXPECT_FALSE(collected.has_value());
                if (!collected) {
                    EXPECT_EQ(collected.error().code(), ruvia::make_error_code(ruvia::http_client_errc::protocol_error));
                }
            }
        };
        run_operation(worker, io, [&]() -> ruvia::task<void> {
            co_await run_against(client, peer, requests, operation);
        });
    }
}

TEST(Ruvia, http_client_decode_budget_covers_intermediate_capacity_and_output_reallocation) {
    for (const bool stacked : {false, true}) {
        SCOPED_TRACE(stacked ? "intermediate buffer" : "output reallocation");
        const std::string plain(stacked ? 16 * 1024 : 64 * 1024, 'x');
        auto encoded = ruvia::test::gzip_compress(plain);
        if (stacked) {
            // A large, compressible gzip filename makes the intermediate
            // representation large while keeping the outer wire input tiny.
            encoded[3] |= 0x08;
            encoded.insert(10, std::string(16 * 1024, 'n') + '\0');
            encoded = ruvia::test::gzip_compress(encoded);
        }
        const auto wire = [](std::string_view coding, const std::string& bytes) {
            return "HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Encoding: " +
                std::string(coding) + "\r\nContent-Length: " + std::to_string(bytes.size()) + "\r\n\r\n" + bytes;
        };
        // Neither allocation alone exceeds the budget; coexistence of the
        // retained intermediate and output (or old and new output) does.
        const auto budget = std::size_t{1024} * (stacked ? 30 : 84);
        decltype(auto) io = ruvia::test::new_test_io_context();
        test_worker worker(io);
        const auto recovery = ruvia::test::gzip_compress(plain);
        scripted_head_peer peer(io, worker.worker_, {wire(stacked ? "gzip, gzip" : "gzip", encoded), wire("gzip", recovery)});
        const auto url = "http://127.0.0.1:" + std::to_string(peer.port());
        ruvia::http_client client(worker.loop_, {.base_url_ = url}, {.result_budget_ = {.max_in_flight_bytes_ = budget}});
        peer.start();
        run_operation(worker, io, [&]() -> ruvia::task<void> {
            {
                auto response = unwrap_client(co_await client.ref().get("/budget").send());
                const auto result = co_await response.bytes();
                EXPECT_FALSE(result.has_value());
                if (!result) {
                    EXPECT_EQ(result.error().code(), ruvia::make_error_code(ruvia::http_client_errc::result_budget_exceeded));
                }
            }
            // Streaming one decoded layer needs no overlapping output growth.
            // A failed decoder must not keep its reservations in the domain.
            auto next = unwrap_client(co_await client.ref().get("/again").send());
            std::string received;
            while (const auto chunk = unwrap_client(co_await next.body().read_text())) {
                received.append(*chunk);
            }
            EXPECT_EQ(received, plain);
            co_await peer.wait();
            co_await client.shutdown();
        });
    }
}

TEST(Ruvia, http_client_checks_the_expansion_ratio_of_each_intermediate_representation) {
    // Vary only the gzip filename. The final content stays tiny, but the
    // intermediate representation crosses the 1 MiB grace boundary by one byte.
    const auto response_for = [](std::size_t intermediate_size) {
        auto inner = ruvia::test::gzip_compress("ok");
        inner[3] |= 0x08;
        inner.insert(10, std::string(intermediate_size - inner.size() - 1, 'n') + '\0');
        const auto wire = ruvia::test::gzip_compress(inner);
        return "HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Encoding: gzip, gzip\r\nContent-Length: " + std::to_string(wire.size()) + "\r\n\r\n" + wire;
    };
    constexpr std::size_t grace = 1024 * 1024;
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    scripted_head_peer peer(io, worker.worker_, {response_for(grace), response_for(grace + 1)});
    const auto url = "http://127.0.0.1:" + std::to_string(peer.port());
    ruvia::http_client client(worker.loop_, {.base_url_ = url, .max_decompression_ratio_ = 2});
    peer.start();
    run_operation(worker, io, [&]() -> ruvia::task<void> {
        auto exact = unwrap_client(co_await client.ref().get("/exact").send());
        const auto body = unwrap_client(co_await exact.bytes());
        EXPECT_EQ(body.text(), "ok");
        auto excess = unwrap_client(co_await client.ref().get("/excess").send());
        const auto result = co_await excess.bytes();
        EXPECT_FALSE(result.has_value());
        if (!result) {
            EXPECT_EQ(result.error().code(), ruvia::make_error_code(ruvia::http_client_errc::response_too_large));
        }
        co_await peer.wait();
        co_await client.shutdown();
    });
}

TEST(Ruvia, http_client_first_decode_failure_retains_connection_info) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    const auto encoded = ruvia::test::gzip_compress("ordinary gzip response body");
    const auto wire = "HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Encoding: gzip\r\nContent-Length: " +
        std::to_string(encoded.size()) + "\r\n\r\n" + encoded;
    scripted_head_peer peer(io, worker.worker_, {wire, wire});
    const auto url = "http://127.0.0.1:" + std::to_string(peer.port());
    auto config = local_http_client_config(url);
    config.decode_content_ = true;
    config.max_decompressed_response_bytes_ = 16;
    ruvia::http_client client(worker.loop_, config);
    peer.start();
    run_operation(worker, io, [&]() -> ruvia::task<void> {
        for (const bool streaming : {false, true}) {
            SCOPED_TRACE(streaming ? "read_text" : "bytes");
            auto response = unwrap_client(co_await client.ref().get("/encoded").send());
            const auto& snapshot = response.connection_info();
            const auto expect_failure = [&snapshot](const ruvia::http_client_failure& failure) {
                EXPECT_EQ(failure.code(), ruvia::make_error_code(ruvia::http_client_errc::response_too_large));
                EXPECT_TRUE(failure.request_written());
                const auto* connection = failure.connection_info();
                ASSERT_NE(connection, nullptr);
                EXPECT_EQ(connection->id_, snapshot.id_);
                EXPECT_EQ(connection->remote_, snapshot.remote_);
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
        co_await peer.wait();
        co_await client.shutdown();
    });
}

TEST(Ruvia, http_client_collects_exact_limit_before_a_separate_gzip_footer) {
    using namespace ruvia::http_client_test::http_client_pool_test;
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    scripted_origin peer(io, worker.worker_);
    const std::string plain(4096, 'z');
    const auto encoded = ruvia::test::gzip_compress(plain);
    const auto serve = [&]() -> asio::awaitable<void> {
        auto socket = co_await peer.acceptor().async_accept(asio::use_awaitable);
        asio::streambuf request;
        co_await asio::async_read_until(socket, request, "\r\n\r\n", asio::use_awaitable);
        const auto first = "HTTP/1.1 200 OK\r\nContent-Encoding: gzip\r\nContent-Length: " +
            std::to_string(encoded.size()) + "\r\n\r\n" + encoded.substr(0, encoded.size() - 8);
        co_await asio::async_write(socket, asio::buffer(first), asio::use_awaitable);
        co_await peer.wait_for_release();
        co_await asio::async_write(socket, asio::buffer(encoded.data() + encoded.size() - 8, 8), asio::use_awaitable);
    };
    peer.start(serve());
    const auto url = "http://127.0.0.1:" + std::to_string(peer.port());
    ruvia::http_client client(worker.loop_, {.base_url_ = url, .request_timeout_ = std::chrono::seconds(3), .max_response_bytes_ = plain.size()});
    ruvia::task_scope requests(worker.worker_);
    run_operation(worker, io, [&]() -> ruvia::task<void> {
        co_await run_against(client, peer, requests, [&]() -> ruvia::task<void> {
            struct release_on_exit {
                scripted_origin& peer_;
                ~release_on_exit() {
                    peer_.release();
                }
            } unblock{peer};
            auto response = unwrap_client(co_await client.ref().get("/gzip").send());
            // Release the footer on a subsequent turn, once bytes() has
            // decoded its entire output and is waiting for the wire end.
            asio::post(io, [&] {
                peer.release();
            });
            const auto body = unwrap_client(co_await response.bytes(plain.size()));
            EXPECT_EQ(body.text(), plain);
        });
    });
}

TEST(Ruvia, http1_client_decodes_stacked_content_and_reuses_connection_after_eof) {
    using ruvia::http_client_test::http_client_pool_test::run_against;
    using ruvia::http_client_test::http_client_pool_test::scripted_origin;
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    const std::string expected = std::string(20 * 1024, 'a') + '\n' + std::string(20 * 1024, 'b');
    const auto gzip = ruvia::test::gzip_compress(expected);
    ASSERT_FALSE(gzip.empty());
    const auto encoded = ruvia::test::brotli_compress(gzip);
    ASSERT_FALSE(encoded.empty());
    ASSERT_NE(encoded.size(), expected.size());

    scripted_origin origin(io, worker.worker_);
    asio::ip::tcp::socket socket(io);
    origin.watch(socket);
    const std::string wire =
        "HTTP/1.1 200 OK\r\nContent-Encoding: gzip\r\nContent-Encoding: br\r\n"
        "Content-Type: text/plain\r\nETag: \"stacked\"\r\nContent-Length: " +
        std::to_string(encoded.size()) + "\r\n\r\n" + encoded;
    const auto serve = [&]() -> asio::awaitable<void> {
        co_await origin.acceptor().async_accept(socket, asio::use_awaitable);
        // The follow-up can only succeed on this socket, not on a fresh dial.
        origin.stop_accepting();
        std::string input;
        auto head_size = co_await asio::async_read_until(socket, asio::dynamic_buffer(input), "\r\n\r\n", asio::use_awaitable);
        EXPECT_TRUE(input.starts_with("GET /stacked HTTP/1.1\r\n"));
        input.erase(0, head_size);
        co_await asio::async_write(socket, asio::buffer(wire), asio::use_awaitable);
        co_await asio::async_read_until(socket, asio::dynamic_buffer(input), "\r\n\r\n", asio::use_awaitable);
        EXPECT_TRUE(input.starts_with("GET /next HTTP/1.1\r\n"));
        constexpr std::string_view next = "HTTP/1.1 200 OK\r\nContent-Length: 4\r\nConnection: close\r\n\r\nnext";
        co_await asio::async_write(socket, asio::buffer(next), asio::use_awaitable);
    };
    origin.start(serve());

    const auto url = "http://127.0.0.1:" + std::to_string(origin.port());
    ruvia::http_client client(worker.loop_, {.base_url_ = url, .request_timeout_ = std::chrono::seconds(2)});
    ruvia::task_scope requests(worker.worker_);
    const auto operation = [&]() -> ruvia::task<void> {
        auto response = unwrap_client(co_await client.ref().get("/stacked").send());
        EXPECT_EQ(response.status(), ruvia::http_status::ok);
        EXPECT_EQ(response.protocol_version(), ruvia::http_protocol_version::http11);
        EXPECT_EQ(response.framing(), ruvia::http_client_response_framing::fixed_length);
        EXPECT_EQ(response.content_length(), std::optional<std::uint64_t>{encoded.size()});
        EXPECT_EQ(response.header("Content-Type"), std::optional<std::string_view>{"text/plain"});
        EXPECT_EQ(response.header("ETag"), std::optional<std::string_view>{"\"stacked\""});
        EXPECT_FALSE(response.header("Content-Encoding"));
        EXPECT_FALSE(response.header("Content-Length"));
        EXPECT_FALSE(unwrap_client(response.body().verify_complete()));

        const ruvia::operation_options bounded{.timeout_ = std::chrono::seconds(2)};
        std::string_view remaining(expected);
        while (!remaining.empty()) {
            const auto chunk = unwrap_client(co_await response.body().read_text(bounded));
            if (!chunk || chunk->empty() || chunk->size() > remaining.size()) {
                ADD_FAILURE() << "decoded read did not produce a nonempty chunk fitting the remaining body";
                co_return;
            }
            EXPECT_EQ(*chunk, remaining.substr(0, chunk->size()));
            remaining.remove_prefix(chunk->size());
        }
        EXPECT_FALSE(unwrap_client(co_await response.body().read_text(bounded)).has_value());
        EXPECT_TRUE(unwrap_client(response.body().verify_complete()));
        EXPECT_FALSE(unwrap_client(co_await response.body().read(bounded)).has_value());

        auto next = unwrap_client(co_await client.ref().get("/next").send());
        EXPECT_TRUE(next.connection_info().reused_);
        EXPECT_EQ(next.connection_info().id_, response.connection_info().id_);
        const auto next_body = unwrap_client(co_await next.bytes());
        EXPECT_EQ(next_body.text(), "next");
    };
    run_operation(worker, io, [&]() -> ruvia::task<void> {
        co_await run_against(client, origin, requests, operation);
    });
}

TEST(Ruvia, http_client_preserves_large_unsigned_timeout_bounds) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    loopback_response_server server(io, worker.worker_, {"first", "second"}, std::chrono::milliseconds(10));
    const std::string config_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(server.port())));
    auto config = local_http_client_config(config_url);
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
        auto first = unwrap_client(co_await client.ref().get("/large-config").send());
        auto first_body = unwrap_client(co_await first.bytes());
        EXPECT_EQ(first_body.text(), std::string_view("first"));
        auto second = unwrap_client(co_await client.ref().with_options({.timeout_ = large}).get("/large-operation").send());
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
        const std::string config_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(server.port())));
        auto config = local_http_client_config(config_url);
        config.request_timeout_ = std::chrono::milliseconds(50);
        ruvia::http_client client(worker.attachment_.loop(), config);
        server.start();

        auto operation = [&]() -> ruvia::task<void> {
            auto origin_ref = client.ref().with_options({.timeout_ = std::chrono::seconds(2)});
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
        const std::string config_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(server.port())));
        auto config = local_http_client_config(config_url);
        config.request_timeout_ = std::chrono::seconds(5);
        ruvia::http_client client(worker.attachment_.loop(), config);
        server.start();

        auto operation = [&]() -> ruvia::task<void> {
            auto base = client.ref().with_options({.timeout_ = std::chrono::seconds(5)});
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
        const std::string client_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(server.port())));
        ruvia::http_client client(worker.attachment_.loop(), local_http_client_config(client_url));
        ruvia::stop_source base_stop;
        ruvia::stop_source derived_stop;
        server.start();

        auto operation = [&]() -> ruvia::task<void> {
            // Stop the in-flight exchange once the peer holds its request.
            server.on_request([&base_stop, &derived_stop, stop_base] {
                (stop_base ? base_stop : derived_stop).request_stop();
            });
            ruvia::stop_group cancellation{base_stop.token(), derived_stop.token()};
            auto base = client.ref().with_options({.stop_token_ = base_stop.token()});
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
        const std::string client_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(server.port())));
        ruvia::http_client client(worker.attachment_.loop(), local_http_client_config(client_url));
        server.start();

        auto operation = [&]() -> ruvia::task<void> {
            server.on_request([&worker] {
                worker.attachment_.request_stop();
            });
            bool cancelled = false;
            try {
                (void)unwrap_client(co_await client.ref().get("/event-loop-stop").send());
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
        const std::string client_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(server.port())));
        ruvia::http_client client(worker.attachment_.loop(), local_http_client_config(client_url));
        server.start();

        auto operation = [&]() -> ruvia::task<void> {
            server.on_request([&client] {
                client.request_stop();
            });
            auto cold = client.ref().get("/active-close").send();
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
        const std::string config_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(server.port())));
        auto config = local_http_client_config(config_url);
        config.max_response_bytes_ = 1024;
        ruvia::http_client client(worker.attachment_.loop(), config);
        ruvia::stop_source stop;
        server.start();

        auto operation = [&]() -> ruvia::task<void> {
            auto origin_ref = client.ref().with_options({
                .timeout_ = deadline ? std::optional(std::chrono::milliseconds(40)) : std::nullopt,
                .stop_token_ = stop.token(),
            });
            auto response = unwrap_client(co_await origin_ref.get("/backpressure").send());
            EXPECT_EQ(response.status(), ruvia::http_status::ok);
            EXPECT_EQ(client.ref().stats().in_flight_requests_, std::size_t{1});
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
            EXPECT_EQ(client.ref().stats().failed_requests_, std::size_t{1});
            EXPECT_EQ(client.ref().stats().in_flight_requests_, std::size_t{0});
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
    const std::string config_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(server.port())));
    auto config = local_http_client_config(config_url);
    config.max_response_bytes_ = 1024;
    ruvia::http_client client(worker.attachment_.loop(), config);
    server.start();
    bool joined = false;
    auto operation = [&]() -> ruvia::task<void> {
        auto response = unwrap_client(co_await client.ref().get("/backpressure-stop").send());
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
        const std::string config_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(peer.port())));
        auto config = local_http_client_config(config_url);
        config.max_response_bytes_ = 1024;
        ruvia::http_client client(worker.attachment_.loop(), config);
        ruvia::stop_source stop;
        peer.start();

        auto operation = [&]() -> ruvia::task<void> {
            auto origin_ref = client.ref().with_options({
                .timeout_ = deadline ? std::optional(std::chrono::milliseconds(200)) : std::nullopt,
                .stop_token_ = stop.token(),
            });
            auto response = unwrap_client(co_await origin_ref.get("/transfer-gzip-backpressure").send());
            EXPECT_EQ(response.status(), ruvia::http_status::ok);
            EXPECT_EQ(client.ref().stats().in_flight_requests_, std::size_t{1});
            for (unsigned turn = 0; turn != 4; ++turn) {
                (void)co_await ruvia::async_asio([&io](auto done) {
                    asio::post(io, [done = std::move(done)]() mutable {
                        done(std::error_code{});
                    });
                });
            }
            EXPECT_TRUE(client.ref().stats().plaintext_bytes_received_ >= encoded.size());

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
            EXPECT_EQ(client.ref().stats().failed_requests_, std::size_t{1});
            EXPECT_EQ(client.ref().stats().in_flight_requests_, std::size_t{0});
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
    const std::string config_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(peer.port())));
    auto config = local_http_client_config(config_url);
    config.max_response_bytes_ = 1024;
    ruvia::http_client client(worker.attachment_.loop(), config);
    peer.start();
    bool joined = false;
    auto operation = [&]() -> ruvia::task<void> {
        auto response = unwrap_client(co_await client.ref().get("/transfer-gzip-stop").send());
        EXPECT_EQ(response.status(), ruvia::http_status::ok);
        EXPECT_EQ(client.ref().stats().in_flight_requests_, std::size_t{1});
        for (unsigned turn = 0; turn != 4; ++turn) {
            (void)co_await ruvia::async_asio([&io](auto done) {
                asio::post(io, [done = std::move(done)]() mutable {
                    done(std::error_code{});
                });
            });
        }
        EXPECT_TRUE(client.ref().stats().plaintext_bytes_received_ >= encoded.size());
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
    const std::string config_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(peer.port())));
    auto config = local_http_client_config(config_url);
    config.max_response_bytes_ = 1024;
    ruvia::http_client client(worker.attachment_.loop(), config);
    peer.start();

    std::size_t decoded_bytes = 0;
    auto operation = [&]() -> ruvia::task<void> {
        auto response = unwrap_client(co_await client.ref().get("/transfer-gzip").send());
        EXPECT_EQ(response.status(), ruvia::http_status::ok);
        EXPECT_EQ(client.ref().stats().in_flight_requests_, std::size_t{1});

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
        EXPECT_EQ(client.ref().stats().in_flight_requests_, std::size_t{0});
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
            const std::string client_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(peer.port())));
            ruvia::http_client client(worker.attachment_.loop(), local_http_client_config(client_url));
            response.emplace(unwrap_client(co_await client.ref().get("/retained-response").send()));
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
        const std::string client_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(server.port())));
        auto client = std::make_unique<ruvia::http_client>(worker.attachment_.loop(), local_http_client_config(client_url));
        std::optional<ruvia::http_client_response> response;
        response.emplace(unwrap_client(co_await client->ref().get("/cold-body").send()));
        auto cold = response->bytes();
        co_await client->shutdown();
        client.reset();

        auto retained = unwrap_client(co_await std::move(cold));
        EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(retained.bytes().data()), retained.bytes().size()), std::string_view("cold-body"));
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
        ruvia::http_client client(worker.attachment_.loop(), local_http_client_config(url), {.result_budget_ = {.max_retained_bytes_ = text.size()}});
        std::optional<ruvia::http_client_response> response(unwrap_client(co_await client.ref().get("/json").send()));
        auto cold = response->json<ruvia::string>(text.size());
        auto moved = std::move(*response);
        response.reset();
        response.emplace(std::move(moved));
        auto parsed = unwrap_client(co_await std::move(cold));
        EXPECT_TRUE(unwrap_client(response->body().verify_complete()));
        auto expired = response->json<ruvia::string>();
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
        const std::string client_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(server.port())));
        ruvia::http_client client(worker.attachment_.loop(), local_http_client_config(client_url));
        const auto body_text = [](const ruvia::http_client_response_bytes& bytes_value) {
            return std::string(reinterpret_cast<const char*>(bytes_value.bytes().data()), bytes_value.bytes().size());
        };
        // Larger than the head buffer a connection retains, within the limit.
        const std::string large_value(20 * 1024, 'v');
        const std::array large_headers{ruvia::http_header_view{"X-Large", large_value}};
        auto large = unwrap_client(co_await client.ref().get("/large").append_headers(large_headers).send());
        EXPECT_TRUE(large.status() == ruvia::http_status::ok);
        EXPECT_EQ(body_text(unwrap_client(co_await large.bytes())), std::string("large-head"));
        auto small = unwrap_client(co_await client.ref().get("/small").send());
        EXPECT_TRUE(small.status() == ruvia::http_status::ok);
        EXPECT_EQ(body_text(unwrap_client(co_await small.bytes())), std::string("small-head"));
        co_await server.wait();

        const std::string oversized_value(ruvia::max_http_header_bytes + 2048, 'o');
        const std::array oversized_headers{ruvia::http_header_view{"X-Oversized", oversized_value}};
        std::optional<std::error_code> rejected;
        try {
            (void)unwrap_client(co_await client.ref().get("/oversized").append_headers(oversized_headers).send());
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
    const std::string config_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(peer.port())));
    auto config = local_http_client_config(config_url);

    auto operation = [&]() -> ruvia::task<void> {
        std::optional<ruvia::http_client_response> response;
        bool running_read_failed = false;
        {
            ruvia::http_client client(worker.attachment_.loop(), config);
            response.emplace(unwrap_client(co_await client.ref().get("/incomplete-after-close").send()));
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
                const std::string client_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(acceptor.local_endpoint().port())));
                ruvia::http_client client(worker.attachment_.loop(), {.base_url_ = client_url}, {.result_budget_ = {.max_retained_bytes_ = expected.size()}});
                auto operation = [&]() -> ruvia::task<void> {
                    auto send = client.ref().get("/").send();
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
        ruvia::http_client client(worker.attachment_.loop(), local_http_client_config(url), {.result_budget_ = {.max_retained_bytes_ = payload.size()}});
        auto response = unwrap_client(co_await client.ref().get("/first").send());
        auto body = unwrap_client(co_await response.bytes());
        const auto view = body.text();
        std::optional retained(std::move(body));
        EXPECT_TRUE(body.empty());
        EXPECT_EQ(view.data(), retained->text().data());
        EXPECT_EQ(view, payload);
        auto blocked = unwrap_client(co_await client.ref().get("/blocked").send());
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
        ruvia::http_client client(worker.loop_, local_http_client_config(url), {.result_budget_ = {.max_retained_bytes_ = input.size()}});
        auto json_response = unwrap_client(co_await client.ref().get("/json").send());
        std::optional json(unwrap_client(co_await json_response.json<ruvia::string>()));
        auto text_response = unwrap_client(co_await client.ref().get("/text").send());
        const auto blocked_text = co_await text_response.bytes();
        EXPECT_FALSE(blocked_text.has_value());
        if (!blocked_text) {
            EXPECT_EQ(blocked_text.error().code(), ruvia::make_error_code(ruvia::http_client_errc::result_budget_exceeded));
        }
        EXPECT_EQ(json->value().view(), "abc");
        json.reset();
        std::optional text(unwrap_client(co_await text_response.bytes()));
        auto bytes_response = unwrap_client(co_await client.ref().get("/bytes").send());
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
    const std::string config_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(unavailable.local_endpoint().port())));
    auto config = local_http_client_config(config_url);
    // Windows retries a refused loopback connect for about two seconds.
    config.connect_timeout_ = std::chrono::seconds(20);
    config.acquire_timeout_ = std::chrono::seconds(20);
    config.request_timeout_ = std::chrono::seconds(20);
    ruvia::http_client client(worker.attachment_.loop(), config);
    std::optional<std::error_code> code;
    std::string message{};
    auto operation = [&]() -> ruvia::task<void> {
        try {
            (void)unwrap_client(co_await client.ref().get("/").send());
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
    const auto decoded = std::move(ruvia::parse_json<ruvia::string>(std::string("\"") + message + "\"")).value();
    EXPECT_EQ(decoded.view(), std::string_view(message));
}

TEST(Ruvia, http_client_upload_exchange_owns_chunks_and_trailers_and_drives_continue) {
    constexpr std::string_view trailer_name = "X-End";
    constexpr auto max_trailer_value = ruvia::max_http_header_bytes - trailer_name.size() - std::string_view(": \r\n\r\n").size();
    for (const auto mode : {upload_peer::mode_type::chunked, upload_peer::mode_type::known_length, upload_peer::mode_type::continue_, upload_peer::mode_type::continue_timeout}) {
        decltype(auto) io = ruvia::test::new_test_io_context();
        test_worker worker(io);
        upload_peer peer(io, worker.worker_, mode);
        const std::string config_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(peer.port())));
        auto config = local_http_client_config(config_url);
        config.request_timeout_ = std::chrono::seconds(3);
        ruvia::http_client client(worker.attachment_.loop(), config);
        peer.start();
        auto operation = [&]() -> ruvia::task<void> {
            const bool known = mode == upload_peer::mode_type::known_length;
            const bool expect_continue = mode == upload_peer::mode_type::continue_ || mode == upload_peer::mode_type::continue_timeout;
            auto exchange_value = unwrap_client(co_await client.ref().request("POST", "/upload").upload({.content_length_ = known ? std::optional<ruvia::http_content_length>{6} : std::nullopt, .expectation_ = expect_continue ? ruvia::http_client_request_expectation::continue_ : ruvia::http_client_request_expectation::none, .max_chunk_bytes_ = 3, .continue_timeout_ = std::chrono::milliseconds(20)}));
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
            ruvia::task_scope receivers(worker.worker_);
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
            ruvia::task_scope writers(worker.worker_);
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
            EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(bytes_value.bytes().data()), bytes_value.size()), "ok");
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
        const std::string config_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(peer.port())));
        auto config = local_http_client_config(config_url);
        config.max_response_bytes_ = 1024;
        // Completing a six-byte upload (with or without trailers) must not
        // require a header-section-sized buffer from the response budget.
        ruvia::http_client client(worker.attachment_.loop(), config, {.result_budget_ = {.max_retained_bytes_ = 4096, .max_in_flight_bytes_ = 32 * 1024}});
        peer.start();
        auto operation = [&]() -> ruvia::task<void> {
            std::exception_ptr failure;
            try {
                auto exchange = unwrap_client(co_await client.ref().post("/upload").upload({.content_length_ = known ? std::optional<ruvia::http_content_length>{6} : std::nullopt, .max_chunk_bytes_ = 3}));
                check_client(co_await exchange.body().write("abc"));
                check_client(co_await exchange.body().write("def"));
                const std::array<ruvia::http_header_view, 1> trailers{{{"X-End", "retained"}}};
                check_client(co_await exchange.body().finish(known ? std::span<const ruvia::http_header_view>{} : std::span<const ruvia::http_header_view>(trailers)));
                EXPECT_TRUE(exchange.body().complete());
                auto response = unwrap_client(co_await exchange.response());
                EXPECT_TRUE(response.status() == ruvia::http_status::ok);
                auto bytes = unwrap_client(co_await response.bytes(16));
                EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(bytes.bytes().data()), bytes.size()), "ok");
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
    const std::string config_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(server.port())));
    auto config = local_http_client_config(config_url);
    config.request_timeout_ = std::chrono::seconds(3);
    ruvia::http_client client(worker.attachment_.loop(), config);
    server.start();
    auto operation = [&]() -> ruvia::task<void> {
        auto exchange = unwrap_client(co_await client.ref().post("/upload").upload());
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
        const std::string config_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(acceptor.local_endpoint().port())));
        auto config = local_http_client_config(config_url);
        config.request_timeout_ = std::chrono::seconds(3);
        ruvia::http_client client(worker.attachment_.loop(), config);
        auto operation = [&]() -> ruvia::task<void> {
            auto result = unwrap_client(co_await client.ref().connect("target.test:443").open());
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
            ruvia::task_scope writers(worker.worker_);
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
    const std::string client_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(peer.port())));
    std::optional<ruvia::http_client> client(std::in_place, worker.attachment_.loop(), local_http_client_config(client_url));
    peer.start();
    auto operation = [&]() -> ruvia::task<void> {
        auto exchange_value = unwrap_client(co_await client->ref().request("POST", "/upload").upload({.expectation_ = ruvia::http_client_request_expectation::continue_}));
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
        EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(bytes_value.bytes().data()), bytes_value.size()), "no");
        co_await peer.wait();
        co_await client->shutdown();
        client.reset();
        // The response domain keeps the exchange's output signals alive after
        // client destruction, including the stopped, unfinished upload path.
        EXPECT_EQ(response.status().value(), std::uint16_t{413});
        EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(bytes_value.bytes().data()), bytes_value.size()), "no");
    };
    run_operation(worker, io, operation);
}

namespace early_upload_response_tests {
void exercise_early_response_during_upload(upload_peer::mode_type mode) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    upload_peer peer(io, worker.worker_, mode);
    const std::string config_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(peer.port())));
    auto config = local_http_client_config(config_url);
    config.max_response_bytes_ = 1024;
    config.request_timeout_ = std::chrono::seconds(3);
    ruvia::http_client client(worker.attachment_.loop(), config);
    peer.start();
    auto operation = [&]() -> ruvia::task<void> {
        constexpr std::size_t upload_size = 8 * 1024 * 1024;
        auto exchange = unwrap_client(co_await client.ref().post("/upload").upload({.max_chunk_bytes_ = upload_size}));
        std::string upload(upload_size, 'u');
        bool upload_failed = false;
        ruvia::task_scope writers(worker.worker_);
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
        EXPECT_TRUE(client.ref().stats().plaintext_bytes_sent_ >= peer.head_.size() + peer.uploaded_bytes_);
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

}  // namespace response_body_test
