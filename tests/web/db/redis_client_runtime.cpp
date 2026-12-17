#include <algorithm>
#include <array>
#include <barrier>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <future>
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
#include <vector>

#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/error.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/ssl/context.hpp>
#include <asio/ssl/error.hpp>
#include <asio/ssl/stream.hpp>
#include <asio/steady_timer.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/use_future.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>

#include "http_server_fixture.h"
#include "redis_peer.h"
#include "redis_test_harness.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/redis_entity.h"
#include "ruvia/redis_repository.h"
#include "ruvia/task.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_pool.h"
#include "web/db/redis_repository_support.h"
#include "worker_task_fixture.h"

namespace redis_client_runtime_test {
namespace {

using redis_repository_core_tests::with_live_redis_repository;

RUVIA_REDIS_ENTITY(client_user, "client_users", RUVIA_REDIS_COLUMN(id, ruvia::model_string, ruvia::redis_column_options{.primary_key_ = true}), RUVIA_REDIS_COLUMN(name, ruvia::model_string));

// Deterministic RESP peer, not an external Redis dependency. All sockets and
// cancellation run on its own thread, including cleanup after a failed test.
class redis_peer final {
public:
    enum class mode_type : std::uint8_t { normal,
        coalesced_pings,
        coalesced_arrays,
        coalesced_large,
        huge_array,
        nested_arrays,
        deep_arrays,
        valid_nested_array,
        reject_then_ping,
        batch_echo,
        barrier_success,
        barrier_stall,
        barrier_malformed,
        barrier_error,
        transaction_success,
        transaction_exec_error,
        transaction_wrong_exec,
        transaction_queue_error,
        slow_blocking_connect,
        stall_select,
        close_after_reply };

    explicit redis_peer(mode_type mode = mode_type::normal, asio::ssl::context* tls_context = nullptr) :
        mode_(mode),
        tls_context_(tls_context),
        acceptor_(io_, {asio::ip::tcp::v4(), 0}),
        socket_(io_),
        port_(acceptor_.local_endpoint().port()),
        work_(asio::make_work_guard(io_)),
        done_(asio::co_spawn(io_, serve(), asio::use_future)),
        thread_([this] {
            io_.run();
        }) {}

    ~redis_peer() {
        asio::post(io_, [this] {
            std::error_code ignored;
            acceptor_.close(ignored);
            socket_.close(ignored);
            blocking_socket_.close(ignored);
            work_.reset();
        });
        thread_.join();
        try {
            done_.get();
        } catch (const std::system_error&) {
        }
    }

    ruvia::redis_config config() const {
        return {.host_ = "127.0.0.1", .port_ = port_, .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}, .pool_size_per_worker_ = 1, .connect_timeout_ = std::chrono::seconds(2), .command_timeout_ = std::chrono::seconds(2)};
    }

    void wait_for_blocked_command() {
        auto blocked = blocked_.get_future();
        if (blocked.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
            throw std::runtime_error("Redis test peer did not receive the command");
        }
        blocked.get();
    }

    std::vector<std::string> expiration_command() {
        return expiration_.get_future().get();
    }

    std::vector<std::vector<std::string>> batch_commands() {
        return batch_commands_.get_future().get();
    }

    void wait_for_closed_connection() {
        auto closed = closed_.get_future();
        if (closed.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
            throw std::runtime_error("Redis test peer did not close the connection");
        }
    }

    std::vector<std::string> authentication_command() const {
        return std::vector<std::string>(authentication_);
    }

private:
    // Longer than the blocking wait in the test plus its one-second reply
    // grace, and shorter than the configured connect timeout.
    static constexpr auto slow_select_delay = std::chrono::milliseconds(1500);

    asio::awaitable<void> serve() {
        co_await acceptor_.async_accept(socket_, asio::use_awaitable);
        if (mode_ == mode_type::slow_blocking_connect) {
            // The ordinary pool keeps the first connection; the lazy blocking
            // pool opens the second, whose SELECT reply is delayed.
            asio::co_spawn(io_, serve_connection(socket_, false), asio::detached);
            co_await acceptor_.async_accept(blocking_socket_, asio::use_awaitable);
            co_await serve_connection(blocking_socket_, true);
            co_return;
        }
        // A TLS idle probe can retire a connection with unread session tickets.
        // Like Redis, keep accepting after a peer end instead of leaving the
        // next connection in the listen backlog without a handshake.
        for (;;) {
            try {
                co_await serve_transport();
            } catch (const std::system_error& error) {
                if (!acceptor_.is_open()) {
                    co_return;
                }
                if (error.code() != asio::error::eof && error.code() != asio::error::connection_reset && error.code() != asio::ssl::error::stream_truncated) {
                    throw;
                }
            }
            std::error_code ignored;
            socket_.close(ignored);
            if (mode_ == mode_type::close_after_reply && first_connection_) {
                closed_.set_value();
            }
            first_connection_ = false;
            co_await acceptor_.async_accept(socket_, asio::use_awaitable);
        }
    }

    asio::awaitable<void> serve_transport() {
        if (tls_context_ != nullptr) {
            asio::ssl::stream<asio::ip::tcp::socket&> stream(socket_, *tls_context_);
            co_await stream.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
            co_await serve_connection(stream, false);
        } else {
            co_await serve_connection(socket_, false);
        }
    }

    template <typename stream_type>
    asio::awaitable<void> serve_connection(stream_type& stream, bool slow_select) {
        ruvia::test::redis_command_reader reader;
        bool in_transaction = false;
        bool write_seen = false;
        std::vector<std::vector<std::string>> transaction_commands{};
        std::vector<std::string> queued_replies{};
        for (;;) {
            const auto args = co_await reader.read(stream);
            if (args.front() == "STALL" || args.front() == "AUTH" || (args.front() == "SELECT" && mode_ == mode_type::stall_select)) {
                if (args.front() == "AUTH") {
                    authentication_ = args;
                }
                blocked_.set_value();
                // Read again without replying; client cancellation closes this socket.
                continue;
            }
            std::string reply{};
            const bool transaction_mode = mode_ == mode_type::transaction_success || mode_ == mode_type::transaction_exec_error || mode_ == mode_type::transaction_wrong_exec || mode_ == mode_type::transaction_queue_error;
            const bool barrier_mode = mode_ == mode_type::barrier_success || mode_ == mode_type::barrier_stall || mode_ == mode_type::barrier_malformed || mode_ == mode_type::barrier_error;
            if (barrier_mode && (args.front() == "SET" || args.front() == "WAIT" || args.front() == "WAITAOF")) {
                transaction_commands.push_back(args);
                if (args.front() == "SET") {
                    write_seen = true;
                    reply = "+OK\r\n";
                } else if (mode_ == mode_type::barrier_stall || mode_ == mode_type::barrier_malformed) {
                    batch_commands_.set_value(transaction_commands);
                    blocked_.set_value();
                    if (mode_ == mode_type::barrier_stall) {
                        // Leave the barrier reply unread until cancellation closes this socket.
                        continue;
                    }
                    reply = "?invalid\r\n";
                } else if (args.front() == "WAIT") {
                    reply = mode_ == mode_type::barrier_error ? "-ERR barrier failed\r\n" : (write_seen ? ":1\r\n" : ":0\r\n");
                } else {
                    // State belongs to this accepted socket, not to the peer.
                    reply = write_seen ? "*2\r\n:1\r\n:1\r\n" : "*2\r\n:0\r\n:0\r\n";
                    batch_commands_.set_value(transaction_commands);
                }
            } else if (transaction_mode && (in_transaction || args.front() == "MULTI")) {
                transaction_commands.push_back(args);
                if (args.front() == "MULTI") {
                    in_transaction = true;
                    reply = "+OK\r\n";
                } else if (args.front() == "EXEC") {
                    in_transaction = false;
                    batch_commands_.set_value(transaction_commands);
                    if (mode_ == mode_type::transaction_exec_error) {
                        reply = "-EXECABORT discarded\r\n";
                    } else if (mode_ == mode_type::transaction_wrong_exec) {
                        reply = "+OK\r\n";
                    } else {
                        reply = "*" + std::to_string(queued_replies.size()) + "\r\n";
                        for (const auto& queued : queued_replies) {
                            reply += queued;
                        }
                    }
                } else {
                    queued_replies.push_back(ruvia::test::redis_bulk_reply(args.back()));
                    reply = mode_ == mode_type::transaction_queue_error ? "-ERR queue failed\r\n" : "+QUEUED\r\n";
                }
            } else if (mode_ == mode_type::batch_echo && args.front() != "PING") {
                reply = ruvia::test::redis_bulk_reply(args.back());
            } else if ((mode_ == mode_type::coalesced_pings || mode_ == mode_type::coalesced_arrays || mode_ == mode_type::coalesced_large) && args.front() == "PING") {
                const auto second = co_await reader.read(stream);
                if (second.size() != 1 || second.front() != "PING") {
                    throw std::runtime_error("expected second pipelined PING");
                }
                if (mode_ == mode_type::coalesced_large) {
                    reply = "$65537\r\n" + std::string(65537, 'x') + "\r\n+PONG\r\n";
                } else {
                    reply = mode_ == mode_type::coalesced_arrays ? "*3\r\n+\r\n+\r\n+\r\n*3\r\n+\r\n+\r\n+\r\n" : "+PONG\r\n+PONG\r\n";
                }
            } else if ((mode_ == mode_type::huge_array || (mode_ == mode_type::reject_then_ping && first_connection_)) && args.front() == "PING") {
                reply = "*1048576\r\n";
            } else if (mode_ == mode_type::nested_arrays && args.front() == "PING") {
                for (int index = 0; index < 100; ++index) {
                    reply.append("*300\r\n");
                }
            } else if (mode_ == mode_type::deep_arrays && args.front() == "PING") {
                for (int index = 0; index < 5; ++index) {
                    reply.append("*1\r\n");
                }
            } else if (mode_ == mode_type::valid_nested_array && args.front() == "PING") {
                for (int index = 0; index < 4; ++index) {
                    reply.append("*1\r\n");
                }
                reply.append("+PONG\r\n");
            } else if (args.front() == "PING") {
                reply = args.size() == 1 ? "+PONG\r\n" : ruvia::test::redis_bulk_reply(args[1]);
            } else if (args.front() == "NESTED") {
                reply = "*2\r\n*2\r\n$20\r\n" + std::string(20, 'a') + "\r\n$20\r\n" + std::string(20, 'b') + "\r\n$1\r\nc\r\n";
            } else if (args.front() == "GET") {
                reply = "$128\r\n" + std::string(128, 'v') + "\r\n";
            } else if (args.front() == "EXPIREAT" || args.front() == "PEXPIREAT") {
                expiration_.set_value(args);
                reply = ":1\r\n";
            } else if (args.front() == "HGETALL") {
                reply = "*4\r\n$2\r\nid\r\n$1\r\n1\r\n$4\r\nname\r\n$128\r\n" + std::string(128, 'n') + "\r\n";
            } else if (args.front() == "SELECT") {
                if (slow_select) {
                    asio::steady_timer delay(io_, slow_select_delay);
                    co_await delay.async_wait(asio::use_awaitable);
                }
                reply = "+OK\r\n";
            } else if (args.front() == "BLPOP") {
                reply = args[1] == "filled" ? "*2\r\n$6\r\nfilled\r\n$3\r\n" + std::string("a\0b", 3) + "\r\n" : "*-1\r\n";
            } else {
                reply = "-ERR test error\r\n";
            }
            co_await asio::async_write(stream, asio::buffer(reply), asio::use_awaitable);
            if (mode_ == mode_type::close_after_reply && first_connection_) {
                co_return;
            }
        }
    }

    mode_type mode_;
    asio::ssl::context* tls_context_;
    bool first_connection_{true};
    asio::io_context io_;
    asio::ip::tcp::acceptor acceptor_;
    asio::ip::tcp::socket socket_;
    asio::ip::tcp::socket blocking_socket_{io_};
    std::uint16_t port_;
    std::promise<void> blocked_;
    std::promise<void> closed_;
    // Written before blocked_ is satisfied; read after wait_for_blocked_command().
    std::vector<std::string> authentication_{};
    std::promise<std::vector<std::string>> expiration_;
    std::promise<std::vector<std::vector<std::string>>> batch_commands_;
    asio::executor_work_guard<asio::io_context::executor_type> work_;
    std::future<void> done_;
    std::thread thread_;
};

ruvia::task<void> check_commands(ruvia::redis_client& client) {
    co_await client.connect();
    bool duplicate_rejected = false;
    try {
        co_await client.connect();
    } catch (const std::logic_error&) {
        duplicate_rejected = true;
    }
    EXPECT_TRUE(duplicate_rejected);
    auto redis = client.executor();
    // A rejected second connect must not tear down the successful first one.
    co_await redis.ping();
    auto retained = co_await redis.get("retained");
    EXPECT_TRUE(retained.has_value());
    auto users = redis.repository<client_user>();
    auto user_value = co_await users.find_first({.where_ = client_user::column<"id">() == "1"});
    EXPECT_TRUE(user_value.has_value());
    std::string mutable_ping(128, 'm');
    auto cold_ping = redis.ping(mutable_ping);
    mutable_ping.assign(128, 'n');
    const auto owned_echo = co_await std::move(cold_ping);
    EXPECT_TRUE(owned_echo == std::string_view(std::string(128, 'm')));
    for (int index = 0; index < 32; ++index) {
        auto cold = redis.get(std::string(128, 'k'));
        (void)cold;
        auto echo = co_await redis.ping(std::string(128, 'x'));
        EXPECT_TRUE(echo == std::string_view(std::string(128, 'x')));
        EXPECT_TRUE(*retained == std::string_view(std::string(128, 'v')));
        EXPECT_TRUE(user_value->get<"name">().view() == std::string_view(std::string(128, 'n')));
    }
    bool failed = false;
    try {
        (void)co_await redis.set("bad", "value");
    } catch (const ruvia::redis_error&) {
        failed = true;
    }
    EXPECT_TRUE(failed);
    co_await redis.ping();
    auto cold = redis.get("not-started");
    co_await client.shutdown();
    co_await client.shutdown();
    bool expired = false;
    try {
        (void)redis.get("closed");
    } catch (const std::logic_error&) {
        expired = true;
    }
    EXPECT_TRUE(expired);
    EXPECT_TRUE(*retained == std::string_view(std::string(128, 'v')));
}

ruvia::task<void> check_blocking_wait_starts_at_write(ruvia::redis_client& client) {
    co_await client.connect();
    auto redis = client.executor();
    const std::array<std::string_view, 1> keys{"filled"};
    const auto wait = ruvia::redis_block_wait::for_duration(std::chrono::milliseconds(100));
    // The lazy blocking connection spends longer in SELECT than the wait plus
    // its reply grace; that time must not count against the server-side wait.
    const auto first = co_await redis.blpop(keys, wait);
    EXPECT_TRUE(first && first->key() == "filled" && first->value() == std::string_view("a\0b", 3));
    // The connection stayed healthy: the peer accepts no third connection.
    const std::array<std::string_view, 1> empty_keys{"queue"};
    const auto second = co_await redis.blpop(empty_keys, wait);
    EXPECT_TRUE(!second.has_value());
    EXPECT_TRUE(first && first->value() == std::string_view("a\0b", 3));
    co_await client.shutdown();
}

ruvia::task<void> check_coalesced_replies(ruvia::redis_client& client, bool arrays = false) {
    co_await client.connect();
    auto pipeline = client.executor().pipeline();
    pipeline.command("PING").command("PING");
    bool accepted = false;
    try {
        const auto replies = co_await std::move(pipeline).exec();
        accepted = replies.size() == 2;
        if (accepted && arrays) {
            accepted = replies[0].kind() == ruvia::redis_value::kind_type::array && replies[1].kind() == ruvia::redis_value::kind_type::array && replies[0].array().size() == 3 && replies[1].array().size() == 3;
        } else if (accepted) {
            accepted = replies[0].string() == "PONG" && replies[1].string() == "PONG";
        }
    } catch (const ruvia::redis_error&) {
    }
    EXPECT_TRUE(accepted);
    co_await client.shutdown();
}

ruvia::task<void> check_owned_pipeline(ruvia::redis_client& client) {
    co_await client.connect();
    const std::string binary_key("key\0binary", 10);
    std::string binary_value(64 * 1024, 'v');
    binary_value[5] = '\0';
    auto cold = [&] {
        auto pipeline = client.executor().pipeline();
        auto key = decltype(binary_key)(binary_key);
        auto value = decltype(binary_value)(binary_value);
        pipeline.get(key).set(key, value).incr_by(key, std::numeric_limits<std::int64_t>::min()).zadd(key, 1.5, "member");
        key.assign(128, 'x');
        value.assign(128, 'y');
        return std::move(pipeline).exec();
    }();
    const auto retained = co_await std::move(cold);
    EXPECT_EQ(retained.size(), std::size_t{4});
    EXPECT_TRUE(retained[0].string() == std::string_view(binary_key));
    EXPECT_TRUE(retained[1].string() == std::string_view(binary_value));
    EXPECT_TRUE(retained[2].string() == "-9223372036854775808");
    EXPECT_TRUE(retained[3].string() == "member");
    auto next_value = client.executor().pipeline();
    next_value.get(std::string(256, 'n'));
    const auto replies = co_await std::move(next_value).exec();
    EXPECT_EQ(replies.size(), std::size_t{1});
    EXPECT_TRUE(retained[1].string() == std::string_view(binary_value));
    co_await client.shutdown();
    EXPECT_TRUE(retained[0].string() == std::string_view(binary_key));
}

ruvia::task<void> check_owned_transaction(ruvia::redis_client& client, redis_peer::mode_type mode) {
    co_await client.connect();
    const std::string binary_key("key\0binary", 10);
    std::string binary_value(64 * 1024, 'v');
    binary_value[5] = '\0';
    auto cold = [&] {
        auto transaction = client.executor().multi();
        auto key = decltype(binary_key)(binary_key);
        auto value = decltype(binary_value)(binary_value);
        transaction.set(key, value).get(key);
        key.assign(128, 'x');
        value.assign(128, 'y');
        return std::move(transaction).exec();
    }();
    bool accepted = false;
    try {
        const auto retained = co_await std::move(cold);
        EXPECT_TRUE(mode == redis_peer::mode_type::transaction_success);
        EXPECT_EQ(retained.size(), std::size_t{2});
        EXPECT_TRUE(retained[0].string() == std::string_view(binary_value));
        EXPECT_TRUE(retained[1].string() == std::string_view(binary_key));
        co_await client.executor().ping();
        co_await client.shutdown();
        EXPECT_TRUE(retained[0].string() == std::string_view(binary_value));
        accepted = true;
    } catch (const ruvia::redis_error& error) {
        EXPECT_TRUE(mode != redis_peer::mode_type::transaction_success);
        EXPECT_TRUE(error.code() == ruvia::backend_error_code::command_failed);
        if (mode == redis_peer::mode_type::transaction_queue_error) {
            EXPECT_TRUE((std::string_view(error.what()).find("reply 1") != std::string_view::npos));
            EXPECT_TRUE((std::string_view(error.what()).find("queue failed") != std::string_view::npos));
        } else if (mode == redis_peer::mode_type::transaction_exec_error) {
            EXPECT_TRUE((std::string_view(error.what()).find("EXECABORT") != std::string_view::npos));
        }
        accepted = true;
    }
    EXPECT_TRUE(accepted);
    co_await client.shutdown();
}

ruvia::task<void> check_oversized_reply(ruvia::redis_client& client) {
    co_await client.connect();
    bool rejected = false;
    try {
        (void)co_await client.executor().get("large");
    } catch (const ruvia::redis_error& error) {
        rejected = error.code() == ruvia::backend_error_code::protocol_error;
    }
    EXPECT_TRUE(rejected);
    co_await client.shutdown();
}

ruvia::task<void> check_huge_declared_array(ruvia::redis_client& client) {
    co_await client.connect();
    bool rejected = false;
    try {
        co_await client.executor().ping();
    } catch (const ruvia::redis_error& error) {
        rejected = error.code() == ruvia::backend_error_code::protocol_error;
    }
    EXPECT_TRUE(rejected);
    co_await client.shutdown();
}

ruvia::task<void> check_nested_array_at_depth_limit(ruvia::redis_client& client) {
    co_await client.connect();
    const std::string_view command[]{"PING"};
    const auto reply = co_await client.executor().command(std::span<const std::string_view>(command));
    const ruvia::redis_value* value = &reply;
    bool valid = true;
    for (int index = 0; index < 4; ++index) {
        if (value->kind() != ruvia::redis_value::kind_type::array || value->array().size() != 1) {
            valid = false;
            break;
        }
        value = &value->array()[0];
    }
    EXPECT_TRUE(valid && value->is_string() && value->string() == "PONG");
    co_await client.shutdown();
}

ruvia::task<void> check_reconnect_after_budget_rejection(ruvia::redis_client& client) {
    co_await client.connect();
    auto redis = client.executor();
    bool rejected = false;
    try {
        co_await redis.ping();
    } catch (const ruvia::redis_error& error) {
        rejected = error.code() == ruvia::backend_error_code::protocol_error;
    }
    EXPECT_TRUE(rejected);
    co_await redis.ping();
    co_await client.shutdown();
}

ruvia::task<void> blocked_command(ruvia::redis_client& client, ruvia::stop_token stop = {}) {
    co_await client.connect();
    auto executor = client.executor().with_options({.stop_token_ = std::move(stop)});
    auto copied = executor;
    (void)co_await copied.with_options({}).command("STALL");
}

ruvia::task<void> connect_until_stopped(ruvia::redis_client& client, bool& cancelled) {
    try {
        co_await client.connect();
    } catch (const ruvia::redis_error&) {
        cancelled = true;
    }
}

ruvia::task<void> check_expiration(ruvia::redis_client& client, std::chrono::system_clock::time_point expires_at) {
    co_await client.connect();
    const bool applied = co_await client.executor().expire_at("session", expires_at);
    EXPECT_TRUE(applied);
    co_await client.shutdown();
}

ruvia::task<void> check_runtime_executor_timeout(ruvia::event_loop_ref loop, ruvia::redis_config config) {
    config.command_timeout_.reset();
    auto worker_value = loop.worker();
    ruvia::redis_client client(loop, config);
    co_await client.connect();
    auto executor = client.executor().with_options({.timeout_ = std::chrono::seconds(5)});
    auto copied = executor;
    auto inherited = copied.with_options({});
    auto shortened = inherited.with_options({.timeout_ = std::chrono::milliseconds(100)});
    auto derived = shortened.with_options({.timeout_ = std::chrono::seconds(5)});
    auto cold_operation = derived.command("STALL");
    (void)co_await ruvia::sleep_for(worker_value, std::chrono::milliseconds(250));
    const auto started = std::chrono::steady_clock::now();
    bool command_timed_out = false;
    try {
        (void)co_await std::move(cold_operation);
    } catch (const ruvia::redis_error& error) {
        command_timed_out = error.code() == ruvia::backend_error_code::timeout;
    }
    const auto elapsed = std::chrono::steady_clock::now() - started;
    EXPECT_TRUE(command_timed_out);
    // Cold time must not consume the deadline; a longer override cannot relax it.
    EXPECT_TRUE(elapsed >= std::chrono::milliseconds(50));
    EXPECT_TRUE(elapsed < std::chrono::seconds(2));
    co_await client.shutdown();
}

}  // namespace

TEST(Ruvia, redis_client_handle_options_survive_copy_and_derivation) {
    redis_peer peer;
    ruvia::worker_pool pool({.loop_count_ = 1});
    pool.start();
    pool.loop(0).submit(check_runtime_executor_timeout(pool.loop(0), peer.config())).take_value().take_value();
    pool.join();
}

TEST(Ruvia, redis_client_accepts_many_user_sources_and_replaces_old_handle_cancellation) {
    for (std::size_t selected = 0; selected != 6; ++selected) {
        redis_peer peer;
        ruvia::worker_pool pool({.loop_count_ = 1});
        auto config = peer.config();
        config.command_timeout_.reset();
        ruvia::redis_client client(pool.loop(0), config);
        std::array<ruvia::stop_source, 6> sources;
        std::array<ruvia::stop_token, 6> tokens;
        for (std::size_t index = 0; index != sources.size(); ++index) {
            tokens[index] = sources[index].token();
        }
        ruvia::stop_group group{tokens};
        ruvia::stop_source old;
        old.request_stop();
        auto run = [&]() -> ruvia::task<void> {
            co_await client.connect();
            auto original = client.executor().with_options({.stop_token_ = old.token()});
            auto copied = original;
            auto configured = copied.with_options({.stop_token_ = group.token()}).with_options({});
            auto cold = configured.command("STALL");
            bool cancelled = false;
            try {
                (void)co_await std::move(cold);
            } catch (const ruvia::redis_error& error) {
                cancelled = error.code() == ruvia::backend_error_code::cancelled;
            }
            EXPECT_TRUE(cancelled);
            co_await client.shutdown();
        };
        pool.start();
        auto pending = pool.loop(0).submit(run()).take_value();
        peer.wait_for_blocked_command();
        sources[selected].request_stop();
        std::move(pending).take_value();
        pool.join();
    }
}

TEST(Ruvia, redis_client_cold_operation_retains_explicit_group_after_handle_destruction) {
    redis_peer peer;
    ruvia::worker_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), peer.config());
    auto run = [&]() -> ruvia::task<void> {
        co_await client.connect();
        ruvia::stop_source first;
        ruvia::stop_source second;
        ruvia::stop_group cancellation{first.token(), second.token()};
        auto cold = [&] {
            auto configured = client.executor().with_options({.stop_token_ = cancellation.token()});
            auto copied = configured;
            return copied.with_options({}).command("PING");
        }();
        second.request_stop();
        bool cancelled = false;
        try {
            (void)co_await std::move(cold);
        } catch (const ruvia::redis_error& error) {
            cancelled = error.code() == ruvia::backend_error_code::cancelled;
        }
        EXPECT_TRUE(cancelled);
        co_await client.executor().ping();
        co_await client.shutdown();
    };
    pool.start();
    pool.loop(0).submit(run()).take_value().take_value();
    pool.join();
}

TEST(Ruvia, redis_client_runs_on_its_event_loop_and_retains_results) {
    redis_peer peer;
    ruvia::worker_pool pool({.loop_count_ = 2});
    ruvia::redis_client client(pool.loop(0), peer.config());
    pool.start();
    auto wrong_loop = pool.loop(1).submit(client.connect()).take_value();
    bool rejected = false;
    try {
        std::move(wrong_loop).take_value();
    } catch (const std::logic_error&) {
        rejected = true;
    }
    EXPECT_TRUE(rejected);
    pool.loop(0).submit(check_commands(client)).take_value().take_value();
    pool.request_stop();
    pool.join();
}

TEST(Ruvia, redis_client_needs_a_loop_with_a_blocking_pool_to_look_up_a_dns_host) {
    const ruvia::redis_config config{.host_ = "localhost", .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}};
    bool rejected = false;
    {
        ruvia::worker_pool pool({.loop_count_ = 1, .blocking_pool_ = static_cast<ruvia::blocking_pool*>(nullptr)});
        try {
            ruvia::redis_client client(pool.loop(0), config);
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
        pool.join();
    }
    EXPECT_TRUE(rejected);
    // The same configuration is accepted once the loop borrows a pool.
    ruvia::blocking_pool lookups({.thread_count_ = 1});
    ruvia::worker_pool pool({.loop_count_ = 1, .blocking_pool_ = &lookups});
    {
        ruvia::redis_client client(pool.loop(0), config);
    }
    pool.join();
    lookups.join();
}

ruvia::task<void> check_self_nested_copy(ruvia::redis_client& client) {
    co_await client.connect();
    auto redis = client.executor();
    const auto reply = co_await redis.command("NESTED");
    {
        ruvia::redis_value value(reply);
        // The source is a subtree of the destination; assigning must not read
        // storage the assignment already released.
        value = value.array()[0];
        EXPECT_TRUE(value.kind() == ruvia::redis_value::kind_type::array);
        EXPECT_TRUE(value.array().size() == 2);
        EXPECT_TRUE(value.array()[0].string() == std::string(20, 'a'));
        EXPECT_TRUE(value.array()[1].string() == std::string(20, 'b'));
    }
    co_await client.shutdown();
}

TEST(Ruvia, redis_value_copy_assignment_from_its_own_subtree) {
    redis_peer peer;
    ruvia::worker_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), peer.config());
    pool.start();
    pool.loop(0).submit(check_self_nested_copy(client)).take_value().take_value();
    pool.request_stop();
    pool.join();
}

ruvia::task<void> check_reconnect_after_peer_close(ruvia::redis_client& client, redis_peer& peer) {
    co_await client.connect();
    auto redis = client.executor();
    EXPECT_TRUE(co_await redis.ping("first") == "first");
    peer.wait_for_closed_connection();
    // The idle connection the peer closed must be replaced, not written to.
    EXPECT_TRUE(co_await redis.ping("second") == "second");
    co_await client.shutdown();
}

TEST(Ruvia, redis_pool_replaces_an_idle_connection_the_peer_closed) {
    redis_peer peer(redis_peer::mode_type::close_after_reply);
    ruvia::worker_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), peer.config());
    pool.start();
    pool.loop(0).submit(check_reconnect_after_peer_close(client, peer)).take_value().take_value();
    pool.request_stop();
    pool.join();
}

TEST(Ruvia, redis_blocking_wait_is_not_consumed_by_a_slow_lazy_connect) {
    redis_peer peer(redis_peer::mode_type::slow_blocking_connect);
    ruvia::worker_pool pool({.loop_count_ = 1});
    auto config = peer.config();
    config.database_ = 1;
    ruvia::redis_client client(pool.loop(0), config);
    pool.start();
    pool.loop(0).submit(check_blocking_wait_starts_at_write(client)).take_value().take_value();
    pool.join();
}

TEST(Ruvia, redis_pipeline_owns_binary_input_and_retains_ordered_replies) {
    redis_peer peer(redis_peer::mode_type::batch_echo);
    ruvia::worker_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), peer.config());
    pool.start();
    pool.loop(0).submit(check_owned_pipeline(client)).take_value().take_value();
    pool.join();
}

TEST(Ruvia, redis_live_pipeline_preserves_nested_replies_and_shared_mget_order) {
    with_live_redis_repository([](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto first_key = ruvia::test::isolated_name("ruvia:qa:pipeline:first");
        const auto second_key = ruvia::test::isolated_name("ruvia:qa:pipeline:second");
        const auto empty_key = ruvia::test::isolated_name("ruvia:qa:pipeline:empty");
        const auto missing_key = ruvia::test::isolated_name("ruvia:qa:pipeline:missing");
        constexpr std::string_view binary_value("a\0b", 3);
        auto redis = connected.executor();
        auto batch = redis.pipeline();
        batch.del(missing_key)
            .set(first_key, binary_value)
            .set(second_key, "second")
            .set(empty_key, "")
            .eval("return {17, {'', false, {}, -7}, 'tail'}")
            .mget(second_key, missing_key, empty_key, first_key, second_key)
            .get(first_key);
        const auto replies = co_await std::move(batch).exec();

        using values_type = std::vector<std::optional<std::string>>;
        values_type forwards;
        values_type backwards;
        auto read_forwards = [&]() -> ruvia::task<void> {
            forwards = co_await redis.mget(first_key, missing_key, empty_key, second_key, first_key);
        };
        auto read_backwards = [&]() -> ruvia::task<void> {
            backwards = co_await redis.mget(second_key, empty_key, missing_key, first_key);
        };
        ruvia::task_group readers(connected.worker());
        readers.spawn(read_forwards());
        readers.spawn(read_backwards());
        co_await readers.join();
        (void)co_await redis.del(first_key, second_key, empty_key);

        EXPECT_EQ(forwards, (values_type{std::string(binary_value), std::nullopt, "", "second", std::string(binary_value)}));
        EXPECT_EQ(backwards, (values_type{"second", "", std::nullopt, std::string(binary_value)}));

        const auto check_batch = [&] {
            ASSERT_EQ(replies.size(), 7U);
            EXPECT_TRUE(replies[0].is_integer());
            EXPECT_EQ(replies[1].string(), "OK");
            EXPECT_EQ(replies[2].string(), "OK");
            EXPECT_EQ(replies[3].string(), "OK");
            const auto nested = replies[4].array();
            ASSERT_EQ(nested.size(), 3U);
            EXPECT_EQ(nested[0].integer(), 17);
            const auto children = nested[1].array();
            ASSERT_EQ(children.size(), 4U);
            EXPECT_EQ(children[0].string(), "");
            EXPECT_TRUE(children[1].is_null());
            EXPECT_TRUE(children[2].array().empty());
            EXPECT_EQ(children[3].integer(), -7);
            EXPECT_EQ(nested[2].string(), "tail");

            const auto multi = replies[5].array();
            ASSERT_EQ(multi.size(), 5U);
            EXPECT_EQ(multi[0].string(), "second");
            EXPECT_TRUE(multi[1].is_null());
            EXPECT_EQ(multi[2].string(), "");
            EXPECT_EQ(multi[3].string(), binary_value);
            EXPECT_EQ(multi[4].string(), "second");
            EXPECT_EQ(replies[6].string(), binary_value);
        };
        check_batch();
    });
}

TEST(Ruvia, redis_pipeline_barriers_follow_writes_on_the_same_connection_and_drain_command_errors) {
    for (const auto mode : {redis_peer::mode_type::barrier_success, redis_peer::mode_type::barrier_error}) {
        redis_peer peer(mode);
        ruvia::worker_pool pool({.loop_count_ = 1});
        ruvia::redis_client client(pool.loop(0), peer.config());
        auto exercise = [&]() -> ruvia::task<void> {
            co_await client.connect();
            auto pipeline = client.executor().with_options({.timeout_ = std::chrono::seconds(1)}).pipeline();
            pipeline.set("barrier-key", "value").command("WAIT", "1", "100").command("WAITAOF", "1", "1", "100");
            const auto replies = co_await std::move(pipeline).exec();
            EXPECT_EQ(replies.size(), std::size_t{3});
            if (replies.size() == 3) {
                EXPECT_EQ(replies[0].string(), std::string_view("OK"));
                if (mode == redis_peer::mode_type::barrier_error) {
                    EXPECT_TRUE(replies[1].kind() == ruvia::redis_value::kind_type::error_reply);
                } else {
                    EXPECT_EQ(replies[1].integer(), std::int64_t{1});
                }
                const auto fsynced = replies[2].array();
                EXPECT_EQ(fsynced.size(), std::size_t{2});
                if (fsynced.size() == 2) {
                    EXPECT_EQ(fsynced[0].integer(), std::int64_t{1});
                    EXPECT_EQ(fsynced[1].integer(), std::int64_t{1});
                }
            }
            co_await client.executor().ping();
            co_await client.shutdown();
        };
        pool.start();
        pool.loop(0).submit(exercise()).take_value().take_value();
        pool.join();
        const std::vector<std::vector<std::string>> expected({std::vector<std::string>({std::string("SET"), std::string("barrier-key"), std::string("value")}), std::vector<std::string>({std::string("WAIT"), std::string("1"), std::string("100")}), std::vector<std::string>({std::string("WAITAOF"), std::string("1"), std::string("1"), std::string("100")})});
        EXPECT_TRUE(peer.batch_commands() == expected);
    }
}

TEST(Ruvia, redis_transaction_owns_framing_and_handles_exec_outcomes) {
    for (const auto mode : {redis_peer::mode_type::transaction_success, redis_peer::mode_type::transaction_exec_error, redis_peer::mode_type::transaction_wrong_exec, redis_peer::mode_type::transaction_queue_error}) {
        redis_peer peer(mode);
        ruvia::worker_pool pool({.loop_count_ = 1});
        ruvia::redis_client client(pool.loop(0), peer.config());
        pool.start();
        pool.loop(0).submit(check_owned_transaction(client, mode)).take_value().take_value();
        pool.join();
        const std::string key("key\0binary", 10);
        std::string value(64 * 1024, 'v');
        value[5] = '\0';
        const std::vector<std::vector<std::string>> expected({
            std::vector<std::string>({std::string("MULTI")}),
            std::vector<std::string>({std::string("SET"), std::string(key), std::string(value)}),
            std::vector<std::string>({std::string("GET"), std::string(key)}),
            std::vector<std::string>({std::string("EXEC")}),
        });
        EXPECT_TRUE(peer.batch_commands() == expected);
    }
}

TEST(Ruvia, redis_pipeline_reply_limit_counts_each_reply_not_the_tcp_batch) {
    redis_peer peer(redis_peer::mode_type::coalesced_pings);
    ruvia::worker_pool pool({.loop_count_ = 1});
    auto config = peer.config();
    config.max_reply_bytes_ = 7;
    ruvia::redis_client client(pool.loop(0), config);
    pool.start();
    pool.loop(0).submit(check_coalesced_replies(client)).take_value().take_value();
    pool.join();
}

TEST(Ruvia, redis_pipeline_preserves_large_and_following_coalesced_replies) {
    redis_peer peer(redis_peer::mode_type::coalesced_large);
    ruvia::worker_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), peer.config());
    auto exercise = [&]() -> ruvia::task<void> {
        co_await client.connect();
        auto pipeline = client.executor().pipeline();
        pipeline.command("PING").command("PING");
        const auto replies = co_await std::move(pipeline).exec();
        EXPECT_EQ(replies.size(), std::size_t{2});
        if (replies.size() == 2) {
            EXPECT_TRUE(replies[0].string() == std::string(65537, 'x'));
            EXPECT_TRUE(replies[1].string() == "PONG");
        }
        co_await client.shutdown();
    };
    pool.start();
    pool.loop(0).submit(exercise()).take_value().take_value();
    pool.join();
}

TEST(Ruvia, redis_pipeline_array_element_budget_resets_for_each_reply) {
    redis_peer peer(redis_peer::mode_type::coalesced_arrays);
    ruvia::worker_pool pool({.loop_count_ = 1});
    auto config = peer.config();
    config.max_reply_bytes_ = 13;
    ruvia::redis_client client(pool.loop(0), config);
    pool.start();
    pool.loop(0).submit(check_coalesced_replies(client, true)).take_value().take_value();
    pool.join();
}

TEST(Ruvia, redis_client_reply_limit_still_rejects_oversized_single_reply) {
    redis_peer peer;
    ruvia::worker_pool pool({.loop_count_ = 1});
    auto config = peer.config();
    config.max_reply_bytes_ = 7;
    ruvia::redis_client client(pool.loop(0), config);
    pool.start();
    pool.loop(0).submit(check_oversized_reply(client)).take_value().take_value();
    pool.join();
}

TEST(Ruvia, redis_reply_budget_rejects_impossible_declared_array_before_its_elements_arrive) {
    redis_peer peer(redis_peer::mode_type::huge_array);
    ruvia::worker_pool pool({.loop_count_ = 1});
    auto config = peer.config();
    config.max_reply_bytes_ = 1024;
    ruvia::redis_client client(pool.loop(0), config);
    pool.start();
    pool.loop(0).submit(check_huge_declared_array(client)).take_value().take_value();
    pool.join();
}

TEST(Ruvia, redis_reply_budget_rejects_aggregate_nested_array_declarations) {
    redis_peer peer(redis_peer::mode_type::nested_arrays);
    ruvia::worker_pool pool({.loop_count_ = 1});
    auto config = peer.config();
    config.max_reply_bytes_ = 1024;
    ruvia::redis_client client(pool.loop(0), config);
    pool.start();
    pool.loop(0).submit(check_huge_declared_array(client)).take_value().take_value();
    pool.join();
}

TEST(Ruvia, redis_reply_depth_rejects_incomplete_nested_array) {
    redis_peer peer(redis_peer::mode_type::deep_arrays);
    ruvia::worker_pool pool({.loop_count_ = 1});
    auto config = peer.config();
    config.max_array_depth_ = 4;
    ruvia::redis_client client(pool.loop(0), config);
    pool.start();
    pool.loop(0).submit(check_huge_declared_array(client)).take_value().take_value();
    pool.join();
}

TEST(Ruvia, redis_reply_array_at_the_depth_limit_is_accepted) {
    redis_peer peer(redis_peer::mode_type::valid_nested_array);
    ruvia::worker_pool pool({.loop_count_ = 1});
    auto config = peer.config();
    config.max_array_depth_ = 4;
    ruvia::redis_client client(pool.loop(0), config);
    pool.start();
    pool.loop(0).submit(check_nested_array_at_depth_limit(client)).take_value().take_value();
    pool.join();
}

TEST(Ruvia, redis_reader_budget_rebinds_after_protocol_failure_and_reconnect) {
    redis_peer peer(redis_peer::mode_type::reject_then_ping);
    ruvia::worker_pool pool({.loop_count_ = 1});
    auto config = peer.config();
    config.max_reply_bytes_ = 1024;
    ruvia::redis_client client(pool.loop(0), config);
    pool.start();
    pool.loop(0).submit(check_reconnect_after_budget_rejection(client)).take_value().take_value();
    pool.join();
}

TEST(Ruvia, redis_client_expire_at_preserves_the_requested_deadline) {
    redis_peer peer;
    ruvia::worker_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), peer.config());
    pool.start();
    const auto expires_at = std::chrono::system_clock::time_point{std::chrono::seconds(2'000'000'000)} + std::chrono::microseconds(1'001);
    pool.loop(0).submit(check_expiration(client, expires_at)).take_value().take_value();
    const auto command = peer.expiration_command();
    pool.join();
    EXPECT_EQ(command, (std::vector<std::string>({std::string("PEXPIREAT"), std::string("session"), std::string("2000000000002")})));
}

ruvia::task<void> check_pipeline_abort_and_reconnect(ruvia::redis_client& client, ruvia::operation_options options, ruvia::backend_error_code expected, std::string_view barrier = {}) {
    co_await client.connect();
    std::exception_ptr failure;
    try {
        auto pipeline = client.executor().with_options(std::move(options)).pipeline();
        if (barrier.empty()) {
            pipeline.command("STALL");
        } else {
            pipeline.set("barrier-key", "value");
            if (barrier == "WAIT") {
                pipeline.command(barrier, "1", "0");
            } else {
                pipeline.command(barrier, "1", "1", "0");
            }
        }
        bool rejected = false;
        try {
            (void)co_await std::move(pipeline).exec();
        } catch (const ruvia::redis_error& error) {
            rejected = error.code() == expected;
        }
        EXPECT_TRUE(rejected);
        // The failed pipeline must return its only slot and retire the partial
        // exchange before a fresh command establishes a new connection.
        co_await client.executor().ping();
        auto next = client.executor().pipeline();
        next.command("PING");
        const auto replies = co_await std::move(next).exec();
        EXPECT_EQ(replies.size(), std::size_t{1});
        if (!replies.empty()) {
            EXPECT_EQ(replies[0].string(), std::string_view("PONG"));
        }
    } catch (...) {
        failure = std::current_exception();
    }
    co_await client.shutdown();
    if (failure) {
        std::rethrow_exception(failure);
    }
}

TEST(Ruvia, redis_pipeline_timeout_and_cancellation_release_the_slot_for_reconnect) {
    for (const bool cancel : {false, true}) {
        redis_peer peer;
        ruvia::worker_pool pool({.loop_count_ = 1});
        ruvia::redis_client client(pool.loop(0), peer.config());
        ruvia::stop_source stop;
        pool.start();
        auto pending = pool.loop(0).submit(check_pipeline_abort_and_reconnect(client, {.timeout_ = cancel ? std::chrono::seconds(5) : std::chrono::milliseconds(100), .stop_token_ = stop.token()}, cancel ? ruvia::backend_error_code::cancelled : ruvia::backend_error_code::timeout)).take_value();
        peer.wait_for_blocked_command();
        if (cancel) {
            stop.request_stop();
        }
        std::move(pending).take_value();
        pool.join();
    }
}

TEST(Ruvia, redis_pipeline_barrier_timeout_cancellation_and_protocol_failure_retire_the_connection) {
    for (const auto barrier : {"WAIT", "WAITAOF"}) {
        for (const auto failure : {0, 1, 2, 3}) {
            const bool cancel = failure == 1;
            const bool pool_timeout = failure == 2;
            const bool malformed = failure == 3;
            redis_peer peer(malformed ? redis_peer::mode_type::barrier_malformed : redis_peer::mode_type::barrier_stall);
            ruvia::worker_pool pool({.loop_count_ = 1});
            auto config = peer.config();
            config.command_timeout_ = pool_timeout ? std::chrono::milliseconds(100) : std::chrono::seconds(5);
            ruvia::redis_client client(pool.loop(0), config);
            ruvia::stop_source stop;
            ruvia::operation_options options{.stop_token_ = stop.token()};
            if (!pool_timeout) {
                options.timeout_ = cancel || malformed ? std::chrono::seconds(5) : std::chrono::milliseconds(100);
            }
            const auto expected = malformed ? ruvia::backend_error_code::protocol_error : (cancel ? ruvia::backend_error_code::cancelled : ruvia::backend_error_code::timeout);
            pool.start();
            auto pending = pool.loop(0).submit(check_pipeline_abort_and_reconnect(client, options, expected, barrier)).take_value();
            peer.wait_for_blocked_command();
            if (cancel) {
                stop.request_stop();
            }
            std::move(pending).take_value();
            pool.join();
            std::vector<std::vector<std::string>> commands({std::vector<std::string>({std::string("SET"), std::string("barrier-key"), std::string("value")}), std::vector<std::string>({std::string(barrier), std::string("1")})});
            if (std::string_view(barrier) == "WAITAOF") {
                commands.back().push_back("1");
            }
            commands.back().push_back("0");
            EXPECT_TRUE(peer.batch_commands() == commands);
        }
    }
}

TEST(Ruvia, redis_client_loop_stop_cancels_and_joins_pending_commands) {
    redis_peer peer;
    ruvia::worker_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), peer.config());
    pool.start();
    auto pending = pool.loop(0).submit(blocked_command(client)).take_value();
    peer.wait_for_blocked_command();
    pool.request_stop();
    bool cancelled = false;
    try {
        std::move(pending).take_value();
    } catch (const ruvia::redis_error&) {
        cancelled = true;
    }
    pool.join();
    EXPECT_TRUE(cancelled);
}

TEST(Ruvia, redis_client_request_stop_and_shutdown_waiters_join_pending_commands) {
    redis_peer peer;
    ruvia::worker_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), peer.config());
    std::array<ruvia::stop_source, 6> sources;
    ruvia::stop_group group{sources[0].token(), sources[1].token(), sources[2].token(), sources[3].token(), sources[4].token(), sources[5].token()};
    pool.start();
    auto pending = pool.loop(0).submit(blocked_command(client, group.token())).take_value();
    peer.wait_for_blocked_command();
    client.request_stop();
    auto closing = pool.loop(0).submit(client.shutdown()).take_value();
    auto also_closing = pool.loop(0).submit(client.shutdown()).take_value();
    bool cancelled = false;
    try {
        std::move(pending).take_value();
    } catch (const ruvia::redis_error&) {
        cancelled = true;
    }
    std::move(closing).take_value();
    std::move(also_closing).take_value();
    pool.loop(0).submit(client.shutdown()).take_value().take_value();
    pool.request_stop();
    pool.join();
    EXPECT_TRUE(cancelled);
    EXPECT_TRUE(!group.token().stop_requested());
}

TEST(Ruvia, redis_client_event_loop_stop_awaits_retirement_of_pending_authentication) {
    for (const bool use_attachment_run : {false, true}) {
        redis_peer peer;
        auto config = peer.config();
        config.password_ = "stall-authentication";
        asio::io_context io;
        auto attachment = ruvia::event_loop_attachment(io);
        ruvia::redis_client client(attachment.loop(), config);
        bool cancelled = false;
        auto root = attachment.loop().submit(connect_until_stopped(client, cancelled)).take_value();
        std::thread driver([&] {
            if (use_attachment_run) {
                attachment.run();
            } else {
                io.run();
            }
        });
        peer.wait_for_blocked_command();
        attachment.request_stop();
        driver.join();
        std::move(root).take_value();
        EXPECT_TRUE(cancelled);
        EXPECT_TRUE(!client.worker().accepting());
    }
}

TEST(Ruvia, redis_client_shutdown_joins_an_inflight_connect) {
    redis_peer peer;
    ruvia::worker_pool pool({.loop_count_ = 1});
    auto config = peer.config();
    config.password_ = "stall-authentication";
    ruvia::redis_client client(pool.loop(0), config);
    pool.start();
    auto connecting = pool.loop(0).submit(client.connect()).take_value();
    peer.wait_for_blocked_command();
    bool duplicate_rejected = false;
    try {
        pool.loop(0).submit(client.connect()).take_value().take_value();
    } catch (const std::logic_error&) {
        duplicate_rejected = true;
    }
    EXPECT_TRUE(duplicate_rejected);
    auto closing = pool.loop(0).submit(client.shutdown()).take_value();
    bool cancelled = false;
    try {
        std::move(connecting).take_value();
    } catch (const ruvia::redis_error&) {
        cancelled = true;
    }
    std::move(closing).take_value();
    pool.join();
    EXPECT_TRUE(cancelled);
}

// An ACL username must reach the server even without a password; otherwise the
// connection silently runs as the default user.
TEST(Ruvia, redis_client_authenticates_a_username_without_password) {
    redis_peer peer;
    ruvia::worker_pool pool({.loop_count_ = 1});
    auto config = peer.config();
    config.username_ = "app";
    ruvia::redis_client client(pool.loop(0), config);
    pool.start();
    auto connecting = pool.loop(0).submit(client.connect()).take_value();
    peer.wait_for_blocked_command();
    const std::vector<std::string> expected({std::string("AUTH"), std::string("app"), std::string("")});
    EXPECT_TRUE(peer.authentication_command() == expected);
    auto closing = pool.loop(0).submit(client.shutdown()).take_value();
    bool cancelled = false;
    try {
        std::move(connecting).take_value();
    } catch (const ruvia::redis_error&) {
        cancelled = true;
    }
    std::move(closing).take_value();
    pool.join();
    EXPECT_TRUE(cancelled);
}

TEST(Ruvia, redis_client_fresh_request_stop_and_loop_stop_share_worker_completion) {
    for (int iteration = 0; iteration < 64; ++iteration) {
        ruvia::worker_pool pool({.loop_count_ = 1});
        ruvia::redis_client client(pool.loop(0), {.pool_size_per_worker_ = 1});
        pool.start();
        std::barrier rendezvous(2);
        std::thread closer([&] {
            rendezvous.arrive_and_wait();
            client.request_stop();
        });
        rendezvous.arrive_and_wait();
        pool.request_stop();
        closer.join();
        pool.join();
        EXPECT_TRUE(!client.worker().accepting());
    }
}

TEST(Ruvia, redis_client_cold_connect_can_be_discarded_without_starting_the_pool) {
    ruvia::worker_pool pool({.loop_count_ = 1});
    {
        ruvia::redis_client client(pool.loop(0), {.host_ = "127.0.0.1"});
        auto discarded = client.connect();
        (void)discarded;
        EXPECT_THROW((void)client.executor(), std::logic_error);
    }
    pool.join();
}

// The host feeds the shared client transport and TLS SNI path, so it must be
// an unbracketed IP literal or an ASCII DNS name.
TEST(Ruvia, redis_client_rejects_invalid_hosts_at_configuration) {
    ruvia::worker_pool pool({.loop_count_ = 1});
    for (const std::string_view host :
        {std::string_view("a::b::c"), std::string_view("-leading.example"),
            std::string_view("b\xc3\xbc"
                             "cher.example"),
            std::string_view("host:6379")}) {
        std::string message{};
        try {
            ruvia::redis_client client(pool.loop(0), {.host_ = std::string(host)});
        } catch (const std::invalid_argument& error) {
            message = error.what();
        }
        EXPECT_EQ(message, std::string("redis host is invalid"));
    }
    pool.join();
}

TEST(Ruvia, redis_client_failed_connect_can_be_shutdown) {
    asio::io_context io;
    // Bound but not listening: no other process can claim this port.
    asio::ip::tcp::acceptor unavailable(io);
    unavailable.open(asio::ip::tcp::v4());
    unavailable.bind({asio::ip::tcp::v4(), 0});
    ruvia::worker_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), {.host_ = "127.0.0.1", .port_ = unavailable.local_endpoint().port(), .pool_size_per_worker_ = 1, .connect_timeout_ = std::chrono::seconds(1)});
    pool.start();
    bool failed = false;
    try {
        pool.loop(0).submit(client.connect()).take_value().take_value();
    } catch (const ruvia::redis_error&) {
        failed = true;
    }
    pool.loop(0).submit(client.shutdown()).take_value().take_value();
    pool.join();
    EXPECT_TRUE(failed);
}

TEST(Ruvia, redis_tls_authenticates_identity_and_retains_public_results) {
    ruvia::test::tls_identity identity("redis.test");
    redis_peer peer(redis_peer::mode_type::normal, &identity.context_);
    auto config = peer.config();
    config.tls_ = {.ca_file_ = identity.ca_file_, .server_name_ = "redis.test"};
    ruvia::worker_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), config);
    pool.start();
    pool.loop(0).submit(check_commands(client)).take_value().take_value();
    pool.join();
}

TEST(Ruvia, redis_tls_rejects_untrusted_and_wrong_name_before_authentication) {
    ruvia::test::tls_identity identity("redis.test");
    for (const bool trust_ca : {false, true}) {
        redis_peer peer(redis_peer::mode_type::normal, &identity.context_);
        auto config = peer.config();
        config.password_ = "must-not-send";
        config.tls_ = {.ca_file_ = trust_ca ? std::optional<std::filesystem::path>(identity.ca_file_) : std::nullopt, .server_name_ = trust_ca ? "wrong.test" : "redis.test"};
        ruvia::worker_pool pool({.loop_count_ = 1});
        ruvia::redis_client client(pool.loop(0), config);
        pool.start();
        bool rejected = false;
        try {
            pool.loop(0).submit(client.connect()).take_value().take_value();
        } catch (const ruvia::redis_error& error) {
            rejected = error.code() == ruvia::backend_error_code::connect_failed;
        }
        EXPECT_TRUE(rejected);
        pool.loop(0).submit(client.shutdown()).take_value().take_value();
        pool.join();
    }
}

TEST(Ruvia, redis_tls_shutdown_joins_pending_authenticated_transport_io) {
    ruvia::test::tls_identity identity("redis.test");
    redis_peer peer(redis_peer::mode_type::normal, &identity.context_);
    auto config = peer.config();
    config.tls_ = {.ca_file_ = identity.ca_file_, .server_name_ = "redis.test"};
    ruvia::worker_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), config);
    {
        auto cold = client.connect();
    }
    pool.start();
    auto pending = pool.loop(0).submit(blocked_command(client)).take_value();
    peer.wait_for_blocked_command();
    client.request_stop();
    bool cancelled = false;
    try {
        std::move(pending).take_value();
    } catch (const ruvia::redis_error&) {
        cancelled = true;
    }
    pool.loop(0).submit(client.shutdown()).take_value().take_value();
    pool.join();
    EXPECT_TRUE(cancelled);
}

TEST(Ruvia, redis_client_connect_options_own_inputs_and_cover_authentication_and_selection) {
    using namespace std::chrono_literals;
    for (const bool select : {false, true}) {
        for (const bool cancel : {false, true}) {
            redis_peer peer(select ? redis_peer::mode_type::stall_select : redis_peer::mode_type::normal);
            auto config = peer.config();
            config.password_ = select ? "" : "stall-authentication";
            config.database_ = select ? 1 : 0;
            config.connect_timeout_ = 5s;
            config.command_timeout_ = 5s;
            ruvia::worker_pool pool({.loop_count_ = 1});
            ruvia::redis_client client(pool.loop(0), config);
            ruvia::stop_source stop;
            ruvia::operation_options options{.timeout_ = cancel ? 5s : 100ms, .stop_token_ = stop.token()};
            auto cold = client.connect(options);
            // Neither later input changes nor time spent cold may alter the operation.
            options = {};
            if (!cancel) {
                std::this_thread::sleep_for(150ms);
            }
            const auto started = std::chrono::steady_clock::now();
            pool.start();
            auto connecting = pool.loop(0).submit(std::move(cold)).take_value();
            peer.wait_for_blocked_command();
            if (cancel) {
                stop.request_stop();
            }
            std::optional<std::error_code> observed;
            try {
                std::move(connecting).take_value();
            } catch (const ruvia::redis_error& error) {
                observed = error.code();
            }
            EXPECT_EQ(observed, cancel ? ruvia::backend_error_code::cancelled : ruvia::backend_error_code::timeout);
            if (!cancel) {
                const auto elapsed = std::chrono::steady_clock::now() - started;
                EXPECT_GE(elapsed, 100ms);
                EXPECT_LT(elapsed, 2s);
            }
            pool.loop(0).submit(client.shutdown()).take_value().take_value();
            pool.request_stop();
            pool.join();
        }
    }
}

TEST(Ruvia, redis_client_connect_options_cannot_relax_configured_startup_limits) {
    using namespace std::chrono_literals;
    for (const bool command_limit : {false, true}) {
        redis_peer peer;
        auto config = peer.config();
        config.password_ = "stall-authentication";
        config.connect_timeout_ = command_limit ? 5s : 100ms;
        config.command_timeout_ = command_limit ? 100ms : 5s;
        ruvia::worker_pool pool({.loop_count_ = 1});
        ruvia::redis_client client(pool.loop(0), config);
        pool.start();
        const auto started = std::chrono::steady_clock::now();
        bool timed_out = false;
        try {
            pool.loop(0).submit(client.connect({.timeout_ = 5s})).take_value().take_value();
        } catch (const ruvia::redis_error& error) {
            timed_out = error.code() == ruvia::backend_error_code::timeout;
        }
        EXPECT_TRUE(timed_out);
        EXPECT_LT(std::chrono::steady_clock::now() - started, 2s);
        pool.loop(0).submit(client.shutdown()).take_value().take_value();
        pool.request_stop();
        pool.join();
    }
}

TEST(Ruvia, redis_client_connect_preflight_observes_stopped_tokens_and_expired_deadlines_before_dns) {
    using namespace std::chrono_literals;
    for (const bool cancel : {false, true}) {
        ruvia::worker_pool pool({.loop_count_ = 1});
        ruvia::redis_client client(pool.loop(0), {.host_ = "must-not-resolve.invalid", .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}, .pool_size_per_worker_ = 1});
        ruvia::stop_source stop;
        stop.request_stop();
        ruvia::operation_options options;
        if (cancel) {
            options.stop_token_ = stop.token();
        } else {
            options.timeout_ = ruvia::operation_timeout(std::chrono::steady_clock::now() - 1ms);
        }
        auto cold = client.connect(options);
        pool.start();
        std::optional<std::error_code> observed;
        try {
            pool.loop(0).submit(std::move(cold)).take_value().take_value();
        } catch (const ruvia::redis_error& error) {
            observed = error.code();
        }
        EXPECT_EQ(observed, cancel ? ruvia::backend_error_code::cancelled : ruvia::backend_error_code::timeout);
        pool.loop(0).submit(client.shutdown()).take_value().take_value();
        pool.request_stop();
        pool.join();
    }
}

}  // namespace redis_client_runtime_test
