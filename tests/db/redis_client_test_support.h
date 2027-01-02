#pragma once

#include <chrono>
#include <concepts>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <asio/buffer.hpp>
#include <asio/co_spawn.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/post.hpp>
#include <asio/steady_timer.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>

#include "db/backend_peer_result.h"
#include "db/redis_peer.h"
#include "redis_test_harness.h"
#include "ruvia/redis_client.h"
#include "ruvia/redis_executor.h"
#include "ruvia/worker_pool.h"
#include "worker_task_fixture.h"

namespace redis_client_test {

template <typename result_type>
[[nodiscard]] inline ruvia::task<void> expect_redis_error(ruvia::task<result_type> op, ruvia::backend_error_code expected, std::string_view substr = {}) {
    try {
        (void)co_await std::move(op);
        ADD_FAILURE() << "expected redis_error";
    } catch (const ruvia::redis_error& err) {
        EXPECT_EQ(err.code(), expected);
        if (!substr.empty()) {
            EXPECT_NE(std::string_view(err.what()).find(substr), std::string_view::npos) << err.what();
        }
    }
}

template <typename result_type>
[[nodiscard]] inline ruvia::task<void> expect_conversion_error(ruvia::task<result_type> op, ruvia::conversion_error::code_type expected) {
    try {
        (void)co_await std::move(op);
        ADD_FAILURE() << "expected conversion_error";
    } catch (const ruvia::conversion_error& err) {
        EXPECT_EQ(err.code(), expected);
    }
}

template <typename... socket_types>
inline void stop_redis_peer(std::thread& thread, asio::ip::tcp::acceptor& acceptor, socket_types&... sockets) {
    if (!thread.joinable()) {
        return;
    }
    asio::post(acceptor.get_executor(), [&acceptor, &sockets...] {
        std::error_code ignored;
        acceptor.close(ignored);
        (sockets.close(ignored), ...);
    });
    thread.join();
}

struct redis_reply_script final {
    std::vector<std::string> replies_;
    std::vector<std::vector<std::string>> commands_{};
    ruvia::test::redis_command_reader reader_{};

    [[nodiscard]] std::string_view next_reply(std::vector<std::string> command) {
        const auto index = commands_.size();
        commands_.push_back(std::move(command));
        return index < replies_.size() ? std::string_view(replies_[index]) : std::string_view("-ERR unscripted\r\n");
    }
};

class scripted_redis_peer final {
public:
    explicit scripted_redis_peer(std::vector<std::string> replies, std::chrono::milliseconds reply_delay = {}) :
        script_{std::move(replies)},
        reply_delay_(reply_delay) {
        asio::co_spawn(io_, serve(), [this](std::exception_ptr failure) {
            ruvia::test::check_backend_peer("scripted Redis peer", failure, !acceptor_.is_open());
            std::error_code ignored;
            socket_.close(ignored);
            {
                std::scoped_lock lock(mutex_);
                stopped_ = true;
            }
            cv_.notify_all();
        });
        thread_ = std::thread([this] {
            io_.run();
        });
    }
    ~scripted_redis_peer() {
        stop();
    }
    [[nodiscard]] std::uint16_t port() const noexcept {
        return port_;
    }
    [[nodiscard]] const std::vector<std::vector<std::string>>& commands() const noexcept {
        return script_.commands_;
    }
    void hold_next_reply() {
        std::scoped_lock lock(mutex_);
        hold_next_ = true;
    }
    void release_held_reply() noexcept {
        {
            std::scoped_lock lock(mutex_);
            hold_next_ = false;
        }
        cv_.notify_all();
    }
    void wait_for_received(std::size_t count) {
        std::unique_lock lock(mutex_);
        if (!cv_.wait_for(lock, std::chrono::seconds(5), [&] {
            return received_ >= count || stopped_;
        }) ||
            received_ < count) {
            throw std::runtime_error("scripted_redis_peer did not receive expected command");
        }
    }
    void wait_for_disconnect() {
        std::unique_lock lock(mutex_);
        if (!cv_.wait_for(lock, std::chrono::seconds(5), [this] {
            return stopped_;
        })) {
            throw std::runtime_error("scripted Redis connection was not retired");
        }
    }
    void join() {
        if (thread_.joinable()) {
            thread_.join();
        }
    }
    void stop() {
        if (!thread_.joinable()) {
            return;
        }
        {
            std::scoped_lock lock(mutex_);
            stopped_ = true;
            hold_next_ = false;
        }
        cv_.notify_all();
        asio::post(io_, [this] {
            std::error_code ignored;
            acceptor_.close(ignored);
            socket_.close(ignored);
            delay_timer_.cancel();
        });
        thread_.join();
    }

private:
    asio::awaitable<void> serve() {
        co_await acceptor_.async_accept(socket_, asio::use_awaitable);
        socket_.set_option(asio::ip::tcp::no_delay(true));
        for (;;) {
            auto cmd = co_await script_.reader_.read(socket_);
            {
                std::unique_lock lock(mutex_);
                ++received_;
                cv_.notify_all();
                cv_.wait(lock, [this] {
                    return !hold_next_ || stopped_;
                });
                if (stopped_) {
                    break;
                }
            }
            const auto reply = script_.next_reply(std::move(cmd));
            if (reply_delay_.count() > 0) {
                delay_timer_.expires_after(reply_delay_);
                co_await delay_timer_.async_wait(asio::use_awaitable);
            }
            if (reply.empty()) {
                break;
            }
            co_await asio::async_write(socket_, asio::buffer(reply), asio::use_awaitable);
        }
    }

    redis_reply_script script_;
    std::chrono::milliseconds reply_delay_;
    std::mutex mutex_{};
    std::condition_variable cv_{};
    std::size_t received_{0};
    bool hold_next_{false}, stopped_{false};
    asio::io_context io_;
    asio::ip::tcp::acceptor acceptor_{io_, {asio::ip::tcp::v4(), 0}};
    asio::ip::tcp::socket socket_{io_};
    asio::steady_timer delay_timer_{io_};
    std::uint16_t port_{acceptor_.local_endpoint().port()};
    std::thread thread_;
};

template <typename task_factory>
inline void run_redis_on_pool(const ruvia::redis_config& cfg, task_factory&& make_task) {
    ruvia::worker_pool pool({.worker_count_ = 1});
    ruvia::redis_client client(pool.worker(0), cfg);
    pool.start();
    pool.worker(0).submit(make_task(client)).take_value().take_value();
    pool.request_stop();
    pool.join();
}

template <typename exercise_type>
inline std::vector<std::vector<std::string>> with_scripted_redis(std::vector<std::string> replies, exercise_type&& exercise, std::optional<ruvia::redis_protocol_version> protocol = {}, std::chrono::milliseconds reply_delay = {}) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::worker_attachment worker(io);
    scripted_redis_peer peer(std::move(replies), reply_delay);
    ruvia::redis_client client(worker.worker(), ruvia::test::redis_peer_config(peer.port(), protocol));
    ruvia::test::drive_backend_client(worker, client, std::forward<exercise_type>(exercise));
    reply_delay.count() > 0 ? peer.stop() : peer.join();
    return peer.commands();
}

template <typename exercise_type>
inline void with_live_redis_commands(exercise_type exercise) {
    const auto port = ruvia::test::backend_port("RUVIA_REDIS_COMMANDS_PORT");
    if (!port) {
        GTEST_SKIP() << "Set RUVIA_REDIS_COMMANDS_PORT to an isolated Redis instance";
    }
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::worker_attachment worker(io);
    const ruvia::redis_config cfg{.port_ = *port, .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}, .pool_size_per_worker_ = 1, .blocking_pool_size_per_worker_ = 1, .command_timeout_ = std::chrono::seconds(1)};
    ruvia::redis_client client(worker.worker(), cfg);
    if constexpr (std::invocable<exercise_type&, ruvia::redis_client&, ruvia::redis_client&>) {
        ruvia::test::drive_backend_client(worker, client, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
            ruvia::redis_client peer(worker.worker(), cfg);
            auto with_peer = [&](ruvia::redis_client& p) {
                return exercise(connected, p);
            };
            co_await ruvia::test::exercise_backend_client(peer, with_peer);
        });
    } else if constexpr (std::invocable<exercise_type&, ruvia::redis_client&, ruvia::worker_ref, const ruvia::redis_config&>) {
        ruvia::test::drive_backend_client(worker, client, [&](ruvia::redis_client& connected) {
            return exercise(connected, worker.worker(), cfg);
        });
    } else {
        ruvia::test::drive_backend_client(worker, client, exercise);
    }
}

}  // namespace redis_client_test
