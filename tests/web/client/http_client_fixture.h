#pragma once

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

#include <asio/buffer.hpp>
#include <asio/co_spawn.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/read_until.hpp>
#include <asio/redirect_error.hpp>
#include <asio/steady_timer.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>

#include "ruvia/asio_bridge.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/http_client.h"
#include "ruvia/task.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_signal.h"

// Shared by the HTTP client suites.
namespace ruvia::http_client_test {

class test_worker final {
public:
    explicit test_worker(asio::io_context& io) :
        attachment_(ruvia::event_loop_attachment(io, {.queue_capacity_ = 8})),
        loop_(attachment_.loop()),
        worker_(loop_.worker()) {}

    test_worker(const test_worker&) = delete;
    test_worker& operator=(const test_worker&) = delete;

    ruvia::event_loop_attachment attachment_;
    ruvia::event_loop_ref loop_;
    ruvia::worker_ref worker_;
};

template <typename operation_type>
inline void run_operation(test_worker& worker_value, asio::io_context& io, operation_type&& operation) {
    std::exception_ptr failure;
    auto run = [&]() -> ruvia::task<void> {
        try {
            co_await operation();
        } catch (...) {
            failure = std::current_exception();
        }
        worker_value.attachment_.request_stop();
    };
    auto root = worker_value.attachment_.loop().submit(run()).take_value();
    worker_value.attachment_.run();
    std::move(root).take_value();
    io.restart();
    if (failure != nullptr) {
        std::rethrow_exception(failure);
    }
}

// A failed client operation must not leave the peer's accept pending, which
// would keep the I/O context running.
struct acceptor_closer final {
    asio::ip::tcp::acceptor& acceptor_;
    ~acceptor_closer() {
        std::error_code ignored;
        acceptor_.close(ignored);
    }
};

[[nodiscard]] inline std::string_view response_text(const ruvia::http_client_response_bytes& bytes_value) noexcept {
    return bytes_value.text();
}

// Record one request per connection and send the corresponding scripted head.
class scripted_head_peer final {
public:
    scripted_head_peer(asio::io_context& io, const worker_ref& worker, std::initializer_list<std::string_view> heads) :
        acceptor_(io, {asio::ip::tcp::v4(), std::uint16_t{0}}),
        deadline_(io),
        done_(worker),
        heads_(heads.begin(), heads.end()) {
        requests_.reserve(heads_.size());
    }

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
        asio::co_spawn(acceptor_.get_executor(), serve(), [this](std::exception_ptr failure) {
            failure_ = std::move(failure);
            complete_ = true;
            deadline_.cancel();
            done_.notify();
        });
    }

    [[nodiscard]] task<void> wait() {
        while (!complete_) {
            co_await done_.wait();
        }
        if (failure_) {
            std::rethrow_exception(failure_);
        }
    }

    std::vector<std::string> requests_;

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
    worker_signal done_;
    std::vector<std::string> heads_;
    std::exception_ptr failure_;
    bool complete_{false};
};

namespace http_client_pool_test {

// Completion, progress and gating of one scripted origin coroutine, observed
// from the client's worker. Its guard closes the acceptor and every connection
// the script registered, so a client that stops early cannot leave it pending.
class scripted_origin final {
public:
    scripted_origin(asio::io_context& io, const ruvia::worker_ref& worker_value) :
        io_(io),
        acceptor_(io, {asio::ip::make_address("127.0.0.1"), 0}),
        guard_(io),
        gate_(io),
        progress_(worker_value) {
        gate_.expires_at(asio::steady_timer::time_point::max());
    }
    scripted_origin(asio::io_context&, ruvia::worker_ref&&) = delete;

    [[nodiscard]] std::uint16_t port() const {
        return acceptor_.local_endpoint().port();
    }
    [[nodiscard]] asio::ip::tcp::acceptor& acceptor() noexcept {
        return acceptor_;
    }

    void start(asio::awaitable<void> script) {
        guard_.expires_after(std::chrono::seconds(10));
        guard_.async_wait([this](const std::error_code& error) {
            if (error || finished_) {
                return;
            }
            std::error_code ignored;
            acceptor_.close(ignored);
            for (auto* socket : sockets_) {
                socket->close(ignored);
            }
        });
        asio::co_spawn(io_, std::move(script), [this](std::exception_ptr failure) {
            failure_ = std::move(failure);
            finished_ = true;
            guard_.cancel();
            progress_.notify();
        });
    }

    // Script side.
    void watch(asio::ip::tcp::socket::lowest_layer_type& socket) {
        sockets_.push_back(&socket);
    }
    void advance() noexcept {
        ++step_;
        progress_.notify();
    }
    [[nodiscard]] asio::awaitable<void> wait_for_release() {
        std::error_code ignored;
        co_await gate_.async_wait(asio::redirect_error(asio::use_awaitable, ignored));
        gate_.expires_at(asio::steady_timer::time_point::max());
    }

    // Client side.
    void release() {
        gate_.expires_at(asio::steady_timer::time_point::min());
    }
    [[nodiscard]] ruvia::task<void> reach(std::size_t step) {
        while (step_ < step && !finished_) {
            co_await progress_.wait();
        }
        if (failure_) {
            std::rethrow_exception(failure_);
        }
        if (step_ < step) {
            throw std::runtime_error("scripted origin ended early");
        }
    }
    [[nodiscard]] ruvia::task<void> join() {
        while (!finished_) {
            co_await progress_.wait();
        }
        if (failure_) {
            std::rethrow_exception(failure_);
        }
    }
    void stop_accepting() {
        std::error_code ignored;
        acceptor_.close(ignored);
    }

private:
    asio::io_context& io_;
    asio::ip::tcp::acceptor acceptor_;
    asio::steady_timer guard_;
    asio::steady_timer gate_;
    ruvia::worker_signal progress_;
    std::vector<asio::ip::tcp::socket::lowest_layer_type*> sockets_{};
    std::exception_ptr failure_;
    std::size_t step_{0};
    bool finished_{false};
};

// Runs `operation`, then always shuts the client down and joins the requests
// it spawned into `requests` and `origin`, so a failed check cannot leave the
// origin, the client or a request pending.
template <typename operation_type>
[[nodiscard]] inline ruvia::task<void> run_against(ruvia::http_client& client, scripted_origin& origin, ruvia::task_group& requests, operation_type&& operation) {
    std::exception_ptr failure;
    try {
        co_await operation();
    } catch (...) {
        failure = std::current_exception();
    }
    origin.stop_accepting();
    co_await client.shutdown();
    try {
        co_await requests.join();
        co_await origin.join();
    } catch (...) {
        if (!failure) {
            failure = std::current_exception();
        }
    }
    if (failure) {
        std::rethrow_exception(failure);
    }
}

}  // namespace http_client_pool_test

}  // namespace ruvia::http_client_test
