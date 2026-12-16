#pragma once

#include <array>
#include <chrono>
#include <concepts>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <asio/buffer.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/post.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>

#include "redis_test_harness.h"
#include "ruvia/redis_executor.h"
#include "web/db/redis_peer.h"
#include "worker_task_fixture.h"

namespace redis_client_test {

template <typename fn_type>
[[nodiscard]] inline bool throws_invalid_argument(fn_type&& fn) {
    try {
        fn();
        return false;
    } catch (const std::invalid_argument&) {
        return true;
    }
}

template <typename... socket_types>
inline void stop_redis_peer(std::thread& thread, asio::ip::tcp::acceptor& acceptor, socket_types&... sockets) {
    if (!thread.joinable()) {
        return;
    }
    asio::post(acceptor.get_executor(), [&] {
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

    [[nodiscard]] bool send_reply(asio::ip::tcp::socket& socket, std::vector<std::string> command) {
        const auto index = commands_.size();
        commands_.push_back(std::move(command));
        const auto reply = index < replies_.size() ? std::string_view(replies_[index]) : "-ERR unscripted\r\n";
        if (reply.empty()) {
            return false;  // Scripted EOF instead of the reply.
        }
        std::error_code error;
        asio::write(socket, asio::buffer(reply), error);
        return !error;
    }
};

class scripted_redis_peer final {
public:
    explicit scripted_redis_peer(std::vector<std::string> replies) :
        script_{std::move(replies)},
        acceptor_(io_, {asio::ip::tcp::v4(), 0}),
        thread_([this] {
            serve();
        }) {}

    ~scripted_redis_peer() {
        release_held_reply();
        join();
    }

    [[nodiscard]] std::uint16_t port() const {
        return acceptor_.local_endpoint().port();
    }

    void hold_next_reply() {
        std::scoped_lock lock(gate_mutex_);
        hold_next_ = true;
    }

    void release_held_reply() noexcept {
        {
            std::scoped_lock lock(gate_mutex_);
            hold_next_ = false;
        }
        gate_cv_.notify_all();
    }

    // Valid only after join().
    [[nodiscard]] const std::vector<std::vector<std::string>>& commands() const noexcept {
        return script_.commands_;
    }

    void join() {
        if (thread_.joinable()) {
            thread_.join();
        }
    }

private:
    void serve() {
        asio::ip::tcp::socket socket(io_);
        acceptor_.accept(socket);
        std::error_code nodelay_ec;
        socket.set_option(asio::ip::tcp::no_delay(true), nodelay_ec);
        std::array<char, 1024> buffer{};
        for (;;) {
            std::error_code error;
            const auto read = socket.read_some(asio::buffer(buffer), error);
            if (error) {
                return;
            }
            script_.reader_.append({buffer.data(), read});
            while (auto command = script_.reader_.take_command()) {
                {
                    std::unique_lock lock(gate_mutex_);
                    gate_cv_.wait(lock, [this] {
                        return !hold_next_;
                    });
                }
                if (!script_.send_reply(socket, std::move(*command))) {
                    return;
                }
            }
        }
    }

    redis_reply_script script_;
    std::mutex gate_mutex_{};
    std::condition_variable gate_cv_{};
    bool hold_next_{false};
    asio::io_context io_;
    asio::ip::tcp::acceptor acceptor_;
    std::thread thread_;
};

template <typename exercise_type>
inline void with_live_redis_commands(exercise_type exercise) {
    const auto port = ruvia::test::backend_port("RUVIA_REDIS_COMMANDS_PORT");
    if (!port) {
        GTEST_SKIP() << "Set RUVIA_REDIS_COMMANDS_PORT to an isolated Redis instance";
    }

    decltype(auto) io = ruvia::test::new_test_io_context();
    auto worker = ruvia::event_loop_attachment(io);
    ruvia::redis_config config;
    config.port_ = *port;
    config.tls_.mode_ = ruvia::client_tls_mode::disabled;
    config.pool_size_per_worker_ = 1;
    config.blocking_pool_size_per_worker_ = 1;
    config.command_timeout_ = std::chrono::seconds(1);
    ruvia::redis_client client(worker.loop(), config);
    if constexpr (std::invocable<exercise_type&, ruvia::redis_client&, ruvia::redis_client&>) {
        ruvia::test::drive_backend_client(worker, client, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
            ruvia::redis_client peer(worker.loop(), config);
            auto exercise_with_peer = [&](ruvia::redis_client& connected_peer) {
                return exercise(connected, connected_peer);
            };
            co_await ruvia::test::exercise_backend_client(peer, exercise_with_peer);
        });
    } else if constexpr (std::invocable<exercise_type&, ruvia::redis_client&, ruvia::event_loop_ref, const ruvia::redis_config&>) {
        ruvia::test::drive_backend_client(worker, client, [&](ruvia::redis_client& connected) {
            return exercise(connected, worker.loop(), config);
        });
    } else {
        ruvia::test::drive_backend_client(worker, client, exercise);
    }
}

}  // namespace redis_client_test
