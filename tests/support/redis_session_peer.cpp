#include "web/db/redis_session_peer.h"

#include <cstddef>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <asio/buffer.hpp>
#include <asio/co_spawn.hpp>
#include <asio/error.hpp>
#include <asio/executor_work_guard.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/post.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>

#ifdef RUVIA_ENABLE_REDIS
#include "ruvia/redis_executor.h"
#endif
#include "web/db/redis_peer.h"

namespace ruvia::test {

struct redis_session_store_peer::impl final {
    using socket_type = asio::ip::tcp::socket;

    explicit impl(std::map<std::string, std::string> store) :
        acceptor_(io_, {asio::ip::address_v4::loopback(), 0}),
        work_(asio::make_work_guard(io_)),
        store_(std::move(store)) {
        asio::co_spawn(io_, accept(), [this](std::exception_ptr failure) {
            fail(failure);
        });
        thread_ = std::thread([this] {
            io_.run();
        });
    }

    ~impl() {
        asio::post(io_, [this] {
            closing_ = true;
            std::error_code ignored;
            acceptor_.close(ignored);
            for (const auto& socket : sockets_) {
                socket->close(ignored);
            }
            work_.reset();
        });
        thread_.join();
    }

    void fail(std::exception_ptr failure) {
        if (failure) {
            failure_ = failure;
            std::error_code ignored;
            for (const auto& socket : sockets_) {
                socket->close(ignored);
            }
        }
    }

    [[nodiscard]] bool closed(const std::error_code& error) const noexcept {
        return error == asio::error::eof || error == asio::error::connection_reset || error == asio::error::connection_aborted || (closing_ && (error == asio::error::operation_aborted || error == asio::error::bad_descriptor));
    }

    asio::awaitable<void> accept() {
        try {
            for (;;) {
                auto socket = std::make_shared<socket_type>(io_);
                co_await acceptor_.async_accept(*socket, asio::use_awaitable);
                sockets_.push_back(socket);
                asio::co_spawn(io_, serve(socket), [this](std::exception_ptr failure) {
                    fail(failure);
                });
            }
        } catch (const std::system_error& error) {
            if (!closed(error.code())) {
                throw;
            }
        }
    }

    std::string execute(const std::vector<std::string>& args) {
        if (failure_) {
            std::rethrow_exception(failure_);
        }
        if (args.size() == 2 && args[0] == "GET") {
            const auto found = store_.find(args[1]);
            return found == store_.end() ? std::string("$-1\r\n") : redis_bulk_reply(found->second);
        }
        if (args.size() >= 3 && args[0] == "SET") {
            // Session creation uses NX; an existing key must remain unchanged.
            return std::string(store_.emplace(args[1], args[2]).second ? "+OK\r\n" : "$-1\r\n");
        }
        if (args.size() == 2 && args[0] == "DEL") {
            return std::move(std::string(":").append(std::to_string(store_.erase(args[1])))) + "\r\n";
        }
        if (args.size() == 7 && args[0] == "EVALSHA" && args[2] == "2") {
            if (cached_script_sha1_ != args[1]) {
                return std::string("-NOSCRIPT No matching script. Please use EVAL.\r\n");
            }
            return rotate_session(args);
        }
        if (args.size() == 7 && args[0] == "EVAL" && args[2] == "2") {
#ifdef RUVIA_ENABLE_REDIS
            const ruvia::redis_script script(args[1]);
            cached_script_sha1_ = std::string(script.sha1());
#endif
            return rotate_session(args);
        }
        throw std::runtime_error("unsupported session store command");
    }

    std::string rotate_session(const std::vector<std::string>& args) {
        if (!store_.contains(args[3]) || !store_.emplace(args[4], args[5]).second) {
            return std::string(":0\r\n");
        }
        store_.erase(args[3]);
        return std::string(":1\r\n");
    }

    asio::awaitable<void> serve(std::shared_ptr<socket_type> socket) {
        redis_command_reader reader;
        try {
            for (;;) {
                const auto args = co_await reader.read(*socket);
                const auto reply = execute(args);
                co_await asio::async_write(*socket, asio::buffer(reply), asio::use_awaitable);
            }
        } catch (const std::system_error& error) {
            if (!closed(error.code())) {
                throw;
            }
        }
    }

    asio::io_context io_;
    asio::ip::tcp::acceptor acceptor_;
    asio::executor_work_guard<asio::io_context::executor_type> work_;
    std::map<std::string, std::string> store_;
    std::optional<std::string> cached_script_sha1_;
    std::vector<std::shared_ptr<socket_type>> sockets_{};
    std::exception_ptr failure_;
    bool closing_{false};
    std::thread thread_;
};

redis_session_store_peer::redis_session_store_peer(std::map<std::string, std::string> store) :
    impl_(std::make_unique<impl>(std::move(store))) {}

redis_session_store_peer::~redis_session_store_peer() = default;

std::uint16_t redis_session_store_peer::port() const {
    return impl_->acceptor_.local_endpoint().port();
}

}  // namespace ruvia::test
