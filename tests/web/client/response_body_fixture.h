#pragma once

#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <asio/co_spawn.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/read_until.hpp>
#include <asio/redirect_error.hpp>
#include <asio/steady_timer.hpp>
#include <asio/streambuf.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>

#include "http_client_fixture.h"
#include "ruvia/http_content_codec.h"
#include "ruvia/http_content_coding.h"
#include "ruvia/move_only_function.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_signal.h"

namespace response_body_test {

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
            responses_.emplace_back("HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(body.size()) + "\r\nX-Peer: retained\r\nConnection: close\r\n\r\n");
            responses_.back().append(body);
        }
    }

    [[nodiscard]] std::uint16_t port() const {
        return acceptor_.local_endpoint().port();
    }

    void start() {
        asio::co_spawn(io_context_, serve(), [this](std::exception_ptr failure) {
            failure_ = std::move(failure);
            complete_ = true;
            done_.notify();
        });
    }

    void on_request(ruvia::move_only_function<void()> callback) {
        on_request_ = std::move(callback);
    }

    void stop_accepting() {
        std::error_code ignored;
        acceptor_.close(ignored);
    }

    [[nodiscard]] ruvia::task<void> wait() {
        while (!complete_) {
            co_await done_.wait();
        }
        if (failure_ != nullptr) {
            std::rethrow_exception(failure_);
        }
    }

private:
    asio::awaitable<void> serve() {
        for (std::size_t index = 0;; ++index) {
            auto socket = co_await acceptor_.async_accept(asio::use_awaitable);
            asio::streambuf request;
            co_await asio::async_read_until(socket, request, "\r\n\r\n", asio::use_awaitable);
            if (auto callback = std::exchange(on_request_, {})) {
                callback();
            }
            if (close_without_response_ && index >= responses_before_close_) {
                std::error_code ignored;
                socket.close(ignored);
                co_return;
            }
            if (response_delay_ != std::chrono::milliseconds::zero()) {
                asio::steady_timer timer(io_context_, response_delay_);
                co_await timer.async_wait(asio::use_awaitable);
            }
            co_await asio::async_write(socket, asio::buffer(responses_[index]), asio::use_awaitable);
            if (index + 1 == responses_.size()) {
                co_return;
            }
        }
    }

    asio::io_context& io_context_;
    asio::ip::tcp::acceptor acceptor_;
    std::vector<std::string> responses_{};
    ruvia::worker_signal done_;
    std::exception_ptr failure_;
    ruvia::move_only_function<void()> on_request_;
    std::chrono::milliseconds response_delay_;
    bool close_without_response_;
    std::size_t responses_before_close_;
    bool complete_{false};
};

[[nodiscard]] inline std::string large_gzip_response_body() {
    const std::string body(128 * 1024, 'z');
    auto result_value = ruvia::encode_http_content(ruvia::http_content_coding::gzip, body, {.max_encoded_bytes_ = body.size()});
    if (!result_value.has_value()) {
        throw std::runtime_error("could not encode fake HTTP response body");
    }
    return std::string(result_value->data(), result_value->size());
}

using ruvia::http_client_test::http_client_pool_test::scripted_origin;

[[nodiscard]] inline std::string chunked_gzip_response(std::string_view encoded, std::string_view long_header = {}) {
    std::array<char, 2 * sizeof(std::size_t)> chunk_size{};
    const auto [chunk_end, chunk_error] = std::to_chars(chunk_size.data(), chunk_size.data() + chunk_size.size(), encoded.size(), 16);
    if (chunk_error != std::errc{}) {
        throw std::runtime_error("HTTP/1 peer could not format chunk size");
    }
    std::string response{"HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip, chunked\r\nTrailer: X-End\r\nConnection: close\r\n"};
    if (!long_header.empty()) {
        response.append("X-Long: ").append(long_header).append("\r\n");
    }
    response.append("\r\n").append(chunk_size.data(), chunk_end).append("\r\n").append(encoded).append("\r\n");
    return response;
}

enum class response_end : std::uint8_t { terminal_gate,
    wait_for_client_close };

inline asio::awaitable<void> serve_response(scripted_origin& peer, std::string response, response_end end) {
    auto socket = co_await peer.acceptor().async_accept(asio::use_awaitable);
    auto watched = peer.watch_scoped(socket.lowest_layer());
    (void)co_await ruvia::http_client_test::read_http_head(socket);
    if (end == response_end::terminal_gate) {
        co_await ruvia::http_client_test::write_bytes(socket, response);
        co_await peer.wait_for_release();
        constexpr std::string_view terminal = "0\r\nX-End: retained\r\n\r\n";
        co_await ruvia::http_client_test::write_bytes(socket, terminal);
        co_return;
    }
    // Closing a backpressured connection may interrupt the write itself.
    std::error_code error;
    co_await asio::async_write(socket, asio::buffer(response), asio::redirect_error(asio::use_awaitable, error));
    if (!error) {
        error = co_await ruvia::http_client_test::drain_until_error(socket);
    }
    if (error != asio::error::eof && error != asio::error::connection_reset && error != asio::error::broken_pipe && error != asio::error::connection_aborted) {
        throw std::system_error(error, "waiting for the HTTP client to close");
    }
}

inline ruvia::task<void> run_response_peer(scripted_origin& peer, std::string response, response_end end, ruvia::task<void> exercise) {
    peer.start(serve_response(peer, std::move(response), end));
    std::exception_ptr failure;
    try {
        co_await std::move(exercise);
    } catch (...) {
        failure = std::current_exception();
        peer.close_all();
    }
    try {
        co_await peer.join();
    } catch (...) {
        if (!failure) {
            throw;
        }
    }
    if (failure) {
        std::rethrow_exception(failure);
    }
}

}  // namespace response_body_test
