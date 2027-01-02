#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <future>
#include <initializer_list>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

#include <asio/buffer.hpp>
#include <asio/co_spawn.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/post.hpp>
#include <asio/read_until.hpp>
#include <asio/redirect_error.hpp>
#include <asio/steady_timer.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>
#include <tl/expected.hpp>

#include "http_client_result.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/http_client.h"
#include "ruvia/task.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_signal.h"
#include "ruvia/worker_timer.h"
#include "worker_task_fixture.h"

// Shared by the HTTP client suites.
namespace ruvia::http_client_test {

[[nodiscard]] inline std::string response_text(const ruvia::http_client_response_bytes& bytes_value) {
    return std::string(bytes_value.text());
}

[[nodiscard]] inline std::string make_url(std::uint16_t port, bool https = false, std::string_view host = "127.0.0.1") {
    std::string url(https ? "https://" : "http://");
    url.append(host).push_back(':');
    url.append(std::to_string(port));
    return url;
}

[[nodiscard]] inline std::string http_ok(std::string_view body, bool close = false, std::string_view extra_headers = {}) {
    std::string wire = "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(body.size()) + "\r\n";
    if (!extra_headers.empty()) {
        wire.append(extra_headers);
    }
    if (close) {
        wire.append("Connection: close\r\n");
    }
    wire.append("\r\n").append(body);
    return wire;
}

template <typename stream_type>
[[nodiscard]] inline asio::awaitable<std::string> read_http_head(stream_type& stream, std::string& buffer) {
    const auto head_size = co_await asio::async_read_until(stream, asio::dynamic_buffer(buffer), "\r\n\r\n", asio::use_awaitable);
    std::string head = buffer.substr(0, head_size);
    buffer.erase(0, head_size);
    co_return head;
}

template <typename stream_type>
[[nodiscard]] inline asio::awaitable<std::string> read_http_head(stream_type& stream) {
    std::string buffer;
    co_return co_await read_http_head(stream, buffer);
}

template <typename stream_type>
[[nodiscard]] inline asio::awaitable<void> write_bytes(stream_type& stream, std::string_view data) {
    co_await asio::async_write(stream, asio::buffer(data), asio::use_awaitable);
}

template <typename stream_type>
[[nodiscard]] inline asio::awaitable<std::error_code> drain_until_error(stream_type& stream) {
    std::array<char, 256> buffer{};
    std::error_code error;
    while (!error) {
        (void)co_await stream.async_read_some(asio::buffer(buffer), asio::redirect_error(asio::use_awaitable, error));
    }
    co_return error;
}

[[nodiscard]] inline ruvia::task<void> yield_turns(asio::io_context& io, unsigned turns = 4) {
    for (unsigned turn = 0; turn != turns; ++turn) {
        (void)co_await ruvia::async_asio([&io](auto done) {
            asio::post(io, [done = std::move(done)]() mutable {
                done(std::error_code{});
            });
        });
    }
}

template <typename value_type>
[[nodiscard]] inline ruvia::task<std::optional<std::error_code>> client_error_code(ruvia::task<tl::expected<value_type, ruvia::http_client_failure>> op) {
    const auto result = co_await std::move(op);
    if (!result) {
        co_return result.error().code();
    }
    co_return std::nullopt;
}

template <typename value_type>
[[nodiscard]] inline ruvia::task<std::optional<std::error_code>> system_error_code(ruvia::task<tl::expected<value_type, std::error_code>> op) {
    const auto result = co_await std::move(op);
    if (!result) {
        co_return result.error();
    }
    co_return std::nullopt;
}

template <typename value_type>
[[nodiscard]] inline ruvia::task<std::optional<std::error_code>> system_error_code(ruvia::task<value_type> op) {
    try {
        if constexpr (std::is_void_v<value_type>) {
            co_await std::move(op);
        } else {
            (void)co_await std::move(op);
        }
        co_return std::nullopt;
    } catch (const std::system_error& error) {
        co_return error.code();
    }
}

template <typename exception_type, typename awaitable_type>
[[nodiscard]] inline ruvia::task<bool> throws_on_await(awaitable_type op) {
    try {
        static_cast<void>(co_await std::move(op));
        co_return false;
    } catch (const exception_type&) {
        co_return true;
    }
}

class scoped_blocking_gate final {
public:
    scoped_blocking_gate() = default;
    scoped_blocking_gate(const scoped_blocking_gate&) = delete;
    scoped_blocking_gate& operator=(const scoped_blocking_gate&) = delete;

    ~scoped_blocking_gate() {
        release();
    }

    [[nodiscard]] bool block(ruvia::blocking_pool& pool) {
        std::promise<void> entered;
        const auto status = pool.post([&entered, gate = release_.get_future()] {
            entered.set_value();
            gate.wait();
        });
        if (status != ruvia::post_status::accepted) {
            return false;
        }
        entered.get_future().wait();
        return true;
    }

    void release() {
        if (!released_) {
            released_ = true;
            release_.set_value();
        }
    }

private:
    std::promise<void> release_;
    bool released_{false};
};

// Record one request per connection and send the corresponding scripted head.
class scripted_head_peer final {
public:
    scripted_head_peer(asio::io_context& io, const worker_ref& worker, std::vector<std::string> heads) :
        acceptor_(io, {asio::ip::tcp::v4(), std::uint16_t{0}}),
        socket_(io),
        done_(worker),
        heads_(std::move(heads)) {
        requests_.reserve(heads_.size());
    }

    scripted_head_peer(asio::io_context& io, const worker_ref& worker, std::initializer_list<std::string_view> heads) :
        scripted_head_peer(io, worker, std::vector<std::string>(heads.begin(), heads.end())) {}

    [[nodiscard]] std::uint16_t port() const {
        return acceptor_.local_endpoint().port();
    }

    [[nodiscard]] std::string url() const {
        return make_url(port());
    }

    void start() {
        if (!deadline_.schedule(done_.worker(), std::chrono::steady_clock::now() + std::chrono::seconds(5), [this](worker_timer_status outcome) noexcept {
            if (outcome == worker_timer_status::expired) {
                stop();
            }
        })) {
            throw std::runtime_error("scripted peer worker is stopping");
        }
        asio::co_spawn(acceptor_.get_executor(), serve(), [this](std::exception_ptr failure) {
            failure_ = std::move(failure);
            complete_ = true;
            deadline_.cancel();
            done_.notify();
        });
    }

    void stop() noexcept {
        std::error_code ignored;
        acceptor_.close(ignored);
        socket_.close(ignored);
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
            co_await acceptor_.async_accept(socket_, asio::use_awaitable);
            auto& request = requests_.emplace_back();
            co_await asio::async_read_until(socket_, asio::dynamic_buffer(request), "\r\n\r\n", asio::use_awaitable);
            co_await asio::async_write(socket_, asio::buffer(head), asio::use_awaitable);
            socket_.close();
        }
    }

    asio::ip::tcp::acceptor acceptor_;
    asio::ip::tcp::socket socket_;
    worker_timer_registration deadline_;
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
        gate_(io),
        progress_(worker_value) {
        gate_.expires_at(asio::steady_timer::time_point::max());
    }
    scripted_origin(asio::io_context&, ruvia::worker_ref&&) = delete;

    [[nodiscard]] std::uint16_t port() const {
        return acceptor_.local_endpoint().port();
    }
    [[nodiscard]] std::string url(bool https = false, std::string_view host = "127.0.0.1") const {
        return make_url(port(), https, host);
    }
    [[nodiscard]] asio::ip::tcp::acceptor& acceptor() noexcept {
        return acceptor_;
    }

    void start(asio::awaitable<void> script) {
        if (!guard_.schedule(progress_.worker(), std::chrono::steady_clock::now() + std::chrono::seconds(10), [this](worker_timer_status outcome) noexcept {
            if (outcome == worker_timer_status::expired) {
                close_all();
            }
        })) {
            throw std::runtime_error("scripted origin worker is stopping");
        }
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
    void unwatch(asio::ip::tcp::socket::lowest_layer_type& socket) noexcept {
        std::erase(sockets_, &socket);
    }
    struct scoped_watch final {
        scripted_origin* origin_;
        asio::ip::tcp::socket::lowest_layer_type* socket_;
        ~scoped_watch() {
            if (origin_ != nullptr && socket_ != nullptr) {
                origin_->unwatch(*socket_);
            }
        }
    };
    [[nodiscard]] scoped_watch watch_scoped(asio::ip::tcp::socket::lowest_layer_type& socket) {
        watch(socket);
        return scoped_watch{this, &socket};
    }
    void advance() noexcept {
        ++step_;
        progress_.notify();
    }
    [[nodiscard]] asio::awaitable<void> wait_for_release() {
        while (releases_ == 0 && !aborted_) {
            std::error_code ignored;
            co_await gate_.async_wait(asio::redirect_error(asio::use_awaitable, ignored));
        }
        if (releases_ == 0) {
            throw asio::system_error(asio::error::operation_aborted);
        }
        --releases_;
    }

    // Client side.
    void release() {
        ++releases_;
        gate_.cancel();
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
        // A script draining until disconnect can return normally even when
        // the watchdog, rather than the client, closed its socket.
        if (aborted_) {
            throw std::system_error(std::make_error_code(std::errc::operation_canceled), "scripted origin aborted");
        }
    }
    void stop_accepting() {
        std::error_code ignored;
        acceptor_.close(ignored);
    }
    void close_all() noexcept {
        aborted_ = true;
        gate_.cancel();
        std::error_code ignored;
        acceptor_.close(ignored);
        for (auto* socket : sockets_) {
            socket->close(ignored);
        }
    }

private:
    asio::io_context& io_;
    asio::ip::tcp::acceptor acceptor_;
    worker_timer_registration guard_;
    asio::steady_timer gate_;
    ruvia::worker_signal progress_;
    std::vector<asio::ip::tcp::socket::lowest_layer_type*> sockets_{};
    std::exception_ptr failure_;
    std::size_t step_{0};
    std::size_t releases_{0};
    bool aborted_{false};
    bool finished_{false};
};

struct release_on_exit final {
    scripted_origin& origin_;
    ~release_on_exit() {
        origin_.release();
    }
};

}  // namespace http_client_pool_test

template <typename fn_type>
[[nodiscard]] inline ruvia::task<void> with_http_client(
    ruvia::worker_ref loop,
    std::span<const ruvia::http_client_config> configs,
    fn_type fn,
    ruvia::http_client_worker_config worker_config = {}) {
    ruvia::http_client client(loop, configs, std::move(worker_config));
    std::exception_ptr failure;
    try {
        if constexpr (std::is_invocable_v<fn_type&, ruvia::http_client&, const ruvia::worker_ref&>) {
            co_await fn(client, loop);
        } else {
            co_await fn(client);
        }
    } catch (...) {
        failure = std::current_exception();
    }
    co_await client.shutdown();
    if (failure) {
        std::rethrow_exception(failure);
    }
}

template <typename fn_type>
[[nodiscard]] inline ruvia::task<void> with_http_client(
    ruvia::worker_ref loop,
    ruvia::http_client_config config,
    fn_type fn,
    ruvia::http_client_worker_config worker_config = {}) {
    co_await with_http_client(loop, std::span<const ruvia::http_client_config>(&config, 1), std::move(fn), std::move(worker_config));
}

template <typename config_fn_type, typename client_fn_type>
inline void run_with_head_peer(
    std::vector<std::string> heads,
    config_fn_type&& configure,
    client_fn_type&& exercise,
    ruvia::http_client_worker_config worker_config = {}) {
    ruvia::test::run_on_loop([&](asio::io_context& io, const ruvia::worker_ref& loop, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        return [](asio::io_context& io_ref, ruvia::worker_ref loop_ref, ruvia::worker_ref worker_ref_val,
                   std::vector<std::string> peer_heads, config_fn_type& cfg_fn, client_fn_type& run_fn,
                   ruvia::http_client_worker_config wcfg) -> ruvia::task<void> {
            scripted_head_peer peer(io_ref, worker_ref_val, std::move(peer_heads));
            const auto url = peer.url();
            ruvia::http_client_config config{.base_url_ = url, .request_timeout_ = std::chrono::seconds(3)};
            cfg_fn(config);
            ruvia::http_client client(loop_ref, config, std::move(wcfg));
            peer.start();
            std::exception_ptr failure;
            try {
                if constexpr (std::is_invocable_v<client_fn_type&, ruvia::http_client&, scripted_head_peer&, const ruvia::worker_ref&>) {
                    co_await run_fn(client, peer, worker_ref_val);
                } else if constexpr (std::is_invocable_v<client_fn_type&, ruvia::http_client&, scripted_head_peer&>) {
                    co_await run_fn(client, peer);
                } else {
                    co_await run_fn(client);
                }
            } catch (...) {
                failure = std::current_exception();
                peer.stop();
            }
            try {
                co_await client.shutdown();
            } catch (...) {
                if (!failure) {
                    failure = std::current_exception();
                }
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
        }(io, loop, worker, std::move(heads), configure, exercise, std::move(worker_config));
    });
}

template <typename client_fn_type>
inline void run_with_head_peer(std::vector<std::string> heads, client_fn_type&& exercise, ruvia::http_client_worker_config worker_config = {}) {
    run_with_head_peer(
        std::move(heads),
        [](ruvia::http_client_config&) {},
        std::forward<client_fn_type>(exercise),
        std::move(worker_config));
}

template <typename script_fn_type, typename config_fn_type, typename client_fn_type>
inline void run_scripted(
    script_fn_type&& script_fn,
    config_fn_type&& configure,
    client_fn_type&& exercise,
    ruvia::http_client_worker_config worker_config = {},
    ruvia::worker_attachment_options loop_options = {.queue_capacity_ = 8}) {
    ruvia::test::run_on_loop([&](asio::io_context& io, const ruvia::worker_ref& loop, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        return [](asio::io_context& io_ref, ruvia::worker_ref loop_ref, ruvia::worker_ref worker_ref_val,
                   script_fn_type& s_fn, config_fn_type& cfg_fn, client_fn_type& c_fn,
                   ruvia::http_client_worker_config wcfg) -> ruvia::task<void> {
            http_client_pool_test::scripted_origin origin(io_ref, worker_ref_val);
            const auto url = origin.url();
            ruvia::http_client_config config{.base_url_ = url, .request_timeout_ = std::chrono::seconds(3)};
            std::string custom_url;
            if constexpr (std::is_invocable_v<config_fn_type&, ruvia::http_client_config&, const http_client_pool_test::scripted_origin&, std::string&>) {
                cfg_fn(config, origin, custom_url);
            } else if constexpr (std::is_invocable_v<config_fn_type&, ruvia::http_client_config&, const http_client_pool_test::scripted_origin&>) {
                cfg_fn(config, origin);
            } else {
                cfg_fn(config);
            }
            ruvia::http_client client(loop_ref, config, std::move(wcfg));
            ruvia::task_group requests(worker_ref_val);
            if constexpr (std::is_invocable_v<script_fn_type&, asio::io_context&, http_client_pool_test::scripted_origin&>) {
                origin.start(s_fn(io_ref, origin));
            } else {
                origin.start(s_fn(origin));
            }
            std::exception_ptr failure;
            try {
                if constexpr (std::is_invocable_v<client_fn_type&, ruvia::http_client&, http_client_pool_test::scripted_origin&, const ruvia::worker_ref&>) {
                    co_await c_fn(client, origin, loop_ref);
                } else if constexpr (std::is_invocable_v<client_fn_type&, ruvia::http_client&, http_client_pool_test::scripted_origin&, ruvia::task_group&, asio::io_context&, const ruvia::worker_ref&>) {
                    co_await c_fn(client, origin, requests, io_ref, worker_ref_val);
                } else if constexpr (std::is_invocable_v<client_fn_type&, ruvia::http_client&, http_client_pool_test::scripted_origin&, ruvia::task_group&, const ruvia::worker_ref&>) {
                    co_await c_fn(client, origin, requests, worker_ref_val);
                } else if constexpr (std::is_invocable_v<client_fn_type&, ruvia::http_client&, http_client_pool_test::scripted_origin&, ruvia::task_group&>) {
                    co_await c_fn(client, origin, requests);
                } else if constexpr (std::is_invocable_v<client_fn_type&, ruvia::http_client&, http_client_pool_test::scripted_origin&, asio::io_context&, const ruvia::worker_ref&>) {
                    co_await c_fn(client, origin, io_ref, worker_ref_val);
                } else if constexpr (std::is_invocable_v<client_fn_type&, ruvia::http_client&, http_client_pool_test::scripted_origin&>) {
                    co_await c_fn(client, origin);
                } else if constexpr (std::is_invocable_v<client_fn_type&, ruvia::http_client&, const ruvia::worker_ref&>) {
                    co_await c_fn(client, worker_ref_val);
                } else {
                    co_await c_fn(client);
                }
            } catch (...) {
                failure = std::current_exception();
                origin.release();
            }
            origin.stop_accepting();
            try {
                co_await client.shutdown();
            } catch (...) {
                if (!failure) {
                    failure = std::current_exception();
                }
                origin.close_all();
            }
            try {
                co_await requests.join();
            } catch (...) {
                if (!failure) {
                    failure = std::current_exception();
                }
            }
            try {
                co_await origin.join();
            } catch (...) {
                if (!failure) {
                    failure = std::current_exception();
                }
            }
            if (failure) {
                std::rethrow_exception(failure);
            }
        }(io, loop, worker, script_fn, configure, exercise, std::move(worker_config));
    }, std::move(loop_options));
}

}  // namespace ruvia::http_client_test
