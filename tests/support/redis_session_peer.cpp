#include "db/redis_session_peer.h"

#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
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
#include "db/redis_peer.h"

namespace ruvia::test {

struct redis_session_store_peer::impl final {
    using socket_type = asio::ip::tcp::socket;

    explicit impl(std::map<std::string, std::string> store) :
        store_(std::move(store)) {
        asio::co_spawn(io_, accept(), [this](std::exception_ptr e) {
            fail(e);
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
            for (const auto& s : sockets_) {
                s->close(ignored);
            }
            work_.reset();
        });
        thread_.join();
    }

    void fail(std::exception_ptr failure) {
        if (!failure) {
            return;
        }
        failure_ = failure;
        std::error_code ignored;
        for (const auto& s : sockets_) {
            s->close(ignored);
        }
    }

    [[nodiscard]] bool closed(const std::error_code& ec) const noexcept {
        return ec == asio::error::eof || ec == asio::error::connection_reset || ec == asio::error::connection_aborted || (closing_ && (ec == asio::error::operation_aborted || ec == asio::error::bad_descriptor));
    }

    asio::awaitable<void> accept() {
        try {
            for (;;) {
                auto s = std::make_shared<socket_type>(io_);
                co_await acceptor_.async_accept(*s, asio::use_awaitable);
                sockets_.push_back(s);
                asio::co_spawn(io_, serve(s), [this](std::exception_ptr e) {
                    fail(e);
                });
            }
        } catch (const std::system_error& err) {
            if (!closed(err.code())) {
                throw;
            }
        }
    }

    std::string rotate_session(const std::vector<std::string>& args) {
        if (!store_.contains(args[3]) || !store_.emplace(args[4], args[5]).second) {
            return ":0\r\n";
        }
        store_.erase(args[3]);
        return ":1\r\n";
    }

    std::string execute(const std::vector<std::string>& args) {
        if (failure_) {
            std::rethrow_exception(failure_);
        }
        if (args.size() == 2 && args[0] == "GET") {
            const auto it = store_.find(args[1]);
            return it == store_.end() ? "$-1\r\n" : redis_bulk_reply(it->second);
        }
        if (args.size() >= 3 && args[0] == "SET") {
            bool nx = false;
            bool xx = false;
            for (std::size_t i = 3; i < args.size(); ++i) {
                if (args[i] == "NX") {
                    nx = true;
                } else if (args[i] == "XX") {
                    xx = true;
                }
            }
            if (xx) {
                const auto it = store_.find(args[1]);
                if (it == store_.end()) {
                    return "$-1\r\n";
                }
                it->second = args[2];
                return "+OK\r\n";
            }
            if (nx) {
                return store_.emplace(args[1], args[2]).second ? "+OK\r\n" : "$-1\r\n";
            }
            store_[args[1]] = args[2];
            return "+OK\r\n";
        }
        if (args.size() == 2 && args[0] == "DEL") {
            return ":" + std::to_string(store_.erase(args[1])) + "\r\n";
        }
        if (args.size() == 7 && args[0] == "EVALSHA" && args[2] == "2") {
            return cached_sha1_ != args[1] ? "-NOSCRIPT No matching script. Please use EVAL.\r\n" : rotate_session(args);
        }
        if (args.size() == 7 && args[0] == "EVAL" && args[2] == "2") {
#ifdef RUVIA_ENABLE_REDIS
            const ruvia::redis_script script(args[1]);
            cached_sha1_ = std::string(script.sha1());
#endif
            return rotate_session(args);
        }
        throw std::runtime_error("unsupported session store command");
    }

    asio::awaitable<void> serve(std::shared_ptr<socket_type> socket) {
        redis_command_reader reader;
        try {
            for (;;) {
                const auto reply = execute(co_await reader.read(*socket));
                co_await asio::async_write(*socket, asio::buffer(reply), asio::use_awaitable);
            }
        } catch (const std::system_error& err) {
            if (!closed(err.code())) {
                throw;
            }
        }
    }

    asio::io_context io_;
    asio::ip::tcp::acceptor acceptor_{io_, {asio::ip::address_v4::loopback(), 0}};
    asio::executor_work_guard<asio::io_context::executor_type> work_{asio::make_work_guard(io_)};
    std::map<std::string, std::string> store_;
    std::optional<std::string> cached_sha1_;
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
