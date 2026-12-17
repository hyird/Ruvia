#pragma once

#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <future>
#include <initializer_list>
#include <memory>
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

[[nodiscard]] inline std::string large_gzip_response_body() {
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

}  // namespace response_body_test
